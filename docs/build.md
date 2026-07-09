# Build Guide

Replace the example paths below with your local checkouts.

## 1. Kernel

```bash
export KERNEL_TREE=/path/to/linux-6.16.8
cd "$KERNEL_TREE"
make olddefconfig
make -j"$(nproc)" M=drivers/infiniband/hw/virtio modules
```

Useful build targets:

- `drivers/infiniband/hw/virtio/`
- `include/uapi/linux/virtio_ids.h`
- `include/uapi/rdma/`

## 2. QEMU

```bash
export QEMU_TREE=/path/to/qemu-8.2.0
cd "$QEMU_TREE"
meson setup build
ninja -C build
```

If you are validating a patch series first, apply it on a clean tree with `git am` and then build.

Relevant files:

- `hw/rdma/vhost-user-rdma.c`
- `hw/virtio/vhost-user-rdma-pci.c`
- `include/standard-headers/rdma/virtio_rdma.h`

## 3. rdma-core

```bash
export RDMA_CORE_TREE=/path/to/rdma-core
cd "$RDMA_CORE_TREE"
meson setup build
ninja -C build
```

Relevant files:

- `providers/virtio/`
- `kernel-headers/rdma/virtio_rdma_abi.h`

## 4. DPDK

```bash
export DPDK_TREE=/path/to/dpdk
cd "$DPDK_TREE"
meson setup build
ninja -C build app/dpdk-vhost-rdma-v15
```

The experimental hybrid backend is built from its own directory:

```bash
export DPDK_HYBRID_TREE="$DPDK_TREE/app/vhost-rdma-hybrid"
cd "$DPDK_HYBRID_TREE"
make clean all test smoke
```

## Recommended order

1. Build kernel and rdma-core first to confirm the guest-side ABI and provider layer.
2. Build QEMU next to confirm the device model and PCI wrapper.
3. Build DPDK last to validate the host-side backend, fabric, and benchmark code.
