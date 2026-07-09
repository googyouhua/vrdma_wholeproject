# vRDMA 单物理口联调 Runbook

本文是当前 `vRDMA + fabric v2 + DPDK raw` 的单口联调手册。

目标不是验证“宿主机内核 IP 还能不能继续直接走这张 PF”，而是验证下面这条单口闭环：

1. 两边 backend 先通过 `ethertype 0xa55a` 完成 peer 发现
2. VM 内配对 `virtio-net` 仍可正常互通
3. `ibv_rc_pingpong` 可以通过普通 TCP 交换 QP 信息，再通过 vRDMA 跑通

---

## 1. 先说结论

“raw 口”在当前方案里的含义是：

- 不是再给 VM 加一个新的 tap
- 不是再多用一张宿主机物理网卡
- 而是同一张物理口上，DPDK datapath 按流量类型分两类逻辑面：
  - 普通 `virtio-net` 流量
  - `ethertype 0xa55a` 的 vRDMA fabric raw 流量

如果 backend 起起来以后，宿主机原来绑在这张 PF 上的内核 IP 不再能直接 ping，这本身是预期现象，因为 PF 已经被 DPDK PMD 接管。

---

## 2. 当前已经具备的机制

当前代码已经支持：

- backend 显式配置对端 raw MAC：`--fabric-peer-mac`
- backend 把 guest 配对 `virtio-net` 的 MAC 写入 virtio RDMA config：`--paired-net-mac`
- backend 显式接入 host 侧配对 tap：`--paired-net-ifname`
- QEMU 侧正式显式传递配对关系：
  - `paired-netdev=<virtio-net qdev id>`
  - `paired-net-mac=<virtio-net mac>`
- guest driver 绑定顺序：
  1. 模块参数 `vrdma_netdev_name=`
  2. virtio config 里的配对 MAC
  3. 同 slot fallback

因此现在调试时，推荐优先走：

- QEMU `paired-netdev=...`
- backend `--paired-net-ifname=<host tap>`
- guest 自动按 MAC 绑定

而不是继续完全依赖同 slot hack。

---

## 3. 本次联调使用的真实二进制路径

### backend

```bash
/mnt/sda5/Code_vhost_user_rdma/dpdk/build/app/dpdk-vhost-rdma
```

### QEMU

```bash
/mnt/sda5/Code_vhost_user_rdma/qemu-8.2.0/build-local/qemu-system-x86_64
```

### rdma-core pingpong

```bash
/mnt/sda5/Code_vhost_user_rdma/rdma-core-virtio-rdma/bin/ibv_rc_pingpong
```

注意：当前不是 `build/bin/ibv_rc_pingpong`，而是 `bin/ibv_rc_pingpong`。

---

## 4. 联调前先准备四个 MAC

假设：

- host222 的 DPDK uplink PF Linux 名字是 `<PF222>`
- host223 的 DPDK uplink PF Linux 名字是 `<PF223>`
- VM222 的专用 `virtio-net` MAC 是 `<VM222_NET_MAC>`
- VM223 的专用 `virtio-net` MAC 是 `<VM223_NET_MAC>`

### 4.1 查宿主机物理口 MAC

在 222 上：

```bash
ip link show <PF222>
ethtool -P <PF222>
```

在 223 上：

```bash
ip link show <PF223>
ethtool -P <PF223>
```

记下：

- `HOST222_PF_MAC`
- `HOST223_PF_MAC`

### 4.2 规划 VM 专用 virtio-net MAC

示例：

```text
VM222: 52:54:00:eb:f5:6b
VM223: 52:54:00:eb:f5:7b
```

---

## 5. 正确启动顺序

必须按下面顺序：

1. 先只起两边 backend
2. 看 raw 口是否出现 `0xa55a`
3. 看 backend 是否出现 `peer discovered`
4. 再起两边 VM
5. 先验证 VM 间普通 IP 互通
6. 最后再跑 `ibv_rc_pingpong`

---

## 6. 先起 backend

### 6.1 host222

```bash
taskset -c 2,3 /mnt/sda5/Code_vhost_user_rdma/dpdk/build/app/dpdk-vhost-rdma \
  -l 2-3 --main-lcore 2 -n 4 --log-level=info -- \
  -s /tmp/vhost-rdma-host222.sock \
  --vrdma-mode v2 \
  --fabric-backend dpdk \
  --fabric-port-id 0 \
  --fabric-queue-num 1 \
  --fabric-mtu 1500 \
  -b 222 \
 -m backpressure \
  -p 0 \
  --fabric-peer-mac <HOST223_PF_MAC> \
  --paired-net-mac <VM222_NET_MAC> \
  --paired-net-ifname <tap222>
```

