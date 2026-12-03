// SPDX-License-Identifier: GPL-2.0 or BSD-3-Clause

/* Authors: Xiong Weimin <xiongweimin@kylinos.cn> */
/* Copyright 2020.kylinos.cn.All Rights Reserved.*/

#ifndef __VRDMA_IB_H__
#define __VRDMA_IB_H__

#include <linux/types.h>

#include <rdma/ib_verbs.h>
#include <rdma/vrdma_abi.h>

#include "vrdma_abi.h"

#define VRDMA_COMM_TIMEOUT_MS 5000

/* Maximum inline payload supported by the v15 post-send ABI. */
#define VRDMA_MAX_INLINE 1024

enum vrdma_type {
	VIRTIO_RDMA_TYPE_USER,
	VIRTIO_RDMA_TYPE_KERNEL
};


enum {
	VIRTIO_RDMA_ATOMIC_NONE,
	VIRTIO_RDMA_ATOMIC_HCA,
	VIRTIO_RDMA_ATOMIC_GLOB
};

static inline enum ib_atomic_cap vrdma_atomic_cap_to_ib(uint32_t src) {
	switch (src) {
		case VIRTIO_RDMA_ATOMIC_NONE:
			return IB_ATOMIC_NONE;
		case VIRTIO_RDMA_ATOMIC_HCA:
			return IB_ATOMIC_HCA;
		case VIRTIO_RDMA_ATOMIC_GLOB:
			return IB_ATOMIC_GLOB;
		default:
			pr_warn("Unknown atomic cap");
	}
	return 0;
}

/**
 * struct vrdma_vq - Wrapper around a virtqueue for RDMA use
 * @vq: Pointer to the underlying virtqueue
 * @lock: Spinlock to protect access to the virtqueue (especially ring updates)
 * @name: Human-readable name (e.g., "send.0", "recv.1")
 * @idx: Index of this queue within its type (e.g., queue pair ID)
 *
 * This structure wraps a virtqueue with additional metadata needed by the
 * virtio-rdma driver, including synchronization and identification.
 */
struct vrdma_vq {
	struct virtqueue *vq;
	spinlock_t lock;		/* Protects VQ operations */
	char name[16];			/* Name for debugging */
	int idx;				/* Queue index */
};

/**
 * struct vrdma_cq - Virtio RDMA completion queue
 * @ibcq: Embedding IB core CQ object (for RDMA ABI)
 * @cq_handle: Host-visible handle to identify this CQ in virtio messages
 * @vq: Associated receive virtqueue used to get completions from host
 * @entry: Mmap entry for user-space mapping of CQ ring
 * @lock: Protects concurrent access to CQ ring and state
 * @queue: Kernel virtual address of the CQ ring (array of CQEs)
 * @queue_size: Total size of the CQ ring in bytes
 * @dma_addr: DMA address of the CQ ring (for device access)
 * @num_cqe: Number of CQE slots allocated in the ring
 *
 * The completion queue receives work completion notifications from the host.
 * It is typically backed by a dedicated virtqueue that delivers CQEs.
 */
struct vrdma_cq {
	struct ib_cq ibcq;
	u32 cq_handle;

	struct vrdma_vq *vq;  /* Virtqueue where CQEs arrive */

	struct rdma_user_mmap_entry *entry; /* For mmap support in userspace */

	spinlock_t lock;
	struct vrdma_cqe *queue;      /* CQE ring buffer */
	size_t queue_size;
	dma_addr_t dma_addr;
	u32 num_cqe;
};

struct vrdma_pd {
	struct ib_pd ibpd;
	u32 pd_handle;
};

/**
 * struct vrdma_srq - Virtual RDMA Shared Receive Queue (SRQ) private data
 * @ibsrq:	Embedding IB core SRQ object (for RDMA ABI)
 * @srq_handle:	Host-visible handle identifying this SRQ in virtio messages
 * @pdn:	Protection domain handle this SRQ was created under
 * @max_wr:	Granted maximum number of outstanding receive WRs
 * @max_sge:	Granted maximum SGEs per receive WR
 * @srq_limit:	Armed limit for IBV_SRQ_LIMIT event generation
 *
 * An SRQ can be shared by multiple QPs: each QP created with
 * ib_qp_init_attr.srq set references the srq_handle, and receive
 * buffers posted via vrdma_post_srq_recv() are consumed by any of
 * the bound QPs on incoming traffic.
 */
struct vrdma_srq {
	struct ib_srq ibsrq;
	u32 srq_handle;
	u32 pdn;
	u32 max_wr;
	u32 max_sge;
	u32 srq_limit;
};

