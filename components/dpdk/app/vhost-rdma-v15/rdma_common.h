/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef VRDMA_COMMON_H
#define VRDMA_COMMON_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/uio.h>

#include <rte_common.h>
#include <rte_byteorder.h>
#include <rte_vhost.h>

#include <linux/virtio_ring.h>

/* DPDK exposes VHOST_MEMORY_MAX_NREGIONS internally; provide a fallback. */
#ifndef RTE_VHOST_MEMORY_MAX_NREGIONS
#define RTE_VHOST_MEMORY_MAX_NREGIONS 8
#endif

struct rte_device;
struct vrdma_dev;

#ifndef VIRTIO_F_NOTIFY_ON_EMPTY
#define VIRTIO_F_NOTIFY_ON_EMPTY 24
#endif

#define VRDMA_MAX_QP          16
#define VRDMA_MAX_CQ          32
#define VRDMA_MAX_PD          64
#define VRDMA_MAX_MR          512
#define VRDMA_MAX_AH          128
#define VRDMA_MAX_GID         16
#define VRDMA_MAX_SRQ         32

/* QEMU requests 256 vqs; keep arrays sized for that while using a subset. */
#define VRDMA_MAX_VQS         256
#define VRDMA_USED_VQS        (1 + VRDMA_MAX_CQ + 2 * VRDMA_MAX_QP)

#ifndef VIRTIO_ID_RDMA
#define VIRTIO_ID_RDMA        42
#endif

#define VRDMA_CTRL_VQ_ID 0
#define VRDMA_CQ_VQ_BASE 1
#define VRDMA_SQ_VQ_BASE (VRDMA_CQ_VQ_BASE + VRDMA_MAX_CQ)
#define VRDMA_RQ_VQ_BASE (VRDMA_SQ_VQ_BASE + 1)

#define VRDMA_MAX_SGE 16

#define VRDMA_CTRL_OK  0
#define VRDMA_CTRL_ERR 1

#define VRDMA_PAGE_SHIFT 12
#define VRDMA_PAGE_SIZE  (1UL << VRDMA_PAGE_SHIFT)

#define VRDMA_QP_ABI_UNKNOWN 0
#define VRDMA_QP_ABI_USER    1
#define VRDMA_QP_ABI_KERNEL  2

/* QP states (match ib_verbs.h) */
#define VRDMA_QPS_RESET 0
#define VRDMA_QPS_INIT  1
#define VRDMA_QPS_RTR   2
#define VRDMA_QPS_RTS   3
#define VRDMA_QPS_SQD   4
#define VRDMA_QPS_SQE   5
#define VRDMA_QPS_ERR   6

/* IB access flags (match verbs.h) */
#define VRDMA_ACCESS_LOCAL_WRITE   (1 << 0)
#define VRDMA_ACCESS_REMOTE_WRITE  (1 << 1)
#define VRDMA_ACCESS_REMOTE_READ   (1 << 2)
#define VRDMA_ACCESS_REMOTE_ATOMIC (1 << 3)

/* IBV WC opcodes (subset). */
#define VRDMA_WC_SEND               0
#define VRDMA_WC_RDMA_WRITE         1
#define VRDMA_WC_RDMA_READ          2
#define VRDMA_WC_COMP_SWAP          3
#define VRDMA_WC_FETCH_ADD          4
#define VRDMA_WC_LOCAL_INV          6
#define VRDMA_WC_RECV               (1 << 7)
#define VRDMA_WC_RECV_RDMA_WITH_IMM (VRDMA_WC_RECV + 1)

/* IBV WC flags (subset). */
#define VRDMA_WC_WITH_IMM       (1 << 1)
#define VRDMA_WC_WITH_INV       (1 << 3)

/* SEND flags (kernel ABI) */
#define VRDMA_SEND_FENCE      (1 << 0)
#define VRDMA_SEND_SIGNALED   (1 << 1)
#define VRDMA_SEND_SOLICITED  (1 << 2)
#define VRDMA_SEND_INLINE     (1 << 3)

#define VRDMA_MAX_INLINE      1024

#define VRDMA_CFG_F_PAIRED_NETDEV_MAC_VALID 0x1
#define VRDMA_CFG_RESERVED_PAIRED_MAC_OFF   0
#define VRDMA_CFG_RESERVED_PAIRED_FLAGS_OFF 6
/* le32 in virtio_rdma_config.reserved[8..11]; 0 = legacy per-QP VQ pairs */
#define VRDMA_CFG_NUM_DATA_QUEUES_OFF       8
#define VRDMA_CFG_LEGACY_DATA_QUEUES        0
#define VRDMA_MAX_DATA_WORKERS              2

/* Fabric messages */
#define VRDMA_FABRIC_MAX_DATA (1024 * 1024)
/*
 * Fabric payload iov building is independent from the guest WR SGE limit.
 * A single guest SGE may span many discontiguous 4K pages once the payload
 * exceeds 64K, so size the transport-side iov limit for the full 1MB message.
 */
#define VRDMA_FABRIC_IOV_MAX  (1024 * 1024 / (1 << VRDMA_PAGE_SHIFT))

enum vrdma_fabric_msg_type {
	VRDMA_FABRIC_MSG_HELLO = 1,
	VRDMA_FABRIC_MSG_QP_REG,
	VRDMA_FABRIC_MSG_QP_UNREG,
	VRDMA_FABRIC_MSG_MEMTABLE,
	VRDMA_FABRIC_MSG_GID_REG,
	VRDMA_FABRIC_MSG_GID_UNREG,
	VRDMA_FABRIC_MSG_MR_REG,
	VRDMA_FABRIC_MSG_MR_UNREG,
	VRDMA_FABRIC_MSG_WR,
	VRDMA_FABRIC_MSG_WR_RESP,
};

struct vrdma_fabric_msg_hdr {
	uint32_t type;
	uint32_t len;
	int32_t src_backend;
	int32_t dst_backend;
	uint32_t flags;
	uint64_t req_id;
} __rte_packed;

