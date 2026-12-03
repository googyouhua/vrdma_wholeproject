#!/usr/bin/env bash
# ROB-07: host-side backend restart / recovery test (VM1 only).
# Baseline inline smoke -> stop backend1 -> restart backend1 (own log) ->
# direct recovery check -> if needed, VM1 reboot recovery.
# Env: EVIDENCE_DIR, RUN_ID (exported by run.sh or set manually).
# Writes all output to $EVIDENCE_DIR/92-rob07-backend-restart.log and prints
# the ROB-07 marker lines there. Exit 0 on PASS, 1 on FAIL.
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=../lib/common.sh
source "${SCRIPT_DIR}/../lib/common.sh"

EVIDENCE_DIR="${EVIDENCE_DIR:?EVIDENCE_DIR required}"
RUN_ID="${RUN_ID:?RUN_ID required}"
LOG="${EVIDENCE_DIR}/92-rob07-backend-restart.log"
RESTART_LOG="${EVIDENCE_DIR}/92-backend-restart.log"
mkdir -p "$EVIDENCE_DIR"
: > "$LOG"
: > "$RESTART_LOG"
exec >>"$LOG" 2>&1

mark() { echo "$@"; }
fail() { echo "ROB-07 FAIL $*"; exit 1; }

GUEST_BIN="/ws/test-runs/${RUN_ID}/bin/vrdma_inline_test"

# Inline smoke on VM1: regression build dir first, ~/tests fallback.
guest_smoke() {
    local out rc
    if ssh1 "test -x '${GUEST_BIN}'"; then
        out="$(ssh1 "sudo timeout 120 '${GUEST_BIN}' -d vrdma0 2>&1")"
        rc=$?
    else
        out="$(ssh1 'timeout 120 ~/tests/vrdma_inline_test -d vrdma0 2>&1')"
        rc=$?
    fi
    echo "$out" | tail -5
    echo "$out" | grep -E '^RESULT:' | tail -1
    return "$rc"
}

# Post-recovery kernel health: no vRDMA/IB-related Oops/BUG/Call Trace.
# Generic guest soft-lockups (e.g. snapd under host load) are environment noise,
# not a vRDMA failure; keep them out of the verdict but print them for context.
dmesg_vrdma_clean() {
    local bad noise
    bad="$(ssh1 "sudo dmesg 2>/dev/null | grep -E 'vrdma|ib_|rdma' | grep -E 'Oops|BUG:|Call Trace|general protection fault' | head -5")"
    if [ -n "$bad" ]; then
        echo "$bad"
        return 1
    fi
    noise="$(ssh1 "sudo dmesg 2>/dev/null | grep -E 'soft lockup|watchdog: BUG' | head -3")"
    [ -n "$noise" ] && echo "NOTE: unrelated guest watchdog noise: $noise"
    return 0
}

# PIDs of backend1 only (backend2 uses host2.sock).
backend1_pids() {
    local p cmd
    for p in $(pgrep -f '[v]host-rdma-host\.sock' 2>/dev/null); do
        cmd="$(tr '\0' ' ' < "/proc/$p/cmdline" 2>/dev/null)" || continue
        case "$cmd" in
        *"-s $BACKEND1_SOCK"*) echo "$p" ;;
        esac
    done
}

echo "=== ROB-07 backend restart/recovery $(date -u +%FT%TZ) ==="
echo "evidence=$EVIDENCE_DIR run=$RUN_ID"

# ---------- baseline ----------
echo "--- baseline ---"
if ! ssh1 'ibv_devinfo -d vrdma0'; then
    fail "baseline ibv_devinfo failed"
fi
if guest_smoke; then
    mark "ROB-07 BASELINE_SMOKE=OK"
else
    fail "baseline inline smoke failed"
fi

# ---------- stop backend1 ----------
echo "--- stopping backend1 ---"
mapfile -t B1PIDS < <(backend1_pids)
if [ -f "$EVIDENCE_DIR/.backend1.pid" ]; then
    read -r pidfile < "$EVIDENCE_DIR/.backend1.pid" || true
    if [ -n "${pidfile:-}" ] && kill -0 "$pidfile" 2>/dev/null; then
        B1PIDS=("$pidfile")
    fi
fi
echo "backend1 pids: ${B1PIDS[*]:-none}"
if [ "${#B1PIDS[@]}" -eq 0 ]; then
    fail "backend1 not running, nothing to restart"
fi
kill_pids TERM "${B1PIDS[@]}"
for _ in $(seq 1 30); do
    sleep 0.5
    mapfile -t B1PIDS < <(backend1_pids)
    [ "${#B1PIDS[@]}" -eq 0 ] && break
