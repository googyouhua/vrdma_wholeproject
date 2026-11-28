#!/usr/bin/env python3
"""SRQ ATDD acceptance tests (RED phase) — prove current gap, no HW required.

Working dir : /root/virtio-rdma/mooncake_rdma/rdma/virtio_rdma_wholeproject
Scope       : static symbol/command presence + negative-path checks.
              Each test asserts what *should* exist after /bmad SRQ support.
              Today every test MUST FAIL, proving SRQ is unsupported.

Acceptance criteria (8):
  AC1 create_srq    — kernel vrdma_create_srq + ib_device_ops.create_srq
                      + rdma-core .create_srq + CTRL CREATE_SRQ + ABI
  AC2 modify_srq    — kernel vrdma_modify_srq + provider .modify_srq
  AC3 query_srq     — kernel vrdma_query_srq  + provider .query_srq
  AC4 destroy_srq   — kernel vrdma_destroy_srq + provider .destroy_srq
  AC5 post_srq_recv — kernel vrdma_post_srq_recv + provider .post_srq_recv
  AC6 QP binds SRQ  — vrdma_create_qp accepts attr->srq (no -EOPNOTSUPP)
                      + provider create_qp honours srq
  AC7 multi-QP share one SRQ — backend allows N QPs -> same SRQ
                      (srq_tbl / refcount / CREATE_QP carries srq handle)
  AC8 SRQ limit event — srq_limit arm + IBV_SRQ_LIMIT / async event path

Run:
  python3 tests/srq_atdd_srq.py -v
  pytest tests/srq_atdd_srq.py -v   (if pytest available)

Exit code != 0 today = gap proven (expected RED).
Exit code == 0 after dev lands SRQ = acceptance met (GREEN).
"""
import os
import re
import sys
import unittest

ROOT = "/root/virtio-rdma/mooncake_rdma/rdma/virtio_rdma_wholeproject"

KERNEL_QP = os.path.join(
    ROOT, "components/kernel/drivers/infiniband/hw/virtio/vrdma_qp.c")
KERNEL_IB = os.path.join(
    ROOT, "components/kernel/drivers/infiniband/hw/virtio/vrdma_ib.c")
KERNEL_DEV = os.path.join(
    ROOT, "components/kernel/drivers/infiniband/hw/virtio/vrdma_dev.c")
KERNEL_API = os.path.join(
    ROOT, "components/kernel/drivers/infiniband/hw/virtio/vrdma_dev_api.h")
KERNEL_ABI = os.path.join(
    ROOT, "components/kernel/drivers/infiniband/hw/virtio/vrdma_abi.h")
PROVIDER = os.path.join(
    ROOT, "components/rdma-core/providers/virtio/virtio_rdma.c")
DPDK_CTRL = os.path.join(
    ROOT, "components/dpdk/app/vhost-rdma-v15/rdma_ctrl.c")
DPDK_COMMON = os.path.join(
    ROOT, "components/dpdk/app/vhost-rdma-v15/rdma_common.h")
QEMU_BACKEND = os.path.join(
    ROOT, "components/qemu/hw/rdma/rdma_backend.c")


def read(path):
    with open(path, "r", errors="replace") as f:
        return f.read()


def has_uncommented(path, pattern):
    """True if a non-comment line matches pattern."""
    rx = re.compile(pattern)
    with open(path, errors="replace") as f:
        for line in f:
            s = line.strip()
            if s.startswith("//") or s.startswith("#"):
                continue
            # strip trailing // comments naively for ops-table lines
            code = line.split("//")[0]
            if rx.search(code):
                return True
    return False


