# vRDMA 代码库调研与上游提交就绪度评估

> 文档版本：2026-06-09  
> 调研范围：`/mnt/sda5/Code_vhost_user_rdma`  
> 涉及组件：DPDK、Linux Kernel、QEMU、rdma-core

---

## 1. 概述

`/mnt/sda5/Code_vhost_user_rdma` 是一个 **VirtIO RDMA（vRDMA）四件套集成实验环境**，并非单一 git 单体仓库。四套代码分别位于：

| 组件 | 目录 | 角色 |
|------|------|------|
| DPDK 后端 | `dpdk/app/vhost-rdma/` | Host 侧 vhost-user RDMA 后端 |
| Linux 内核驱动 | `linux-6.16.8/drivers/infiniband/hw/virtio/` | Guest 侧 IB 驱动 |
| QEMU 设备 | `qemu-8.2.0/hw/rdma/` + `hw/virtio/` | virtio 设备 + PCI 前端 |
| rdma-core 提供者 | `rdma-core-virtio-rdma/providers/virtio/` | userspace verbs provider |

**结论（摘要）：**

- **工程完整性**：高——四件套已打通，RC/UD + fabric 在测试环境可运行。
- **产品可用性**：中高——适合内部迭代与客户交付，文档与手工测试较全。
- **上游提交就绪度**：**低**——目前 **不具备** 作为整体直接向上游社区提交的条件。

---

## 2. 目录结构

```
/mnt/sda5/Code_vhost_user_rdma/
├── dpdk/                              # DPDK 24.11-rc3（含 git）
│   ├── app/vhost-rdma/                # ★ 主后端 dpdk-vhost-rdma
│   ├── app/vrdma-ib-bw/               # ibv_vrdma_bw 基准测试
│   └── _local_backups/                # 跨树快照备份
├── linux-6.16.8/                      # 内核树
│   └── drivers/infiniband/hw/
│       ├── virtio/                    # ★ 活跃 vrdma 驱动
│       └── virtio_refactor/           # 重构实验目录
├── qemu-8.2.0/                        # QEMU 8.2
│   ├── hw/rdma/vhost-user-rdma.c
│   └── hw/virtio/vhost-user-rdma-pci.c
├── rdma-core-virtio-rdma/             # rdma-core fork
│   ├── providers/virtio/
│   └── smoke/                         # smoke 测试脚本
└── *.tar.gz                           # 历史快照归档
```

> **说明：** 无顶层 `kernel/` 目录，内核树为 `linux-6.16.8/`；rdma-core 目录名为 `rdma-core-virtio-rdma/`。

---

## 3. 端到端架构

```
┌─────────────────────────────────────────────────────────────┐
│                        Guest VM                              │
│  ┌──────────┐    ┌──────────────────┐    ┌──────────────┐  │
│  │ ibv_* /  │───▶│ rdma-core        │───▶│ linux vrdma  │  │
│  │ perftest │    │ providers/virtio │    │ .ko          │  │
│  └──────────┘    └──────────────────┘    └──────┬───────┘  │
└──────────────────────────────────────────────────│──────────┘
                                                   │ virtqueues
┌──────────────────────────────────────────────────│──────────┐
│                        QEMU 8.2                   │          │
│  ┌────────────────────┐    ┌─────────────────────┐│          │
│  │ vhost-user-rdma-pci│───▶│ vhost-user-rdma     │◀┘          │
│  └────────────────────┘    └──────────┬──────────┘           │
└───────────────────────────────────────│──────────────────────┘
                                        │ vhost-user socket
┌───────────────────────────────────────│──────────────────────┐
│                   Host (DPDK)         │                      │
│  ┌────────────────────────────────────▼──────────────────┐   │
│  │              dpdk-vhost-rdma (rdma_data.c)             │   │
│  │  ┌─────────────────┐    ┌──────────────────────────┐  │   │
│  │  │ fabric v1       │    │ fabric v2                │  │   │
│  │  │ TCP/UNIX sync   │    │ DPDK raw ethertype 0xA55A  │  │   │
│  │  └─────────────────┘    └────────────┬─────────────┘  │   │
│  └────────────────────────────────────────│────────────────┘   │
└───────────────────────────────────────────│────────────────────┘
                                            ▼
                                     物理网卡 (DPDK PMD)
```

### 3.1 共享标识与 ABI 粘合

