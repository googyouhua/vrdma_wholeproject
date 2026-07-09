# Hybrid Fabric POC (`vhost-rdma-hybrid`)

Standalone proof-of-concept for **size-based hybrid fabric routing** in vRDMA:

| Payload size | Fabric | Source in v15 |
|--------------|--------|---------------|
| ≤ 4 KB (default) | v2.0 TCP | `fabric/fabric_v1_tcp.c` |
| ≥ 64 KB (default) | v3.0 DPDK | `fabric/fabric_v2_dpdk.c` |
| 4 KB < size < 64 KB | **middle band** — reject by default | configurable |

This directory is **self-contained** and does **not** modify `vhost-rdma-v15` or its meson build.

## Quick start

```bash
cd app/vhost-rdma-hybrid
make clean all test smoke
# or
./scripts/smoke_test.sh
```

## Environment variables

| Variable | Default | Meaning |
|----------|---------|---------|
| `VRDMA_HYBRID_SMALL_MAX` | `4096` | Max payload routed to TCP |
| `VRDMA_HYBRID_LARGE_MIN` | `65536` | Min payload routed to DPDK |
| `VRDMA_HYBRID_MIDDLE_POLICY` | `reject` | Middle band: `reject`, `tcp`, or `dpdk` |

## Binaries

| Target | Purpose |
|--------|---------|
| `test_hybrid_router` | Unit tests for routing thresholds |
| `smoke_hybrid` | Stub dispatch smoke test (prints routed backend) |

## What's implemented vs stubbed

**Implemented**

- `hybrid_router.c` — size classification, env parsing, stats
- Unit + smoke harness with default test sizes (64 B, 4 KB, 8 KB middle, 64 KB, 256 KB)

**Stubbed (TODO for v15 integration)**

- `hybrid_fabric_dispatch.c` — dual `init`/`poll`/`send_wr` to real TCP + DPDK ops
- Control-plane on TCP only (HELLO, QP/MR/memtable sync)
- Response demux when WR and RESP may arrive on different transports
- `--vrdma-mode hybrid` CLI in `rdma_main.c`

See [ARCHITECTURE.md](ARCHITECTURE.md) for integration plan.

## Testbed plan (222 ↔ 223)

After v15 integration (not this POC alone):

1. **64 B, 4 KB** — expect TCP path, verify with `VRDMA_FABRIC_*` / TCP broker logs
2. **64 KB, 256 KB** — expect DPDK path, verify v2 stats / port counters
3. **8 KB** — middle band; confirm reject or policy behavior
4. Mixed workload: small RPC + large RDMA READ/WRITE on same QP pair

Broker on one host; two vRDMA backends with hybrid enabled on both sides.

## Related v15 fabric selection (today)

v15 picks **one** backend at startup:

```bash
# TCP (default v1.5)
--vrdma-mode v15 --fabric-backend tcp -f tcp-listen://0.0.0.0:7471

# DPDK (v2 only)
--vrdma-mode v2 --fabric-backend dpdk --fabric-port-id 0 ...
```

`rdma_fabric.c` enforces: V2 ↔ DPDK, V1.5 ↔ TCP. No per-WR routing yet.

## Files

```
hybrid_router.{h,c}
hybrid_fabric_dispatch.{h,c}
test_hybrid_router.c
smoke_main.c
Makefile
scripts/smoke_test.sh
ARCHITECTURE.md
```

Notes: `../../notes/hybrid_fabric_poc_20260701.md`
