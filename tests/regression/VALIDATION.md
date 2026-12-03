# Regression harness validation

本文件记录回归框架自身的验证结果，证明“同一份日志 → 同一份结果计数”，
以及 `run.sh` 能从零启动拓扑、执行、收集、生成报告并清理。

## V1：用首轮原始日志重放，结果必须与手工报告一致

- 输入：`test-evidence/test_all/2026-12-02/` 的原始日志（复制到 `/tmp/opencode/vrdma-report-test`）
- 命令：

```bash
python3 tests/regression/report/make_report.py \
  --evidence /tmp/opencode/vrdma-report-test \
  --template /root/rdma/test-evidence/test_all/TEST_LIST_TEMPLATE.md \
  --case-map tests/regression/report/case_map.json \
  --readme-template tests/regression/report/templates/README.md.tmpl
python3 tests/regression/report/check_evidence.py --evidence /tmp/opencode/vrdma-report-test
```

- 结果：

```text
summary: PASS=72 FAIL=7 SKIP=10 BLOCKED=6 -> FAIL
PASS: evidence check (95 cases, 9 screenshots, 39 evidence refs)
```

- 与手工报告 `2026-12-02/README.md` 的 72/7/10/6 完全一致。
- 结论：报告生成器可以从原始日志复现同一结论，不依赖人工抄写。

## V2：真实启动拓扑，跑单 VM / Inline 层

- 命令：

```bash
bash tests/regression/run.sh \
  --topology single --layers L3 \
  --evidence-dir /tmp/opencode/regression-smoke2
```

- 实际执行：

| 步骤 | 结果 |
|---|---|
| backend1 启动 | `vhost-user rdma started` |
| VM1 启动 + SSH | 成功（约 3 分 20 秒，guest 启动含 rdma-ndd 90s 等待） |
| `/ws` 挂载 + 同步 | 成功 |
| 编译 9 个测试 | 全部 `BUILD_OK` |
| Inline 3 轮 | `100/100 PASS` ×3 |
| 报告生成 | 成功 |
| 证据校验 | `PASS: evidence check (95 cases, 4 screenshots, 39 evidence refs)` |
| 拓扑清理 | 成功 |

- 本次只启用 L3，其余层按设计标 `BLOCKED`，所以总判定仍为 FAIL：

```text
summary: PASS=19 FAIL=0 SKIP=10 BLOCKED=66 -> FAIL
RUN_RC=1
```

- 结论：`run.sh` 的启动 → 构建 → 执行 → 收集 → 报告 → 校验 → 清理链路可用；
  部分层运行会显式产生 BLOCKED，不会把未执行的用例伪装成 PASS。

## 验证过程中修复的框架问题

| 问题 | 修复 |
|---|---|
| guest 以 ubuntu 写 9p `/ws/test-runs` 被拒 | guest 脚本统一用 `sudo env ... bash` 运行；输出目录 root 可写 |
| `ibv_devinfo -v` 被 `head -60` 截断，找不到 `PORT_ACTIVE` | 放宽到 `head -140` |
| 报告汇总表被追加到“结论”之后 | 在 `## 汇总` 与 `## 结论` 之间原位重建 |
| 延迟表解析不到（perftest 多一列 99.9%） | 正则允许额外列 |
| `meta` 在用例循环之后才加载 | 提前加载 `run-meta.json` |
| 单 VM 模式下 NET-* 被误判 FAIL | `case_map` 增加 `only_topology: dual`，非 dual 自动 BLOCKED |
| backend 停止时输出 `Killed` 噪声 | backend 放入子 shell 启动；停止先 TERM 再 KILL |

## 复跑建议

- 正式回归必须用默认 `--topology dual` 和全部层，才能得到可发布的 PASS/FAIL。
- 单层/单拓扑运行只用于排障；报告中的 BLOCKED 是预期行为。
- 每次正式回归后，把 `test-evidence/test_all/<date>/runs/<id>/results.json` 与上一次用
  `compare_reports.py` 对比，确认没有“上次 PASS、这次非 PASS”的回归。

