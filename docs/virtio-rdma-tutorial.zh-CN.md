# virtio-rdma 深入教程：从 verbs 到虚拟化 RDMA 数据面

> 面向第一次接触 RDMA、但熟悉 C 和 Linux 基本概念的读者。
> 目标不是背 API，而是建立一套能解释“为什么这样设计”的模型。
> 代码取自本仓库的 `components/` 切片，路径都相对于仓库根目录。
> 仓库里另有一份偏索引的 `docs/design-report.zh-CN.md`，本文更侧重从零把设计讲通。代码演进后，以 `components/` 下的实际实现为准。

## 目录

1. [先建立 RDMA 的最小模型](#1-先建立-rdma-的最小模型)
2. [普通 RDMA 软件栈长什么样](#2-普通-rdma-软件栈长什么样)
3. [virtio-rdma 全景](#3-virtio-rdma-全景)
4. [guest 内核驱动：把 virtio 设备变成 IB 设备](#4-guest-内核驱动把-virtio-设备变成-ib-设备)
5. [rdma-core provider：用户态数据面的另一半](#5-rdma-core-provider用户态数据面的另一半)
6. [QEMU：只做设备模型和通道](#6-qemu只做设备模型和通道)
7. [DPDK 后端：真正实现 RDMA 语义的地方](#7-dpdk-后端真正实现-rdma-语义的地方)
8. [RoCEv2：真实报文长什么样，这个后端又做了什么](#8-rocev2真实报文长什么样这个后端又做了什么)
9. [关键设计决策与取舍](#9-关键设计决策与取舍)
10. [端到端走查：一次 RDMA WRITE 的完整旅程](#10-端到端走查一次-rdma-write-的完整旅程)
11. [动手实验与阅读路线](#11-动手实验与阅读路线)
12. [附录：术语、文件地图与调试清单](#12-附录术语文件地图与调试清单)

---

## 1. 先建立 RDMA 的最小模型

### 1.1 一次发送，两种完全不同的路径

普通的 socket 发送，数据要经过内核协议栈。应用调用 `send()`，数据从用户缓冲区拷进内核 socket 缓冲区，网卡再通过 DMA 把内核缓冲区发到链路上。接收端反过来：网卡把数据放进内核缓冲区，内核协议栈处理，最后拷贝到应用缓冲区。

```mermaid
flowchart TB
    TA["应用缓冲区"] --> TK["内核协议栈<br/>socket 缓冲"] --> TN["本端网卡"] --> TW["链路"] --> TN2["对端网卡"] --> TK2["对端内核<br/>socket 缓冲"] --> TB["对端应用缓冲区"]
```

RDMA 把中间的内核段落去掉，让两端的网卡直接读写应用注册过的内存。

```mermaid
flowchart TB
    RA["应用缓冲区<br/>已注册 MR"] --> RN["本端 RDMA 网卡"] --> RW["链路"] --> RN2["对端 RDMA 网卡"] --> RB["对端应用缓冲区<br/>已注册 MR"]
```

RDMA 的全称是 Remote Direct Memory Access，远程直接内存访问。它把“发一条消息”换成另一件事：让本端网卡把数据从一块已经登记过的用户内存里取出来，放到链路上；让对端网卡把数据直接写进一块已经登记过的用户内存里。

这里的“直接”有两层含义：

- 不经过远端 CPU。远端应用不需要调用 `recv()`，远端内核也不参与数据搬运。
- 不经过本端内核协议栈。数据从用户缓冲区直接交给网卡，或者从网卡直接回到用户缓冲区。

代价是内存必须提前“注册”。操作系统要把这些页钉住，不允许换出，还要把页表交给网卡，并生成一把钥匙。之后网卡才能在没有 CPU 帮忙的情况下访问这些页。

### 1.2 网卡凭什么能替 CPU 干活

RDMA 网卡不是普通的“收发帧”设备，它更像一个会解析队列的 DMA 引擎。它需要三样东西：

1. **一块描述工作的内存**。应用把“从哪个地址读、写到哪里、多少字节”写成一个固定格式的结构，称为 WQE（Work Queue Entry，工作队列元素），放进队列里。
2. **一个通知机制**。应用写完 WQE 后，往网卡的一个寄存器写一个值，这个动作叫 ringing the doorbell，中文常叫“敲门铃”。网卡看到门铃，就知道队列尾指针动了。
3. **一块报告完成的内存**。网卡完成工作后，往 Completion Queue（CQ，完成队列）里写一条 CQE（Completion Queue Entry，完成队列元素）。应用轮询 CQ 就能知道哪条请求完成了，状态是什么。

```mermaid
flowchart LR
    subgraph MEM["应用进程内存"]
        WQE["WQE 环<br/>描述要做什么"]
        DATA["数据缓冲区<br/>已注册 MR"]
        CQE["CQE 环<br/>描述做完了什么"]
    end
    APP["应用"] -->|"1. 写 WQE"| WQE
    APP -->|"2. 敲门铃"| DB["网卡寄存器"]
    DB --> NIC["RDMA 网卡"]
    WQE --> NIC
    NIC <-->|"3. DMA 读写"| DATA
    NIC -->|"4. 写 CQE"| CQE
    APP -->|"5. 轮询"| CQE
```

这套“队列 + 门铃 + 完成队列”的接口，是 RDMA 性能的来源，也是后面所有虚拟化设计的骨架。它把一次网络操作从“一次系统调用 + 一次内核拷贝”变成“用户态写几个字节 + 一次 MMIO 写”。批量提交时，多条 WQE 可以共用一次门铃。

### 1.3 五个对象

RDMA 的 verbs API 看起来很多，核心对象只有五个。

| 对象 | 全称 | 作用 | 你可以把它想成 |
|---|---|---|---|
| PD | Protection Domain | 保护域，把 MR、QP 放进同一个权限边界 | 一个命名空间 |
| MR | Memory Region | 注册过的内存，带 lkey/rkey 和访问权限 | 一块拿到“通行证”的内存 |
| QP | Queue Pair | 一对队列：SQ 发，RQ 收；带连接状态 | 一条双向通道 |
| CQ | Completion Queue | 收集 WQE 的完成记录 | 完成事件收件箱 |
| WR / WQE | Work Request / Entry | 应用提交的一次工作请求及其内存编码 | 一张工单 |

它们的关系：

```mermaid
flowchart TB
    PD["PD 保护域"] --> MR["MR 注册内存<br/>lkey 本地钥匙 / rkey 远程钥匙"]
    PD --> QP["QP 队列对"]
    PD --> CQ["CQ 完成队列"]
    QP --> SQ["SQ 发送队列<br/>WQE 环"]
    QP --> RQ["RQ 接收队列<br/>WQE 环"]
    SQ --> CQ
    RQ --> CQ
    APP["应用"] -->|"ibv_post_send"| SQ
    APP -->|"ibv_post_recv"| RQ
    APP -->|"ibv_poll_cq"| CQ
```

几个新手最容易混淆的点：

**lkey 和 rkey 是两把不同的钥匙。** lkey 用于本端网卡访问本地 MR，通常由本端 QP 的 WQE 携带；rkey 用于远端网卡访问这块 MR，由远端发来的 RDMA WRITE/READ 携带。注册 MR 时两个 key 都会生成。远端只有拿到 rkey 和虚拟地址，才能对你的内存做 one-sided 操作。

**SGE 是 scatter/gather entry。** 一个 WR 可以指向多个不连续的内存块，每个块用 `{addr, length, lkey}` 描述。网卡按顺序把它们拼成一条消息。这样应用不需要为了发送而把数据拷到一块连续缓冲区。

**WQE 是 WR 在内存里的编码。** 应用看到的是 `struct ibv_send_wr`，provider 把它翻译成设备能读的 WQE。不同厂商的 WQE 格式不同，这正是 provider 存在的原因。

**CQE 里最重要的字段是 `wr_id`。** 它是应用自己填的 64 位值，网卡原样带回。应用用它把完成事件对应回自己的请求。`status` 表示成功或失败，`opcode` 表示完成的是 SEND、RDMA WRITE 还是 READ，`byte_len` 是实际传输字节数。

### 1.4 两种操作：双边的 SEND 和单边的 WRITE/READ

RDMA 的 verbs 操作可以分成两类。

| 操作 | 远端需要什么 | 远端 CPU 参与吗 | 完成在哪里 |
|---|---|---|---|
| SEND / RECV | 远端必须先 post 一个 RECV WQE，提供接收缓冲区 | 不需要，但远端应用要提前挂缓冲区 | 发送端有 send CQE，接收端有 recv CQE |
| RDMA WRITE | 远端 MR 的 rkey + 虚拟地址 | 不需要 | 只有发送端有 CQE |
| RDMA READ | 远端 MR 的 rkey + 虚拟地址 | 不需要 | 只有发送端有 CQE，数据回到本地 SGE |
| ATOMIC | 远端 MR 的 rkey + 地址 | 不需要 | 只有发送端有 CQE，返回旧值 |

SEND 是“把消息送到对方的接收队列”，像寄快递，对方要先准备好收件箱。RDMA WRITE 是“直接往对方内存里写”，像拿到对方仓库钥匙后自己开门放货。READ 是“直接从他家仓库取货”。ATOMIC 是“在他家仓库里做一个原子操作”。

单边操作是 RDMA 最特别的地方，也是虚拟化后端最需要小心实现的地方。远端 CPU 完全不参与，意味着协议栈必须能仅凭 rkey 和地址完成权限校验和内存访问。如果没有 rkey 校验，任何能发包的人都能改别人的内存。

### 1.5 RC 连接是怎么建立的

最常用的 QP 类型是 RC（Reliable Connection，可靠连接）。它提供：

- 一对一连接，一个 QP 只对另一端一个 QP。
- 可靠传输，丢包会重传，顺序由 PSN 保证。
- 消息边界保留，SEND 一次就是一条消息。

RC 的 QP 有一个状态机：

```mermaid
stateDiagram-v2
    [*] --> RESET
    RESET --> INIT: ibv_modify_qp
    INIT --> RTR: 设置对端 QPN、GID、RQ PSN
    RTR --> RTS: 设置 SQ PSN、超时、重试次数
    RTS --> SQD: 排空发送队列
    SQD --> RTS
    RTS --> ERR: 出错
    ERR --> RESET
```

- **RESET**：刚创建，不能收发。
- **INIT**：本地初始化完成，知道自己的端口和 P_Key。
- **RTR**（Ready to Receive）：知道对端 QPN、对端 GID、接收 PSN，可以收包。
- **RTS**（Ready to Send）：知道发送 PSN、重试参数，可以发包。

建立连接需要交换 QPN、GID、PSN 等信息。RDMA 本身不规定怎么交换，应用通常用带外通道完成。perftest 用一条 TCP 连接交换这些参数；RoCE 的 CM（Connection Manager）则用 MAD 消息。交换完成后，双方各自调用 `ibv_modify_qp`，把 QP 从 RESET 推到 RTS。

PSN（Packet Sequence Number）是 RC 的包序号。真实 RDMA 网卡给每个包编号，接收端按 PSN 排序、检测丢包，ACK 里带回 PSN。这个机制让 RC 能在有损网络上保持可靠。后面会看到，virtio-rdma 的后端保存了 PSN 字段，但它的 fabric 并不使用真实的 RDMA PSN。

---

## 2. 普通 RDMA 软件栈长什么样

### 2.1 分层

一台装了 RDMA 网卡的 Linux 机器，用户态和内核态大致是这样分工的：

```mermaid
flowchart TB
    APP["应用 / perftest / Mooncake"] --> IBV["libibverbs<br/>通用 verbs API"]
    IBV --> PROV["provider DSO<br/>libmlx5.so / libvirtio-rdma.so"]
    IBV --> KCTL["内核 uverbs + ib_core<br/>/dev/infiniband/uverbsN"]
    KCTL --> DRV["硬件驱动<br/>mlx5_ib / vrdma"]
    DRV --> HW["RDMA 网卡"]
    PROV -.->|"控制路径：ibv_cmd_*"| KCTL
    PROV -->|"数据路径：mmap 队列 + 门铃"| HW
```

`libibverbs` 是通用库，负责加载 provider、解析设备、提供 `ibv_*` API。provider 是一个共享库，由设备驱动通过 sysfs 里的 `driver` 名字匹配。比如 Mellanox 网卡匹配 `libmlx5.so`，本项目的虚拟设备匹配 `libvirtio-rdma.so`。

provider 的存在是为了把“通用 verbs 语义”和“厂商特定的硬件格式”分开。`ibv_post_send` 的参数是通用的 `ibv_send_wr`，但真正写进 WQE 的字节布局、门铃寄存器的地址、CQ 的内存布局，每个厂商都不一样。这些细节都封在 provider 里。

### 2.2 控制路径和数据路径

RDMA 的软件栈把控制路径和数据路径分得很清楚。

**控制路径**走内核：

1. 应用调用 `ibv_create_qp`。
2. provider 调用 `ibv_cmd_create_qp`，把参数打包成 uverbs 命令。
3. 命令通过 `write()` 写到 `/dev/infiniband/uverbsN`，进入内核 `ib_uverbs`。
4. `ib_uverbs` 分配核心对象（`ib_qp`、`ib_cq` 等），调用驱动注册的 `ib_device_ops`。
5. 驱动和硬件打交道，返回句柄和 mmap 参数。

**数据路径**尽量不走内核：

1. 创建 QP/CQ 时，provider 通过 mmap 把队列内存和门铃页映射进用户进程。
2. `ibv_post_send` 直接在用户态写 WQE、更新 avail 索引、写门铃。
3. 网卡自己 DMA 读 WQE、读写数据、写 CQE。
4. 完成事件通过中断或用户态轮询被应用看到。

这就是所谓的 kernel bypass。内核仍然拥有设备、分配资源、处理中断，但每条 WQE 的提交不经过系统调用。

### 2.3 RDMA core 里的对象

内核的 RDMA core 提供了一套设备模型。驱动要做的事，是注册一个 `ib_device`，填一张 `ib_device_ops` 表。

| 核心对象 | 谁分配 | 驱动私有结构通常怎么放 |
|---|---|---|
| `ib_device` | 驱动调用 `ib_alloc_device` | 私有结构嵌入 `ib_device`，用 `container_of` 取回 |
| `ib_ucontext` | uverbs 为每个用户进程创建 | 驱动私有结构嵌入 `ib_ucontext` |
| `ib_pd` | uverbs 分配 | 驱动私有结构嵌入 `ib_pd` |
| `ib_cq` | uverbs 分配 | 驱动私有结构嵌入 `ib_cq` |
| `ib_qp` | uverbs 分配 | 驱动私有结构嵌入 `ib_qp` |
| `ib_mr` | uverbs 分配 | 驱动私有结构嵌入 `ib_mr` |

这种“核心对象在前，驱动私有数据在后”的布局，是 Linux 内核里很常见的写法。`vrdma.h` 里的 `struct vrdma_dev`、`struct vrdma_qp`、`struct vrdma_cq` 都是这个模式。

驱动通过 `ib_device_ops` 把具体实现挂到核心对象上。`vrdma_ib.c` 里的 ops 表可以按功能分成几组：

| 类别 | 主要 ops |
|---|---|
| 设备与端口 | `query_device`、`query_port`、`query_gid`、`get_port_immutable`、`get_netdev` |
| 资源创建 | `alloc_pd`、`create_cq`、`create_qp`、`create_ah`、`alloc_ucontext` |
| 数据路径 | `post_send`、`post_recv`、`poll_cq`、`req_notify_cq` |
| 内存注册 | `get_dma_mr`、`alloc_mr`、`reg_user_mr`、`dereg_mr`、`map_mr_sg` |
| 资源销毁 | `destroy_qp`、`destroy_cq`、`dealloc_pd`、`dealloc_ucontext` |

`uverbs_cmd_mask` 是另一张表，决定哪些用户态命令可以进入驱动。`vrdma_ib.c` 打开了 GET_CONTEXT、CREATE_COMP_CHANNEL、QUERY_DEVICE/PORT、PD/QP/CQ/MR/AH 的创建和销毁、POST_SEND/POST_RECV、POLL_CQ、REQ_NOTIFY_CQ 等。没有列进去的命令，内核直接返回 `EOPNOTSUPP`。这套“ops 表 + 命令白名单”就是 RDMA core 的驱动接口。

驱动还要声明自己支持哪些 uverbs 命令，也就是 `uverbs_cmd_mask`。如果应用调用了一个没被声明的命令，内核会直接返回 `EOPNOTSUPP`，不会走到驱动。

### 2.4 为什么 ABI 版本这么重要

provider 和内核驱动之间有一套二进制接口。`ibv_cmd_*` 结构体的字段顺序、大小、对齐，必须和内核侧完全一致。RDMA core 用 `uverbs_abi_ver` 做版本匹配，provider 也会检查 `match_min_abi_version` 和 `match_max_abi_version`。

这个项目把 ABI 版本固定为 1，并且在四个组件里同时使用：

- 内核驱动 `vrdma_ib.c` 里的 `uverbs_abi_ver = VIRTIO_RDMA_ABI_VERSION`。
- provider `virtio_rdma.c` 里的 `match_min/max_abi_version`。
- 内核和 provider 共享的 `virtio_rdma_abi.h`。
- DPDK 后端 `rdma_common.h` 里复刻的 WQE/CQE 结构。

任何一方改了结构体布局，另外三方都要同步。这是后面很多“看起来奇怪”的设计的根源。

### 2.5 普通硬件和这个项目的对应关系

| 通用 RDMA 概念 | 普通硬件实现 | virtio-rdma 实现 |
|---|---|---|
| 设备发现 | PCIe 网卡 + 驱动 | virtio-pci 设备 + `vrdma.ko` |
| 控制命令 | 驱动写硬件命令队列/寄存器 | 驱动发 CVQ 命令给 DPDK 后端 |
| WQE 格式 | 厂商硬件定义 | `vrdma_cmd_post_send` / `virtio_rdma_cmd_post_send` |
| 门铃 | 写网卡 BAR 里的 UAR | 写 virtio-pci notify 页 |
| CQE | 网卡 DMA 写 CQ 内存 | 后端进程 memcpy 写 CQ 环 |
| MR 页表 | 网卡页表 + MTT | 驱动把 GPA 页表交给后端，后端自己翻译 |
| 可靠性 | 网卡硬件 RC 引擎 | 后端软件 + TCP/自定义 fabric |
| 中断 | MSI-X | vhost call eventfd → QEMU 注入中断 |

理解这张表，就理解了 virtio-rdma 的基本思路：**保留 RDMA 的队列接口和对象模型，把“网卡执行 WQE”换成“后端进程执行 WQE”**。

---

## 3. virtio-rdma 全景

### 3.1 为什么需要虚拟化 RDMA

把物理 RDMA 网卡给虚拟机用，常见有三条路：

1. **PCI passthrough**。把整块网卡交给一个 VM。性能最好，但一块网卡只能给一个 VM，不能热迁移，宿主机也不能用。
2. **SR-IOV**。网卡切出多个 VF，每个 VM 一个 VF。性能好，但需要硬件支持，VF 数量有限，迁移仍然麻烦。
3. **半虚拟化**。VM 里看到一个虚拟 RDMA 设备，真正的语义由宿主机的软件后端实现。性能不如前两种，但灵活、可迁移、可共享、可在软件里补功能。

virtio-rdma 走的是第三条路。guest 里跑的是标准的 `libibverbs` 应用，看到的是一块名为 `vrdma0` 的 IB 设备。这个设备背后不是物理网卡，而是一条 virtio 队列，队列的另一端是宿主机上的 DPDK 后端进程。

### 3.2 四个组件

```mermaid
flowchart TB
    subgraph G["Guest VM"]
        APP["应用<br/>perftest / Mooncake"]
        PROV["rdma-core provider<br/>libvirtio-rdma.so"]
        KDRV["内核驱动<br/>vrdma.ko"]
        VDEV["virtio-rdma 设备<br/>virtio-pci"]
        APP --> PROV
        PROV --> KDRV
        PROV -.->|"数据面 mmap"| VDEV
        KDRV --> VDEV
    end

    subgraph H["Host"]
        QEMU["QEMU<br/>vhost-user-rdma"]
        BE["DPDK 后端<br/>vhost-rdma-v15"]
        NIC["物理网卡<br/>或 TCP 对端"]
        VDEV -->|"控制面：vhost-user 配置"| QEMU
        VDEV -.->|"数据面：共享 vring"| BE
        QEMU --> BE
        BE --> NIC
    end
```

| 组件 | 代码位置 | 职责 | 不做什么 |
|---|---|---|---|
| guest 内核驱动 | `components/kernel/drivers/infiniband/hw/virtio/` | 注册 IB 设备、CVQ 控制命令、mmap 布局、CQ 中断 | 用户 QP 的逐条 WQE 提交 |
| rdma-core provider | `components/rdma-core/providers/virtio/` | verbs API → WQE 线格式、用户态提交与轮询 | QP 状态机、资源分配 |
| QEMU 设备模型 | `components/qemu/hw/rdma/vhost-user-rdma.c` | virtio 设备、config 空间、vhost-user 通道 | 解析任何 RDMA 请求 |
| DPDK 后端 | `components/dpdk/app/vhost-rdma-v15/` | 全部 IB 资源、QP 状态机、WR 执行、CQE、fabric | 感知 guest 进程 |

### 3.3 三个平面

这套系统可以按三个平面来读。

```mermaid
flowchart LR
    subgraph CFG["配置面"]
        C1["virtio config space<br/>设备能力：max_qp / max_cq / max_mr ..."]
    end
    subgraph CTL["控制面"]
        C2["vq0 控制队列 CVQ<br/>CREATE_QP / MODIFY_QP / REG_MR ..."]
    end
    subgraph DAT["数据面"]
        C3["SQ / RQ / CQ vring<br/>WQE 环 / CQE 环 / 门铃页"]
    end
    CFG --> CTL --> DAT
```

**配置面**是 virtio 设备的 config space，里面放着 `max_qp`、`max_cq`、`max_mr`、`max_sge` 等能力。guest 驱动 probe 时一次读出来，填进 `ib_device_attr`。应用调用 `ibv_query_device` 看到的就是这些值。

**控制面**是 vq0，也就是控制 virtqueue（CVQ）。创建/销毁/修改 QP、CQ、PD、MR，以及 GID 的增删，都走这条队列。每条命令是同步的：驱动发出去，忙等完成，读回状态和响应。

**数据面**是其余的 virtqueue。SQ 和 RQ 承载 WQE，CQ 承载 CQE。对用户态 QP，这条路径完全绕过内核：provider 直接写 mmap 进来的 WQE 环，后端直接读同一块内存。

### 3.4 QEMU 为什么不做数据面

QEMU 是一个事件驱动的用户态程序。如果让它逐条处理 RDMA WQE，每条请求都要经过 QEMU 主循环、地址翻译、内存拷贝，性能和可维护性都很差。所以这个项目选择了 vhost-user 架构：

- QEMU 只负责创建设备、协商特性、同步 config、建立 vhost-user 会话。
- 会话建立后，QEMU 把 guest RAM 的内存表、每个 virtqueue 的地址、kick/call eventfd 交给后端。
- 后端直接 mmap guest RAM，直接读写 vring。guest 敲门铃时，eventfd 唤醒后端；后端写 used ring 后，通过 call eventfd 让 QEMU 注入中断。

QEMU 从数据面上“消失”了。

仓库里其实保留了两种 QEMU 侧的实现，值得对比：

```mermaid
flowchart LR
    subgraph A["路径一：QEMU 内 verbs 后端"]
        A1["guest"] --> A2["QEMU rdma_rm<br/>资源映射"] --> A3["rdma_backend<br/>ibv_post_send"] --> A4["宿主机物理网卡"]
    end
    subgraph B["路径二：vhost-user 透传"]
        B1["guest"] --> B2["QEMU<br/>只建 vhost-user 通道"]
        B1 -.->|"vring 直接共享"| B3["DPDK 后端"]
        B2 --> B3
        B3 --> B4["物理网卡或 fabric"]
    end
```

路径一是上游 pvrdma 风格的实现，QEMU 在进程内把 guest 的 WR 翻译成 `ibv_send_wr`，再调用宿主机的 `ibv_post_send`。路径二是本项目的主线，QEMU 不碰数据面。两者并存，但 `vhost-user-rdma` 才是 `VIRTIO_ID_RDMA` 这个设备的主线实现。

### 3.5 一次通信的完整链路

把四个组件串起来，一条 RDMA WRITE 的路径是：

```text
guest 应用 ibv_post_send
  → provider 在 mmap 的 SQ 环里写 WQE，更新 avail，敲门铃
  → 后端被 kick eventfd 唤醒，读 vring，GPA→HVA，解析 WQE
  → 后端校验 rkey，执行写入（本地 peer 直接 memcpy，远端走 fabric）
  → 后端往 CQ 环写 CQE，更新 used，call eventfd
  → QEMU 注入中断，或用户态 provider 直接轮询到 CQE
  → 应用 ibv_poll_cq 拿到完成
```

控制面则是：

```text
guest 应用 ibv_create_qp
  → provider ibv_cmd_create_qp
  → 内核 uverbs → vrdma_create_qp
  → CVQ 命令 → 后端分配 QP
  → 响应带回 qpn 和 mmap 参数
  → provider mmap SQ/RQ，准备用户态数据面
```

接下来按组件拆开看。

---

## 4. guest 内核驱动：把 virtio 设备变成 IB 设备

内核驱动的代码在 `components/kernel/drivers/infiniband/hw/virtio/`。它的第一职责不是“跑数据”，而是让 guest 里的 RDMA core 相信：这里有一块标准的 IB 设备。

### 4.1 probe：注册顺序里藏着一个设计约束

`vrdma_probe` 的顺序很短，但每一步都有原因：

```c
static int vrdma_probe(struct virtio_device *vdev)
{
    vrdev = ib_alloc_device(vrdma_dev, ib_dev);
    vrdev->vdev = vdev;
    vdev->priv = vrdev;
    ...
    vrdma_init_device(vrdev);      /* 读 config，建 virtqueue */
    vrdma_init_netdev(vrdev);      /* 找到配对的 virtio-net */
    virtio_device_ready(vdev);     /* 让后端可以处理 kick */
    vrdma_register_ib_device(vrdev);
}
```

```mermaid
sequenceDiagram
    participant V as virtio bus
    participant D as vrdma_probe
    participant IB as ib_core
    participant B as DPDK 后端
    V->>D: 匹配 VIRTIO_ID_RDMA=42
    D->>D: ib_alloc_device
    D->>D: 读 config space<br/>分配 1 + max_cq + 2*N 条 vq
    D->>D: 绑定配对 netdev
    D->>B: virtio_device_ready<br/>允许后端处理 kick
    D->>IB: ib_register_device
    IB->>D: query_port
    D->>B: CVQ QUERY_PORT
    B-->>D: 端口属性
    IB-->>D: 注册完成
```

注意 `virtio_device_ready` 在 `ib_register_device` 之前。原因是 `ib_register_device` 会触发 `query_port()`，而 `vrdma_query_port` 要发一条 CVQ 命令给后端。如果设备还没 ready，后端收不到 kick，注册就会超时。这是一个很典型的“初始化顺序由跨层调用决定”的例子。

`ib_alloc_device(vrdma_dev, ib_dev)` 分配的是“IB 设备 + 驱动私有数据”一整块内存。`ib_dev` 必须是 `struct vrdma_dev` 的第一个成员，这样 IB core 拿到 `ib_device *` 后可以用 `container_of` 取回 `vrdma_dev`。驱动私有结构嵌入核心对象的写法，在内核 RDMA 驱动里是统一风格。

### 4.2 config space：设备能力从哪来

`vrdma_init_device` 先把 virtio config space 里的字段读出来，填进 `ib_device_attr`。这些字段决定了应用能看到什么：

- `max_qp`、`max_cq`、`max_mr`、`max_pd`：资源上限。
- `max_qp_wr`、`max_send_sge`、`max_recv_sge`：队列深度和 SGE 数量上限。
- `max_mr_size`、`page_size_cap`：内存注册能力。
- `atomic_cap`：是否支持原子操作。
- `max_srq`、`max_srq_wr`、`max_srq_sge`：SRQ 能力，放在 `reserved_tail` 的扩展位置，老后端不填时用默认值。

config space 是“后端说了算，QEMU 可以改一部分”的共享结构。guest 驱动只读，不写。后面会看到，QEMU 会把 `data-queue-pairs` 写进 `reserved_tail[8..11]`，覆盖后端给的值。这是三方约定的一部分。

### 4.3 virtqueue 布局

驱动按照下面的公式分配队列：

```text
total_vqs = 1 + max_cq + 2 * num_data_queues
```

- vq0：控制队列，名字 `vrdma-ctrl`，没有回调。
- vq1 到 vq(max_cq)：每个 CQ 一条队列，名字 `cq.0`、`cq.1`，回调是 `vrdma_cq_ack`。
- 之后：`sq.0`、`rq.0`、`sq.1`、`rq.1` … 每对数据队列两条，没有回调。

```mermaid
flowchart LR
    V0["vq0<br/>control"] --> CQ["vq1..vq32<br/>CQ 0..31"] --> S0["vq33<br/>SQ 0"] --> R0["vq34<br/>RQ 0"] --> S1["vq35<br/>SQ 1"] --> R1["vq36<br/>RQ 1"] --> D["..."]
```

QP 和数据队列的对应关系是：

```c
qidx = qpn % num_data_queues;
sq_vq = 33 + qidx * 2;
rq_vq = sq_vq + 1;
```

`num_data_queues` 来自 config space 的 `reserved_tail[8..11]`。如果它是 0，驱动退化成 `max_qp`，也就是每个 QP 一对队列。

这里有一个值得注意的细节。公式允许“多个 QP 共享一对数据队列”，目的是在 QP 数量多时减少 virtqueue 数量。但当前用户态 WQE 格式里没有 `qpn` 字段，后端是按 QP 分别轮询 `qp->sq_vq` 的。如果两个 QP 真的共享同一条 SQ，后端在轮询第一个 QP 时就会把队列里的 WQE 都消费掉，归属会变得不明确。稳定配置因此让 `num_data_queues = max_qp = 16`，每个 QP 独占一对队列。仓库的 VM 启动脚本用 `data-queue-pairs=16,num-queues=65` 就是这个原因。

这也解释了一个实践中的坑：QEMU 默认 `data-queue-pairs=2`，只给 37 条队列；而后端默认 `VRDMA_NUM_DATA_QUEUES=0`，按 `max_qp=16` 算队列。guest 看到 2 对、后端按 16 对编号，双方对队列拓扑的理解不一致，probe 或后续数据面就会失败。队列数必须三方一致。

### 4.4 CVQ：同步控制命令

控制队列承载 verbs 管理命令。每条命令的格式是：

```text
guest → device:  [cmd: 1 字节][命令请求结构]
device → guest:  [status: 1 字节][命令响应结构]
```

`vrdma_exec_verbs_cmd` 负责组装 scatterlist、kick、等待完成：

```c
sg_init_one(&hdr_sg, &ctrl_buf->cmd, sizeof(ctrl_buf->cmd));
sgs[0] = &hdr_sg;
if (verbs_in)
    sgs[1] = verbs_in;
sg_init_one(&status_sg, &ctrl_buf->status, sizeof(ctrl_buf->status));
sgs[in_num] = &status_sg;
if (verbs_out)
    sgs[in_num + 1] = verbs_out;

virtqueue_add_sgs(vq, sgs, in_num, out_num, ctrl_buf, GFP_KERNEL);
virtqueue_kick(vq);
/* 忙等 virtqueue_get_buf，最多 5 秒 */
```

```mermaid
sequenceDiagram
    participant K as guest 驱动
    participant V as CVQ
    participant B as DPDK 后端
    K->>V: cmd 字节 + 请求结构
    K->>V: virtqueue_kick
    B->>V: 取出描述符链
    B->>B: 分配/修改/释放资源
    B->>V: 填 status 和响应，推 used
    B-->>K: rte_vhost_vring_call
    K->>V: 忙等 virtqueue_get_buf
    K->>K: 检查 status，拷贝响应
```

几个设计点：

**为什么忙等，不用中断？** 控制命令是低频操作，创建 QP、注册 MR 不是热路径。忙等实现简单，不需要为 CVQ 再建一套完成机制。5 秒超时足够覆盖后端调度延迟。

**为什么超时后故意泄漏 `ctrl_buf`？** 如果后端还在 DMA 读这条命令，驱动这时 `kfree` 会造成 use-after-free。驱动选择“宁可漏一块内存，也不冒 UAF 的风险”。这是内核驱动里常见的保守策略：异常路径优先保证安全，泄漏可以用重启或后续清理兜底。

**为什么响应长度能区分用户对象和内核对象？** 内核 QP 的 `CREATE_QP` 响应只有 4 字节（`qpn`），用户 QP 的响应是扩展结构，超过 32 字节。后端用 `cd->out_len > 32` 判断这是用户态 QP，从而选择用户态 WQE 格式解析它的队列。CQ 同理，阈值是 8 字节。这个约定看起来奇怪，但它避免了在命令里额外加一个 `is_user` 字段，也修过一个真实 bug：用户 QP 被按内核 ABI 解析，WQE 字段全错位。

### 4.5 mmap：把队列映射进用户进程

用户态 QP 的低延迟，靠的是把 vring 和 WQE/CQE 环直接映射进应用进程。内核在创建 QP/CQ 时准备好内存，返回 mmap 参数。

SQ 的映射布局：

```text
mmap 起始地址
+---------------------------+
| vring                     |  desc 表 + avail 环 + used 环
+---------------------------+
| WQE 环                    |  max_send_wr 个 WQE 槽
+---------------------------+
| notify 页（可选）          |  virtio-pci modern 的门铃页
+---------------------------+
```

CQ 的映射布局：

```text
mmap 起始地址
+---------------------------+
| vring                     |  desc 表 + avail 环 + used 环
+---------------------------+
| CQE 环                    |  num_cqe 个 CQE 槽
+---------------------------+
```

注意 provider 的代码是按“vring 在前、CQE 环在后”解析的：`cq->vring.kbuf = cq->vring.buf + resp.vq_size`。内核侧 `vrdma_abi.h` 里有一段注释写成“CQE 环在前”，和实际 mmap 顺序不一致，读代码时以 `vrdma_mmap` 的实现为准。

`vrdma_create_qp` 调用 `vrdma_init_mmap_entry`，一次性准备好三块映射：

- `dma_alloc_coherent` 的 WQE 缓冲区，得到 guest 物理地址。
- vring 本身，由 virtio 层分配。
- notify 页，通过 `vp_modern_map_vq_notify` 拿到物理地址和偏移。

然后 `rdma_user_mmap_entry_insert` 注册一个 mmap entry，provider 用返回的 offset 调 `mmap`。`vrdma_mmap` 在缺页时按顺序映射三段：vring、WQE 缓冲、门铃页。provider 拿到基地址后，用 `vring_init_by_off` 重建 `struct vring` 指针，用 `resp.svq_size` 算出 WQE 环的起点。

```mermaid
flowchart TB
    K["vrdma_create_qp"] --> A["dma_alloc_coherent<br/>WQE 环"]
    K --> B["virtqueue 的 vring"]
    K --> C["vp_modern_map_vq_notify<br/>门铃页"]
    A --> D["rdma_user_mmap_entry_insert"]
    B --> D
    C --> D
    D --> E["uresp: offset / size / used_off"]
    E --> P["provider mmap"]
    P --> F["用户态直接读写 vring 和 WQE 环"]
```

CQ 的创建路径类似，但 CQE 环是 `dma_alloc_coherent` 分配的。对内核 CQ，驱动会在创建时把每个 CQE 槽作为 inbuf 挂到 CQ vq；对用户 CQ，这一步由 provider 在用户态完成。

### 4.6 CQ 与中断：CQE 是怎么回到应用的

CQ 的数据结构有点绕，因为一个 CQ 同时有“CQE 环”和“virtqueue”两套索引。

- CQE 环：后端真正写 CQE 的地方，`num_cqe` 个槽。
- CQ vq：每个槽被注册成一个 descriptor。descriptor 的 buffer 地址指向 CQE 槽，长度是 `sizeof(struct vrdma_cqe)`。
- used ring：后端消费一个 descriptor 后，把它的 id 写进 used ring，表示“这个 CQE 槽有数据了”。

```mermaid
sequenceDiagram
    participant P as provider / 内核
    participant V as CQ vq
    participant B as 后端
    participant A as 应用
    P->>V: 预投 N 个 CQE 槽（add_inbuf）
    B->>V: 取一个 avail descriptor
    B->>B: 把 CQE 写进 descriptor.buf
    B->>V: 推 used，记录 desc id
    B-->>P: vring_call 中断
    A->>P: ibv_poll_cq
    P->>V: 读 used ring 和 CQE
    P->>V: 把槽重新 add_inbuf，循环使用
```

内核 CQ 的回调是 `vrdma_cq_ack`：

```c
void vrdma_cq_ack(struct virtqueue *vq)
{
    struct vrdma_dev *rdev = vq->vdev->priv;
    struct vrdma_cq *vcq = rdev->cqs[vq->index - 1];
    if (vcq && vcq->ibcq.comp_handler)
        vcq->ibcq.comp_handler(&vcq->ibcq, vcq->ibcq.cq_context);
}
```

它按 `vq->index - 1` 找到 CQ，然后调用 IB core 注册的 `comp_handler`。应用如果用了 completion channel，就会在 `ibv_get_cq_event` 上醒来；如果纯轮询，就自己读 CQE。

用户 CQ 不经过内核的 `vrdma_poll_cq`。provider 直接读 mmap 的 CQE 环和 used ring，把 CQE 转成 `ibv_wc`，再把槽重新挂回 avail。这就是用户态零系统调用的完成路径。

### 4.7 MR：交给后端的页表里装的是 GPA

`vrdma_reg_user_mr` 的流程：

1. `ib_umem_get` 钉住用户内存，得到页列表。
2. `for_each_sg_dma_page` 遍历每一页，把 DMA 地址填进一个平坦数组。
3. 把这个数组的 DMA 地址、页数、起始地址、长度、访问权限打包成 `REG_USER_MR` 命令。
4. 后端保存这份页表，并返回 `mrn`、`lkey`、`rkey`。

```c
pages_flat = dma_alloc_coherent(..., npages * sizeof(dma_addr_t), &mr->dma_pages, ...);
for_each_sg_dma_page(umem->sgt_append.sgt.sgl, &sg_iter, ...) {
    dma_addr_t addr = sg_page_iter_dma_address(&sg_iter);
    pages_flat[mr->npages++] = addr;
}
cmd->pages = cpu_to_le64(mr->dma_pages);
cmd->npages = cpu_to_le32(npages);
```

在 virtio 设备里，`dma_addr_t` 就是 guest 物理地址（GPA）。后端拿到这份 GPA 页表后，用 `rte_vhost_va_from_guest_pa` 把它翻译成宿主机虚拟地址（HVA），之后就能直接读写 guest 内存。

为什么页表里是 GPA 而不是 HVA？因为 guest 驱动不知道宿主机的虚拟地址。guest 只知道“这块内存对我来说在物理地址 X”。vhost-user 的内存表把 GPA 映射到 HVA，这个翻译由后端完成。把 GPA 作为跨层货币，是虚拟化 RDMA 的关键设计。

内核 MR（不是用户 MR）用两级页表：

- L1 表存 L2 表的 DMA 地址。
- 每个 L2 表存 512 个页地址。
- L1 最多 4096 项，所以最多 `4096 * 512 = 2097152` 页，4K 页下是 8 GiB。

`vrdma_reg_user_mr` 走的是平坦表，检查的上限是 `4096 * 512 = 2097152` 页，4K 页下是 8 GiB。设计报告里说“实践中单 MR ≤ 1 GB 验证过”，这是验证范围，不是代码硬上限。超过上限时 `ib_umem_get` 之后会直接返回 `-EINVAL`。

### 4.8 GID、netdev 和 RoCE 风格

guest 看到的 link layer 是 Ethernet，不是 InfiniBand。为了让 RoCE 风格的连接能工作，驱动要提供一个 GID。

- `vrdma_query_gid` 用配对 netdev 的 MAC 生成 IPv6 link-local GID：`fe80::/64` 加 EUI-64，U/L 位翻转。
- RDMA core 的 GID 缓存还会根据 netdev 的 IP 地址生成 IP-based GID。测试里用 `-g 1` 就是选这个 IP-based GID；`-g 0` 是 link-local，后端没有为它注册路由。
- 驱动通过 `ADD_GID` / `DEL_GID` 命令把 GID 同步给后端，后端再注册到 fabric，用于按 dgid 找对端。

配对 netdev 的找法有三层：

1. 模块参数 `vrdma_netdev_name` 指定名字。
2. config space 里的配对 MAC 加有效标志，用 `dev_getbyhwaddr_rcu` 找。
3. 兜底：同 PCI slot 的 function 0 必须是 virtio-net，按内核 `net_device` 布局反推。

第三种比较 hack，但解决了“guest 里设备名不确定”的部署问题。QEMU 侧可以用 `paired-netdev` 引用一个 virtio-net 设备，读出它的 MAC 写进 config；也可以用 `paired-net-mac` 直接指定。

### 4.9 能力边界

这个驱动不是完整的硬件 RDMA 驱动，能力有明确边界：

- 单端口、单 completion vector。
- QP 类型允许 RC/UC/UD/SMI/GSI，但内核 `post_send` 数据路径主要处理 RC/UD。
- AH 是纯软件结构，不发命令；AV 里的 dmac 由 provider 根据 GID 解析。
- 不支持组播 attach。
- 用户 QP 的 `post_send` 只做 kick，真正的 WQE 由 provider 写。
- 没有 live migration 的 dirty page 支持。

这些限制不是“没写完”，而是这套架构的取舍：把复杂度放到后端，guest 驱动保持薄。

---

## 5. rdma-core provider：用户态数据面的另一半

provider 的代码在 `components/rdma-core/providers/virtio/`。它编译成 `libvirtio-rdma.so`，被 `libibverbs` 按设备匹配加载。

### 5.1 注册与匹配

```c
static const struct verbs_match_ent hca_table[] = {
    VERBS_DRIVER_ID(RDMA_DRIVER_VIRTIO),
    VERBS_NAME_MATCH("vrdma", NULL),
};
```

设备出现在 `/sys/class/infiniband/vrdma0`，driver 名字是 `virtio`。`libibverbs` 读到这两个信息，加载 `libvirtio-rdma.so`，调用 provider 的 `alloc_context`。

provider 的 `virtio_rdma_dev_ops` 里固定了 ABI 版本 1：

```c
.match_min_abi_version = VIRTIO_RDMA_ABI_VERSION,
.match_max_abi_version = VIRTIO_RDMA_ABI_VERSION,
```

版本不匹配时，`ibv_open_device` 会失败。这是保护措施：provider 和内核驱动的结构体布局必须完全一致。

### 5.2 创建 QP：控制路径 + mmap

```mermaid
sequenceDiagram
    participant A as 应用
    participant P as provider
    participant U as 内核 uverbs
    participant K as vrdma.ko
    participant B as DPDK 后端
    A->>P: ibv_create_qp
    P->>U: ibv_cmd_create_qp<br/>write ABI
    U->>K: vrdma_create_qp
    K->>B: CVQ CREATE_QP
    B-->>K: qpn
    K-->>U: uresp（mmap 参数）
    U-->>P: 响应
    P->>P: mmap SQ/RQ
    P->>P: vring_init_pool，预投 descriptor
```

`virtio_rdma_create_qp` 做四件事：

1. 调 `ibv_cmd_create_qp`，把标准参数送给内核，拿到驱动自定义的 `uresp`。
2. 用 `resp.sq_size` / `resp.sq_offset` mmap SQ，用 `resp.rq_size` / `resp.rq_offset` mmap RQ。
3. 用 `vring_init_by_off` 重建 vring 指针。
4. 用 `vring_init_pool` 为每个 WQE 槽建一个 descriptor，形成空闲链表。

`uresp` 里的关键字段：

| 字段 | 含义 |
|---|---|
| `sq_offset`, `sq_size` | SQ mmap 的偏移和总大小 |
| `sq_phys_addr` | WQE 环的 guest 物理地址 |
| `svq_used_off` | used ring 在 vring 内的偏移 |
| `svq_size` | vring 大小 |
| `num_sqe` | 后端授予的 SQ 深度 |
| `num_svqe` | vring descriptor 数 |
| `sq_idx` | SQ 的 virtqueue 索引 |
| `notifier_size`, `sq_notifier_offset` | 门铃页大小和页内偏移 |
| `qpn` | 后端分配的 QP 号 |

`sq_size` 是“vring + WQE 环 + 门铃页”的总大小。provider 算 `kbuf = buf + svq_size`，`kbuf_len = sq_size - notifier_size - svq_size`，得到 WQE 环的起点和长度。

### 5.3 WQE 长什么样

用户态 WQE 是 `struct virtio_rdma_cmd_post_send`，后面跟一个 `struct virtio_rdma_sge` 数组：

```c
struct virtio_rdma_cmd_post_send {
    uint32_t num_sge;
    int      send_flags;
    uint32_t opcode;
    uint64_t wr_id;
    union {
        uint32_t imm_data;
        uint32_t invalidate_rkey;
    } ex;
    union {
        struct { uint64_t remote_addr; uint32_t rkey; } rdma;
        struct { uint64_t remote_addr; uint64_t compare_add;
                 uint64_t swap; uint32_t rkey; } atomic;
        struct { uint32_t remote_qpn; uint32_t remote_qkey;
                 struct virtio_rdma_av av; } ud;
        struct { uint32_t mrn; uint32_t key; int access; } reg;
    } wr;
};
```

字段的语义：

- `num_sge`：后面跟几个 SGE。如果用了 inline，`num_sge` 的位置复用成 `inline_len`，这是 union。
- `send_flags`：`FENCE`、`SIGNALED`、`SOLICITED`、`INLINE`。
- `opcode`：SEND、RDMA_WRITE、RDMA_READ、ATOMIC 等。
- `wr_id`：应用的回调 ID，完成时原样带回。
- `ex.imm_data`：带立即数的 SEND/WRITE 使用。
- `wr.rdma.remote_addr` / `rkey`：单边操作的远端地址和钥匙。
- `wr.ud`：UD 的远端 QPN、QKey、AV。
- `wr.reg`：fast registration 的 MR 信息。

发送时，`virtio_rdma_post_send` 从空闲链表取一个 WQE 槽，填好结构，把 SGE 数组拷进去，调用 `vring_add_one_defer` 更新 avail，然后 `vring_publish_avail`。

### 5.4 门铃：fast path 和 slow path

provider 有两种敲门铃的方式。

**fast doorbell**：QP 创建时 mmap 了 virtio-pci modern 的 notify 页，provider 直接做一次 16 位 MMIO 写：

```c
static inline void writew(uint16_t val, volatile void *addr)
{
    __atomic_thread_fence(__ATOMIC_RELEASE);
    *(volatile uint16_t *)addr = val;
}
```

这个写会导致一次 VM exit，但比系统调用便宜得多。

**slow doorbell**：如果 fast doorbell 不可用，provider 向 `cmd_fd` 写一条 `wr_count=0` 的 `POST_SEND` 命令。内核的 `vrdma_post_send` 看到用户 QP 就直接 `virtqueue_kick`，相当于用一次系统调用代替 MMIO。

kick 还有合并策略：

```c
if (vring->doorbell) {
    if (old_outstanding == 0)
        vring_notify(vring);
    return 0;
}
```

只有当 outstanding 从 0 变成非 0 时才敲门铃。连续提交多条 WQE 时，后端已经在处理，不需要每条都踢一次。这个优化直接减少 VM exit 次数。

### 5.5 post_send 的完整流程

```mermaid
sequenceDiagram
    participant A as 应用
    participant P as provider
    participant M as mmap 内存
    participant B as 后端
    A->>P: ibv_post_send(wr)
    P->>P: 加锁，回收已完成 descriptor
    P->>M: 取空闲 WQE 槽，填 WQE/SGE
    P->>M: 更新 avail ring
    P->>M: 写 notify 页（doorbell）
    B->>M: 读 vring/WQE（GPA→HVA）
    B->>B: 执行 WR
    B->>M: 写 CQE，更新 used
    B-->>A: call eventfd → 中断（可选）
    A->>P: ibv_poll_cq
    P->>M: 读 CQE 环
    P->>M: 把 CQE 槽重新挂回 avail
```

关键代码在 `virtio_rdma_post_send`：

1. `virtio_rdma_reclaim_vring` 把 used ring 里已完成的 descriptor 放回空闲链表。
2. 从空闲链表取一个 `buf_entry`。
3. `virtio_rdma_fill_fast_rc_rdma` 或通用分支填 WQE。
4. `vring_add_one_defer` 更新 avail ring。
5. `vring_publish_avail` 发布 avail idx。
6. `virtio_rdma_kick_vring` 敲门铃。

单 WR、单 SGE 的 RC RDMA WRITE/READ 有一条快路径 `virtio_rdma_post_send_fast_rc_rdma`，省掉一些分支和函数调用。perftest 的小包场景会命中这条路径。

### 5.6 poll_cq

`virtio_rdma_poll_cq` 直接读 mmap 的 used ring：

```c
used_idx = vring_load_used_idx(&cq->vring);
if (cq->last_used_idx == used_idx)
    return 0;
```

有完成时，`virtio_rdma_poll_cq_locked` 从 used ring 取出 descriptor id，找到对应的 CQE 槽，把 `vrdma_cqe` 转成 `ibv_wc`，再把槽重新 `vring_add_one_defer` 到 avail，最后 `vring_publish_avail` 还给后端。

v2 模式在这条普通路径之外又加了一层 shadow CQ，专门处理“应用卡在 post_send、CQ 缓冲没人回收”的死锁环路。详见 5.7。

### 5.7 shadow CQ：v2 的第二层完成队列

Shadow CQ 是 provider 在用户态维护的第二层完成队列。它把 CQ vring 里已经完成的 CQE 提前搬进一块 `ibv_wc` 环形数组，并立刻把 CQE 缓冲重新挂回 vring，让后端始终有 buffer 可以写完成事件。应用之后调用 `ibv_poll_cq` 时，provider 先返回 shadow 里的记录，再直接读 vring。

它只在 `VRDMA_PROVIDER_MODE=v2` 下启用，核心目的是打断 RDMA READ 在“SQ 满 + CQ 满 + 应用不 poll”时的死锁环路。

#### 5.7.1 没有 shadow CQ 时的死锁链

CQ vring 不只是“完成事件队列”，它还是一池 CQE 缓冲。后端要写一条 CQE，必须先从 avail ring 拿到一个已经投递的 CQE 槽。应用调用 `ibv_poll_cq` 时，provider 才会把这些槽重新挂回 avail。

单线程应用循环 post READ 时，可能出现这个环：

```mermaid
flowchart TB
    A["应用循环 post_send(RDMA_READ)"] --> B["SQ 环满<br/>post_send 等空闲 WQE"]
    B --> C["应用卡在 post_send<br/>不调用 poll_cq"]
    C --> D["CQ vring 的 CQE 缓冲只出不回"]
    D --> E["后端 vrdma_cq_push 失败"]
    E --> F["READ 的 pending_req 不释放<br/>pending 池逼近上限"]
    F --> G["新 READ 被 backpressure<br/>返回 DEFER"]
    G --> H["DEFER 的 WQE 不推 SQ used"]
    H --> B
```

关键点在最后两步：

- 后端 `vrdma_v2_read_should_backpressure()` 会在 CQ 没有可用缓冲、且还有在途 READ 时触发背压，条件之一是 `cq_avail == 0 && pending_req_active_count`。pending 池大小是 1024，高水位是 960。
- READ 被背压后返回 `VRDMA_SEND_RES_DEFER`，`vrdma_process_sq()` 遇到 defer 会 `vq->last_avail--` 然后退出循环，不推 SQ used。provider 的 SQ descriptor 就回不来。
- 应用在 `virtio_rdma_post_send()` 里等空闲 WQE，自然不会去 `poll_cq`，CQ 缓冲也不会被重新投递。

这是“完成缓冲回收依赖应用 poll，应用又卡在 post”的典型环路。

#### 5.7.2 数据结构

`struct virtio_rdma_cq` 里多了四个字段：

```c
struct virtio_rdma_cq {
    pthread_spinlock_t lock;
    struct virtio_rdma_vring vring;

    struct ibv_wc *shadow_wc;
    uint32_t shadow_size;
    uint32_t shadow_head;
    uint32_t shadow_tail;
    uint32_t shadow_count;

    uint32_t num_cqe;
};
```

它是一个标准的环形缓冲：

```text
shadow_wc:
 index:   0     1     2     3     4     5
        [ A ] [ B ] [ C ] [   ] [   ] [   ]
           ^head=0           ^tail=3
 count=3, space=size-3
```

- `shadow_tail`：drain 写入位置。
- `shadow_head`：`poll_cq` 读取位置。
- `shadow_count`：当前缓存了多少条已完成记录。
- `shadow_size - shadow_count`：还能再 drain 多少条。

它存的不是 `vrdma_cqe`，而是已经转换好的 `ibv_wc`。应用 poll 到 shadow 记录时，不需要再做一次字段转换。

#### 5.7.3 drain：搬走 CQE，立刻还缓冲

核心函数是 `virtio_rdma_shadow_drain_cq()`：

```c
while (drained < budget && virtio_rdma_cq_shadow_space(cq) > 0) {
    buf_entry = vring_get_one(&cq->vring);
    if (!buf_entry)
        break;

    cqe = buf_entry->buf;
    shadow_wc[tail].wr_id      = cqe->wr_id;
    shadow_wc[tail].status     = cqe->status;
    shadow_wc[tail].opcode     = cqe->opcode;
    shadow_wc[tail].byte_len   = cqe->byte_len;
    shadow_wc[tail].imm_data   = cqe->ex.imm_data;
    /* ...其余字段... */

    tail = (tail + 1) % shadow_size;
    shadow_count++;

    memset(cqe, 0, sizeof(*cqe));
    vring_add_one_defer(&cq->vring, buf_entry, buf_entry->len);
    drained++;
}
if (drained > 0)
    vring_publish_avail(&cq->vring);
```

它做四件事：

1. 从 CQ vring 的 used ring 取一条已经完成的 CQE。
2. 把 CQE 字段拷进 `shadow_wc`，完成事件从此保存在 provider 的宿主内存里。
3. 把原来的 CQE 槽清零，防止陈旧数据被误读。
4. 立刻把这个槽重新挂回 CQ vring 的 avail ring，并 publish。

CQE 的内容进了 shadow，CQE 的缓冲立刻还给后端。应用之后 poll 到的是 shadow 里的副本，后端则可以继续往同一个槽写新的完成事件。

#### 5.7.4 poll_cq：先 shadow，后 vring

`virtio_rdma_poll_cq_locked()` 分两段：

```c
/* 第一段：先返回 shadow 里的记录 */
while (i < num_entries && cq->shadow_count) {
    wc[i] = cq->shadow_wc[cq->shadow_head];
    shadow_head = (shadow_head + 1) % shadow_size;
    shadow_count--;
    i++;
}

/* 第二段：shadow 空了，再直接读 vring */
while (i < num_entries) {
    buf_entry = vring_get_one(&cq->vring);
    if (!buf_entry)
        break;
    /* 把 vrdma_cqe 转成 ibv_wc */
    ...
    memset(cqe, 0, sizeof(*cqe));
    vring_add_one_defer(&cq->vring, buf_entry, buf_entry->len);
    i++;
}
```

shadow 里的记录是先 drain 出来的，时间上更早；vring 里的是后完成的。先返回 shadow 再返回 vring，不会打乱完成顺序。

`virtio_rdma_poll_cq()` 外面还有一个空轮询快路径：

```c
if (!cq->shadow_count && last_used_idx == used_idx)
    return 0;
```

没有 shadow 记录、used ring 也没动，就直接返回 0，不抢锁。

#### 5.7.5 什么时候触发 drain

不是每时每刻都在 drain，只有三个入口。

| 触发点 | 函数 | 预算 | 目的 |
|---|---|---|---|
| 创建 CQ | `virtio_rdma_create_cq` | 初始化 | 分配 shadow 环，设置深度 |
| post 一条 RDMA READ 之前 | `virtio_rdma_prepost_cq_drain` | 8 条 | 提前腾一点 CQ 缓冲，避免刚发 READ 就撞上 CQ 满 |
| SQ/RQ 没有空闲 WQE | `virtio_rdma_wait_for_free_wqe_with_cq_drain` | 4 轮 × 64 条 | 应用已经要阻塞了，尽量多回收，让后端能推进 |

`post_send` 里的调用顺序：

```c
pthread_spin_unlock(&qp->slock);
virtio_rdma_prepost_cq_drain(qp, wr);   /* 只有 READ 会真正做事 */
pthread_spin_lock(&qp->slock);

buf_entry = vring_flist_pop(&qp->sq);
if (!buf_entry)
    buf_entry = virtio_rdma_wait_for_free_wqe_with_cq_drain(
        ibqp, qp, &qp->sq, true);
```

这里把 `qp->slock` 放开了。drain 要拿 `cq->lock`，同时持有 QP 锁和 CQ 锁会增加锁竞争，也容易和其他路径形成锁顺序问题。放开 QP 锁再 drain，是这套机制能安全工作的一个细节。

`wait_for_free_wqe_with_cq_drain` 会做四轮：

```c
for (i = 0; i < 4; i++) {
    pthread_spin_unlock(lock);
    virtio_rdma_shadow_drain_cq(cq, 64);
    sched_yield();
    pthread_spin_lock(lock);

    virtio_rdma_reclaim_vring(vring);
    buf_entry = vring_flist_pop(vring);
    if (buf_entry)
        return buf_entry;
}
return virtio_rdma_wait_for_free_wqe(ibqp, vring, send);
```

四轮之后还是没有 WQE，才退回原来的纯忙等路径。

#### 5.7.6 为什么这样能破死锁

```mermaid
sequenceDiagram
    participant APP as 应用
    participant P as provider
    participant CQ as CQ vring
    participant B as 后端
    APP->>P: ibv_post_send(RDMA_READ)
    P->>CQ: prepost drain 8 条
    CQ-->>P: 取走已完成 CQE
    P->>CQ: 立即 re-post 空缓冲
    P->>B: 提交 READ WQE + doorbell
    B->>CQ: 写 READ CQE
    Note over CQ: CQ 始终有可用缓冲
    B->>B: pending_req 完成并释放
    APP->>P: 后续 ibv_poll_cq
    P-->>APP: 先返回 shadow_wc，再读 vring
```

关键是 re-post 空缓冲这一步：**CQ 缓冲的回收不再依赖应用 poll**。provider 在 post 路径里就能把 CQE 搬走、把空槽还给后端。后端因此可以完成之前被卡住的 READ，释放 pending_req；pending 池降下来，新的 READ 不再被背压；SQ used 推进，provider 拿到空闲 WQE，`post_send` 返回。

shadow 在这里扮演的是“有界溢写区”：

- CQ vring 的深度决定后端一次能挂多少条未取走的 CQE。
- shadow 的深度决定应用可以晚多少条才来 poll。
- 默认 CQ 深度至少 512，shadow 默认 1024，相当于给应用留了 1024 条完成事件的缓冲余量。

#### 5.7.7 深度与参数

创建 CQ 时：

```c
cmd_cqe = virtio_rdma_v2_cq_request_depth(num_cqe);
...
cq->shadow_size = virtio_rdma_v2_cq_shadow_depth(actual_cqes);
```

| 环境变量 | 默认 | 范围 | 作用 |
|---|---|---|---|
| `VRDMA_PROVIDER_MODE` | `v15` | `v15` / `v2` | 只有 `v2` 启用 shadow |
| `VRDMA_PROVIDER_V2_CQ_DEPTH` | 至少 512 | 环境值最多 1024 | CQ 请求深度，受 vring 深度截断 |
| `VRDMA_PROVIDER_V2_CQ_SHADOW` | 1024 | 最多 8192 | shadow 深度；`0`/`false`/`off`/`no` 关闭 |

如果应用请求的 CQ 深度更大，provider 保留应用值；如果 CQ 实际深度大于 shadow 默认值，shadow 也跟着取实际深度。

默认配置下，一个用户 CQ 大概有 512 个 CQE 槽，外加 1024 条 shadow 记录。shadow 的内存开销是 `shadow_size * sizeof(struct ibv_wc)`，1024 条通常是几十 KB 量级，CQ 多的时候要算总账。

#### 5.7.8 顺序、锁和边界

- **顺序**：shadow 先 drain 的是更早的完成，poll 先返回 shadow，再读 vring，FIFO 不会被打乱。
- **锁**：`cq->lock` 同时保护 shadow 的 head/tail/count 和 CQ vring 的消费侧。`post_send` 在 drain 前释放 `qp->slock`，避免 QP 锁和 CQ 锁嵌套。
- **内存序**：后端先写 CQE 内容，再推 used；provider 用 acquire 读 used，再读 CQE。drain 把 CQE 内容拷到 shadow 后才 re-post 缓冲，不会出现“缓冲已经还给后端、内容还没读走”的撕裂。
- **有界**：如果应用一直不 poll，shadow 满了以后 drain 就会停止，CQ 还是会重新被填满。它买的是时间，不是无限缓冲。长期运行仍然要按正常节奏 poll，或者把 CQ 深度和 shadow 深度调大。
- **只对 v2 生效**：v15 模式下 `virtio_rdma_v2_cq_shadow_depth()` 返回 0，所有 drain 函数都是空操作，RDMA READ 的死锁风险仍然存在。

#### 5.7.9 代码地图

| 位置 | 作用 |
|---|---|
| `virtio_rdma.h:60` | `struct virtio_rdma_cq`，shadow 字段 |
| `virtio_rdma.c:168` | `virtio_rdma_v2_cq_shadow_depth`，深度配置 |
| `virtio_rdma.c:416` | `virtio_rdma_cq_shadow_space`，剩余空间 |
| `virtio_rdma.c:424` | `virtio_rdma_poll_cq_locked`，先 shadow 后 vring |
| `virtio_rdma.c:476` | `virtio_rdma_shadow_drain_cq`，核心 drain |
| `virtio_rdma.c:632` | `virtio_rdma_create_cq`，分配 shadow |
| `virtio_rdma.c:738` | `virtio_rdma_poll_cq`，空轮询快路径 |
| `virtio_rdma.c:1116` | `virtio_rdma_wait_for_free_wqe_with_cq_drain` |
| `virtio_rdma.c:1149` | `virtio_rdma_prepost_cq_drain` |
| `virtio_rdma.c:1303` | `virtio_rdma_post_send`，调用 drain |

后端侧和这个机制相互配合的路径：

| 位置 | 作用 |
|---|---|
| `rdma_data.c:1881` | `vrdma_v2_read_should_backpressure`，CQ 无缓冲时背压 READ |
| `rdma_data.c:1573` | `vrdma_pending_complete`，CQ push 失败时保留 pending |
| `rdma_data.c:1718` | `vrdma_pending_retry_completions`，重试被推迟的完成 |
| `rdma_data.c:6248` | `vrdma_process_sq`，DEFER 时不推 SQ used |
| `rdma_data.c:1022` | `vrdma_cq_push`，从 CQ vring 取缓冲写 CQE |

调试时开 `VRDMA_PROVIDER_DEBUG=1`，创建 CQ 会打印 `shadow=...`；开 `VRDMA_PROVIDER_PROFILE=1` 能看到 `CQ_SHADOW_DRAIN` 的计数和耗时。后端日志里的 `V2 READ backpressure`、`remote resp completion deferred` 就是 shadow 机制要缓解的压力信号。

### 5.8 provider 的限制

- 显式拒绝 `IBV_SEND_INLINE`，返回 `EOPNOTSUPP`。虽然后端支持 inline，但 provider 这一层没实现。
- `post_send` 只支持 RC 和 UD。
- 没有空闲 WQE 时持锁忙等，配合 `sched_yield`。这在高竞争下会浪费 CPU。
- `poll_cq` 不回填 `wc.qp_num`，是一个已知 TODO。
- v1.5 模式下 RDMA READ 依赖对端 CQE 回收，某些拓扑可能死锁；v2 用 5.7 的 shadow drain 缓解。

这些限制说明：这套栈的目标是“让标准应用跑起来”，不是“在所有场景下都达到硬件 RDMA 的性能”。

---

## 6. QEMU：只做设备模型和通道

QEMU 的代码只有两个核心文件：

- `components/qemu/hw/rdma/vhost-user-rdma.c`
- `components/qemu/hw/virtio/vhost-user-rdma-pci.c`

### 6.1 设备模型

`vhost_user_rdma_device_realize` 做这些事：

1. 检查 `chardev` 是否存在，这是后端 Unix socket。
2. 计算队列数：`num_queues = 1 + 32 + 2 * data_queue_pairs`。
3. `vhost_user_init` 绑定 chardev。
4. `virtio_init(vdev, VIRTIO_ID_RDMA, sizeof(struct virtio_rdma_config))`。
5. 为每条队列 `virtio_add_queue`，深度固定 1024。
6. 设置 chardev 事件回调，等待后端连接。
7. 从后端拉取 config。

```mermaid
flowchart TB
    R["realize"] --> C["检查 chardev"]
    C --> Q["计算 num_queues<br/>1 + 32 + 2*N"]
    Q --> V["virtio_init<br/>VIRTIO_ID_RDMA"]
    V --> A["virtio_add_queue × num_queues"]
    A --> W["等待后端连接"]
    W --> G["GET_CONFIG 拉取设备能力"]
    G --> S["guest 驱动 probe"]
```

QEMU 不解析任何 RDMA 命令。它只把 virtio 设备的 config space 和队列元数据准备好。

### 6.2 vhost-user 握手

guest 启动后，QEMU 和后端之间会走一遍 vhost-user 协议：

```mermaid
sequenceDiagram
    participant Q as QEMU
    participant B as DPDK 后端
    Q->>B: SET_OWNER
    Q->>B: GET_FEATURES / SET_FEATURES
    Q->>B: GET_PROTOCOL_FEATURES / SET_PROTOCOL_FEATURES
    Q->>B: GET_CONFIG
    Q->>B: SET_MEM_TABLE<br/>guest RAM 的 fd + GPA/HVA
    Q->>B: SET_VRING_NUM / ADDR / BASE
    Q->>B: SET_VRING_KICK / CALL<br/>eventfd
    Q->>B: SET_VRING_ENABLE
    Note over Q,B: 数据面从此刻起绕过 QEMU
```

`SET_MEM_TABLE` 是最关键的一步。QEMU 把 guest RAM 的每个 region 的 GPA、大小、userspace 地址和 fd 交给后端。后端 mmap 这些 fd，得到 HVA，之后就能用 GPA 直接访问 guest 内存。

`SET_VRING_ADDR` 把每个 vring 的 desc/avail/used 地址交给后端。`SET_VRING_KICK` 和 `SET_VRING_CALL` 交换 eventfd：

- guest 敲门铃时，QEMU 或 vhost 层向 kick eventfd 写信号，后端被唤醒。
- 后端写 used ring 后，向 call eventfd 写信号，QEMU 注入中断。

`vhost_dev_start` 之后，QEMU 的 `vhost_user_rdma_handle_output` 基本不再处理数据。它只在设备还没启动时，把滞留的 kick 补给后端：

```c
if (r->dev.started)
    return;
ret = vhost_user_rdma_start(vdev);
...
event_notifier_set(virtio_queue_get_host_notifier(kick_vq));
```

### 6.3 config 双向同步

config space 有三个方向的同步：

1. **后端 → QEMU → guest**：`vhost_user_rdma_refresh_config` 调 `vhost_dev_get_config` 拉整个 `virtio_rdma_config`，然后 QEMU 无条件覆写 `reserved[8..11] = data_queue_pairs`。这表示队列拓扑由 QEMU 命令行单点决定，避免双头协商。
2. **QEMU → 后端**：配对 MAC 通过 `SET_CONFIG` 推给后端，`type=FRONTEND`。后端用它做 GID 注册和流量分流。
3. **guest → QEMU → 后端**：guest 写 config 时，`vhost_user_rdma_set_config` 缓存后整体转发给后端。

配对 MAC 的来源有两种：

- `paired-net-mac` 属性直接给 MAC。
- `paired-netdev` 属性引用同机的 virtio-net 设备，QEMU 读它的 `mac` 属性。

MAC 写进 `reserved[0..5]`，标志位写 `reserved[6]` 的 bit0。内核驱动读到有效标志后，用 `dev_getbyhwaddr_rcu` 找 netdev。

### 6.4 生命周期与热重连

QEMU 维护两个状态：

- `connected`：chardev 是否连着后端。
- `started_vu`：vhost 是否已经 start。

后端崩溃时，chardev 收到 `CHR_EVENT_CLOSED`，QEMU 在 BH 里调 `vhost_user_rdma_disconnect`，停掉 vhost。后端重启后，chardev 收到 `CHR_EVENT_OPENED`，QEMU 重新 `vhost_dev_init`，拉 config；如果 guest 已经 `DRIVER_OK`，自动重新 start。guest 不感知后端重启。

这个设计让后端可以独立升级、崩溃重启，代价是重连期间的数据面会短暂中断。

### 6.5 迁移的限制

`vmstate_vhost_user_rdma` 只序列化 virtio 通用状态，没有 vhost 后端状态，也没有 dirty page 接口。所以这套设备目前不支持 live migration。要支持迁移，需要把后端的资源状态、在途请求、内存映射都做成可迁移的，工作量很大。

---

## 7. DPDK 后端：真正实现 RDMA 语义的地方

后端在 `components/dpdk/app/vhost-rdma-v15/`，是整个栈里唯一实现 IB 资源管理和 WR 执行的组件。

### 7.1 启动

`rdma_main.c` 的主流程：

```mermaid
flowchart TB
    E["rte_eal_init"] --> P["解析参数<br/>socket / fabric / mode"]
    P --> V["rte_vhost_driver_register"]
    V --> F["set_features / set_protocol_features"]
    F --> C["register callbacks"]
    C --> D["rte_vhost_driver_start"]
    D --> B["fabric_init<br/>TCP 或 DPDK"]
    B --> L["主循环"]
    L --> FP["fabric_poll<br/>收远端 WR"]
    L --> CP["每个设备 ctrl_process<br/>处理 CVQ"]
    L --> DP["每个设备 data_process<br/>轮询 RQ/SQ"]
    DP --> CQ["CQ push + vring_call"]
    FP --> L
    CP --> L
    CQ --> L
```

`.new_device` 回调在 guest 设备出现时注册 `vrdma_dev`，`.vring_state_changed` 在队列 enable/disable 时更新 vring 指针。`SET_MEM_TABLE` 通过外部回调 `vrdma_extern_post_msg` 拿到内存 region，存进 `dev->local_mem`，并发布给 fabric。

### 7.2 资源模型

后端的所有资源都是固定大小的数组，分配器是“找第一个空位”。

```c
#define VRDMA_MAX_QP   16
#define VRDMA_MAX_CQ   32
#define VRDMA_MAX_PD   64
#define VRDMA_MAX_MR   512
#define VRDMA_MAX_AH   128   /* 仅定义；AH 在 provider 侧纯软件构造，后端不建表 */
#define VRDMA_MAX_GID  16
#define VRDMA_MAX_SRQ  32
```

```mermaid
flowchart TB
    DEV["vrdma_dev"] --> QPS["qps[16]"]
    DEV --> CQS["cqs[32]"]
    DEV --> MRS["mrs[512]"]
    DEV --> PDS["pds[64]"]
    DEV --> GIDS["gids[16]"]
    DEV --> VQS["vqs[256]"]
    DEV --> MEM["local_mem<br/>GPA→HVA"]
    QPS --> QP["vrdma_qp<br/>qpn / state / sq_vq / rq_vq / rq_ring"]
    CQS --> CQ["vrdma_cq<br/>cqn / num_cqe / vq_id / is_user"]
    MRS --> MR["vrdma_mr<br/>rkey / lkey / pages / access_flags"]
```

`vrdma_qp` 里最关键的字段：

- `qpn`：后端分配的 QP 号。
- `state`：RESET/INIT/RTR/RTS/SQD/SQE/ERR。
- `type`：RC/UC/UD。
- `abi`：`UNKNOWN`、`USER`、`KERNEL`，决定 WQE 解析格式。
- `sq_vq` / `rq_vq`：这对 QP 使用的数据队列。
- `rq_ring`：软件接收环，存放 guest post 的 RECV WQE。
- `attr`：QPN、PSN、MTU、重试参数、AH 等。

`vrdma_mr` 保存：

- `rkey` / `lkey`。
- `iova` / `length`。
- `pages`：GPA 页表。
- `access_flags`：远程读/写/原子权限。
- `flat_hva` / `flat_contig`：如果 MR 是连续 GPA，可以走快速路径。

### 7.3 控制路径

`vrdma_ctrl_process` 从 vq0 取描述符链，解析出命令头、请求、状态指针、响应缓冲区，然后一个大 `switch` 分发：

```c
switch (cd.cmd) {
case VRDMA_CMD_QUERY_PORT:    status = vrdma_handle_query_port(dev, &cd); break;
case VRDMA_CMD_CREATE_CQ:     status = vrdma_handle_create_cq(dev, &cd); break;
case VRDMA_CMD_CREATE_QP:     status = vrdma_handle_create_qp(dev, &cd); break;
case VRDMA_CMD_MODIFY_QP:     status = vrdma_handle_modify_qp(dev, &cd); break;
case VRDMA_CMD_REG_USER_MR:   status = vrdma_handle_reg_user_mr(dev, &cd); break;
...
}
*cd.status = (uint8_t)status;
rte_smp_wmb();
vrdma_vq_push_used(vq, desc_id, 0);
/* 一轮命令处理完后，统一 rte_vhost_vring_call */
```

这里的 `rte_smp_wmb()` 很重要：必须先让 status 和响应写进 guest 内存，再更新 used ring。否则 guest 可能先看到 used，读到还没写完的响应。

`CREATE_QP` 的关键判断：

```c
qp->is_user = cd->out_len > VRDMA_CREATE_QP_CORE_OUTLEN;
```

`VRDMA_CREATE_QP_CORE_OUTLEN` 是 32，`VRDMA_CREATE_CQ_CORE_OUTLEN` 是 8。这就是前面说的“响应长度即 ABI”。

`MODIFY_QP` 实现状态机迁移。它把命令里的 `attr_mask` 逐位合并到 `qp->attr`，然后在 RESET/INIT 时重置队列状态、刷新 vring，在进入 RTR 之后把 QP 注册到 fabric。PSN、dest_qpn、AH 这些字段都在这里保存。

### 7.4 数据路径：从 vring 到 WR

主循环对每个设备、每个 QP 先处理 RQ，再处理 SQ。

```mermaid
flowchart TB
    S["SQ vq 有 avail?"] -->|否| E["结束"]
    S -->|是| D["vrdma_desc_chain<br/>取描述符链"]
    D --> M["vrdma_map_desc<br/>GPA→HVA"]
    M --> P["vrdma_parse_send_wqe<br/>识别 user/kernel ABI"]
    P --> H["vrdma_handle_send"]
    H --> R{"目的在本地?"}
    R -->|是| L["直接读写对端 guest 内存"]
    R -->|否| F["fabric 发送"]
    L --> C["生成 CQE"]
    F --> C
    C --> U["CQ vq used ring + call"]
    U --> S
```

`vrdma_map_desc` 是地址翻译的核心：

```c
void *vrdma_map_desc(struct vrdma_dev *dev, struct vring_desc *d, uint32_t *len)
{
    uint64_t gpa = rte_le_to_cpu_64(d->addr);
    uint64_t l = rte_le_to_cpu_32(d->len);
    void *hva = vrdma_gpa_to_hva(dev, gpa, &l);
    *len = l;
    return hva;
}
```

`vrdma_gpa_to_hva` 先查自己的 `local_mem` region 表，再回落到 `rte_vhost_va_from_guest_pa`。后者是 DPDK vhost 库提供的 GPA→HVA 翻译，基于 QEMU 通过 `SET_MEM_TABLE` 传来的内存表。

WQE 解析要处理两种 ABI：

- 用户态 WQE：`virtio_rdma_cmd_post_send`，由 provider 写。
- 内核态 WQE：`vrdma_cmd_post_send`，由内核 `vrdma_post_send` 写。

两者字段顺序略有不同，后端通过 `qp->abi` 和长度判断。`vrdma_parse_send_wqe` 还会先对 WQE 做一次快照，避免 guest 在解析过程中改写内存导致字段撕裂。这是虚拟化环境里很实际的防御。

### 7.5 WR 执行：四种语义

`vrdma_handle_send` 按 opcode 分派：

```c
switch (opcode) {
case VRDMA_WR_SEND:
case VRDMA_WR_SEND_WITH_IMM:
case VRDMA_WR_SEND_WITH_INV:      res = vrdma_handle_send_message(&st); break;
case VRDMA_WR_RDMA_WRITE:
case VRDMA_WR_RDMA_WRITE_WITH_IMM: res = vrdma_handle_rdma_write(&st); break;
case VRDMA_WR_RDMA_READ:           res = vrdma_handle_rdma_read(&st); break;
case VRDMA_WR_ATOMIC_CMP_AND_SWP:
case VRDMA_WR_ATOMIC_FETCH_AND_ADD: res = vrdma_handle_atomic_op(&st); break;
}
```

**SEND**：后端先在对端 QP 的 `rq_ring` 里弹出一个 RECV WQE，得到接收 SGE；然后把发送 SGE 的数据拷到接收 SGE；最后往对端 CQ 推一条 `VRDMA_WC_RECV` CQE，并在发送端推一条 send CQE。如果是对端在另一台机器，就把 WR 交给 fabric，由对端后端执行同样的动作。

**RDMA WRITE**：用 `rkey` 找到对端 MR，检查 `REMOTE_WRITE` 权限，然后把数据写到 `remote_addr`。如果目的 QP 在同一个后端管理的另一台 VM，就是一次进程内 memcpy；如果在远端，就走 fabric 的 WR 消息，对端后端用自己本地的 MR 表找到 MR，直接写自己的 guest 内存。

**RDMA READ**：用 `rkey` 找到对端 MR，检查 `REMOTE_READ`，把数据从远端 MR 拷到本地 SGE。跨机路径需要一次请求/响应：发起端发 WR，对端读自己的 guest 内存，再用 `WR_RESP` 把数据带回。只有同一主机、UNIX transport、且对端 MR 表可用时，才走 `vrdma_copy_from_remote_mr` 的 fast path，直接读远端 guest 内存。

**ATOMIC**：用 `rkey` 找到对端 MR，检查 `REMOTE_ATOMIC`，在 8 字节内存上做 `__atomic_compare_exchange_n` 或 `__atomic_fetch_add`，把旧值写回本地 SGE 的第一个元素。

三种操作都遵循同一个模式：

1. 用 rkey 找 MR。
2. 检查访问权限。
3. 把远端地址翻译成 HVA。
4. 拷贝数据。
5. 生成 CQE。

这就是“软件模拟 RDMA 语义”的全部秘密。没有魔法，只有内存拷贝和权限检查。

### 7.6 CQE 生产

`vrdma_cq_push_common` 从 CQ vq 的 avail ring 取一个预投的 CQE 槽，把 `vrdma_cqe` 拷进去，然后推 used：

```c
memcpy(buf, cqe, cqe_copy_len);
vrdma_vq_push_used(vq, desc_id, cqe_copy_len);
if (should_notify)
    rte_vhost_vring_call(dev->vid, cq->vq_id);
```

这里同样有内存序要求：CQE 内容必须先可见，再更新 used idx。代码用 `rte_smp_wmb()` 或 `vrdma_vq_push_used` 内部的屏障保证这一点。

`vrdma_cq_push_defer` 把 used 更新推迟到一批 CQE 处理完，减少 `rte_vhost_vring_call` 次数。v2 还有 `remote_cq_batch`、`write_ack_fast` 等合批优化。

### 7.7 超时、重试和背压

远端 RDMA READ 需要等对端回包。后端为每个在途请求分配一个 `pending_req`，记录：

- `req_id`：请求 ID。
- `qpn`、`dst_backend`、`opcode`。
- `wr_id`、`sge`、`byte_len`。
- 超时时间。

主循环调用 `vrdma_data_check_req_timeout` 扫描超时请求，触发重试或错误完成。QP 销毁时，`vrdma_data_abort_qp_reqs` 把该 QP 的在途请求批量标记为错误，避免悬挂。

RQ 满时有两种策略：

- `drop`：丢弃新的 RECV WQE，默认。
- `backpressure`：不再消费 RQ vring，让 guest 的 post_recv 自然阻塞。

这是软件后端必须自己处理的流控问题。硬件网卡有队列信用机制，软件后端只能自己实现。

### 7.8 fabric：跨机怎么发

后端不直接产出标准 RoCEv2 报文，而是通过一层 fabric 抽象发送“WR 消息”。`fabric/fabric.h` 定义了接口：

```c
struct vrdma_fabric_ops {
    int (*init)(const struct vrdma_fabric_cfg *cfg);
    int (*send_wr)(int dst_backend, const struct vrdma_fabric_wr_msg *wr,
                   const void *data, uint32_t data_len, uint64_t req_id);
    int (*send_resp)(int dst_backend, uint64_t req_id, uint32_t status,
                     const void *data, uint32_t data_len);
    int (*register_mr)(int backend_id, const struct vrdma_mr *mr);
    int (*register_gid)(int backend_id, const uint8_t *gid, int gid_len);
    int (*route_gid)(const uint8_t *gid, int gid_len);
    ...
};
```

两条实现：

- `fabric_v1_tcp.c`：把同样的 WR 消息通过 TCP 长连接发出去。稳定、简单，作为回退线。
- `fabric_v2_dpdk.c`：用 DPDK 直接收发自定义以太网帧，追求更高吞吐。

v2 的帧格式：

```text
以太网头（14 字节）
+----------------------+
| dst_mac | src_mac | EtherType = 0xA55A |
+----------------------+
| vrdma_v2_hdr (16 字节) |
| version / msg_type / hdr_len / payload_len / flags / src_backend / dst_backend |
+----------------------+
| 可选：req_id (8)       |
| 可选：frag_hdr (12)    |
| 消息体（WR 结构 + 数据） |
+----------------------+
```

消息类型包括：

| 类型 | 用途 |
|---|---|
| `HELLO` / `HELLO_ACK` | 节点发现，学习对端 MAC 和 GID |
| `QP_REG` / `QP_UNREG` | 同步 QPN 归属 |
| `GID_REG` / `GID_UNREG` | 同步 GID 路由 |
| `MR_REG` / `MR_UNREG` | 同步对端 MR 的 rkey、GPA 页表、权限 |
| `WR` / `WR_BATCH` | 数据面工作请求 |
| `WR_RESP` | READ 数据回传、SEND 投递结果 |
| `WR_ACK_BATCH` | WRITE 完成 ACK 合批 |
| `FRAG_ACK` | 分片重组确认 |

`MR_REG` 同步的是对端 MR 的 `{rkey, iova, length, access_flags, pages[]}`。它的主要用途是让**同一主机、UNIX transport** 的对端后端能在本地直接解析远端 guest 内存，走 fast path，省掉一次请求/响应往返。跨机 TCP/DPDK 不走这条路径：v2 的 `v2_remote_mem_fast_path_capable()` 直接返回 false，v1 也只在 UNIX transport 下返回 true。跨机时仍然由对端后端用自己本地的 MR 表执行 WR。

fast path 还有两个前提：对端 backend 只暴露一个 GID，且 MR 页表完整。`vrdma_remote_mr_fast_path_allowed()` 要求 `vrdma_fabric_backend_gid_count(dst_backend) == 1`，否则同一个 rkey 在多个设备之间不唯一，后端无法确定该写哪块内存。这个细节在多 NIC 场景很容易踩到。

```mermaid
sequenceDiagram
    participant A as 发起端后端
    participant N as 物理网络
    participant B as 对端后端
    participant M as 对端 guest 内存
    A->>A: 校验 WQE，确定目的 backend
    A->>N: WR 消息<br/>qpn/opcode/remote_addr/rkey/payload
    N->>B: 以太网帧
    B->>B: 查本地 MR，校验权限
    B->>M: 直接写入
    B-->>A: WR_ACK（可合批）
    A->>A: 生成 send CQE
```

注意这里的“直接写入”仍然是后端进程做的 memcpy，不是物理网卡 DMA。对端 guest CPU 不参与，但宿主机 CPU 参与了。这是软件 RDMA 和硬件 RDMA 的本质差别。

### 7.9 多核与批处理

后端支持把数据面拆到最多 2 个 worker lcore。主 lcore 处理控制面和 fabric，worker 处理 SQ/RQ。QP 按 `qpn % num_workers` 分配。

批处理优化包括：

- `vrdma_cq_push_defer`：一批 CQE 只更新一次 used。
- `WR_ACK_BATCH`：一批 WRITE 的 ACK 合在一个帧里。
- `WR_BATCH`：一批 WR 合在一个帧里。
- `read_resp_cache`：缓存 READ 响应，减少重复拷贝。
- `deferred read`：把暂时不能完成的 READ 放到延迟队列，避免阻塞 SQ。

这些优化说明：软件后端要追硬件性能，必须靠批处理和减少内存拷贝，而不能靠单条请求的硬件流水线。

---

## 8. RoCEv2：真实报文长什么样，这个后端又做了什么

这一章先讲真实的 RoCEv2，再讲 virtio-rdma 后端和它的关系。两者很容易被混为一谈，但它们的抽象层次不同。

### 8.1 RoCEv2 是什么

RoCEv2（RDMA over Converged Ethernet version 2）把 InfiniBand 的传输层放到 UDP/IP 之上。它让 RDMA 报文可以像普通 IP 流量一样被交换机路由，默认目标 UDP 端口是 4791。

一个 RoCEv2 包的布局：

```text
+------------+-------------+--------+--------+--------+-----------+--------+
| Ethernet   | IPv4 / IPv6 | UDP    | BTH    | RETH   | Payload   | ICRC   |
| 14 B       | 20 / 40 B   | 8 B    | 12 B   | 16 B   | 可变       | 4 B    |
+------------+-------------+--------+--------+--------+-----------+--------+
                                                        可选，取决于 opcode
```

- **Ethernet**：普通的二层头，带源/目的 MAC 和 EtherType（IPv4 是 0x0800，IPv6 是 0x86DD）。
- **IP**：提供三层路由。RoCEv2 的 GID 通常就是 IPv4-mapped IPv6 地址或 IPv6 地址。
- **UDP**：目标端口 4791。源端口通常由网卡做哈希，用于 ECMP。
- **BTH**（Base Transport Header）：12 字节，所有 RoCEv2 包都有。
- **RETH**（RDMA Extended Transport Header）：16 字节，RDMA WRITE/READ/ATOMIC 使用。
- **Payload**：数据。
- **ICRC**（Invariant CRC）：4 字节，覆盖报文里不应改变的那些字段，防止交换机或链路把包改坏。

BTH 的字段：

| 字段 | 位数 | 作用 |
|---|---|---|
| Opcode | 8 | 区分 SEND/WRITE/READ/ACK/ATOMIC，以及 first/middle/last/only |
| SE | 1 | Solicited Event，请求接收端产生事件 |
| M | 1 | Migration Request |
| Pad | 2 | 填充字节数，保证 4 字节对齐 |
| Tver | 4 | 传输头版本 |
| P_Key | 16 | 分区键，做租户/子网隔离 |
| Dest QP | 24 | 目的 QP 号 |
| A | 1 | ACK Request，要求对端回 ACK |
| PSN | 24 | Packet Sequence Number，包序号 |

RETH 的字段：

| 字段 | 位数 | 作用 |
|---|---|---|
| Virtual Address | 64 | 远端内存的虚拟地址 |
| R_Key | 32 | 远端内存的访问钥匙 |
| DMA Length | 32 | 本次传输长度 |

SEND 不需要 RETH，因为接收缓冲区由远端的 RECV WQE 决定。RDMA WRITE/READ 需要 RETH，因为发起端直接指定远端地址和长度。

### 8.2 一次真实的 RDMA WRITE

```mermaid
sequenceDiagram
    participant APP as 发起端应用
    participant RN as 发起端 RNIC
    participant SW as 交换机
    participant PN as 对端 RNIC
    participant MEM as 对端内存
    APP->>RN: 提交 WQE（WRITE，remote_addr + rkey）
    RN->>RN: 读 WQE，构造 BTH + RETH，按 MTU 分片，分配 PSN
    RN->>SW: RoCEv2 包（UDP 4791）
    SW->>PN: 按 IP 路由转发
    PN->>PN: 校验 QP、P_Key、rkey、地址、长度
    PN->>MEM: DMA 写入
    PN-->>RN: ACK（带回 PSN）
    RN-->>APP: 写 CQE
```

关键步骤：

1. **发起端网卡读 WQE**。WQE 里已经有远端地址、rkey、本地 SGE 列表。网卡自己 DMA 读本地数据，不需要 CPU。
2. **构造报文**。网卡填 BTH（opcode、Dest QP、PSN、ACK Request），填 RETH（VA、rkey、length），必要时按路径 MTU 分片。每个分片有连续的 PSN。
3. **交换机转发**。交换机只看以太网/IP/UDP 头，不解析 BTH。RoCEv2 的一个好处就是可以走标准 IP 网络。
4. **对端网卡校验**。网卡用 Dest QP 找到 QP 上下文，用 rkey 找到 MR，检查访问权限、地址范围、长度。全部通过后，DMA 把数据写进对端内存。
5. **回 ACK**。RC 模式下，接收端按 PSN 回 ACK。发起端收到 ACK 后，释放 WQE，写 CQE。
6. **重传**。如果超时或收到 NAK，发起端重传未确认的 PSN。接收端按 PSN 去重、排序。

这里有个容易误解的点：RoCEv2 的可靠性不是靠 Ethernet 或 UDP 提供的，而是靠 IB 传输层的 PSN/ACK/重传。以太网可以丢包，RC 会重传。但丢包会导致性能下降，所以 RoCEv2 部署通常配置 PFC（Priority Flow Control）或 ECN，让网络尽量无损。

### 8.3 软件实现 RoCEv2 的参照：soft-RoCE

Linux 内核里有一个真正的软件 RoCEv2 实现：`drivers/infiniband/sw/rxe/`，通常叫 soft-RoCE 或 RXE。它注册一个 IB 设备，但底层用内核 UDP 栈发送真实的 RoCEv2 报文：

- `rxe_requester.c`：把 WQE 变成 BTH/RETH 报文，维护 PSN 和重传。
- `rxe_responder.c`：校验入包，执行 DMA（软件 memcpy），生成 ACK/响应。
- `rxe_net.c`：UDP 封装/解封装，端口 4791。

如果你想理解“RoCEv2 协议在软件里怎么实现”，rxe 是最直接的教材。它和本项目的后端是两条不同的路线：

| 路线 | 抽象层次 | 线上报文 | 典型实现 |
|---|---|---|---|
| soft-RoCE | 实现 IB 传输层 | 真正的 RoCEv2 UDP 包 | 内核 `rdma_rxe` |
| virtio-rdma 后端 | 实现 verbs 语义 | 自定义 TCP/以太网 WR 消息 | 本仓库 DPDK 后端 |

### 8.4 这个后端到底做了什么

本项目的后端**没有**构造 BTH/RETH，也**没有**用 UDP 4791。它做的是“verbs 语义的代理”：

- guest 里的应用仍然调用 `ibv_post_send`，provider 仍然写 WQE。
- 后端解析 WQE，得到 opcode、远端地址、rkey、SGE。
- 后端通过自己的 fabric 把“要做什么”告诉对端后端，而不是把“IB 包”发给对端网卡。
- 对端后端在自己的 guest 内存上执行同样的语义。

fabric 的 WR 消息结构（v1/v2 共用）：

```c
struct vrdma_fabric_wr_msg {
    uint32_t qpn;
    uint32_t src_qpn;
    uint32_t opcode;
    uint32_t send_flags;
    uint32_t imm_data;
    uint32_t inv_rkey;
    uint64_t wr_id;
    uint64_t remote_addr;
    uint32_t rkey;
    uint32_t qkey;
    uint8_t  dgid[16];
    uint64_t atomic_compare_add;
    uint64_t atomic_swap;
    uint32_t data_len;
};
```

它携带的是“执行一条 WR 所需的参数”，不是“一个 IB 传输层报文”。对端收到后，用 `vrdma_data_handle_remote_wr` 分派到 SEND/WRITE/READ/ATOMIC 的处理函数。

映射关系：

| RoCEv2 里的东西 | 这个后端里的对应物 |
|---|---|
| GID | 同一个 16 字节 GID，通过 `GID_REG` 同步路由 |
| 目的 MAC | `HELLO` 学习，或配置 `--fabric-peer-mac` |
| Dest QP | `vrdma_fabric_wr_msg.qpn` |
| BTH opcode | `vrdma_fabric_wr_msg.opcode` |
| RETH 的 VA / rkey / length | `remote_addr` / `rkey` / `data_len` |
| PSN | 保存在 `qp->attr.sq_psn` / `rq_psn`，但 fabric 不使用真实 PSN |
| ACK | v1 由 TCP 保证；v2 用 `WR_ACK_BATCH` |
| 重传 | v1 由 TCP；v2 由 `pending_req` 超时重试 |
| ICRC | 没有；依赖 Ethernet FCS 或 TCP 校验和 |
| MTU 分片 | `vrdma_v2_frag_hdr` + 应用层重组 |
| 对端 RNIC 的 DMA | 后端进程用 GPA→HVA 做 memcpy |
| rkey 权限检查 | `vrdma_find_mr_by_rkey` + `vrdma_mr_access_ok` |
| RC 状态机 | `MODIFY_QP` 驱动的软件状态机 |
| P_Key / PD 隔离 | pdn 和 MR access_flags，粒度比硬件粗 |

### 8.5 为什么不做真正的 RoCEv2

这不是“偷懒”，而是设计目标不同。

**第一，后端是进程，不是网卡。** 真正的 RoCEv2 需要 requester/responder 两个包引擎、PSN 窗口、ACK 合并、重传定时器、ICRC 计算、拥塞控制。这些在硬件里是流水线，在软件里是大量分支和定时器。即使实现了，数据搬运仍然要占 CPU，性能不会变成硬件 RDMA。

**第二，guest 内存不是一个物理 RNIC 能直接 DMA 的。** 物理网卡要做 RDMA，需要把 guest 的页表注册进网卡，或者通过 IOMMU 做地址翻译。这又回到了 passthrough/SR-IOV 的老问题。virtio-rdma 选择让后端进程持有 guest 的 GPA 页表，用软件翻译，绕开了硬件限制。

**第三，标准应用只关心 verbs 语义。** perftest、Mooncake 这些程序调用的是 `ibv_post_send`、`ibv_poll_cq`，它们不关心线上是 BTH 还是自定义帧。只要 SEND/WRITE/READ 的语义正确，应用就能跑。

代价也很明确：

- **不互通**。这个后端不能和物理 RoCEv2 网卡直接通信，只能和同构的后端通信。
- **性能差距**。仓库 `docs/performance.md` 的内部基线给出 4 KB WRITE 约 19 Gb/s、64 B 延迟约 49 微秒，和硬件 RDMA 的 92 Gb/s、1 微秒相比差距很大。这些数字来自单机 loopback 拓扑，只证明逻辑正确，真实跨机性能要另行测量。
- **语义边界**。没有真实 PSN/ACK/ICRC，某些依赖硬件行为的调试工具和边界场景可能不适用。

### 8.6 如果要实现真正的 RoCEv2，需要补什么

把当前后端改造成真正的 RoCEv2 端点，至少需要：

1. **报文构造**：BTH、RETH、AETH、ICRC，UDP 4791 封装。
2. **PSN 管理**：每个 QP 的发送窗口、期望 PSN、乱序缓存、ACK/NAK 处理。
3. **重传**：超时重传、RNR 重试、go-back-N 或 selective retransmit。
4. **地址解析**：GID 到 MAC 的邻居发现，或复用内核邻居表。
5. **分片与重组**：按路径 MTU 分片，按 PSN 重组。
6. **拥塞与流控**：ECN、PFC 配合，或至少做发送速率控制。

另一条路是继续用 QEMU 里的 legacy pvrdma 后端：它把 guest 的 WQE 翻译成 `ibv_send_wr`，交给宿主机的真实 RDMA 网卡。这样线上就是真正的 RoCEv2，但要求宿主机有 RDMA 网卡，且每个 guest 的 MR 要注册进网卡。这条路径的代码在 `components/qemu/hw/rdma/rdma_backend.c`，和 `vhost-user-rdma.c` 是两套实现。

### 8.7 读 soft-RoCE 的路线

如果你想把 RoCEv2 的软件实现真正读一遍，`drivers/infiniband/sw/rxe/` 可以按三条线看：

1. **requester**（`rxe_requester.c`）：从 SQ 取 WQE，构造 BTH/RETH，分配 PSN，处理重传。这里能看到 WQE 字段如何变成报文头。
2. **responder**（`rxe_responder.c`）：收包，按 opcode 分派，校验 rkey 和地址，访问 MR，生成 ACK 或响应。
3. **net**（`rxe_net.c`）：UDP 封装/解封装，端口 4791，邻居解析。

再配合 `rxe_opcode.c` 的 opcode 表，就能把“一个 verbs 操作对应哪些报文”串起来。读完 rxe，再回看本项目的后端，你会更清楚两者的分界：rxe 实现的是 IB 传输层，virtio-rdma 后端实现的是 verbs 语义。

---

## 9. 关键设计决策与取舍

| 决策 | 为什么 | 代价 |
|---|---|---|
| QEMU 纯透传，数据面交给后端 | 避免 QEMU 主循环成为瓶颈；后端可以用 DPDK 轮询和多核 | 需要 vhost-user 会话管理、重连、内存表同步 |
| 用户态 provider 直接写 WQE | 绕过内核，减少系统调用；和硬件 RDMA 的编程模型一致 | provider 要自己管理 vring、空闲链表、内存序 |
| guest 内存用 GPA 作为跨层货币 | guest 不知道 HVA；后端用 vhost 内存表翻译 | 后端必须校验 GPA 范围，防止越界 |
| 后端软件实现 IB 语义 | 不依赖物理 RDMA 网卡；可跨机、可共享、可扩展 | 性能受 CPU 和内存带宽限制；语义边界要自己维护 |
| 数据队列按 QP 分桶 | 减少 virtqueue 数量 | 共享队列需要 WQE 携带归属信息；当前稳定配置让每个 QP 独占一对队列 |
| 响应长度区分 user/kernel ABI | 不加字段就能让后端选择 WQE 解析格式 | 约定隐晦，改结构体时容易踩坑 |
| QEMU config 值优先 | 队列拓扑由 QEMU 命令行单点决定 | 后端不能单方面改队列数 |
| CVQ 超时泄漏 ctrl_buf | 避免后端仍在 DMA 时 free 导致 UAF | 极端情况下泄漏内存 |
| 后端热重连 | 后端可独立升级/重启，guest 不感知 | 重连期间数据面短暂中断 |
| v15/v2 双轨 | 稳定线可回退、可 review；实验线可以激进优化 | 两套路径增加维护成本 |
| 单端口、单 completion vector | 简化驱动和后端 | 不支持多端口、多中断向量 |
| 不做 live migration | vhost 后端状态和 dirty page 没做 | 迁移场景受限 |

这些决策里，最值得体会的是“把复杂度放在哪”。硬件 RDMA 把复杂度放在网卡里；soft-RoCE 把复杂度放在内核协议栈里；virtio-rdma 把复杂度放在用户态后端进程里。三种选择对应三种性能、灵活性和可维护性的平衡。

---

## 10. 端到端走查：一次 RDMA WRITE 的完整旅程

### 10.1 控制面：创建 QP

```text
应用 ibv_create_qp
  → provider virtio_rdma_create_qp
      → ibv_cmd_create_qp
          → 内核 ib_uverbs
              → vrdma_create_qp
                  → vrdma_exec_verbs_cmd(CREATE_QP)
                      → CVQ virtqueue_add_sgs + kick + 忙等
                          → DPDK vrdma_ctrl_process
                              → vrdma_handle_create_qp
                                  → 分配 qpn、rq_ring、sq_vq/rq_vq
                                  → vrdma_fabric_register_qp
                              → 写响应、推 used、vring_call
                  → 读回 qpn
                  → 填充 vrdma_create_qp_uresp
      → mmap SQ/RQ
      → vring_init_pool，预投 descriptor
```

对应的源码入口：

| 步骤 | 函数 | 文件 |
|---|---|---|
| provider 入口 | `virtio_rdma_create_qp` | `components/rdma-core/providers/virtio/virtio_rdma.c` |
| 内核入口 | `vrdma_create_qp` | `components/kernel/drivers/infiniband/hw/virtio/vrdma_qp.c` |
| CVQ 执行器 | `vrdma_exec_verbs_cmd` | `components/kernel/drivers/infiniband/hw/virtio/vrdma_cmd.c` |
| 后端分发 | `vrdma_ctrl_process` | `components/dpdk/app/vhost-rdma-v15/rdma_ctrl.c` |
| 后端创建 QP | `vrdma_handle_create_qp` | 同上 |

### 10.2 数据面：本地 peer 的 RDMA WRITE

假设两个 VM 由同一个后端进程管理，A 对 B 做 RDMA WRITE。

```text
A 应用 ibv_post_send(RDMA_WRITE, remote_addr, rkey, sge)
  → provider 在 A 的 SQ 环写 WQE
  → 更新 avail，写 notify 页
  → 后端被 kick eventfd 唤醒
      → vrdma_process_sq
          → vrdma_desc_chain + vrdma_map_desc（GPA→HVA）
          → vrdma_parse_send_wqe
          → vrdma_handle_send
              → vrdma_get_dst_backend：判断目的在本地 peer
              → vrdma_handle_rdma_write
                  → vrdma_send_lookup_local_peer
                  → vrdma_find_mr_by_rkey(B 的 rkey)
                  → vrdma_mr_access_ok(REMOTE_WRITE)
                  → vrdma_copy_to_remote：从 A 的 SGE 拷到 B 的 MR
              → vrdma_build_cqe + vrdma_cq_push（A 的 send CQ）
  → 后端写 A 的 CQ used ring，vring_call
  → A 应用 ibv_poll_cq 拿到完成
```

这条路径里没有网络。数据从 A 的 guest 内存拷到 B 的 guest 内存，两个地址都在同一个后端进程的地址空间里（通过 vhost 内存表映射）。这是“单机多 VM”场景的特权。

### 10.3 数据面：跨机的 RDMA READ

假设 A 在机器 1，B 在机器 2，A 对 B 做 RDMA READ。

```text
A 应用 ibv_post_send(RDMA_READ, remote_addr, rkey, 本地 SGE)
  → provider 写 WQE + doorbell
  → A 后端 vrdma_process_sq
      → vrdma_handle_send
          → vrdma_get_dst_backend：GID 路由到远端 backend
          → vrdma_handle_rdma_read
              → 跨机没有 fast path（v2 的 fast path 能力为 false）：
                  → vrdma_send_try_remote：发 WR 消息
                      → fabric v2：vrdma_v2_hdr + WR + req_id
                      → 对端后端 vrdma_data_handle_remote_wr
                          → vrdma_handle_remote_read_wr
                          → 读 B 的 MR
                          → WR_RESP 回传数据
                  → A 后端 vrdma_data_handle_remote_resp
                  → 把数据落到 A 的 SGE
                  → 推 send CQE
```

同一主机、UNIX transport 的本地 peer 才有 `vrdma_copy_from_remote_mr` 的直接读路径，见 7.5 和 7.8。

RDMA READ 是唯一需要“响应数据”的单边操作。WRITE 只需要 ACK，READ 需要把数据带回来。这也是为什么 READ 的延迟通常比 WRITE 高，以及为什么 v2 要专门做 deferred read 和 shadow CQ 来避免死锁。

### 10.4 谁碰了什么

| 阶段 | guest 应用 | provider | guest 内核 | QEMU | 后端 | fabric |
|---|---|---|---|---|---|---|
| 创建 QP | 调用 API | 发命令、mmap | 发 CVQ、建 mmap | 建 vhost 通道 | 分配 qpn | 注册 QP |
| 注册 MR | 调用 API | 发命令 | pin 页、传 GPA 页表 | 无 | 保存页表 | 同步 MR |
| post_send | 填 wr | 写 WQE、敲门铃 | 用户 QP 不参与 | 不参与 | 解析、执行 | 跨机时转发 |
| 完成 | poll_cq | 读 CQE 环 | 内核 CQ 走中断 | 注入中断 | 写 CQE | 回 ACK/数据 |
| 销毁 | 调用 API | 发命令 | 发 CVQ | 无 | 释放资源 | 注销 |

这张表可以直接用来定位问题：如果创建 QP 失败，看内核和后端；如果 post_send 后没有完成，看 provider 的 WQE 和后端的 CQ；如果跨机不通，看 fabric 的 GID/MR 同步。

---

## 11. 动手实验与阅读路线

### 11.1 构建顺序

推荐按“先 guest 侧 ABI，再设备模型，最后后端”的顺序：

1. **内核**：在 linux 6.16.8 树上编译 `drivers/infiniband/hw/virtio`，得到 `vrdma.ko`。
2. **rdma-core**：编译 `providers/virtio`，得到 `libvirtio-rdma.so`，同时编译 perftest。
3. **QEMU**：启用 `CONFIG_VHOST_USER_RDMA`，编译 `vhost-user-rdma` 设备。
4. **DPDK**：把 `app/vhost-rdma-v15` 放回 DPDK 树，编译 `dpdk-vhost-rdma-v15`。

具体命令见 `docs/build.md`。

### 11.2 启动 VM 的三个硬约束

`scripts/run-vrdma-vm.sh` 里有三个容易踩的坑：

1. **共享内存后端必须用 memfd + share=on**。vhost 需要把 guest RAM 的 fd 传给后端，普通匿名内存会让 `vhost_set_mem_table` 返回 `EINVAL`。
2. **队列数必须和后端一致**。脚本用 `data-queue-pairs=16,num-queues=65`，即 1 条控制 + 32 条 CQ + 32 条数据。QEMU 默认 2 对会让 guest 和后端对队列拓扑的理解不一致，probe 或数据面会失败。
3. **单口配对**：同一个 PCI slot 的 function 0 放 virtio-net，function 1 放 vhost-user-rdma。guest 驱动靠这个关系找配对 netdev，生成 GID。

### 11.3 guest 内的最小验证

```bash
sudo modprobe ib_core
sudo modprobe ib_uverbs
sudo insmod vrdma.ko
ibv_devinfo -d vrdma0          # 期望 PORT_ACTIVE
ibv_rc_pingpong -d vrdma0 -g 1 -n 1 -s 4096
```

`-g 1` 选 IP-based GID。`-g 0` 是 link-local，后端没有为它注册路由，连接会失败。

再往上跑 perftest：

```bash
ib_write_bw -d vrdma0 -g 1 -s 4096 -n 1000
ib_read_bw  -d vrdma0 -g 1 -s 4096 -n 1000
ib_send_bw  -d vrdma0 -g 1 -s 4096 -n 1000
```

### 11.4 观察点

- **guest 内核日志**：`dmesg | grep vrdma`，看 probe、CVQ 命令、CQ 中断。
- **后端日志**：`RTE_LOG` 输出的 `CTRL RX/TX`、`SQ wqe`、`CQ push`，能对上每一条 WQE。
- **provider 调试**：`VRDMA_PROVIDER_DEBUG=1`，打印 QP/CQ 的 mmap 参数和 post_send 细节。
- **provider 性能**：`VRDMA_PROVIDER_PROFILE=1`，打印各阶段耗时。
- **队列状态**：后端日志里的 `avail_idx` / `used_idx` 能看出是否卡在门铃或 CQE 回收。

### 11.5 常见故障

| 现象 | 可能原因 | 排查 |
|---|---|---|
| probe 返回 `-EINVAL` | 队列数不匹配 | 检查 QEMU `num-queues` 和后端 config |
| `ibv_devinfo` 看不到设备 | 驱动没加载、netdev 没配上 | `dmesg`、`ls /sys/class/infiniband` |
| `ibv_rc_pingpong` 连不上 | GID index 选错 | 用 `-g 1`；查 `ibv_devinfo -v` 的 GID 表 |
| post_send 后一直不完成 | 门铃没写、WQE 格式错、CQ 没预投 | provider 日志、后端 `SQ wqe` / `CQ push` |
| 大 MR 注册失败 | 超过页表上限 | 用户 MR 硬上限 2M 页（8 GiB @4K），实践中先按 ≤1 GiB 验证 |
| 跨机不通 | GID 没注册、MR 没同步、MAC 不对 | 后端 `GID_REG` / `MR_REG` 日志，`HELLO` 是否收到 |
| 后端重启后 guest 卡住 | 重连没完成 | QEMU chardev 日志，`connected` 状态 |

### 11.6 建议的源码阅读顺序

1. `components/kernel/drivers/infiniband/hw/virtio/vrdma_dev_api.h`：先看 config 和命令枚举。
2. `components/kernel/drivers/infiniband/hw/virtio/vrdma_abi.h`：看 CQE、mmap 响应、WQE 线格式。
3. `components/kernel/drivers/infiniband/hw/virtio/vrdma_main.c` 和 `vrdma_dev.c`：看 probe 和队列布局。
4. `components/kernel/drivers/infiniband/hw/virtio/vrdma_cmd.c`：看同步控制命令。
5. `components/kernel/drivers/infiniband/hw/virtio/vrdma_qp.c` 和 `vrdma_cq_pd.c`：看 mmap 布局。
6. `components/rdma-core/providers/virtio/virtio_rdma.c`：看 provider 如何填 WQE、poll CQ。
7. `components/qemu/hw/rdma/vhost-user-rdma.c`：看设备模型和 vhost-user 生命周期。
8. `components/dpdk/app/vhost-rdma-v15/rdma_common.h`：看后端复刻的 ABI。
9. `rdma_ctrl.c`：看控制命令处理。
10. `rdma_data.c`：看 SQ/RQ 轮询、WR 执行、CQ 生产。
11. `fabric/fabric_v2_dpdk.c`：看跨机 fabric 的帧格式和收发。

---

## 12. 附录：术语、文件地图与调试清单

### 12.1 术语表

| 术语 | 含义 |
|---|---|
| WQE | Work Queue Entry，工作队列元素，描述一次 SEND/WRITE/READ |
| CQE | Completion Queue Entry，完成队列元素 |
| WR | Work Request，应用提交的工作请求；WQE 是它的内存编码 |
| SGE | Scatter/Gather Entry，`{addr, length, lkey}` |
| PD | Protection Domain，保护域 |
| MR | Memory Region，注册内存 |
| lkey / rkey | 本地 / 远程访问 MR 的钥匙 |
| QP | Queue Pair，SQ + RQ |
| SQ / RQ | Send Queue / Receive Queue |
| CQ | Completion Queue |
| RC | Reliable Connection，可靠连接 |
| UD | Unreliable Datagram，不可靠数据报 |
| PSN | Packet Sequence Number，包序号 |
| GID | Global Identifier，128 位全局标识，RoCE 里常是 IP 地址 |
| AH / AV | Address Handle / Address Vector，地址句柄，含 dmac、dgid |
| CVQ | Control Virtqueue，控制队列 |
| vring | virtio 的描述符表、avail 环、used 环 |
| doorbell | 门铃，MMIO 写，通知设备队列有更新 |
| GPA / HVA | Guest Physical Address / Host Virtual Address |
| vhost-user | QEMU 与外部后端进程共享 virtqueue 的协议 |
| fabric | 后端之间的转发层，v1=TCP，v2=DPDK 以太网 |
| RoCEv2 | RDMA over Converged Ethernet v2，IB 传输层跑在 UDP 4791 上 |
| BTH / RETH | Base / RDMA Extended Transport Header |
| ICRC | Invariant CRC，RoCEv2 报文的不变量校验 |

### 12.2 文件地图

```text
components/
├── kernel/drivers/infiniband/hw/virtio/
│   ├── vrdma_main.c        probe/remove，virtio 驱动注册
│   ├── vrdma_dev.c         config 读取、virtqueue 分配
│   ├── vrdma_cmd.c         CVQ 同步命令执行器
│   ├── vrdma_qp.c          QP 创建/修改/销毁、mmap
│   ├── vrdma_cq_pd.c       CQ/PD 创建/销毁、CQ mmap
│   ├── vrdma_data.c        poll_cq、post_send、post_recv
│   ├── vrdma_mr.c          MR 注册、页表
│   ├── vrdma_user.c        GID、AH、ucontext、mmap
│   ├── vrdma_queue.c       CQ 中断回调、QP 参数校验
│   ├── vrdma_ib.c          ib_device_ops、设备注册
│   ├── vrdma_dev_api.h     config、控制命令、请求/响应
│   └── vrdma_abi.h         CQE、mmap 响应、WQE 线格式
├── rdma-core/providers/virtio/
│   ├── virtio_rdma.c       verbs ops、post_send、poll_cq
│   ├── virtio.c            vring 缓冲池、avail/used 操作
│   ├── virtio.h            vring 内部结构
│   └── virtio_rdma_abi.h   用户态 ABI
├── qemu/
│   ├── hw/rdma/vhost-user-rdma.c   设备模型、vhost-user 生命周期
│   ├── hw/virtio/vhost-user-rdma-pci.c  virtio-pci 包装
│   └── include/standard-headers/rdma/virtio_rdma.h  config 布局
└── dpdk/app/vhost-rdma-v15/
    ├── rdma_main.c          EAL、vhost 注册、主循环
    ├── rdma_ctrl.c          CVQ 命令处理
    ├── rdma_data.c          SQ/RQ 轮询、WR 执行、CQE
    ├── rdma_common.h        后端结构、ABI 复刻、GPA 翻译
    ├── rdma_fabric.c        fabric 选择和路由
    ├── fabric/fabric.h      fabric 接口
    ├── fabric/fabric_v1_tcp.c   TCP fabric
    └── fabric/fabric_v2_dpdk.c  DPDK 以太网 fabric
```

### 12.3 调试清单

**控制面卡住**

1. `dmesg | grep CVQ` 看有没有 timeout。
2. 后端日志里有没有对应的 `CTRL RX cmd=...`。
3. QEMU 的 vhost-user 是否已经 `started`。
4. 队列数是否一致。

**数据面没有 CQE**

1. provider 是否真的更新了 avail？看 `VRDMA_PROVIDER_DEBUG=1`。
2. 门铃是否写了？`vring_notify` 是否被调用。
3. 后端是否看到 SQ avail？看 `SQ wqe` 日志。
4. CQ 是否预投了 CQE 缓冲？看 `CQ push` 日志。
5. WQE 解析是否失败？看 `SQ parse failed`。

**跨机不通**

1. `HELLO` 是否收到，对端 MAC 是否学到。
2. `GID_REG` 是否同步，`route_gid` 是否返回正确 backend。
3. `MR_REG` 是否同步，rkey 是否能查到。
4. fabric MTU 是否够，分片/重组是否正常。
5. 物理网卡是否把自定义 EtherType 0xA55A 转发到了后端。

**性能不对**

1. 是否命中了 fast path（单 WR、单 SGE、RC RDMA）。
2. 门铃是否被合并，VM exit 次数是否过多。
3. CQE 是否批量推送，`vring_call` 是否过于频繁。
4. MR 是否连续，GPA→HVA 是否走 flat 路径。
5. 是否跨 NUMA，后端 worker 和网卡是否同 NUMA。

### 12.4 一句话回顾

RDMA 把“发送”变成“网卡执行 WQE、写 CQE”。virtio-rdma 把这套接口原样搬进虚拟机，把“网卡”换成“宿主机上的后端进程”。控制面走 CVQ，数据面走 mmap 的 vring 和门铃。后端用 rkey 校验权限，用 GPA 页表访问 guest 内存，用 fabric 把 WR 代理到对端。它实现的是 verbs 语义，不是 RoCEv2 的线上报文。理解了这个分层，你就理解了这套代码为什么长这样。

