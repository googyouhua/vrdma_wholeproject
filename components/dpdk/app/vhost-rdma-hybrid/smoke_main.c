/* SPDX-License-Identifier: BSD-3-Clause */

#include "hybrid_fabric_dispatch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
usage(const char *prog)
{
	fprintf(stderr,
		"%s [--sizes list] [--tcp-path path]\n"
		"  Smoke-test hybrid routing (stub dispatch, no DPDK EAL).\n"
		"  Env: VRDMA_HYBRID_SMALL_MAX, VRDMA_HYBRID_LARGE_MIN,\n"
		"       VRDMA_HYBRID_MIDDLE_POLICY (reject|tcp|dpdk)\n",
		prog);
}

int
main(int argc, char **argv)
{
	struct vrdma_hybrid_fabric_state st;
	struct vrdma_hybrid_fabric_cfg cfg = {
		.tcp_path = "tcp-listen://0.0.0.0:19000",
		.dpdk_port_id = 0,
		.dpdk_queue_num = 1,
		.dpdk_mtu = 1500,
		.backend_id = 1,
	};
	uint32_t sizes[] = {64, 4096, 8192, 65536, 256 * 1024};
	unsigned int n_sizes = sizeof(sizes) / sizeof(sizes[0]);
	const char *sizes_arg = NULL;
	int ret;
	unsigned int i;

	for (i = 1; i < (unsigned int)argc; i++) {
		if (strcmp(argv[i], "--sizes") == 0 && i + 1 < (unsigned int)argc) {
			sizes_arg = argv[++i];
		} else if (strcmp(argv[i], "--tcp-path") == 0 &&
			   i + 1 < (unsigned int)argc) {
			cfg.tcp_path = argv[++i];
		} else if (strcmp(argv[i], "-h") == 0 ||
			   strcmp(argv[i], "--help") == 0) {
			usage(argv[0]);
			return EXIT_SUCCESS;
		} else {
			usage(argv[0]);
			return EXIT_FAILURE;
		}
	}

	ret = vrdma_hybrid_fabric_init(&st, &cfg);
	if (ret != 0) {
		fprintf(stderr, "init failed: %d\n", ret);
		return EXIT_FAILURE;
	}

	printf("hybrid smoke: small_max=%u large_min=%u middle=%s\n",
	       st.cfg.router.small_max, st.cfg.router.large_min,
	       vrdma_hybrid_middle_policy_name(st.cfg.router.middle_policy));

	if (sizes_arg) {
		char *copy = strdup(sizes_arg);
		char *tok = strtok(copy, ",");
		n_sizes = 0;
		while (tok) {
			uint32_t sz = (uint32_t)strtoul(tok, NULL, 10);
			int backend = vrdma_hybrid_resolve_backend(sz, &st.cfg.router,
								   &st.stats);
			printf("  size=%u -> %s\n", sz,
			       backend < 0 ? "INVALID" :
			       vrdma_hybrid_backend_name((enum vrdma_hybrid_backend)backend));
			ret = vrdma_hybrid_fabric_send_wr(&st, 1, sz, 9000 + n_sizes);
			if (ret != 0 && backend >= 0) {
				fprintf(stderr, "send_wr failed for size=%u: %d\n", sz, ret);
				free(copy);
				vrdma_hybrid_fabric_fini(&st);
				return EXIT_FAILURE;
			}
			tok = strtok(NULL, ",");
			n_sizes++;
		}
		free(copy);
	} else {
		for (i = 0; i < n_sizes; i++) {
			ret = vrdma_hybrid_fabric_send_wr(&st, 1, sizes[i], 8000 + i);
			if (ret != 0 && sizes[i] != 8192) {
				fprintf(stderr, "send_wr failed for size=%u: %d\n",
					sizes[i], ret);
				vrdma_hybrid_fabric_fini(&st);
				return EXIT_FAILURE;
			}
		}
	}

	printf("stats: tcp=%llu dpdk=%llu middle=%llu invalid=%llu\n",
	       (unsigned long long)st.stats.route_tcp,
	       (unsigned long long)st.stats.route_dpdk,
	       (unsigned long long)st.stats.route_middle,
	       (unsigned long long)st.stats.route_invalid);

	vrdma_hybrid_fabric_fini(&st);
	return EXIT_SUCCESS;
}
