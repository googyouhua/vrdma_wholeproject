# Hybrid Fabric Architecture

## Goal

Run **TCP fabric for small messages** (stable v2.0 path) and **DPDK fabric for large messages** (v3.0 strength) in one vRDMA process, before investing in v3 small-packet stabilization.

Default thresholds (env-overridable):

- `VRDMA_HYBRID_SMALL_MAX=4096` → TCP
- `VRDMA_HYBRID_LARGE_MIN=65536` → DPDK
- Middle band `(4096, 65536)` → reject unless `VRDMA_HYBRID_MIDDLE_POLICY=tcp|dpdk`

## Current v15 fabric model

```mermaid
flowchart LR
  subgraph today [vhost-rdma-v15 today]
    RD[rdma_data.c] --> RF[rdma_fabric.c]
    RF --> OPS{single g_fabric_ops}
    OPS --> TCP[fabric_v1_tcp.c]
    OPS --> DPDK[fabric_v2_dpdk.c]
  end
```

Selection at init (`rdma_main.c`):

- `--fabric-backend tcp|dpdk`
- `--vrdma-mode v15|v2`
- `rdma_fabric_init()` rejects mode/backend mismatch

Data path entry (`rdma_data.c`):

- `vrdma_remote_wr_transmit()` → `vrdma_fabric_send_wr` / `send_wr_direct`
- No payload-size backend switch today

## Target hybrid model

```mermaid
flowchart LR
  RD[rdma_data.c] --> RF[rdma_fabric.c hybrid dispatch]
  RF --> R[hybrid_router]
  R -->|payload <= 4K| TCP[fabric_v1_tcp.c]
  R -->|payload >= 64K| DPDK[fabric_v2_dpdk.c]
  RF -->|control msgs| TCP
```

### Routing rules

| Message class | Backend | Notes |
|---------------|---------|-------|
| HELLO, QP_REG, MR, memtable, GID | TCP | Single control plane; DPDK peers learn state via TCP broker |
| WR / WR_RESP data | Size-based | Use `wr->data_len` or `payload_len` at transmit |
| Atomic (8 B) | TCP | Below small_max |
| Middle band WR | Policy | Production: reject or force app to use ≤4K or ≥64K |

### Init requirements

Both backends must be initialized in one process:

```c
tcp_cfg.mode = VRDMA_RUNTIME_MODE_V15;
tcp_cfg.backend_kind = VRDMA_FABRIC_BACKEND_TCP;
tcp_cfg.path = broker_or_peer_tcp;

dpdk_cfg.mode = VRDMA_RUNTIME_MODE_V2;
dpdk_cfg.backend_kind = VRDMA_FABRIC_BACKEND_DPDK;
dpdk_cfg.port_id = ...;
```

**Blocker today:** `vrdma_fabric_init()` sets global runtime mode and single ops table. Hybrid needs:

1. Drop mode/backend mutex OR use `VRDMA_RUNTIME_MODE_HYBRID` with relaxed checks
2. Hold `tcp_ops` + `dpdk_ops` simultaneously
3. `vrdma_fabric_poll()` polls both; merge work counts

### Response path

Hard part: request on DPDK, response must return on **same** transport (or tag `req_id` with backend id).

Options:

1. **Req_id namespace** — high bit marks DPDK vs TCP; dispatch `send_resp`/`poll` by bit
2. **Pending-req table** — store chosen backend per `req_id` in `rdma_data.c`
3. **Broker relay** — keep all control + small on TCP; only large WR payload on DPDK (broker must not rewrite dst)

POC uses option 2 in the integration design.

### v2 DPDK build

Both fabrics are always compiled in v15 `meson.build` (no separate flag):

```meson
'fabric/fabric_v1_tcp.c',
'fabric/fabric_v2_dpdk.c',
```

v2 init still requires `cfg->mode == VRDMA_RUNTIME_MODE_V2` inside `fabric_v2_dpdk.c` — hybrid integration must relax this when called from dual-init path.

## POC scope (`app/vhost-rdma-hybrid/`)

| Component | Status |
|-----------|--------|
| `hybrid_router.c` | Done — pure routing |
| `hybrid_fabric_dispatch.c` | Stub — logs backend choice |
| v15 `rdma_fabric.c` changes | Not started |
| Dual poll / resp demux | Not started |
| Testbed perf validation | Planned |

## Integration checklist (v15)

1. [ ] Add `VRDMA_RUNTIME_MODE_HYBRID` + `--vrdma-mode hybrid`
2. [ ] Refactor `rdma_fabric.c` to dual ops + router
3. [ ] Relax v2 `v2_init()` mode check for hybrid sub-init
4. [ ] Route `send_wr*` / `send_resp*` by size or pending-req backend
5. [ ] `poll()` both fabrics; tag incoming WR_RESP with backend
6. [ ] Control messages: always TCP ops
7. [ ] Broker: ensure large WR forwarded without forcing TCP encapsulation
8. [ ] Testbed matrix on 222↔223

## Feasibility (1–2 weeks)

| Phase | Effort | Risk |
|-------|--------|------|
| Routing POC (this dir) | 1 day | Low — done |
| v15 dual-init + send path | 3–5 days | Medium — mode coupling |
| Resp demux + poll merge | 3–5 days | **High** — ordering, timeouts |
| Testbed 64B/4K/64K/256K | 2–3 days | Medium — env + broker setup |
| Middle band / mixed QP | 1–2 days | Medium |

**Verdict:** 1–2 week **functional validation** (correct path per size, basic correctness) is realistic. **Production-ready hybrid** (stable mixed workloads, failure modes) likely needs 3–4 weeks.

**Missing today:**

- No hybrid mode in v15
- Global runtime mode mutex
- Response routing across transports
- Broker behavior for split control/data paths untested
- v3 small-packet work intentionally deferred