### 6.2 host223

```bash
taskset -c 2,3 /mnt/sda5/Code_vhost_user_rdma/dpdk/build/app/dpdk-vhost-rdma \
  -l 2-3 --main-lcore 2 -n 4 --log-level=info -- \
  -s /tmp/vhost-rdma-host223.sock \
  --vrdma-mode v2 \
  --fabric-backend dpdk \
  --fabric-port-id 0 \
  --fabric-queue-num 1 \
  --fabric-mtu 1500 \
  -b 223 \
 -m backpressure \
  -p 0 \
  --fabric-peer-mac <HOST222_PF_MAC> \
  --paired-net-mac <VM223_NET_MAC> \
  --paired-net-ifname <tap223>
```

### 6.3 期待日志

至少看到：

```text
installed rx flow for ethertype 0xa55a on port 0 queue 0
paired net coexist enabled on host ifname ...
paired net coexist socket ready on ...
fabric v2 using configured peer mac ...
HELLO sent: backend_id=... mode=directed
peer discovered: backend=... ready=1 mac=...
```

如果只有 `HELLO sent`，没有 `peer discovered`，先不要起 VM。

---

## 7. raw 口抓包检查

在 222 上：

```bash
tcpdump -eni <PF222> ether proto 0xa55a
```

在 223 上：

```bash
tcpdump -eni <PF223> ether proto 0xa55a
```

正确现象：

- 两边 backend 都起来后，可以看到 `0xa55a` 帧
- 两边 backend 日志都应出现 `peer discovered`

如果抓不到：

1. 先确认 `--fabric-port-id` 对应的就是这张 PF
2. 确认两边 `--fabric-peer-mac` 是否填反
3. 确认交换机 / 直连链路正常
4. 确认 DPDK 绑定的就是目标 PF

`--paired-net-ifname` 的 bring-up 说明：

- backend 会在这个 host tap 上打开 raw socket
- 如果 backend 比 QEMU 更早启动，只要 tap 已经存在，就会自动接管这条普通网络面
- 如果 tap 还没起来，backend 会继续重试，不需要重启 backend

---

## 8. 再起 QEMU

下面只列和 vRDMA/virtio-net 配对直接相关的关键设备行。

### 8.1 host222 VM 关键参数

```bash
-chardev socket,id=chr_vrdma0,path=/tmp/vhost-rdma-host222.sock \
-netdev tap,id=hostnet0,ifname=<tap222>,script=no,downscript=no \
-device pcie-pci-bridge,id=pcibr0,bus=pcie.0,addr=0x6 \
-device virtio-net-pci-non-transitional,netdev=hostnet0,id=rdma_net0,mac=<VM222_NET_MAC>,bus=pcibr0,addr=0x1,multifunction=on \
-device vhost-user-rdma-pci-non-transitional,chardev=chr_vrdma0,paired-netdev=rdma_net0,bus=pcibr0,addr=0x1.1
```

### 8.2 host223 VM 关键参数

```bash
-chardev socket,id=chr_vrdma0,path=/tmp/vhost-rdma-host223.sock \
-netdev tap,id=hostnet0,ifname=<tap223>,script=no,downscript=no \
-device pcie-pci-bridge,id=pcibr0,bus=pcie.0,addr=0x6 \
-device virtio-net-pci-non-transitional,netdev=hostnet0,id=rdma_net0,mac=<VM223_NET_MAC>,bus=pcibr0,addr=0x1,multifunction=on \
-device vhost-user-rdma-pci-non-transitional,chardev=chr_vrdma0,paired-netdev=rdma_net0,bus=pcibr0,addr=0x1.1
```

说明：

- `paired-netdev=rdma_net0` 传的是 QEMU 设备 `id`
- `same slot` 现在仍然可以保留，方便 fallback/debug
- 但主路径已经改成显式配对，不再是纯同槽位推断

如果想最保守 bring-up，也可以先直接用：

```bash
-device vhost-user-rdma-pci-non-transitional,...,paired-net-mac=<VM222_NET_MAC>
```

但长期推荐还是 `paired-netdev=`。

---

## 9. VM 内先做配对检查

### 9.1 看设备和日志

```bash
dmesg | grep -i vrdma
ip -br link
ip -br addr
ibv_devices
ibv_devinfo -d vrdma0 -v
```

理想日志应包含类似：

