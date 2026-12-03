#!/usr/bin/env python3
"""Diff two vRDMA results.json files for regression triage."""
from __future__ import annotations

import argparse
import json
import sys


def load(path: str) -> dict:
    with open(path, "r", encoding="utf-8") as f:
        return json.load(f)


def main() -> int:
    ap = argparse.ArgumentParser(description="compare two vRDMA results.json files")
    ap.add_argument("old")
    ap.add_argument("new")
    args = ap.parse_args()

    old, new = load(args.old), load(args.new)
    o = {c["id"]: c for c in old["cases"]}
    n = {c["id"]: c for c in new["cases"]}

    def table(a: dict, b: dict, title: str):
        rows = []
        for cid in sorted(set(a) | set(b)):
            sa = a.get(cid, {}).get("status", "MISSING")
            sb = b.get(cid, {}).get("status", "MISSING")
            if sa != sb:
                rows.append((cid, sa, sb, b.get(cid, {}).get("detail", "")))
        print(f"\n## {title} ({len(rows)})")
        if not rows:
            print("(none)")
            return
        print("| ID | old | new | detail |")
        print("|---|---|---|---|")
        for cid, sa, sb, d in rows:
            print(f"| {cid} | {sa} | {sb} | {d} |")

    os_, ns = old["summary"], new["summary"]
    print(f"old: {os_['status']} PASS={os_['pass']} FAIL={os_['fail']} SKIP={os_['skip']} BLOCKED={os_['blocked']}")
    print(f"new: {ns['status']} PASS={ns['pass']} FAIL={ns['fail']} SKIP={ns['skip']} BLOCKED={ns['blocked']}")
    table(o, n, "status changes")

    regressions = [cid for cid in sorted(set(o) & set(n))
                   if o[cid]["status"] == "PASS" and n[cid]["status"] != "PASS"]
    print(f"\nregressions (PASS -> not PASS): {len(regressions)}")
    for cid in regressions:
        print(f"  - {cid}: {n[cid]['status']} ({n[cid].get('detail','')})")
    return 1 if regressions else 0


if __name__ == "__main__":
    sys.exit(main())
