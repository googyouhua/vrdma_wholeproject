# vRDMA 单物理口架构对比与落地路线

## 1. 文档目的

本文用于回答三个非常具体的问题：

1. `DPDK vhost-user` 成熟单口方案到底是什么样子。
2. 当前 `vRDMA + fabric v2 raw` 原型和成熟单口方案差在哪里。
3. 如果目标是 **单宿主机单物理口落地**，整个工程还需要哪几步。

本文不是历史归档，而是当前继续推进单口方案的现行设计说明。

---

## 2. 一页结论

当前方案不是不能单口落地，而是还缺两层正式机制：

- 把 Guest RDMA 设备和配对 netdev 的关系做成正式机制，不再依赖同 slot/function 的开发态 hack。
- 把 backend raw fabric 的 peer 发现和单口共存做成正式机制，不再依赖原型态广播发现。

换句话说，问题不在于 `vhost-user`，也不在于“一定要两张物理口”，而在于当前 `vRDMA fabric v2` 还没有像成熟 `virtio-net + DPDK` 方案那样，把 **guest side pairing** 和 **single-port datapath coexistence** 两件事工程化做完。

---

## 3. 三种架构对比

### 3.1 成熟的 `vhost-user virtio-net + DPDK` 单口方案

```text
               Host userspace
+---------------------------------------------------+
| DPDK app / OVS-DPDK / userspace vSwitch           |
|                                                   |
|  +-------------------+    +-------------------+   |
|  | vhost-user port A |    | vhost-user port B |   |
|  |   (VM1 virtio)    |    |   (VM2 virtio)    |   |
|  +---------+---------+    +---------+---------+   |
|            |                            |         |
|            +------------+  +------------+         |
|                         |  |                      |
|                    switching / flow / ACL         |
|                         |                         |
|                    DPDK PMD uplink                |
+-------------------------+-------------------------+
                          |
                    one physical NIC port
                          |
                     external network
```

这个方案的关键点不是“宿主机 Linux 也继续直接使用这张口”，而是：

- 物理口由 DPDK PMD 接管
- VM 的 `virtio-net` 也进入同一个 userspace datapath
- uplink、转发、分类都在一套 DPDK pipeline 里闭环

因此它是单口，但不是“host kernel 网络 + DPDK raw”混着原样跑。

### 3.2 当前 vRDMA 原型方案

```text
                         Host userspace
+---------------------------------------------------------------+
| vhost-user-rdma backend                                       |
|                                                               |
|   control vq / cq / sq / rq                                   |
|          |                                                    |
|      guest vRDMA device                                       |
|          |                                                    |
|   guest verbs / ibv_rc_pingpong                               |
|                                                               |
|   fabric v2 raw (ethertype 0xa55a)                            |
|          |                                                    |
|      DPDK PMD uplink  ---------------------> physical NIC     |
|                                                               |
|   paired virtio-net relationship                              |
|   currently inferred by "same PCI slot hack"                  |
+---------------------------------------------------------------+
```

当前原型已经具备：

- `vhost-user-rdma` 设备模型
- backend 内部 vRDMA 语义处理
- `fabric v2` raw packet 数据面
- DPDK PMD 物理口收发

但它和成熟单口方案比，仍然有两个结构性短板：

1. Guest 侧 netdev 绑定还不是正式机制。
2. raw fabric 的单口共存还不是正式机制。

### 3.3 目标态：单物理口、双逻辑业务面

```text
                           Host userspace
+-------------------------------------------------------------------+
| vRDMA backend + DPDK datapath                                     |
|                                                                   |
|  [VM side]                         [uplink side]                  |
|  vhost-user-rdma queues            DPDK PMD physical port         |
|  paired virtio-net / netdev        same one physical NIC port     |
|        |                                   |                      |
|        +------------- unified classifier / switch ----------------+
|                              |                 |                   |
|                              |                 +--> normal net     |
|                              |                      (virtio-net)   |
|                              +--> ethertype 0xa55a                |
|                                   (vRDMA fabric v2 raw)           |
|                                                                   |
|  peer identity: explicit config / control-plane                   |
|  guest binding: explicit RDMA <-> netdev relationship             |
+-------------------------------------------------------------------+
```