| 项目 | 值 / 位置 |
|------|-----------|
| VirtIO 设备 ID | `VIRTIO_ID_RDMA = 42`（`linux-6.16.8/include/uapi/linux/virtio_ids.h`） |
| PCI 设备 ID | `PCI_DEVICE_ID_VIRTIO_RDMA = 0x1016` |
| IB 驱动 ID | `RDMA_DRIVER_VIRTIO` |
| ABI 版本 | `VIRTIO_RDMA_ABI_VERSION = 1` |
| 配置结构体 | `struct virtio_rdma_config`（QEMU header + DPDK `rdma_common.h`） |
| 默认 vhost socket | `/tmp/vhost-user-rdma` |

### 3.2 与 VMware pvrdma 的区别

以下路径属于 **另一套架构**，与本文 virtio-vRDMA **无关**：

- `qemu-8.2.0/hw/rdma/vmw/`
- `rdma-core-virtio-rdma/providers/vmw_pvrdma/`

---

## 4. 各组件详情

### 4.1 Linux Kernel

**路径：** `linux-6.16.8/drivers/infiniband/hw/virtio/`

| 文件 | 用途 |
|------|------|
| `vrdma_main.c` | virtio 驱动 probe/remove |
| `vrdma_dev.c` / `vrdma_dev.h` | 设备与队列初始化 |
| `vrdma_ib.c`（~3200 行） | IB core ops、post_send/recv、mmap |
| `vrdma_queue.c` | 控制 virtqueue 命令路径 |
| `vrdma_netdev.c` | netdev 绑定（GID/MAC） |
| `vrdma_abi.h` / `vrdma_mmap.h` | userspace ABI |
| `vrdma_selftest.c` | 内核 RC ping-pong 自测模块（已移出正式 RFC） |

**已实现功能：**

- 注册为 `RDMA_DRIVER_VIRTIO`，设备名 `vrdmaN`
- 控制 virtqueue + 每 CQ / 每 QP（SQ/RQ）virtqueue
- Verbs：PD/CQ/QP/MR/AH 生命周期，RC + UD
- SEND / RDMA_READ / RDMA_WRITE / atomic
- 用户态 mmap CQ ring 与 QP SQ/RQ ring
- RoCE 风格以太网链路层，GID 由配对 netdev MAC 派生

**实验目录：** `virtio_refactor/`——行为等价、结构更清晰，据 `COMPARE.md` 已通过 checkpatch。

---

### 4.2 rdma-core

**路径：** `rdma-core-virtio-rdma/providers/virtio/`

| 文件 | 用途 |
|------|------|
| `virtio_rdma.c`（~1300+ 行） | 主 provider |
| `virtio.c` / `virtio.h` | vring / notify 辅助 |
| `virtio_rdma_abi.h` | provider 侧 ABI |
| `kernel-headers/rdma/virtio_rdma_abi.h` | 发布用 UAPI 头文件 |

**已实现功能：**

- libibverbs provider，匹配 `RDMA_DRIVER_VIRTIO`，名称 `"vrdma"`
- 完整 userspace 数据路径：mmap CQ/SQ/RQ、post_send/recv、poll_cq
- 软件 AH（RoCE/global，要求 GRH）
- 调试环境变量：`VRDMA_PROVIDER_DEBUG`、`VRDMA_PROVIDER_PROFILE` 等

---

### 4.3 QEMU

**路径：** `qemu-8.2.0/hw/rdma/` + `hw/virtio/`

| 文件 | 用途 |
|------|------|
| `hw/rdma/vhost-user-rdma.c` | 核心设备逻辑 |
| `hw/virtio/vhost-user-rdma-pci.c` | PCI 封装 |
| `include/hw/virtio/vhost-user-rdma.h` | 设备结构体 |
| `include/standard-headers/rdma/virtio_rdma.h` | VirtIO 配置布局 |

**已实现功能：**

- 设备类型 `vhost-user-rdma`（`TYPE_VHOST_USER_RDMA`）
- PCI 设备 `vhost-user-rdma-pci`，Red Hat vendor + `PCI_DEVICE_ID_VIRTIO_RDMA`
- vhost-user chardev 后端连接，断线重连
- 默认 65 队列（1 ctrl + 32 CQ + 16 QP × 2），最大 256，队列深度 1024
- 配对 virtio-net 绑定：`paired-netdev` / `paired-net-mac` → 写入 `virtio_rdma_config.reserved`

