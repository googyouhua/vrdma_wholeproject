# vRDMA V1.5 架构级优化计划

## 目标

`vhost-rdma-v15` 的目标不是和 `hybrid` 直接比拼，而是作为稳定基线继续收敛：

- 提高可维护性
- 保持回退能力
- 在不破坏现有 smoke 的前提下继续缩小硬件差距

## 主线方向

### 1. 多连接 / 多队列 / 多 CPU

- 让更多数据面并行起来。
- 先保证单连接行为不变，再逐步增加并行度。

### 2. 降低 copy 和 syscall

- 减少每个 WR 的跨层代价。
- 小包路径优先观察 syscall 和批量发送成本。

### 3. READ 专项优化

- READ 路径不要只看吞吐，还要看完成与回包成本。
- 双向测试和 READ/WRITE 差异要作为固定观察项。

### 4. SRQ（Shared Receive Queue，共享接收队列）

- 状态：最小可用闭环已落地（guest driver + rdma-core provider + vhost 后端软件仿真），参考 QEMU `rdma_backend_create_srq` 语义。
- 控制面命令（control virtqueue，命令号与内核 `enum vrdma_verbs_cmd` 对齐）：
  - `CREATE_SRQ (19)` / `MODIFY_SRQ (20)` / `QUERY_SRQ (21)` / `DESTROY_SRQ (22)` / `POST_SRQ_RECV (23)`。
  - `CREATE_QP` 扩展 `is_srq + srq_handle` 尾部字段；老 guest 发送的短命令按 `is_srq == 0` 处理（私有 RQ，老流程不变）。
- 后端实现（`rdma_ctrl.c` / `rdma_common.h` / `rdma_data.c`）：
  - 每个 device 最多 `VRDMA_MAX_SRQ (32)` 个 SRQ，每个 SRQ 自带 `vrdma_rq_ring` 软件 ring；`POST_SRQ_RECV` 入 ring。
  - QP 绑定 SRQ 后，数据面 4 个接收点经 `vrdma_srq_consume()` 优先从 SRQ ring 取 buffer；无绑定 QP 走原 `rq_ring`。
  - `MODIFY_SRQ` 支持 `IBV_SRQ_LIMIT` 阈值下发与 `MAX_WR` 空 ring 缩放；`DESTROY_SRQ` 在仍有 QP 绑定时返回 `VRDMA_CTRL_ERR`。
  - `srq_limit` 事件为软件记账（`limit_hits`，depth 跌到阈值时递增），guest 经 `QUERY_SRQ` 观察；无异步事件通道。
- 能力上报：`virtio_rdma_config.reserved[12..23]` 携带 `max_srq / max_srq_wr / max_srq_sge`（默认 32/512/16）；全零表示老后端，guest 回退默认值。
- 待办：SRQ buffer 跨后端 fabric 迁移、用户态零拷贝 ring、压测（多 QP 共享同一 SRQ 的 PPS/CPS 对比）。

## 测试建议

- 64 B、4 KB、64 KB、256 KB 四档都要保留。
- 单向、双向都要跑。
- 每次优化后都应保留可回退的基线结果。

## 结论

`v15` 仍然是更适合公开和长期维护的主线版本。
`hybrid` 保留给更激进的性能探索。