done
mapfile -t B1PIDS < <(backend1_pids)
if [ "${#B1PIDS[@]}" -gt 0 ]; then
    kill_pids KILL "${B1PIDS[@]}"; sleep 2
    mapfile -t B1PIDS < <(backend1_pids)
    [ "${#B1PIDS[@]}" -gt 0 ] && fail "backend1 would not die: ${B1PIDS[*]}"
fi
rm -f "$BACKEND1_SOCK"
echo "backend1 stopped"

# ---------- restart backend1 (same flags as start_backend1, own log) ----------
echo "--- restarting backend1 ---"
( nohup "$BACKEND_BIN" -l "$BACKEND1_CORES" --main-lcore "$BACKEND1_MAIN" -n 4 \
    --no-huge -m "$BACKEND1_MEM" --iova-mode=va --file-prefix="$BACKEND_FILE_PREFIX1" \
    --log-level=info -- -s "$BACKEND1_SOCK" --vrdma-mode v15 --fabric-backend tcp \
    -f "tcp-listen://0.0.0.0:${FABRIC_PORT}" --fabric-mtu 1500 \
    > "$RESTART_LOG" 2>&1 & echo $! > "${EVIDENCE_DIR}/.backend1.pid" )
for _ in $(seq 1 40); do
    grep -q "vhost-user rdma started" "$RESTART_LOG" 2>/dev/null && break
    sleep 0.5
done
if ! grep -q "vhost-user rdma started" "$RESTART_LOG" 2>/dev/null; then
    tail -20 "$RESTART_LOG" 2>/dev/null || true
    fail "restarted backend1 did not start"
fi
mark "ROB-07 BACKEND_RESTARTED=1"

# ---------- direct recovery ----------
echo "--- direct recovery attempt ---"
sleep 3
if ssh1 'ibv_devinfo -d vrdma0' && guest_smoke && dmesg_vrdma_clean; then
    mark "ROB-07 DIRECT_RECOVERY=1"
    mark "ROB-07 REBOOT_RECOVERY=na"
    mark "ROB-07 FINAL_SMOKE_RC=0"
    mark "ROB-07 DMESG_VRDM_CLEAN=1"
    mark "ROB-07 PASS"
    exit 0
fi
mark "ROB-07 DIRECT_RECOVERY=0"
echo "direct recovery failed; rebooting VM1"

# ---------- reboot recovery ----------
if [ -f "${EVIDENCE_DIR}/00-qemu-vm1.log" ]; then
    cp "${EVIDENCE_DIR}/00-qemu-vm1.log" "${EVIDENCE_DIR}/00-qemu-vm1-before-rob07.log" || true
fi
# Reboot VM1 ONLY. VM2 must keep running; killing it causes unrelated guest
# watchdog/soft-lockup noise and doubles the recovery time.
QEMU1_PID=""
[ -f "${EVIDENCE_DIR}/.qemu1.pid" ] && read -r QEMU1_PID < "${EVIDENCE_DIR}/.qemu1.pid" || true
if [ -z "$QEMU1_PID" ] || ! kill -0 "$QEMU1_PID" 2>/dev/null; then
    QEMU1_PID="$(pgrep -f 'guest\.log' | head -1 || true)"
fi
echo "qemu1 pid before poweroff: ${QEMU1_PID:-unknown}"
ssh1 'sudo poweroff' || true
for _ in $(seq 1 90); do
    if [ -n "$QEMU1_PID" ] && ! kill -0 "$QEMU1_PID" 2>/dev/null; then break; fi
    sleep 2
done
if [ -n "$QEMU1_PID" ] && kill -0 "$QEMU1_PID" 2>/dev/null; then
    echo "qemu1 $QEMU1_PID still alive after poweroff; killing VM1 only"
    kill_pids TERM "$QEMU1_PID"; sleep 2
    kill_pids KILL "$QEMU1_PID"
fi
sleep 2
start_vm1 || fail "VM1 did not boot after poweroff"
guest_mount_ws "$VM1_SSH_PORT" || fail "VM1 /ws mount failed after reboot"
ssh1 'lsmod | grep -q ^vrdma || sudo modprobe vrdma' || true
sleep 3
if ssh1 'ibv_devinfo -d vrdma0' && guest_smoke && dmesg_vrdma_clean; then
    mark "ROB-07 REBOOT_RECOVERY=1"
    mark "ROB-07 FINAL_SMOKE_RC=0"
    mark "ROB-07 DMESG_VRDM_CLEAN=1"
    mark "ROB-07 PASS"
    exit 0
fi
mark "ROB-07 REBOOT_RECOVERY=0"
fail "inline smoke failed even after VM1 reboot"