**构建：** `CONFIG_VHOST_USER_RDMA`（`hw/rdma/Kconfig`，Linux + VIRTIO + VHOST_USER 时默认 y）

**版权来源：** `virtio_rdma.h` 为 Bytedance（2021）；`vhost-user-rdma.c` 为 Kylinsoft/Kylinos（2025）。

---

### 4.4 DPDK 后端

**路径：** `dpdk/app/vhost-rdma/`

| 文件 | 用途 |
|------|------|
| `rdma_main.c` | EAL 初始化、CLI、主循环 |
| `rdma_common.h` | 共享结构体、资源上限、virtio 命令布局 |
| `rdma_dev.c` | 每 VM 设备状态 |
| `rdma_data.c`（~5000 行） | WR 解码、CQE 生成、kernel/userspace WQE ABI 自动检测 |
| `rdma_ctrl.c` | 控制面（QUERY_PORT、CQ/PD/QP/MR/GID verbs） |
| `rdma_fabric.c` + `fabric/` | fabric 子系统调度 |
| `fabric/fabric_v1_tcp.c` | fabric v1：TCP/UNIX |
| `fabric/fabric_v2_dpdk.c` | fabric v2：DPDK raw，ethertype **0xA55A** |

**已实现功能：**

- DPDK 应用 `dpdk-vhost-rdma`，vhost-user + vDPA 注册
- 单端口配对 CLI：`--paired-net-mac`、`--paired-net-ifname`、`--fabric-peer-mac`
- runtime mode 边界：默认 `--vrdma-mode v15`，V2 必须显式 `--vrdma-mode v2 --fabric-backend dpdk`
- fabric 后端选择：`--fabric-backend tcp|dpdk`
- RQ-full 模式：`drop` / `backpressure`
- 资源上限（`rdma_common.h`）：16 QP、32 CQ、512 MR、1MB fabric WR payload 等

**缺失项：** `dpdk/app/meson.build` 列出 `vhost-rdma-netgw`，但对应源码目录不存在（可能为计划项或遗留条目）。

---

## 5. 主要源文件速查

```
Guest 应用     → rdma-core-virtio-rdma/providers/virtio/virtio_rdma.c
Guest 内核     → linux-6.16.8/drivers/infiniband/hw/virtio/vrdma_ib.c
QEMU           → qemu-8.2.0/hw/rdma/vhost-user-rdma.c
Host 后端      → dpdk/app/vhost-rdma/rdma_data.c
                 dpdk/app/vhost-rdma/rdma_fabric.c
                 dpdk/app/vhost-rdma/fabric/fabric_v2_dpdk.c
ABI 头文件     → virtio_rdma_abi.h（kernel + rdma-core）
                 virtio_rdma.h（QEMU）
基准测试       → dpdk/app/vrdma-ib-bw/vrdma_ib_bw.c
```

---

## 6. 功能完成度

依据 `VRDMA_CAPABILITY_STATUS.zh-CN.md` 与代码检索：

| 已实现 | 缺失 / 不完整 |
|--------|---------------|
| PD / CQ / QP / MR / AH | **无 SRQ** |
| RC + UD | **组播不完整** |
| SEND / RDMA_READ / RDMA_WRITE / atomic | **无 live migration** |
| fabric v1（TCP/UNIX）+ fabric v2（DPDK raw） | fabric WR 上限 1MB 等产品限制 |
| 单端口配对、GID/MAC 绑定 | netdev same-slot fallback hack |
| kernel smoke + perftest 脚本 | **无 CI 自动化门禁** |

---

## 7. 测试覆盖

| 层级 | 已有内容 | 自动化程度 |
|------|----------|------------|
| Kernel | `ibv_rc_pingpong` / `ib_write_bw` / `ib_read_bw` | 手工回归 |
| rdma-core | `smoke/vrdma_bw_smoke_*.sh` | Shell smoke，未接入 CI |
| rdma-core | `vrdma_ib_bw.c` → `ibv_vrdma_bw` | 手工集成（见 `INTEGRATE.txt`） |
| DPDK 归档 | `tools/vrdma_ib_write_bw_sweep_*.sh` | 手工性能脚本 |
| 文档 | `VRDMA_TEST_CASE_SUITE.zh-CN.md`（L0–L6 矩阵） | **设计文档**，非可执行 CI |
| DPDK 上游测试 | `dpdk/dts/` 等 | **无 vhost-rdma 条目** |
| QEMU | — | **无专项测试** |

