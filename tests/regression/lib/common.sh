#!/usr/bin/env bash
# Shared helpers for the vRDMA regression runner.
# This file is sourced, not executed.

set -o pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REGRESSION_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
# shellcheck source=../manifest.conf
source "${REGRESSION_DIR}/manifest.conf"

C_RESET=$'\033[0m'; C_RED=$'\033[31m'; C_GRN=$'\033[32m'; C_YEL=$'\033[33m'; C_BLU=$'\033[34m'
RUN_STARTED_UTC="$(date -u +%Y-%m-%dT%H:%M:%SZ)"

log()  { printf '%s [%s] %s\n' "$(date -u +%H:%M:%S)" "${RUN_ID:-init}" "$*"; }
info() { log "INFO  $*"; }
warn() { log "${C_YEL}WARN${C_RESET}  $*"; }
err()  { log "${C_RED}ERROR${C_RESET} $*" >&2; }
ok()   { log "${C_GRN}OK${C_RESET}    $*"; }
die()  { err "$*"; exit 2; }

require_cmd() {
    local c
    for c in "$@"; do
        command -v "$c" >/dev/null 2>&1 || die "missing command: $c"
    done
}

# Append a command and its result to the run console log.
run_cmd() {
    local desc="$1"; shift
    info "RUN: $desc :: $*"
    printf '\n### %s\n$ %s\n' "$desc" "$*" >> "${EVIDENCE_DIR}/console.log"
    if "$@" >> "${EVIDENCE_DIR}/console.log" 2>&1; then
        printf '### EXIT=0\n' >> "${EVIDENCE_DIR}/console.log"
        return 0
    else
        local rc=$?
        printf '### EXIT=%d\n' "$rc" >> "${EVIDENCE_DIR}/console.log"
        warn "command failed (rc=${rc}): $desc"
        return "$rc"
    fi
}

SSH_OPTS=(
    -o StrictHostKeyChecking=no
    -o UserKnownHostsFile=/dev/null
    -o ConnectTimeout=5
    -o ServerAliveInterval=15
    -o ServerAliveCountMax=4
    -o LogLevel=ERROR
)

ssh1() { sshpass -p "$SSH_PASS" ssh "${SSH_OPTS[@]}" -p "$VM1_SSH_PORT" "$SSH_USER@127.0.0.1" "$@"; }
ssh2() { sshpass -p "$SSH_PASS" ssh "${SSH_OPTS[@]}" -p "$VM2_SSH_PORT" "$SSH_USER@127.0.0.1" "$@"; }

ssh_alive() { # port
    local port="$1"
    sshpass -p "$SSH_PASS" ssh "${SSH_OPTS[@]}" -p "$port" "$SSH_USER@127.0.0.1" 'true' >/dev/null 2>&1
}

wait_ssh() { # port label timeout_s
    local port="$1" label="$2" timeout="${3:-$VM_BOOT_TIMEOUT_S}" i
    for ((i = 1; i <= timeout; i += 5)); do
        if ssh_alive "$port"; then ok "${label} SSH ready on ${port}"; return 0; fi
        sleep 5
    done
    err "${label} SSH not ready on ${port} after ${timeout}s"
    return 1
}

guest_mount_ws() { # port
    local port="$1" fn
    if [ "$port" = "$VM1_SSH_PORT" ]; then fn=ssh1; else fn=ssh2; fi
    $fn 'if ! mountpoint -q /ws; then sudo mkdir -p /ws && sudo mount -t 9p -o trans=virtio,version=9p2000.L hostws /ws; fi; ls /ws >/dev/null' \
        || return 1
    $fn 'sudo mkdir -p /ws/test-runs /ws/exchange; sudo chmod 777 /ws/test-runs /ws/exchange'
    $fn 'ls /ws/virtio_rdma_wholeproject >/dev/null 2>&1' || { err "guest ${port}: /ws not mounted or share empty"; return 1; }
}

