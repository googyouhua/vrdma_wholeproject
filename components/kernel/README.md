# Kernel / virtio-rdma

This directory mirrors the guest-side Linux `virtio-rdma` driver slice.

## Reference tree

- Kernel tree: `${KERNEL_TREE}`
- Patch series: `kernel-linux-6.16.8-vrdma-upstream-clean`

## Upstream baseline

- Kernel release: `v6.16.8`
- Goal: stay close to upstream submission style and subsystem expectations

## Main files

- `drivers/infiniband/hw/virtio/vrdma_main.c`
- `drivers/infiniband/hw/virtio/vrdma_dev.c`
- `drivers/infiniband/hw/virtio/vrdma_ib.c`
- `drivers/infiniband/hw/virtio/vrdma_queue.c`
- `drivers/infiniband/hw/virtio/vrdma_netdev.c`
- `include/uapi/linux/virtio_ids.h`

## Status

- 10 patches are split and ready for clean-tree application.
- Commit logs follow upstream-style formatting.

## Build

```bash
export KERNEL_TREE=/path/to/linux-6.16.8
cd "$KERNEL_TREE"
git am /path/to/kernel-linux-6.16.8-vrdma-upstream-clean/000*.patch
make -j"$(nproc)" M=drivers/infiniband/hw/virtio modules
```

Useful smoke tests after build:

- `ibv_devinfo -d vrdma0`
- `ibv_rc_pingpong`
- bidirectional throughput comparison
