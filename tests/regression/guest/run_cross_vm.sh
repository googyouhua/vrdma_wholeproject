#!/usr/bin/env bash
# Run L5 cross-VM tests for one role.
# Env: RUN_ID, OUT, ROLE=vm1|vm2, EXCHANGE=/ws/exchange, TIMEOUT
set -uo pipefail
RUN_ID="${RUN_ID:?RUN_ID required}"
OUT="${OUT:?OUT required}"
ROLE="${ROLE:?ROLE required}"
EXCHANGE="${EXCHANGE:-/ws/exchange}"
TIMEOUT="${CROSS_VM_TIMEOUT_S:-180}"
BIN="${OUT}/bin"
mkdir -p "$OUT" "$EXCHANGE"

case "$ROLE" in
vm1) LOG_CROSS="20-cross-vm-vm1.log"; LOG_SRQ="22-srq-net-vm1.log" ;;
vm2) LOG_CROSS="21-cross-vm-vm2.log"; LOG_SRQ="23-srq-net-vm2.log" ;;
*) echo "bad ROLE=$ROLE" >&2; exit 2 ;;
esac

clean_exchange() {
    # Only remove this role's stale files. The host removes both sides once before
    # launching the pair; removing the peer's file here would race the handshake.
    rm -f "$EXCHANGE/${ROLE}.info" "$EXCHANGE/${ROLE}.ready" "$EXCHANGE/${ROLE}.done" 2>/dev/null || true
}

if [ ! -x "${BIN}/vrdma_cross_vm_test" ]; then
    echo "FAIL: NET-02 [${ROLE}] vrdma_cross_vm_test binary missing" > "${OUT}/${LOG_CROSS}"
    echo "RESULT: 0/1 PASS (0 skipped)" >> "${OUT}/${LOG_CROSS}"
else
    clean_exchange
    timeout "$TIMEOUT" "${BIN}/vrdma_cross_vm_test" --role "$ROLE" --dir "$EXCHANGE" \
        > "${OUT}/${LOG_CROSS}" 2>&1
    echo "cross_vm role=${ROLE} rc=$?" >> "${OUT}/cross-vm-summary.txt"
fi

if [ ! -x "${BIN}/vrdma_srq_net_test" ]; then
    echo "SKIP: [${ROLE}] vrdma_srq_net binary missing" > "${OUT}/${LOG_SRQ}"
    echo "RESULT: [${ROLE}] 0/1 PASS (1 skipped)" >> "${OUT}/${LOG_SRQ}"
else
    clean_exchange
    timeout "$TIMEOUT" "${BIN}/vrdma_srq_net_test" --role "$ROLE" --dir "$EXCHANGE" \
        > "${OUT}/${LOG_SRQ}" 2>&1
    echo "srq_net role=${ROLE} rc=$?" >> "${OUT}/cross-vm-summary.txt"
fi
exit 0
