# dpdk-vhost-rdma-v15

该目录是从 `app/vhost-rdma` V1 baseline 复制出来的 V1.5 实验工程。

目标：

- 多连接 / 多 queue / 多 CPU 并行
- 减少跨层 copy 和 syscall
- READ 专项优化

构建目标：

```bash
ninja -C build app/dpdk-vhost-rdma-v15
```

## Runtime mode 边界

默认不传 `--vrdma-mode` 时为 `v15`，用于保留 V1.5/TCP fabric 稳定回退线。

V2 DPDK raw fabric 必须显式启动：

```bash
--vrdma-mode v2 --fabric-backend dpdk
```

如果只传 `--fabric-backend dpdk`，backend 会拒绝启动，避免 V2 实验误混到 V1.5 路径。

guest rdma-core provider 默认同样为 `v15`；V2 provider 实验必须显式设置：

```bash
export VRDMA_PROVIDER_MODE=v2
```

V1 baseline 冻结包：

```bash
perf_results/V1_BASELINE_FREEZE_20260618
```

详细计划见：

```bash
app/vhost-rdma-v15/docs/VRDMA_V15_ARCHITECTURE_PLAN.zh-CN.md
```
