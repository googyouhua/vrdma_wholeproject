#!/usr/bin/env python3
"""Fill the vRDMA test-list template from raw evidence and produce README.md.

The generator is deterministic: the template owns the case metadata, case_map.json
owns the extraction rule, and the logs own the result. A case with no result line
becomes BLOCKED instead of being silently omitted.
"""
from __future__ import annotations

import argparse
import glob
import json
import os
import re
import sys
from collections import Counter, OrderedDict

LAYER_NAMES = {
    "L0": "L0 环境 / 构建 / 溯源",
    "L1": "L1 Verbs 控制面",
    "L2": "L2 数据面（单 VM loopback）",
    "L3": "L3 Inline（IBV_SEND_INLINE）",
    "L4": "L4 SRQ",
    "L5": "L5 双 VM 跨节点",
    "L6": "L6 Perftest / 性能",
    "L7": "L7 健壮性 / 生命周期",
    "L8": "L8 集成（可选）",
}


def read(path: str) -> str:
    with open(path, "r", encoding="utf-8") as f:
        return f.read()


def write(path: str, text: str) -> None:
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def find_files(evidence: str, patterns) -> list[str]:
    if isinstance(patterns, str):
        patterns = [patterns]
    out: list[str] = []
    for pat in patterns:
        for p in sorted(glob.glob(os.path.join(evidence, pat))):
            if os.path.isfile(p) and p not in out:
                out.append(p)
    return out


def rel(evidence: str, path: str) -> str:
    return os.path.relpath(path, evidence)


def line_status(log: str, case_id: str):
    """Return (status, matched_line) for ^(PASS|FAIL|SKIP): <ID>."""
    rx = re.compile(r"^(PASS|FAIL|SKIP):\s*" + re.escape(case_id) + r"\b")
    found = []
    for path in log:
        try:
            for ln in read(path).splitlines():
                m = rx.match(ln)
                if m:
                    found.append((m.group(1), ln.strip()))
        except OSError:
            pass
    if not found:
        return None, ""
    # FAIL wins, then SKIP, then PASS (most conservative).
    for want in ("FAIL", "SKIP", "PASS"):
        for st, ln in found:
            if st == want:
                return st, ln
    return None, ""


def aggregate_status(files: list[str], pattern: str):
    rx = re.compile(pattern)
    lines = []
    for path in files:
        try:
            for ln in read(path).splitlines():
                if rx.search(ln):
                    lines.append(ln.strip())
        except OSError:
            pass
    if not lines:
        return None, ""
    if any(l.startswith("FAIL:") for l in lines):
        return "FAIL", next(l for l in lines if l.startswith("FAIL:"))
    if any(l.startswith("SKIP:") for l in lines):
        return "SKIP", next(l for l in lines if l.startswith("SKIP:"))
    if any(l.startswith("PASS:") for l in lines):
        return "PASS", next(l for l in lines if l.startswith("PASS:"))
    # Non-PASS/SKIP text matched (e.g. "RESULT: 100/100 PASS"); treat as PASS.
    return "PASS", lines[0]


def contains_any(files: list[str], pattern: str) -> bool:
    return any(re.search(pattern, read(p)) for p in files if os.path.isfile(p))


def contains_all(files: list[str], patterns: list[str]) -> bool:
    if not files:
        return False
    for path in files:
        try:
            blob = read(path)
        except OSError:
            continue
        if all(re.search(pat, blob) for pat in patterns):
            return True
    return False


