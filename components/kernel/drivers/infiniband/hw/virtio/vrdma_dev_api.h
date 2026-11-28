// SPDX-License-Identifier: GPL-2.0 or BSD-3-Clause

/* Authors: Xiong Weimin <xiongweimin@kylinos.cn> */
/* Copyright 2020.kylinos.cn.All Rights Reserved.*/

#ifndef __VRDMA_DEV_API_H__
#define __VRDMA_DEV_API_H__

#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/u64_stats_sync.h>
#include <net/xdp.h>
#include <rdma/ib_verbs.h>

#include <rdma/vrdma_abi.h>

#include "vrdma_ib.h"

/**
 * struct vrdma_config - Virtio RDMA device configuration
 *
 * This structure is mapped from the virtio device's configuration space and
 * describes the capabilities and attributes of the host RDMA device.
 * All fields are in little-endian byte order (__le* types).
 */
struct vrdma_config {
	__le32		phys_port_cnt;			/* Number of physical ports */

	__le64		sys_image_guid;			/* System image GUID */
	__le32		vendor_id;				/* Vendor ID (PCI-style) */
	__le32		vendor_part_id;			/* Vendor part/device ID */
	__le32		hw_ver;					/* Hardware version */
	__le64		max_mr_size;			/* Maximum memory region size */
	__le64		page_size_cap;			/* Supported page sizes bitmask */
	__le32		max_qp;					/* Max number of queue pairs */
	__le32		max_qp_wr;				/* Max outstanding WRs per QP */
	__le64		device_cap_flags;		/* Device capability flags (&enum ib_device_cap_flags) */
	__le32		max_send_sge;			/* Max SGEs in a SEND WR */
	__le32		max_recv_sge;			/* Max SGEs in a RECV WR */
	__le32		max_sge_rd;				/* Max SGEs in an RDMA READ/ATOMIC WR */
	__le32		max_cq;					/* Max number of completion queues */
	__le32		max_cqe;				/* Max entries per CQ */
	__le32		max_mr;					/* Max number of memory regions */
	__le32		max_pd;					/* Max number of protection domains */
	__le32		max_qp_rd_atom;			/* Max RDMA read atoms per QP */
	__le32		max_res_rd_atom;		/* Total RDMA read atoms system-wide */
	__le32		max_qp_init_rd_atom;	/* Max init RD atoms per QP */
	__le32		atomic_cap;				/* Atomic operations support level */
	__le32		max_mw;					/* Max number of memory windows */
	__le32		max_mcast_grp;			/* Max multicast groups */
	__le32		max_mcast_qp_attach;	/* Max QPs that can attach to one mcast group */
	__le32		max_total_mcast_qp_attach;/* Total mcast attachments allowed */
	__le32		max_ah;					/* Max address handles */
	__le32		max_fast_reg_page_list_len;/* Max pages in a fast registration request */
	__le32		max_pi_fast_reg_page_list_len;/* Max PI (protection info) pages */
	__le16		max_pkeys;				/* Max P_Key table entries */
	__u8		local_ca_ack_delay;		/* Local CA ACK delay (usec, encoded as log scale) */

	__u8		reserved_tail[64];		/* [8..11]=le32 num_data_queues */
};