## V3：完整双 VM 全层回归（正式入口）

- 命令：

```bash
cd /root/rdma/mooncake_rdma/rdma/virtio_rdma_wholeproject
bash tests/regression/run.sh --topology dual
```

- Run ID：`20261202T053444Z`
- 证据目录：`/root/rdma/test-evidence/test_all/2026-12-02/runs/20261202T053444Z/`
- 实际执行层：L0–L7（L8 按设计未跑）
- 结果：

```text
summary: PASS=72 FAIL=7 SKIP=10 BLOCKED=6 -> FAIL
PASS: evidence check (95 cases, 9 screenshots, 39 evidence refs)
```

- 与首轮手工报告 `2026-12-02/README.md` 的 72/7/10/6 **完全一致**。
- 分层计数也与手工报告一致：

| 层 | PASS | FAIL | SKIP | BLOCKED |
|---|---:|---:|---:|---:|
| L0 | 10 | 0 | 0 | 0 |
| L1 | 13 | 2 | 0 | 0 |
| L2 | 17 | 3 | 0 | 0 |
| L3 | 10 | 0 | 0 | 0 |
| L4 | 5 | 0 | 7 | 0 |
| L5 | 2 | 2 | 0 | 6 |
| L6 | 8 | 0 | 0 | 0 |
| L7 | 7 | 0 | 1 | 0 |
| L8 | 0 | 0 | 2 | 0 |

- 产物：73 个文件（含 `README.md`、`TEST_LIST.md`、`results.json`、`run-meta.json`、
  9 张 PNG 截图、`SHA256SUMS`）。
- 结论：新入口可以替代手工流程；同一份日志、同一套规则、同一模板，每次得到同一组计数。

## V4：修复后最终全量回归（2026-12-03）

- 命令：

```bash
cd /root/rdma/mooncake_rdma/rdma/virtio_rdma_wholeproject
bash tests/regression/run.sh --topology dual --publish-latest
```

- Run ID：`20261203T041913Z`
- 证据目录：`/root/rdma/test-evidence/test_all/2026-12-03/runs/20261203T041913Z/`
- 结果：

```text
summary: PASS=85 FAIL=0 SKIP=10 BLOCKED=0 -> PASS
PASS: evidence check (95 cases, 9 screenshots, 39 evidence refs)
exit code: 0
```

- 与 2026-12-02 基线对比：13 个状态变化，全部为修复（7 个 FAIL→PASS，6 个 BLOCKED→PASS），
  `regressions (PASS -> not PASS): 0`。
- 修复内容见该 run 的 `analysis.md` 和 `fix-evidence/`（D1 跨 VM、D5 SIGKILL 定向证据）。
- 结论：同一入口、同一模板、同一提取规则下，回归从 FAIL 收敛到 PASS，且没有引入回归。

## V5：覆盖补全后最终回归（2026-12-03）

- 命令：

```bash
cd /root/rdma/mooncake_rdma/rdma/virtio_rdma_wholeproject
bash tests/regression/run.sh --topology dual --publish-latest
```

- Run ID：`20261203T141420Z`
- 证据目录：`/root/rdma/test-evidence/test_all/2026-12-03/runs/20261203T141420Z/`
- 结果：

```text
summary: PASS=95 FAIL=0 SKIP=0 BLOCKED=0 -> PASS
PASS: evidence check (95 cases, 9 screenshots, 44 evidence refs)
exit code: 0
```

- 新增覆盖：SRQ-06..12（`vrdma_srq_extended_test`）、ROB-07（`host/run_rob07.sh`）、
  MC-01/02（`guest/run_mooncake.sh`）。
- 关键实测：SRQ extended 7/7、1000 条 SRQ 压力无丢失；Mooncake TE `fails=0`、Store
  `STORE_VERIFY_PASS`；ROB-07 直接恢复 0、VM1 重启恢复 1、inline smoke 100/100。
- 结论：原 10 个 SKIP 全部转为 PASS，最终 95/95 PASS，无 FAIL/BLOCKED/SKIP。
