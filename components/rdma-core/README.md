# rdma-core / virtio provider

This directory mirrors the userspace verbs provider for `virtio-rdma`.

## Reference tree

- rdma-core tree: `${RDMA_CORE_TREE}`
- Patch series: `rdma-core-virtio-rdma-v1`

## Main files

- `kernel-headers/rdma/virtio_rdma_abi.h`
- `kernel-headers/rdma/ib_user_ioctl_verbs.h`
- `providers/virtio/virtio.c`
- `providers/virtio/virtio.h`
- `providers/virtio/virtio_rdma.c`
- `providers/virtio/virtio.driver`

## Status

- 4 patches are split and clean-tree validated.
- The header/helper/provider layering is already separated.

## Build

```bash
export RDMA_CORE_TREE=/path/to/rdma-core
cd "$RDMA_CORE_TREE"
git am /path/to/rdma-core-virtio-rdma-v1/000*.patch
meson setup build
ninja -C build
```

Minimum smoke:

- `ibv_devinfo -d vrdma0`
- `ibv_rc_pingpong -d vrdma0 -g 0 -n 1 -s 4096`
- `ib_send_bw` / `ib_write_bw` when available on the target machine