enum vrdma_fabric_transport {
	VRDMA_FABRIC_TRANSPORT_NONE = 0,
	VRDMA_FABRIC_TRANSPORT_UNIX,
	VRDMA_FABRIC_TRANSPORT_TCP,
	VRDMA_FABRIC_TRANSPORT_DPDK,
};

enum vrdma_fabric_backend_kind {
	VRDMA_FABRIC_BACKEND_TCP = 0,
	VRDMA_FABRIC_BACKEND_DPDK = 1,
};

enum vrdma_runtime_mode {
	VRDMA_RUNTIME_MODE_V15 = 0,
	VRDMA_RUNTIME_MODE_V2 = 1,
	VRDMA_RUNTIME_MODE_HYBRID = 2,
};

struct vrdma_fabric_cfg {
	enum vrdma_fabric_backend_kind backend_kind;
	enum vrdma_runtime_mode mode;
	const char *path;
	const char *paired_net_ifname;
	uint16_t port_id;
	uint16_t queue_num;
	uint16_t mtu;
	bool peer_mac_valid;
	uint8_t peer_mac[6];
	bool paired_net_mac_valid;
	uint8_t paired_net_mac[6];
	int backend_id;
};

struct vrdma_fabric_qp_msg {
	uint32_t qpn;
	uint64_t gen;
} __rte_packed;

struct vrdma_fabric_gid_msg {
	uint8_t gid[16];
} __rte_packed;

struct vrdma_fabric_mr_msg {
	uint32_t rkey;
	uint32_t lkey;
	uint32_t access_flags;
	uint32_t npages;
	uint32_t is_dma;
	uint64_t iova;
	uint64_t length;
} __rte_packed;

struct vrdma_fabric_wr_msg {
	uint32_t qpn;
	uint32_t src_qpn;
	uint32_t opcode;
	uint32_t send_flags;
	uint32_t imm_data;
	uint32_t inv_rkey;
	uint64_t wr_id;
	uint64_t remote_addr;
	uint32_t rkey;
	uint32_t qkey;
	uint8_t dgid[16];
	uint64_t atomic_compare_add;
	uint64_t atomic_swap;
	uint32_t data_len;
} __rte_packed;

struct vrdma_fabric_resp_msg {
	uint32_t status;
	uint32_t data_len;
} __rte_packed;

struct vrdma_remote_resp_direct_ctx {
	void *req;
	uint32_t expected_len;
};

struct vrdma_fabric_mem_region_msg {
	uint64_t gpa;
	uint64_t size;
} __rte_packed;

struct vrdma_fabric_mem_msg {
	uint32_t nregions;
	struct vrdma_fabric_mem_region_msg regions[RTE_VHOST_MEMORY_MAX_NREGIONS];
} __rte_packed;

/* From QEMU standard-headers/rdma/virtio_rdma.h */
struct virtio_rdma_config {
	uint32_t	phys_port_cnt;
	uint64_t	sys_image_guid;
	uint32_t	vendor_id;
	uint32_t	vendor_part_id;
	uint32_t	hw_ver;
	uint64_t	max_mr_size;
	uint64_t	page_size_cap;
	uint32_t	max_qp;
	uint32_t	max_qp_wr;
	uint64_t	device_cap_flags;
	uint32_t	max_send_sge;
	uint32_t	max_recv_sge;
	uint32_t	max_sge_rd;
	uint32_t	max_cq;
	uint32_t	max_cqe;
	uint32_t	max_mr;
	uint32_t	max_pd;
	uint32_t	max_qp_rd_atom;
	uint32_t	max_res_rd_atom;
	uint32_t	max_qp_init_rd_atom;
	uint32_t	atomic_cap;
	uint32_t	max_mw;
	uint32_t	max_mcast_grp;
	uint32_t	max_mcast_qp_attach;
	uint32_t	max_total_mcast_qp_attach;
	uint32_t	max_ah;
	uint32_t	max_fast_reg_page_list_len;
	uint32_t	max_pi_fast_reg_page_list_len;
	uint16_t	max_pkeys;
	uint8_t		local_ca_ack_delay;
	uint8_t		reserved[64];
};

static inline uint32_t
vrdma_cfg_num_data_queues(const struct virtio_rdma_config *cfg)
{
	uint32_t n;

	if (!cfg)
		return VRDMA_MAX_QP;
	n = rte_le_to_cpu_32(*(const uint32_t *)
		&cfg->reserved[VRDMA_CFG_NUM_DATA_QUEUES_OFF]);
	if (n == VRDMA_CFG_LEGACY_DATA_QUEUES)
		return VRDMA_MAX_QP;
	if (n > VRDMA_MAX_QP)
		return VRDMA_MAX_QP;
	return n;
}

static inline uint32_t
vrdma_cfg_total_vqs(const struct virtio_rdma_config *cfg)
{
	return 1U + VRDMA_MAX_CQ + 2U * vrdma_cfg_num_data_queues(cfg);
}

static inline uint16_t
vrdma_qp_sq_vq_id(uint32_t qpn, const struct virtio_rdma_config *cfg)
{
	uint32_t n = vrdma_cfg_num_data_queues(cfg);
	uint32_t qidx = qpn % n;

	return (uint16_t)(VRDMA_SQ_VQ_BASE + qidx * 2U);
}

static inline uint16_t
vrdma_qp_rq_vq_id(uint32_t qpn, const struct virtio_rdma_config *cfg)
{
	return (uint16_t)(vrdma_qp_sq_vq_id(qpn, cfg) + 1U);
}