这个目标态里，“raw 口”的正确含义不是：

- 再给 VM 增加一个 tap 口
- 再给宿主机增加一张物理网卡

而是：

- **同一张物理网卡**
- **同一个 DPDK datapath**
- **两类逻辑流量**
  - 普通网络流量
  - `ethertype 0xa55a` 的 vRDMA fabric 流量

---

## 4. 当前原型与成熟单口方案的核心差异

### 4.1 Guest netdev 关系还不是正式机制

当前资料显示：

- `virtio-net` 放在同一 slot 的 function 0
- `vhost-user-rdma` 放在同一 slot 的 function 1
- Guest 内当前 netdev 配对逻辑依赖这个关系

相关资料：

- `app/vhost-rdma/_archive_20260605_cleanup/docs/VRDMA_WRITE_ONLY_DELIVERY_CHECKLIST.zh-CN.md`
- `app/vhost-rdma/_archive_20260605_cleanup/docs/VRDMA_CAPABILITY_STATUS.zh-CN.md`

归档内核快照也明确写了同 slot 反查逻辑入口：

- `app/vhost-rdma/_archive_20260605_cleanup/backup_snapshots/backup_before_p0_20260605_085526/linux-6.16.8/drivers/infiniband/hw/virtio/vrdma_netdev.c`

因此这块目前是 **开发态 bring-up 手段**，不是正式产品机制。

### 4.2 Peer 发现和控制同步还带原型色彩

当前 backend 活代码的 v2 入口主要在：

- [rdma_main.c](/mnt/sda5/Code_vhost_user_rdma/dpdk/app/vhost-rdma/rdma_main.c:25)
- [rdma_fabric.c](/mnt/sda5/Code_vhost_user_rdma/dpdk/app/vhost-rdma/rdma_fabric.c:73)
- [fabric_v2_dpdk.c](/mnt/sda5/Code_vhost_user_rdma/dpdk/app/vhost-rdma/fabric/fabric_v2_dpdk.c:94)

当前阶段已经补上的第一步能力是：

- 新增 `--fabric-peer-mac`
- `HELLO` 可按显式 peer MAC 定向发送
- `QP/GID/MR` 控制同步消息也优先定向发给明确 peer

这一步解决的是：

- 不再把 peer 发现完全建立在广播发现之上
- 给单口共存提供一个明确的对端身份抓手

但它还没有解决：

- 多 peer / peer table
- 启动时序下的 control-plane 完整收敛
- 普通网络面与 raw fabric 面在同一 uplink 上的正式分类与管理

### 4.3 “单口”还没有形成完整 datapath 闭环

成熟 `virtio-net + DPDK` 单口方案的本质是：

- 物理 uplink 在 DPDK
- VM 虚拟口也在 DPDK
- datapath 闭环也在 DPDK

而当前 vRDMA 原型的问题是：

- raw fabric 已经进入 DPDK uplink
- 但 paired netdev 这一半还没有完成同等级的正式接入与共存设计

因此用户会直观感受到：

- backend 一起，物理口就被 DPDK 接管
- 宿主机原有 IP/内核网络不再按以前方式工作

这不是单口方案本身错误，而是单口闭环还没有做完。

---

## 5. 单口落地的四步工程路线

## 5.1 第一步：显式 peer 身份与定向发现

目标：

- 不再依赖广播 `HELLO` 作为唯一发现手段
- 先把对端身份从“靠环境碰运气”变成“配置明确”

当前状态：

- 已完成第一版
- 活代码已经支持 `--fabric-peer-mac`

现有入口：

- [rdma_main.c](/mnt/sda5/Code_vhost_user_rdma/dpdk/app/vhost-rdma/rdma_main.c:77)
- [rdma_common.h](/mnt/sda5/Code_vhost_user_rdma/dpdk/app/vhost-rdma/rdma_common.h:140)
- [fabric_v2_dpdk.c](/mnt/sda5/Code_vhost_user_rdma/dpdk/app/vhost-rdma/fabric/fabric_v2_dpdk.c:229)

