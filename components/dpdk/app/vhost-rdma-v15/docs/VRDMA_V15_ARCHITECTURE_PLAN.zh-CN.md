# vRDMA V1.5 架构级优化计划

## 目标

V1.5 从 `app/vhost-rdma` 的 V1 baseline 复制而来，独立放在 `app/vhost-rdma-v15`，构建产物为：

```bash
build/app/dpdk-vhost-rdma-v15
```

V1 baseline 继续保留为稳定回滚点，V1.5 只在新目录内推进架构级优化。

## V1 baseline 约束

当前 V1 已稳定，但性能主要受以下路径限制：

1. 单连接、单路径：小包 Mpps 很难继续上去。
2. fabric 数据路径仍有较多 syscall 和 copy。
3. READ 明显弱于 WRITE，request/response 往返、CQ 完成、远端取数路径成本更高。

## V1.5 主线一：多连接 / 多 queue / 多 CPU 并行

### 目标

把当前单 TCP fabric 通道拆成多条可并行的数据通道，让多个 CPU 同时处理 WR 数据面。

### 初步设计

- 增加 runtime 参数：
  - `--fabric-channel-num <N>` 或环境变量 `VRDMA_FABRIC_CHANNELS=N`。
  - 默认 `N=1`，保持 V1 行为。
- 每个 channel 拥有独立连接、收包缓冲和发送状态。
- QP 到 channel 的映射先用简单 hash：`qpn % channel_num`。
- 后续可扩展为按 queue pair、CQ 或 vq 做绑定。

### 阶段验证

1. `N=1` 性能必须等同 V1 baseline。
2. `N=2/4` 跑 WRITE/READ 全尺寸，重点看 64/128/512B Mpps 是否提升。
3. 检查 READ 是否因响应乱序、CQ 发布或连接调度出现退化。

## V1.5 主线二：减少跨层 copy 和 syscall

### 目标

降低 WRITE/READ 的 fabric send/recv 成本，减少小包路径上的 syscall 次数和中间复制。

### 候选方向

- 发送侧：
  - WR 批量聚合后统一 `sendmsg`。
  - 小包 ring/txq 批量 drain，避免每个 WR 一次 syscall。
  - 保留 backpressure，避免只堆积不完成。
- 接收侧：
  - 批量 `recvmsg` 后一次处理多个 fabric msg。
  - 明确 direct-RX 的适用尺寸，避免伤害 READ。
  - 继续使用 profile counter 验证 syscall/copy 是否真的下降。
- 内存路径：
  - 尽量复用 per-QP/per-channel scratch buffer。
  - 对 WRITE 只在必要时复制，能直接落 remote SGE 时走 direct path。

### 禁忌

- 不再做“只优化 WRITE 小包但 READ 大幅退化”的改动。
- 不做无 profile 证据的参数堆叠。

## V1.5 主线三：READ 专项优化

### 目标

READ 当前大包峰值约 19-20Gb/s，小包约 1.0-1.3Mpps，明显弱于 WRITE。V1.5 需要把 READ 作为一等路径优化。

### 候选方向

- READ request 批量发送，减少每个 READ 的控制消息成本。
- READ response 数据批量回传，避免小响应频繁 syscall。
- CQ completion 批量发布，降低 guest 侧轮询开销。
- 对 READ response 使用 channel 映射，避免所有响应挤在单连接。
- 在保持 RC 语义前提下，评估同一 QP 内顺序保障和跨 QP 并行。

## 测试要求

每次 V1.5 改动至少跑以下短矩阵：

```bash
VRDMA_SWEEP_OPS=write,read \
VRDMA_SWEEP_SIZES='64 128 512 1024 4096 8192' \
VRDMA_SWEEP_DURATION=4 \
VRDMA_SWEEP_CASES='[{"name":"v15_case_name","env":{}}]' \
python3 tools/vrdma_param_sweep_v1.py
```

阶段性成功后跑全尺寸：

```text
2 4 8 16 32 64 128 256 512 1024 2048 4096 8192 16384 32768 65536
```

对照基线：

```bash
perf_results/V1_BASELINE_FREEZE_20260618/results/full_recheck_20260618_101817/summary.csv
```

