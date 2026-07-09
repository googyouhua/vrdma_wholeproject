#!/usr/bin/env bash
set -euo pipefail

push_one() {
    local name="$1"
    local tree="$2"
    local remote="$3"

    if [[ ! -d "$tree/.git" ]]; then
        echo "skip $name: not a git worktree: $tree" >&2
        return 1
    fi

    if [[ -n "$(git -C "$tree" status --short)" ]]; then
        echo "warning: $name has local modifications; pushing current HEAD anyway" >&2
    fi

    if git -C "$tree" remote get-url origin >/dev/null 2>&1; then
        git -C "$tree" remote set-url origin "$remote"
    else
        git -C "$tree" remote add origin "$remote"
    fi

    echo "publishing $name from $tree -> $remote"
    git -C "$tree" push -u origin HEAD:main
}

: "${KERNEL_TREE:=/mnt/sda5/Code_vhost_user_rdma/linux-6.16.8}"
: "${QEMU_TREE:=/mnt/sda5/Code_vhost_user_rdma/qemu-8.2.0}"
: "${RDMA_CORE_TREE:=/mnt/sda5/Code/Code_new/rdma-core}"
: "${DPDK_TREE:=/mnt/sda5/Code_vhost_user_rdma/dpdk}"

: "${KERNEL_REMOTE:=git@github.com:xiongweimin1/virtio-rdma-kernel.git}"
: "${QEMU_REMOTE:=git@github.com:xiongweimin1/virtio-rdma-qemu.git}"
: "${RDMA_CORE_REMOTE:=git@github.com:xiongweimin1/virtio-rdma-rdma-core.git}"
: "${DPDK_REMOTE:=git@github.com:xiongweimin1/virtio-rdma-dpdk.git}"

push_one "kernel" "$KERNEL_TREE" "$KERNEL_REMOTE"
push_one "qemu" "$QEMU_TREE" "$QEMU_REMOTE"
push_one "rdma-core" "$RDMA_CORE_TREE" "$RDMA_CORE_REMOTE"
push_one "dpdk" "$DPDK_TREE" "$DPDK_REMOTE"
