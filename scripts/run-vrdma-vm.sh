#!/usr/bin/env bash
# Run virtio-rdma VM with host /ws shared to guest /ws via 9p.
# All local paths come from environment; no private defaults are hardcoded.
set -euo pipefail
: "${QEMU_TREE:?set QEMU_TREE to the qemu-8.2.0 tree built with vhost-user-rdma}"
: "${GUEST_IMG:?set GUEST_IMG to the backing cloud image (e.g. jammy-server-cloudimg-amd64.img)}"
: "${OVERLAY:?set OVERLAY to the per-run qcow2 overlay path to create}"
: "${SEED_DIR:?set SEED_DIR to the cidata seed dir (user-data/meta-data/network-config)}"
: "${GUEST_LOG:?set GUEST_LOG to the serial log file}"
: "${WS_SHARE:?set WS_SHARE to the host directory shared as guest /ws}"
: "${VHOST_SOCK:?set VHOST_SOCK to the vhost-rdma backend socket path}"
: "${BACKEND_UP:?set BACKEND_UP to 1 when vhost-rdma backend is listening, else 0}"

QEMU_BIN="${QEMU_TREE}/build/qemu-system-x86_64"

if [[ ! -x "$QEMU_BIN" ]]; then
  echo "missing QEMU binary: $QEMU_BIN" >&2
  exit 1
fi

RDMA_ARGS=()
NET_ARGS=()
MEM_ARGS=()
if [[ "$BACKEND_UP" == "1" ]]; then
  # vhost requires shareable guest RAM for the memory table; anonymous
  # default RAM makes vhost_set_mem_table fail with EINVAL.
  MEM_ARGS+=(-object "memory-backend-memfd,id=mem,size=2G,share=on" -machine "q35,accel=kvm,memory-backend=mem")
else
  MEM_ARGS+=(-machine "q35,accel=kvm")
fi
if [[ "$BACKEND_UP" == "1" ]]; then
  # Queue counts must match the backend-advertised data queues (default 16
  # pairs -> 1 + 32 + 2*16 = 65 virtqueues); QEMU defaults (2 pairs, 37 queues)
  # make the guest driver fail probe with -EINVAL.
  # The guest driver binds the RDMA function to a virtio-net function 0 on the
  # same PCI slot (single-port pairing), so add a multifunction slot 06 with
  # virtio-net at fn0 (user-mode net) and rdma at fn1.
  NET_ARGS+=(-netdev "user,id=user0" -device "virtio-net-pci,netdev=user0,addr=06.0,multifunction=on,disable-legacy=on")
  RDMA_ARGS+=(-chardev "socket,id=vrdma0,path=${VHOST_SOCK}" -device "vhost-user-rdma-pci,chardev=vrdma0,addr=06.1,data-queue-pairs=16,num-queues=65")
fi

exec "$QEMU_BIN" \
  "${MEM_ARGS[@]}" -m 2G -smp 2 -display none -nographic -monitor none \
  -serial "file:${GUEST_LOG}" -nic none -no-reboot \
  -drive "file=${OVERLAY},format=qcow2,if=none,id=rootdisk" \
  -device virtio-blk,drive=rootdisk,bootindex=1 \
  -blockdev "driver=vvfat,node-name=seed,dir=${SEED_DIR},label=cidata,auto-read-only=on" \
  -device virtio-blk,drive=seed \
  -fsdev "local,id=hostws,path=${WS_SHARE},security_model=mapped" \
  -device virtio-9p-pci,fsdev=hostws,mount_tag=hostws \
  "${NET_ARGS[@]}" \
  "${RDMA_ARGS[@]}"
