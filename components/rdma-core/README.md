# rdma-core / virtio provider

## 目标

这一部分对应 userspace verbs provider，用来把 `ibv_*`、`perftest` 等程序接到 `virtio-rdma`。

## 参考工作区

- rdma-core tree: `/mnt/sda5/Code_vhost_user_rdma/rdma-core-virtio-rdma`
- Patch series: `rdma-core-virtio-rdma-v1`

## 主要代码入口

- `kernel-headers/rdma/virtio_rdma_abi.h`
- `kernel-headers/rdma/ib_user_ioctl_verbs.h`
- `providers/virtio/virtio.c`
- `providers/virtio/virtio.h`
- `providers/virtio/virtio_rdma.c`
- `providers/virtio/virtio.driver`

## 当前系列状态

- 4 个 patch。
- clean-tree `git am` 已经验证过。
- 头文件、helper 和 provider 分层已经明确。

## 建议测试

```bash
export RDMA_CORE_TREE=/mnt/sda5/Code_vhost_user_rdma/rdma-core-virtio-rdma
cd "$RDMA_CORE_TREE"
git am /path/to/rdma-core-virtio-rdma-v1/000*.patch
meson setup build
ninja -C build
```

最少要做的 smoke：

- `ibv_devinfo -d vrdma0`
- `ibv_rc_pingpong -d vrdma0 -g 0 -n 1 -s 4096`
- `ib_send_bw` / `ib_write_bw` 在目标机器上可用时再补
