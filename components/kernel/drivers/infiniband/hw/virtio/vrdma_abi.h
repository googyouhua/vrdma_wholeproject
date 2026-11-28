// SPDX-License-Identifier: GPL-2.0 or BSD-3-Clause

/* Authors: Xiong Weimin <xiongweimin@kylinos.cn> */
/* Copyright 2020.kylinos.cn.All Rights Reserved.*/
#ifndef __VRDMA_ABI_H__
#define __VRDMA_ABI_H__

#include <linux/types.h>

#define VRDMA_ABI_VERSION 1

enum {
	VIRTIO_RDMA_NOTIFY_NOT = (0),
	VIRTIO_RDMA_NOTIFY_SOLICITED = (1 << 0),
	VIRTIO_RDMA_NOTIFY_NEXT_COMPLETION = (1 << 1)
};

/**
 * struct vrdma_cqe - Virtio-RDMA Completion Queue Entry (CQE)
 *
 * This structure represents a single completion entry in the Completion Queue (CQ).
 * It is written by the kernel driver (or directly by the backend via shared memory)
 * when a Work Request (WR) completes, and is read by userspace applications during
 * polling or event handling.
 *
 * The layout matches the semantics of `struct ib_wc` but is exposed to userspace
 * for zero-copy access. All fields use native byte order (little-endian assumed),
 * as virtio is inherently little-endian.
 *
 * @wr_id: User-provided WR identifier, copied from the original send/receive request.
 *         Used to correlate completions with outstanding operations.
 * @status: Completion status (e.g., IB_WC_SUCCESS, IB_WC_RETRY_EXCEEDED_ERR, etc.).
 *          See &enum ib_wc_status.
 * @opcode: Operation type that completed (e.g., IB_WC_SEND, IB_WC_RECV, IB_WC_RDMA_WRITE).
 *          See &enum ib_wc_opcode.
 * @vendor_err: Vendor-specific error code (if any). Typically 0 on success.
 * @byte_len: Number of bytes transferred in this operation.
 * @ex: Union containing additional data based on operation type:
 *      - @imm_data: Immediate data received in a SEND with immediate flag.
 *      - @invalidate_rkey: RKEY invalidated by an RDMA WRITE with invalidate.
 * @qp_num: Source QP number (for incoming completions, this is the remote QP).
 * @src_qp: Alias for @qp_num; kept for symmetry with IB core naming.
 * @wc_flags: Bitmask of completion flags (e.g., IB_WC_GRH, IB_WC_WITH_IMM, IB_WC_COMPLETION_TIMESTAMP).
 *            See &enum ib_wc_flags.
 * @pkey_index: Partition Key index used for this packet (local context).
 * @slid: Source LID (16-bit), valid only for IB transport if GRH not present.
 * @sl: Service Level (4 bits), extracted from the packet header.
 * @dlid_path_bits: Encodes either DLID path bits (in RoCE/IB) or switch path information.
 * @port_num: Physical port number on which the packet was received.
 *
 * Note:
 *   This structure is mapped into userspace via mmap() along with the CQ ring buffer.
 *   Applications poll this array for new completions without system calls.
 *
 * Memory Layout Example:
 *
 *     struct vrdma_cqe cq_ring[N];
 *
 *     while (polling) {
 *         struct vrdma_cqe *cqe = &cq_ring[head];
 *         if (cqe->status == VZ80_CQ_STATUS_EMPTY)
 *             break; // no more completions
 *
 *         process_completion(cqe);
 *         cqe->status = VZ80_CQ_STATUS_PROCESSED; // optional acknowledgment
 *         head = (head + 1) % N;
 *     }
 *
 * Alignment: Must be aligned to 8-byte boundary. Size: typically 64 bytes.
 */
struct vrdma_cqe {
	__u64	wr_id;			/* [out] User-defined WR ID */
	__u32	status;			/* [out] Status of the completed WR */
	__u32	opcode;			/* [out] Type of operation completed */
	__u32	vendor_err;		/* [out] Vendor-specific error code */
	__u32	byte_len;		/* [out] Number of bytes transferred */

	union {
		__u32	imm_data;		/* [out] Immediate data (if IBV_WC_WITH_IMM) */
		__u32	invalidate_rkey;	/* [out] RKEY invalidated (if IBV_WC_WITH_INVALIDATE) */
	} ex;

	__u32	qp_num;			/* [out] Remote QP number (source QP) */
	__u32	src_qp;			/* [out] Alias of qp_num for clarity */
	int	wc_flags;		/* [out] Flags (e.g., IB_WC_GRH, IB_WC_WITH_IMM) */

	__u16	pkey_index;		/* [out] P_Key index used */
	__u16	slid;			/* [out] Source LID (16-bit) */
	__u8	sl;			/* [out] Service Level */
	__u8	dlid_path_bits;		/* [out] DLID path bits / switch routing info */
	__u8	port_num;		/* [out] Port number where packet was received */
	__u8    reserved[3];		/* Pad to maintain 8-byte alignment */
};

