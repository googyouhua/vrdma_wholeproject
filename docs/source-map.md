# Source Map

下表把每个组件对应到本机工作区、上游仓库和当前补丁系列。

| Component | Local tree | Upstream repo | Patch series bundle | Repo path in this archive | Notes |
|---|---|---|---|---|---|
| Kernel | `/mnt/sda5/Code_vhost_user_rdma/linux-6.16.8` | `https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git` | `/mnt/sda5/Code_vhost_user_rdma/dpdk/vrdma_patch_series_bundle_20260709/kernel-linux-6.16.8-vrdma-upstream-clean` | `components/kernel/` | 10 patches, upstream-style series |
| QEMU | `/mnt/sda5/Code_vhost_user_rdma/qemu-8.2.0` | `https://gitlab.com/qemu-project/qemu.git` | `/mnt/sda5/Code_vhost_user_rdma/dpdk/vrdma_patch_series_bundle_20260709/qemu-8.2.0-vhost-user-rdma-v1` | `components/qemu/` | 6 patches, `mbox` + patch files |
| rdma-core | `/mnt/sda5/Code/Code_new/rdma-core` | `https://github.com/linux-rdma/rdma-core.git` | `/mnt/sda5/Code_vhost_user_rdma/dpdk/vrdma_patch_series_bundle_20260709/rdma-core-virtio-rdma-v1` | `components/rdma-core/` | 4 patches, clean-tree validated |
| DPDK | `/mnt/sda5/Code_vhost_user_rdma/dpdk` | `https://github.com/DPDK/dpdk.git` | `n/a` | `components/dpdk/` | Keep v15 baseline and hybrid branch separated |

## 代码入口概览

### Kernel

- `drivers/infiniband/hw/virtio/vrdma_main.c`
- `drivers/infiniband/hw/virtio/vrdma_dev.c`
- `drivers/infiniband/hw/virtio/vrdma_ib.c`
- `drivers/infiniband/hw/virtio/vrdma_queue.c`

### QEMU

- `hw/rdma/vhost-user-rdma.c`
- `hw/virtio/vhost-user-rdma-pci.c`
- `include/hw/virtio/vhost-user-rdma.h`
- `include/standard-headers/rdma/virtio_rdma.h`

### rdma-core

- `kernel-headers/rdma/virtio_rdma_abi.h`
- `providers/virtio/virtio.c`
- `providers/virtio/virtio.h`
- `providers/virtio/virtio_rdma.c`

### DPDK

- `app/vhost-rdma-v15/rdma_main.c`
- `app/vhost-rdma-v15/rdma_fabric.c`
- `app/vhost-rdma-v15/rdma_data.c`
- `app/vhost-rdma-v15/fabric/fabric_v1_tcp.c`
- `app/vhost-rdma-v15/fabric/fabric_v2_dpdk.c`
- `app/vhost-rdma-hybrid/hybrid_router.c`
- `app/vrdma-ib-bw/vrdma_ib_bw.c`

