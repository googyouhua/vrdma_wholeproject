#!/usr/bin/env bash
# Build all vRDMA C tests inside the guest.
# Env: RUN_ID, OUT (e.g. /ws/test-runs/<id>), SLICE (/ws/virtio_rdma_wholeproject)
set -uo pipefail
RUN_ID="${RUN_ID:?RUN_ID required}"
OUT="${OUT:?OUT required}"
SLICE="${SLICE:-/ws/virtio_rdma_wholeproject}"
BIN="${OUT}/bin"
mkdir -p "$BIN" "$OUT"
BUILD_LOG="${OUT}/04-build.log"
: > "$BUILD_LOG"

echo "=== build start $(date -u +%FT%TZ) ===" | tee -a "$BUILD_LOG"
cp -a "${SLICE}/tests/"*.c "$BIN"/ 2>/dev/null || {
    echo "BUILD_FAIL: no test sources under ${SLICE}/tests" | tee -a "$BUILD_LOG"
    exit 1
}

rc=0
for src in "$BIN"/*.c; do
    name="$(basename "$src" .c)"
    if gcc -O2 -Wall -Wextra -o "${BIN}/${name}" "$src" -libverbs >> "$BUILD_LOG" 2>&1; then
        echo "BUILD_OK ${name}" | tee -a "$BUILD_LOG"
    else
        echo "BUILD_FAIL ${name}" | tee -a "$BUILD_LOG"
        rc=1
    fi
done
echo "=== build end rc=${rc} ===" | tee -a "$BUILD_LOG"
exit "$rc"
