#!/usr/bin/env bash
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

: "${KERNEL_SRC:?set KERNEL_SRC to the kernel tree to mirror}"
: "${QEMU_SRC:?set QEMU_SRC to the QEMU tree to mirror}"
: "${RDMA_CORE_SRC:?set RDMA_CORE_SRC to the rdma-core tree to mirror}"
: "${DPDK_SRC:?set DPDK_SRC to the DPDK tree to mirror}"

kernel_src="$KERNEL_SRC"
qemu_src="$QEMU_SRC"
rdma_src="$RDMA_CORE_SRC"
dpdk_src="$DPDK_SRC"

require_dir() {
    local path="$1"
    local label="$2"
    if [[ ! -d "$path" ]]; then
        echo "missing $label: $path" >&2
        exit 1
    fi
}

require_dir "$kernel_src" "kernel source"
require_dir "$qemu_src" "qemu source"
require_dir "$rdma_src" "rdma-core source"
require_dir "$dpdk_src" "dpdk source"

sync_kernel() {
    rm -rf \
        "$repo_root/components/kernel/drivers/infiniband/hw/virtio" \
        "$repo_root/components/kernel/include/uapi/linux/virtio_ids.h"

    mkdir -p \
        "$repo_root/components/kernel/drivers/infiniband/hw/virtio" \
        "$repo_root/components/kernel/include/uapi/linux"

    rsync -a --prune-empty-dirs \
        --exclude 'backups/' \
        --exclude 'temp.c' \
        --exclude 'temp.c.*' \
        --exclude '*.o' \
        --exclude '*.ko' \
        --exclude '*.mod*' \
        --exclude '*.cmd' \
        --exclude '*.bak*' \
        --exclude '*.md' \
        --include '*/' \
        --include '*.c' \
        --include '*.h' \
        --include 'Kconfig' \
        --include 'Makefile' \
        --exclude '*' \
        "$kernel_src/drivers/infiniband/hw/virtio/" \
        "$repo_root/components/kernel/drivers/infiniband/hw/virtio/"

    cp -a "$kernel_src/include/uapi/linux/virtio_ids.h" \
        "$repo_root/components/kernel/include/uapi/linux/"
}

sync_qemu() {
    rm -rf \
        "$repo_root/components/qemu/hw/rdma" \
        "$repo_root/components/qemu/hw/virtio/vhost-user-rdma-pci.c" \
        "$repo_root/components/qemu/include/hw/virtio/vhost-user-rdma.h" \
        "$repo_root/components/qemu/include/standard-headers/rdma/virtio_rdma.h" \
        "$repo_root/components/qemu/include/standard-headers/linux/virtio_ids.h"

    mkdir -p \
        "$repo_root/components/qemu/hw/rdma" \
        "$repo_root/components/qemu/hw/virtio" \
        "$repo_root/components/qemu/include/hw/virtio" \
        "$repo_root/components/qemu/include/standard-headers/rdma" \
        "$repo_root/components/qemu/include/standard-headers/linux"

    rsync -a --prune-empty-dirs \
        --exclude 'vmw/' \
        "$qemu_src/hw/rdma/" \
        "$repo_root/components/qemu/hw/rdma/"

    cp -a "$qemu_src/hw/virtio/vhost-user-rdma-pci.c" \
        "$repo_root/components/qemu/hw/virtio/"
    cp -a "$qemu_src/include/hw/virtio/vhost-user-rdma.h" \
        "$repo_root/components/qemu/include/hw/virtio/"
    cp -a "$qemu_src/include/standard-headers/rdma/virtio_rdma.h" \
        "$repo_root/components/qemu/include/standard-headers/rdma/"
    cp -a "$qemu_src/include/standard-headers/linux/virtio_ids.h" \
        "$repo_root/components/qemu/include/standard-headers/linux/"
}

sync_rdma_core() {
    rm -rf \
        "$repo_root/components/rdma-core/providers/virtio" \
        "$repo_root/components/rdma-core/kernel-headers/rdma/virtio_rdma_abi.h"

    mkdir -p \
        "$repo_root/components/rdma-core/providers/virtio" \
        "$repo_root/components/rdma-core/kernel-headers/rdma"

    rsync -a --prune-empty-dirs \
        --exclude '*.bak*' \
        --exclude 'CMakeFiles/' \
        --exclude 'cmake_install.cmake' \
        --exclude 'Makefile' \
        "$rdma_src/providers/virtio/" \
        "$repo_root/components/rdma-core/providers/virtio/"

    cp -a "$rdma_src/kernel-headers/rdma/virtio_rdma_abi.h" \
        "$repo_root/components/rdma-core/kernel-headers/rdma/"
}

sync_dpdk() {
    rm -rf \
        "$repo_root/components/dpdk/app/vhost-rdma-v15" \
        "$repo_root/components/dpdk/app/vhost-rdma-hybrid" \
        "$repo_root/components/dpdk/app/vrdma-ib-bw"

    mkdir -p \
        "$repo_root/components/dpdk/app/vhost-rdma-v15" \
        "$repo_root/components/dpdk/app/vhost-rdma-hybrid" \
        "$repo_root/components/dpdk/app/vrdma-ib-bw"

    rsync -a --prune-empty-dirs \
        --exclude 'backups/' \
        --exclude '*.o' \
        --exclude '*.bak*' \
        --exclude 'smoke_hybrid' \
        --exclude 'test_hybrid_router' \
        "$dpdk_src/app/vhost-rdma-v15/" \
        "$repo_root/components/dpdk/app/vhost-rdma-v15/"

    rsync -a --prune-empty-dirs \
        --exclude 'backups/' \
        --exclude '*.o' \
        --exclude '*.bak*' \
        --exclude 'smoke_hybrid' \
        --exclude 'test_hybrid_router' \
        "$dpdk_src/app/vhost-rdma-hybrid/" \
        "$repo_root/components/dpdk/app/vhost-rdma-hybrid/"

    rsync -a --prune-empty-dirs \
        --exclude 'backups/' \
        --exclude '*.o' \
        --exclude '*.bak*' \
        "$dpdk_src/app/vrdma-ib-bw/" \
        "$repo_root/components/dpdk/app/vrdma-ib-bw/"
}

sync_kernel
sync_qemu
sync_rdma_core
sync_dpdk

echo "mirrored vRDMA source slices into $repo_root/components/"
