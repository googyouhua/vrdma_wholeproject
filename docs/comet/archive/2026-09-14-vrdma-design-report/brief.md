# Outcome

产出一份完整的中文设计报告 `docs/design-report.zh-CN.md`，覆盖 vRDMA 全项目（guest 内核驱动、rdma-core provider、QEMU 设备模型、DPDK vhost-rdma 后端 v15 主线 + hybrid 实验分支、脚本与验证工具链、manifests）。读者通过这一份报告能理解整个项目从 guest 用户态 verbs 调用到物理网卡的完整运转过程；关键机制细化到 API 级别（函数名 + 文件 + 行号）。

# Scope

- 新建单个文件 `docs/design-report.zh-CN.md`（中文）。
- 覆盖范围 = 全项目：
  1. 项目定位与端到端架构总览（README/architecture.md 的链路 + 各层职责分界）。
  2. guest 内核驱动（components/kernel）：virtio probe、IB ops 表、控制队列命令执行器、virtqueue 拓扑、CQE 中断与 poll_cq、MR 两级/平坦页表、mmap 用户态数据面、netdev 三级绑定。
  3. rdma-core provider（components/rdma-core）：注册与匹配、verbs ops 全表、老式 write ABI + mmap vring/doorbell、v15/v2 双模式、kick 合并、能力限制。
  4. QEMU 设备（components/qemu）：VIRTIO_ID_RDMA、队列拓扑 1+32+2N、config 空间（195B + reserved 扩展）、vhost-user 消息交互与 config 双向同步、热重连、职责分界。
  5. DPDK 后端 v15（components/dpdk/app/vhost-rdma-v15）：控制面（VRDMA_CMD_* 全表）、数据面（SQ/RQ 轮询、opcode 分派、SEND/RDMA_WRITE/RDMA_READ/ATOMIC 执行、CQE 批量推送）、内存翻译（GPA→HVA）、多核 worker。
  6. fabric 转发面：fabric_v1_tcp（TCP 回退线）与 fabric_v2_dpdk（自定义 EtherType 帧格式、HELLO/QP_REG/MR_REG、WR/WR_BATCH/WR_RESP、分片重组、RX 分流到 paired TAP、远端 MR 注册与 one-sided fast path）。
  7. hybrid 实验分支：size-based 路由（阈值、middle 策略）、与 v15 的集成现状（router 已编入 v15 构建图、dispatch 仍为 stub）。
  8. 构建体系与组件来源（manifests/components.yaml：上游版本、补丁系列、构建顺序）。
  9. 测试与验证工具链（run-vrdma-vm.sh、mooncake-guest/*、vrdma-ib-bw、test-matrix、三层验证流程、已知问题清单）。
- 每个模块包含"模块职责 → 关键数据结构 → 关键 API（函数名@文件:行号）→ 运转流程"。
- 包含至少一次端到端数据流走查（如一次 RDMA WRITE 与一次 RDMA READ 从 guest post_send 到对端内存/回数据的全过程），以及一次控制面命令（CREATE_QP）的走查。

# Non-goals

- 不修改任何源代码、构建脚本或现有文档。
- 不做性能分析报告或新性能测试（只引用已有验证结论）。
- 不展开 legacy pvrdma（QEMU 切片内 Oracle/RedHat 遗留代码）的实现细节，仅说明它与主线无关。
- 不复制大段源码；以结构与流程叙述 + API 引用为主。

# Acceptance examples

- A1: `docs/design-report.zh-CN.md` 存在、为中文、标题与目录完整，可直接从仓库阅读。
- A2: 报告开头给出端到端链路图（ibv_* → rdma-core provider → guest 内核驱动 → QEMU vhost-user-rdma → DPDK vhost-rdma 后端 → 物理 NIC）与各层职责分界表。
- A3: 内核驱动章节覆盖：VIRTIO_ID_RDMA=42 注册、ib_device_ops 表（driver_id/uverbs_abi_ver）、vrdma_exec_verbs_cmd 同步命令执行器、virtqueue 拓扑 1+32+2N 与 qpn%num_data_queues 分桶、vrdma_cq_ack/poll_cq 路径、MR 页表（两级/平坦）、mmap vring+doorbell 用户态数据面、netdev 三级绑定，并含函数名@文件:行号。
- A4: rdma-core provider 章节覆盖：hca_table 匹配、virtio_rdma_ctx_ops 全表（含未实现项）、老式 write() ABI + mmap vring/doorbell、kick 合并策略、v15/v2 双模式与环境变量、限制清单（无 inline/SRQ/组播）。
- A5: QEMU 章节覆盖：设备类型与 PCI 代理、virtio_rdma_config 195 字节布局及 reserved 扩展（配对 MAC、num_data_queues）、vhost-user 消息清单（GET/SET_CONFIG、SET_MEM_TABLE、SET_VRING_* 等）、CONFIG双向同步、后端热重连、"QEMU 纯透传"职责分界。
- A6: DPDK v15 控制面章节覆盖 VRDMA_CMD_* 命令到处理函数的映射（rdma_ctrl.c）与资源规模常量（VRDMA_MAX_QP=16 等）。
- A7: DPDK v15 数据面章节覆盖：vrdma_process_sq/process_rq 轮询、vrdma_handle_send 的 opcode 分派、SEND/RDMA_WRITE/RDMA_READ/ATOMIC 的本地与远端两条执行路径、vrdma_cq_push 与批量优化、rte_vhost_va_from_guest_pa 的 GPA→HVA 翻译、多核 worker 模型。
- A8: fabric 转发章节覆盖：vrdma_fabric_ops 抽象、v1 TCP 与 v2 DPDK 的选择方式（--vrdma-mode/--fabric-backend）、v2 帧格式（VRDMA_V2_ETHERTYPE + vrdma_v2_hdr）、HELLO/QP_REG/GID_REG/MR_REG 同步、WR/WR_BATCH/WR_RESP/WR_ACK_BATCH、MTU 分片与 FRAG_ACK、RX 中非 vRDMA 流量转发到 paired TAP、远端 MR fast path。
- A9: hybrid 章节覆盖：size-based 路由思想、阈值环境变量（VRDMA_HYBRID_SMALL_MAX/LARGE_MIN/MIDDLE_POLICY）、控制面恒走 TCP、响应路径三方案与 pending-req 选择、与 v15 的集成现状与阻塞点。
- A10: 构建与来源章节覆盖四个组件的上游基线与补丁系列（manifests/components.yaml）及推荐构建顺序。
- A11: 验证工具链章节覆盖 run-vrdma-vm.sh 关键参数、mooncake-guest 五个脚本用途、ibv_vrdma_bw 用法与特性、三层验证流程（verbs smoke → perftest → Mooncake）与单 VM loopback 结论的适用边界。
- A12: 报告含端到端数据流走查：至少一次 RDMA WRITE、一次 RDMA READ、一次控制面 CREATE_QP，从 guest API 到最终内存操作/网络帧逐步说明经过的函数。
- A13: 报告含"设计决策与已知问题"章节：至少覆盖 abi 版本约定、is_user 响应长度区分、非页对齐翻译修复、后端热重连、QEMU config 优先、能力限制（inline/SRQ/组播/2G MR 上限）等。

# Constraints and invariants

- 报告语言为中文（zh-CN）。
- 单文件输出到 `docs/design-report.zh-CN.md`；不改动仓库其他文件。
- API 引用格式统一为 `函数名@文件:行号` 或 `文件:行号`；不得虚构行号——写入报告前行号须来自本次调研结果。
- 不暴露私有路径/主机名；与仓库既有公共文档的信息一致，如有出入以代码为准并在报告中注明。
- 遵守仓库语言政策：公共入口文档英文，本报告作为中文实现笔记放在 docs/（与 rdma-backend-send-path.zh-CN.md 同级）。

# Decisions

- D1: 工作区隔离 = current（用户选择，当前目录直接产出，不建分支/worktree）。
- D2: 报告语言 = 中文（用户选择）。
- D3: 覆盖范围 = 全项目，含 hybrid 实验分支、脚本、manifests、验证工具链（用户选择）。
- D4: 输出位置 = `docs/design-report.zh-CN.md` 单文件（用户选择，与现有中文实现笔记同级）。
- D5: 结构采用"总览 → 逐模块（职责/数据结构/API/流程）→ 数据流走查 → 构建与验证 → 设计决策与已知问题"。

# Open questions

（无遗留阻塞问题）

# Verification expectations

- 逐条核对 A1–A13 是否在报告中有对应内容且与代码事实一致（抽核至少 6 处 API 引用的函数与文件存在）。
- 报告与现有公共文档（architecture.md、source-map.md、mooncake-vrdma-validation.md）无明显矛盾。
- Markdown 结构完整（标题层级、目录、表格渲染正常）。
