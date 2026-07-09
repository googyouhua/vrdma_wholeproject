# Build Guide

## 1. Kernel

```bash
export KERNEL_TREE=/path/to/linux-6.16.8
cd "$KERNEL_TREE"
make olddefconfig
make -j"$(nproc)" M=drivers/infiniband/hw/virtio modules
```

如果只想验证接口可用，重点看：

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

如果只想做更小范围验证，可以在 clean tree 上先 `git am`，再检查：

- `hw/rdma/vhost-user-rdma.c`
- `hw/virtio/vhost-user-rdma-pci.c`
- `include/standard-headers/rdma/virtio_rdma.h`

## 3. rdma-core

```bash
export RDMA_CORE_TREE=/mnt/sda5/Code_vhost_user_rdma/rdma-core-virtio-rdma
cd "$RDMA_CORE_TREE"
meson setup build
ninja -C build
```

构建后重点检查：

- `providers/virtio/`
- `kernel-headers/rdma/virtio_rdma_abi.h`

## 4. DPDK

```bash
export DPDK_TREE=/path/to/dpdk
cd "$DPDK_TREE"
meson setup build
ninja -C build dpdk-vhost-rdma-v15
```

`vhost-rdma-hybrid` 是独立 Makefile 路径，按该目录自己的说明构建：

```bash
export DPDK_HYBRID_TREE="$DPDK_TREE/app/vhost-rdma-hybrid"
cd "$DPDK_HYBRID_TREE"
make clean all test smoke
```

## 建议顺序

1. 先编 kernel 和 rdma-core，确认 guest 侧和 userspace provider 没问题。
2. 再编 QEMU，确认设备模型和 PCI wrapper 可用。
3. 最后编 DPDK，确认 host 侧 backends、fabric 和 benchmark 可用。