**参考工具：** `ibv_devinfo`、`ibv_rc_pingpong`、`ib_write_bw`、`ib_read_bw`、perftest 套件。

---

## 8. 上游提交就绪度评估

### 8.1 总判断

| 维度 | 评估 |
|------|------|
| 工程完整性 | **高** |
| 产品可用性 | **中高** |
| 上游提交就绪度 | **低——目前不具备直接提交条件** |

更准确地说：

- **完整方案**（含 DPDK fabric v2、单端口配对、broker 等）→ **不适合、不应整体 upstream**
- **「标准 VirtIO-RDMA 核心」** → 有潜力，但需大量拆分与打磨后方可讨论 upstream

---

### 8.2 阻塞项

#### （1）无上游标准与规范

- `VIRTIO_ID_RDMA = 42` 及整套 ABI 均为 **out-of-tree 自定义**
- 上游 Linux / QEMU / rdma-core **尚无** 对应 virtio-rdma 设备规范
- 需先推动 **virtio 设备 spec + UAPI ABI 设计评审**，而非直接提交 patch

#### （2）产品私有实现与可上游部分未分离

工程计划任务 **K-11**（「明确可上游部分与产品私有实现的边界」，P2）尚未完成。

以下属于 **产品/私有扩展**，不应与核心混入同一 patch series：

| 模块 | 说明 |
|------|------|
| fabric v2 | 自定义 ethertype `0xA55A` |
| 单端口配对 | DPDK `--paired-net-mac` 等逻辑 |
| cross-backend broker | TCP sync / broker 模式 |
| netdev same-slot fallback | 代码注释与能力文档均标明 **不适合上游化** |

#### （3）代码与仓库卫生不达标

- 仅 `dpdk/` 有 git；linux / qemu / rdma-core **在此目录不是独立 git 仓库**
- 大量 `.bak`、`temp.c`、`*.c~`、build 产物、`virtio_refactor/` 实验目录
- 代码残留 TODO：
  - kernel `vrdma_ib.c`：`TODO: Set wc[i].qp`
  - kernel `vrdma_queue.c`：`TODO: inline data cap check`
  - rdma-core `virtio_rdma.c`：`TODO: wc[i].qp_num`、debug `printf`
- rdma-core 硬编码路径：`/home/xwm/rdma-core-virtio-rdma/lib/libvirtio`

工程计划任务 **U-01**（「清理 provider 调试打印、TODO 和开发残留」，P0）尚未全面完成。

#### （4）ABI 不稳定

- ABI 版本虽声明为 `1`，但存在多份 `before_doorbell_page_offset` 备份，说明 **近期仍有变更**
- 文档警告：kernel ↔ provider 偏移漂移会导致 SQ 解析失败

#### （5）测试与 CI 不足

- 无接入 kernel / QEMU / rdma-core / DPDK 任一上游 CI 的门禁
- QEMU、DPDK 侧零自动化测试

#### （6）文档与维护者体系缺失

- 内部中文工程文档齐全，但 **无英文 upstream-facing 文档**
- 各树 **MAINTAINERS 无 virtio-rdma 条目**
- 版权来源混杂（Bytedance 2021、Kylinos/Kylinsoft 2020–2025）
- 存在专利披露材料 → **需法务/合规审查**

#### （7）功能缺口

上游审查通常会关注的缺失项：

- 无 SRQ
- 无 live migration
- netdev 配对 hack 仍在
- 资源上限硬编码

---

### 8.3 就绪度分项表

| 评估项 | 状态 | 依据 |
|--------|------|------|
| 编码风格 | 参差不齐 | DPDK 符合 RTE 惯例；kernel 有 `temp.c`、`.bak` 残留；QEMU PCI 文件 tab/space 混用 |
| 提交卫生 | 差 | 跨树无统一 git 历史；大量日期戳备份 |
| Feature flag | 部分 | Kconfig `INFINIBAND_VIRTIO_RDMA`；QEMU `CONFIG_VHOST_USER_RDMA`；环境变量 `VRDMA_*` |
| ABI 稳定性 | 脆弱 | 版本号 1 但近期仍有 doorbell offset 等变更 |
| 文档 | 内部强、对外弱 | 中文工程文档全；无英文 spec；无 virtio-rdma 正式设备规范 |
| 测试 | 仅手工/smoke | 无 CI；有自测模块与 smoke 脚本 |
| 许可证 | 来源混杂 | Bytedance + Kylinos + DPDK BSD；有专利披露 |
| 功能完整度 | 实验/产品可用 | RC/UD 可用；缺 SRQ、迁移、完整组播 |
| 产品 vs 上游边界 | 已识别未落地 | 工程计划 K-11 待完成 |

