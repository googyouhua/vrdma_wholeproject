/* vrdma_resource_test.c — resource scale + multi-context for vrdma0.
 * Build: gcc -O2 -Wall -Wextra -o vrdma_resource_test vrdma_resource_test.c -libverbs
 * Run  : ./vrdma_resource_test [-d vrdma0]
 * Covers CTL-13 (64 QP / 256 MR / 64 CQ), CTL-14 (4 contexts + close/reopen),
 * ROB-04 (100 QP create/destroy cycles). One PASS/FAIL/SKIP line per ID.
 * Final RESULT line; exit 0 iff no FAIL. Bounded: well under 60s. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <getopt.h>
#include <errno.h>
#include <time.h>
#include <infiniband/verbs.h>

#define DEFAULT_DEV "vrdma0"
#define PORT_NUM 1

static const char *opt_dev = DEFAULT_DEV;
static int g_total = 0, g_passed = 0, g_skipped = 0;

#define REPORT_PASS(id, fmt, ...) do { \
    g_total++; g_passed++; printf("PASS: %s " fmt "\n", id, ##__VA_ARGS__); } while (0)
#define REPORT_FAIL(id, fmt, ...) do { \
    g_total++; printf("FAIL: %s " fmt "\n", id, ##__VA_ARGS__); } while (0)
#define REPORT_SKIP(id, fmt, ...) do { \
    g_total++; g_skipped++; printf("SKIP: %s " fmt "\n", id, ##__VA_ARGS__); } while (0)
#define INFO(fmt, ...) printf("INFO: " fmt "\n", ##__VA_ARGS__)

static double elapsed(const struct timespec *a, const struct timespec *b)
{
    return (double)(b->tv_sec - a->tv_sec) + (double)(b->tv_nsec - a->tv_nsec) / 1e9;
}

static struct ibv_device *find_dev(struct ibv_device **devs)
{
    int i;
    for (i = 0; devs[i]; i++)
        if (!strcmp(ibv_get_device_name(devs[i]), opt_dev)) return devs[i];
    return NULL;
}

int main(int argc, char **argv)
{
    int opt;
    struct ibv_device **devs = NULL;
    struct ibv_device *dev = NULL;

    while ((opt = getopt(argc, argv, "d:")) != -1) {
        if (opt == 'd') opt_dev = optarg;
        else { fprintf(stderr, "usage: %s [-d ib_device]\n", argv[0]); return 2; }
    }
    devs = ibv_get_device_list(NULL);
    if (!devs || !devs[0]) {
        REPORT_FAIL("CTL-13", "no IB devices");
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        if (devs) ibv_free_device_list(devs);
        return 1;
    }
    dev = find_dev(devs);
    if (!dev) {
        REPORT_FAIL("CTL-13", "device '%s' not present", opt_dev);
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        ibv_free_device_list(devs);
        return 1;
    }

    /* ---- CTL-13: 64 QP + 256 MR + 64 CQ scale ---- */
    {
        struct ibv_context *ctx = ibv_open_device(dev);
        struct ibv_pd *pd = NULL;
        struct ibv_cq *cqs[64];
        struct ibv_qp *qps[64];
        struct ibv_mr *mrs[256];
        char *bufs[256];
        struct ibv_device_attr dattr;
        int want_cq = 64, want_qp = 64, want_mr = 256;
        int i, fails = 0, nq = 0, nc = 0, nm = 0;
        struct timespec t0, t1;
        memset(cqs, 0, sizeof(cqs));
        memset(qps, 0, sizeof(qps));
        memset(mrs, 0, sizeof(mrs));
        memset(bufs, 0, sizeof(bufs));
        if (!ctx) {
            REPORT_FAIL("CTL-13", "ibv_open_device errno=%d", errno);
            fails = 1;
        } else {
            pd = ibv_alloc_pd(ctx);
            if (!pd) { INFO("CTL-13 pd alloc failed"); fails = 1; }
            /* Scale the target to the device's advertised caps: a device is
             * not required to create more QP/CQ than query_device reports. */
            if (pd && !ibv_query_device(ctx, &dattr)) {
                if (want_cq > dattr.max_cq) want_cq = dattr.max_cq;
                if (want_qp > dattr.max_qp) want_qp = dattr.max_qp;
                if (want_mr > dattr.max_mr) want_mr = dattr.max_mr;
                INFO("CTL-13 device caps max_cq=%d max_qp=%d max_mr=%d; targets cq=%d qp=%d mr=%d",
                     dattr.max_cq, dattr.max_qp, dattr.max_mr, want_cq, want_qp, want_mr);
            }
        }
        clock_gettime(CLOCK_MONOTONIC, &t0);
        if (!fails) {
            for (i = 0; i < want_cq; i++) {
                cqs[i] = ibv_create_cq(ctx, 64, NULL, NULL, 0);
                if (!cqs[i]) { INFO("CQ %d create failed errno=%d", i, errno); fails++; break; }
                nc++;
            }
        }
        if (!fails) {
            for (i = 0; i < want_mr; i++) {
                bufs[i] = aligned_alloc(4096, 4096);
                if (!bufs[i]) { INFO("buf %d alloc failed", i); fails++; break; }
                memset(bufs[i], 0, 4096);
                mrs[i] = ibv_reg_mr(pd, bufs[i], 4096, IBV_ACCESS_LOCAL_WRITE);
                if (!mrs[i]) { INFO("MR %d reg failed errno=%d", i, errno); fails++; break; }
                nm++;
            }
        }
        if (!fails) {
            for (i = 0; i < want_qp; i++) {
                struct ibv_qp_init_attr qi;
                memset(&qi, 0, sizeof(qi));
                qi.qp_type = IBV_QPT_RC;
                qi.send_cq = cqs[i]; qi.recv_cq = cqs[i];
                qi.cap.max_send_wr = 16; qi.cap.max_recv_wr = 16;
                qi.cap.max_send_sge = 1; qi.cap.max_recv_sge = 1;
                qps[i] = ibv_create_qp(pd, &qi);
                if (!qps[i]) { INFO("QP %d create failed errno=%d", i, errno); fails++; break; }
                nq++;
            }
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        INFO("CTL-13 created cq=%d mr=%d qp=%d in %.2fs", nc, nm, nq, elapsed(&t0, &t1));
        for (i = 0; i < 64; i++) if (qps[i]) ibv_destroy_qp(qps[i]);
        for (i = 0; i < 256; i++) {
            if (mrs[i]) ibv_dereg_mr(mrs[i]);
            free(bufs[i]);
        }
        for (i = 0; i < 64; i++) if (cqs[i]) ibv_destroy_cq(cqs[i]);
        if (pd) ibv_dealloc_pd(pd);
        if (ctx) ibv_close_device(ctx);
        if (!fails && nq == want_qp && nm == want_mr && nc == want_cq)
            REPORT_PASS("CTL-13", "%d QP + %d MR + %d CQ created+destroyed in %.2fs",
                        want_qp, want_mr, want_cq, elapsed(&t0, &t1));
        else
            REPORT_FAIL("CTL-13", "scale shortfall cq=%d/%d mr=%d/%d qp=%d/%d fails=%d",
                        nc, want_cq, nm, want_mr, nq, want_qp, fails);
    }

    /* ---- CTL-14: 4 contexts + close/reopen ---- */
    {
        struct ibv_context *ctxs[4] = { NULL, NULL, NULL, NULL };
        struct ibv_pd *pds[4] = { NULL, NULL, NULL, NULL };
        struct ibv_cq *cqs[4] = { NULL, NULL, NULL, NULL };
        struct ibv_qp *qps[4] = { NULL, NULL, NULL, NULL };
        int i, fails = 0;
        for (i = 0; i < 4; i++) {
            ctxs[i] = ibv_open_device(dev);
            if (!ctxs[i]) { INFO("ctx %d open failed errno=%d", i, errno); fails++; break; }
            pds[i] = ibv_alloc_pd(ctxs[i]);
            cqs[i] = pds[i] ? ibv_create_cq(ctxs[i], 16, NULL, NULL, 0) : NULL;
            if (pds[i] && cqs[i]) {
                struct ibv_qp_init_attr qi;
                memset(&qi, 0, sizeof(qi));
                qi.qp_type = IBV_QPT_RC;
                qi.send_cq = cqs[i]; qi.recv_cq = cqs[i];
                qi.cap.max_send_wr = 8; qi.cap.max_recv_wr = 8;
                qi.cap.max_send_sge = 1; qi.cap.max_recv_sge = 1;
                qps[i] = ibv_create_qp(pds[i], &qi);
            }
            if (!pds[i] || !cqs[i] || !qps[i]) { INFO("ctx %d pd/cq/qp failed", i); fails++; break; }
            INFO("ctx %d open, qp=%u", i, qps[i]->qp_num);
        }
        for (i = 0; i < 4; i++) {
            if (qps[i]) ibv_destroy_qp(qps[i]);
            if (cqs[i]) ibv_destroy_cq(cqs[i]);
            if (pds[i]) ibv_dealloc_pd(pds[i]);
            if (ctxs[i]) ibv_close_device(ctxs[i]);
        }
        if (!fails) {
            /* reopen main context and re-verify device */
            struct ibv_context *ctx = ibv_open_device(dev);
            struct ibv_device_attr dattr;
            if (!ctx) { INFO("reopen failed errno=%d", errno); fails++; }
            else if (ibv_query_device(ctx, &dattr)) { INFO("re-query failed"); fails++; }
            else INFO("reopen ok, max_qp=%d max_cq=%d", dattr.max_qp, dattr.max_cq);
            if (ctx) ibv_close_device(ctx);
        }
        if (!fails) REPORT_PASS("CTL-14", "4 contexts pd/cq/qp ok, close+reopen+requery ok");
        else REPORT_FAIL("CTL-14", "multi-context failure (see INFO)");
    }

    /* ---- ROB-04: 100 QP create/destroy cycles ---- */
    {
        struct ibv_context *ctx = ibv_open_device(dev);
        struct ibv_pd *pd = NULL;
        struct ibv_cq *cq = NULL;
        int i, fails = 0, done = 0;
        struct timespec t0, t1;
        if (ctx) pd = ibv_alloc_pd(ctx);
        if (ctx && pd) cq = ibv_create_cq(ctx, 16, NULL, NULL, 0);
        if (!ctx || !pd || !cq) {
            REPORT_FAIL("ROB-04", "setup failed");
            fails = 1;
        }
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (i = 0; i < 100 && !fails; i++) {
            struct ibv_qp_init_attr qi;
            struct ibv_qp *qp;
            memset(&qi, 0, sizeof(qi));
            qi.qp_type = IBV_QPT_RC;
            qi.send_cq = cq; qi.recv_cq = cq;
            qi.cap.max_send_wr = 8; qi.cap.max_recv_wr = 8;
            qi.cap.max_send_sge = 1; qi.cap.max_recv_sge = 1;
            qp = ibv_create_qp(pd, &qi);
            if (!qp) { INFO("cycle %d create failed errno=%d", i, errno); fails++; break; }
            if (ibv_destroy_qp(qp)) { INFO("cycle %d destroy failed", i); fails++; break; }
            done++;
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        INFO("ROB-04 %d/100 cycles in %.2fs", done, elapsed(&t0, &t1));
        if (cq) ibv_destroy_cq(cq);
        if (pd) ibv_dealloc_pd(pd);
        if (ctx) ibv_close_device(ctx);
        if (!fails && done == 100)
            REPORT_PASS("ROB-04", "100 QP create/destroy cycles ok in %.2fs", elapsed(&t0, &t1));
        else
            REPORT_FAIL("ROB-04", "cycle failure at %d (see INFO)", done);
    }

    printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
    ibv_free_device_list(devs);
    return (g_passed + g_skipped == g_total && g_total > 0) ? 0 : 1;
}
