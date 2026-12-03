#!/usr/bin/env bash
# L7 lifecycle: module unload/reload, device reprobe, dmesg scan, inline smoke.
# Env: RUN_ID, OUT
set -uo pipefail
RUN_ID="${RUN_ID:?RUN_ID required}"
OUT="${OUT:?OUT required}"
BIN="${OUT}/bin"
mkdir -p "$OUT"
LOG="${OUT}/90-module-reload.log"
: > "$LOG"

echo "=== module reload start $(date -u +%FT%TZ) ===" | tee -a "$LOG"
echo "--- before ---" | tee -a "$LOG"
sudo dmesg 2>/dev/null | tail -20 >> "$LOG"
lsmod | grep '^vrdma' >> "$LOG" 2>&1 || true

echo "--- modprobe -r ---" | tee -a "$LOG"
if timeout 180 sudo modprobe -r vrdma >> "$LOG" 2>&1; then
    echo "RMOD_OK" | tee -a "$LOG"
else
    echo "RMOD_FAIL" | tee -a "$LOG"
fi

echo "--- modprobe ---" | tee -a "$LOG"
if timeout 60 sudo modprobe vrdma >> "$LOG" 2>&1; then
    echo "INSMOD_OK" | tee -a "$LOG"
else
    echo "INSMOD_FAIL" | tee -a "$LOG"
fi

for i in $(seq 1 20); do
    if ibv_devinfo -d vrdma0 >/dev/null 2>&1; then break; fi
    sleep 1
done

echo "--- after devinfo ---" | tee -a "$LOG"
ibv_devinfo -d vrdma0 >> "$LOG" 2>&1 || true
lsmod | grep '^vrdma' >> "$LOG" 2>&1 || true

echo "--- inline smoke ---" | tee -a "$LOG"
if [ -x "${BIN}/vrdma_inline_test" ]; then
    timeout 180 "${BIN}/vrdma_inline_test" -d vrdma0 > "${OUT}/90-inline-smoke.log" 2>&1
    rc=$?
    echo "SMOKE_RC=${rc}" | tee -a "$LOG"
    tail -3 "${OUT}/90-inline-smoke.log" >> "$LOG"
else
    echo "SMOKE_SKIP binary missing" | tee -a "$LOG"
fi

echo "--- dmesg after ---" | tee -a "$LOG"
sudo dmesg 2>/dev/null | tail -120 > "${OUT}/90-guest-dmesg-after.log"
echo "oops=$(grep -ciE 'Oops|BUG:|Call Trace|general protection fault' "${OUT}/90-guest-dmesg-after.log" || true)" | tee -a "$LOG"
echo "=== module reload end ===" | tee -a "$LOG"
exit 0
