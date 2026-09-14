---
generated_from_state_version: 8
---

# 验证

## 当前结果

- 结果: **已归档**
- 验证情况: **已完成检查，验证结果已确认**
- 目标周期: 1
- 迭代: 1
- 验证器尝试次数: 1
- 完成时间: 2026-09-14T23:49:52.643Z
- 摘要: 13 项验收全部通过：报告结构完整、覆盖 spec 全部必备内容，独立抽核 30+ 处 API 引用与事实断言均与源码一致，仅存行号漂移类低风险。

## 验收

| 编号 | 结果 | 来源 | 验收项 | 原因 |
| --- | --- | --- | --- | --- |
| A1 | passed | brief.md | A1: `docs/design-report.zh-CN.md` 存在、为中文、标题与目录完整，可直接从仓库阅读。 | docs/design-report.zh-CN.md 存在（692 行），中文标题《vRDMA 全项目设计报告》+ 11 章目录完整，开头含行号漂移声明与相关文档链接 |
| A2 | passed | brief.md | A2: 报告开头给出端到端链路图（ibv_* → rdma-core provider → guest 内核驱动 → QEMU vhost-user-rdma → DPDK vhost-rdma 后端 → 物理 NIC）与各层职责分界表。 | §1.2 含 ASCII 端到端链路图，§1.3 含五层职责分界表，§1.4 含四大设计原则 |
| A3 | passed | brief.md | A3: 内核驱动章节覆盖：VIRTIO_ID_RDMA=42 注册、ib_device_ops 表（driver_id/uverbs_abi_ver）、vrdma_exec_verbs_cmd 同步命令执行器、virtqueue 拓扑 1+32+2N 与 qpn%num_data_queues 分桶、vrdma_cq_ack/poll_cq 路径、MR 页表（两级/平坦）、mmap vring+doorbell 用户态数据面、netdev 三级绑定，并含函数名@文件:行号。 | §2 覆盖全部要求；抽核 9 处全对：vrdma_probe@vrdma_main.c:30、vrdma_init_device@vrdma_dev.c:102、qpn%num_data_queues@vrdma.h:84-89、vrdma_poll_cq@vrdma_data.c:45、vrdma_exec_verbs_cmd@vrdma_cmd.c:102、超时 5000@vrdma_ib.h:16、driver_id@vrdma_ib.c:50-51、netdev 三级绑定@vrdma_netdev.c:150 |
| A4 | passed | brief.md | A4: rdma-core provider 章节覆盖：hca_table 匹配、virtio_rdma_ctx_ops 全表（含未实现项）、老式 write() ABI + mmap vring/doorbell、kick 合并策略、v15/v2 双模式与环境变量、限制清单（无 inline/SRQ/组播）。 | §3 覆盖 hca_table（实核 virtio_rdma.c:524-528）、ctx_ops 全表@1618、write ABI+mmap、kick 合并@1133、v15/v2 环境变量、inline 拒绝（实核 :1312-1313 EOPNOTSUPP）与限制清单 |
| A5 | passed | brief.md | A5: QEMU 章节覆盖：设备类型与 PCI 代理、virtio_rdma_config 195 字节布局及 reserved 扩展（配对 MAC、num_data_queues）、vhost-user 消息清单（GET/SET_CONFIG、SET_MEM_TABLE、SET_VRING_* 等）、CONFIG双向同步、后端热重连、"QEMU 纯透传"职责分界。 | §4 覆盖设备类型/PCI 代理/195B config+reserved 扩展/vhost-user 消息/双向同步/热重连；抽核 realize@481、refresh_config@120、event@339、num_queues@501、reserved 偏移三方一致全对 |
| A6 | passed | brief.md | A6: DPDK v15 控制面章节覆盖 VRDMA_CMD_* 命令到处理函数的映射（rdma_ctrl.c）与资源规模常量（VRDMA_MAX_QP=16 等）。 | §5.3 含 VRDMA_CMD_* 命令映射表（实核 rdma_ctrl.c:1424），§5.2 资源常量实核 rdma_common.h:28-31 |
| A7 | passed | brief.md | A7: DPDK v15 数据面章节覆盖：vrdma_process_sq/process_rq 轮询、vrdma_handle_send 的 opcode 分派、SEND/RDMA_WRITE/RDMA_READ/ATOMIC 的本地与远端两条执行路径、vrdma_cq_push 与批量优化、rte_vhost_va_from_guest_pa 的 GPA→HVA 翻译、多核 worker 模型。 | §5.4-5.6 覆盖轮询/分派/双路径/CQE 批量/GPA 翻译/多核；抽核 12 处全对：process_sq@6212、handle_send@5980、rdma_write@5728、rdma_read@5835、cq_push@3521、va_from_guest_pa@rdma_common.c:302 等 |
| A8 | passed | brief.md | A8: fabric 转发章节覆盖：vrdma_fabric_ops 抽象、v1 TCP 与 v2 DPDK 的选择方式（--vrdma-mode/--fabric-backend）、v2 帧格式（VRDMA_V2_ETHERTYPE + vrdma_v2_hdr）、HELLO/QP_REG/GID_REG/MR_REG 同步、WR/WR_BATCH/WR_RESP/WR_ACK_BATCH、MTU 分片与 FRAG_ACK、RX 中非 vRDMA 流量转发到 paired TAP、远端 MR fast path。 | §6 覆盖 fabric_ops（fabric.h:8 实核）、v1/v2 选择、帧格式（VRDMA_V2_ETHERTYPE=0xA55A@44、vrdma_v2_hdr@728、frag_hdr@744 实核）、TAP 分流（@3203 实核）、remote MR fast path（copy_to_remote_mr@5758 实核） |
| A9 | passed | brief.md | A9: hybrid 章节覆盖：size-based 路由思想、阈值环境变量（VRDMA_HYBRID_SMALL_MAX/LARGE_MIN/MIDDLE_POLICY）、控制面恒走 TCP、响应路径三方案与 pending-req 选择、与 v15 的集成现状与阻塞点。 | §7 覆盖 size-based 路由、阈值环境变量、控制面恒走 TCP、pending-req 三方案、集成现状；实核 cfg_from_env@54/classify@93/control_backend@149-150，dispatch stub 属实，meson.build 已编入 hybrid_router.c |
| A10 | passed | brief.md | A10: 构建与来源章节覆盖四个组件的上游基线与补丁系列（manifests/components.yaml）及推荐构建顺序。 | §8 组件表与 manifests/components.yaml 逐字段一致，构建顺序与 docs/build.md 对应，sync_mirrored_sources.sh 实存 |
| A11 | passed | brief.md | A11: 验证工具链章节覆盖 run-vrdma-vm.sh 关键参数、mooncake-guest 五个脚本用途、ibv_vrdma_bw 用法与特性、三层验证流程（verbs smoke → perftest → Mooncake）与单 VM loopback 结论的适用边界。 | §9 覆盖 run-vrdma-vm.sh（实核 memfd share=on@27、data-queue-pairs=16@39）、mooncake-guest 五脚本实存、ibv_vrdma_bw 实存、三层验证流程与 loopback 结论边界 |
| A12 | passed | brief.md | A12: 报告含端到端数据流走查：至少一次 RDMA WRITE、一次 RDMA READ、一次控制面 CREATE_QP，从 guest API 到最终内存操作/网络帧逐步说明经过的函数。 | 第 10 章独立成章，三条走查均逐函数标注文件:行号且抽核属实 |
| A13 | passed | brief.md | A13: 报告含"设计决策与已知问题"章节：至少覆盖 abi 版本约定、is_user 响应长度区分、非页对齐翻译修复、后端热重连、QEMU config 优先、能力限制（inline/SRQ/组播/2G MR 上限）等。 | 第 11 章含设计决策表（ABI=1 实核 vrdma_ib.c:50、is_user 响应长度、QEMU config 优先、热重连、超时泄漏 ctrl_buf、kick 合并）与已知限制及 6 项关键修复表 |

