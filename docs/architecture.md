# vRDMA Architecture

## 总体链路

```text
ibv_* / perftest
    -> rdma-core providers/virtio
    -> Linux vRDMA kernel driver
    -> QEMU vhost-user-rdma device
    -> DPDK vhost-rdma backend
    -> physical NIC / fabric
```

## 组件职责

- `kernel`: 负责 guest 侧 RDMA verbs 驱动、queue/ABI/mmap 等能力。
- `qemu`: 负责 virtio 设备模型、PCI wrapper、config space 和 vhost-user 连接。
- `rdma-core`: 负责 userspace verbs provider、队列映射和内核 ABI 配套。
- `dpdk`: 负责 host 侧 vhost-user backend、fabric、数据面和性能测试。

## 当前实践中的两条主线

### 1. 稳定基线

`dpdk/app/vhost-rdma-v15` 是当前更适合长期维护的基线。

特点：

- 启动时选择单一后端。
- 逻辑更集中，更容易定位问题。
- 更接近“能提交前的主干线”。

### 2. 高性能实验线

`dpdk/app/vhost-rdma-hybrid` 是后续冲击更高吞吐的实验分支。

特点：

- size-based 路由。
- TCP + DPDK 双后端。
- 更多配置项和策略选择。
- 更适合内部优化，不适合直接当作上游主线。

## 上游策略建议

- `kernel` / `qemu` / `rdma-core`：走最小核心，先清理掉实验性和产品层逻辑。
- `dpdk`：单独作为内部仓库或产品仓库维护，不和上游候选混在一起。
- `hybrid`：保留为性能分支和测试工具，不作为上游主线。