class SrqAtdd(unittest.TestCase):
    maxDiff = 4096

    def test_AC1_create_srq(self):
        """AC1: create_srq path exists end-to-end."""
        missing = []
        if not has_uncommented(KERNEL_QP, r"\b(vrdma_create_srq|create_srq)\b"):
            missing.append("kernel vrdma_qp.c: no vrdma_create_srq")
        if not has_uncommented(KERNEL_IB, r"\.create_srq\s*="):
            missing.append("kernel vrdma_ib.c: ib_device_ops.create_srq missing")
        if not has_uncommented(PROVIDER, r"^\s*\.create_srq\s*="):
            missing.append("rdma-core virtio_rdma.c: .create_srq still commented")
        if not has_uncommented(DPDK_CTRL, r"CREATE_SRQ|create_srq"):
            missing.append("dpdk rdma_ctrl.c: no CREATE_SRQ handler")
        if not has_uncommented(DPDK_COMMON, r"CREATE_SRQ|create_srq"):
            missing.append("dpdk rdma_common.h: no CREATE_SRQ cmd enum")
        if not has_uncommented(KERNEL_API, r"CREATE_SRQ|create_srq|srq"):
            # case-insensitive fallback: any srq token in API header
            blob = read(KERNEL_API).lower()
            if "srq" not in blob:
                missing.append("kernel vrdma_dev_api.h: no SRQ cmd/structs")
        self.assertEqual([], missing,
                         "AC1 create_srq gap:\n- " + "\n- ".join(missing))

    def test_AC2_modify_srq(self):
        """AC2: modify_srq path exists."""
        missing = []
        if not has_uncommented(KERNEL_QP, r"\b(vrdma_modify_srq|modify_srq)\b"):
            missing.append("kernel: no vrdma_modify_srq")
        if not has_uncommented(KERNEL_IB, r"\.modify_srq\s*="):
            missing.append("kernel ib_device_ops.modify_srq missing")
        if not has_uncommented(PROVIDER, r"^\s*\.modify_srq\s*="):
            missing.append("rdma-core: .modify_srq still commented")
        if not has_uncommented(DPDK_CTRL, r"MODIFY_SRQ|modify_srq"):
            missing.append("dpdk rdma_ctrl.c: no MODIFY_SRQ handler")
        self.assertEqual([], missing,
                         "AC2 modify_srq gap:\n- " + "\n- ".join(missing))

    def test_AC3_query_srq(self):
        """AC3: query_srq path exists."""
        missing = []
        if not has_uncommented(KERNEL_QP, r"\b(vrdma_query_srq|query_srq)\b"):
            missing.append("kernel: no vrdma_query_srq")
        if not has_uncommented(KERNEL_IB, r"\.query_srq\s*="):
            missing.append("kernel ib_device_ops.query_srq missing")
        if not has_uncommented(PROVIDER, r"^\s*\.query_srq\s*="):
            missing.append("rdma-core: .query_srq still commented")
        if not has_uncommented(DPDK_CTRL, r"QUERY_SRQ|query_srq"):
            missing.append("dpdk rdma_ctrl.c: no QUERY_SRQ handler")
        self.assertEqual([], missing,
                         "AC3 query_srq gap:\n- " + "\n- ".join(missing))

    def test_AC4_destroy_srq(self):
        """AC4: destroy_srq path exists."""
        missing = []
        if not has_uncommented(KERNEL_QP, r"\b(vrdma_destroy_srq|destroy_srq)\b"):
            missing.append("kernel: no vrdma_destroy_srq")
        if not has_uncommented(KERNEL_IB, r"\.destroy_srq\s*="):
            missing.append("kernel ib_device_ops.destroy_srq missing")
        if not has_uncommented(PROVIDER, r"^\s*\.destroy_srq\s*="):
            missing.append("rdma-core: .destroy_srq still commented")
        if not has_uncommented(DPDK_CTRL, r"DESTROY_SRQ|destroy_srq"):
            missing.append("dpdk rdma_ctrl.c: no DESTROY_SRQ handler")
        self.assertEqual([], missing,
                         "AC4 destroy_srq gap:\n- " + "\n- ".join(missing))

    def test_AC5_post_srq_recv(self):
        """AC5: post_srq_recv path exists."""
        missing = []
        if not has_uncommented(KERNEL_QP, r"\b(vrdma_post_srq_recv|post_srq_recv)\b"):
            missing.append("kernel: no vrdma_post_srq_recv")
        if not has_uncommented(KERNEL_IB, r"\.post_srq_recv\s*="):
            missing.append("kernel ib_device_ops.post_srq_recv missing")
        if not has_uncommented(PROVIDER, r"^\s*\.post_srq_recv\s*="):
            missing.append("rdma-core: .post_srq_recv still commented")
        self.assertEqual([], missing,
                         "AC5 post_srq_recv gap:\n- " + "\n- ".join(missing))

    def test_AC6_qp_binds_srq(self):
        """AC6: QP creation accepts attr->srq (no EOPNOTSUPP reject)."""
        blob = read(KERNEL_QP)
        # Current code explicitly rejects SRQ — that is the gap.
        rejects = ("attr->srq" in blob and "EOPNOTSUPP" in blob
                   and "SRQ is not supported" in blob)
        self.assertFalse(
            rejects,
            "AC6 gap: vrdma_create_qp still rejects attr->srq "
            "with -EOPNOTSUPP ('SRQ is not supported'). "
            "Expected: QP binds SRQ handle and forwards it in CREATE_QP.")

    def test_AC7_multi_qp_share_one_srq(self):
        """AC7: N QPs can share one SRQ (shared recv queue semantics)."""
        missing = []
        # Kernel CREATE_QP must carry an SRQ handle / shared-RQ reference.
        api = read(KERNEL_API).lower()
        if "srq" not in api:
            missing.append("kernel vrdma_dev_api.h: CREATE_QP carries no SRQ handle")
        qp_blob = read(KERNEL_QP)
        if "srq" not in qp_blob.lower() or "EOPNOTSUPP" in qp_blob:
            # only acceptable if srq is plumbed, not rejected
            if "SRQ is not supported" in qp_blob:
                missing.append("kernel vrdma_qp.c: SRQ rejected, sharing impossible")
        ctrl = read(DPDK_CTRL)
        if "SRQ" not in ctrl and "srq" not in ctrl:
            missing.append("dpdk rdma_ctrl.c: no SRQ state (cannot share one SRQ across QPs)")
        # Reference: QEMU rdma_backend_create_srq exists and supports
        # qp->is_srq binding — DPDK/backend must mirror it.
        qemu = read(QEMU_BACKEND)
        self.assertIn("rdma_backend_create_srq", qemu,
                      "precondition broken: QEMU reference lost rdma_backend_create_srq")
        self.assertEqual([], missing,
                         "AC7 shared-SRQ gap:\n- " + "\n- ".join(missing))

    def test_AC8_srq_limit_event(self):
        """AC8: SRQ limit arm + limit-reached event path."""
        missing = []
        # Any of: srq_limit field, IBV_SRQ_LIMIT mask, SRQ_LIMIT event,
        # max_srq / max_srq_wr / max_srq_sge device attrs wired (not placeholder).
        kernel_all = ""
        for p in (KERNEL_QP, KERNEL_IB, KERNEL_DEV, KERNEL_API):
            kernel_all += read(p) + "\n"
        if "srq_limit" not in kernel_all.lower():
            missing.append("kernel: no srq_limit arm path")
        if "max_srq" not in kernel_all.lower():
            missing.append("kernel: no max_srq* device attrs (max_srq_sge is placeholder)")
        if "SRQ_LIMIT" not in kernel_all and "srq_limit" not in read(DPDK_CTRL).lower():
            missing.append("backend: no SRQ_LIMIT event handling")
        # vrdma_dev.c:75 currently marks max_srq_sge as placeholder.
        dev = read(KERNEL_DEV)
        if "unless SRQ supported" in dev or "SRQ not supported" in dev:
            missing.append("kernel vrdma_dev.c: SRQ explicitly marked unsupported")
        self.assertEqual([], missing,
                         "AC8 srq-limit gap:\n- " + "\n- ".join(missing))


if __name__ == "__main__":
    unittest.main(verbosity=2)
