/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Size-based hybrid fabric routing (TCP v1 / DPDK v2).
 * Standalone POC — no dependency on vhost-rdma-v15 build.
 */

#ifndef VRDMA_HYBRID_ROUTER_H
#define VRDMA_HYBRID_ROUTER_H

#include <stdbool.h>
#include <stdint.h>

#define VRDMA_HYBRID_SMALL_MAX_DEFAULT 4096u
#define VRDMA_HYBRID_LARGE_MIN_DEFAULT 65536u

enum vrdma_hybrid_backend {
	VRDMA_HYBRID_BACKEND_TCP = 0,
	VRDMA_HYBRID_BACKEND_DPDK = 1,
};

enum vrdma_hybrid_route_result {
	VRDMA_HYBRID_ROUTE_TCP = 0,
	VRDMA_HYBRID_ROUTE_DPDK = 1,
	VRDMA_HYBRID_ROUTE_MIDDLE = 2,
	VRDMA_HYBRID_ROUTE_INVALID = -1,
};

enum vrdma_hybrid_middle_policy {
	VRDMA_HYBRID_MIDDLE_REJECT = 0,
	VRDMA_HYBRID_MIDDLE_TCP = 1,
	VRDMA_HYBRID_MIDDLE_DPDK = 2,
};

struct vrdma_hybrid_cfg {
	uint32_t small_max;
	uint32_t large_min;
	enum vrdma_hybrid_middle_policy middle_policy;
};

struct vrdma_hybrid_stats {
	uint64_t route_tcp;
	uint64_t route_dpdk;
	uint64_t route_middle;
	uint64_t route_invalid;
};

void vrdma_hybrid_cfg_defaults(struct vrdma_hybrid_cfg *cfg);

/* Load VRDMA_HYBRID_SMALL_MAX, VRDMA_HYBRID_LARGE_MIN, VRDMA_HYBRID_MIDDLE_POLICY. */
int vrdma_hybrid_cfg_from_env(struct vrdma_hybrid_cfg *cfg);

const char *vrdma_hybrid_backend_name(enum vrdma_hybrid_backend backend);
const char *vrdma_hybrid_middle_policy_name(enum vrdma_hybrid_middle_policy policy);

/*
 * Classify WR payload size. Returns TCP/DPDK for clear bands, MIDDLE for
 * (small_max, large_min), INVALID if thresholds cross.
 */
enum vrdma_hybrid_route_result
vrdma_hybrid_classify(uint32_t payload_len, const struct vrdma_hybrid_cfg *cfg);

/*
 * Resolve classification to a concrete backend. MIDDLE uses middle_policy;
 * REJECT maps to INVALID (-1).
 */
int vrdma_hybrid_resolve_backend(uint32_t payload_len,
				 const struct vrdma_hybrid_cfg *cfg,
				 struct vrdma_hybrid_stats *stats);

/* Control-plane (QP/MR/memtable) always uses TCP in hybrid mode. */
enum vrdma_hybrid_backend vrdma_hybrid_control_backend(void);

#endif /* VRDMA_HYBRID_ROUTER_H */