## 当前状态

- `app/vhost-rdma-v15` 初始代码与 V1 baseline 一致。
- 构建目标已独立为 `dpdk-vhost-rdma-v15`。
- 后续所有架构级改造只在该目录内进行。

## 2026-06-18 第一阶段实现状态

已完成：

- 新增独立 V1.5 app：`app/vhost-rdma-v15`。
- 新增独立二进制：`build/app/dpdk-vhost-rdma-v15`。
- 新增环境变量：

```bash
VRDMA_FABRIC_CHANNELS=<1..8>
```

- TCP client 端支持建立多条 fabric channel。
- TCP broker/listen 端允许同一 backend 多条 fd，不再因 backend-id 相同互相踢掉。
- `HELLO` 使用 `hdr.flags & 0xff` 携带 channel id。
- channel 0 作为控制通道，用于 QP/GID/MR 注册和同步。
- WR 数据路径按 QP key 分流：

```c
channel = (wr->src_qpn ? wr->src_qpn : wr->qpn) % channel_num;
```

- 每个 channel 拥有独立 rx buffer、WR batch、response batch 状态。
- broker 端收到远端 WR 时记录 `req_id -> fd`，READ response 优先沿原请求 fd 返回。
- `VRDMA_FABRIC_CHANNELS=1` 时保持 V1 行为模型。
- 发送侧小包 WRITE 定点优化：
  - profile 显示 64B WRITE 热点主要在 sender 侧 `send_iov` / async TX 移交。
  - `VRDMA_ASYNC_TX=0` 可把 64B WRITE 从约 `1.55 Mpps` 提到约 `1.91 Mpps`，但 READ 略退。
  - `VRDMA_WR_BATCH_SYNC_FLUSH=1` 可把 64B WRITE 提到约 `1.82 Mpps`，READ 保持约 `0.45 Mpps`。
  - 因此 V1.5 默认只让真正的 `RDMA_WRITE` payload batch flush 走同步直发，保留 `VRDMA_WR_BATCH_SYNC_FLUSH=0` 回退。
  - READ response 数据 batch 继续走原 async/batch 路径，避免 READ 小包吞吐退化。
  - READ request batch 已改为默认打开，保留 `VRDMA_READ_REQ_BATCH=0` 回退。
  - 222/223 定点验证显示，关闭 READ request batch 会把 64B/512B READ 拉低到约 `0.45/0.41 Mpps`；默认打开后恢复到约 `1.08/1.00 Mpps`。
- READ 热点路径优化：
  - sender 侧 `RDMA_READ` 单 SGE user RC WQE 已走 fast parse + remote read fast path。
  - pending request timeout 从每 WR `clock_gettime()` 改为 TSC deadline，保留 5s timeout 语义。
  - READ response completion 对单 SGE 先走一次 lkey 查找 + contig HVA 的快拷贝，失败再退回通用 SGL 拷贝。
  - profile 验证：
    - `remote_read_fast_path` 约从 `230ns` 降到 `200ns`。
    - `sq_handle_send` 约从 `280ns` 降到 `240ns`。
    - `remote_resp` 约从 `220ns` 降到 `210ns`。
  - 短矩阵结果见：

```text
perf_results/v15_hotpath_opt_short_20260618_151357/summary.csv
```

  - 本轮 READ 小包结果：

| Size | READ Gb/s | READ Mpps |
| ---: | ---: | ---: |
| 64 | 0.62 | 1.219809 |
| 128 | 1.39 | 1.359349 |
| 512 | 4.19 | 1.023429 |
| 1024 | 6.81 | 0.831119 |
| 4096 | 13.76 | 0.420030 |
| 8192 | 16.70 | 0.254768 |

- 测试脚本修正：
  - `tools/vrdma_param_sweep_v1.py` 和 `tools/vrdma_profile_full_v1.py` 支持 `VRDMA_BACKEND_BIN`。
  - V1.5 测试显式使用 `/home/xwm/dpdk/build/app/dpdk-vhost-rdma-v15`，避免误跑 V1 baseline。
  - 结果目录支持 `VRDMA_RESULT_TAG`，并写入 `backend.json` 记录实际二进制。

