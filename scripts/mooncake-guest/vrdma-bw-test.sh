#!/usr/bin/env bash
# vRDMA loopback bandwidth suite (single VM, server+client on one device).
# IMPORTANT: perftest requires server and client to use the same -s/-n,
# otherwise it fails with "size/iters mismatch".
# Usage: sudo vrdma-bw-test.sh [outdir]
set -u
DEV=${DEV:-vrdma0}
GID_INDEX=${GID_INDEX:-1}
OUTDIR=${1:-/home/ubuntu/vrdma-test-logs}
SIZES="64 256 1024 4096 65536 262144 1048576"
ITERS=1000
mkdir -p "$OUTDIR"
TS=$(date +%Y%m%d-%H%M%S)
command -v ib_write_bw >/dev/null || { echo "perftest missing"; exit 1; }
lsmod | grep -q vrdma || insmod /root/ktree/drivers/infiniband/hw/virtio/vrdma.ko
for tool in ib_write_bw ib_send_bw ib_read_bw; do
  for size in $SIZES; do
    log="$OUTDIR/${TS}-${tool}-${size}.log"
    echo "=== $tool size=$size iters=$ITERS ===" | tee "$log"
    pkill -x $tool 2>/dev/null; sleep 1
    stdbuf -o0 -e0 timeout 300 $tool -d $DEV -x $GID_INDEX -s $size -n $ITERS 2>&1 | tee -a "$log" &
    SRV=$!
    sleep 5
    stdbuf -o0 -e0 timeout 300 $tool -d $DEV -x $GID_INDEX -s $size -n $ITERS 127.0.0.1 2>&1 | tee -a "$log"
    wait $SRV 2>/dev/null
    echo "--- log: $log"
  done
done
echo "ALL DONE -> $OUTDIR/${TS}-*.log"