/**
 * enum vrdma_ctrl_cmd - Virtio RDMA verbs control commands
 *
 * These commands are sent from the guest driver to the host over a control virtqueue
 * (cvq) to manage RDMA resources such as CQs, QPs, MRs, etc.
 *
 * @VIRTIO_RDMA_CMD_ILLEGAL: Invalid or uninitialized command (must be 0)
 * @VIRTIO_RDMA_CMD_QUERY_PORT: Query port attributes (e.g., state, MTU, GID caps)
 * @VIRTIO_RDMA_CMD_CREATE_CQ: Create a Completion Queue (CQ)
 * @VIRTIO_RDMA_CMD_DESTROY_CQ: Destroy an existing CQ
 * @VIRTIO_RDMA_CMD_CREATE_PD: Create a Protection Domain (PD)
 * @VIRTIO_RDMA_CMD_DESTROY_PD: Destroy a PD
 * @VIRTIO_RDMA_CMD_GET_DMA_MR: Get a DMA memory region (uncached, single-region MR)
 * @VIRTIO_RDMA_CMD_CREATE_MR: Create a Memory Region (MR) with access flags
 * @VIRTIO_RDMA_CMD_MAP_MR_SG: Map scatter-gather list into an MR (for fast registration)
 * @VIRTIO_RDMA_CMD_REG_USER_MR: Register user-space memory with IOVA
 * @VIRTIO_RDMA_CMD_DEREG_MR: Deregister and destroy an MR
 * @VIRTIO_RDMA_CMD_CREATE_QP: Create a Queue Pair (QP)
 * @VIRTIO_RDMA_CMD_MODIFY_QP: Modify QP state (e.g., RESET → INIT → RTR → RTS)
 * @VIRTIO_RDMA_CMD_QUERY_QP: Retrieve current QP attributes
 * @VIRTIO_RDMA_CMD_DESTROY_QP: Destroy a QP
 * @VIRTIO_RDMA_CMD_QUERY_PKEY: Fetch P_Key table entry at given index
 * @VIRTIO_RDMA_CMD_ADD_GID: Add a GID (Global Identifier) to the port
 * @VIRTIO_RDMA_CMD_DEL_GID: Remove a GID from the port
 * @VIRTIO_RDMA_CMD_REQ_NOTIFY_CQ: Request interrupt on CQ event (equivalent to req_notify_cq())
 *
 * All commands are issued via the control virtqueue (cvq), and responses use
 * the same command number with a success/failure status.
 */
enum vrdma_verbs_cmd {
	VIRTIO_RDMA_CMD_ILLEGAL = 0,

	VIRTIO_RDMA_CMD_QUERY_PORT,
	VIRTIO_RDMA_CMD_CREATE_CQ,
	VIRTIO_RDMA_CMD_DESTROY_CQ,
	VIRTIO_RDMA_CMD_CREATE_PD,
	VIRTIO_RDMA_CMD_DESTROY_PD,
	VIRTIO_RDMA_CMD_GET_DMA_MR,
	VIRTIO_RDMA_CMD_CREATE_MR,
	VIRTIO_RDMA_CMD_MAP_MR_SG,
	VIRTIO_RDMA_CMD_REG_USER_MR,
	VIRTIO_RDMA_CMD_DEREG_MR,
	VIRTIO_RDMA_CMD_CREATE_QP,
	VIRTIO_RDMA_CMD_MODIFY_QP,
	VIRTIO_RDMA_CMD_QUERY_QP,
	VIRTIO_RDMA_CMD_DESTROY_QP,
	VIRTIO_RDMA_CMD_QUERY_PKEY,
	VIRTIO_RDMA_CMD_ADD_GID,
	VIRTIO_RDMA_CMD_DEL_GID,
	VIRTIO_RDMA_CMD_REQ_NOTIFY_CQ,
	VIRTIO_RDMA_CMD_CREATE_SRQ,
	VIRTIO_RDMA_CMD_MODIFY_SRQ,
	VIRTIO_RDMA_CMD_QUERY_SRQ,
	VIRTIO_RDMA_CMD_DESTROY_SRQ,
	VIRTIO_RDMA_CMD_POST_SRQ_RECV,
};

struct vrdma_cmd_query_port {
	u32 port;
};

struct vrdma_cmd_create_cq {
	u32 cqe;
};

struct vrdma_rsp_create_cq {
	u32 cqn;
};

/*
 * Extended responses for userspace objects. The backend classifies a QP/CQ
 * as userspace vs kernel-internal by response length (out_len thresholds:
 * QP > 32 bytes, CQ > 8 bytes), which selects the WQE ABI used to parse
 * its queues. Kernel-internal objects keep the minimal response.
 */
struct vrdma_rsp_create_cq_user {
	u32 cqn;
	__u8 reserved[60];
};

