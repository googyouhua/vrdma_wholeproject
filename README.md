# vRDMA Integration Archive

这是一个面向个人 GitHub 仓库的 vRDMA 总索引仓库，用来把 `kernel`、`qemu`、`rdma-core`、`dpdk` 四件套的代码切片、补丁、测试和性能说明统一放到一处。

GitHub 仓库地址：
[xiongweimin1/virtio_rdma_wholeproject](https://github.com/xiongweimin1/virtio_rdma_wholeproject)

当前仓库先做两件事：

1. 把每个组件的职责、源码入口、补丁系列和测试方式固定下来。
2. 把“稳定基线”和“高性能实验分支”分开描述，避免后面把上游候选和产品 POC 混在一起。

## 推荐定位

- `kernel`、`qemu`、`rdma-core`：作为更接近上游提交的主线内容。
- `dpdk/app/vhost-rdma-v15`：作为当前稳定基线。
- `dpdk/app/vhost-rdma-hybrid`：作为性能冲击分支，保留在仓库内，但不要和上游最小核心混写。

## 目录导航

- [组件映射](docs/source-map.md)
- [整体架构](docs/architecture.md)
- [私有工作台](docs/private-workbench.md)
- [构建说明](docs/build.md)
- [测试说明](docs/test-plan.md)
- [性能说明](docs/performance.md)
- [许可证说明](docs/licensing.md)
- [发布清单](docs/publish-checklist.md)
- [GitHub 发布指南](docs/github-publish.md)
- [组件清单](manifests/components.yaml)
- [测试矩阵](manifests/test-matrix.yaml)

## 组件入口

- [Kernel 说明](components/kernel/README.md)
- [QEMU 说明](components/qemu/README.md)
- [rdma-core 说明](components/rdma-core/README.md)
- [DPDK 说明](components/dpdk/README.md)

## 本仓库的边界

- 这里先放“说明、索引、测试和发布材料”。
- 代码本体在公开版里只保留来源映射和补丁索引，实际源码树请在本机自行准备。
- 上游来源代码必须保留各自的许可证和作者信息，不能在公开仓库里把所有源码头统一改成同一个作者。

## 私有工作台模式

当前这个仓库已经直接镜像了四件套的 vRDMA 相关源码切片，`components/` 目录下面现在不只是 README，而是真正的代码和说明混合视图。

同步和更新方式见 [私有工作台](docs/private-workbench.md)。

## 本地使用

如果你要把这份索引和本机工作区配合起来用，可以在自己的 shell 里先定义路径变量，再按各组件 README 里的命令执行。

## 当前建议

如果你的目标是“既能公开，又便于后续继续迭代”，建议采用下面的分层：

- `components/`：每个组件单独说明。
- `docs/`：总架构、构建、测试、性能。
- `manifests/`：机器可读的清单。
- `scripts/`：后续自动化入口。
