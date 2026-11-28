#!/usr/bin/env bash
# SRQ ATDD smoke — static proof of gap, no HW required.
# Paths are absolute per task constraints.
set -u
ROOT="/root/virtio-rdma/mooncake_rdma/rdma/virtio_rdma_wholeproject"
KQP="$ROOT/components/kernel/drivers/infiniband/hw/virtio/vrdma_qp.c"
KIB="$ROOT/components/kernel/drivers/infiniband/hw/virtio/vrdma_ib.c"
KDEV="$ROOT/components/kernel/drivers/infiniband/hw/virtio/vrdma_dev.c"
KAPI="$ROOT/components/kernel/drivers/infiniband/hw/virtio/vrdma_dev_api.h"
PROV="$ROOT/components/rdma-core/providers/virtio/virtio_rdma.c"
CTRL="$ROOT/components/dpdk/app/vhost-rdma-v15/rdma_ctrl.c"
COMM="$ROOT/components/dpdk/app/vhost-rdma-v15/rdma_common.h"
QEMU="$ROOT/components/qemu/hw/rdma/rdma_backend.c"

pass=0; fail=0
check() { # $1=name $2=command...
  desc="$1"; shift
  if eval "$@" >/dev/null 2>&1; then
    echo "PASS: $desc"; pass=$((pass+1))
  else
    echo "FAIL: $desc"; fail=$((fail+1))
  fi
}
check_neg() { # expect pattern ABSENT->today that means gap proven; report FAIL
  desc="$1"; pattern="$2"; file="$3"
  if grep -q -- "$pattern" "$file" 2>/dev/null; then
    echo "PASS: $desc"
    pass=$((pass+1))
  else
    echo "FAIL: $desc (pattern '$pattern' not found in $(basename "$file"))"
    fail=$((fail+1))
  fi
}

echo "=== SRQ ATDD smoke (expect ALL FAIL today = gap proven) ==="
echo "root=$ROOT"
echo
check_neg "AC1 kernel vrdma_create_srq exists" "vrdma_create_srq" "$KQP"
check_neg "AC1 ib_device_ops.create_srq wired" "\.create_srq" "$KIB"
check_neg "AC1 rdma-core .create_srq wired (uncommented)" "^\s*\.create_srq" "$PROV"
check_neg "AC1 DPDK CREATE_SRQ cmd" "CREATE_SRQ" "$COMM"
check_neg "AC2 provider .modify_srq" "^\s*\.modify_srq" "$PROV"
check_neg "AC3 provider .query_srq" "^\s*\.query_srq" "$PROV"
check_neg "AC4 provider .destroy_srq" "^\s*\.destroy_srq" "$PROV"
check_neg "AC5 provider .post_srq_recv" "^\s*\.post_srq_recv" "$PROV"
echo
echo "--- AC6 negative path (current reject) ---"
if grep -q "SRQ is not supported" "$KQP" && grep -q "EOPNOTSUPP" "$KQP"; then
  echo "FAIL: AC6 vrdma_create_qp rejects attr->srq with -EOPNOTSUPP (gap proven)"
  fail=$((fail+1))
else
  echo "PASS: AC6 vrdma_create_qp no longer rejects SRQ"
  pass=$((pass+1))
fi
echo
echo "--- AC7/AC8 placeholders ---"
if grep -q "SRQ not supported" "$KDEV"; then
  echo "FAIL: AC7/AC8 vrdma_dev.c marks SRQ not supported (gap proven)"
  fail=$((fail+1))
else
  echo "PASS: AC7/AC8 vrdma_dev.c no longer marks SRQ unsupported"
  pass=$((pass+1))
fi
if grep -q "rdma_backend_create_srq" "$QEMU"; then
  echo "INFO: QEMU reference rdma_backend_create_srq exists (expected behaviour model)"
else
  echo "INFO: QEMU reference missing (unexpected)"
fi
echo
echo "--- runtime probe (no HW expected) ---"
if [ -d /sys/class/infiniband ] && ls /sys/class/infiniband >/dev/null 2>&1; then
  echo "INFO: RDMA devices present: $(ls /sys/class/infiniband 2>/dev/null | tr '\n' ' ')"
else
  echo "INFO: no /sys/class/infiniband — hardware path skipped, static checks are the verdict"
fi
echo
echo "=== summary: PASS=$pass FAIL=$fail ==="
if [ "$fail" -gt 0 ]; then
  echo "RESULT: RED — SRQ unsupported (gap proven). Dev must implement AC1-AC8 to turn green."
  exit 1
else
  echo "RESULT: GREEN — SRQ paths present."
  exit 0
fi