struct vrdma_cmd_destroy_cq {
	u32 cqn;
};

struct vrdma_rsp_create_pd {
	__u32 pdn;
};

struct vrdma_cmd_destroy_pd {
	__u32 pdn;
};

struct vrdma_cmd_create_qp {
    __u32 pdn;
    __u8 qp_type;
	__u8 sq_sig_type;
    __u32 max_send_wr;
    __u32 max_send_sge;
    __u32 send_cqn;
    __u32 max_recv_wr;
    __u32 max_recv_sge;
    __u32 recv_cqn;

	__u32 max_inline_data;

	/*
	 * Shared Receive Queue binding. Zero for a QP with a private
	 * receive queue (legacy behaviour, unchanged). Non-zero is_srq
	 * means the QP consumes buffers from the SRQ identified by
	 * srq_handle, so max_recv_wr/max_recv_sge are ignored by the
	 * backend; multiple QPs may reference the same srq_handle.
	 *
	 * Appended at the end so older backends (smaller in_len) keep
	 * working: a short CREATE_QP is treated as is_srq == 0.
	 */
	__u8 is_srq;
	__u8 reserved[3];
	__u32 srq_handle;
};

struct vrdma_rsp_create_qp {
	__u32 qpn;
};

/* See vrdma_rsp_create_cq_user above: userspace QPs need > 32 bytes. */
struct vrdma_rsp_create_qp_user {
	__u32 qpn;
	__u8 reserved[60];
};

struct vrdma_cmd_destroy_qp {
    __u32 qpn;
};

struct vrdma_cmd_get_dma_mr {
	__u32 pdn;
	__u32 access_flags;
};

struct vrdma_rsp_get_dma_mr {
	__u32 mrn;
	__u32 lkey;
	__u32 rkey;
};

struct vrdma_cmd_create_mr {
	__u32 pdn;
	__u32 access_flags;

	__u32 max_num_sg;
};

struct vrdma_rsp_create_mr {
	__u32 mrn;
	__u32 lkey;
	__u32 rkey;
};

struct vrdma_cmd_dereg_mr {
    __u32 mrn;
};

struct vrdma_cmd_add_gid {
	__u8 gid[16];
	__u32 gid_type;
	__u16 index;
	__u32 port_num;
};

struct vrdma_cmd_del_gid {
	__u16 index;
	__u32 port_num;
};

struct vrdma_cmd_map_mr_sg {
	__u32 mrn;
	__u32 npages;
	__u64 start;
	__u64 length;

	__u64 pages;
};

struct vrdma_rsp_map_mr_sg {
	__u32 npages;
};

struct vrdma_cmd_modify_qp {
    __u32 qpn;
    __u32 attr_mask;
    struct vrdma_qp_attr attrs;
};

struct vrdma_rsp_modify_qp {
    __u32 qpn;
};

struct vrdma_cmd_query_pkey {
	__u32 port;
	__u16 index;
};

struct vrdma_rsp_query_pkey {
	__u16 pkey;
};

struct vrdma_cmd_query_qp {
	__u32 qpn;
	__u32 attr_mask;
};

struct vrdma_rsp_query_qp {
	struct vrdma_qp_attr attr;
};

struct vrdma_cmd_req_notify {
	__u32 cqn;
	__u32 flags;
};

/*
 * Shared Receive Queue (SRQ) verbs. Layout mirrors the QEMU
 * rdma_rm_alloc_srq() reference backend (pd, max_wr, max_sge,
 * srq_limit) and the DPDK vhost backend software emulation.
 */

/* Default SRQ limits advertised when the host config carries no SRQ fields. */
#define VRDMA_DEFAULT_MAX_SRQ		512
#define VRDMA_DEFAULT_MAX_SRQ_WR	512
#define VRDMA_DEFAULT_MAX_SRQ_SGE	1

/* Reserved-tail offsets (see vrdma_config.reserved_tail) for SRQ caps. */
#define VRDMA_CFG_SRQ_MAX_SRQ_OFF	12
#define VRDMA_CFG_SRQ_MAX_WR_OFF	16
#define VRDMA_CFG_SRQ_MAX_SGE_OFF	20