/* From kernel vrdma_abi.h */
struct vrdma_cqe {
	uint64_t	wr_id;
	uint32_t	status;
	uint32_t	opcode;
	uint32_t	vendor_err;
	uint32_t	byte_len;
	union {
		uint32_t	imm_data;
		uint32_t	invalidate_rkey;
	} ex;
	uint32_t	qp_num;
	uint32_t	src_qp;
	int			wc_flags;
	uint16_t	pkey_index;
	uint16_t	slid;
	uint8_t		sl;
	uint8_t		dlid_path_bits;
	uint8_t		port_num;
	uint8_t		reserved[3];
};

struct vrdma_av {
	uint32_t port:8;
	uint32_t pdn:8;
	uint32_t sl_tclass_flowlabel:16;
	uint8_t  dgid[16];
	uint8_t  gid_index;
	uint8_t  stat_rate;
	uint8_t  hop_limit;
	uint8_t  dmac[6];
	uint8_t  reserved[6];
};

struct vrdma_sge {
	uint64_t addr;
	uint32_t length;
	uint32_t lkey;
};

union vrdma_wr_union {
	struct {
		uint64_t remote_addr;
		uint32_t rkey;
	} rdma;
	struct {
		uint64_t remote_addr;
		uint64_t compare_add;
		uint64_t swap;
		uint32_t rkey;
	} atomic;
	struct {
		uint32_t remote_qpn;
		uint32_t remote_qkey;
		struct vrdma_av av;
	} ud;
	struct {
		uint32_t mrn;
		uint32_t key;
		int access;
	} reg;
};

/* Kernel ABI WQE */
struct vrdma_cmd_post_send {
	union {
		uint32_t num_sge;
		uint16_t inline_len;
	};
	uint8_t  send_flags;
	uint32_t opcode;
	uint64_t wr_id;
	uint32_t imm_data;
	union {
		uint32_t imm_data;
		uint32_t invalidate_rkey;
	} ex;
	union {
		struct {
			uint64_t remote_addr;
			uint32_t rkey;
		} rdma;
		struct {
			uint64_t remote_addr;
			uint64_t compare_add;
			uint64_t swap;
			uint32_t rkey;
		} atomic;
		struct {
			uint32_t remote_qpn;
			uint32_t remote_qkey;
			struct vrdma_av av;
		} ud;
		struct {
			uint32_t mrn;
			uint32_t key;
			int access;
		} reg;
		uint64_t reserved[4];
	} wr;
	uint32_t reserved2[3];
	struct vrdma_sge sg_list[];
};

struct vrdma_cmd_post_recv {
	uint32_t qpn;
	uint32_t num_sge;
	uint64_t wr_id;
	struct vrdma_sge *sge_list;
};

/* User ABI WQE (rdma-core provider) */
struct virtio_rdma_sge {
	uint64_t addr;
	uint32_t length;
	uint32_t lkey;
};

/*
 * User-space ABI address vector from rdma-core/kernel-headers/rdma/virtio_rdma_abi.h.
 * Keep this layout separate from struct vrdma_av (kernel ioctl ABI), otherwise
 * virtio_rdma_cmd_post_send size/offsets drift and SQ SGE parsing breaks.
 */
struct virtio_rdma_av {
	uint32_t port;
	uint32_t pdn;
	uint32_t sl_tclass_flowlabel;
	uint8_t  dgid[16];
	uint8_t  gid_index;
	uint8_t  stat_rate;
	uint8_t  hop_limit;
	uint8_t  dmac[6];
	uint8_t  reserved[6];
};

struct virtio_rdma_cmd_post_send {
	uint32_t num_sge;
	int      send_flags;
	uint32_t opcode;
	uint64_t wr_id;
	union {
		uint32_t imm_data;
		uint32_t invalidate_rkey;
	} ex;
	union {
		struct {
			uint64_t remote_addr;
			uint32_t rkey;
		} rdma;
		struct {
			uint64_t remote_addr;
			uint64_t compare_add;
			uint64_t swap;
			uint32_t rkey;
		} atomic;
		struct {
			uint32_t remote_qpn;
			uint32_t remote_qkey;
			struct virtio_rdma_av av;
		} ud;
		struct {
			uint32_t mrn;
			uint32_t key;
			int access;
		} reg;
	} wr;
};

struct virtio_rdma_cmd_post_recv {
	uint32_t num_sge;
	uint64_t wr_id;
};

enum vrdma_opcode {
	VRDMA_WR_SEND = 0,
	VRDMA_WR_SEND_WITH_IMM = 1,
	VRDMA_WR_SEND_WITH_INV = 2,
	VRDMA_WR_RDMA_WRITE = 3,
	VRDMA_WR_RDMA_WRITE_WITH_IMM = 4,
	VRDMA_WR_RDMA_READ = 5,
	VRDMA_WR_ATOMIC_CMP_AND_SWP = 6,
	VRDMA_WR_ATOMIC_FETCH_AND_ADD = 7,
	VRDMA_WR_LOCAL_INV = 8,
	VRDMA_WR_REG_MR = 9,
};

enum vrdma_qp_type {
	VRDMA_QPT_RC = 2,
	VRDMA_QPT_UC = 3,
	VRDMA_QPT_UD = 4,
};

enum vrdma_atomic_cap {
	VRDMA_ATOMIC_NONE = 0,
	VRDMA_ATOMIC_HCA  = 1,
	VRDMA_ATOMIC_GLOB = 2,
};

enum vrdma_notify_flags {
	VRDMA_NOTIFY_NOT = 0,
	VRDMA_NOTIFY_SOLICITED = (1 << 0),
	VRDMA_NOTIFY_NEXT_COMPLETION = (1 << 1),
};

enum vrdma_rq_full_mode {
	VRDMA_RQ_FULL_DROP = 0,
	VRDMA_RQ_FULL_BACKPRESSURE = 1,
};