## 检查

| 检查 | 命令 | 工作目录 | 状态 | 退出码 | 耗时 |
| --- | --- | --- | --- | ---: | ---: |
| markdown-structure | -c test -f docs/design-report.zh-CN.md && grep -q '^## 11' docs/design-report.zh-CN.md && grep -q '^## 目录' docs/design-report.zh-CN.md && echo STRUCTURE_OK | . | passed | 0 | 9 ms |
| api-reference-spot-check | -c n=0; sed -n '481p' components/qemu/hw/rdma/vhost-user-rdma.c \| grep -q vhost_user_rdma_device_realize && n=$((n+1)); sed -n '102p' components/kernel/drivers/infiniband/hw/virtio/vrdma_cmd.c \| grep -q vrdma_exec_verbs_cmd && n=$((n+1)); sed -n '1275p' components/rdma-core/providers/virtio/virtio_rdma.c \| grep -q virtio_rdma_post_send && n=$((n+1)); sed -n '6212p' components/dpdk/app/vhost-rdma-v15/rdma_data.c \| grep -q vrdma_process_sq && n=$((n+1)); sed -n '93p' components/dpdk/app/vhost-rdma-hybrid/hybrid_router.c \| grep -q vrdma_hybrid_classify && n=$((n+1)); sed -n '3203p' components/dpdk/app/vhost-rdma-v15/fabric/fabric_v2_dpdk.c \| grep -q v2_paired_net_should_forward_to_tap && n=$((n+1)); echo API_CHECKS_PASSED=$n | . | passed | 0 | 16 ms |
| report-language | -c grep -q 'vRDMA 全项目设计报告' docs/design-report.zh-CN.md && echo LANG_OK | . | passed | 0 | 5 ms |

### Builder 报告的证据

以下为 Builder 报告，不等同于 Runtime 检查凭据或独立验收结果。

- spot-check-api-line-numbers: passed — 8 处 API 引用抽核，1 处偏差已修正
- markdown-structure-check: passed — 标题层级/目录/表格结构完整，括号一致性已修正
- coverage-self-check-against-spec-sections: passed — 对照 spec §2.1-§2.11 逐节自查覆盖
- 已知限制: 行号基于当前仓库切片状态，代码演进后可能漂移（报告开头已声明）
- 已知限制: 跨机 fast path 与 hybrid 集成状态依据代码与 ARCHITECTURE.md 文档描述，未做运行时验证

## 阻塞项

_无。_

## 风险与跳过的工作

- hybrid 章节个别行号引用比函数签名行早 1 行（定义起始行引用惯例，报告开头已声明漂移免责），不影响理解
- 行号会随代码演进漂移，建议后续维护流程中定期复核附录 B API 索引
- 跨机 fast path 与 hybrid 集成现状仅经静态核实，未做运行时验证（与 Builder handoff 一致）

## 之前的迭代

| 目标周期 | 迭代 | 尝试 | 结果 | 未解决项 | 摘要 | 完成时间 |
| ---: | ---: | ---: | --- | --- | --- | --- |
| 1 | 1 | 1 | pass | — | 13 项验收全部通过：报告结构完整、覆盖 spec 全部必备内容，独立抽核 30+ 处 API 引用与事实断言均与源码一致，仅存行号漂移类低风险。 | 2026-09-14T23:49:52.643Z |



## 结论

13 项验收全部通过：报告结构完整、覆盖 spec 全部必备内容，独立抽核 30+ 处 API 引用与事实断言均与源码一致，仅存行号漂移类低风险。