```text
using config paired netdev 'ethX' mac=...
vrdma idx=... bound to netdev 'ethX' mac=...
```

### 9.2 如果 guest 自动绑定失败

先找专用 virtio-net 的名字，例如 `ens5`：

```bash
ip -br link
```

然后强制指定：

```bash
modprobe -r vrdma
modprobe vrdma vrdma_netdev_name=ens5
```

再看：

```bash
dmesg | grep -i vrdma
ibv_devinfo -d vrdma0 -v
```

---

## 10. 先测 VM 普通 IP 互通

这一步非常重要，因为 `ibv_rc_pingpong` 还依赖一条普通 TCP 连接交换 QP/GID 信息。

例如：

- VM222 专用 `virtio-net` IP：`10.0.0.12`
- VM223 专用 `virtio-net` IP：`10.0.0.13`

先测：

```bash
ping 10.0.0.13
```

对端反向也测：

```bash
ping 10.0.0.12
```

只有这一步通了，再继续 `ibv_rc_pingpong`。

---

## 11. 再跑 ibv_rc_pingpong

### 11.1 先切 rdma-core 环境

当前实际路径：

```bash
export VRDMA_RDMA_ROOT=/mnt/sda5/Code_vhost_user_rdma/rdma-core-virtio-rdma
export LD_LIBRARY_PATH=$VRDMA_RDMA_ROOT/lib
export IBV_DRIVERS=$VRDMA_RDMA_ROOT/lib/libvirtio
export PATH=$VRDMA_RDMA_ROOT/bin:$PATH
```

确认：

```bash
which ibv_rc_pingpong
ldd $(which ibv_rc_pingpong) | grep libibverbs
```

### 11.2 server 端

```bash
pkill -f ibv_rc_pingpong || true
ibv_rc_pingpong -d vrdma0 -g 0 -n 100 -s 64
```

### 11.3 client 端

```bash
ibv_rc_pingpong -d vrdma0 -g 0 -n 100 -s 64 <server_vm_ip>
```

然后再放大：

```bash
ibv_rc_pingpong -d vrdma0 -g 0 -n 100 -s 4096 <server_vm_ip>
ibv_rc_pingpong -d vrdma0 -g 0 -n 10000 -s 4096 <server_vm_ip>
```

注意：

- 不要先用 `nc`、`/dev/tcp` 去探测 `ibv_rc_pingpong` 默认端口
- 它常常只接受一次连接，提前探测会把真正的握手消耗掉

---

## 12. 最常见误判

### 12.1 “backend 一起，host 10.0.0.x ping 不通了，所以 raw 路线错了”

不对。

这通常只是说明：

- 这张 PF 已经被 DPDK PMD 接管
- 宿主机内核原来那条 IP 路不再是当前 datapath 的验证标准

当前单口联调的第一判断标准应该是：

1. `0xa55a` 是否出现
2. `peer discovered` 是否出现
3. VM 专用 `virtio-net` 是否还能互通
4. `ibv_rc_pingpong` 是否能通

### 12.2 “raw 口是不是要多一张宿主机物理口”

不是。

当前目标就是：

- 一张宿主机物理口
- 一个 DPDK userspace datapath
- 两类逻辑业务流共存

---

## 13. 当前编译现状

### 已确认通过

- `dpdk-vhost-rdma` 已编译通过
- `qemu-system-x86_64` 已在 `build-local` 全量编译通过
- guest `vrdma_netdev.o` 对象已编译通过

### 当前还要注意

`vrdma.ko` 的完整 `modules` 打包在当前 kernel tree 上卡在 `modpost`，报的是这棵 kernel tree 自身的符号准备问题，不是这次 `vrdma_netdev` 改动本身的语法错误。

因此今晚联调时：

- 如果你已有可加载的 vRDMA guest 模块，就先用现有流程把 VM 起起来
- 如果要现场重打一版完整 guest module，需要先把当前内核树的 `modpost/Module.symvers` 环境整理到可用状态

---

## 14. 今晚建议的最短路径

直接按下面走：

1. 两边 backend 加 `--fabric-peer-mac` 和 `--paired-net-mac`
2. 两边先看 `tcpdump ether proto 0xa55a`
3. 两边先等 `peer discovered`
4. QEMU 用 `paired-netdev=rdma_net0`
5. VM 内先确认 `vrdma` 绑定到了专用 `virtio-net`
6. 先 ping 对端 VM 专用 IP
7. 再跑 `ibv_rc_pingpong`

只要卡住，就按这条链从前往后退一层，不要一上来就盯宿主机 PF 的内核 IP。
