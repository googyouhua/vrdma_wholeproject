# Kernel / virtio-rdma

## 目标

这一部分对应 guest 侧 Linux `virtio-rdma` 驱动，是 vRDMA 四件套里的 kernel 组件。

## 本机工作区

- Local tree: `/mnt/sda5/Code_vhost_user_rdma/linux-6.16.8`
- Patch series: `/mnt/sda5/Code_vhost_user_rdma/dpdk/vrdma_patch_series_bundle_20260709/kernel-linux-6.16.8-vrdma-upstream-clean`

## 上游基线

- Kernel release: `v6.16.8`
- 目标：尽量靠近上游提交格式和子系统习惯

## 主要代码入口

- `drivers/infiniband/hw/virtio/vrdma_main.c`
- `drivers/infiniband/hw/virtio/vrdma_dev.c`
- `drivers/infiniband/hw/virtio/vrdma_ib.c`
- `drivers/infiniband/hw/virtio/vrdma_queue.c`
- `drivers/infiniband/hw/virtio/vrdma_netdev.c`
- `include/uapi/linux/virtio_ids.h`

## 当前系列状态

- 10 个 patch，已经拆好。
- 采用上游风格的 commit log。
- `vrdma_selftest` 已经从正式提交思路里移开，不作为主线内容。

## 建议测试

```bash
cd /mnt/sda5/Code_vhost_user_rdma/linux-6.16.8
git am /path/to/kernel-linux-6.16.8-vrdma-upstream-clean/000*.patch
make -j"$(nproc)" M=drivers/infiniband/hw/virtio modules
```

后续如果进入 VM 测试，重点看：

- `ibv_devinfo -d vrdma0`
- `ibv_rc_pingpong`
- 双向性能差异

