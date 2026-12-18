#!/usr/bin/env bash
# Measures HTTP and HTTPS throughput with wrk, and how much server CPU each
# request costs, and prints a Markdown table.
#
# Usage: scripts/wrk-bench.sh [preset] [runs]
#   preset  CMake preset whose build to benchmark (default: release)
#   runs    runs per scenario; the median by throughput is reported
#           (default: 3)
#
# Environment (defaults in brackets): LOOPS [the number of cores],
# DURATION [8s], CLOSE_DURATION [5s]: the run length for new connections
# (below), SCENARIOS [keepalive pipelined close]: which scenarios to run,
# SERVER_OPENSSL_CONF [none]: an OpenSSL configuration file for the server
# only, to try other TLS settings (groups, tickets) without changing code.
#
# Unlike scripts/bench.sh, which uses ApacheBench, this needs wrk built with
# OpenSSL (Homebrew's is): it speaks TLS 1.3 and spreads its encryption over
# threads, so one client process can load an HTTPS server.
#
# Every scenario runs against the event loops twice: with one loop, which
# makes the server the bottleneck (it uses one core fully), so requests/s
# is its throughput per core; and with LOOPS loops, which shares the machine
# with wrk. "Server µs/request" is the server process's CPU time (user and
# kernel) divided by the requests served: unlike requests/s, it doesn't
# depend on how much CPU the client left over.
#
# Scenarios:
# - Keep-alive: 50 connections, one request at a time on each.
# - Pipelined: 200 connections, each sending 16 requests per write.
# - New connection per request ("Connection: close"): for HTTPS, a full
#   TLS handshake per request, since wrk never resumes a session.
#
# New connections run for CLOSE_DURATION, shorter than the others, because
# wrk runs out of client ports otherwise. It sometimes closes before the
# server does, which leaves its port in TIME_WAIT for 30 s (on macOS), and
# such ports pile up at up to about 2,000 a second: the ~16k ephemeral
# ports are gone after about 8 s. Then connect() fails, and wrk gives up on
# each connection whose connect() fails, so the run ends with one connect
# error per connection and too few requests. A run with connect errors is
# reported with them, and a warning.
set -euo pipefail

