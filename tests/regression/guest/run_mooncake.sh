#!/usr/bin/env bash
# L8 Mooncake integration on VM1 loopback (vrdma0).
# Env: RUN_ID, OUT (/ws/test-runs/<id>), SLICE (/ws/virtio_rdma_wholeproject),
#      MC_VENV (default $HOME/mcvenv, falls back to /home/ubuntu/mcvenv).
# Produces: 40-mooncake-te.log (MC-01), 41-mooncake-store.log (MC-02).
# Prints MC-01 PASS / MC-02 PASS markers; exit nonzero on failure.
set -uo pipefail
RUN_ID="${RUN_ID:?RUN_ID required}"
OUT="${OUT:?OUT required}"
SLICE="${SLICE:-/ws/virtio_rdma_wholeproject}"
MC_VENV="${MC_VENV:-$HOME/mcvenv}"
[ -x "$MC_VENV/bin/python" ] || MC_VENV="/home/ubuntu/mcvenv"

TE_LOG="${OUT}/40-mooncake-te.log"
STORE_LOG="${OUT}/41-mooncake-store.log"
mkdir -p "$OUT"
: > "$TE_LOG"
: > "$STORE_LOG"

META_PID=""; TARGET_PID=""; MASTER_PID=""
cleanup() {
    for p in $TARGET_PID $META_PID $MASTER_PID; do
        [ -n "$p" ] && kill "$p" 2>/dev/null || true
    done
    sleep 1
    for p in $TARGET_PID $META_PID $MASTER_PID; do
        [ -n "$p" ] && kill -9 "$p" 2>/dev/null || true
    done
}
trap cleanup EXIT

wait_pat() { # logfile pattern timeout_s
    local log="$1" pat="$2" timeout="${3:-60}" i
    for ((i = 0; i < timeout; i++)); do
        grep -q "$pat" "$log" 2>/dev/null && return 0
        sleep 1
    done
    return 1
}

echo "=== MC-01 TransferEngine RDMA ===" | tee -a "$TE_LOG"
# Stale addr/result files from a previous (possibly unprivileged) run would
# make the target/initiator crash with PermissionError; start clean.
rm -f /tmp/mc-target-addr.txt /tmp/mc-initiator-result.txt
if ! "$MC_VENV/bin/python" -c 'import mooncake' 2>>"$TE_LOG"; then
    echo "MC-01 FAIL mooncake import failed" | tee -a "$TE_LOG"
    exit 1
fi
if [ ! -x "$MC_VENV/bin/mooncake_master" ]; then
    echo "MC-01 FAIL mooncake_master missing" | tee -a "$TE_LOG"
    exit 1
fi

"$MC_VENV/bin/python" "$SLICE/scripts/mooncake-guest/mc-meta.py" >>"$TE_LOG" 2>&1 &
META_PID=$!
if ! wait_pat "$TE_LOG" "metadata server on 8080" 60; then
    echo "MC-01 FAIL meta server did not start" | tee -a "$TE_LOG"
    exit 1
fi

TARGET_SERVER_NAME=127.0.0.1:12345 MC_METADATA_SERVER=http://127.0.0.1:8080/metadata \
    PROTOCOL=rdma BUFFER_MB=64 \
    "$MC_VENV/bin/python" "$SLICE/scripts/mooncake-guest/mc-target.py" >>"$TE_LOG" 2>&1 &
TARGET_PID=$!
if ! wait_pat "$TE_LOG" "target ready" 60; then
    echo "MC-01 FAIL target did not start" | tee -a "$TE_LOG"
    exit 1
fi

if ! timeout 180 env TARGET_SERVER_NAME=127.0.0.1:12345 \
    INITIATOR_SERVER_NAME=127.0.0.1:12347 \
    MC_METADATA_SERVER=http://127.0.0.1:8080/metadata \
    PROTOCOL=rdma CIRCLE=10 \
    "$MC_VENV/bin/python" "$SLICE/scripts/mooncake-guest/mc-initiator.py" >>"$TE_LOG" 2>&1; then
    echo "MC-01 FAIL initiator rc!=0" | tee -a "$TE_LOG"
    exit 1
fi
if ! grep -q "fails=0" "$TE_LOG"; then
    echo "MC-01 FAIL no fails=0 in initiator output" | tee -a "$TE_LOG"
    exit 1
fi
echo "MC-01 PASS circles=10 fails=0" | tee -a "$TE_LOG"

kill "$TARGET_PID" 2>/dev/null || true; TARGET_PID=""
kill "$META_PID" 2>/dev/null || true; META_PID=""
sleep 2

echo "=== MC-02 Mooncake Store over vrdma0 ===" | tee -a "$STORE_LOG"
"$MC_VENV/bin/mooncake_master" --enable_http_metadata_server \
    --http_metadata_server_port 8081 --port 50051 >>"$STORE_LOG" 2>&1 &
MASTER_PID=$!
if ! wait_pat "$STORE_LOG" "HTTP metadata server started" 60; then
    echo "MC-02 FAIL master did not start" | tee -a "$STORE_LOG"
    exit 1
fi

if ! timeout 180 env DEVICE_NAME=vrdma0 PROTOCOL=rdma \
    MC_METADATA_SERVER=http://127.0.0.1:8081/metadata MC_MASTER=127.0.0.1:50051 \
    SEGMENT_MB=64 LOCAL_MB=64 \
    "$MC_VENV/bin/python" "$SLICE/scripts/mooncake-guest/mc-store-verify.py" >>"$STORE_LOG" 2>&1; then
    echo "MC-02 FAIL store verify rc!=0" | tee -a "$STORE_LOG"
    exit 1
fi
if ! grep -q "STORE_VERIFY_PASS" "$STORE_LOG"; then
    echo "MC-02 FAIL no STORE_VERIFY_PASS" | tee -a "$STORE_LOG"
    exit 1
fi
echo "MC-02 PASS STORE_VERIFY_PASS" | tee -a "$STORE_LOG"

kill "$MASTER_PID" 2>/dev/null || true; MASTER_PID=""
trap - EXIT
echo "mooncake L8 done" | tee -a "$STORE_LOG"
exit 0
