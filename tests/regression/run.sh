#!/usr/bin/env bash
# vRDMA regression entrypoint.
# One command: start topology -> build -> run all layers -> collect -> report -> stop.
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=lib/common.sh
source "${SCRIPT_DIR}/lib/common.sh"

TOPO="$DEFAULT_TOPOLOGY"
LAYERS="$DEFAULT_LAYERS"
DRY_RUN=0
KEEP=0
PUBLISH_LATEST=0
CUSTOM_EVIDENCE=""

usage() {
    cat <<'EOF'
Usage: run.sh [options]

  --topology single|dual   single = VM1 loopback only; dual = VM1+VM2 cross-VM (default)
  --layers LIST            comma list: L0,L1,L2,L3,L4,L5,L6,L7,L8 (default all)
  --evidence-dir DIR       override evidence directory
  --dry-run                print the plan without starting VMs
  --keep                   keep VMs/backends running after the run
  --publish-latest         also copy this run's report to <date>/README.md and TEST_LIST.md
  -h, --help               this help
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
    --topology) TOPO="$2"; shift 2 ;;
    --layers) LAYERS="$2"; shift 2 ;;
    --evidence-dir) CUSTOM_EVIDENCE="$2"; shift 2 ;;
    --dry-run) DRY_RUN=1; shift ;;
    --keep) KEEP=1; shift ;;
    --publish-latest) PUBLISH_LATEST=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) err "unknown option: $1"; usage; exit 2 ;;
    esac
done

case "$TOPO" in single|dual) ;; *) die "bad --topology: $TOPO" ;; esac

RUN_DATE="$(date -u +%Y-%m-%d)"
RUN_ID="$(date -u +%Y%m%dT%H%M%SZ)"
if [ -n "$CUSTOM_EVIDENCE" ]; then
    EVIDENCE_DIR="$CUSTOM_EVIDENCE"
else
    EVIDENCE_DIR="${EVIDENCE_ROOT}/${RUN_DATE}/runs/${RUN_ID}"
fi
export RUN_ID RUN_DATE EVIDENCE_DIR

layer_on() { case ",${LAYERS}," in *",$1,"*) return 0 ;; *) return 1 ;; esac; }

plan() {
    cat <<EOF
vRDMA regression plan
  date/run     : ${RUN_DATE} / ${RUN_ID}
  topology     : ${TOPO}
  layers       : ${LAYERS}
  evidence     : ${EVIDENCE_DIR}
  repo         : ${REPO_ROOT}
  backend      : ${BACKEND_BIN}
  VMs          : VM1 :${VM1_SSH_PORT}  VM2 :${VM2_SSH_PORT}
  steps        : preflight -> backend(s) -> boot VM(s) -> sync -> provenance
                 -> build tests -> loopback -> cross-VM -> perf -> lifecycle
                 -> collect -> screenshots -> report -> check -> stop
EOF
}

if [ "$DRY_RUN" = 1 ]; then plan; exit 0; fi

mkdir -p "$EVIDENCE_DIR" || die "cannot create $EVIDENCE_DIR"
: > "${EVIDENCE_DIR}/console.log"
info "evidence: $EVIDENCE_DIR"
plan | tee -a "${EVIDENCE_DIR}/console.log"

cleanup() {
    if [ "$KEEP" = 1 ]; then
        warn "--keep set; leaving topology running"
        return 0
    fi
    stop_all || true
}
trap cleanup EXIT INT TERM

# ---------- preflight ----------
require_cmd sshpass ssh rsync timeout python3 sha256sum git
[ -x "$BACKEND_BIN" ] || die "backend binary missing: $BACKEND_BIN"
[ -x "$QEMU_BIN" ] || die "qemu binary missing: $QEMU_BIN"
[ -x "${VM_DIR}/run-vm.sh" ] || die "run-vm.sh missing"
[ -x "${VM_DIR}/run-vm2.sh" ] || die "run-vm2.sh missing"
[ -d "$REPO_ROOT/tests" ] || die "tests dir missing"

# Refuse to run while another topology is alive, to keep evidence unambiguous.
if pgrep -x qemu-system-x86 >/dev/null 2>&1 || pgrep -x dpdk-vhost-rdma >/dev/null 2>&1; then
    die "stale qemu/dpdk processes present; run: bash tests/regression/lib/common.sh cleanup (or stop them manually)"
fi

{
    echo "run_id=$RUN_ID"
    echo "run_date=$RUN_DATE"
    echo "topology=$TOPO"
    echo "layers=$LAYERS"
    echo "repo=$REPO_ROOT"
    echo "started_utc=$RUN_STARTED_UTC"
    echo "host=$(uname -a)"
    echo "mem=$(free -m | tr '\n' ' ')"
    echo "nproc=$(nproc)"
} > "${EVIDENCE_DIR}/${LOG_ENV}"