def evaluate(case_id: str, rule: dict, evidence: str, known: dict, meta: dict | None = None):
    r = rule.get("rule", "line")
    ot = rule.get("only_topology")
    if ot and (meta or {}).get("topology") != ot:
        return "BLOCKED", f"topology={(meta or {}).get('topology','?')} (requires {ot})", []
    sources = find_files(evidence, rule.get("source", []))
    if r == "fixed":
        return rule.get("status", "SKIP"), rule.get("reason", "fixed"), sources
    if r == "depends":
        dep = rule.get("depends_on")
        dep_st = known.get(dep, {}).get("status")
        if dep_st == "PASS":
            return "PASS", f"depends {dep}=PASS", sources
        return "BLOCKED", f"depends {dep}={dep_st or 'missing'}", sources
    if not sources and r not in ("fixed", "depends"):
        return "BLOCKED", "no source log", []

    if r == "line":
        st, ln = line_status(sources, case_id)
        if st is None:
            return "BLOCKED", "no result line", sources
    elif r == "all":
        st, ln = aggregate_status(sources, rule.get("pattern", ""))
        if st is None:
            return "BLOCKED", "no matching line", sources
        if st == "SKIP" and rule.get("skip_as") == "FAIL":
            st = "FAIL"
    elif r == "contains":
        ok = contains_any(sources, rule.get("pattern", ""))
        st, ln = ("PASS" if ok else "FAIL"), (rule.get("pattern", "") if ok else f"missing: {rule.get('pattern')}")
    elif r == "contains_all":
        ok = contains_all(sources, rule.get("patterns", []))
        st, ln = ("PASS" if ok else "FAIL"), ("all patterns present" if ok else "missing one or more patterns")
    elif r == "absent":
        bad = contains_any(sources, rule.get("pattern", ""))
        st, ln = ("FAIL" if bad else "PASS"), ("pattern present" if bad else "pattern absent")
    else:
        return "BLOCKED", f"unknown rule {r}", sources

    if st == "SKIP" and rule.get("skip_as") == "FAIL":
        st = "FAIL"
    if st == "SKIP" and rule.get("skip_as") == "PASS":
        st = "PASS"
    return st, ln, sources


def parse_template(template: str):
    """Return rows as dicts and the original lines."""
    rows = []
    layer = ""
    for line in template.splitlines():
        m = re.match(r"^##\s+(L\d)\b", line)
        if m:
            layer = m.group(1)
        m = re.match(r"^\|\s*((?:ENV|CTL|DP|INL|SRQ|NET|PERF|ROB|MC)-\d+)\s*\|", line)
        if m:
            cells = [c.strip() for c in line.strip().strip("|").split("|")]
            if len(cells) >= 7:
                rows.append({"id": cells[0], "goal": cells[1], "script": cells[2],
                             "method": cells[3], "layer": layer, "raw": line})
    return rows


def parse_guest_info(evidence: str) -> dict:
    info = {}
    p = os.path.join(evidence, "03-guest-info.log")
    if not os.path.exists(p):
        return info
    blob = read(p)
    m = re.search(r"^srcversion:\s*(\S+)", blob, re.M)
    if m: info["srcversion"] = m.group(1)
    m = re.search(r"^Linux \S+ (\S+)", blob, re.M)
    if m: info["kernel"] = m.group(1)
    m = re.search(r"^\s*([0-9a-f]{64})\s+.*libvirtio-rdma", blob, re.M)
    if m: info["provider_sha256"] = m.group(1)
    m = re.search(r"^\s*([0-9a-f]{64})\s+.*vrdma\.ko", blob, re.M)
    if m: info["module_sha256"] = m.group(1)
    return info