struct vrdma_cmd_create_srq {
	__u32 pdn;
	__u32 max_wr;
	__u32 max_sge;
	__u32 srq_limit;
};

struct vrdma_rsp_create_srq {
	__u32 srqn;
};

struct vrdma_cmd_modify_srq {
	__u32 srqn;
	__u32 attr_mask;
	__u32 max_wr;
	__u32 srq_limit;
};

struct vrdma_rsp_modify_srq {
	__u32 srqn;
};

struct vrdma_cmd_query_srq {
	__u32 srqn;
};

struct vrdma_rsp_query_srq {
	__u32 max_wr;
	__u32 max_sge;
	__u32 srq_limit;
};

struct vrdma_cmd_destroy_srq {
	__u32 srqn;
};

/*
 * Post buffers to an SRQ. The SGEs follow the fixed header inline
 * (num_sge entries of struct vrdma_sge) so a single control message
 * carries the whole receive WR.
 */
struct vrdma_cmd_post_srq_recv {
	__u32 srqn;
	__u32 num_sge;
	__u64 wr_id;
	struct vrdma_sge sge[];
};

struct vrdma_rsp_req_notify {
	__u32 missed;
};

struct vrdma_cmd_reg_user_mr {
	__u32 pdn;
	__u32 access_flags;
	__u64 start;
	__u64 length;
	__u64 virt_addr;

	__u64 pages;
	__u32 npages;
};

struct vrdma_rsp_reg_user_mr {
	__u32 mrn;
	__u32 lkey;
	__u32 rkey;
};

#define VRDMA_CTRL_OK	0
#define VRDMA_CTRL_ERR	1

/**
 * struct verbs_ctrl_buf - Control buffer command/status structure
 * @cmd: Command code from driver to host (VRDMA_VQ_CTRL_*).
 * @status: Status returned by host (0 = success, non-zero = error).
 *
 * Used in control virtqueue for configuration operations.
 */
struct verbs_ctrl_buf {
	u8 cmd;
	u8 status;
} __packed;

struct scatterlist;
struct vrdma_dev;
struct ib_cq_init_attr;
struct ib_qp_init_attr;
struct uverbs_attr_bundle;

void ib_qp_cap_to_vrdma(struct vrdma_qp_cap *dst,
			const struct ib_qp_cap *src);
void ib_global_route_to_vrdma(struct vrdma_global_route *dst,
			      const struct ib_global_route *src);
void rdma_ah_attr_to_vrdma(struct vrdma_ah_attr *dst,
			   const struct rdma_ah_attr *src);
void vrdma_to_ib_global_route(struct ib_global_route *dst,
			      const struct vrdma_global_route *src);
void vrdma_to_ib_qp_cap(struct ib_qp_cap *dst,
			const struct vrdma_qp_cap *src);
void vrdma_to_rdma_ah_attr(struct rdma_ah_attr *dst,
			   const struct vrdma_ah_attr *src);

int vrdma_exec_verbs_cmd(struct vrdma_dev *vrdev, int verbs_cmd,
			 struct scatterlist *verbs_in,
			 struct scatterlist *verbs_out);

int vrdma_port_immutable(struct ib_device *ibdev, u32 port_num,
			 struct ib_port_immutable *immutable);
int vrdma_query_device(struct ib_device *ibdev,
		       struct ib_device_attr *ib_dev_attr,
		       struct ib_udata *udata);
int vrdma_query_port(struct ib_device *ibdev, u32 port,
		     struct ib_port_attr *props);
int vrdma_query_gid(struct ib_device *ibdev, u32 port_num, int index,
		    union ib_gid *gid);
struct net_device *vrdma_get_netdev(struct ib_device *ibdev,
				    u32 port_num);

int vrdma_create_cq(struct ib_cq *ibcq,
		    const struct ib_cq_init_attr *attr,
		    struct uverbs_attr_bundle *attr_bundle);