/* vrdma_dev_api.h commands */
enum vrdma_verbs_cmd {
	VRDMA_CMD_ILLEGAL = 0,
	VRDMA_CMD_QUERY_PORT,
	VRDMA_CMD_CREATE_CQ,
	VRDMA_CMD_DESTROY_CQ,
	VRDMA_CMD_CREATE_PD,
	VRDMA_CMD_DESTROY_PD,
	VRDMA_CMD_GET_DMA_MR,
	VRDMA_CMD_CREATE_MR,
	VRDMA_CMD_MAP_MR_SG,
	VRDMA_CMD_REG_USER_MR,
	VRDMA_CMD_DEREG_MR,
	VRDMA_CMD_CREATE_QP,
	VRDMA_CMD_MODIFY_QP,
	VRDMA_CMD_QUERY_QP,
	VRDMA_CMD_DESTROY_QP,
	VRDMA_CMD_QUERY_PKEY,
	VRDMA_CMD_ADD_GID,
	VRDMA_CMD_DEL_GID,
	VRDMA_CMD_REQ_NOTIFY_CQ,
	VRDMA_CMD_CREATE_SRQ,
	VRDMA_CMD_MODIFY_SRQ,
	VRDMA_CMD_QUERY_SRQ,
	VRDMA_CMD_DESTROY_SRQ,
	VRDMA_CMD_POST_SRQ_RECV,
};

struct vrdma_cmd_query_port { uint32_t port; };
struct vrdma_cmd_create_cq { uint32_t cqe; };
struct vrdma_rsp_create_cq { uint32_t cqn; };
struct vrdma_cmd_destroy_cq { uint32_t cqn; };

struct vrdma_rsp_create_pd { uint32_t pdn; };
struct vrdma_cmd_destroy_pd { uint32_t pdn; };

struct vrdma_cmd_create_qp {
	uint32_t pdn;
	uint8_t  qp_type;
	uint8_t  sq_sig_type;
	uint32_t max_send_wr;
	uint32_t max_send_sge;
	uint32_t send_cqn;
	uint32_t max_recv_wr;
	uint32_t max_recv_sge;
	uint32_t recv_cqn;
	uint32_t max_inline_data;
	/* SRQ binding; zero = private RQ (legacy guests send a shorter cmd). */
	uint8_t  is_srq;
	uint8_t  reserved[3];
	uint32_t srq_handle;
};
struct vrdma_rsp_create_qp { uint32_t qpn; };
struct vrdma_cmd_destroy_qp { uint32_t qpn; };

/* Shared Receive Queue (SRQ) verbs (software emulation, QEMU-compatible). */
#define VRDMA_DEFAULT_MAX_SRQ		512
#define VRDMA_DEFAULT_MAX_SRQ_WR	512
#define VRDMA_DEFAULT_MAX_SRQ_SGE	1

/* Reserved-tail offsets for SRQ caps (mirror kernel vrdma_dev_api.h). */
#define VRDMA_CFG_SRQ_MAX_SRQ_OFF	12
#define VRDMA_CFG_SRQ_MAX_WR_OFF	16
#define VRDMA_CFG_SRQ_MAX_SGE_OFF	20

/* SRQ modify mask bits (mirror IBV_SRQ_MAX_WR / IBV_SRQ_LIMIT). */
#define VRDMA_SRQ_ATTR_MAX_WR	(1U << 0)
#define VRDMA_SRQ_ATTR_LIMIT	(1U << 1)

struct vrdma_cmd_create_srq {
	uint32_t pdn;
	uint32_t max_wr;
	uint32_t max_sge;
	uint32_t srq_limit;
};
struct vrdma_rsp_create_srq { uint32_t srqn; };

struct vrdma_cmd_modify_srq {
	uint32_t srqn;
	uint32_t attr_mask;
	uint32_t max_wr;
	uint32_t srq_limit;
};
struct vrdma_rsp_modify_srq { uint32_t srqn; };

struct vrdma_cmd_query_srq { uint32_t srqn; };
struct vrdma_rsp_query_srq {
	uint32_t max_wr;
	uint32_t max_sge;
	uint32_t srq_limit;
};

struct vrdma_cmd_destroy_srq { uint32_t srqn; };

/* POST_SRQ_RECV: fixed header followed by num_sge struct vrdma_sge. */
struct vrdma_cmd_post_srq_recv {
	uint32_t srqn;
	uint32_t num_sge;
	uint64_t wr_id;
	/* struct vrdma_sge sge[]; */
};

struct vrdma_cmd_get_dma_mr { uint32_t pdn; uint32_t access_flags; };
struct vrdma_rsp_get_dma_mr { uint32_t mrn; uint32_t lkey; uint32_t rkey; };

struct vrdma_cmd_create_mr { uint32_t pdn; uint32_t access_flags; uint32_t max_num_sg; };
struct vrdma_rsp_create_mr { uint32_t mrn; uint32_t lkey; uint32_t rkey; };
struct vrdma_cmd_dereg_mr { uint32_t mrn; };

struct vrdma_cmd_add_gid { uint8_t gid[16]; uint32_t gid_type; uint16_t index; uint32_t port_num; };
struct vrdma_cmd_del_gid { uint16_t index; uint32_t port_num; };

struct vrdma_cmd_map_mr_sg {
	uint32_t mrn;
	uint32_t npages;
	uint64_t start;
	uint64_t length;
	uint64_t pages;
};
struct vrdma_rsp_map_mr_sg { uint32_t npages; };

