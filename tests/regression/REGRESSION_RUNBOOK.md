# vRDMA 回归测试 Runbook

本文件记录 2026-12-02 首轮全功能测试的步骤，并把它们固化为可重复的回归流程。
所有命令都可以直接复制执行；默认工作目录：

```bash
cd /root/rdma/mooncake_rdma/rdma/virtio_rdma_wholeproject
```

---

## 1. 目标与范围

| 项 | 内容 |
|---|---|
| 被测对象 | virtio-RDMA：kernel guest driver、QEMU device、rdma-core provider、DPDK vhost backend |
| 功能范围 | 控制面（PD/MR/CQ/QP/AH/SRQ）、数据面（SEND/RECV、WRITE、READ、IMM）、Inline、SRQ、双 VM 跨节点、perftest、模块生命周期、Mooncake 集成、backend 重启恢复 |
| 用例来源 | `test-evidence/test_all/TEST_LIST_TEMPLATE.md`（95 条，L0–L8） |
| 结果判定 | FAIL=0 且 BLOCKED=0 才允许发布 |
| 证据要求 | 每个用例至少一个原始日志/截图/哈希；禁止“推测通过” |

---

## 2. 前置条件

### 2.1 Host

- Linux，KVM 可用（`/dev/kvm`），建议 ≥ 10 GB 内存、≥ 8 核。
- 命令：`sshpass`、`ssh`、`rsync`、`timeout`、`python3`、`sha256sum`、`git`、`xvfb-run`、`xterm`、`convert`、`xwd`。
- 已构建：
  - `${BUILD_ROOT}/dpdk-build/app/dpdk-vhost-rdma-v15`
  - `${BUILD_ROOT}/qemu-build/qemu-system-x86_64`
- VM 镜像与 overlay：
  - `${BUILD_ROOT}/vm/vm-overlay.qcow2`
  - `${BUILD_ROOT}/vm/vm2-overlay.qcow2`
- 9p 共享目录：`${BUILD_ROOT}/vm/ws-share`。

### 2.2 Guest

两个 guest 都必须是：

- `uname -r` 与已构建的 `vrdma.ko` 匹配（当前基线 `6.8.0-151-generic`）。
- 已安装 `/lib/modules/$(uname -r)/updates/vrdma.ko`。
- 已安装 `/usr/local/lib/libibverbs/libvirtio-rdmav65.so`。
- `ibv_devinfo -d vrdma0` 显示 `PORT_ACTIVE`。
- 已安装 perftest（`ib_send_bw`、`ib_write_bw`、`ib_read_bw`、`ib_send_lat`、`ib_write_lat`、`ib_read_lat`、`ibv_rc_pingpong`）。

> 如果 guest 缺模块/provider，先在 VM1 执行 `/ws/build-kmod.sh`、`/ws/build-provider.sh`，
> 再把 VM1 的 `vrdma.ko` 和 `libvirtio-rdmav65.so` 同步到 VM2，保证两边版本一致。报告必须记录
> `srcversion` 与 `.so` sha256。

### 2.3 必须避免的污染

- 运行前不能残留 `qemu-system-x86_64` 或 `dpdk-vhost-rdma` 进程。
- 运行前删除 `/tmp/vhost-rdma-host.sock`、`/tmp/vhost-rdma-host2.sock`。
- 两个 DPDK primary 必须使用不同 `--file-prefix`（`vrdma1` / `vrdma2`）和不同 EAL core。
- 9p 共享在 sshfs 上时，`security_model` 必须是 `none`，否则 guest 无法创建交换文件
  （首轮已备份原始脚本为 `run-vm.sh.orig` / `run-vm2.sh.orig`）。

---

## 3. 拓扑

### 3.1 单 VM loopback

```text
guest VM1
  ibv_* test
    -> virtio-rdma kernel driver
    -> QEMU vhost-user-rdma
    -> backend1 /tmp/vhost-rdma-host.sock (fabric disabled)
```

用于 L0–L4、L6、L7。两个 RC QP 在同一 guest 内互相连接；LID=0 时用 GRH +
自身 GID，路由按 `dest_qp_num`。

### 3.2 双 VM 跨节点

```text
VM1 guest -> QEMU -> backend1 (tcp-listen 0.0.0.0:7471) --TCP--> backend2 -> QEMU -> VM2 guest
```