collect_provenance

# ---------- topology ----------
info "starting topology ($TOPO)"
start_backend1 || die "backend1"
if [ "$TOPO" = dual ]; then start_backend2 || die "backend2"; fi

# Populate the 9p share before the guests boot, so /ws is never empty on a cold start.
sync_code_to_ws

start_vm1 || die "VM1"
if [ "$TOPO" = dual ]; then start_vm2 || die "VM2"; fi

guest_mount_ws "$VM1_SSH_PORT" || die "VM1 /ws mount"
if [ "$TOPO" = dual ]; then guest_mount_ws "$VM2_SSH_PORT" || die "VM2 /ws mount"; fi

collect_guest_info "$VM1_SSH_PORT" "${EVIDENCE_DIR}/${LOG_GUEST_INFO}"
ssh1 'sudo dmesg 2>/dev/null | tail -200' > "${EVIDENCE_DIR}/${LOG_DMESG_BEFORE}" 2>&1 || true
if [ "$TOPO" = dual ]; then
    collect_guest_info "$VM2_SSH_PORT" "${EVIDENCE_DIR}/03-guest2-info.log"
    ssh2 'sudo dmesg 2>/dev/null | tail -200' > "${EVIDENCE_DIR}/03-guest2-dmesg-before.log" 2>&1 || true
fi

# guest output dir (shared via 9p)
ssh1 "sudo mkdir -p /ws/test-runs/${RUN_ID}/bin && sudo chmod -R 777 /ws/test-runs/${RUN_ID}" || die "VM1 out dir"
if [ "$TOPO" = dual ]; then ssh2 "sudo mkdir -p /ws/test-runs/${RUN_ID}/bin && sudo chmod -R 777 /ws/test-runs/${RUN_ID}" || true; fi

# ---------- build ----------
info "building tests in VM1"
ssh1 "sudo env RUN_ID='${RUN_ID}' OUT='/ws/test-runs/${RUN_ID}' SLICE='${WS_SLICE}' bash '${WS_SLICE}/tests/regression/guest/build_tests.sh'" \
    > "${EVIDENCE_DIR}/04-build-vm1.log" 2>&1 || warn "VM1 build reported failures"
if [ "$TOPO" = dual ]; then
    info "building tests in VM2"
    ssh2 "sudo env RUN_ID='${RUN_ID}' OUT='/ws/test-runs/${RUN_ID}' SLICE='${WS_SLICE}' bash '${WS_SLICE}/tests/regression/guest/build_tests.sh'" \
        > "${EVIDENCE_DIR}/05-build-vm2.log" 2>&1 || warn "VM2 build reported failures"
fi

# ---------- L0-L4/L7 loopback ----------
if layer_on L1 || layer_on L2 || layer_on L3 || layer_on L4 || layer_on L7; then
    info "running loopback suite on VM1"
    ssh1 "sudo env RUN_ID='${RUN_ID}' OUT='/ws/test-runs/${RUN_ID}' TEST_TIMEOUT_S='${TEST_TIMEOUT_S}' LAYERS='${LAYERS}' bash '${WS_SLICE}/tests/regression/guest/run_loopback.sh'" \
        > "${EVIDENCE_DIR}/10-loopback-console.log" 2>&1 || warn "loopback suite reported failures"
else
    info "loopback layers disabled"
fi

# ---------- L5 cross-VM ----------
if [ "$TOPO" = dual ] && layer_on L5; then
    info "running cross-VM suite"
    ssh1 'sudo rm -f /ws/exchange/vm1.info /ws/exchange/vm2.info /ws/exchange/vm1.ready /ws/exchange/vm2.ready /ws/exchange/vm1.done /ws/exchange/vm2.done' || true
    ssh2 "sudo env RUN_ID='${RUN_ID}' OUT='/ws/test-runs/${RUN_ID}' ROLE='vm2' EXCHANGE='/ws/exchange' CROSS_VM_TIMEOUT_S='${CROSS_VM_TIMEOUT_S}' bash '${WS_SLICE}/tests/regression/guest/run_cross_vm.sh'" \
        > "${EVIDENCE_DIR}/20-cross-vm-console-vm2.log" 2>&1 &
    vm2_job=$!
    ssh1 "sudo env RUN_ID='${RUN_ID}' OUT='/ws/test-runs/${RUN_ID}' ROLE='vm1' EXCHANGE='/ws/exchange' CROSS_VM_TIMEOUT_S='${CROSS_VM_TIMEOUT_S}' bash '${WS_SLICE}/tests/regression/guest/run_cross_vm.sh'" \
        > "${EVIDENCE_DIR}/20-cross-vm-console-vm1.log" 2>&1 || warn "cross-VM VM1 reported failures"
    wait "$vm2_job" || warn "cross-VM VM2 reported failures"