/**
 * struct vrdma_create_cq_uresp - Response to userspace on CQ creation with mmap support
 * @offset: File offset to be used in mmap() for mapping the CQ and vring.
 *          Passed back from kernel via rdma_user_mmap_get_offset().
 *          Userspace does: mmap(0, size, PROT_READ, MAP_SHARED, fd, offset);
 * @cq_size: Total size of the mapped region, including:
 *           - CQ event ring (array of struct vrdma_cqe)
 *           - Virtqueue structure (descriptor table, available, used rings)
 *           Must be page-aligned.
 * @cq_phys_addr: Physical address of the CQ ring buffer (optional).
 *                May be used by userspace for debugging or memory inspection tools.
 * @used_off: Offset of the "used" ring within the virtqueue's memory layout.
 *            Calculated as: used_ring_addr - desc_table_addr.
 *            Allows userspace to directly map and read completions without syscalls.
 * @vq_size: Size of the entire virtqueue (including padding), page-aligned.
 *           Used by userspace to determine how much extra memory to map beyond CQ ring.
 * @num_cqe: Number of CQ entries (completion queue depth) allocated.
 *           Useful for bounds checking in userspace.
 * @num_cvqe: Number of completion virtqueue elements (i.e., size of vring).
 *            Corresponds to virtqueue_get_vring_size(vcq->vq->vq).
 *            Indicates how many completion events can be queued.
 *
 * This structure is passed from kernel to userspace via ib_copy_to_udata()
 * during CQ creation when a user context is provided. It enables zero-copy,
 * polling-based completion handling by allowing userspace to directly access:
 *   - The CQ event ring (for reading work completions)
 *   - The virtqueue used ring (to detect when device has posted new completions)
 *
 * Memory Layout After mmap():
 *
 *    +---------------------+
 *    | CQ Event Ring       |  <- Mapped at base addr
 *    | (num_cqe entries)   |
 *    +---------------------+
 *    | Virtqueue:          |
 *    |   - Desc Table      |
 *    |   - Available Ring  |
 *    |   - Used Ring       |  <- Accessed via (base + used_off)
 *    +---------------------+
 *
 * Example usage in userspace:
 *
 *   void *addr = mmap(NULL, uresp.cq_size, PROT_READ, MAP_SHARED,
 *                     ctx->cmd_fd, uresp.offset);
 *   struct vrdma_cqe *cqe_ring = addr;
 *   struct vring_used *used_ring = addr + uresp.used_off;
 */
struct vrdma_create_cq_uresp {
	__u64 offset;         /* mmap offset for userspace */
	__u64 cq_size;        /* total size to map (CQ + vring) */
	__u64 cq_phys_addr;   /* physical address of CQ ring (hint) */
	__u64 used_off;       /* offset to used ring inside vring */
	__u32 vq_size;        /* size of the virtqueue (aligned) */
	int num_cqe;          /* number of CQ entries */
	int num_cvqe;         /* number of completion VQ descriptors */
};

struct vrdma_alloc_pd_uresp {
    __u32 pdn;
};

/**
 * struct vrdma_create_qp_uresp - User response for QP creation in virtio-rdma
 * @sq_mmap_offset:     Offset to mmap the Send Queue (SQ) ring buffer
 * @sq_mmap_size:       Size of the SQ ring buffer available for mmap
 * @sq_db_addr:         Physical address (or token) for SQ doorbell register access
 * @svq_used_idx_off:   Offset within SQ mmap where used index is stored (polling support)
 * @svq_ring_size:      Number of entries in the backend's send virtqueue
 * @num_sq_wqes:        Maximum number of SQ WQEs this QP can post
 * @sq_head_idx:        Current head index in kernel's SQ ring (optional debug info)

 * @rq_mmap_offset:     Offset to mmap the Receive Queue (RQ) ring buffer
 * @rq_mmap_size:       Size of the RQ ring buffer available for mmap
 * @rq_db_addr:         Physical address (or token) for RQ doorbell register access
 * @rvq_used_idx_off:   Offset within RQ mmap where used index is stored
 * @rvq_ring_size:      Number of entries in the backend's receive virtqueue
 * @num_rq_wqes:        Maximum number of RQ WQEs this QP can post
 * @rq_head_idx:        Current head index in kernel's RQ ring

 * @notifier_size:      Size of mapped notification page for each QP queue
 * @sq_notifier_offset: Offset of the SQ notify register inside that page
 * @rq_notifier_offset: Offset of the RQ notify register inside that page
 * @qp_handle:          Unique identifier for this QP (qpn)
 *
 * This structure is passed back to userspace via `ib_copy_to_udata()`
 * during QP creation. It allows userspace to:
 *   - Map SQ/RQ rings into its address space
 *   - Access doorbells directly (if supported)
 *   - Poll for completion status via used index
 */