int vrdma_destroy_cq(struct ib_cq *cq, struct ib_udata *udata);
int vrdma_alloc_pd(struct ib_pd *ibpd, struct ib_udata *udata);
int vrdma_dealloc_pd(struct ib_pd *ibpd, struct ib_udata *udata);
int vrdma_create_qp(struct ib_qp *ibqp, struct ib_qp_init_attr *attr,
		    struct ib_udata *udata);
int vrdma_destroy_qp(struct ib_qp *ibqp, struct ib_udata *udata);
int vrdma_create_srq(struct ib_srq *ibsrq, struct ib_srq_init_attr *attr,
		     struct ib_udata *udata);
int vrdma_modify_srq(struct ib_srq *ibsrq, struct ib_srq_attr *attr,
		     enum ib_srq_attr_mask attr_mask, struct ib_udata *udata);
int vrdma_query_srq(struct ib_srq *ibsrq, struct ib_srq_attr *attr);
int vrdma_destroy_srq(struct ib_srq *ibsrq, struct ib_udata *udata);
int vrdma_post_srq_recv(struct ib_srq *ibsrq, const struct ib_recv_wr *wr,
			const struct ib_recv_wr **bad_wr);
int vrdma_modify_port(struct ib_device *ibdev, u32 port, int mask,
		      struct ib_port_modify *props);
int vrdma_modify_qp(struct ib_qp *ibqp, struct ib_qp_attr *attr,
		    int attr_mask, struct ib_udata *udata);
int vrdma_query_pkey(struct ib_device *ibdev, u32 port, u16 index, u16 *pkey);
int vrdma_query_qp(struct ib_qp *ibqp, struct ib_qp_attr *attr,
		   int attr_mask, struct ib_qp_init_attr *init_attr);
int vrdma_req_notify_cq(struct ib_cq *ibcq, enum ib_cq_notify_flags flags);
int vrdma_poll_cq(struct ib_cq *ibcq, int num_entries, struct ib_wc *wc);
int vrdma_post_recv(struct ib_qp *ibqp, const struct ib_recv_wr *wr,
		    const struct ib_recv_wr **bad_wr);
int vrdma_post_send(struct ib_qp *ibqp, const struct ib_send_wr *wr,
		    const struct ib_send_wr **bad_wr);
struct ib_mr *vrdma_get_dma_mr(struct ib_pd *pd, int flags);
struct ib_mr *vrdma_alloc_mr(struct ib_pd *pd,
			     enum ib_mr_type mr_type, u32 max_num_sg);
int vrdma_dereg_mr(struct ib_mr *ibmr, struct ib_udata *udata);
struct ib_mr *vrdma_reg_user_mr(struct ib_pd *pd, u64 start,
				u64 length, u64 virt_addr,
				int access_flags, struct ib_udata *udata);
int vrdma_add_gid(const struct ib_gid_attr *attr, void **context);
int vrdma_del_gid(const struct ib_gid_attr *attr, void **context);
int vrdma_alloc_ucontext(struct ib_ucontext *uctx, struct ib_udata *udata);
void vrdma_dealloc_ucontext(struct ib_ucontext *ibcontext);
int vrdma_create_ah(struct ib_ah *ibah,
		    struct rdma_ah_init_attr *init_attr,
		    struct ib_udata *udata);
int vrdma_destroy_ah(struct ib_ah *ibah, u32 flags);
void vrdma_get_fw_ver_str(struct ib_device *device, char *str);
enum rdma_link_layer vrdma_port_link_layer(struct ib_device *ibdev,
					   u32 port);
int vrdma_map_mr_sg(struct ib_mr *ibmr, struct scatterlist *sg,
		    int sg_nents, unsigned int *sg_offset);

/**
 * struct vrdma_sq_stats - Statistics for a send queue (transmit path)
 * @syncp: Synchronization point for 64-bit stats on 32-bit CPUs.
 * @packets: Number of packets transmitted.
 * @bytes: Total number of bytes transmitted.
 * @xdp_tx: Number of XDP frames sent via XDP_TX action.
 * @xdp_tx_drops: Dropped due to ring full or mapping failure.
 * @kicks: Number of times the TX virtqueue was kicked.
 * @tx_timeouts: Number of transmit timeouts detected.
 */
