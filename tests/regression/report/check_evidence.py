#!/usr/bin/env python3
"""Validate that a generated report is internally consistent and evidence-backed."""
from __future__ import annotations

import argparse
import json
import os
import re
import sys

REQUIRED = ["README.md", "TEST_LIST.md", "results.json", "run-meta.json"]


def read(path: str) -> str:
    with open(path, "r", encoding="utf-8") as f:
        return f.read()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--evidence", required=True)
    args = ap.parse_args()
    ev = os.path.abspath(args.evidence)
    errors: list[str] = []

    for name in REQUIRED:
        if not os.path.isfile(os.path.join(ev, name)):
            errors.append(f"missing required file: {name}")

    if errors:
        for e in errors:
            print(f"FAIL: {e}")
        return 1

    results = json.loads(read(os.path.join(ev, "results.json")))
    cases = results["cases"]
    summary = results["summary"]

    # 1) every evidence file must exist for executed cases.
    # BLOCKED means the dependency/log was never produced, so its evidence is allowed to be absent.
    # SKIP (fixed coverage gap) may reference a log that a partial run did not produce.
    for c in cases:
        if c["status"] in ("BLOCKED", "SKIP"):
            continue
        for f in c.get("evidence", []):
            if f in ("", "—"):
                continue
            if not os.path.isfile(os.path.join(ev, f)):
                errors.append(f"{c['id']}: evidence missing: {f}")

    # 2) screenshots must be real PNG
    shots = [f for f in os.listdir(ev) if f.startswith("screenshot-") and f.endswith(".png")]
    if not shots:
        errors.append("no screenshot-*.png found")
    for s in shots:
        p = os.path.join(ev, s)
        with open(p, "rb") as f:
            if f.read(8) != b"\x89PNG\r\n\x1a\n":
                errors.append(f"{s}: not a PNG")
        if os.path.getsize(p) < 1000:
            errors.append(f"{s}: suspiciously small")

    # 3) counts must match the filled test list summary
    tl = read(os.path.join(ev, "TEST_LIST.md"))
    m = re.search(r"\|\s*\*\*合计\*\*\s*\|\s*\*\*(\d+)\*\*\s*\|\s*\*\*(\d+)\*\*\s*\|\s*\*\*(\d+)\*\*\s*\|\s*\*\*(\d+)\*\*\s*\|\s*\*\*(\d+)\*\*", tl)
    if not m:
        errors.append("TEST_LIST.md: summary total row not found")
    else:
        got = tuple(int(x) for x in m.groups())
        want = (summary["total"], summary["pass"], summary["fail"], summary["skip"], summary["blocked"])
        if got != want:
            errors.append(f"summary mismatch: TEST_LIST={got} results={want}")

    # 4) every case in results must appear in TEST_LIST
    for c in cases:
        if not re.search(r"^\|\s*" + re.escape(c["id"]) + r"\s*\|", tl, re.M):
            errors.append(f"{c['id']}: missing from TEST_LIST.md")

    # 5) BLOCKED/FAIL must have a detail
    for c in cases:
        if c["status"] in ("FAIL", "BLOCKED") and not c.get("detail"):
            errors.append(f"{c['id']}: {c['status']} without detail")

    if errors:
        for e in errors:
            print(f"FAIL: {e}")
        print(f"evidence check: {len(errors)} error(s)")
        return 1
    print(f"PASS: evidence check ({len(cases)} cases, {len(shots)} screenshots, {len(set(f for c in cases for f in c['evidence']))} evidence refs)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