尚未完成：

- 还没有为每个 channel 增加独立 poll/worker lcore；当前仍由主 poll 循环轮询所有 channel。
- 还没有引入真正的多 virtqueue 映射；当前先按 QP 分流。
- 还没有做 READ 专项批量 response 的新协议，仅把 response 路由接入多 channel。
- 还没有跑全尺寸 WRITE/READ/latency 矩阵。
- 222 上仍有一台非测试 libvirt QEMU 长时间占用约 50% CPU，WRITE64 抖动较大；全尺寸报告需要更干净的 CPU 绑定/宿主机状态。
- 当前 READ 剩余热点主要在 fabric `stream_rx` / `handle_payload` 和 response completion/CQ 发布，后续应继续按 profile 拆解，不建议再盲调 batch 参数。

## 2026-06-18 热点继续下钻

已保留的代码级优化：

- `rdma_data.c`：`vrdma_data_check_req_timeout()` 增加 pending active 计数、最近 timeout deadline 和毫秒级 scan gate，避免主循环每轮扫描 `VRDMA_FABRIC_MAX_PENDING=1024`。
- `rdma_dev.c` / `rdma_main.c`：维护 active vhost device 列表，主循环只遍历实际 active dev，避免每轮扫描 `RTE_MAX_VHOST_DEVICE`。

验证结果：

- timeout 扫描优化后，222 后端 READ64 perf 中 `vrdma_data_check_req_timeout` 从约 `16.9%` 降到约 `0.31%`。
- active-dev 优化后，`main` 中 `vrdma_dev_get()`/`dev->running` 空扫热点消失；READ64 perf 主要集中到 `vrdma_fabric_v1_poll -> fabric_handle_stream_rx -> recv`。
- 当前保留版本的代表性 perf 结果：

```text
perf_results/v15_active_dev_opt_20260618_160525/
```

关键热点：

| Symbol | Children |
| --- | ---: |
| `vrdma_fabric_v1_poll` | `86.86%` |
| `fabric_handle_stream_rx` | `82.73%` |
| `recv` | `77.27%` |
| `vrdma_data_process` | `3.09%` |
| `vrdma_data_check_req_timeout` | `0.83%` |

未保留实验：

- `VRDMA_TCP_DIRECT_RX=0` A/B：READ64 基本无收益，READ512 略退；不作为默认方向。
- READ response 专用 `resp_wr_batch_max=512`：READ64 单轮约 `1.095 Mpps`，perf 仍由 `recv` 主导；已回滚。

当前判断：

- 两个明确的 O(N) 空扫热点已清掉，但端到端 READ64 吞吐没有同步抬升，说明它们主要是 CPU waste，不是当前临界瓶颈。
- 下一阶段应优先研究 fabric TCP RX/syscall 路径、guest/kernel completion 路径或协议级 READ response 组织方式；继续在 data copy / pending 表上抠 ns 价值不大。

## 2026-06-24 V2 可回退边界

已新增 runtime mode 边界，避免 V2 实验污染 V1/V1.5 保底路径：

- backend 默认 `v15`，保持 V1.5/TCP fabric 稳定线。
- V2 DPDK raw fabric 必须显式使用 `--vrdma-mode v2 --fabric-backend dpdk`。
- `--fabric-backend dpdk` 没有配套 `--vrdma-mode v2` 时直接拒绝启动。
- guest rdma-core provider 默认 `v15`；V2 provider 实验必须显式设置 `VRDMA_PROVIDER_MODE=v2`。
- 后续 CQ/completion、post_send/poll_cq、single-port L2 等风险实验都应挂到 V2 mode 后面。

下一步验证顺序：

1. 本地/远端编译。
2. `VRDMA_FABRIC_CHANNELS=1` 跑短矩阵，必须接近 V1 baseline。
3. `VRDMA_FABRIC_CHANNELS=2` 跑短矩阵，先观察是否稳定、READ 是否退化。
4. 如果稳定，再测试 `4/8` channel。
5. 只有 channel 多连接稳定后，再进入 per-channel worker/lcore 绑定。
