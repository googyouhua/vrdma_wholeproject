# Mooncake Validation on virtio-rdma

How we validated Kimi's Mooncake serving stack (TransferEngine + Store)
on top of this repo's virtio-rdma path, and how to reproduce it.
Runnable guest scripts live in `scripts/mooncake-guest/`;
the VM runner is `scripts/run-vrdma-vm.sh`.

## 1. Test topology

Single VM loopback on one host (no physical IB card involved):

```text
Host (7G RAM, /dev/kvm, no nvidia-smi)
├─ DPDK backend: dpdk-vhost-rdma-v15 -l 2-3 --no-huge --
│    -s /tmp/vhost-rdma-host.sock --vrdma-mode v15 --fabric-backend tcp
├─ QEMU 8.2.0 (+ vhost-user-rdma slice): q35, 4G memfd share=on, kvm
│    ├─ rootdisk: per-run qcow2 overlay ← ubuntu-26.04 cloud image
│    ├─ seed: vvfat cidata (cloud-init user + 9p mount)
│    ├─ 06.0 virtio-net (user-mode, host SSH forward) + 06.1 vhost-user-rdma-pci
│    │    optional 2nd NIC: 07.0 virtio-net + 07.1 vhost-user-rdma-pci,
│    │    second chardev on the SAME backend socket (two connections)
│    └─ host /ws ── 9p ── guest /ws
└─ Guest (Ubuntu 26.04, mainline 6.16.8 kernel installed in-guest)
     ├─ vrdma.ko (built in-guest from components/kernel) + ib_core/ib_uverbs
     ├─ rdma-core + virtio provider (built from components/rdma-core + master)
     ├─ perftest (built against that rdma-core)
     └─ Mooncake venv (python3.12, mooncake-transfer-engine-non-cuda):
          ├─ metadata :8080 + target :12345 (256 MB, PROTOCOL=rdma)
          ├─ initiator :12347 ── RDMA_WRITE/READ ──▶ target (same VM)
          └─ master :50051 + :8081, Store put/get over RDMA
```

All data-plane traffic stays inside one backend process (`route local`).
Bandwidth/latency numbers from this setup prove logical correctness only;
real performance needs two machines with physical RDMA.

## 2. Build order (host)

1. QEMU 8.2.0 + `components/qemu` slice (`vhost-user-rdma.c`,
   `vhost-user-rdma-pci.c`, `VIRTIO_ID_RDMA`, Kconfig/meson wiring).
   Private-tree headers needed in-guest later: `virtio_pci_common.h`
   (v6.16.8), `VIRTIO_ID_RDMA`, `RDMA_CORE_PORT_VIRTIO`,
   `VIRTIO_RDMA_ABI_VERSION`, `RDMA_DRIVER_VIRTIO`.
2. DPDK backend from `components/dpdk/app/vhost-rdma-v15` against
   DPDK 23.11 (`--vrdma-mode v15 --fabric-backend tcp`). Hugepages are
   absent here; the backend runs with `--no-huge`.
3. Guest: mainline 6.16.8 debs (image/headers/modules) installed via 9p,
   then `vrdma.ko`, rdma-core (`virtio` provider registered in
   `CMakeLists.txt` + `kernel-headers`), perftest, all built in-guest.
4. Mooncake tree (`kvcache-ai/Mooncake`) + `mooncake-transfer-engine-non-cuda`
   wheel (the CUDA wheel cannot import without libcudart; python3.12 venv).

## 3. Guest preparation (after every reboot)

```bash
sudo mkdir -p /ws && sudo mount -t 9p -o version=9p2000.L,trans=virtio hostws /ws
sudo modprobe ib_core && sudo modprobe ib_uverbs   # BOTH: ib_umem_* live in ib_uverbs
sudo insmod /root/ktree/drivers/infiniband/hw/virtio/vrdma.ko
/usr/local/bin/ibv_devinfo -d vrdma0               # expect PORT_ACTIVE
```

## 4. Test procedures

### 4.1 Verbs smoke

```bash
/usr/local/bin/ibv_rc_pingpong -d vrdma0 -g 1 -n 1 -s 4096 &
sleep 2
/usr/local/bin/ibv_rc_pingpong -d vrdma0 -g 1 -n 1 -s 4096 127.0.0.1
# expect 8192 bytes + 1 iters on both ends
```

Use `-g 1` (IP-based GID). `-g 0` link-local has no backend registration.

### 4.2 Bandwidth / latency (perftest)

`scripts/mooncake-guest/vrdma-bw-test.sh` (`ib_write/send/read_bw`,
64B–1MB × 1000 iters) and `vrdma-lat-test.sh` (`*_lat`, 64B–64KB).
Server and client MUST share `-s`/`-n` or perftest reports
`size/iters mismatch`. The distro perftest must be rebuilt against our
rdma-core; mixing distro `libibverbs` with distro providers fails with
`IBVERBS_PRIVATE_59 not found` (see §5.4).

### 4.3 Mooncake TransferEngine over RDMA