- backend1：`-l 2-3 --file-prefix=vrdma1 -s /tmp/vhost-rdma-host.sock -f tcp-listen://0.0.0.0:7471`
- backend2：`-l 4-5 --file-prefix=vrdma2 -s /tmp/vhost-rdma-host2.sock -f tcp://127.0.0.1:7471`
- VM1 SSH 2223；VM2 SSH 2224；两个 guest 共享同一个 9p `/ws`，交换目录 `/ws/exchange`。

---

## 4. 一键执行

```bash
cd /root/rdma/mooncake_rdma/rdma/virtio_rdma_wholeproject
bash tests/regression/run.sh --topology dual
```

执行顺序（`run.sh` 固定）：

1. preflight：检查命令、二进制、残留进程。
2. 启动 backend1；dual 时启动 backend2。
3. 启动 VM1；dual 时启动 VM2；等待 SSH。
4. guest 内挂载 `/ws`，创建 `/ws/test-runs/<RUN_ID>`。
5. host → 9p 同步仓库。
6. 采集 host/guest provenance、设备信息、测试前 dmesg。
7. guest 内编译全部 C 测试。
8. L0–L4/L7 loopback（VM1）。
9. L5 跨 VM（VM2 后台 + VM1 前台）。
10. L6 perftest（VM1 loopback）。
11. L7 模块卸载/重载、dmesg、inline smoke。
12. 从 9p 收集 guest 日志。
13. backend 摘要、截图、SHA256SUMS。
14. 生成 `TEST_LIST.md`、`README.md`、`results.json`。
15. `check_evidence.py` 一致性校验。
16. 清理：guest `poweroff` → QEMU → backend。

只跑部分层：

```bash
bash tests/regression/run.sh --topology single --layers L0,L1,L2,L3,L4,L7
bash tests/regression/run.sh --topology dual   --layers L5
```

只打印计划：

```bash
bash tests/regression/run.sh --dry-run
```

默认**不会**覆盖日期根目录的历史报告（例如 `2026-12-02/README.md`）。如果确实要把本次结果
同步为日期级最新报告，显式加 `--publish-latest`。

```bash
bash tests/regression/run.sh --topology dual --publish-latest
```

---

## 5. 手工分步（与 run.sh 等价，便于排障）

### 5.1 清理

```bash
for p in $(pgrep -x qemu-system-x86); do kill -9 "$p"; done
for p in $(pgrep -x dpdk-vhost-rdma);    do kill -9 "$p"; done
rm -f /tmp/vhost-rdma-host.sock /tmp/vhost-rdma-host2.sock
```

> 不要用 `pkill -f qemu-system`：当前 shell 的命令行也包含该字符串，会把自己杀掉。
> 使用 `pgrep -x` 或 `pgrep -f` 后按 PID 杀。

### 5.2 启动 backend

```bash
B=/root/rdma/build-vrdma
$B/dpdk-build/app/dpdk-vhost-rdma-v15 -l 2-3 --main-lcore 2 -n 4 --no-huge -m 1024 \
  --iova-mode=va --file-prefix=vrdma1 --log-level=info -- \
  -s /tmp/vhost-rdma-host.sock --vrdma-mode v15 --fabric-backend tcp \
  -f tcp-listen://0.0.0.0:7471 --fabric-mtu 1500 > /tmp/backend1.log 2>&1 &

$B/dpdk-build/app/dpdk-vhost-rdma-v15 -l 4-5 --main-lcore 4 -n 4 --no-huge -m 512 \
  --iova-mode=va --file-prefix=vrdma2 --log-level=info -- \
  -s /tmp/vhost-rdma-host2.sock --vrdma-mode v15 --fabric-backend tcp \
  -f tcp://127.0.0.1:7471 --fabric-mtu 1500 > /tmp/backend2.log 2>&1 &

grep -m1 "vhost-user rdma started" /tmp/backend1.log /tmp/backend2.log
```

### 5.3 启动 VM

```bash
cd /root/rdma/build-vrdma/vm
nohup ./run-vm.sh  > /tmp/qemu1.log 2>&1 &
nohup ./run-vm2.sh > /tmp/qemu2.log 2>&1 &
```

等待 SSH：

