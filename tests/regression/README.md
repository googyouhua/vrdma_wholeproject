# vRDMA 回归测试框架

本目录把 2026-12-02 的手工测试过程固化为可重复执行的回归流程。目标：

1. **执行一致**：同一入口、同一拓扑、同一日志命名、同一清理顺序。
2. **报告一致**：测试列表模板固定，结果由日志自动解析，缺失证据自动标 `BLOCKED`。
3. **可追溯**：每次运行记录 git HEAD、源码/二进制哈希、guest 版本、命令与退出码。
4. **可比较**：`results.json` 可在两次运行间 diff，直接看出新增失败/修复。

## 快速开始

```bash
cd /root/rdma/mooncake_rdma/rdma/virtio_rdma_wholeproject
bash tests/regression/run.sh
```

默认行为：

- 拓扑：双 VM（VM1 + VM2，TCP fabric 7471）
- 层：L0–L8（含 Mooncake MC-01/02、backend 重启 ROB-07）
- 证据目录：`test-evidence/test_all/<YYYY-MM-DD>/runs/<UTC 时间戳>/`
- 日级最新报告（仅 `--publish-latest`）：`test-evidence/test_all/<YYYY-MM-DD>/README.md`、`TEST_LIST.md`
- 退出码：0 = 全部 PASS；1 = 存在 FAIL/BLOCKED；2 = 环境/脚本错误

常用参数：

```bash
bash tests/regression/run.sh --topology single        # 只跑 VM1 loopback
bash tests/regression/run.sh --layers L0,L1,L2,L3     # 只跑指定层
bash tests/regression/run.sh --evidence-dir /path     # 指定证据目录
bash tests/regression/run.sh --dry-run                # 只打印步骤，不启动 VM
bash tests/regression/run.sh --keep                   # 结束后保留 VM/backend
bash tests/regression/run.sh --publish-latest         # 额外覆盖 <date>/README.md 与 TEST_LIST.md
```

## 目录

| 路径 | 作用 |
|---|---|
| `run.sh` | 唯一入口：启动拓扑 → 构建 → 执行 → 收集 → 生成报告 |
| `REGRESSION_RUNBOOK.md` | 逐步操作手册、前置条件、故障处理 |
| `manifest.conf` | 路径、端口、超时、日志名、层开关 |
| `lib/common.sh` | 日志、重试、SSH、进程清理等公共函数 |
| `guest/build_tests.sh` | guest 内编译全部测试 |
| `guest/run_loopback.sh` | L0–L4、L7 loopback 测试 |
| `guest/run_cross_vm.sh` | L5 双 VM 测试（按 role 运行） |
| `guest/run_perf.sh` | L6 perftest |
| `guest/run_lifecycle.sh` | 模块卸载/重载、dmesg |
| `report/case_map.json` | 用例 ID → 日志/提取规则/证据 |
| `report/make_report.py` | 填充 `TEST_LIST.md`、生成 `README.md`、`results.json` |
| `report/check_evidence.py` | 校验报告引用的证据文件存在、截图有效、计数一致 |
| `report/compare_reports.py` | 对比两次 `results.json` |
| `report/templates/` | 报告模板（固定章节） |

## 证据目录约定

```
test-evidence/test_all/<YYYY-MM-DD>/
├── README.md                  # 该日最新一次运行的报告
├── TEST_LIST.md               # 该日最新一次运行的用例表
├── runs/
│   └── <YYYYMMDDTHHMMSSZ>/
│       ├── README.md
│       ├── TEST_LIST.md
│       ├── results.json
│       ├── run-meta.json
│       ├── console.log
│       ├── 00-environment.log
│       ├── 01-provenance.log
│       ├── 02-backend-vm1.log
│       ├── 02-backend-vm2.log
│       ├── 03-guest-info.log
│       ├── 10-ctl.log
│       ├── 11-datapath.log
│       ├── 12-inline.run1.log ...
│       ├── 20-cross-vm-vm1.log ...
│       ├── 30-perf-*.log
│       ├── 90-module-reload.log
│       ├── 90-guest-dmesg-after.log
│       ├── 91-backend-summary.txt
│       ├── screenshot-*.png
│       └── SHA256SUMS
```

> 历史目录 `test-evidence/test_all/2026-12-02/` 是手工首轮报告，保留不动。新框架从下一次运行开始使用
> `runs/<时间戳>/`，同时把最新结果同步到日级 `README.md` / `TEST_LIST.md`。

## 结果判定

- 每个用例只允许 `PASS / FAIL / SKIP / BLOCKED`。
- `case_map.json` 定义提取规则；日志里没有结果行的用例自动 `BLOCKED`，并写明“无结果行”。
- 依赖用例失败时，依赖它的用例自动 `BLOCKED`（例如 NET-02 失败 → NET-03..09）。
- `check_evidence.py` 不通过则本次运行整体失败，不允许提交报告。

## 模型/角色分工（沿用首轮约定）

- 测试用例/测试程序开发：Muse 1.3 子代理。
- 执行框架、环境、报告生成：DeepSeek V4.1 Flash 子代理。
- 调度与最终验收：主会话。
