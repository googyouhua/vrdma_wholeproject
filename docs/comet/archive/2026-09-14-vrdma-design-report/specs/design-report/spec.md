# Spec: vRDMA 全项目设计报告（docs/design-report.zh-CN.md）

本 Spec 描述交付后的 `docs/design-report.zh-CN.md` 必须具备的完整内容结构。该报告是一份独立的中文设计文档，读者（维护者/新工程师）仅凭此报告即可理解 vRDMA 项目从 guest 用户态 verbs 调用到物理网卡收发的完整运转过程。

## 1. 文档总体要求

- 语言：中文；单一 Markdown 文件，路径 `docs/design-report.zh-CN.md`。
- 结构：包含文档头（标题、一句话定位、适用读者）、目录、正文章节（见 §2）、附录术语表（可选）。
- 每个模块章节统一采用四段式：模块职责 → 关键数据结构 → 关键 API（`函数名@文件:行号`）→ 运转流程。
- API 引用必须真实存在（行号来自实际代码），禁止虚构。
- 不包含大段源码粘贴；不包含私有路径/主机名。

## 2. 必备章节与内容要求

### 2.1 项目定位与架构总览
- 一段项目定位（vRDMA Public Archive：kernel/QEMU/rdma-core/DPDK 四组件 virtio RDMA 栈）。
- 端到端链路：`ibv_*/perftest → rdma-core provider → guest 内核 vRDMA 驱动 → QEMU vhost-user-rdma → DPDK vhost-rdma 后端 → 物理 NIC/fabric`，配 ASCII 图。
- 各层职责分界表（谁实现 verbs 语义、谁解析 virtqueue、谁收发包）。
- 关键设计总原则：QEMU 纯透传、数据面直通 virtqueue（vhost-user）、GPA→HVA 直接翻译、软件实现全部 IB 资源与状态机。

### 2.2 guest 内核驱动（components/kernel）
必须覆盖的事实：
- 基线 linux v6.16.8、补丁系列 `kernel-linux-6.16.8-vrdma-upstream-clean`（10 patches）。
- 设备注册：`VIRTIO_ID_RDMA=42`、驱动名 `vrdma`、probe 流程（先 `virtio_device_ready` 再 `ib_register_device` 的顺序约束）。
- `ib_device_ops` 表：driver_id=RDMA_DRIVER_VIRTIO、uverbs_abi_ver=1，主要 ops 与函数名。
- virtqueue 拓扑：1 控制 + max_cq(32) 条 CQ 队列 + 2×num_data_queues 条数据队列；QP→数据队列按 `qpn % num_data_queues` 分桶。
- 控制命令：`enum vrdma_verbs_cmd`（18 条命令）、同步执行器 `vrdma_exec_verbs_cmd`（忙等、5s 超时、超时泄漏策略）。
- 用户态数据面：ioctl/uverbs_cmd_mask、mmap vring + WQE/CQE 环 + doorbell 页、用户 QP 的 post_send/post_recv 在内核被旁路、响应长度区分 is_user 的约定。
- CQE 路径：`vrdma_cq_ack` 中断 → comp_handler；`vrdma_poll_cq` CQE 缓冲循环复用。
- MR：get_dma_mr / 两级页表 alloc_mr（512 页/表，上限 2M 页） / reg_user_mr 平坦页表 + map_mr_sg（`ib_sg_to_pages`）。
- GID/netdev：MAC 生成 link-local GID、ADD_GID/DEL_GID、netdev 三级绑定策略（模块参数/config MAC/同 slot virtio-net）。
- 能力边界：无 SRQ、单端口、单 comp vector、AH 纯软件。

### 2.3 rdma-core provider（components/rdma-core)
必须覆盖的事实：
- 补丁系列 `rdma-core-virtio-rdma-v1`（4 patches）、`rdma_provider(virtio ...)` 构建注册、`hca_table` 匹配（driver_id + "vrdma" 名）。
- `virtio_rdma_ctx_ops` 全表（query_device…create_ah…free_context），未实现项（SRQ、组播 attach）。
- ABI：老式 write() 命令（`ibv_cmd_*`）+ 三条 DECLARE_DRV_CMD 自定义响应 + mmap（SQ/RQ/CQ vring、notifier 页）。
- 数据面：split-vring 缓冲池、`vring_publish_avail`/`vring_get_one`、doorbell `writew`、`slow_doorbell` 降级、kick 合并（outstanding 0→N 才 kick）。
- 双模式：v15（默认稳定）/ v2（CQ shadow ring、READ 死锁缓解、RC 单 WR 快路径），相关环境变量。
- 对后端的契约：WQE/CQE 线格式与 DPDK 侧结构对应；仅 RC/UD；拒绝 inline；仅 RoCE/以太网 AH。
- 限制：无 wc.qp_num 回填、忙等待、深度封顶。

### 2.4 QEMU vhost-user-rdma（components/qemu）
必须覆盖的事实：
- 补丁系列 `qemu-8.2.0-vhost-user-rdma-v1`（6 patches）；切片内 legacy pvrdma 代码与主线无关。
- 设备：`TYPE_VHOST_USER_RDMA`、`vhost-user-rdma-pci` PCI 代理、device id VIRTIO_ID_RDMA、特性位。
- 队列拓扑：`num_queues = 1 + 32 + 2*data_queue_pairs`、深度 1024、上限 256；`data-queue-pairs` 属性。
- config 空间：`struct virtio_rdma_config` 195 字节字段表；reserved 扩展（配对 MAC + VALID flag、num_data_queues），三方共享约定。
- vhost-user 交互：GET/SET_FEATURES、GET/SET_CONFIG、CONFIG_CHANGE、SET_MEM_TABLE、SET_VRING_*；`VHOST_SET_CONFIG_TYPE_FRONTEND` 扩展。
- 生命周期：realize/等连接/connect/start/stop；chardev 断开重连的热恢复路径（`vhost_user_rdma_event`、BH、恢复 start）。
- 职责分界：不解析任何 virtio 请求；data_queue_pairs 与配对 MAC 注入是它仅有的"逻辑"。