struct vrdma_sq_stats {
	struct u64_stats_sync syncp;
	u64 packets;
	u64 bytes;
	u64 xdp_tx;
	u64 xdp_tx_drops;
	u64 kicks;
	u64 tx_timeouts;
};

/**
 * struct vrdma_rq_stats - Statistics for a receive queue (receive path)
 * @syncp: Synchronization point for 64-bit stats on 32-bit CPUs.
 * @packets: Number of packets received.
 * @bytes: Total number of bytes received.
 * @drops: Packet drops due to no available buffers.
 * @xdp_packets: Number of packets processed by XDP.
 * @xdp_tx: Packets sent back via XDP_TX.
 * @xdp_redirects: Packets redirected via XDP_REDIRECT.
 * @xdp_drops: Packets dropped via XDP_DROP or mapping failure.
 * @kicks: Number of times RQ was kicked after refill.
 */
struct vrdma_rq_stats {
	struct u64_stats_sync syncp;
	u64 packets;
	u64 bytes;
	u64 drops;
	u64 xdp_packets;
	u64 xdp_tx;
	u64 xdp_redirects;
	u64 xdp_drops;
	u64 kicks;
};

/* EWMA: Exponentially Weighted Moving Average for RX packet length */
DECLARE_EWMA(pkt_len, 0, 64) /* weight=0, factor=64 */

/**
 * struct vrdma_send_queue - Internal representation of a TX virtqueue
 * @vq: The associated virtqueue for sending packets.
 * @sg: Scatterlist used per transmission (header + linear data + frags).
 * @name: Human-readable name (e.g., "output.0").
 * @stats: Transmit statistics under NAPI protection.
 * @napi: NAPI context for interrupt moderation and polling.
 * @reset: True if SQ is undergoing reset/recovery.
 *
 * One per transmit queue pair. Runs in NAPI poll context during congestion.
 */
struct vrdma_send_queue {
	struct virtqueue *vq;
	struct scatterlist sg[MAX_SKB_FRAGS + 2];
	char name[16];

	struct vrdma_sq_stats stats;
	struct napi_struct napi;

	bool reset;
} __aligned(64);

/**
 * struct vrdma_receive_queue - Internal representation of an RX virtqueue
 * @vq: The associated virtqueue for receiving packets.
 * @napi: NAPI instance for batched processing of incoming packets.
 * @xdp_prog: Current XDP BPF program (protected by RCU).
 * @stats: Receive-side statistics.
 * @pages: Linked list of pages used as packet buffers (via page->private).
 * @mrg_avg_pkt_len: EWMA of packet length for mergeable buffer sizing.
 * @alloc_frag: Page fragment allocator for non-mergeable case.
 * @sg: Scatterlist used during RX submission.
 * @min_buf_len: Minimum buffer size when using mergeable RX.
 * @name: Human-readable name (e.g., "input.0").
 * @xdp_rxq: Metadata for XDP frame reception (used with xdp_do_flush_map()).
 *
 * Maintains state for receiving packets from the host.
 */
struct vrdma_receive_queue {
	struct virtqueue *vq;
	struct napi_struct napi;
	struct bpf_prog __rcu *xdp_prog;
	struct vrdma_rq_stats stats;

	struct page *pages;
	struct ewma_pkt_len mrg_avg_pkt_len;
	struct page_frag alloc_frag;

	struct scatterlist sg[MAX_SKB_FRAGS + 2];
	unsigned int min_buf_len;
	char name[16];

	struct xdp_rxq_info xdp_rxq;
} __aligned(64);