else
    info "cross-VM layer disabled or topology=single"
fi

# ---------- L6 perf ----------
if layer_on L6; then
    info "running perftest on VM1"
    ssh1 "sudo env RUN_ID='${RUN_ID}' OUT='/ws/test-runs/${RUN_ID}' PERF_TIMEOUT_S='${PERF_TIMEOUT_S}' bash '${WS_SLICE}/tests/regression/guest/run_perf.sh'" \
        > "${EVIDENCE_DIR}/30-perf-console.log" 2>&1 || warn "perftest reported failures"
else
    info "perf layer disabled"
fi

# ---------- L8 mooncake ----------
if layer_on L8; then
    info "running mooncake integration on VM1"
    ssh1 "sudo env RUN_ID='${RUN_ID}' OUT='/ws/test-runs/${RUN_ID}' SLICE='${WS_SLICE}' bash '${WS_SLICE}/tests/regression/guest/run_mooncake.sh'" \
        > "${EVIDENCE_DIR}/40-mooncake-console.log" 2>&1 || warn "mooncake reported failures"
else
    info "mooncake layer disabled"
fi

# ---------- L7 lifecycle ----------
if layer_on L7; then
    info "running module lifecycle on VM1"
    ssh1 "sudo env RUN_ID='${RUN_ID}' OUT='/ws/test-runs/${RUN_ID}' bash '${WS_SLICE}/tests/regression/guest/run_lifecycle.sh'" \
        > "${EVIDENCE_DIR}/90-lifecycle-console.log" 2>&1 || warn "lifecycle reported failures"
    info "running backend restart/recovery (ROB-07) on host"
    bash "${REGRESSION_DIR}/host/run_rob07.sh" \
        > "${EVIDENCE_DIR}/92-rob07-console.log" 2>&1 || warn "ROB-07 reported failures"
fi

# ---------- collect ----------
info "collecting guest logs"
copy_ws_run_dir
backend_summary
screenshots
sha256sums

cat > "${EVIDENCE_DIR}/run-meta.json" <<EOF
{
  "run_id": "${RUN_ID}",
  "run_date": "${RUN_DATE}",
  "started_utc": "${RUN_STARTED_UTC}",
  "finished_utc": "$(date -u +%Y-%m-%dT%H:%M:%SZ)",
  "topology": "${TOPO}",
  "layers": "${LAYERS}",
  "repo": "${REPO_ROOT}",
  "git_head": "$(cd "$REPO_ROOT" && git rev-parse HEAD 2>/dev/null || true)",
  "backend_sha256": "$(sha256sum "$BACKEND_BIN" | awk '{print $1}')",
  "evidence_dir": "${EVIDENCE_DIR}"
}
EOF

# ---------- report ----------
info "generating report"
python3 "${REGRESSION_DIR}/report/make_report.py" \
    --evidence "$EVIDENCE_DIR" \
    --template "${EVIDENCE_ROOT}/TEST_LIST_TEMPLATE.md" \
    --case-map "${REGRESSION_DIR}/report/case_map.json" \
    --readme-template "${REGRESSION_DIR}/report/templates/README.md.tmpl" \
    || die "report generation failed"

python3 "${REGRESSION_DIR}/report/check_evidence.py" --evidence "$EVIDENCE_DIR" \
    || die "evidence check failed"

# Publish latest day-level report only when explicitly requested, so a historical
# hand-written baseline in <date>/README.md is never overwritten by accident.
if [ "$PUBLISH_LATEST" = 1 ] && [[ "$EVIDENCE_DIR" == "${EVIDENCE_ROOT}/"*"/runs/"* ]]; then
    day_dir="$(dirname "$(dirname "$EVIDENCE_DIR")")"
    cp -f "${EVIDENCE_DIR}/README.md" "${day_dir}/README.md"
    cp -f "${EVIDENCE_DIR}/TEST_LIST.md" "${day_dir}/TEST_LIST.md"
    info "published latest day report to ${day_dir}"
fi

status="$(python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); print(d["summary"]["status"])' "${EVIDENCE_DIR}/results.json")"
info "verdict: ${status}"
if [ "$status" = "PASS" ]; then
    ok "all cases passed"
    exit 0
fi
warn "regression found failures; see ${EVIDENCE_DIR}/README.md"
exit 1