def render_test_list(template: str, rows: list[dict], results: dict, meta: dict, evidence: str) -> str:
    by_id = {r["id"]: r for r in results["cases"]}
    out = []
    for line in template.splitlines():
        m = re.match(r"^\|\s*((?:ENV|CTL|DP|INL|SRQ|NET|PERF|ROB|MC)-\d+)\s*\|", line)
        if not m:
            out.append(line)
            continue
        cid = m.group(1)
        row = by_id[cid]
        cells = [c.strip() for c in line.strip().strip("|").split("|")]
        if len(cells) < 7:
            out.append(line)
            continue
        ev = ", ".join(row["evidence"]) if row["evidence"] else "—"
        passed = "是" if row["status"] == "PASS" else ("—" if row["status"] == "SKIP" else "否")
        cells[4] = row["status"]
        cells[5] = ev
        cells[6] = passed
        out.append("| " + " | ".join(cells) + " |")

    text = "\n".join(out) + "\n"

    # Title and baseline table values.
    text = re.sub(r"^# vRDMA 全功能测试列表（模板）", "# vRDMA 全功能测试列表（" + meta.get("run_date", "") + " 实测）", text, count=1, flags=re.M)
    guest = parse_guest_info(evidence)
    repl = {
        "HEAD": meta.get("git_head", ""),
        "Guest kernel": guest.get("kernel", "见 03-guest-info.log"),
        "vrdma 模块 srcversion": guest.get("srcversion", "见 03-guest-info.log"),
        "Provider .so sha256": guest.get("provider_sha256", "见 03-guest-info.log"),
        "Backend binary sha256": meta.get("backend_sha256", ""),
        "VM 拓扑": meta.get("topology", ""),
        "日期（UTC）": meta.get("run_date", ""),
    }
    new_lines = []
    for ln in text.splitlines():
        m = re.match(r"^\|\s*([^|]+?)\s*\|", ln)
        if m and m.group(1).strip() in repl:
            key = m.group(1).strip()
            new_lines.append(f"| {key} | `{repl[key]}` |")
        else:
            new_lines.append(ln)
    text = "\n".join(new_lines) + "\n"

    # Rebuild the summary table in place (between ## 汇总 and ## 结论).
    summary = results["summary"]
    layer_counts = results["layers"]
    table = ["| 层级 | 用例数 | PASS | FAIL | SKIP | BLOCKED |", "|---|---:|---:|---:|---:|---:|"]
    for lk in ["L0", "L1", "L2", "L3", "L4", "L5", "L6", "L7", "L8"]:
        c = layer_counts.get(lk, Counter())
        total = sum(c.values())
        if total == 0:
            continue
        table.append(f"| {lk} | {total} | {c.get('PASS',0)} | {c.get('FAIL',0)} | {c.get('SKIP',0)} | {c.get('BLOCKED',0)} |")
    table.append(f"| **合计** | **{summary['total']}** | **{summary['pass']}** | **{summary['fail']}** | **{summary['skip']}** | **{summary['blocked']}** |")

    lines = text.splitlines()
    out2 = []
    i = 0
    while i < len(lines):
        if lines[i].strip() == "## 汇总":
            out2.append(lines[i])
            out2.append("")
            j = i + 1
            while j < len(lines) and not lines[j].startswith("## 结论"):
                j += 1
            out2.extend(table)
            out2.append("")
            i = j
            continue
        out2.append(lines[i])
        i += 1
    return "\n".join(out2) + "\n"


def parse_perf(evidence: str) -> list[dict]:
    """Extract client BW/latency rows from perftest logs, best effort."""
    rows = []
    for path in sorted(glob.glob(os.path.join(evidence, "30-perf-*.log"))):
        name = os.path.basename(path)
        blob = read(path)
        if "---CLIENT---" not in blob:
            continue
        client = blob.split("---CLIENT---", 1)[1]
        # BW table: size, iterations, peak, average, msgrate
        m = re.search(r"^\s*(\d+)\s+(\d+)\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)\s*$", client, re.M)
        if m:
            rows.append({"test": name, "size": m.group(1), "iters": m.group(2),
                         "bw_peak": m.group(3), "bw_avg": m.group(4), "mpps": m.group(5),
                         "kind": "bw"})
            continue
        # latency table: size, iterations, t_min, t_max, t_typical, t_avg, t_stdev, p99
        lm = re.search(r"^\s*(\d+)\s+(\d+)\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)", client, re.M)
        if lm:
            rows.append({"test": name, "size": lm.group(1), "iters": lm.group(2),
                         "t_min": lm.group(3), "t_typ": lm.group(5), "t_avg": lm.group(6),
                         "p99": lm.group(8), "kind": "lat"})
    return rows