```bash
SSH1="sshpass -p ubuntu ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -p 2223 ubuntu@127.0.0.1"
SSH2="sshpass -p ubuntu ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -p 2224 ubuntu@127.0.0.1"
until $SSH1 true 2>/dev/null; do sleep 5; done
until $SSH2 true 2>/dev/null; do sleep 5; done
```

### 5.4 挂载 /ws 并同步代码

```bash
$SSH1 'sudo mountpoint -q /ws || sudo mount -t 9p -o trans=virtio,version=9p2000.L hostws /ws; sudo mkdir -p /ws/test-runs /ws/exchange; sudo chmod 777 /ws/test-runs /ws/exchange'
$SSH2 'sudo mountpoint -q /ws || sudo mount -t 9p -o trans=virtio,version=9p2000.L hostws /ws; sudo mkdir -p /ws/test-runs /ws/exchange; sudo chmod 777 /ws/test-runs /ws/exchange'

rsync -a --delete \
  --exclude .git/ --exclude .codegraph/ --exclude .comet/ \
  /root/rdma/mooncake_rdma/rdma/virtio_rdma_wholeproject/ \
  /root/rdma/build-vrdma/vm/ws-share/virtio_rdma_wholeproject/
```

### 5.5 构建测试

```bash
RUN_ID=$(date -u +%Y%m%dT%H%M%SZ)
$SSH1 "RUN_ID='$RUN_ID' OUT='/ws/test-runs/$RUN_ID' SLICE='/ws/virtio_rdma_wholeproject' \
  bash /ws/virtio_rdma_wholeproject/tests/regression/guest/build_tests.sh"
```

### 5.6 运行各层

```bash
# L0-L4/L7 loopback
$SSH1 "RUN_ID='$RUN_ID' OUT='/ws/test-runs/$RUN_ID' TEST_TIMEOUT_S=300 \
  bash /ws/virtio_rdma_wholeproject/tests/regression/guest/run_loopback.sh"

# L5 cross-VM
$SSH2 "RUN_ID='$RUN_ID' OUT='/ws/test-runs/$RUN_ID' ROLE=vm2 EXCHANGE=/ws/exchange \
  bash /ws/virtio_rdma_wholeproject/tests/regression/guest/run_cross_vm.sh" &
$SSH1 "RUN_ID='$RUN_ID' OUT='/ws/test-runs/$RUN_ID' ROLE=vm1 EXCHANGE=/ws/exchange \
  bash /ws/virtio_rdma_wholeproject/tests/regression/guest/run_cross_vm.sh"
wait

# L6 perf
$SSH1 "RUN_ID='$RUN_ID' OUT='/ws/test-runs/$RUN_ID' PERF_TIMEOUT_S=240 \
  bash /ws/virtio_rdma_wholeproject/tests/regression/guest/run_perf.sh"

# L7 lifecycle
$SSH1 "RUN_ID='$RUN_ID' OUT='/ws/test-runs/$RUN_ID' \
  bash /ws/virtio_rdma_wholeproject/tests/regression/guest/run_lifecycle.sh"
```

### 5.7 收集并生成报告

```bash
E=/root/rdma/test-evidence/test_all/$(date -u +%F)/runs/$RUN_ID
cp -a /root/rdma/build-vrdma/vm/ws-share/test-runs/$RUN_ID/. "$E/"
python3 tests/regression/report/make_report.py \
  --evidence "$E" \
  --template /root/rdma/test-evidence/test_all/TEST_LIST_TEMPLATE.md \
  --case-map tests/regression/report/case_map.json \
  --readme-template tests/regression/report/templates/README.md.tmpl
python3 tests/regression/report/check_evidence.py --evidence "$E"
```

### 5.8 停止

```bash
$SSH1 'sudo poweroff' || true
$SSH2 'sudo poweroff' || true
sleep 8
for p in $(pgrep -x qemu-system-x86); do kill -9 "$p"; done
for p in $(pgrep -x dpdk-vhost-rdma);    do kill -9 "$p"; done
rm -f /tmp/vhost-rdma-host.sock /tmp/vhost-rdma-host2.sock
```

> 先 `poweroff` 再杀 backend，避免 vhost peer 异常断开的已知崩溃路径（首轮 D5）。

---

## 6. 日志与证据命名（固定，不得改名）

