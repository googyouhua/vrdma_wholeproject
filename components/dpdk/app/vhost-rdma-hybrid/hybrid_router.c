/* SPDX-License-Identifier: BSD-3-Clause */

#include "hybrid_router.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

static uint32_t
hybrid_env_u32(const char *name, uint32_t def)
{
	const char *env = getenv(name);
	char *end = NULL;
	unsigned long val;

	if (!env || !env[0])
		return def;
	errno = 0;
	val = strtoul(env, &end, 10);
	if (errno != 0 || end == env || (end && *end != '\0'))
		return def;
	if (val > UINT32_MAX)
		return def;
	return (uint32_t)val;
}

static enum vrdma_hybrid_middle_policy
hybrid_env_middle_policy(void)
{
	const char *env = getenv("VRDMA_HYBRID_MIDDLE_POLICY");

	if (!env || !env[0])
		return VRDMA_HYBRID_MIDDLE_REJECT;
	if (strcmp(env, "tcp") == 0)
		return VRDMA_HYBRID_MIDDLE_TCP;
	if (strcmp(env, "dpdk") == 0)
		return VRDMA_HYBRID_MIDDLE_DPDK;
	if (strcmp(env, "reject") == 0)
		return VRDMA_HYBRID_MIDDLE_REJECT;
	return VRDMA_HYBRID_MIDDLE_REJECT;
}

void
vrdma_hybrid_cfg_defaults(struct vrdma_hybrid_cfg *cfg)
{
	if (!cfg)
		return;

	cfg->small_max = VRDMA_HYBRID_SMALL_MAX_DEFAULT;
	cfg->large_min = VRDMA_HYBRID_LARGE_MIN_DEFAULT;
	cfg->middle_policy = VRDMA_HYBRID_MIDDLE_REJECT;
}

int
vrdma_hybrid_cfg_from_env(struct vrdma_hybrid_cfg *cfg)
{
	if (!cfg)
		return -EINVAL;

	vrdma_hybrid_cfg_defaults(cfg);
	cfg->small_max = hybrid_env_u32("VRDMA_HYBRID_SMALL_MAX",
					VRDMA_HYBRID_SMALL_MAX_DEFAULT);
	cfg->large_min = hybrid_env_u32("VRDMA_HYBRID_LARGE_MIN",
					VRDMA_HYBRID_LARGE_MIN_DEFAULT);
	cfg->middle_policy = hybrid_env_middle_policy();

	if (cfg->small_max >= cfg->large_min)
		return -EINVAL;
	return 0;
}

const char *
vrdma_hybrid_backend_name(enum vrdma_hybrid_backend backend)
{
	return backend == VRDMA_HYBRID_BACKEND_DPDK ? "dpdk" : "tcp";
}

const char *
vrdma_hybrid_middle_policy_name(enum vrdma_hybrid_middle_policy policy)
{
	switch (policy) {
	case VRDMA_HYBRID_MIDDLE_TCP:
		return "tcp";
	case VRDMA_HYBRID_MIDDLE_DPDK:
		return "dpdk";
	case VRDMA_HYBRID_MIDDLE_REJECT:
	default:
		return "reject";
	}
}

enum vrdma_hybrid_route_result
vrdma_hybrid_classify(uint32_t payload_len, const struct vrdma_hybrid_cfg *cfg)
{
	struct vrdma_hybrid_cfg local;

	if (!cfg) {
		vrdma_hybrid_cfg_defaults(&local);
		cfg = &local;
	}

	if (cfg->small_max >= cfg->large_min)
		return VRDMA_HYBRID_ROUTE_INVALID;

	if (payload_len <= cfg->small_max)
		return VRDMA_HYBRID_ROUTE_TCP;
	if (payload_len >= cfg->large_min)
		return VRDMA_HYBRID_ROUTE_DPDK;
	return VRDMA_HYBRID_ROUTE_MIDDLE;
}

int
vrdma_hybrid_resolve_backend(uint32_t payload_len,
			     const struct vrdma_hybrid_cfg *cfg,
			     struct vrdma_hybrid_stats *stats)
{
	enum vrdma_hybrid_route_result route;

	route = vrdma_hybrid_classify(payload_len, cfg);
	switch (route) {
	case VRDMA_HYBRID_ROUTE_TCP:
		if (stats)
			stats->route_tcp++;
		return VRDMA_HYBRID_BACKEND_TCP;
	case VRDMA_HYBRID_ROUTE_DPDK:
		if (stats)
			stats->route_dpdk++;
		return VRDMA_HYBRID_BACKEND_DPDK;
	case VRDMA_HYBRID_ROUTE_MIDDLE:
		if (stats)
			stats->route_middle++;
		switch (cfg ? cfg->middle_policy : VRDMA_HYBRID_MIDDLE_REJECT) {
		case VRDMA_HYBRID_MIDDLE_TCP:
			return VRDMA_HYBRID_BACKEND_TCP;
		case VRDMA_HYBRID_MIDDLE_DPDK:
			return VRDMA_HYBRID_BACKEND_DPDK;
		case VRDMA_HYBRID_MIDDLE_REJECT:
		default:
			return VRDMA_HYBRID_ROUTE_INVALID;
		}
	case VRDMA_HYBRID_ROUTE_INVALID:
	default:
		if (stats)
			stats->route_invalid++;
		return VRDMA_HYBRID_ROUTE_INVALID;
	}
}

enum vrdma_hybrid_backend
vrdma_hybrid_control_backend(void)
{
	return VRDMA_HYBRID_BACKEND_TCP;
}
