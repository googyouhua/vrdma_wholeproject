# DPDK / vhost-rdma

This directory holds the host-side vRDMA backend and related tools.

## Reference tree

- DPDK tree: `${DPDK_TREE}`

## Main code paths

### Stable baseline

- `app/vhost-rdma-v15/rdma_main.c`
- `app/vhost-rdma-v15/rdma_fabric.c`
- `app/vhost-rdma-v15/rdma_data.c`
- `app/vhost-rdma-v15/rdma_ctrl.c`
- `app/vhost-rdma-v15/fabric/fabric_v1_tcp.c`
- `app/vhost-rdma-v15/fabric/fabric_v2_dpdk.c`

### Hybrid experimental branch

- `app/vhost-rdma-hybrid/hybrid_router.c`
- `app/vhost-rdma-hybrid/hybrid_fabric_dispatch.c`
- `app/vhost-rdma-hybrid/README.md`

### Bandwidth helper

- `app/vrdma-ib-bw/vrdma_ib_bw.c`

## Guidance

- `vhost-rdma-v15` is the public baseline.
- `vhost-rdma-hybrid` is the experimental branch and should stay clearly separated.
- Future upstream-facing work should be slimmed around `v15`.

## Build

```bash
export DPDK_TREE=/path/to/dpdk
cd "$DPDK_TREE"
meson setup build
ninja -C build app/dpdk-vhost-rdma-v15
```

Hybrid smoke:

```bash
export DPDK_HYBRID_TREE="$DPDK_TREE/app/vhost-rdma-hybrid"
cd "$DPDK_HYBRID_TREE"
make clean all test smoke
```
