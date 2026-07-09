# Private Workbench

这是当前仓库的私有工作台说明。现在这份仓库已经是“总控索引 + 代码镜像”合体模式：

- `components/*` 目录里放 vRDMA 相关源码切片。
- `docs/` 目录里放架构、测试、性能和同步说明。
- `manifests/` 目录里放机器可读的清单。

## 本机来源

| Component | Local tree | Mirror path in this repo |
|---|---|---|
| Kernel | `/mnt/sda5/Code_vhost_user_rdma/linux-6.16.8` | `components/kernel/drivers/infiniband/hw/virtio/` |
| QEMU | `/mnt/sda5/Code_vhost_user_rdma/qemu-8.2.0` | `components/qemu/hw/rdma/` + `components/qemu/hw/virtio/` |
| rdma-core | `/mnt/sda5/Code_vhost_user_rdma/rdma-core-virtio-rdma` | `components/rdma-core/providers/virtio/` |
| DPDK | `/mnt/sda5/Code_vhost_user_rdma/dpdk` | `components/dpdk/app/vhost-rdma-v15/` 等 |

## 推荐工作流

1. 在本机各源码树里继续开发。
2. 运行同步脚本，把 vRDMA 切片镜像到本仓库。
3. 检查 `git diff`，确认只带入你要的代码和文档。
4. 统一提交并推送这个工作台仓库。

```bash
cd /mnt/sda5/Code_vhost_user_rdma/dpdk/vrdma-github-repo
bash scripts/sync_mirrored_sources.sh
git status
git diff --stat
```

## 注意点

- 这份镜像刻意排除了 build 产物、备份文件和 `pvrdma` 旁支。
- 如果你以后真的要把四件套拆成独立仓库，旧的 `publish_private_components.sh` 仍然可以作为备用脚本保留。
