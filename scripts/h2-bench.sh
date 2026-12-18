#!/usr/bin/env bash
# Measures HTTP/2 against HTTP/1.1 on the event loops, over plain TCP and
# TLS, and prints a Markdown table: requests/s, and the server's CPU time
# per request.
#
# Usage: scripts/h2-bench.sh [preset] [runs]
#   preset  CMake preset whose build to benchmark (default: release)
#   runs    runs per scenario; the median by throughput is reported
#           (default: 3)
#
# Environment (defaults in brackets): LOOPS [the number of cores],
# DURATION [8], in seconds.
#
# Needs wrk (brew install wrk) for HTTP/1.1, and h2load (brew install
# nghttp2) for HTTP/2: over plain TCP it starts with the preface (h2c with
# prior knowledge), over TLS it offers h2 through ALPN.
#
# As in scripts/wrk-bench.sh, every scenario runs with one loop, which makes
# the server the bottleneck, and with LOOPS loops, which shares the machine
# with the client. "Server µs/request" is the server's CPU time divided by
# the requests served.
#
# Scenarios, all with 50 connections:
# - HTTP/1.1 keep-alive (wrk): one request at a time on each connection.
# - HTTP/2, 1 stream (h2load -m 1): the same, as HTTP/2.
# - HTTP/2, 16 streams (h2load -m 16): 16 requests in flight on each
#   connection, as HTTP/2 allows and HTTP/1.1 can only do by pipelining.
set -euo pipefail

preset=${1:-release}
runs=${2:-3}
duration=${DURATION:-8}
cores=$(sysctl -n hw.ncpu 2> /dev/null || nproc)
loops=${LOOPS:-$cores}

binary="build/$preset/app/cpp_http_server"
if [[ ! -x $binary ]]; then
    echo "error: $binary not found; build it first: cmake --workflow --preset $preset" >&2
    exit 1
fi
command -v wrk > /dev/null || { echo "error: wrk not found (brew install wrk)" >&2; exit 1; }
command -v h2load > /dev/null || { echo "error: h2load not found (brew install nghttp2)" >&2; exit 1; }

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

# Starts the server: start_server SCHEME LOOPS. Sets `port`.
start_server() {
    local scheme=$1 count=$2 tls=()
    if [[ $scheme == https ]]; then
        tls=(--tls-cert "$work/cert/cert.pem" --tls-key "$work/cert/key.pem")
    fi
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

# Runs one client command `runs` times and prints "requests/s µs/request
# errors" for the median run. Arguments: the client (wrk or h2load), then
# its arguments.
measure() {
    local client=$1 i before after
    shift
    for ((i = 1; i <= runs; i++)); do
        before=$(cpu_seconds)
        "$client" "$@" > "$work/run$i.txt" 2>&1 || true
        after=$(cpu_seconds)
        awk -v cpu="$(awk -v a="$before" -v b="$after" 'BEGIN { print b - a }')" '
            # wrk
            /^Requests\/sec/   { rps = $2 }
            / requests in /    { total = $1 }
            /Socket errors/    { gsub(/,/, ""); errors += $4 + $8 + $10 }
            /Non-2xx/          { errors += $NF }
            # h2load: "finished in 8.00s, 123.45 req/s, ..." and
            # "requests: N total, N started, N done, N succeeded, F failed, E errored, T timeout"
            /^finished in/     { gsub(/,/, ""); rps = $4 }
            /^requests:/       { gsub(/,/, ""); total = $8; errors += $10 + $12 + $14 }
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

echo "## $(date -u +%Y-%m-%d): $("$binary" --version), $preset build, wrk and h2load"
echo
echo "- Machine: $(sysctl -n machdep.cpu.brand_string 2> /dev/null || uname -m)," \
     "$cores cores, $(uname -s) $(uname -r)"
echo "- Clients: $(wrk --version 2>&1 | head -1 | sed 's/ Copyright.*//'), $(h2load --version | head -1)," \
     "on the same machine, median of $runs runs of ${duration}s"
echo "- HTTPS: TLS 1.3, ECDSA P-256 certificate"
echo "- Load average at start: $(uptime | sed 's/.*load averages*: //')"
echo
echo "| Scenario | Loops | HTTP requests/s | HTTP server µs/request | HTTPS requests/s | HTTPS server µs/request |"
echo "|---|--:|--:|--:|--:|--:|"

for count in 1 "$loops"; do
    results=()
    for scheme in http https; do
        start_server "$scheme" "$count"
        url="$scheme://127.0.0.1:$port/hello/bench"
        results+=("$(measure wrk -t 2 -c 50 -d "${duration}s" "$url")")
        results+=("$(measure h2load -t 2 -c 50 -m 1 -D "$duration" "$url")")
        results+=("$(measure h2load -t 2 -c 50 -m 16 -D "$duration" "$url")")
        stop_server
    done
    labels=("HTTP/1.1 keep-alive" "HTTP/2, 1 stream" "HTTP/2, 16 streams")
    for i in 0 1 2; do
        echo "| ${labels[$i]} | $count | $(cells "${results[$i]}") | $(cells "${results[$((i + 3))]}") |"
    done
done