struct vrdma_qp_attr {
	uint32_t qp_state;
	uint32_t cur_qp_state;
	uint32_t path_mtu;
	uint32_t path_mig_state;
	uint32_t qkey;
	uint32_t rq_psn;
	uint32_t sq_psn;
	uint32_t dest_qp_num;
	uint32_t qp_access_flags;
	uint16_t pkey_index;
	uint16_t alt_pkey_index;
	uint8_t  en_sqd_async_notify;
	uint8_t  sq_draining;
	uint8_t  max_rd_atomic;
	uint8_t  max_dest_rd_atomic;
	uint8_t  min_rnr_timer;
	uint8_t  port_num;
	uint8_t  timeout;
	uint8_t  retry_cnt;
	uint8_t  rnr_retry;
	uint8_t  alt_port_num;
	uint8_t  alt_timeout;
	uint32_t rate_limit;
	struct {
		uint32_t max_send_wr;
		uint32_t max_recv_wr;
		uint32_t max_send_sge;
		uint32_t max_recv_sge;
		uint32_t max_inline_data;
	} cap;
	struct vrdma_ah_attr {
		struct vrdma_global_route {
			/* Match kernel union ib_gid (8-byte aligned); plain
			 * uint8_t[16] packs to 4-byte alignment and shifts
			 * ah_attr by 4 against the guest driver. */
			union { uint8_t dgid[16]; uint64_t dgid_align[2]; };
			uint32_t flow_label;
			uint8_t sgid_index;
			uint8_t hop_limit;
			uint8_t traffic_class;
		} grh;
		uint8_t sl;
		uint8_t static_rate;
		uint8_t port_num;
		uint8_t ah_flags;
		struct {
			uint8_t dmac[6];
		} roce;
	} ah_attr;
	struct vrdma_ah_attr alt_ah_attr;
};

struct vrdma_cmd_modify_qp {
	uint32_t qpn;
	uint32_t attr_mask;
	struct vrdma_qp_attr attrs;
};
struct vrdma_rsp_modify_qp { uint32_t qpn; };

struct vrdma_cmd_query_qp { uint32_t qpn; uint32_t attr_mask; };
struct vrdma_rsp_query_qp { struct vrdma_qp_attr attr; };

struct vrdma_cmd_query_pkey { uint32_t port; uint16_t index; };
struct vrdma_rsp_query_pkey { uint16_t pkey; };

struct vrdma_cmd_req_notify { uint32_t cqn; uint32_t flags; };
struct vrdma_rsp_req_notify { uint32_t missed; };

struct vrdma_cmd_reg_user_mr {
	uint32_t pdn;
	uint32_t access_flags;
	uint64_t start;
	uint64_t length;
	uint64_t virt_addr;
	uint64_t pages;
	uint32_t npages;
};
struct vrdma_rsp_reg_user_mr { uint32_t mrn; uint32_t lkey; uint32_t rkey; };

struct vrdma_port_attr {
	uint32_t state;
	uint32_t max_mtu;
	uint32_t active_mtu;
	uint32_t phys_mtu;
	int      gid_tbl_len;
	uint32_t port_cap_flags;
	uint32_t max_msg_sz;
	uint32_t bad_pkey_cntr;
	uint32_t qkey_viol_cntr;
	uint16_t pkey_tbl_len;
	uint16_t active_speed;
	uint8_t  active_width;
	uint8_t  phys_state;
	uint32_t reserved[32];
} __rte_packed;

struct vrdma_ctrl_desc {
	uint8_t cmd;
	void *in_buf;
	uint32_t in_len;
	void *out_buf;
	uint32_t out_len;
	uint8_t *status;
};

struct vrdma_mem_region {
	uint64_t gpa;
	uint64_t size;
	void *hva;
};

struct vrdma_mem_table {
	int nregions;
	struct vrdma_mem_region regions[RTE_VHOST_MEMORY_MAX_NREGIONS];
	int fds[RTE_VHOST_MEMORY_MAX_NREGIONS];
};

struct vrdma_vq {
	struct rte_vhost_vring vring;
	uint16_t last_avail;
	uint16_t last_used;
	bool enabled;
};

struct vrdma_pd {
	uint32_t pdn;
};

struct vrdma_mr {
	uint32_t mrn;
	uint32_t lkey;
	uint32_t rkey;
	uint64_t iova;
	uint64_t length;
	uint32_t access_flags;
	uint32_t npages;
	uint64_t *pages;
	void *flat_hva;
	uint64_t flat_gpa;
	uint64_t flat_len;
	void *dma_cache_hva;
	uint64_t dma_cache_gpa;
	uint64_t dma_cache_len;
	bool flat_contig;
	bool dma_cache_valid;
	bool is_dma;
};

struct vrdma_cq {
	uint32_t cqn;
	uint32_t num_cqe;
	uint16_t vq_id;
	bool is_user;
	bool notify_armed;
};

struct vrdma_rq_entry {
	uint64_t wr_id;
	uint32_t num_sge;
	struct vrdma_sge sge[VRDMA_MAX_SGE];
	struct iovec iov[VRDMA_MAX_SGE];
	uint32_t iovcnt;
	uint32_t total_len;
};

struct vrdma_rq_ring {
	struct vrdma_rq_entry *entries;
	uint32_t size;
	uint32_t head;
	uint32_t tail;
	uint32_t count;
};

struct vrdma_qp {
	uint32_t qpn;
	uint64_t instance_id;
	uint8_t type;
	uint8_t abi;
	uint8_t state;
	bool is_user;
	uint8_t sq_sig_type;
	uint8_t is_srq;
	uint32_t srq_handle;
	uint16_t sq_vq;
	uint16_t rq_vq;
	uint32_t send_cqn;
	uint32_t recv_cqn;
	uint32_t rq_debug_seen;
	uint32_t sq_debug_seen;
	struct vrdma_qp_attr attr;
	bool route_cache_valid;
	uint32_t route_cache_remote_qpn;
	int32_t route_cache_backend;
	uint8_t route_cache_dgid[16];
	struct vrdma_rq_ring rq_ring;
};

struct vrdma_gid_entry {
	uint8_t gid[16];
	bool valid;
};

/*
 * struct vrdma_srq - Software-emulated Shared Receive Queue.
 *
 * A single SRQ owns a ring of posted receive buffers and may be shared
 * by multiple QPs (qp->is_srq, qp->srq_handle). Data-path receive
 * completion prefers the bound SRQ ring over the QP-private rq_ring.
 * srq_limit arms the IBV_SRQ_LIMIT-style event: when the number of
 * remaining posted buffers drops to srq_limit, limit_hits is bumped
 * (guest observes it via QUERY_SRQ; no async event channel exists).
 */