def perf_table(perf: list[dict]) -> str:
    if not perf:
        return "_无（本次未运行 L6 或未解析到数值）_\n"
    out = ["| 测试 | 消息大小 | 迭代 | BW 平均 (Gb/s) | MsgRate (Mpps) | 延迟 t_avg (µs) | p99 (µs) |",
           "|---|---:|---:|---:|---:|---:|---:|"]
    for r in perf:
        if r["kind"] == "bw":
            out.append(f"| {r['test']} | {r['size']} | {r['iters']} | {r['bw_avg']} | {r['mpps']} | — | — |")
        else:
            out.append(f"| {r['test']} | {r['size']} | {r['iters']} | — | — | {r['t_avg']} | {r['p99']} |")
    return "\n".join(out) + "\n"


def render_readme(tmpl: str, meta: dict, results: dict, perf: list[dict], evidence: str) -> str:
    s = results["summary"]
    fail_rows = [c for c in results["cases"] if c["status"] in ("FAIL", "BLOCKED")]
    fail_lines = ["| ID | 层级 | 结果 | 证据 | 说明 |", "|---|---|---|---|---|"]
    if fail_rows:
        for c in fail_rows:
            ev = ", ".join(c["evidence"]) if c["evidence"] else "—"
            fail_lines.append(f"| {c['id']} | {c['layer']} | {c['status']} | {ev} | {c['detail']} |")
    else:
        fail_lines.append("| — | — | — | — | 无 FAIL/BLOCKED |")

    ev_lines = ["| 文件 | 说明 |", "|---|---|"]
    for name, desc in [
        ("README.md", "本报告"),
        ("TEST_LIST.md", "填好的测试列表"),
        ("results.json", "机器可读结果"),
        ("run-meta.json", "运行元数据"),
        ("00-environment.log", "环境/主机信息"),
        ("01-provenance.log", "源码/二进制哈希"),
        ("02-backend-vm1.log", "VM1 backend 原始日志"),
        ("02-backend-vm2.log", "VM2 backend 原始日志"),
        ("03-guest-info.log", "VM1 内核/模块/设备信息"),
        ("10-ctl.log", "L1 控制面"),
        ("11-datapath.log", "L2 数据面"),
        ("12-inline.run1.log", "L3 Inline run1"),
        ("13-srq.log", "L4 SRQ"),
        ("13b-srq-stress.log", "L4 SRQ stress"),
        ("14-resource.log", "L1 资源规模 / L7 循环"),
        ("15-robustness.log", "L7 健壮性"),
        ("20-cross-vm-vm1.log", "L5 跨 VM VM1"),
        ("21-cross-vm-vm2.log", "L5 跨 VM VM2"),
        ("30-perf-send-bw-4096.log", "L6 perftest 示例"),
        ("90-module-reload.log", "L7 模块重载"),
        ("90-guest-dmesg-after.log", "L7 dmesg"),
        ("91-backend-summary.txt", "backend 错误摘要"),
    ]:
        if os.path.exists(os.path.join(evidence, name)):
            ev_lines.append(f"| `{name}` | {desc} |")
    shots = sorted(glob.glob(os.path.join(evidence, "screenshot-*.png")))
    for p in shots:
        ev_lines.append(f"| `{os.path.basename(p)}` | 真实 X11 截图 |")

    analysis = ""
    ap = os.path.join(evidence, "analysis.md")
    if os.path.exists(ap):
        analysis = "\n## 8. 人工分析 / 缺陷说明\n\n" + read(ap) + "\n"

    status_text = "PASS（全部用例通过）" if s["status"] == "PASS" else "FAIL（存在失败或阻塞项）"
    repl = {
        "{{RUN_ID}}": meta.get("run_id", ""),
        "{{RUN_DATE}}": meta.get("run_date", ""),
        "{{STARTED}}": meta.get("started_utc", ""),
        "{{FINISHED}}": meta.get("finished_utc", ""),
        "{{TOPOLOGY}}": meta.get("topology", ""),
        "{{LAYERS}}": meta.get("layers", ""),
        "{{GIT_HEAD}}": meta.get("git_head", ""),
        "{{BACKEND_SHA}}": meta.get("backend_sha256", ""),
        "{{STATUS}}": status_text,
        "{{TOTAL}}": str(s["total"]),
        "{{PASS}}": str(s["pass"]),
        "{{FAIL}}": str(s["fail"]),
        "{{SKIP}}": str(s["skip"]),
        "{{BLOCKED}}": str(s["blocked"]),
        "{{FAIL_TABLE}}": "\n".join(fail_lines),
        "{{PERF_TABLE}}": perf_table(perf),
        "{{EVIDENCE_TABLE}}": "\n".join(ev_lines),
        "{{ANALYSIS}}": analysis,
    }
    text = tmpl
    for k, v in repl.items():
        text = text.replace(k, v)
    return text


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--evidence", required=True)
    ap.add_argument("--template", required=True)
    ap.add_argument("--case-map", required=True)
    ap.add_argument("--readme-template", required=True)
    args = ap.parse_args()

    evidence = os.path.abspath(args.evidence)
    template = read(args.template)
    case_map = json.loads(read(args.case_map))
    rows = parse_template(template)

    meta_path = os.path.join(evidence, "run-meta.json")
    meta = json.loads(read(meta_path)) if os.path.exists(meta_path) else {}

    known: dict = {}
    cases = []
    for row in rows:
        cid = row["id"]
        rule = case_map.get(cid, {"rule": "line", "evidence": []})
        st, detail, sources = evaluate(cid, rule, evidence, known, meta)
        extra = rule.get("evidence", [])
        if isinstance(extra, str):
            extra = [extra]
        ev = []
        for p in extra:
            if p and p not in ev:
                ev.append(p)
        for p in sources:
            r = rel(evidence, p)
            if r not in ev:
                ev.append(r)
        case = {"id": cid, "layer": row["layer"], "goal": row["goal"],
                "status": st, "detail": detail, "evidence": ev,
                "note": rule.get("note", "")}
        cases.append(case)
        known[cid] = case

    counts = Counter(c["status"] for c in cases)
    layers: dict[str, Counter] = OrderedDict()
    for c in cases:
        layers.setdefault(c["layer"], Counter())[c["status"]] += 1

    total = len(cases)
    summary = {"total": total, "pass": counts.get("PASS", 0), "fail": counts.get("FAIL", 0),
               "skip": counts.get("SKIP", 0), "blocked": counts.get("BLOCKED", 0)}
    summary["status"] = "PASS" if summary["fail"] == 0 and summary["blocked"] == 0 else "FAIL"

    results = {"run": meta, "summary": summary,
               "layers": {k: dict(v) for k, v in layers.items()}, "cases": cases}
    write(os.path.join(evidence, "results.json"), json.dumps(results, ensure_ascii=False, indent=2) + "\n")

    test_list = render_test_list(template, rows, results, meta, evidence)
    # Insert a run banner right after the first heading.
    banner = (f"\n> 本次运行：`{meta.get('run_id','')}` / {meta.get('started_utc','')} UTC / "
              f"topology={meta.get('topology','')} / HEAD=`{meta.get('git_head','')}`\n"
              f"> 结论：**{summary['status']}** — PASS {summary['pass']} / FAIL {summary['fail']} / "
              f"SKIP {summary['skip']} / BLOCKED {summary['blocked']}\n")
    lines = test_list.splitlines()
    if lines and lines[0].startswith("#"):
        test_list = lines[0] + "\n" + banner + "\n".join(lines[1:]) + "\n"
    write(os.path.join(evidence, "TEST_LIST.md"), test_list)

    perf = parse_perf(evidence)
    readme_tmpl = read(args.readme_template)
    readme = render_readme(readme_tmpl, meta, results, perf, evidence)
    write(os.path.join(evidence, "README.md"), readme)

    print(f"report: {evidence}/README.md")
    print(f"test list: {evidence}/TEST_LIST.md")
    print(f"summary: PASS={summary['pass']} FAIL={summary['fail']} SKIP={summary['skip']} BLOCKED={summary['blocked']} -> {summary['status']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
