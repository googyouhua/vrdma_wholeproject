/* SPDX-License-Identifier: BSD-3-Clause */

#include "hybrid_router.h"
#include "hybrid_fabric_dispatch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures;

static void
expect_eq_int(const char *label, int got, int want)
{
	if (got == want)
		return;
	fprintf(stderr, "FAIL %s: got=%d want=%d\n", label, got, want);
	g_failures++;
}

static void
expect_eq_u64(const char *label, uint64_t got, uint64_t want)
{
	if (got == want)
		return;
	fprintf(stderr, "FAIL %s: got=%llu want=%llu\n", label,
		(unsigned long long)got, (unsigned long long)want);
	g_failures++;
}

static void
test_defaults(void)
{
	struct vrdma_hybrid_cfg cfg;
	struct vrdma_hybrid_stats stats = {0};
	int backend;

	vrdma_hybrid_cfg_defaults(&cfg);
	expect_eq_int("small_max", (int)cfg.small_max, 4096);
	expect_eq_int("large_min", (int)cfg.large_min, 65536);

	backend = vrdma_hybrid_resolve_backend(64, &cfg, &stats);
	expect_eq_int("64B->tcp", backend, VRDMA_HYBRID_BACKEND_TCP);
	expect_eq_u64("stats.tcp", stats.route_tcp, 1);

	backend = vrdma_hybrid_resolve_backend(4096, &cfg, &stats);
	expect_eq_int("4KB->tcp", backend, VRDMA_HYBRID_BACKEND_TCP);

	backend = vrdma_hybrid_resolve_backend(65536, &cfg, &stats);
	expect_eq_int("64KB->dpdk", backend, VRDMA_HYBRID_BACKEND_DPDK);
	expect_eq_u64("stats.dpdk", stats.route_dpdk, 1);

	backend = vrdma_hybrid_resolve_backend(256 * 1024, &cfg, &stats);
	expect_eq_int("256KB->dpdk", backend, VRDMA_HYBRID_BACKEND_DPDK);

	backend = vrdma_hybrid_resolve_backend(8192, &cfg, &stats);
	expect_eq_int("8KB middle reject", backend, VRDMA_HYBRID_ROUTE_INVALID);
	expect_eq_u64("stats.middle", stats.route_middle, 1);
}

static void
test_middle_tcp_policy(void)
{
	struct vrdma_hybrid_cfg cfg;
	int backend;

	vrdma_hybrid_cfg_defaults(&cfg);
	cfg.middle_policy = VRDMA_HYBRID_MIDDLE_TCP;
	backend = vrdma_hybrid_resolve_backend(8192, &cfg, NULL);
	expect_eq_int("8KB middle->tcp", backend, VRDMA_HYBRID_BACKEND_TCP);
}

static void
test_invalid_thresholds(void)
{
	struct vrdma_hybrid_cfg cfg;

	vrdma_hybrid_cfg_defaults(&cfg);
	cfg.small_max = 65536;
	cfg.large_min = 4096;
	expect_eq_int("invalid cfg classify",
		      (int)vrdma_hybrid_classify(100, &cfg),
		      (int)VRDMA_HYBRID_ROUTE_INVALID);
}

static void
test_dispatch_stub(void)
{
	struct vrdma_hybrid_fabric_state st;
	struct vrdma_hybrid_fabric_cfg cfg = {
		.tcp_path = "tcp-listen://0.0.0.0:19000",
		.dpdk_port_id = 0,
		.backend_id = 1,
	};
	int ret;

	ret = vrdma_hybrid_fabric_init(&st, &cfg);
	expect_eq_int("dispatch init", ret, 0);

	ret = vrdma_hybrid_fabric_send_wr(&st, 2, 64, 1001);
	expect_eq_int("dispatch send 64B", ret, 0);
	expect_eq_u64("dispatch stats.tcp", st.stats.route_tcp, 1);

	ret = vrdma_hybrid_fabric_send_wr(&st, 2, 128 * 1024, 1002);
	expect_eq_int("dispatch send 128KB", ret, 0);
	expect_eq_u64("dispatch stats.dpdk", st.stats.route_dpdk, 1);

	vrdma_hybrid_fabric_fini(&st);
}

int
main(void)
{
	test_defaults();
	test_middle_tcp_policy();
	test_invalid_thresholds();
	test_dispatch_stub();

	if (g_failures != 0) {
		fprintf(stderr, "%d test(s) failed\n", g_failures);
		return EXIT_FAILURE;
	}

	printf("hybrid_router: all tests passed\n");
	return EXIT_SUCCESS;
}