| 文件 | 产生者 | 内容 |
|---|---|---|
| `00-environment.log` | host | 运行时间、主机、内存、核数 |
| `00-qemu-vm1.log` / `00-qemu-vm2.log` | host | QEMU 启动输出 |
| `01-provenance.log` | host | HEAD、git status、源码/测试/二进制哈希 |
| `02-backend-vm1.log` / `02-backend-vm2.log` | host | backend 原始日志 |
| `03-guest-info.log` | host | VM1 内核/模块/设备/`ibv_devinfo -v` |
| `03-guest2-info.log` | host | VM2 同上 |
| `03-guest-dmesg-before.log` | guest | 测试前 dmesg |
| `04-build-vm1.log` / `05-build-vm2.log` | guest | 编译结果 |
| `10-ctl.log` | guest | CTL-01..15 |
| `11-datapath.log` | guest | DP-01..20 |
| `12-inline.run{1,2,3}.log` | guest | INL-01..10 |
| `13-srq.log` / `13b-srq-stress.log` | guest | SRQ-01..05 |
| `14-resource.log` | guest | CTL-13/14、ROB-04 |
| `15-robustness.log` | guest | ROB-05/06/08 |
| `20-cross-vm-vm1.log` / `21-cross-vm-vm2.log` | guest | NET-02..09 |
| `22-srq-net-vm1.log` / `23-srq-net-vm2.log` | guest | NET-06 |
| `30-perf-*.log` | guest | PERF-01..08 |
| `90-module-reload.log` | guest | ROB-01 |
| `90-inline-smoke.log` | guest | 重载后 smoke |
| `90-guest-dmesg-after.log` | guest | ROB-02 |
| `91-backend-summary.txt` | host | 解析错误/崩溃/错误行计数 |
| `screenshot-*.png` | host | 真实 X11 截图 |

每个 guest 测试程序必须在结果行使用：

```text
PASS: <ID> ...
FAIL: <ID> ...
SKIP: <ID> ...
RESULT: <passed>/<total> PASS (<skipped> skipped)
```

旧测试（inline/SRQ）没有 ID 行，由 `case_map.json` 用子串/聚合规则映射，不要求改旧程序。

---

## 7. 报告生成规则

`make_report.py` 的输入：

1. `TEST_LIST_TEMPLATE.md`：ID、目标、脚本、方法（元数据唯一来源）。
2. `case_map.json`：每个 ID 从哪个日志、用什么规则提取。
3. 本次证据目录中的原始日志。

规则类型：

| rule | 行为 |
|---|---|
| `line`（默认） | 搜索 `^(PASS|FAIL|SKIP): <ID>`；FAIL 优先，其次 SKIP，其次 PASS；没有 → `BLOCKED` |
| `all` | 聚合所有匹配 `pattern` 的行；任一 FAIL → FAIL；有 SKIP → SKIP；有 PASS → PASS |
| `contains` / `contains_all` | 文件中出现指定文本 → PASS，否则 FAIL |
| `absent` | 指定文本不出现 → PASS（用于 dmesg 无 Oops） |
| `depends` | 依赖用例不是 PASS → `BLOCKED`，detail 写明依赖 ID |
| `fixed` | 固定 `SKIP`（覆盖缺口），必须写 reason |

`skip_as: FAIL` 用于“测试程序打印 SKIP，但产品握手失败应视为 FAIL”的场景（如 NET-02/NET-06）。
`skip_as: PASS` 仅用于明确允许的跳过，默认不要用。

生成物：

- `TEST_LIST.md`：保留模板的 ID/目标/脚本/方法，只替换结果/证据/通过三列，并重写汇总表。
- `README.md`：固定 8 节（结论、元数据、失败明细、性能、证据索引、复现、一致性、人工分析）。
- `results.json`：机器可读，供 `compare_reports.py` 使用。
- `SHA256SUMS`：证据完整性。

---

## 8. 一致性保证清单

每次运行结束必须满足：

- [ ] `results.json` 的 `total` 等于模板用例数（当前 95）。
- [ ] `TEST_LIST.md` 汇总行与 `results.json` 五项计数完全一致。
- [ ] 每个 FAIL/BLOCKED 都有 `detail`，且 detail 来自日志或依赖关系。
- [ ] 每个用例的 evidence 文件真实存在；缺失由 `check_evidence.py` 报错。
- [ ] 至少 9 张截图，均为有效 PNG。
- [ ] `run-meta.json` 含 run_id、日期、拓扑、层、git HEAD、backend sha256。
- [ ] `SHA256SUMS` 覆盖除自身外的全部文件。
- [ ] 拓扑清理完成，无残留 qemu/backend。

