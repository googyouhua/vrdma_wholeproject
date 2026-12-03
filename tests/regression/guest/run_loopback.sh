#!/usr/bin/env bash
# Run L0-L4/L7 loopback tests on VM1.
# Env: RUN_ID, OUT, TEST_TIMEOUT_S (default 300)
set -uo pipefail
RUN_ID="${RUN_ID:?RUN_ID required}"
OUT="${OUT:?OUT required}"
BIN="${OUT}/bin"
TIMEOUT="${TEST_TIMEOUT_S:-300}"
LAYERS="${LAYERS:-L1,L2,L3,L4,L7}"
layer_on() { case ",${LAYERS}," in *",$1,"*) return 0 ;; *) return 1 ;; esac; }
mkdir -p "$OUT"
SUMMARY="${OUT}/loopback-summary.txt"
: > "$SUMMARY"

run_one() { # logname binary args...
    local log="$1"; shift
    local name="$1"; shift
    local rc
    if [ ! -x "${BIN}/${name}" ]; then
        echo "FAIL: ${name} binary missing" > "${OUT}/${log}"
        echo "RESULT: 0/1 PASS (0 skipped)" >> "${OUT}/${log}"
        echo "${name} MISSING rc=127" >> "$SUMMARY"
        return 127
    fi
    timeout "$TIMEOUT" "${BIN}/${name}" "$@" > "${OUT}/${log}" 2>&1
    rc=$?
    echo "${name} rc=${rc} $(grep -E '^RESULT:' "${OUT}/${log}" | tail -1)" >> "$SUMMARY"
    return "$rc"
}

if layer_on L1; then run_one "10-ctl.log" vrdma_control_plane_test -d vrdma0; fi
if layer_on L2; then run_one "11-datapath.log" vrdma_datapath_test -d vrdma0; fi
if layer_on L3; then
    run_one "12-inline.run1.log" vrdma_inline_test -d vrdma0
    run_one "12-inline.run2.log" vrdma_inline_test -d vrdma0
    run_one "12-inline.run3.log" vrdma_inline_test -d vrdma0
fi
if layer_on L4; then
    run_one "13-srq.log" vrdma_srq_test -d vrdma0 -n 4 -w 64
    run_one "13b-srq-stress.log" vrdma_srq_stress_test -d vrdma0 -n 8 -w 256
    run_one "13c-srq-extended.log" vrdma_srq_extended_test -d vrdma0
fi
if layer_on L1 || layer_on L7; then run_one "14-resource.log" vrdma_resource_test -d vrdma0; fi
if layer_on L7; then run_one "15-robustness.log" vrdma_robustness_test -d vrdma0; fi

echo "=== loopback summary ===" | tee -a "$SUMMARY"
grep -E "rc=" "$SUMMARY" | tee -a "$SUMMARY" >/dev/null
# Exit nonzero only if a required binary is missing; individual FAILs are parsed by the report.
if grep -q "MISSING" "$SUMMARY"; then exit 1; fi
exit 0