/**
 * struct vrdma_port_attr - Virtual RDMA port attributes
 * @state: Port physical state (e.g., IB_PORT_DOWN, IB_PORT_ACTIVE).
 * @max_mtu: Maximum MTU supported by the port.
 * @active_mtu: Currently active MTU.
 * @phys_mtu: Physical layer MTU (typically same as active_mtu in virtual devices).
 * @gid_tbl_len: Size of the GID table (number of supported GIDs).
 * @port_cap_flags: Port capabilities (e.g., IB_PORT_CM_SUP, IB_PORT_IP_BASED_GIDS).
 * @max_msg_sz: Maximum message size supported.
 * @bad_pkey_cntr: P_Key violation counter (optional in virtual devices).
 * @qkey_viol_cntr: QKey violation counter.
 * @pkey_tbl_len: Number of entries in the P_Key table.
 * @active_width: Current active width (e.g., IB_WIDTH_4X, IB_WIDTH_1X).
 * @active_speed: Current active speed (e.g., IB_SPEED_10_GBPS, IB_SPEED_25_GBPS).
 * @phys_state: Physical port state (vendor-specific, optional extension).
 * @reserved: Reserved for future use or alignment padding; must be zeroed.
 *
 * This structure mirrors `struct ib_port_attr` from <rdma/ib_verbs.h> and is used
 * to query port properties via `vrdma_query_port()` operation.
 */
struct vrdma_port_attr {
	enum ib_port_state	state;
	enum ib_mtu		max_mtu;
	enum ib_mtu		active_mtu;
	u32			phys_mtu;
	int			gid_tbl_len;
	u32			port_cap_flags;
	u32			max_msg_sz;
	u32			bad_pkey_cntr;
	u32			qkey_viol_cntr;
	u16			pkey_tbl_len;
	u16			active_speed;	
	u8			active_width;
	u8			phys_state;
	u32			reserved[32];	/* For future extensions */
} __packed;

struct vrdma_ucontext {
	struct ib_ucontext ibucontext;
	struct vrdma_dev *dev;
};

struct vrdma_ah {
	struct ib_ah ibah;
	struct vrdma_av av;
};

/**
 * struct vrdma_qp - Virtual RDMA Queue Pair (QP) private data
 *
 * This structure holds all driver-private state for a QP in the virtio-rdma driver.
 * It is allocated during ib_create_qp() and freed on ib_destroy_qp().
 */
struct vrdma_qp {
	/* Public IB layer object must be first */
	struct ib_qp ibqp;

	/* QP type (IB_QPT_RC, IB_QPT_UD, etc.) */
	u8 type;

	/* Port number this QP is bound to (usually 1 for single-port devices) */
	u8 port;

	/* Handle used by backend to identify this QP */
	u32 qp_handle;

	/* Send Queue (SQ) resources */
	struct vrdma_vq *sq;           /* Virtqueue for SQ ops */
	void *usq_buf;                       /* Kernel-mapped send queue ring */
	size_t usq_buf_size;                 /* Size of SQ ring buffer */
	dma_addr_t usq_dma_addr;             /* DMA address for coherent mapping */

	/* Receive Queue (RQ) resources */
	struct vrdma_vq *rq;           /* Virtqueue for RQ ops */
	void *urq_buf;                       /* Kernel-mapped receive queue ring */
	size_t urq_buf_size;                 /* Size of RQ ring buffer */
	dma_addr_t urq_dma_addr;             /* DMA address for coherent mapping */

	/* User-space mmap entries for userspace QP access */
	struct vrdma_user_mmap_entry *sq_entry; /* Mmap entry for SQ buffer */
	struct vrdma_user_mmap_entry *rq_entry; /* Mmap entry for RQ buffer */
};

struct vrdma_global_route {
	union ib_gid		dgid;
	uint32_t		flow_label;
	uint8_t			sgid_index;
	uint8_t			hop_limit;
	uint8_t			traffic_class;
};

struct vrdma_ah_attr {
	struct vrdma_global_route	grh;
	uint8_t		sl;
	uint8_t		static_rate;
	uint8_t		port_num;
	uint8_t		ah_flags;
	struct roce_ah_attr roce;
};

struct vrdma_qp_cap {
	uint32_t		max_send_wr;
	uint32_t		max_recv_wr;
	uint32_t		max_send_sge;
	uint32_t		max_recv_sge;
	uint32_t		max_inline_data;
};

