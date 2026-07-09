/* SPDX-License-Identifier: BSD-3-Clause */

#include "hybrid_fabric_dispatch.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

int
vrdma_hybrid_fabric_init(struct vrdma_hybrid_fabric_state *st,
			 const struct vrdma_hybrid_fabric_cfg *cfg)
{
	if (!st || !cfg)
		return -EINVAL;

	memset(st, 0, sizeof(*st));
	st->cfg = *cfg;

	if (vrdma_hybrid_cfg_from_env(&st->cfg.router) != 0)
		return -EINVAL;

	/*
	 * TODO(integration): call both backends:
	 *   vrdma_fabric_v1_tcp_ops()->init(&tcp_cfg)  mode=V15
	 *   vrdma_fabric_v2_dpdk_ops()->init(&dpdk_cfg) mode=V2
	 * Control sync (HELLO/QP/MR/memtable) stays on TCP only.
	 */
	if (!cfg->tcp_path || !cfg->tcp_path[0])
		return -EINVAL;

	st->tcp_ready = true;
	st->dpdk_ready = true;
	return 0;
}

void
vrdma_hybrid_fabric_fini(struct vrdma_hybrid_fabric_state *st)
{
	if (!st)
		return;

	/* TODO(integration): vrdma_fabric_v1_fini(); vrdma_fabric_v2_fini(); */
	st->tcp_ready = false;
	st->dpdk_ready = false;
}

int
vrdma_hybrid_fabric_send_wr(struct vrdma_hybrid_fabric_state *st,
			    int dst_backend, uint32_t payload_len,
			    uint64_t req_id)
{
	int backend;

	(void)dst_backend;
	(void)req_id;

	if (!st || !st->tcp_ready || !st->dpdk_ready)
		return -ENODEV;

	backend = vrdma_hybrid_resolve_backend(payload_len, &st->cfg.router,
					       &st->stats);
	if (backend < 0)
		return -EINVAL;

	/*
	 * TODO(integration): switch (backend) {
	 *   case VRDMA_HYBRID_BACKEND_TCP:
	 *     return vrdma_fabric_v1_tcp_ops()->send_wr(...);
	 *   case VRDMA_HYBRID_BACKEND_DPDK:
	 *     return vrdma_fabric_v2_dpdk_ops()->send_wr(...);
	 * }
	 */
	fprintf(stderr,
		"[hybrid-stub] send_wr payload_len=%u -> %s req_id=%llu\n",
		payload_len, vrdma_hybrid_backend_name((enum vrdma_hybrid_backend)backend),
		(unsigned long long)req_id);
	return 0;
}

int
vrdma_hybrid_fabric_poll(struct vrdma_hybrid_fabric_state *st)
{
	if (!st)
		return 0;

	/*
	 * TODO(integration): poll both backends, demux by transport tag or
	 * separate req_id namespaces. Merge work counters.
	 */
	return 0;
}