pgrep_pids() { pgrep -x "$1" 2>/dev/null || true; }

kill_pids() { # signal pid...
    local sig="$1"; shift
    local p
    for p in "$@"; do
        [ -n "$p" ] || continue
        kill "-${sig}" "$p" 2>/dev/null || true
    done
}

stop_all() {
    info "stopping topology"
    # Ask guests to power off first; this is the clean path (avoids vhost peer-abort crash).
    if ssh_alive "$VM2_SSH_PORT"; then ssh2 'sudo poweroff' >/dev/null 2>&1 || true; fi
    if ssh_alive "$VM1_SSH_PORT"; then ssh1 'sudo poweroff' >/dev/null 2>&1 || true; fi
    sleep 8

    local pids=()
    mapfile -t pids < <(pgrep_pids qemu-system-x86)
    if [ "${#pids[@]}" -gt 0 ]; then kill_pids TERM "${pids[@]}"; sleep 2; fi
    mapfile -t pids < <(pgrep_pids qemu-system-x86)
    if [ "${#pids[@]}" -gt 0 ]; then kill_pids KILL "${pids[@]}"; fi

    mapfile -t pids < <(pgrep_pids dpdk-vhost-rdma)
    if [ "${#pids[@]}" -gt 0 ]; then kill_pids TERM "${pids[@]}"; sleep 2; fi
    mapfile -t pids < <(pgrep_pids dpdk-vhost-rdma)
    if [ "${#pids[@]}" -gt 0 ]; then kill_pids KILL "${pids[@]}"; fi
    rm -f "${EVIDENCE_DIR}/.backend1.pid" "${EVIDENCE_DIR}/.backend2.pid" "${EVIDENCE_DIR}/.qemu1.pid" "${EVIDENCE_DIR}/.qemu2.pid"
    rm -f "$BACKEND1_SOCK" "$BACKEND2_SOCK"
    ok "topology stopped"
}

start_backend1() {
    rm -f "$BACKEND1_SOCK"
    info "starting backend1"
    ( nohup "$BACKEND_BIN" -l "$BACKEND1_CORES" --main-lcore "$BACKEND1_MAIN" -n 4 \
        --no-huge -m "$BACKEND1_MEM" --iova-mode=va --file-prefix="$BACKEND_FILE_PREFIX1" \
        --log-level=info -- -s "$BACKEND1_SOCK" --vrdma-mode v15 --fabric-backend tcp \
        -f "tcp-listen://0.0.0.0:${FABRIC_PORT}" --fabric-mtu 1500 \
        > "${EVIDENCE_DIR}/${LOG_BACKEND1}" 2>&1 & echo $! > "${EVIDENCE_DIR}/.backend1.pid" )
    for _ in $(seq 1 40); do
        grep -q "vhost-user rdma started" "${EVIDENCE_DIR}/${LOG_BACKEND1}" 2>/dev/null && { ok "backend1 up"; return 0; }
        sleep 0.5
    done
    err "backend1 failed to start"; tail -20 "${EVIDENCE_DIR}/${LOG_BACKEND1}" >&2; return 1
}

start_backend2() {
    rm -f "$BACKEND2_SOCK"
    info "starting backend2"
    ( nohup "$BACKEND_BIN" -l "$BACKEND2_CORES" --main-lcore "$BACKEND2_MAIN" -n 4 \
        --no-huge -m "$BACKEND2_MEM" --iova-mode=va --file-prefix="$BACKEND_FILE_PREFIX2" \
        --log-level=info -- -s "$BACKEND2_SOCK" --vrdma-mode v15 --fabric-backend tcp \
        -f "tcp://127.0.0.1:${FABRIC_PORT}" --fabric-mtu 1500 \
        > "${EVIDENCE_DIR}/${LOG_BACKEND2}" 2>&1 & echo $! > "${EVIDENCE_DIR}/.backend2.pid" )
    for _ in $(seq 1 40); do
        grep -q "vhost-user rdma started" "${EVIDENCE_DIR}/${LOG_BACKEND2}" 2>/dev/null && { ok "backend2 up"; return 0; }
        sleep 0.5
    done
    err "backend2 failed to start"; tail -20 "${EVIDENCE_DIR}/${LOG_BACKEND2}" >&2; return 1
}