struct vrdma_create_qp_uresp {
	__u64 sq_mmap_offset;
	__u64 sq_mmap_size;
	__u64 sq_db_addr;
	__u64 svq_used_idx_off;
	__u32 svq_ring_size;
	__u32 num_sq_wqes;
    __u32 num_svqe;
	__u32 sq_head_idx;

	__u64 rq_mmap_offset;
	__u64 rq_mmap_size;
	__u64 rq_db_addr;
	__u64 rvq_used_idx_off;
	__u32 rvq_ring_size;
	__u32 num_rq_wqes;
    __u32 num_rvqe;
	__u32 rq_head_idx;

	__u32 notifier_size;
	__u32 sq_notifier_offset;
	__u32 rq_notifier_offset;

	__u32 qp_handle;
};

/**
 * struct vrdma_av - Address Vector for Virtio-RDMA QP routing
 *
 * An Address Vector (AV) contains L2/L3 network path information used to
 * route packets from a UD or RC QP to a remote destination. It is analogous
 * to InfiniBand's AV structure in user verbs.
 *
 * All fields use fixed-width types for ABI stability across architectures.
 */
struct vrdma_av {
	__u32 port:8;			/* Physical port index (1-based) */
	__u32 pdn:8;			/* Port DN (Delivery Notification) handle or VPORT ID */
	__u32 sl_tclass_flowlabel:16;	/* Combined SL (4), TClass (8), Flow Label (20) */

	__u8 dgid[16];			/* Destination Global Identifier (GID), big-endian */

	__u8 gid_index;			/* Outbound GID table index (for source GID selection) */
	__u8 stat_rate;			/* Static rate control (enum ibv_rate) */
	__u8 hop_limit;			/* IPv6-style hop limit / TTL */
	__u8 dmac[6];			/* Destination MAC address (for L2 forwarding) */

	__u8 reserved[6];		/* Reserved for future use / alignment padding */
};

struct vrdma_sge {
    __u64 addr;
    __u32 length;
    __u32 lkey;
};

struct vrdma_cmd_post_recv {
	__u32 qpn;
	__u32 num_sge;
	__u64 wr_id;
	struct ib_sge *sge_list;
};

/**
 * struct vrdma_create_srq_uresp - User response for SRQ creation
 * @srq_handle: Backend handle identifying this SRQ (srqn). Userspace
 *		posts receive buffers with POST_SRQ_RECV; no direct ring
 *		mmap is needed because SRQ buffers are consumed from the
 *		shared backend queue.
 * @max_wr: Granted maximum number of outstanding receive WRs.
 * @max_sge: Granted maximum SGEs per receive WR.
 *
 * Passed back via ib_copy_to_udata() during SRQ creation.
 */
struct vrdma_create_srq_uresp {
	__u32 srq_handle;
	__u32 max_wr;
	__u32 max_sge;
};

/**
 * struct vrdma_cmd_post_send - User-space command to post a Send WQE
 *
 * This structure is passed from userspace via ioctl (e.g., WRITE on uverbs char dev)
 * to request posting one or more work queue entries (WQEs) on the Send Queue (SQ).
 * It mirrors the semantics of `ibv_post_send()` in libibverbs.
 *
 * All fields use fixed-size types for ABI stability across architectures.
 */
struct vrdma_cmd_post_send {
	union {
		/* Length of sg_list */
		__le32 num_sge;
		/* Length of inline data */
		__le16 inline_len;
	};
	/* Flags of the WR properties */
	__u8 send_flags;
	/* WR opcode, enum virtio_ib_wr_opcode */
	__u32 opcode;
	/* User defined WR ID */
	__le64 wr_id;	
#define VIRTIO_IB_SEND_FENCE        (1 << 0)
#define VIRTIO_IB_SEND_SIGNALED     (1 << 1)
#define VIRTIO_IB_SEND_SOLICITED    (1 << 2)
#define VIRTIO_IB_SEND_INLINE       (1 << 3)
	/* Immediate data (in network byte order) to send */
	__le32 imm_data;
    union {
        __le32 imm_data;
        __u32 invalidate_rkey;
    } ex;	
	union {
		struct {
			/* Start address of remote memory buffer */
			__le64 remote_addr;
			/* Key of the remote MR */
			__le32 rkey;
		} rdma;
        struct {
            __u64 remote_addr;
            __u64 compare_add;
            __u64 swap;
            __u32 rkey;
        } atomic;		
		struct {
			/* Index of the destination QP */
			__le32 remote_qpn;
			/* Q_Key of the destination QP */
			__le32 remote_qkey;
			struct vrdma_av av;
		} ud;
        struct {
            __u32 mrn;
            __u32 key;
            int access;
        } reg;		
		/* Reserved for future */
		__le64 reserved[4];
	} wr;
	/* Inline data */
	//__u8 inline_data[512];
	/* Reserved for future */
	__le32 reserved2[3];
	/* Scatter/gather list */
	struct vrdma_sge sg_list[];
};

#endif
