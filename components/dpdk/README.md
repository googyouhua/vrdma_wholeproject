# DPDK / vhost-rdma

## 目标

这一部分是 Host 侧 vRDMA backend，当前更适合分成：

- `vhost-rdma-v15`：稳定基线
- `vhost-rdma-hybrid`：高性能实验分支
- `vrdma-ib-bw`：带宽测试程序

## 参考工作区

- DPDK tree: `${DPDK_TREE}`

## 主要代码入口

### 稳定基线

- `app/vhost-rdma-v15/rdma_main.c`
- `app/vhost-rdma-v15/rdma_fabric.c`
- `app/vhost-rdma-v15/rdma_data.c`
- `app/vhost-rdma-v15/rdma_ctrl.c`
- `app/vhost-rdma-v15/fabric/fabric_v1_tcp.c`
- `app/vhost-rdma-v15/fabric/fabric_v2_dpdk.c`

### Hybrid 实验分支

- `app/vhost-rdma-hybrid/hybrid_router.c`
- `app/vhost-rdma-hybrid/hybrid_fabric_dispatch.c`
- `app/vhost-rdma-hybrid/README.md`

### 带宽测试

- `app/vrdma-ib-bw/vrdma_ib_bw.c`

## 当前判断

- `vhost-rdma-v15` 更适合成为公开仓库里的主线说明对象。
- `vhost-rdma-hybrid` 更适合保留为内部性能分支。
- 如果未来做上游候选，应该优先围绕 `v15` 做瘦身，而不是把 hybrid 整体推上去。

## 建议测试

```bash
export DPDK_TREE=/path/to/dpdk
cd "$DPDK_TREE"
meson setup build
ninja -C build dpdk-vhost-rdma-v15
```

Hybrid 独立测试：

```bash
export DPDK_HYBRID_TREE="$DPDK_TREE/app/vhost-rdma-hybrid"
cd "$DPDK_HYBRID_TREE"
make clean all test smoke
```

场景建议：

- 64 B / 4 KB / 64 KB / 256 KB
- 单向与双向对比
- 222/223 交叉测试