start_vm1() {
    info "booting VM1"
    ( cd "$VM_DIR" && nohup ./run-vm.sh > "${EVIDENCE_DIR}/00-qemu-vm1.log" 2>&1 & echo $! > "${EVIDENCE_DIR}/.qemu1.pid" )
    wait_ssh "$VM1_SSH_PORT" VM1 "$VM_BOOT_TIMEOUT_S"
}

start_vm2() {
    info "booting VM2"
    ( cd "$VM_DIR" && nohup ./run-vm2.sh > "${EVIDENCE_DIR}/00-qemu-vm2.log" 2>&1 & echo $! > "${EVIDENCE_DIR}/.qemu2.pid" )
    wait_ssh "$VM2_SSH_PORT" VM2 "$VM_BOOT_TIMEOUT_S"
}

sync_code_to_ws() {
    info "syncing repo -> 9p share"
    rsync -a --delete \
        --exclude '.git/' --exclude '.codegraph/' --exclude '.comet/' \
        "${REPO_ROOT}/" "${WS_HOST}/virtio_rdma_wholeproject/"
    ok "synced"
}

collect_provenance() {
    local out="${EVIDENCE_DIR}/${LOG_PROV}"
    {
        echo "=== UTC ==="; date -u +%Y-%m-%dT%H:%M:%SZ
        echo "=== host ==="; uname -a
        echo "=== repo ==="; cd "$REPO_ROOT" && pwd
        echo "=== HEAD ==="; git rev-parse HEAD 2>/dev/null || true
        echo "=== status ==="; git status --short 2>/dev/null || true
        echo "=== diff stat ==="; git diff --stat 2>/dev/null || true
        echo "=== changed source sha256 ==="
        git diff --name-only 2>/dev/null | while read -r f; do [ -f "$REPO_ROOT/$f" ] && sha256sum "$REPO_ROOT/$f"; done
        echo "=== test sources sha256 ==="
        find "${REPO_ROOT}/tests" -maxdepth 1 -name '*.c' -print0 | sort -z | xargs -0 sha256sum
        echo "=== backend ==="; sha256sum "$BACKEND_BIN"
        echo "=== qemu ==="; sha256sum "$QEMU_BIN"
        echo "=== test binaries (guest) ==="
    } > "$out"
    ok "provenance -> $out"
}

collect_guest_info() {
    local port="$1" out="$2" fn
    if [ "$port" = "$VM1_SSH_PORT" ]; then fn=ssh1; else fn=ssh2; fi
    {
        echo "=== uname ==="; $fn 'uname -a'
        echo "=== modules ==="; $fn 'lsmod | grep -E "^vrdma|^ib_" || true'
        echo "=== modinfo ==="; $fn 'modinfo /lib/modules/$(uname -r)/updates/vrdma.ko 2>/dev/null | head -20 || true'
        echo "=== module sha256 ==="; $fn 'sha256sum /lib/modules/$(uname -r)/updates/vrdma.ko 2>/dev/null || true'
        echo "=== provider sha256 ==="; $fn 'sha256sum /usr/local/lib/libibverbs/libvirtio-rdmav*.so 2>/dev/null || true'
        echo "=== ibv_devices ==="; $fn 'ibv_devices 2>&1 || true'
        echo "=== ibv_devinfo -v ==="; $fn 'ibv_devinfo -v 2>&1 | head -140 || true'
        echo "=== lspci ==="; $fn 'lspci -nn 2>/dev/null | grep -i -E "rdma|1af4" || true'
        echo "=== sysfs ==="; $fn 'ls -l /sys/class/infiniband 2>/dev/null || true'
        echo "=== /ws ==="; $fn 'mountpoint /ws && ls /ws | head || true'
        echo "=== dmesg ==="; $fn 'sudo dmesg 2>/dev/null | tail -80 || true'
    } > "$out"
    ok "guest info ($port) -> $out"
}

