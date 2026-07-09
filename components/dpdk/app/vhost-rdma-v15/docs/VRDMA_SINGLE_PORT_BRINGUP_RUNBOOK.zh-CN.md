# vRDMA 单口联调 Runbook

本文记录单口联调时最常用的启动顺序和检查点。

## 1. 先准备环境变量

```bash
export DPDK_TREE=/path/to/dpdk
export QEMU_TREE=/path/to/qemu-8.2.0
export RDMA_CORE_TREE=/path/to/rdma-core
```

## 2. 先起 backend

```bash
taskset -c 2,3 "${DPDK_TREE}/build/app/dpdk-vhost-rdma" \
  -l 2-3 --main-lcore 2 -n 4 --log-level=info -- \
  -s /tmp/vhost-rdma-host.sock \
  --vrdma-mode v15 \
  --fabric-backend tcp \
  --fabric-mtu 1500
```

如果要验证 DPDK raw fabric，再显式切到 v2：

```bash
--vrdma-mode v2 --fabric-backend dpdk
```

## 3. 再起 QEMU

```bash
"${QEMU_TREE}/build-local/qemu-system-x86_64" \
  ... \
  -chardev socket,id=vrdma0,path=/tmp/vhost-rdma-host.sock \
  ...
```

## 4. 最后做 verbs smoke

```bash
"${RDMA_CORE_TREE}/bin/ibv_rc_pingpong" -d vrdma0 -g 0 -n 1 -s 4096
```

## 5. 观察点

- backend 是否进入预期的 v15 或 v2 路径。
- QEMU / guest 侧设备是否完成配对。
- 单向和双向带宽是否保持稳定。

## 6. 约束

- 只使用环境变量和相对路径。
- 不再记录本机绝对路径、主机名或旧版实验目录。