preset=${1:-release}
runs=${2:-3}
duration=${DURATION:-8s}
close_duration=${CLOSE_DURATION:-5s}
read -r -a scenarios <<< "${SCENARIOS:-keepalive pipelined close}"
if ((${#scenarios[@]} == 0)); then
    echo "error: SCENARIOS names no scenario" >&2
    exit 1
fi
for scenario in "${scenarios[@]}"; do
    case $scenario in
        keepalive | pipelined | close) ;;
        *) echo "error: unknown scenario '$scenario' (keepalive, pipelined or close)" >&2; exit 1 ;;
    esac
done
cores=$(sysctl -n hw.ncpu 2> /dev/null || nproc)
loops=${LOOPS:-$cores}

binary="build/$preset/app/cpp_http_server"
if [[ ! -x $binary ]]; then
    echo "error: $binary not found; build it first: cmake --workflow --preset $preset" >&2
    exit 1
fi
command -v wrk > /dev/null || { echo "error: wrk not found (brew install wrk)" >&2; exit 1; }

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

scripts/make-dev-cert.sh "$work/cert" > /dev/null
cat > "$work/pipeline.lua" << 'EOF'
-- Sends 16 requests per write.
init = function(args)
    local requests = {}
    for i = 1, 16 do requests[i] = wrk.format(nil, wrk.path) end
    pipelined = table.concat(requests)
end
request = function() return pipelined end
EOF

# Each new connection leaves a socket in TIME_WAIT for about 30 s, and there
# are only ~16k ephemeral ports: wait for them to drain before each run.
wait_for_ports() {
    local time_wait
    for _ in $(seq 90); do
        time_wait=$(netstat -an -p tcp 2> /dev/null | grep -c TIME_WAIT || true)
        ((time_wait < 500)) && return
        sleep 1
    done
    echo "warning: $time_wait sockets still in TIME_WAIT" >&2
}

# Starts the server: start_server SCHEME LOOPS. Sets `port`.
start_server() {
    local scheme=$1 count=$2 tls=()
    if [[ $scheme == https ]]; then
        tls=(--tls-cert "$work/cert/cert.pem" --tls-key "$work/cert/key.pem")
    fi
    env ${SERVER_OPENSSL_CONF:+OPENSSL_CONF=$SERVER_OPENSSL_CONF} \
        "$binary" --port 0 --io events --loops "$count" --no-access-log \
        ${tls[@]+"${tls[@]}"} > "$work/server.log" 2>&1 &
    server_pid=$!
    for _ in $(seq 50); do
        port=$(sed -n 's|.*listening on https*://127\.0\.0\.1:\([0-9]*\).*|\1|p' "$work/server.log")
        [[ -n $port ]] && return
        sleep 0.1
    done
    echo "error: server didn't start; its log:" >&2
    cat "$work/server.log" >&2
    exit 1
}
stop_server() {
    kill -INT "$server_pid"
    wait "$server_pid" || true
    server_pid=""
}

# The server's CPU time so far, in seconds (user and system).
cpu_seconds() {
    ps -o cputime= -p "$server_pid" | awk -F: '{ s = 0; for (i = 1; i <= NF; i++) s = s * 60 + $i; print s }'
}

# Runs one scenario `runs` times and prints "requests/s µs/request errors"
# for the median run. Arguments: scheme, run length, wrk threads,
# connections, then extra wrk arguments.
measure() {
    local scheme=$1 length=$2 threads=$3 connections=$4 i before after connect_errors
    shift 4
    for ((i = 1; i <= runs; i++)); do
        wait_for_ports
        before=$(cpu_seconds)
        wrk -t "$threads" -c "$connections" -d "$length" "$@" \
            "$scheme://127.0.0.1:$port/hello/bench" > "$work/run$i.txt" 2>&1 || true
        after=$(cpu_seconds)
        connect_errors=$(awk '/Socket errors/ { gsub(/,/, ""); print $4 }' "$work/run$i.txt")
        if ((${connect_errors:-0} > 0)); then
            echo "warning: $scheme, $connections connections, $length: $connect_errors connect" \
                 "errors; if wrk ran out of client ports, the run counted too few requests" >&2
        fi
        awk -v cpu="$(awk -v a="$before" -v b="$after" 'BEGIN { print b - a }')" '
            /^Requests\/sec/   { rps = $2 }
            /requests in /     { total = $1 }
            # Read errors are left out: with "Connection: close", wrk counts
            # a few when the close by the server races its next read.
            /Socket errors/    { gsub(/,/, ""); errors += $4 + $8 + $10 }
            /Non-2xx/          { errors += $NF }
            END { printf "%.0f %.1f %d\n", rps, (total > 0 ? cpu * 1e6 / total : 0), errors }
        ' "$work/run$i.txt"
    done | sort -n | awk -v m=$(((runs + 1) / 2)) 'NR == m'
}

# Formats "requests/s µs errors" as two table cells.
cells() {
    awk '{
        rps = $1 >= 10000 ? sprintf("%.0fk", $1 / 1000) : sprintf("%.1fk", $1 / 1000)
        printf "%s%s | %.1f", rps, ($3 > 0 ? " (" $3 " errors)" : ""), $2
    }' <<< "$1"
}

echo "## $(date -u +%Y-%m-%d): $("$binary" --version), $preset build, wrk"
echo
echo "- Machine: $(sysctl -n machdep.cpu.brand_string 2> /dev/null || uname -m)," \
     "$cores cores, $(uname -s) $(uname -r)"
echo "- Client: $(wrk --version 2>&1 | head -1 | sed 's/ Copyright.*//'), on the same machine," \
     "median of $runs runs of $duration ($close_duration for new connections)"
echo "- HTTPS: TLS 1.3, ECDSA P-256 certificate${SERVER_OPENSSL_CONF:+, server OpenSSL configuration $(basename "$SERVER_OPENSSL_CONF")}"
echo "- Load average at start: $(uptime | sed 's/.*load averages*: //')"
echo
echo "| Scenario | Loops | HTTP requests/s | HTTP server µs/request | HTTPS requests/s | HTTPS server µs/request |"
echo "|---|--:|--:|--:|--:|--:|"

# Runs one scenario by name: run_scenario NAME SCHEME.
run_scenario() {
    case $1 in
        keepalive) measure "$2" "$duration" 2 50 ;;
        pipelined) measure "$2" "$duration" 2 200 -s "$work/pipeline.lua" ;;
        close) measure "$2" "$close_duration" 4 100 -H "Connection: close" ;;
    esac
}
label() {
    case $1 in
        keepalive) echo "Keep-alive" ;;
        pipelined) echo "Pipelined ×16" ;;
        close) echo "New connection per request" ;;
    esac
}

count_scenarios=${#scenarios[@]}
for count in 1 "$loops"; do
    results=()
    for scheme in http https; do
        start_server "$scheme" "$count"
        for scenario in "${scenarios[@]}"; do
            results+=("$(run_scenario "$scenario" "$scheme")")
        done
        stop_server
    done
    for ((i = 0; i < count_scenarios; i++)); do
        echo "| $(label "${scenarios[$i]}") | $count | $(cells "${results[$i]}") |" \
             "$(cells "${results[$((i + count_scenarios))]}") |"
    done
done