struct vrdma_qp_attr {
	enum ib_qp_state	qp_state;
	enum ib_qp_state	cur_qp_state;
	enum ib_mtu		path_mtu;
	enum ib_mig_state	path_mig_state;
	uint32_t			qkey;
	uint32_t			rq_psn;
	uint32_t			sq_psn;
	uint32_t			dest_qp_num;
	uint32_t			qp_access_flags;
	uint16_t			pkey_index;
	uint16_t			alt_pkey_index;
	uint8_t			en_sqd_async_notify;
	uint8_t			sq_draining;
	uint8_t			max_rd_atomic;
	uint8_t			max_dest_rd_atomic;
	uint8_t			min_rnr_timer;
	uint8_t			port_num;
	uint8_t			timeout;
	uint8_t			retry_cnt;
	uint8_t			rnr_retry;
	uint8_t			alt_port_num;
	uint8_t			alt_timeout;
	uint32_t			rate_limit;
	struct vrdma_qp_cap	cap;
	struct vrdma_ah_attr	ah_attr;
	struct vrdma_ah_attr	alt_ah_attr;
};

/**
 * struct vrdma_mr - Software state of a Virtio-RDMA Memory Region (MR)
 * @ibmr:		InfiniBand core MR object (contains rkey, lkey, etc.)
 * @umem:		User memory descriptor from ib_umem_get(), holds
 *			page list and reference to user VMA
 * @mr_handle:		Handle returned by backend device for this MR
 * @iova:		I/O virtual address (start of the mapped region)
 * @size:		Total size of the memory region in bytes
 * @pages:		Level 1 (L1) page table — array of kernel pointers to
 *			level 2 (L2) page tables containing DMA addresses.
 *			This is used by the host driver to manage scatter-gather layout.
 * @pages_k:		Array of kernel virtual addresses of L2 page tables.
 *			Used to free memory correctly during cleanup.
 * @dma_pages:		DMA address of the L1 page table (first-level table),
 *			to be passed to the device or written in command WQE.
 * @npages:		Number of valid pages in the memory region
 * @max_pages:		Maximum number of pages that can be held in current
 *			page table allocation (based on initial mapping size)
 *
 * This structure represents a registered memory region in the vRDMA driver.
 * It supports large memory registrations using a two-level page table design:
 *
 *   L1 Page Table (contiguous DMA-mapped):
 *     Contains pointers to multiple L2 tables (each L2 = one page).
 *
 *   L2 Page Tables:
 *     Each stores up to N DMA addresses (physical page addresses).
 *
 * The layout allows efficient hardware access while keeping kernel allocations
 * manageable for very large mappings (e.g., tens of GB).
 *
 * Example layout for 4K pages and 512 entries per L2 table:
 *
 *   L1 (dma_pages) → [L2_0] → [DMA_ADDR_A, ..., DMA_ADDR_Z]
 *                   [L2_1] → [DMA_ADDR_X, ..., DMA_ADDR_Y]
 *                   ...
 *
 * Used during:
 *   - ib_reg_mr()
 *   - SEND/WRITE/READ operations with remote access
 *   - MR invalidation and cleanup in vrdma_dereg_mr()
 */
struct vrdma_mr {
	struct ib_mr ibmr;
	struct ib_umem *umem;

	u32 mr_handle;
	u64 iova;
	u64 size;

	u64 **pages;        /* L1: array of L2 table DMA address pointers */
	u64 **pages_k;      /* L1: array of L2 table kernel virtual addresses */
	dma_addr_t dma_pages; /* DMA address of the L1 table itself */

	u32 npages;
	u32 max_pages;
};

static inline struct vrdma_cq *to_vcq(struct ib_cq *ibcq)
{
	return container_of(ibcq, struct vrdma_cq, ibcq);
}

static inline struct vrdma_pd *to_vpd(struct ib_pd *ibpd)
{
	return container_of(ibpd, struct vrdma_pd, ibpd);
}

static inline struct vrdma_qp *to_vqp(struct ib_qp *ibqp)
{
	return container_of(ibqp, struct vrdma_qp, ibqp);
}

static inline struct vrdma_srq *to_vsrq(struct ib_srq *ibsrq)
{
	return container_of(ibsrq, struct vrdma_srq, ibsrq);
}

static inline struct vrdma_mr *to_vmr(struct ib_mr *ibmr)
{
	return container_of(ibmr, struct vrdma_mr, ibmr);
}

static inline struct vrdma_ucontext *to_vucontext(struct ib_ucontext *ibucontext)
{
	return container_of(ibucontext, struct vrdma_ucontext, ibucontext);
}

static inline struct vrdma_ah *to_vah(struct ib_ah *ibah)
{
	return container_of(ibah, struct vrdma_ah, ibah);
}

int vrdma_register_ib_device(struct vrdma_dev *vrdev);
void vrdma_unregister_ib_device(struct vrdma_dev *vrdev);

#endif