下一步可继续补：

- `peer-id` / `peer-ip` / peer table
- 配置化多对端
- 更清晰的 sync/replay 状态机

## 5.2 第二步：Guest RDMA <-> netdev 正式绑定

目标：

- 不再依赖“同一 PCI slot 的 function 0/1”来反查 netdev
- 改成显式绑定模型

建议机制：

- Guest 模块参数，例如 `vrdma_netdev_name`
- 或 QEMU / virtio 配置面显式传递绑定关系
- 保留 slot fallback 只作为 debug 兜底，而不是默认主路径

现有资料入口：

- `app/vhost-rdma/_archive_20260605_cleanup/docs/VRDMA_CAPABILITY_STATUS.zh-CN.md`
- `app/vhost-rdma/_archive_20260605_cleanup/backup_snapshots/backup_before_p0_20260605_085526/linux-6.16.8/drivers/infiniband/hw/virtio/vrdma_ib.c`
- `app/vhost-rdma/_archive_20260605_cleanup/backup_snapshots/backup_before_p0_20260605_085526/linux-6.16.8/drivers/infiniband/hw/virtio/vrdma_netdev.c`

这一步大概率不在当前 DPDK backend 目录内独立完成，需要 guest driver / QEMU 配合。

## 5.3 第三步：单口共存 datapath 正式化

目标：

- 同一张物理口上，同时承载：
  - paired `virtio-net` 的普通网络流量
  - `0xa55a` vRDMA fabric raw 流量

需要做的事情包括：

- 明确分类面：普通网络 vs raw fabric
- 明确收包面：哪些包进 raw pipeline，哪些包进普通网络 pipeline
- 明确发送面：两类流量如何共享同一 uplink
- 明确管理面：这一切不再依赖宿主机内核原有 IP 配置

这一块做完后，单口方案才会像成熟 `vhost-user virtio-net` 方案那样自然。

当前已落的第一版实现是：

- backend 新增 `--paired-net-ifname`
- backend 在 host 侧配对 tap 上打开 raw socket
- PF 收到的非 `0xa55a` 流量，按 `paired virtio-net mac + 广播/组播` 分类后转发回 tap
- tap 发出的普通以太帧，再由 backend 发到同一张 DPDK PF

也就是说，当前已经把：

- `0xa55a` raw fabric 面
- paired `virtio-net` 普通网络面

放进了同一个 backend 进程里做第一版单口闭环。

## 5.4 第四步：生产化与压测闭环

目标：

- 让单口方案不只是“能跑通”，而是“能稳定调试、能稳定复现、能有压测结论”

需要补齐：

- 异常 peer 清理
- 启动顺序容错
- replay / resync 完整性
- 更强日志与统计
- 单口联调 runbook
- 带宽压测与 RTT 压缩双线验证

---

## 6. 当前建议的联调顺序

在单口方案还没完全闭环前，建议使用下面的联调顺序：

1. 两边只起 backend
2. 确认 raw 口能看到 `ether proto 0xa55a`
3. 确认两边 backend 日志都出现 `peer discovered`
4. 再起 VM
5. VM 内确认专用配对 `virtio-net` 仍可互通
6. 再跑 `ibv_rc_pingpong`

当前阶段，不要再把“宿主机内核 IP 是否还能直接 ping 通”作为 raw bring-up 的第一判断标准；如果 PF 已被 DPDK PMD 接管，宿主机原有内核网络行为变化是预期现象。

---

## 7. v2 相对 v1 的理论收益边界

### 7.1 已知基线

现有性能分析文档显示，在双宿主机双 VM、`4KB ibv_rc_pingpong`、单 outstanding 模型下，当前稳态大致为：

- 吞吐：`0.82 ~ 0.86 Gbit/s`
- RTT：`76 ~ 80 us/iter`

参考资料：

- `app/vhost-rdma/_archive_20260605_cleanup/docs/VRDMA_DUAL_HOST_DUAL_VM_PERF_ANALYSIS_2026-05-03.zh-CN.md`

