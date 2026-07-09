# QEMU / vhost-user-rdma

## 目标

这一部分对应 QEMU 里的 `vhost-user-rdma` 设备模型和 PCI wrapper。

## 本机工作区

- Local tree: `/mnt/sda5/Code_vhost_user_rdma/qemu-8.2.0`
- Patch series: `/mnt/sda5/Code_vhost_user_rdma/dpdk/vrdma_patch_series_bundle_20260709/qemu-8.2.0-vhost-user-rdma-v1`

## 主要代码入口

- `include/standard-headers/rdma/virtio_rdma.h`
- `include/standard-headers/linux/virtio_ids.h`
- `hw/rdma/vhost-user-rdma.c`
- `hw/virtio/vhost-user-rdma-pci.c`
- `hw/virtio/virtio.c`

## 当前系列状态

- 6 个 patch。
- 已经拆出独立 patch 文件。
- `mbox` 和单文件 patch 并存，方便 `git am` 和 review。

## 建议测试

```bash
cd /mnt/sda5/Code_vhost_user_rdma/qemu-8.2.0
git am /path/to/qemu-8.2.0-vhost-user-rdma-v1/000*.patch
meson setup build
ninja -C build
```

如果只想先看功能点：

- 设备名是否能解析成 `virtio-rdma`
- `vhost-user-rdma-pci` 是否能挂到 virtio-pci
- config space 是否与 kernel / rdma-core 对齐