---

## 9. 若走 upstream 的建议路径

### 9.1 阶段规划

| 阶段 | 内容 |
|------|------|
| **第 0 步** | 完成 **K-11**：划定「标准 virtio-rdma 核心」与「Kylinos fabric / 单端口产品层」边界 |
| **第 1 步** | 冻结 `virtio_rdma` ABI v1；补齐 ABI 回归测试；清理 TODO / debug / `.bak` |
| **第 2 步** | 先推 **virtio 设备规范**（config、queue 布局、命令语义），通过 OASIS virtio 或社区评审 |
| **第 3 步** | 分树提交，建议顺序：**QEMU 设备模型 → kernel 驱动 → rdma-core provider** |
| **第 4 步** | fabric v2 / 单端口 / broker **保留在产品树**，不进入上游 patch series |

### 9.2 DPDK 后端说明

- `vhost-rdma` 依赖 `ALLOW_INTERNAL_API`，与 QEMU 紧耦合
- 上游 DPDK 接受难度通常 **高于** kernel / QEMU
- 建议长期 **out-of-tree** 维护，或单独评估社区兴趣后再推进

### 9.3 可上游「最小核心」范围（建议保留）

- virtio 设备 config 与 queue 布局（`virtio_rdma.h`）
- 控制面命令语义（CQ/QP/MR/PD 创建销毁）
- Guest kernel 驱动基础 verbs 路径（不含 netdev same-slot hack）
- rdma-core provider 基础 mmap + post/poll 路径（清理 debug 后）
- QEMU vhost-user-rdma 设备模型（不含产品级配对逻辑的可选剥离）

### 9.4 建议明确排除在上游之外

- fabric v2（ethertype `0xA55A`）及全部 DPDK raw datapath
- cross-backend broker / TCP fabric sync
- netdev same-slot fallback
- 单端口 `--paired-net-*` 绑定逻辑
- 专利相关 fastpath 与 fabric resource sync 产品实现
- 硬编码路径、环境变量调试框架（可改为标准 debugfs/tracepoint）

---

## 10. 相关文档索引

| 文档 | 路径 | 主题 |
|------|------|------|
| 能力矩阵 | `_archive_.../VRDMA_CAPABILITY_STATUS.zh-CN.md` | 各层能力现状 |
| 工程计划 | `_archive_.../VRDMA_ENGINEERING_PLAN.zh-CN.md` | 阶段交付、K-11 / U-01 |
| 测试矩阵 | `_archive_.../VRDMA_TEST_CASE_SUITE.zh-CN.md` | L0–L6 测试分类 |
| fabric v2 设计 | `_archive_.../VRDMA_FABRIC_V2_DESIGN.zh-CN.md` | 产品 fabric 设计 |
| 单端口架构 | `docs/VRDMA_SINGLE_PORT_ARCHITECTURE.zh-CN.md` | 单物理端口目标架构 |
| 单端口 bringup | `docs/VRDMA_SINGLE_PORT_BRINGUP_RUNBOOK.zh-CN.md` | 运维跑通手册 |
| 性能报告 | `_archive_.../VRDMA_RDMA_WRITE_PERF_REPORT_2026-06-02.zh-CN.md` | RDMA WRITE 扫频 |
| 双机双 VM 报告 | `_archive_.../VRDMA_DUAL_HOST_DUAL_VM_TEST_REPORT_2026-05-03.zh-CN.md` | 跨机测试 |

> 归档文档路径前缀：`dpdk/app/vhost-rdma/_archive_20260605_cleanup/docs/`

---

## 11. 一句话总结

**当前 vRDMA 栈工程完整、产品路径清晰，适合继续内部迭代与交付；但作为整体不具备向上游社区直接提交的条件。** 若目标是 upstream，应先提炼「标准 VirtIO-RDMA 最小核心」，完成 ABI 冻结、代码清理、英文规范与 CI 门禁，再按 QEMU → kernel → rdma-core 顺序推进；DPDK fabric 与单端口产品层宜长期 out-of-tree。

---

*本文档由代码库检索自动生成，供内部评审与 upstream 规划使用。*