struct vrdma_srq {
	uint32_t srqn;
	uint32_t pdn;
	uint32_t max_wr;
	uint32_t max_sge;
	uint32_t srq_limit;
	uint32_t qp_refcnt;
	uint64_t limit_hits;
	struct vrdma_rq_ring ring;
};

struct vrdma_dev {
	int vid;
	char ifname[64];
	struct rte_vhost_memory *mem;
	struct vrdma_vq vqs[VRDMA_MAX_VQS];
	struct vrdma_qp *qps[VRDMA_MAX_QP];
	uint32_t qp_active_mask;
	struct vrdma_cq *cqs[VRDMA_MAX_CQ];
	struct vrdma_pd *pds[VRDMA_MAX_PD];
	struct vrdma_mr *mrs[VRDMA_MAX_MR];
	struct vrdma_srq *srqs[VRDMA_MAX_SRQ];
	struct virtio_rdma_config cfg;
	struct vrdma_mem_table local_mem;
	struct vrdma_gid_entry gids[VRDMA_MAX_GID];
	bool running;
	bool shutting_down;
	bool orphan_gc_pending;
	uint64_t orphan_gc_deadline_tsc;
};

struct vrdma_app {
	const char *sock_path;
	struct rte_vdpa_device *vdpa_dev;
	struct rte_device *rte_dev;
	struct virtio_rdma_config cfg;
};

/* Minimal vhost-user message structs for extern callback parsing */
enum vrdma_vhost_user_request {
	VRDMA_VHOST_USER_NONE = 0,
	VRDMA_VHOST_USER_GET_FEATURES = 1,
	VRDMA_VHOST_USER_SET_FEATURES = 2,
	VRDMA_VHOST_USER_SET_OWNER = 3,
	VRDMA_VHOST_USER_RESET_OWNER = 4,
	VRDMA_VHOST_USER_SET_MEM_TABLE = 5,
	VRDMA_VHOST_USER_SET_LOG_BASE = 6,
	VRDMA_VHOST_USER_SET_LOG_FD = 7,
	VRDMA_VHOST_USER_SET_VRING_NUM = 8,
	VRDMA_VHOST_USER_SET_VRING_ADDR = 9,
	VRDMA_VHOST_USER_SET_VRING_BASE = 10,
	VRDMA_VHOST_USER_GET_VRING_BASE = 11,
	VRDMA_VHOST_USER_SET_VRING_KICK = 12,
	VRDMA_VHOST_USER_SET_VRING_CALL = 13,
	VRDMA_VHOST_USER_SET_VRING_ERR = 14,
	VRDMA_VHOST_USER_GET_PROTOCOL_FEATURES = 15,
	VRDMA_VHOST_USER_SET_PROTOCOL_FEATURES = 16,
	VRDMA_VHOST_USER_GET_QUEUE_NUM = 17,
	VRDMA_VHOST_USER_SET_VRING_ENABLE = 18,
	VRDMA_VHOST_USER_SEND_RARP = 19,
	VRDMA_VHOST_USER_NET_SET_MTU = 20,
	VRDMA_VHOST_USER_SET_BACKEND_REQ_FD = 21,
	VRDMA_VHOST_USER_IOTLB_MSG = 22,
	VRDMA_VHOST_USER_GET_CONFIG = 24,
	VRDMA_VHOST_USER_SET_CONFIG = 25,
	VRDMA_VHOST_USER_GET_INFLIGHT_FD = 31,
	VRDMA_VHOST_USER_SET_INFLIGHT_FD = 32,
	VRDMA_VHOST_USER_SET_STATUS = 39,
	VRDMA_VHOST_USER_GET_STATUS = 40,
};

struct vrdma_vhost_user_memory_region {
	uint64_t guest_phys_addr;
	uint64_t memory_size;
	uint64_t userspace_addr;
	uint64_t mmap_offset;
};

struct vrdma_vhost_user_memory {
	uint32_t nregions;
	uint32_t padding;
	struct vrdma_vhost_user_memory_region regions[RTE_VHOST_MEMORY_MAX_NREGIONS];
};

struct vrdma_vhost_user_log {
	uint64_t mmap_size;
	uint64_t mmap_offset;
};

struct vrdma_vhost_user_config {
	uint32_t offset;
	uint32_t size;
	uint32_t flags;
	uint8_t  region[256];
};

typedef struct vrdma_vhost_user_msg {
	union {
		uint32_t frontend;
		uint32_t backend;
	} request;
	uint32_t flags;
	uint32_t size;
	union {
		uint64_t u64;
		struct vrdma_vhost_user_memory memory;
		struct vrdma_vhost_user_log log;
		struct vrdma_vhost_user_config cfg;
	} payload;
} __rte_packed vrdma_vhost_user_msg;

struct __rte_packed vrdma_vhu_msg_context {
	vrdma_vhost_user_msg msg;
	int fds[RTE_VHOST_MEMORY_MAX_NREGIONS];
	int fd_num;
};

void vrdma_log_config(struct vrdma_dev *dev);
void vrdma_fill_default_config(struct virtio_rdma_config *cfg);
const char *vrdma_runtime_mode_name(enum vrdma_runtime_mode mode);
int vrdma_runtime_parse_mode(const char *name, enum vrdma_runtime_mode *mode);
void vrdma_runtime_set_mode(enum vrdma_runtime_mode mode);
enum vrdma_runtime_mode vrdma_runtime_get_mode(void);
bool vrdma_runtime_is_v2(void);
bool vrdma_runtime_is_hybrid(void);
enum vrdma_fabric_backend_kind vrdma_fabric_get_resp_route(void);
int vrdma_fabric_resolve_route(uint32_t data_len,
			       enum vrdma_fabric_backend_kind *route);