### 2.5 DPDK 后端 v15（components/dpdk/app/vhost-rdma-v15）
必须覆盖的事实：
- 资源规模与常量（VRDMA_MAX_QP=16、MAX_CQ=32、MAX_MR=512 等）；QP 状态机 RESET→INIT→RTR→RTS。
- 控制面：vq0 上 `VRDMA_CMD_*` 命令表（rdma_ctrl.c:1424 的 switch），命令到处理函数映射。
- 数据面主循环：主 lcore + ≤2 data workers（VRDMA_MULTI_LCORE）；`vrdma_process_sq`/`vrdma_process_rq`；desc chain 映射与 `vrdma_map_desc`。
- `vrdma_handle_send` 分派：SEND/WITH_IMM、RDMA_WRITE(/WITH_IMM)、RDMA_READ、ATOMIC(CAS/FAA)；本地 peer 与远端 backend 两条执行路径。
- 内存：`rte_vhost_va_from_guest_pa` GPA→HVA、MR rkey 校验与 access 位检查、非页对齐地址处理。
- CQE：`vrdma_cq_push`/`_defer`、批量推送与 write_ack fast/batch、pending_req 池与超时重试、rq_full drop/backpressure。
- 启动模式：`--vrdma-mode v15|v2` 与 `--fabric-backend tcp|dpdk` 的绑定/拒绝规则。

### 2.6 fabric 转发面（fabric_v1_tcp / fabric_v2_dpdk）
必须覆盖的事实：
- `vrdma_fabric_ops` 抽象（fabric.h）与两条实现；v1 TCP（稳定回退线）概述。
- v2 帧格式：VRDMA_V2_ETHERTYPE、`vrdma_v2_hdr`（16B 字段表）、消息类型枚举（HELLO…WR_BATCH）。
- 节点发现与路由：HELLO/HELLO_ACK、GID→MAC→backend_id；QP_REG/GID_REG/MR_REG 状态同步（远端 MR 表）。
- 数据传输：WR、WR_BATCH、WR_RESP、WR_ACK_BATCH；MTU 分片（vrdma_v2_frag_hdr）与 FRAG_ACK。
- one-sided 执行：远端后端代为 RDMA_WRITE/READ 到本地 guest 内存；remote MR fast path 直接读写省一次往返。
- 单口分流：RX 循环中非 vRDMA EtherType 报文按目的 MAC 转发到 paired TAP（AF_PACKET）；guest 从 TAP 出向注入物理口。

### 2.7 hybrid 实验分支
- size-based 路由：阈值 `VRDMA_HYBRID_SMALL_MAX=4096`/`VRDMA_HYBRID_LARGE_MIN=65536`、middle 策略（reject/tcp/dpdk）、`vrdma_hybrid_classify`/`resolve_backend`/`control_backend`。
- 控制面恒走 TCP；响应路径三方案与 pending-req 表选择。
- 集成现状：`hybrid_router.c` 已编入 v15 构建图（meson.build），`hybrid_fabric_dispatch.c` 仍为 stub；三个集成阻塞点。

### 2.8 组件来源与构建（manifests + build）
- manifests/components.yaml 四组件表（上游 repo/tag、补丁系列名、status）。
- 推荐构建顺序（kernel → rdma-core → QEMU → DPDK）与各组件构建命令要点。

### 2.9 测试与验证工具链
- `run-vrdma-vm.sh`：必填环境变量、memfd share=on、`data-queue-pairs=16,num-queues=65`、同 slot multifunction 配对。
- mooncake-guest 五脚本（mc-meta/mc-target/mc-initiator/mc-store-verify/vrdma-bw/lat-test.sh）用途与关键参数。
- `ibv_vrdma_bw`：用法、信号策略/停滞诊断特性。
- 三层验证流程：verbs smoke → perftest → Mooncake TransferEngine/Store；单 VM loopback 结论仅证正确性。
- 已修复的关键 bug 摘要（至少：非页对齐翻译、is_user 误分类、RING_RESET、2G MR、双 NIC GID）。

### 2.10 端到端数据流走查（必须独立成章）
三条完整走查，逐步列出经过的函数（guest → 物理/对端）：
1. 控制面：guest `ibv_create_qp` → provider ioctl → 内核 `vrdma_create_qp` → CVQ CREATE_QP → 后端 `vrdma_cmd.c` 处理 → uresp/mmap。
2. RDMA WRITE：`ibv_post_send` → provider fast path → vring/doorbell → 后端 `vrdma_process_sq` → `vrdma_handle_rdma_write` →（本地 peer 直拷 / 远端 fabric 帧）→ 对端 guest 内存 → ACK/CQE。
3. RDMA READ：post_send → 后端 → 远端 MR 读取 → WR_RESP 回传 → 本地 SGE → CQE（含 v2 shadow ring 交互）。

### 2.11 设计决策与已知问题
至少覆盖：ABI 版本=1 的三方锁定、响应长度区分 is_user、QEMU config 值优先于后端、后端热重连、控制命令超时泄漏策略、kick 合并、能力限制（inline/SRQ/组播/2G MR/单端口）、迁移能力弱、非页对齐翻译修复位置。

## 3. 验收矩阵映射

报告章节与 brief 验收项对应：§2.1→A1/A2；§2.2→A3；§2.3→A4；§2.4→A5；§2.5→A6/A7；§2.6→A8；§2.7→A9；§2.8→A10；§2.9→A11；§2.10→A12；§2.11→A13。
