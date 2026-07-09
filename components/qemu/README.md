# QEMU / vhost-user-rdma

This directory mirrors the QEMU device-model slice for `vhost-user-rdma`.

## Reference tree

- QEMU tree: `${QEMU_TREE}`
- Patch series: `qemu-8.2.0-vhost-user-rdma-v1`

## Main files

- `include/standard-headers/rdma/virtio_rdma.h`
- `include/standard-headers/linux/virtio_ids.h`
- `hw/rdma/vhost-user-rdma.c`
- `hw/virtio/vhost-user-rdma-pci.c`
- `hw/virtio/virtio.c`

## Status

- 6 patches are split into standalone files.
- Mailbox and patch-file forms are both available for `git am` and review.

## Build

```bash
export QEMU_TREE=/path/to/qemu-8.2.0
cd "$QEMU_TREE"
git am /path/to/qemu-8.2.0-vhost-user-rdma-v1/000*.patch
meson setup build
ninja -C build
```

Useful checks:

- device name resolves to `virtio-rdma`
- `vhost-user-rdma-pci` attaches to virtio-pci
- config space matches the kernel and rdma-core sides