int vrdma_fabric_send_wr_routed(int dst_backend,
				const struct vrdma_fabric_wr_msg *wr,
				const void *data, uint32_t data_len,
				uint64_t req_id,
				enum vrdma_fabric_backend_kind route);
int vrdma_fabric_send_wr_direct_routed(int dst_backend,
				       const struct vrdma_fabric_wr_msg *wr,
				       const struct iovec *payload_iov,
				       int payload_iovcnt, uint32_t data_len,
				       uint64_t req_id,
				       enum vrdma_fabric_backend_kind route);
int vrdma_fabric_send_resp_routed(int dst_backend, uint64_t req_id,
				  uint32_t status, const void *data,
				  uint32_t data_len,
				  enum vrdma_fabric_backend_kind route);
int vrdma_data_pending_opcode(uint64_t req_id, uint32_t *opcode);

int vrdma_vdpa_register(struct vrdma_app *app);
void vrdma_vdpa_unregister(struct vrdma_app *app);
void vrdma_vdpa_set_default_config(const struct virtio_rdma_config *cfg);
const struct virtio_rdma_config *vrdma_vdpa_get_default_config(void);

int vrdma_fabric_init(const struct vrdma_fabric_cfg *cfg);
void vrdma_fabric_fini(void);
int vrdma_fabric_publish_mem(int backend_id, const struct vrdma_mem_table *mem);
int vrdma_fabric_register_backend(int backend_id, const uint8_t *gid, int gid_len);
void vrdma_fabric_register_qp(struct vrdma_dev *dev, uint32_t qpn);
void vrdma_fabric_unregister_qp(uint32_t qpn);
void vrdma_data_invalidate_remote_target_cache(uint32_t qpn);
int vrdma_fabric_poll(void);
int vrdma_fabric_send_wr(int dst_backend, const struct vrdma_fabric_wr_msg *wr,
			 const void *data, uint32_t data_len, uint64_t req_id);
int vrdma_fabric_send_wr_direct(int dst_backend,
				const struct vrdma_fabric_wr_msg *wr,
				const struct iovec *payload_iov,
				int payload_iovcnt, uint32_t data_len,
				uint64_t req_id);
int vrdma_fabric_can_send_wr(uint32_t opcode, uint32_t data_len,
			     bool needs_resp);
int vrdma_fabric_flush_tx(void);
int vrdma_fabric_send_resp(int dst_backend, uint64_t req_id, uint32_t status,
			   const void *data, uint32_t data_len);
int vrdma_fabric_send_write_ack(int dst_backend, uint64_t req_id);
int vrdma_fabric_send_resp_direct(int dst_backend, uint64_t req_id,
				  uint32_t status,
				  const struct iovec *payload_iov,
				  int payload_iovcnt, uint32_t data_len);
int vrdma_fabric_request_sync(const char *reason, uint32_t qpn,
			      uint32_t remote_qpn, const uint8_t *gid);

struct vrdma_fabric_peer {
	int backend_id;
	struct vrdma_dev *dev;
	uint32_t qpn;
	uint64_t qp_gen;
	uint64_t qp_epoch;
	uint8_t gid[16];
	bool is_remote;
};
struct vrdma_fabric_peer *vrdma_fabric_lookup_qp(uint32_t qpn);
const struct vrdma_fabric_peer *vrdma_fabric_lookup_remote_qp(uint32_t qpn);
int vrdma_fabric_lookup_remote_backend_hint(uint32_t qpn);
int vrdma_fabric_get_backend_id(void);
int vrdma_fabric_register_gid(int backend_id, const uint8_t *gid, int gid_len);
int vrdma_fabric_unregister_gid(int backend_id, const uint8_t *gid, int gid_len);
int vrdma_fabric_route_gid(const uint8_t *gid, int gid_len);
int vrdma_fabric_backend_gid_count(int backend_id);
enum vrdma_fabric_transport vrdma_fabric_get_transport(void);
uint32_t vrdma_fabric_get_path_mtu(void);
bool vrdma_fabric_remote_mem_fast_path_capable(void);
int vrdma_fabric_register_mr(int backend_id, const struct vrdma_mr *mr);
int vrdma_fabric_unregister_mr(int backend_id, uint32_t rkey);
void vrdma_fabric_set_paired_net_mac(const uint8_t *mac, bool valid);
const struct vrdma_mem_table *vrdma_fabric_get_remote_mem(int backend_id);

struct vrdma_remote_mr {
	uint32_t rkey;
	uint32_t lkey;
	uint32_t access_flags;
	uint32_t npages;
	uint32_t is_dma;
	uint64_t iova;
	uint64_t length;
	uint64_t *pages;
};

const struct vrdma_remote_mr *vrdma_fabric_get_remote_mr(int backend_id,
							 uint32_t rkey);

/* vhost device lifecycle */
int vrdma_dev_add(int vid, const char *ifname);
void vrdma_dev_remove(int vid);
struct vrdma_dev *vrdma_dev_get(int vid);
uint32_t vrdma_dev_active_count(void);
struct vrdma_dev *vrdma_dev_active_get(uint32_t idx);
int vrdma_dev_update_vring(struct vrdma_dev *dev, uint16_t qid);
int vrdma_dev_sync_vring_base(struct vrdma_dev *dev, uint16_t qid, bool enable);
void vrdma_dev_update_mem(struct vrdma_dev *dev);

/* control/data processing */
int vrdma_ctrl_process(struct vrdma_dev *dev);
int vrdma_data_process(struct vrdma_dev *dev);
int vrdma_rq_ring_push(struct vrdma_rq_ring *rq,
		       const struct vrdma_rq_entry *ent);
int vrdma_rq_ring_pop(struct vrdma_rq_ring *rq, struct vrdma_rq_entry *ent);
int vrdma_srq_consume(struct vrdma_dev *dev, struct vrdma_qp *qp,
		      struct vrdma_rq_entry *out);int vrdma_data_process_lcore(struct vrdma_dev *dev, uint32_t qp_mask_slice);
