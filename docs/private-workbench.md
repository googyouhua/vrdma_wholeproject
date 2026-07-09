# Private Workbench

这是当前仓库的私有工作台说明。这里建议采用 `方案 A`：

- 一个总控仓库：`xiongweimin1/virtio_rdma_wholeproject`
- 四个源码仓库：`kernel`、`qemu`、`rdma-core`、`dpdk`

## 推荐仓库名

| Component | Local tree | GitHub repo |
|---|---|---|
| Kernel | `/mnt/sda5/Code_vhost_user_rdma/linux-6.16.8` | `git@github.com:xiongweimin1/virtio-rdma-kernel.git` |
| QEMU | `/mnt/sda5/Code_vhost_user_rdma/qemu-8.2.0` | `git@github.com:xiongweimin1/virtio-rdma-qemu.git` |
| rdma-core | `/mnt/sda5/Code/Code_new/rdma-core` | `git@github.com:xiongweimin1/virtio-rdma-rdma-core.git` |
| DPDK | `/mnt/sda5/Code_vhost_user_rdma/dpdk` | `git@github.com:xiongweimin1/virtio-rdma-dpdk.git` |

## 推荐职责分工

- `virtio_rdma_wholeproject`: 只放总览、文档、manifest、测试结果和发布脚本。
- `virtio-rdma-kernel`: 放 Linux `virtio-rdma` 驱动源码和 patch series。
- `virtio-rdma-qemu`: 放 QEMU `vhost-user-rdma` 设备模型源码和 patch series。
- `virtio-rdma-rdma-core`: 放 userspace provider、header 和 patch series。
- `virtio-rdma-dpdk`: 放 host 侧 backend、fabric、benchmark 和实验分支。

## 实际上传步骤

1. 在 GitHub 上先创建 4 个私有仓库。
2. 在本机 `xwm` 用户下确认 SSH 已认证成功。
3. 运行仓库里的发布脚本：

```bash
cd /mnt/sda5/Code_vhost_user_rdma/dpdk/vrdma-github-repo
bash scripts/publish_private_components.sh
```

4. 发布完成后，用下面的命令核对远端：

```bash
git -C /mnt/sda5/Code_vhost_user_rdma/linux-6.16.8 ls-remote origin
git -C /mnt/sda5/Code_vhost_user_rdma/qemu-8.2.0 ls-remote origin
git -C /mnt/sda5/Code/Code_new/rdma-core ls-remote origin
git -C /mnt/sda5/Code_vhost_user_rdma/dpdk ls-remote origin
```

## 注意点

- DPDK 树下面现在还挂着这个工作台子仓库，推 DPDK 源码仓库时不要把工作台目录当成源码内容。
- 如果某个源码树当前是 detached HEAD，也可以直接用脚本推送，脚本会把当前 `HEAD` 写到远端 `main`。
- 私有仓库里可以保留本机绝对路径，方便你自己回溯和复现。
