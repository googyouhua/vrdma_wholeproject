/* SPDX-License-Identifier: BSD-3-Clause */

#ifndef VRDMA_FABRIC_BACKEND_H
#define VRDMA_FABRIC_BACKEND_H

#include "../rdma_common.h"

struct vrdma_fabric_ops {
	int (*init)(const struct vrdma_fabric_cfg *cfg);
	void (*fini)(void);
	int (*publish_mem)(int backend_id, const struct vrdma_mem_table *mem);
	int (*register_backend)(int backend_id, const uint8_t *gid, int gid_len);
	void (*register_qp)(struct vrdma_dev *dev, uint32_t qpn);
	void (*unregister_qp)(uint32_t qpn);
	int (*poll)(void);
	int (*send_wr)(int dst_backend, const struct vrdma_fabric_wr_msg *wr,
		       const void *data, uint32_t data_len, uint64_t req_id);
	int (*send_wr_direct)(int dst_backend,
			      const struct vrdma_fabric_wr_msg *wr,
			      const struct iovec *payload_iov,
			      int payload_iovcnt, uint32_t data_len,
			      uint64_t req_id);
	int (*can_send_wr)(uint32_t opcode, uint32_t data_len,
			   bool needs_resp);
	int (*flush_tx)(void);
	int (*send_resp)(int dst_backend, uint64_t req_id, uint32_t status,
			 const void *data, uint32_t data_len);
	int (*send_write_ack)(int dst_backend, uint64_t req_id);
	int (*send_resp_direct)(int dst_backend, uint64_t req_id,
				uint32_t status,
				const struct iovec *payload_iov,
				int payload_iovcnt, uint32_t data_len);
	int (*request_sync)(const char *reason, uint32_t qpn,
			    uint32_t remote_qpn, const uint8_t *gid);
	struct vrdma_fabric_peer *(*lookup_qp)(uint32_t qpn);
	const struct vrdma_fabric_peer *(*lookup_remote_qp)(uint32_t qpn);
	int (*lookup_remote_backend_hint)(uint32_t qpn);
	int (*get_backend_id)(void);
	int (*register_gid)(int backend_id, const uint8_t *gid, int gid_len);
	int (*unregister_gid)(int backend_id, const uint8_t *gid, int gid_len);
	int (*route_gid)(const uint8_t *gid, int gid_len);
	int (*backend_gid_count)(int backend_id);
	enum vrdma_fabric_transport (*get_transport)(void);
	uint32_t (*get_path_mtu)(void);
	bool (*remote_mem_fast_path_capable)(void);
	int (*register_mr)(int backend_id, const struct vrdma_mr *mr);
	int (*unregister_mr)(int backend_id, uint32_t rkey);
	const struct vrdma_mem_table *(*get_remote_mem)(int backend_id);
	const struct vrdma_remote_mr *(*get_remote_mr)(int backend_id,
						       uint32_t rkey);
	void (*set_paired_net_mac)(const uint8_t *mac, bool valid);
};

const struct vrdma_fabric_ops *vrdma_fabric_v1_tcp_ops(void);
const struct vrdma_fabric_ops *vrdma_fabric_v2_dpdk_ops(void);

#endif
