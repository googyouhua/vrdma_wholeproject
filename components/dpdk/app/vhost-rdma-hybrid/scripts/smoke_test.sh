#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

echo "== hybrid fabric POC: build =="
make clean all

echo ""
echo "== unit tests =="
make test

echo ""
echo "== smoke (default thresholds, middle=reject) =="
./smoke_hybrid

echo ""
echo "== smoke (middle=tcp, custom sizes) =="
VRDMA_HYBRID_MIDDLE_POLICY=tcp \
  ./smoke_hybrid --sizes 64,4096,8192,65536,262144

echo ""
echo "OK: hybrid fabric POC smoke passed"
