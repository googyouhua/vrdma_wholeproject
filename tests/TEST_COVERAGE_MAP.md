# vRDMA Test Coverage Map

Source of IDs: `/root/rdma/test-evidence/test_all/TEST_LIST_TEMPLATE.md`.
Binaries built with `gcc -O2 -Wall -Wextra -o <name> <name>.c -libverbs`.

| ID | Target | Responsible file / function | Notes |
|---|---|---|---|
| ENV-01 | Guest module loaded, version | execution harness (`guest-info.sh`) | shell evidence, not a C test |
| ENV-02 | Provider installed, ABI match | execution harness (`guest-info.sh`) | `ibv_devinfo`, sha256 |
| ENV-03 | Device enumerable | execution harness (`guest-info.sh`) | |
| ENV-04 | Port ACTIVE, MTU/GID | `tests/vrdma_control_plane_test.c` (CTL-02/CTL-03) | harness also records `guest-info.sh` |
| ENV-05 | Backend started | execution harness (`host-run.log`) | |
| ENV-06 | QEMU device enumerated | execution harness (`guest-info.sh`) | |
| ENV-07 | Provenance | execution harness (`provenance.log`) | |
| ENV-08 | Pre-test dmesg clean | execution harness (`guest-info.sh`) | |
| ENV-09 | Backend no WQE errors | execution harness (`backend-summary.txt`) | |
| ENV-10 | Post-test dmesg clean | execution harness (`guest-dmesg-after.log`) | |
| CTL-01 | query_device caps | `tests/vrdma_control_plane_test.c` main, CTL-01 block | asserts max_qp/cq/pd/mr/srq/wr/sge/cqe > 0 |
| CTL-02 | query_port | `tests/vrdma_control_plane_test.c` CTL-02 block | ACTIVE, mtu>=1024, gid_tbl_len>0 |
| CTL-03 | query_gid / query_pkey | `tests/vrdma_control_plane_test.c` CTL-03 block | index 0, raw print |
| CTL-04 | PD alloc/free x8 | `tests/vrdma_control_plane_test.c` CTL-04 block | |
| CTL-05 | MR reg/dereg | `tests/vrdma_control_plane_test.c` CTL-05 block | 4K/1M/unaligned +1/+3, LW/RW/RR perms, lkey/rkey checks |
| CTL-06 | CQ create/destroy/empty poll | `tests/vrdma_control_plane_test.c` CTL-06 block | depths 16/256/1024, poll==0 |
| CTL-07 | RC QP lifecycle | `tests/vrdma_control_plane_test.c` CTL-07 block | create→INIT→RTR→RTS→RESET→destroy, query after each |
| CTL-08 | Illegal INIT→RTS rejected | `tests/vrdma_control_plane_test.c` CTL-08 block | expects non-zero rc, records errno |
| CTL-09 | Capacity validation | `tests/vrdma_control_plane_test.c` CTL-09 block | oversize wr/sge rejected-or-clamped; inline 1M rejected-or-clamped ≤1024 |
| CTL-10 | AH create/destroy | `tests/vrdma_control_plane_test.c` CTL-10 block | GRH is_global=1 |
| CTL-11 | SRQ lifecycle | `tests/vrdma_srq_test.c` (existing, not rewritten) | create/query/modify/destroy |
| CTL-12 | Multi-QP SRQ bind | `tests/vrdma_srq_test.c` + `tests/vrdma_srq_stress_test.c` (existing) | 4/8/16 QP, busy-destroy EBUSY |
| CTL-13 | Resource scale | `tests/vrdma_resource_test.c` CTL-13 block | 64 QP + 256 MR + 64 CQ, timed |
| CTL-14 | Multi-context / reopen | `tests/vrdma_resource_test.c` CTL-14 block | 4 contexts, close, reopen+requery |
| CTL-15 | UD/UC probe | `tests/vrdma_control_plane_test.c` CTL-15 block | create only, SKIP on EOPNOTSUPP, no datapath |
| DP-01 | SEND size sweep | `tests/vrdma_datapath_test.c` DP-01 block | 0/1/16/64/256/1K/4K/16K/64K/256K/1M, rejects recorded as SKIP |
| DP-02 | Content + WC fields | `tests/vrdma_datapath_test.c` DP-02 block | pattern, wr_id, status, opcode, qp_num, byte_len |
| DP-03 | SEND_WITH_IMM | `tests/vrdma_datapath_test.c` DP-03 block | 0 / 0x12345678 / 0xFFFFFFFF, WITH_IMM flag |
| DP-04 | RDMA_WRITE | `tests/vrdma_datapath_test.c` DP-04 block | 4/64/4096/65536, remote compare |
| DP-05 | WRITE_WITH_IMM | `tests/vrdma_datapath_test.c` DP-05 block | content + imm |
| DP-06 | RDMA_READ | `tests/vrdma_datapath_test.c` DP-06 block | 4/64/4096/65536, local compare |
| DP-07 | Multi-SGE | `tests/vrdma_datapath_test.c` DP-07 block | 2x300, 4x1000 concatenated |
| DP-08 | Unaligned | `tests/vrdma_datapath_test.c` DP-08 block | +1/+3/+7, 4K SEND+WRITE |
| DP-09 | Zero-length | `tests/vrdma_datapath_test.c` DP-09 block | SEND/WRITE/READ; reject → SKIP with errno |
| DP-10 | Unsignaled+signaled | `tests/vrdma_datapath_test.c` DP-10 block | 32 unsignaled + 1 signaled, exactly 1 CQE |
| DP-11 | CQ batch poll | `tests/vrdma_datapath_test.c` DP-11 block | 64 sends, 16-entry poll array, wr_id set |
| DP-12 | No-recv SEND (RNR) | `tests/vrdma_datapath_test.c` DP-12 block | rnr_retry=0, error-or-stall, then `pair_recover` + resend |
| DP-13 | Bad rkey | `tests/vrdma_datapath_test.c` DP-13 block | expects error CQE, then recover |
| DP-14 | OOR remote addr | `tests/vrdma_datapath_test.c` DP-14 block | expects error CQE, then recover |
| DP-15 | QP error recovery | `tests/vrdma_datapath_test.c` DP-15 block | RESET→INIT→RTR→RTS, query RESET, resend |
| DP-16 | Completion ordering | `tests/vrdma_datapath_test.c` DP-16 block | 100 sequential, order + wr_id |
| DP-17 | Multi-QP concurrency | `tests/vrdma_datapath_test.c` DP-17 block | 8 pairs x 100 msgs |
| DP-18 | Stress | `tests/vrdma_datapath_test.c` DP-18 block | 1000 x 4KB, reports msg/s |
| DP-19 | Non-inline reuse | `tests/vrdma_datapath_test.c` DP-19 block | documents copy/no-copy, FAIL only on corruption |
| DP-20 | Imm boundaries | `tests/vrdma_datapath_test.c` DP-20 block | 0 and 0xFFFFFFFF |
| INL-01..INL-10 | Inline | `tests/vrdma_inline_test.c` (existing, referenced only) | not rewritten per instructions |
| SRQ-01..SRQ-12 | SRQ | `tests/vrdma_srq_test.c`, `tests/vrdma_srq_stress_test.c` (existing) | not rewritten per instructions |
| NET-01 | Both VMs online | execution harness (`host-run.log`) | |
| NET-02 | QP info exchange | `tests/vrdma_cross_vm_test.c` NET-02 block | `/ws/exchange`-style `--dir` files, 30s handshake |
| NET-03 | Cross-VM SEND/RECV | `tests/vrdma_cross_vm_test.c` NET-03 block | 64/256/1500/4096/16384/60000 both directions, barrier-synced |
| NET-04 | Cross-VM WRITE | `tests/vrdma_cross_vm_test.c` NET-04 block | 4K/64K + content verify |
| NET-05 | Cross-VM READ | `tests/vrdma_cross_vm_test.c` NET-05 block | 4K/64K + content verify |
| NET-06 | Cross-VM SRQ | `tests/vrdma_srq_net_test.c` (existing) | not rewritten per instructions |
| NET-07 | Cross-VM multi-QP | `tests/vrdma_cross_vm_test.c` NET-07 block | 2 QPs, 8 interleaved msgs each direction |
| NET-08 | Cross-VM stability | `tests/vrdma_cross_vm_test.c` NET-08 block | 100-round bidirectional (2x50 batches) |
| NET-09 | Content integrity | `tests/vrdma_cross_vm_test.c` NET-09 block | global mismatch counter, 0 required |
| NET-10 | Backend error-free | execution harness (`backend-summary.txt`) | |
| PERF-01..PERF-08 | Perftest | execution harness (`vrdma_perf_suite.sh` + `ibv_rc_pingpong`) | not a C test |
| ROB-01 | Module unload/reload | execution harness via shell (`modprobe -r/-l vrdma`) | deliberately NOT in C test per instructions |
| ROB-02 | No kernel Oops | execution harness (`guest-dmesg-after.log`) | |
| ROB-03 | VM reboot recovery | execution harness (`host-run.log`) | |
| ROB-04 | QP create/destroy loop | `tests/vrdma_resource_test.c` ROB-04 block | 100 cycles, timed |
| ROB-05 | Multi-process | `tests/vrdma_robustness_test.c` ROB-05 block | fork x4, 50 SEND/RECV each, waitpid exit codes |
| ROB-06 | Client abort | `tests/vrdma_robustness_test.c` ROB-06 block | SIGKILL child with pending unsignaled WRs, fresh pair works |
| ROB-07 | Backend restart | execution harness | idle restart, device state check |
| ROB-08 | Mass completions | `tests/vrdma_robustness_test.c` ROB-08 block (4096 CQEs, order + completions/s) | DP-side batch polling additionally in `vrdma_datapath_test.c` DP-11 |
| MC-01..MC-02 | Mooncake integration | execution harness (`scripts/mooncake-guest/*`) | optional L8 |

## Runner contract (all new C tests)

- Lines `PASS: <ID> ...` / `FAIL: <ID> ...` / `SKIP: <ID> ...` (grep-able); detail as `INFO:`.
- Final line `RESULT: <passed>/<total> PASS (<skipped> skipped)`; exit 0 iff no FAIL.
- Bounded waits: 5s per CQ poll (datapath/robustness), 30s cross-VM handshake, 60s phase barriers.