void vrdma_data_set_rq_full_mode(enum vrdma_rq_full_mode mode);
enum vrdma_rq_full_mode vrdma_data_get_rq_full_mode(void);
uint32_t vrdma_data_abort_qp_reqs(struct vrdma_dev *dev, uint32_t qpn,
				  uint64_t qp_instance_id);
uint32_t vrdma_data_abort_remote_send_pending(struct vrdma_dev *dev,
					      uint32_t qpn, uint32_t status);
void vrdma_data_abort_all_reqs(uint32_t status);
void vrdma_data_abort_backend_reqs(int backend_id, uint32_t status);
void vrdma_data_check_req_timeout(void);

struct vrdma_data_worker_cfg {
	unsigned int lcore;
	uint32_t qp_mask;
	uint64_t loop_iters;
	uint64_t work_units;
};

bool vrdma_multi_lcore_enabled(void);
unsigned int vrdma_multi_lcore_num_workers(void);
const struct vrdma_data_worker_cfg *
vrdma_multi_lcore_worker(unsigned int worker_id);
void vrdma_multi_lcore_configure(unsigned int num_workers,
				 const struct vrdma_data_worker_cfg *workers);
void vrdma_multi_lcore_worker_add_work(unsigned int worker_id, uint64_t units);
int vrdma_fabric_dispatch_qpn(uint32_t qpn, unsigned int *worker_id);
void vrdma_data_state_lock(void);
void vrdma_data_state_unlock(void);

int vrdma_data_handle_remote_wr(const struct vrdma_fabric_wr_msg *wr,
				const void *data, uint32_t data_len,
				int src_backend, uint64_t req_id);
int vrdma_data_handle_remote_write_noack(const struct vrdma_fabric_wr_msg *wr,
					 const void *data, uint32_t data_len,
					 int src_backend, uint64_t req_id,
					 uint32_t *status_out);
int vrdma_data_prepare_remote_write_iov(const struct vrdma_fabric_wr_msg *wr,
					struct iovec *iov, int max_iov,
					uint32_t data_len,
					uint32_t *expected_len,
					int src_backend, uint64_t req_id);
void vrdma_data_complete_remote_write_direct(const struct vrdma_fabric_wr_msg *wr,
					     uint32_t byte_len,
					     uint32_t expected_len,
					     int src_backend,
					     uint64_t req_id);
int vrdma_data_handle_remote_resp(uint64_t req_id, uint32_t status,
				  const void *data, uint32_t data_len);
int vrdma_data_handle_write_ack_batch(const uint64_t *req_ids,
				      uint16_t count);
int vrdma_data_retry_remote_read(uint64_t req_id, const char *reason);
int vrdma_data_prepare_remote_resp_iov(uint64_t req_id, uint32_t status,
				       struct iovec *iov, int max_iov,
				       uint32_t data_len,
				       struct vrdma_remote_resp_direct_ctx *ctx);
int vrdma_data_prepare_remote_resp_iov_peek(uint64_t req_id, uint32_t status,
					    struct iovec *iov, int max_iov,
					    uint32_t data_len);
int vrdma_data_complete_remote_resp_direct(
	struct vrdma_remote_resp_direct_ctx *ctx, uint64_t req_id,
	uint32_t status, uint32_t byte_len);
int vrdma_data_complete_remote_resp_direct_id(uint64_t req_id,
					      uint32_t status,
					      uint32_t byte_len);
void vrdma_data_flush_remote_cq_batch(void);

/* helpers */
void *vrdma_gpa_to_hva(struct vrdma_dev *dev, uint64_t gpa, uint64_t *len);
void *vrdma_mem_to_hva(const struct vrdma_mem_table *mem, uint64_t gpa,
		       uint64_t *len);
void *vrdma_mr_dma_map_hva(struct vrdma_dev *dev, struct vrdma_mr *mr,
			   uint64_t addr, uint32_t max_len,
			   uint32_t *chunk_len);
void *vrdma_mr_to_hva(struct vrdma_dev *dev, struct vrdma_mr *mr,
		      uint64_t addr, uint32_t length);
void vrdma_mr_refresh_local_hint(struct vrdma_dev *dev, struct vrdma_mr *mr);

/* Shared virtqueue helpers (ctrl + data paths). */
bool vrdma_vq_has_avail(const struct vrdma_vq *vq);
uint16_t vrdma_vq_next_avail(struct vrdma_vq *vq);
void vrdma_vq_push_used_defer(struct vrdma_vq *vq, uint16_t desc_id,
			      uint32_t len);
void vrdma_vq_publish_used(struct vrdma_vq *vq);
void vrdma_vq_push_used(struct vrdma_vq *vq, uint16_t desc_id, uint32_t len);
int vrdma_desc_chain(struct vrdma_dev *dev, struct vrdma_vq *vq,
		     uint16_t desc_id, struct vring_desc **chain,
		     int max_chain);
void *vrdma_map_desc(struct vrdma_dev *dev, struct vring_desc *d,
		     uint32_t *len);
void vrdma_vq_sync_cursors_on_remap(struct vrdma_dev *dev, uint16_t qid,
				    struct vrdma_vq *vq, bool remapped,
				    uint16_t old_last_avail,
				    uint16_t old_last_used);

void vrdma_format_gid(const uint8_t *gid, char *buf, size_t buf_len);

/* Runtime toggles shared by data and fabric paths. */
bool vrdma_env_enabled(const char *name);
bool vrdma_env_flag_cached(const char *name, int *cache);
bool vrdma_profile_enabled(void);
uint64_t vrdma_profile_interval(void);
uint64_t vrdma_profile_tsc(void);
bool vrdma_env_default_on(const char *name, int *cache);

void vrdma_mr_init_keys(struct vrdma_mr *mr, uint32_t mrn);
uint64_t vrdma_get_host_features(void);
uint64_t vrdma_get_protocol_features(void);

#endif /* VRDMA_COMMON_H */