copy_ws_run_dir() {
    local src="${WS_HOST}/test-runs/${RUN_ID}"
    if [ -d "$src" ]; then
        cp -a "$src"/. "${EVIDENCE_DIR}/" 2>/dev/null || true
        rm -rf "${EVIDENCE_DIR}/bin"
        info "copied guest logs from $src"
    else
        warn "guest run dir not found: $src"
    fi
}

backend_summary() {
    local out="${EVIDENCE_DIR}/${LOG_BACKEND_SUMMARY}" f
    {
        for f in "${EVIDENCE_DIR}/${LOG_BACKEND1}" "${EVIDENCE_DIR}/${LOG_BACKEND2}"; do
            [ -f "$f" ] || continue
            echo "=== $(basename "$f") ==="
            echo "start_line: $(grep -m1 'vhost-user rdma started' "$f" || true)"
            echo "inline_wqe: $(grep -c 'SQ user inline wqe' "$f" || true)"
            echo "parse_failed: $(grep -cE 'parse failed|suspicious WQE|no free descriptor|inline.*ERR|sq parse' "$f" || true)"
            echo "segfault: $(grep -ciE 'segfault|fatal signal|abort' "$f" || true)"
            echo "error_lines: $(grep -ciE '(^| )error|failed' "$f" || true)"
        done
    } > "$out"
    ok "backend summary -> $out"
}

screenshots() {
    [ -x "$SCREENSHOT_TOOL" ] || { warn "screenshot tool missing: $SCREENSHOT_TOOL"; return 0; }
    info "rendering screenshots"
    _shot() { # log png title
        local log="$1" png="$2" title="$3"
        [ -f "$log" ] && "$SCREENSHOT_TOOL" "$log" "${EVIDENCE_DIR}/${png}" "$title" >> "${EVIDENCE_DIR}/console.log" 2>&1 || warn "screenshot failed: $png"
    }
    _shot "${EVIDENCE_DIR}/${LOG_GUEST_INFO}" "screenshot-environment.png" "vRDMA environment"
    _shot "${EVIDENCE_DIR}/${LOG_CTL}" "screenshot-control-plane.png" "vRDMA control plane"
    _shot "${EVIDENCE_DIR}/${LOG_DATAPATH}" "screenshot-datapath.png" "vRDMA datapath"
    _shot "${EVIDENCE_DIR}/${LOG_INLINE_PREFIX}1.log" "screenshot-inline.png" "vRDMA inline"
    _shot "${EVIDENCE_DIR}/${LOG_SRQ}" "screenshot-srq.png" "vRDMA SRQ"
    _shot "${EVIDENCE_DIR}/${LOG_CROSS_VM1}" "screenshot-cross-vm.png" "vRDMA cross-VM"
    _shot "${EVIDENCE_DIR}/${LOG_BACKEND1}" "screenshot-backend.png" "vRDMA backend"
    _shot "${EVIDENCE_DIR}/${LOG_PROV}" "screenshot-provenance.png" "vRDMA provenance"
    local perf
    perf="$(ls "${EVIDENCE_DIR}"/${LOG_PERF_PREFIX}*.log 2>/dev/null | head -1 || true)"
    [ -n "$perf" ] && _shot "$perf" "screenshot-perf.png" "vRDMA perftest"
    ok "screenshots done"
}

sha256sums() {
    ( cd "$EVIDENCE_DIR" && find . -type f ! -name SHA256SUMS -print0 | sort -z | xargs -0 sha256sum > SHA256SUMS )
    info "SHA256SUMS written"
}
