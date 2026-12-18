#!/usr/bin/env bash
# Benchmarks cpp_http_server with ApacheBench and prints Markdown tables.
#
# Usage: scripts/bench.sh [preset] [runs] [models]
#   preset  CMake preset whose build to benchmark (default: release)
#   runs    runs per scenario; the median by throughput is reported
#           (default: 3)
#   models  I/O models to compare, space-separated (default: "threads events")
#
# Run it from the project root after building the preset, e.g.
#   cmake --workflow --preset release && scripts/bench.sh
#
# Environment (defaults in brackets): THREADS [64], LOOPS [1],
# CONCURRENCY [50], MANY_CLIENTS ["200 1000"], KEEPALIVE_REQUESTS [50000],
# CLOSE_REQUESTS [5000], TLS [0].
#
# With TLS=1 every scenario runs over HTTPS, with a self-signed certificate
# made for the run (scripts/make-dev-cert.sh: ECDSA P-256). ab offers at most
# TLS 1.2: macOS's ab is built on LibreSSL, whose TLS 1.3 client fails
# against OpenSSL 4 servers.
#
# With --io threads the server runs a fixed number of workers (THREADS), so
# results don't depend on the machine's core count. The main scenarios use
# fewer clients than workers; the many-clients scenarios use more, which
# makes the thread pool shed keep-alive. With
# --io events the server runs LOOPS event loops. For how throughput scales
# with the number of loops, see scripts/scaling.sh.
#
# Notes for macOS:
# - Each closed connection leaves a socket in TIME_WAIT for ~30 s, and there
#   are only ~16k ephemeral ports. Scenarios that open many connections wait
#   for TIME_WAIT sockets to drain first; otherwise ab fails with "Can't
#   assign requested address" or "Connection reset by peer".
# - Client and server share the machine, so the numbers are a baseline for
#   comparing versions on the same machine, not a capacity figure.
set -euo pipefail

preset=${1:-release}
runs=${2:-3}
port="" # Set by start_server().
threads=${THREADS:-64}
loops=${LOOPS:-1}
concurrency=${CONCURRENCY:-50}
many_clients=${MANY_CLIENTS:-200 1000}
models=${3:-threads events}
keepalive_requests=${KEEPALIVE_REQUESTS:-50000}
close_requests=${CLOSE_REQUESTS:-5000}
tls=${TLS:-0}

binary="build/$preset/app/cpp_http_server"
if [[ ! -x $binary ]]; then
    echo "error: $binary not found; build it first: cmake --workflow --preset $preset" >&2
    exit 1
fi
command -v ab > /dev/null || { echo "error: ab (ApacheBench) not found" >&2; exit 1; }

work=$(mktemp -d)
server_pid=""
cleanup() {
    if [[ -n $server_pid ]]; then
        kill "$server_pid" 2> /dev/null || true
        wait "$server_pid" 2> /dev/null || true
    fi
    rm -rf "$work"
}
trap cleanup EXIT

scheme=http
ab_tls=()
server_tls=()
if [[ $tls == 1 ]]; then
    scheme=https
    scripts/make-dev-cert.sh "$work/cert" > /dev/null
    ab_tls=(-f TLS1.2)
    server_tls=(--tls-cert "$work/cert/cert.pem" --tls-key "$work/cert/key.pem")
fi

# Waits until enough ephemeral ports are free for a run that may open up to
# `$1` connections (at most 8000 are reserved, half the port range).
wait_for_ports() {
    local needed=$1 limit time_wait
    ((needed > 8000)) && needed=8000
    limit=$((16000 - needed))
    for _ in $(seq 60); do
        time_wait=$(netstat -an -p tcp 2> /dev/null | grep -c TIME_WAIT || true)
        ((time_wait < limit)) && return
        sleep 1
    done
    echo "warning: $time_wait sockets still in TIME_WAIT" >&2
}

# Starts the server on a free port (--port 0) and sets `port` from its log,
# so another process on a fixed port can't be mistaken for it.
start_server() {
    # ${a[@]+"${a[@]}"}: macOS's bash 3.2 rejects an empty array under set -u.
    "$binary" --port 0 --threads "$threads" --loops "$loops" \
        ${server_tls[@]+"${server_tls[@]}"} "$@" > "$work/server.log" 2>&1 &
    server_pid=$!
    for _ in $(seq 50); do
        port=$(sed -n 's|.*listening on https*://127\.0\.0\.1:\([0-9]*\).*|\1|p' "$work/server.log")
        if [[ -n $port ]] && curl -s -k --tls-max 1.2 -o /dev/null "$scheme://127.0.0.1:$port/"; then
            return
        fi
        if ! kill -0 "$server_pid" 2> /dev/null; then
            break # It exited, e.g. on a bad option.
        fi
        sleep 0.1
    done
    echo "error: server didn't start; its log:" >&2
    cat "$work/server.log" >&2
    server_pid=""
    exit 1
}
stop_server() {
    kill -INT "$server_pid"
    wait "$server_pid" || true
    server_pid=""
}