`check_evidence.py` 返回非 0 时，`run.sh` 以错误退出，不允许把报告当作有效结果。

---

## 9. 对比两次运行

```bash
python3 tests/regression/report/compare_reports.py \
  test-evidence/test_all/2026-12-02/runs/OLD/results.json \
  test-evidence/test_all/2026-12-02/runs/NEW/results.json
```

输出：

- 两次的 PASS/FAIL/SKIP/BLOCKED 总数；
- 每个状态变化的 ID（old → new）；
- `regressions` 列表：上次 PASS、这次非 PASS 的用例；有回归时退出码 1，可直接用于 CI。

---

## 10. 新增用例

1. 在 `TEST_LIST_TEMPLATE.md` 增加一行：`| XXX-01 | 目标 | 脚本 | 方法 | ... |`。
2. 在 `case_map.json` 增加规则：
   - 新 C 测试直接打印 `PASS: XXX-01 ...` → 用默认 `line`。
   - 旧/聚合测试用 `contains` / `all`。
3. 在对应的 `tests/*.c` 或 `guest/run_*.sh` 中实现并输出结果行。
4. 更新 `README.md` 的覆盖映射（如有）。
5. 跑 `--dry-run` 和 `make_report.py` 自检；确认 `check_evidence.py` 通过。

## 11. 新增一层

1. 在 `manifest.conf` 增加日志名和超时。
2. 在 `run.sh` 增加 `layer_on Lx` 分支和 guest 脚本调用。
3. 在 `case_map.json` 增加该层用例规则。
4. 在 `TEST_LIST_TEMPLATE.md` 增加 `## Lx` 段和汇总行。
5. 在 `report/templates/README.md.tmpl` 的证据索引中补充日志名。

---

## 12. 已知坑（来自首轮实测）

| 现象 | 原因 | 处理 |
|---|---|---|
| guest `/ws` 为空 | 9p 自动挂载失败 | 手动 `mount -t 9p -o trans=virtio,version=9p2000.L hostws /ws` |
| 跨 VM 交换文件 `EOPNOTSUPP` | 9p `security_model=mapped` 在 sshfs 上无 xattr | 改为 `security_model=none`，交换目录 `chmod 777` |
| 第二个 DPDK primary 启动失败 | 共享 `/var/run/dpdk/rte/config` | 每个 primary 加不同 `--file-prefix` |
| 两个 VM 内存不足 | 2G+2G+backend | VM2/backend2 可降到 1G/512M；先 `drop_caches` |
| loopback `lid=0` 看似无地址 | vRDMA 无 SM | 用 GRH + 自身 GID，路由按 `dest_qp_num`，不是缺陷 |
| `pkill -f qemu-system` 把 shell 杀掉 | 命令行自匹配 | 用 `pgrep -x` + `kill <pid>` |
| backend 在 QEMU 被 SIGKILL 时崩溃 | vhost peer 异常断开 | 先 guest `poweroff`，再关 backend；该缺陷本身要单独记录 |
| perftest `-g 0` 不是 GID index | `-g` 是 multicast | 带宽/延迟工具用 `-x 0`；pingpong 用 `-g 0` |
| 模块卸载慢 | CVQ 超时（约 5 s/条） | 记录为已知 teardown 噪声；无 Oops 即可 |

---

## 13. 首轮基线（2026-12-02）

首轮手工报告保留在 `test-evidence/test_all/2026-12-02/`，结论：

- 95 条：PASS 72 / FAIL 7 / SKIP 10 / BLOCKED 6，发布判定 **FAIL**。
- 关键缺陷：跨 VM `INIT→RTR` 110、0 字节 SEND 卡死 SQ、CQE `qp_num=0`、
  `max_qp/max_cq` 不可达、QEMU 异常关闭时 backend SIGSEGV、非法 `INIT→RTS` 被接受。
- 干净拓扑复现见 `2026-12-02/rerun-clean/`。

后续回归用本 runbook；新结果放在 `2026-12-02/runs/<时间戳>/`，并把最新报告同步到
`2026-12-02/README.md` / `TEST_LIST.md`，与历史手工报告分开保留。
