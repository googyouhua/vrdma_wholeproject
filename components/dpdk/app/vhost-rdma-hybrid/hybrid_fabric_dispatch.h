/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Prototype hybrid fabric dispatcher — mirrors vrdma_fabric_* API shape
 * for future integration into vhost-rdma-v15/rdma_fabric.c.
 *
 * Full dual-backend init/poll is stubbed; routing logic is real.
 */

#ifndef VRDMA_HYBRID_FABRIC_DISPATCH_H
#define VRDMA_HYBRID_FABRIC_DISPATCH_H

#include "hybrid_router.h"

#include <stdint.h>

struct vrdma_hybrid_fabric_cfg {
	struct vrdma_hybrid_cfg router;
	/* TCP broker path (v1) */
	const char *tcp_path;
	/* DPDK fabric (v2) */
	uint16_t dpdk_port_id;
	uint16_t dpdk_queue_num;
	uint16_t dpdk_mtu;
	int backend_id;
};

struct vrdma_hybrid_fabric_state {
	struct vrdma_hybrid_fabric_cfg cfg;
	struct vrdma_hybrid_stats stats;
	bool tcp_ready;
	bool dpdk_ready;
};

int vrdma_hybrid_fabric_init(struct vrdma_hybrid_fabric_state *st,
			     const struct vrdma_hybrid_fabric_cfg *cfg);

void vrdma_hybrid_fabric_fini(struct vrdma_hybrid_fabric_state *st);

/*
 * Route WR by payload_len. Returns backend id or negative errno.
 * TODO: delegate to vrdma_fabric_v1_tcp_ops / vrdma_fabric_v2_dpdk_ops.
 */
int vrdma_hybrid_fabric_send_wr(struct vrdma_hybrid_fabric_state *st,
				int dst_backend, uint32_t payload_len,
				uint64_t req_id);

int vrdma_hybrid_fabric_poll(struct vrdma_hybrid_fabric_state *st);

#endif /* VRDMA_HYBRID_FABRIC_DISPATCH_H */
