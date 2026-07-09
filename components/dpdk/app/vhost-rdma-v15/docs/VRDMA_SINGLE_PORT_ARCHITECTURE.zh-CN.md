# vRDMA 单物理口架构说明

## 目的

本文用于说明 `vhost-rdma-v15` 在单物理口场景下的整体分层，以及当前实现与后续优化的边界。

## 总体链路

```text
ibv_* / perftest
    -> rdma-core provider
    -> Linux vRDMA kernel driver
    -> QEMU vhost-user-rdma device
    -> DPDK vhost-rdma backend
    -> physical NIC / fabric
```

## 设计重点

- `vhost-rdma-v15` 作为稳定基线，优先保证可维护性和可回退性。
- `vhost-rdma-hybrid` 作为实验分支，继续保留更激进的 size-based 路由思路。
- 单口方案的关键不是“再加一张口”，而是把普通网络流量和 vRDMA raw 流量在同一 datapath 上分开处理。

## 相关代码

- [rdma_main.c](../rdma_main.c)
- [rdma_fabric.c](../rdma_fabric.c)
- [rdma_data.c](../rdma_data.c)
- [fabric_v1_tcp.c](../fabric/fabric_v1_tcp.c)
- [fabric_v2_dpdk.c](../fabric/fabric_v2_dpdk.c)

## 当前结论

- 单口闭环已经具备雏形。
- 继续优化的重点仍然是：控制面收敛、raw 流量分类、以及读写路径的吞吐和尾延迟。
- 本文不再维护任何本机绝对路径或私有工作台说明。