```bash
# metadata + target (terminal 1)
python3 mc-meta.py                                   # :8080
TARGET_SERVER_NAME=127.0.0.1:12345 MC_METADATA_SERVER=http://127.0.0.1:8080/metadata \
  PROTOCOL=rdma python3 mc-target.py                 # 256 MB buffer
# initiator (terminal 2)
TARGET_SERVER_NAME=127.0.0.1:12345 INITIATOR_SERVER_NAME=127.0.0.1:12347 \
  MC_METADATA_SERVER=http://127.0.0.1:8080/metadata PROTOCOL=rdma CIRCLE=50 \
  python3 mc-initiator.py                            # expect fails=0
```

The initiator writes random bytes, transfers, clears locally, reads back,
and byte-compares every round. Official upstream test also passes over TCP:
`transfer_engine_initiator_test.py` (`PROTOCOL=tcp`, 6 passed).

### 4.4 Mooncake Store over RDMA

```bash
mooncake_master --enable_http_metadata_server --http_metadata_server_port 8081 --port 50051 &
MC_METADATA_SERVER=http://127.0.0.1:8081/metadata MC_MASTER=127.0.0.1:50051 \
  PROTOCOL=rdma DEVICE_NAME=vrdma0 python3 mc-store-verify.py
# expect STORE_VERIFY_PASS (put/get byte-exact + remove semantics)
```

`DEVICE_NAME` must match `ibv_devices` (`vrdma0` here, not the `ibp6s0`
default) or setup returns -1. Keep segments small (256MB/64MB).

### 4.5 Dual-NIC cross-device test

Add a second slot (07.0 net + 07.1 rdma, second chardev on the same
socket). Both NICs enumerate (`vrdma0`, `vrdma1`); pingpong with server
on `vrdma0` and client on `vrdma1` completes on both ends. Requires
distinct MACs/IPs per netdev plus static neighbor entries (§5.5).

## 5. Known issues and fixes

All code fixes below are committed; build-tree-only debug logging used
during diagnosis was removed before commit.

1. **Backend rejected SET_FEATURES (bit 40 `VIRTIO_F_RING_RESET`).**
   QEMU 8.2 + Linux 6.16 guests negotiate it; DPDK 23.11 has no such bit.
   Fixed in `rdma_common.c` (`vrdma_get_host_features`).
2. **4-byte `ah_attr` misalignment.** Backend defined `dgid` as
   `uint8_t[16]` (4-byte aligned); the kernel uses `union ib_gid`
   (8-byte aligned). Fixed with an alignment union in `rdma_common.h`.
3. **GVA→HVA translation assumed page-aligned iova** (`rdma_data.c`,
   two sites). For malloc buffers (e.g. `...010`, off by 16),
   `page_off`/`page_idx` derived from `offset` land every translation
   16 bytes early (small transfers lose the tail) and cross-page
   transfers corrupt neighbors. Both are now derived from the absolute
   address. Found by reading backend host memory via `process_vm_readv`
   and comparing with guest readback.
4. **Backend `is_user` misclassification.** Userspace QPs/CQs got
   core-sized responses, so the backend parsed user WQEs with the kernel
   ABI. Fixed in the kernel slice with extended create responses
   (`vrdma_dev_api.h`, `vrdma_qp.c`, `vrdma_cq_pd.c`).
5. **Dual-NIC GID collision + cross-subnet ARP.** Same MAC/IP on both
   NICs makes the backend route replies to self; separate slirp
   subnets make kernel AH resolution time out in `_ib_modify_qp`
   (ftrace-proven, driver returns 0). Fix in test setup only: distinct
   `mac=`/IPs and static `ip neigh ... nud permanent` entries.
6. **2 GB single-MR registration fails** (guest `dma_alloc_coherent`
   order-11). Single registrations up to 1 GB verified; keep Mooncake
   segments ≤256 MB on this VM. The kernel slice now sizes the L1 page
   table dynamically (`vrdma_mr.c`, compile-verified only).
7. **Stale `pingpong` server on TCP 18515** hijacks later clients
   (wrong remote QPN). `pkill -9` before reruns.
8. **Mooncake `remove()` semantics**: reads refresh the lease; plain
   `remove()` inside the lease returns `-706 OBJECT_HAS_LEASE`; use
   `force=True` (`-704` = missing). Verified against
   `master_service.cpp`.

## 6. Validated results (single-VM loopback)

- `ibv_rc_pingpong -g 1 -n 1 -s 4096`: both ends complete.
- `ibv_devinfo -d vrdma0`: `PORT_ACTIVE`, GID table with IP GID.
- Mooncake TE RDMA: 50 random rounds (16–256B) `fails=0`;
  4K/64K/1M random data `match=True`.
- Mooncake Store RDMA: put×5/get×5 byte-exact, remove semantics per §5.8.
- Dual-NIC pingpong (vrdma0↔vrdma1): both ends complete.
- `ib_write_bw -s 4096 -n 100`: ~1595 MiB/sec avg (correctness only).