### 7.2 v2 的理论收益来自哪里

相对 v1，v2 的理论收益主要来自：

- 去掉 TCP/socket/kernel 网络栈的结构性开销
- 减少 syscall / softirq / bridge / iptables 一类背景成本
- 缩短 backend-to-backend 数据路径
- 为 burst / multi-queue / poll-mode 优化提供更直接的空间

### 7.3 不应夸大的地方

即使切到 v2，也不能期待：

- `4KB rc_pingpong` 单 outstanding 直接接近物理 `100G`

因为这个模型天然强依赖 RTT，吞吐上限本来就被每轮往返时间压住。

### 7.4 一个合理的理论区间

如果只看当前 `4KB rc_pingpong` 模型，v2 的理论收益更像：

- 先通过压 RTT 获得 `30% ~ 100%` 这一量级的改善空间

例如：

- `80us -> 60us`，吞吐大约提升到 `1.09 Gbit/s`
- `80us -> 50us`，吞吐大约提升到 `1.31 Gbit/s`
- `80us -> 40us`，吞吐大约提升到 `1.64 Gbit/s`

因此：

- 对 RTT 敏感的小消息/单 outstanding 模型，v2 价值主要体现在压低延迟
- 对 `ib_write_bw` / `ib_send_bw` / 更深队列深度场景，v2 的带宽上限潜力会更明显

---

## 8. 下一阶段的代码入口

如果继续沿单口路线推进，建议优先按下面顺序改：

1. backend peer/config 继续正式化  
   入口：
   - [rdma_main.c](/mnt/sda5/Code_vhost_user_rdma/dpdk/app/vhost-rdma/rdma_main.c:77)
   - [rdma_common.h](/mnt/sda5/Code_vhost_user_rdma/dpdk/app/vhost-rdma/rdma_common.h:140)
   - [fabric_v2_dpdk.c](/mnt/sda5/Code_vhost_user_rdma/dpdk/app/vhost-rdma/fabric/fabric_v2_dpdk.c:699)

2. peer sync / replay 状态机梳理  
   入口：
   - [rdma_fabric.c](/mnt/sda5/Code_vhost_user_rdma/dpdk/app/vhost-rdma/rdma_fabric.c:150)
   - [fabric_v2_dpdk.c](/mnt/sda5/Code_vhost_user_rdma/dpdk/app/vhost-rdma/fabric/fabric_v2_dpdk.c:606)
   - [fabric_v2_dpdk.c](/mnt/sda5/Code_vhost_user_rdma/dpdk/app/vhost-rdma/fabric/fabric_v2_dpdk.c:1258)

3. Guest netdev 显式绑定机制  
   入口资料：
   - `app/vhost-rdma/_archive_20260605_cleanup/backup_snapshots/backup_before_p0_20260605_085526/linux-6.16.8/drivers/infiniband/hw/virtio/vrdma_netdev.c`
   - `app/vhost-rdma/_archive_20260605_cleanup/backup_snapshots/backup_before_p0_20260605_085526/linux-6.16.8/drivers/infiniband/hw/virtio/vrdma_ib.c`

4. 单口共存 datapath 设计与实现  
   当前 active backend 入口：
   - [fabric_v2_dpdk.c](/mnt/sda5/Code_vhost_user_rdma/dpdk/app/vhost-rdma/fabric/fabric_v2_dpdk.c:179)
   - [fabric_v2_dpdk.c](/mnt/sda5/Code_vhost_user_rdma/dpdk/app/vhost-rdma/fabric/fabric_v2_dpdk.c:627)

---

## 9. 结论

当前 `vRDMA fabric v2` 的问题不是“不能单口”，而是还没有把：

- Guest 绑定
- peer 发现
- 单口共存

这三件事做成正式工程机制。

一旦这些机制补齐，它的单口产品形态就会越来越接近成熟的 `vhost-user virtio-net + DPDK` 单口方案：

- 一张物理口
- 一个 userspace datapath
- 两类逻辑业务流
- 一套明确的配置和调试方法