/**
 * struct vrdma_info - Main device private data structure
 * @vdev: Virtio device backing this interface.
 * @cvq: Control virtqueue (optional, if feature bit set).
 * @dev: Net device registered to kernel networking stack.
 * @sq: Array of send queues (size = curr_queue_pairs).
 * @rq: Array of receive queues (size = curr_queue_pairs).
 * @status: Current device status (from config space).
 * @max_queue_pairs: Maximum number of queue pairs supported by host.
 * @curr_queue_pairs: Currently active queue pairs.
 * @xdp_queue_pairs: Number of queue pairs dedicated to XDP processing.
 * @xdp_enabled: Whether XDP is currently active.
 * @big_packets: Host supports jumbo frames / large MTU.
 * @big_packets_num_skbfrags: Max SG entries allocated for big packets.
 * @mergeable_rx_bufs: Host can merge multiple RX buffers into one SKB.
 * @has_rss: Host supports RSS (Receive Side Scaling).
 * @has_rss_hash_report: Host provides hash value and type in RX header.
 * @rss_key_size: Size of RSS key in bytes.
 * @rss_indir_table_size: Size of indirection table.
 * @rss_hash_types_supported: Bitmap of supported hash types (TCPV4, UDP6, etc).
 * @rss_hash_types_saved: User-configured hash types enabled.
 * @has_cvq: True if control virtqueue is present.
 * @any_header_sg: Host allows splitting headers across SG elements.
 * @hdr_len: Size of the transport header (virtio_net_hdr + optional metadata).
 * @refill: Work item for delayed RX ring refill under memory pressure.
 * @refill_enabled: Whether delayed refill mechanism is active.
 * @refill_lock: Spinlock protecting access to refill_enabled.
 * @config_work: Work item for handling config space changes (e.g., link up/down).
 * @affinity_hint_set: Whether affinity hints are applied to VQ interrupts.
 * @node: CPU hotplug notifier node for online events.
 * @node_dead: CPU hotplug notifier node for dead events.
 * @ctrl: Pre-allocated control buffer for synchronous CVQ commands.
 * @duplex: Current duplex setting (from ethtool).
 * @speed: Current link speed (from ethtool).
 * @tx_usecs: Interrupt coalescing: TX timer in microseconds.
 * @rx_usecs: Interrupt coalescing: RX timer in microseconds.
 * @tx_max_packets: Interrupt coalescing: max packets before IRQ.
 * @rx_max_packets: Interrupt coalescing: max packets before IRQ.
 * @guest_offloads: Currently negotiated offload features.
 * @guest_offloads_capable: Offload capabilities reported by host.
 * @failover: Failover handle if STANDBY feature is enabled.
 *
 * This structure holds all per-device state for the vrdma driver.
 */
struct vrdma_info {
	struct virtio_device *vdev;
	struct virtqueue *cvq;
	struct net_device *dev;
	struct vrdma_send_queue *sq;
	struct vrdma_receive_queue *rq;

	unsigned int status;

	u16 max_queue_pairs;
	u16 curr_queue_pairs;
	u16 xdp_queue_pairs;
	bool xdp_enabled;

	bool big_packets;
	unsigned int big_packets_num_skbfrags;
	bool mergeable_rx_bufs;

	bool has_rss;
	bool has_rss_hash_report;
	u8 rss_key_size;
	u16 rss_indir_table_size;
	u32 rss_hash_types_supported;
	u32 rss_hash_types_saved;

	bool has_cvq;
	bool any_header_sg;
	u8 hdr_len;

	struct delayed_work refill;
	bool refill_enabled;
	spinlock_t refill_lock;

	struct work_struct config_work;
	bool affinity_hint_set;

	struct hlist_node node;
	struct hlist_node node_dead;

	void *ctrl; /* use flexible array later if needed */

	/* Ethtool settings */
	u8 duplex;
	u32 speed;

	/* Interrupt coalescing */
	u32 tx_usecs;
	u32 rx_usecs;
	u32 tx_max_packets;
	u32 rx_max_packets;

	unsigned long guest_offloads;
	unsigned long guest_offloads_capable;

#ifdef CONFIG_NET_FAILOVER
	struct failover *failover;
#endif
} __aligned(64);


#endif