# Runs one scenario `runs` times and prints a table row for the median run.
# Arguments: label, concurrency, ab keep-alive flag ("-k" or ""), request
# count, path.
scenario() {
    local label=$1 clients=$2 keepalive=$3 requests=$4 path=$5 i
    for ((i = 1; i <= runs; i++)); do
        # Even with keep-alive, connections are closed after 100 requests or
        # when shedding load, so always make sure there are ports to spare.
        wait_for_ports "$requests"
        ab $keepalive ${ab_tls[@]+"${ab_tls[@]}"} -q -n "$requests" -c "$clients" \
            "$scheme://127.0.0.1:$port$path" \
            > "$work/run$i.txt" 2>&1 || true
        local rps
        rps=$(awk '/^Requests per second/ {print $4}' "$work/run$i.txt")
        echo "${rps:-0} $i"
    done | sort -n | awk -v m=$(((runs + 1) / 2)) 'NR == m {print $2}' > "$work/median"

    local out="$work/run$(cat "$work/median").txt"
    awk -v label="$label" -v clients="$clients" '
        /^Complete requests/           { complete = $3 }
        /^Keep-Alive requests/         { reused = $3 }
        /^Non-2xx responses/           { non2xx = $3 }
        # The breakdown of failed requests, e.g.
        #   (Connect: 0, Receive: 0, Length: 12, Exceptions: 0)
        # "Length" counts responses whose size differs from the first one,
        # which every 503 does; those are already counted as non-2xx.
        /^ +\(Connect: /               { gsub(/[(),]/, "")
                                         failed = $2 + $4 + $8 }
        /^Requests per second/         { rps = $4 }
        /^ +50%/                       { p50 = $2 }
        /^ +99%/                       { p99 = $2 }
        /^ +100%/                      { max = $2 }
        END {
            errors = failed + 0
            if (complete == "") { complete = 0; errors = "ab failed" }
            # ab counts the responses that kept their connection open.
            reuse = complete > 0 ? sprintf("%.0f%%", 100 * reused / complete) : "-"
            printf "| %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |\n",
                   label, clients, complete, rps, reuse, p50, p99, max, non2xx + 0, errors
        }' "$out"
}

header() {
    echo
    echo "#### $1"
    echo
    echo "| Scenario | Clients | Requests | Requests/s | Kept alive | p50 (ms) | p99 (ms) | Max (ms) | Non-2xx | Errors |"
    echo "|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|"
}

echo "## $(date -u +%Y-%m-%d): $("$binary" --version), $preset build"
echo
echo "- Machine: $(sysctl -n machdep.cpu.brand_string 2> /dev/null || uname -m)," \
     "$(sysctl -n hw.ncpu 2> /dev/null || nproc) cores, $(uname -s) $(uname -r)"
echo "- Compiler: $(c++ --version | head -1)"
echo "- Client: $(ab -V | head -1 | sed 's/This is //; s/, Version / /; s/ <.*//') on the same machine, median of $runs runs"
echo "- Thread pool: $threads worker threads; event loops: $loops"
if [[ $tls == 1 ]]; then
    echo "- HTTPS: TLS 1.2, ECDSA P-256 certificate"
fi
echo "- Load average at start: $(uptime | sed 's/.*load averages*: //')"

for model in $models; do
    case $model in
        threads) title="Thread pool (--io threads)" ;;
        events) title="Event loop (--io events)" ;;
        *) echo "error: unknown I/O model '$model'" >&2; exit 1 ;;
    esac
    echo
    echo "## $title"

    header "Access log off"
    start_server --io "$model" --no-access-log
    scenario "Dynamic route, keep-alive" "$concurrency" "-k" "$keepalive_requests" "/hello/bench"
    scenario "Static file, keep-alive" "$concurrency" "-k" "$keepalive_requests" "/css/site.css"
    scenario "Dynamic route, new connection per request" "$concurrency" "" "$close_requests" \
        "/hello/bench"
    for clients in $many_clients; do
        scenario "Many clients, keep-alive" "$clients" "-k" "$close_requests" "/hello/bench"
    done
    stop_server

    header "Access log on (written to a file)"
    start_server --io "$model"
    scenario "Dynamic route, keep-alive" "$concurrency" "-k" "$keepalive_requests" "/hello/bench"
    stop_server
done
