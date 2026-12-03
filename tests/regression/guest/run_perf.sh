#!/usr/bin/env bash
# Run L6 perftest on VM1 loopback. Server and client both run inside the guest.
# Env: RUN_ID, OUT, PERF_TIMEOUT_S
set -uo pipefail
RUN_ID="${RUN_ID:?RUN_ID required}"
OUT="${OUT:?OUT required}"
TIMEOUT="${PERF_TIMEOUT_S:-240}"
mkdir -p "$OUT"
SUMMARY="${OUT}/30-perf-summary.txt"
: > "$SUMMARY"

need() { command -v "$1" >/dev/null 2>&1; }
for t in ibv_rc_pingpong ib_send_bw ib_write_bw ib_read_bw ib_send_lat ib_write_lat ib_read_lat; do
    need "$t" || echo "PERF_MISSING ${t}" >> "$SUMMARY"
done

run_pingpong() { # n size
    local n="$1"
    local size="$2"
    local name="pingpong-n${n}-s${size}"
    local rc
    timeout "$TIMEOUT" ibv_rc_pingpong -d vrdma0 -g 0 -n "$n" -s "$size" > "/tmp/pp-srv-${n}-${size}.log" 2>&1 &
    local spid=$!
    sleep 2
    timeout "$TIMEOUT" ibv_rc_pingpong -d vrdma0 -g 0 -n "$n" -s "$size" 127.0.0.1 > "/tmp/pp-cli-${n}-${size}.log" 2>&1
    rc=$?
    sleep 1
    kill "$spid" 2>/dev/null || true
    {
        echo "CLIENT_RC=$rc"
        echo "---SERVER---"; cat "/tmp/pp-srv-${n}-${size}.log"
        echo "---CLIENT---"; cat "/tmp/pp-cli-${n}-${size}.log"
    } > "${OUT}/30-perf-${name}.log"
    echo "${name} rc=${rc}" >> "$SUMMARY"
}

run_bw() { # tool size n [suffix]
    local tool="$1"
    local size="$2"
    local n="$3"
    local suffix="${4:-}"
    local base="${tool#ib_}"
    local name="${base//_/-}-${size}${suffix}"
    local rc
    timeout "$TIMEOUT" "$tool" -d vrdma0 -x 0 -s "$size" -n "$n" -F --report_gbits > "/tmp/${tool}-srv-${size}.log" 2>&1 &
    local spid=$!
    sleep 2
    timeout "$TIMEOUT" "$tool" -d vrdma0 -x 0 -s "$size" -n "$n" -F --report_gbits 127.0.0.1 > "/tmp/${tool}-cli-${size}.log" 2>&1
    rc=$?
    sleep 1
    kill "$spid" 2>/dev/null || true
    {
        echo "CLIENT_RC=$rc"
        echo "---SERVER---"; cat "/tmp/${tool}-srv-${size}.log"
        echo "---CLIENT---"; cat "/tmp/${tool}-cli-${size}.log"
    } > "${OUT}/30-perf-${name}.log"
    echo "${name} rc=${rc}" >> "$SUMMARY"
}

run_lat() { # tool size n
    local tool="$1"
    local size="$2"
    local n="$3"
    local base="${tool#ib_}"
    local name="${base//_/-}-${size}"
    local rc
    timeout "$TIMEOUT" "$tool" -d vrdma0 -x 0 -s "$size" -n "$n" -F > "/tmp/${tool}-srv-${size}.log" 2>&1 &
    local spid=$!
    sleep 2
    timeout "$TIMEOUT" "$tool" -d vrdma0 -x 0 -s "$size" -n "$n" -F 127.0.0.1 > "/tmp/${tool}-cli-${size}.log" 2>&1
    rc=$?
    sleep 1
    kill "$spid" 2>/dev/null || true
    {
        echo "CLIENT_RC=$rc"
        echo "---SERVER---"; cat "/tmp/${tool}-srv-${size}.log"
        echo "---CLIENT---"; cat "/tmp/${tool}-cli-${size}.log"
    } > "${OUT}/30-perf-${name}.log"
    echo "${name} rc=${rc}" >> "$SUMMARY"
}

run_pingpong 1 4096
run_pingpong 1000 4096

for s in 64 4096 65536; do
    run_bw ib_send_bw "$s" 2000
    run_bw ib_write_bw "$s" 2000
    run_bw ib_read_bw "$s" 2000
done

for s in 64 4096; do
    run_lat ib_send_lat "$s" 1000
    run_lat ib_write_lat "$s" 1000
    run_lat ib_read_lat "$s" 1000
done

# Repeatability: 3 runs at 4096B SEND BW (PERF-08).
run_bw ib_send_bw 4096 2000 -run2
run_bw ib_send_bw 4096 2000 -run3

echo "=== perf summary ===" | tee -a "$SUMMARY"
grep -E "rc=" "$SUMMARY" >> "$SUMMARY.tmp" 2>/dev/null || true
if grep -q "PERF_MISSING" "$SUMMARY"; then exit 1; fi
exit 0
