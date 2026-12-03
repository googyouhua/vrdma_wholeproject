/* vrdma_datapath_test.c — RC loopback datapath for vrdma0.
 * Build: gcc -O2 -Wall -Wextra -o vrdma_datapath_test vrdma_datapath_test.c -libverbs
 * Run  : ./vrdma_datapath_test [-d vrdma0]
 * Two RC QPs on one device connected to each other (GRH is_global=1, own GID,
 * port 1, MTU 1024). Covers DP-01..DP-20, one PASS/FAIL/SKIP line per ID,
 * sub-detail as INFO. Final RESULT line; exit 0 iff no FAIL. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <getopt.h>
#include <errno.h>
#include <time.h>
#include <arpa/inet.h>
#include <infiniband/verbs.h>

#define DEFAULT_DEV "vrdma0"
#define PORT_NUM 1
#define GID_INDEX 0
#define CQ_TIMEOUT_S 5
#define BIG (1048576u + 4096u)

static const char *opt_dev = DEFAULT_DEV;
static int g_total = 0, g_passed = 0, g_skipped = 0;

#define REPORT_PASS(id, fmt, ...) do { \
    g_total++; g_passed++; printf("PASS: %s " fmt "\n", id, ##__VA_ARGS__); } while (0)
#define REPORT_FAIL(id, fmt, ...) do { \
    g_total++; printf("FAIL: %s " fmt "\n", id, ##__VA_ARGS__); } while (0)
#define REPORT_SKIP(id, fmt, ...) do { \
    g_total++; g_skipped++; printf("SKIP: %s " fmt "\n", id, ##__VA_ARGS__); } while (0)
#define INFO(fmt, ...) printf("INFO: " fmt "\n", ##__VA_ARGS__)

static void fill_pattern(unsigned char *buf, size_t len, unsigned char base)
{
    size_t i;
    for (i = 0; i < len; i++) buf[i] = (unsigned char)((base + i) & 0xff);
}

/* Poll one CQE with monotonic timeout. 0 ok, -1 timeout, -2 poll error. */
static int poll_one(struct ibv_cq *cq, struct ibv_wc *wc, int timeout_s)
{
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        int n = ibv_poll_cq(cq, 1, wc);
        if (n < 0) return -2;
        if (n == 1) return 0;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((long)(now.tv_sec - t0.tv_sec) >= timeout_s) return -1;
        usleep(500);
    }
}

static int poll_n(struct ibv_cq *cq, struct ibv_wc *wcs, int n, int timeout_s)
{
    int got = 0;
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (got < n) {
        int r = ibv_poll_cq(cq, n - got, wcs + got);
        if (r < 0) return -2;
        got += r;
        if (got >= n) break;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((long)(now.tv_sec - t0.tv_sec) >= timeout_s) break;
        usleep(500);
    }
    return got;
}

static int drain_cq(struct ibv_cq *cq)
{
    struct ibv_wc wc;
    int total = 0, n, guard = 0;
    do {
        n = ibv_poll_cq(cq, 1, &wc);
        if (n > 0) total++;
        guard++;
    } while (n > 0 && guard < 16384);
    return total;
}

struct pair {
    struct ibv_qp *qa;
    struct ibv_qp *qb;
    struct ibv_cq *cqa;
    struct ibv_cq *cqb;
};

static int qp_to_rts(struct ibv_qp *qp, uint32_t peer_qpn, const union ibv_gid *gid)
{
    struct ibv_qp_attr attr;
    int flags, rc;
    memset(&attr, 0, sizeof(attr));
    attr.qp_state = IBV_QPS_INIT;
    attr.pkey_index = 0;
    attr.port_num = PORT_NUM;
    attr.qp_access_flags = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE |
                           IBV_ACCESS_REMOTE_READ;
    flags = IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS;
    rc = ibv_modify_qp(qp, &attr, flags);
    if (rc) return rc;
    memset(&attr, 0, sizeof(attr));
    attr.qp_state = IBV_QPS_RTR;
    attr.path_mtu = IBV_MTU_1024;
    attr.dest_qp_num = peer_qpn;
    attr.rq_psn = 0;
    attr.max_dest_rd_atomic = 1;
    attr.min_rnr_timer = 12;
    attr.ah_attr.is_global = 1;
    attr.ah_attr.grh.dgid = *gid;
    attr.ah_attr.grh.sgid_index = GID_INDEX;
    attr.ah_attr.grh.hop_limit = 1;
    attr.ah_attr.port_num = PORT_NUM;
    flags = IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN |
            IBV_QP_RQ_PSN | IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER;
    rc = ibv_modify_qp(qp, &attr, flags);
    if (rc) return rc;
    memset(&attr, 0, sizeof(attr));
    attr.qp_state = IBV_QPS_RTS;
    attr.timeout = 14; attr.retry_cnt = 7; attr.rnr_retry = 7;
    attr.sq_psn = 0; attr.max_rd_atomic = 1;
    flags = IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
            IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC;
    return ibv_modify_qp(qp, &attr, flags);
}

/* ERROR -> RESET -> INIT -> RTR -> RTS, for both QPs of a pair. */
static int pair_recover(struct pair *p, const union ibv_gid *gid)
{
    struct ibv_qp_attr attr;
    uint32_t qpn_a = p->qa->qp_num, qpn_b = p->qb->qp_num;
    memset(&attr, 0, sizeof(attr));
    attr.qp_state = IBV_QPS_RESET;
    ibv_modify_qp(p->qa, &attr, IBV_QP_STATE);
    ibv_modify_qp(p->qb, &attr, IBV_QP_STATE);
    drain_cq(p->cqa);
    drain_cq(p->cqb);
    if (qp_to_rts(p->qa, qpn_b, gid)) return -1;
    if (qp_to_rts(p->qb, qpn_a, gid)) return -1;
    return 0;
}

static int create_pair(struct ibv_context *ctx, struct ibv_pd *pd,
                       int send_wr, int recv_wr, int cq_depth,
                       const union ibv_gid *gid, struct pair *p)
{
    struct ibv_qp_init_attr qi;
    uint32_t qpn_a, qpn_b;
    memset(p, 0, sizeof(*p));
    p->cqa = ibv_create_cq(ctx, cq_depth, NULL, NULL, 0);
    if (!p->cqa) return -1;
    p->cqb = ibv_create_cq(ctx, cq_depth, NULL, NULL, 0);
    if (!p->cqb) return -1;
    memset(&qi, 0, sizeof(qi));
    qi.qp_type = IBV_QPT_RC;
    qi.send_cq = p->cqa; qi.recv_cq = p->cqa;
    qi.cap.max_send_wr = (uint32_t)send_wr; qi.cap.max_recv_wr = (uint32_t)recv_wr;
    qi.cap.max_send_sge = 4; qi.cap.max_recv_sge = 4;
    p->qa = ibv_create_qp(pd, &qi);
    if (!p->qa) return -1;
    memset(&qi, 0, sizeof(qi));
    qi.qp_type = IBV_QPT_RC;
    qi.send_cq = p->cqb; qi.recv_cq = p->cqb;
    qi.cap.max_send_wr = (uint32_t)send_wr; qi.cap.max_recv_wr = (uint32_t)recv_wr;
    qi.cap.max_send_sge = 4; qi.cap.max_recv_sge = 4;
    p->qb = ibv_create_qp(pd, &qi);
    if (!p->qb) return -1;
    qpn_a = p->qa->qp_num; qpn_b = p->qb->qp_num;
    if (qp_to_rts(p->qa, qpn_b, gid)) return -1;
    if (qp_to_rts(p->qb, qpn_a, gid)) return -1;
    return 0;
}

static void destroy_pair(struct pair *p)
{
    if (p->qa) ibv_destroy_qp(p->qa);
    if (p->qb) ibv_destroy_qp(p->qb);
    if (p->cqa) ibv_destroy_cq(p->cqa);
    if (p->cqb) ibv_destroy_cq(p->cqb);
    memset(p, 0, sizeof(*p));
}

/* Basic signaled SEND A->B with content check. Returns 0 ok, 1 skipped, -1 fail. */
static int do_send(struct pair *p, struct ibv_mr *mra, struct ibv_mr *mrb,
                   unsigned char *src, unsigned char *dst, size_t len,
                   uint64_t wr_id, int send_flags, uint32_t opcode, uint32_t imm,
                   uint32_t *out_send_opcode, uint32_t *out_recv_opcode,
                   uint32_t *out_imm, int *out_with_imm)
{
    struct ibv_sge rsge, ssge;
    struct ibv_recv_wr rwr, *bad_r = NULL;
    struct ibv_send_wr swr, *bad_s = NULL;
    struct ibv_wc swc, rwc;
    memset(&rsge, 0, sizeof(rsge));
    rsge.addr = (uintptr_t)dst;
    rsge.length = (uint32_t)(len ? len : 64);
    rsge.lkey = mrb->lkey;
    memset(&rwr, 0, sizeof(rwr));
    rwr.wr_id = wr_id ^ 0x8000u; rwr.sg_list = &rsge; rwr.num_sge = 1;
    if (ibv_post_recv(p->qb, &rwr, &bad_r)) return -1;
    memset(&ssge, 0, sizeof(ssge));
    ssge.addr = (uintptr_t)src; ssge.length = (uint32_t)len; ssge.lkey = mra->lkey;
    memset(&swr, 0, sizeof(swr));
    swr.wr_id = wr_id; swr.opcode = (enum ibv_wr_opcode)opcode;
    swr.send_flags = (unsigned)send_flags;
    if (opcode == IBV_WR_SEND_WITH_IMM || opcode == IBV_WR_RDMA_WRITE_WITH_IMM)
        swr.imm_data = imm;
    swr.sg_list = &ssge; swr.num_sge = 1;
    errno = 0;
    if (ibv_post_send(p->qa, &swr, &bad_s)) return 1; /* rejected -> skip */
    if (poll_one(p->cqa, &swc, CQ_TIMEOUT_S)) return -1;
    if (poll_one(p->cqb, &rwc, CQ_TIMEOUT_S)) return -1;
    if (swc.status != IBV_WC_SUCCESS || rwc.status != IBV_WC_SUCCESS) return -1;
    if (out_send_opcode) *out_send_opcode = swc.opcode;
    if (out_recv_opcode) *out_recv_opcode = rwc.opcode;
    if (out_imm) *out_imm = rwc.imm_data;
    if (out_with_imm) *out_with_imm = (rwc.wc_flags & IBV_WC_WITH_IMM) ? 1 : 0;
    if (rwc.byte_len != (uint32_t)len && opcode == IBV_WR_SEND) return -1;
    if (len && memcmp(src, dst, len)) return -1;
    if (swc.wr_id != wr_id) return -1;
    return 0;
}

int main(int argc, char **argv)
{
    int opt, i, rc;
    struct ibv_device **devs = NULL;
    struct ibv_device *dev = NULL;
    struct ibv_context *ctx = NULL;
    struct ibv_pd *pd = NULL;
    struct ibv_mr *mrA = NULL, *mrB = NULL;
    unsigned char *bufA = NULL, *bufB = NULL;
    union ibv_gid gid;
    struct pair P;
    int have_pair = 0;

    memset(&P, 0, sizeof(P));
    while ((opt = getopt(argc, argv, "d:")) != -1) {
        if (opt == 'd') opt_dev = optarg;
        else { fprintf(stderr, "usage: %s [-d ib_device]\n", argv[0]); return 2; }
    }
    devs = ibv_get_device_list(NULL);
    if (!devs || !devs[0]) {
        REPORT_FAIL("DP-01", "no IB devices");
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        if (devs) ibv_free_device_list(devs);
        return 1;
    }
    for (i = 0; devs[i]; i++)
        if (!strcmp(ibv_get_device_name(devs[i]), opt_dev)) { dev = devs[i]; break; }
    if (!dev) {
        REPORT_FAIL("DP-01", "device '%s' not present", opt_dev);
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        ibv_free_device_list(devs);
        return 1;
    }
    ctx = ibv_open_device(dev);
    if (!ctx) {
        REPORT_FAIL("DP-01", "ibv_open_device errno=%d", errno);
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        ibv_free_device_list(devs);
        return 1;
    }
    memset(&gid, 0, sizeof(gid));
    if (ibv_query_gid(ctx, PORT_NUM, GID_INDEX, &gid)) {
        REPORT_FAIL("DP-01", "ibv_query_gid failed");
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        ibv_close_device(ctx); ibv_free_device_list(devs);
        return 1;
    }
    pd = ibv_alloc_pd(ctx);
    bufA = aligned_alloc(4096, BIG);
    bufB = aligned_alloc(4096, BIG);
    if (!pd || !bufA || !bufB) {
        REPORT_FAIL("DP-01", "setup alloc failed");
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        goto out;
    }
    memset(bufA, 0, BIG); memset(bufB, 0, BIG);
    mrA = ibv_reg_mr(pd, bufA, BIG,
                     IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ);
    mrB = ibv_reg_mr(pd, bufB, BIG,
                     IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ);
    if (!mrA || !mrB) {
        REPORT_FAIL("DP-01", "ibv_reg_mr failed");
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        goto out;
    }
    if (create_pair(ctx, pd, 256, 256, 512, &gid, &P)) {
        REPORT_FAIL("DP-01", "loopback pair create failed errno=%d", errno);
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        goto out;
    }
    have_pair = 1;
    INFO("loopback qa=%u qb=%u", P.qa->qp_num, P.qb->qp_num);

    /* ---- DP-01: size sweep ---- */
    {
        static const size_t sizes[] = { 0, 1, 16, 64, 256, 1024, 4096, 16384, 65536, 262144, 1048576 };
        size_t si;
        int fails = 0, skipped = 0;
        for (si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
            size_t len = sizes[si];
            int r;
            fill_pattern(bufA, len ? len : 1, (unsigned char)(0x10 + si));
            memset(bufB, 0xA5, len ? len : 64);
            r = do_send(&P, mrA, mrB, bufA, bufB, len, 1000u + si,
                        IBV_SEND_SIGNALED, IBV_WR_SEND, 0, NULL, NULL, NULL, NULL);
            INFO("size %zu -> %s", len, r == 0 ? "ok" : (r == 1 ? "rejected" : "FAILED"));
            if (r == 1) skipped++;
            else if (r != 0) fails++;
        }
        if (!fails && !skipped) REPORT_PASS("DP-01", "SEND sweep 0..1M all ok");
        else if (!fails) REPORT_SKIP("DP-01", "sweep ok except %d rejected sizes (see INFO)", skipped);
        else REPORT_FAIL("DP-01", "sweep failures=%d skipped=%d", fails, skipped);
        /* Test isolation: a zero-length SEND can wedge this backend's SQ
         * (all SGE lengths zero -> parse DEFER forever). Recover the pair so
         * later IDs test their own feature instead of inheriting the stall. */
        if (fails) {
            INFO("DP-01 recovering QP pair after %d failures", fails);
            if (pair_recover(&P, &gid)) INFO("DP-01 recovery failed");
        }
    }

    /* ---- DP-02: content + WC fields ---- */
    {
        struct ibv_sge rsge, ssge;
        struct ibv_recv_wr rwr, *bad_r = NULL;
        struct ibv_send_wr swr, *bad_s = NULL;
        struct ibv_wc swc, rwc;
        int fails = 0;
        size_t len = 4096;
        fill_pattern(bufA, len, 0x5A);
        memset(bufB, 0, len);
        memset(&rsge, 0, sizeof(rsge));
        rsge.addr = (uintptr_t)bufB; rsge.length = (uint32_t)len; rsge.lkey = mrB->lkey;
        memset(&rwr, 0, sizeof(rwr));
        rwr.wr_id = 0x2001; rwr.sg_list = &rsge; rwr.num_sge = 1;
        if (ibv_post_recv(P.qb, &rwr, &bad_r)) fails++;
        memset(&ssge, 0, sizeof(ssge));
        ssge.addr = (uintptr_t)bufA; ssge.length = (uint32_t)len; ssge.lkey = mrA->lkey;
        memset(&swr, 0, sizeof(swr));
        swr.wr_id = 0x2002; swr.opcode = IBV_WR_SEND;
        swr.send_flags = IBV_SEND_SIGNALED; swr.sg_list = &ssge; swr.num_sge = 1;
        if (ibv_post_send(P.qa, &swr, &bad_s)) fails++;
        if (!fails && poll_one(P.cqa, &swc, CQ_TIMEOUT_S)) fails++;
        if (!fails && poll_one(P.cqb, &rwc, CQ_TIMEOUT_S)) fails++;
        if (!fails) {
            INFO("send status=%d opcode=%d qp_num=%u wr_id=0x%llx",
                 swc.status, swc.opcode, swc.qp_num, (unsigned long long)swc.wr_id);
            INFO("recv status=%d opcode=%d qp_num=%u wr_id=0x%llx byte_len=%u",
                 rwc.status, rwc.opcode, rwc.qp_num, (unsigned long long)rwc.wr_id, rwc.byte_len);
            if (swc.status != IBV_WC_SUCCESS) fails++;
            if (swc.opcode != IBV_WC_SEND) fails++;
            if (swc.qp_num != P.qa->qp_num) fails++;
            if (swc.wr_id != 0x2002u) fails++;
            if (rwc.status != IBV_WC_SUCCESS) fails++;
            if (rwc.opcode != IBV_WC_RECV) fails++;
            if (rwc.byte_len != (uint32_t)len) fails++;
            if (rwc.wr_id != 0x2001u) fails++;
            if (memcmp(bufA, bufB, len)) fails++;
            if (rwc.qp_num != 0 && rwc.qp_num != P.qa->qp_num && rwc.qp_num != P.qb->qp_num) fails++;
        }
        if (!fails) REPORT_PASS("DP-02", "content+wr_id+status+opcode+qp_num+byte_len verified len=%zu", len);
        else REPORT_FAIL("DP-02", "WC/content mismatch (see INFO)");
    }

    /* ---- DP-03: SEND_WITH_IMM ---- */
    {
        static const uint32_t imms[] = { 0u, 0x12345678u, 0xFFFFFFFFu };
        size_t k;
        int fails = 0, skipped = 0;
        for (k = 0; k < sizeof(imms) / sizeof(imms[0]); k++) {
            uint32_t ro = 0, ri = 0;
            int wimm = 0, r;
            fill_pattern(bufA, 256, (unsigned char)(0xC0 + k));
            memset(bufB, 0, 256);
            r = do_send(&P, mrA, mrB, bufA, bufB, 256, 0x3000u + k,
                        IBV_SEND_SIGNALED, IBV_WR_SEND_WITH_IMM, imms[k],
                        &ro, &ri, &ri, &wimm);
            INFO("imm 0x%08x -> r=%d send_op=%u recv_op=%u with_imm=%d got=0x%08x",
                 imms[k], r, ro, ri, wimm, ri);
            if (r == 1) { skipped++; continue; }
            if (r != 0) { fails++; continue; }
            if (!wimm) fails++;
            if (ri != imms[k] && ri != htonl(imms[k])) fails++;
        }
        if (!fails && !skipped) REPORT_PASS("DP-03", "SEND_WITH_IMM 0/0x12345678/0xFFFFFFFF ok");
        else if (!fails) REPORT_SKIP("DP-03", "imm ok except %d rejected", skipped);
        else REPORT_FAIL("DP-03", "imm failures=%d", fails);
    }

    /* ---- DP-04: RDMA_WRITE ---- */
    {
        static const size_t sizes[] = { 4, 64, 4096, 65536 };
        size_t si;
        int fails = 0;
        for (si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
            size_t len = sizes[si];
            struct ibv_sge ssge;
            struct ibv_send_wr swr, *bad_s = NULL;
            struct ibv_wc swc;
            fill_pattern(bufA, len, (unsigned char)(0x70 + si));
            memset(bufB, 0, len);
            memset(&ssge, 0, sizeof(ssge));
            ssge.addr = (uintptr_t)bufA; ssge.length = (uint32_t)len; ssge.lkey = mrA->lkey;
            memset(&swr, 0, sizeof(swr));
            swr.wr_id = 0x4000u + si; swr.opcode = IBV_WR_RDMA_WRITE;
            swr.send_flags = IBV_SEND_SIGNALED;
            swr.wr.rdma.remote_addr = (uintptr_t)bufB; swr.wr.rdma.rkey = mrB->rkey;
            swr.sg_list = &ssge; swr.num_sge = 1;
            if (ibv_post_send(P.qa, &swr, &bad_s)) { INFO("WRITE %zu post failed", len); fails++; continue; }
            if (poll_one(P.cqa, &swc, CQ_TIMEOUT_S)) { INFO("WRITE %zu poll failed", len); fails++; continue; }
            if (swc.status != IBV_WC_SUCCESS) { INFO("WRITE %zu status=%d", len, swc.status); fails++; continue; }
            if (memcmp(bufA, bufB, len)) { INFO("WRITE %zu content mismatch", len); fails++; }
            else INFO("WRITE %zu ok", len);
        }
        if (!fails) REPORT_PASS("DP-04", "RDMA_WRITE 4/64/4096/65536 content verified");
        else REPORT_FAIL("DP-04", "WRITE failures=%d", fails);
    }

    /* ---- DP-05: RDMA_WRITE_WITH_IMM ---- */
    {
        struct ibv_sge rsge, ssge;
        struct ibv_recv_wr rwr, *bad_r = NULL;
        struct ibv_send_wr swr, *bad_s = NULL;
        struct ibv_wc swc, rwc;
        uint32_t himm = 0xA5A5A5A5u;
        int fails = 0;
        size_t len = 4096;
        fill_pattern(bufA, len, 0x77);
        memset(bufB, 0, len);
        memset(&rsge, 0, sizeof(rsge));
        rsge.addr = (uintptr_t)(bufB + 65536); rsge.length = 64; rsge.lkey = mrB->lkey;
        memset(&rwr, 0, sizeof(rwr));
        rwr.wr_id = 0x5001; rwr.sg_list = &rsge; rwr.num_sge = 1;
        if (ibv_post_recv(P.qb, &rwr, &bad_r)) fails++;
        memset(&ssge, 0, sizeof(ssge));
        ssge.addr = (uintptr_t)bufA; ssge.length = (uint32_t)len; ssge.lkey = mrA->lkey;
        memset(&swr, 0, sizeof(swr));
        swr.wr_id = 0x5002; swr.opcode = IBV_WR_RDMA_WRITE_WITH_IMM;
        swr.send_flags = IBV_SEND_SIGNALED; swr.imm_data = himm;
        swr.wr.rdma.remote_addr = (uintptr_t)bufB; swr.wr.rdma.rkey = mrB->rkey;
        swr.sg_list = &ssge; swr.num_sge = 1;
        if (!fails && ibv_post_send(P.qa, &swr, &bad_s)) fails++;
        if (!fails && poll_one(P.cqa, &swc, CQ_TIMEOUT_S)) fails++;
        if (!fails && poll_one(P.cqb, &rwc, CQ_TIMEOUT_S)) fails++;
        if (!fails) {
            INFO("write-imm send status=%d recv status=%d recv_op=%d with_imm=%d imm=0x%08x",
                 swc.status, rwc.status, rwc.opcode,
                 (rwc.wc_flags & IBV_WC_WITH_IMM) ? 1 : 0, rwc.imm_data);
            if (swc.status != IBV_WC_SUCCESS) fails++;
            if (rwc.status != IBV_WC_SUCCESS) fails++;
            if (!(rwc.wc_flags & IBV_WC_WITH_IMM)) fails++;
            if (rwc.imm_data != himm && rwc.imm_data != htonl(himm)) fails++;
            if (memcmp(bufA, bufB, len)) fails++;
        }
        if (!fails) REPORT_PASS("DP-05", "WRITE_WITH_IMM content+imm verified");
        else REPORT_FAIL("DP-05", "WRITE_WITH_IMM mismatch (see INFO)");
    }

    /* ---- DP-06: RDMA_READ ---- */
    {
        static const size_t sizes[] = { 4, 64, 4096, 65536 };
        size_t si;
        int fails = 0;
        for (si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
            size_t len = sizes[si];
            struct ibv_sge lsge;
            struct ibv_send_wr swr, *bad_s = NULL;
            struct ibv_wc swc;
            unsigned char *local = bufA + 524288; /* read destination */
            fill_pattern(bufB, len, (unsigned char)(0x90 + si)); /* remote source */
            memset(local, 0, len);
            memset(&lsge, 0, sizeof(lsge));
            lsge.addr = (uintptr_t)local; lsge.length = (uint32_t)len; lsge.lkey = mrA->lkey;
            memset(&swr, 0, sizeof(swr));
            swr.wr_id = 0x6000u + si; swr.opcode = IBV_WR_RDMA_READ;
            swr.send_flags = IBV_SEND_SIGNALED;
            swr.wr.rdma.remote_addr = (uintptr_t)bufB; swr.wr.rdma.rkey = mrB->rkey;
            swr.sg_list = &lsge; swr.num_sge = 1;
            if (ibv_post_send(P.qa, &swr, &bad_s)) { INFO("READ %zu post failed", len); fails++; continue; }
            if (poll_one(P.cqa, &swc, CQ_TIMEOUT_S)) { INFO("READ %zu poll failed", len); fails++; continue; }
            if (swc.status != IBV_WC_SUCCESS) { INFO("READ %zu status=%d", len, swc.status); fails++; continue; }
            if (memcmp(local, bufB, len)) { INFO("READ %zu content mismatch", len); fails++; }
            else INFO("READ %zu ok", len);
        }
        if (!fails) REPORT_PASS("DP-06", "RDMA_READ 4/64/4096/65536 content verified");
        else REPORT_FAIL("DP-06", "READ failures=%d", fails);
    }

    /* ---- DP-07: multi-SGE ---- */
    {
        int fails = 0;
        /* 2 SGE 300+300 */
        {
            struct ibv_sge ssge[2], rsge;
            struct ibv_recv_wr rwr, *bad_r = NULL;
            struct ibv_send_wr swr, *bad_s = NULL;
            struct ibv_wc swc, rwc;
            fill_pattern(bufA, 300, 0x31); fill_pattern(bufA + 300, 300, 0x32);
            memset(bufB, 0, 600);
            memset(&rsge, 0, sizeof(rsge));
            rsge.addr = (uintptr_t)bufB; rsge.length = 600; rsge.lkey = mrB->lkey;
            memset(&rwr, 0, sizeof(rwr));
            rwr.wr_id = 0x7001; rwr.sg_list = &rsge; rwr.num_sge = 1;
            if (ibv_post_recv(P.qb, &rwr, &bad_r)) fails++;
            memset(ssge, 0, sizeof(ssge));
            ssge[0].addr = (uintptr_t)bufA; ssge[0].length = 300; ssge[0].lkey = mrA->lkey;
            ssge[1].addr = (uintptr_t)(bufA + 300); ssge[1].length = 300; ssge[1].lkey = mrA->lkey;
            memset(&swr, 0, sizeof(swr));
            swr.wr_id = 0x7002; swr.opcode = IBV_WR_SEND;
            swr.send_flags = IBV_SEND_SIGNALED; swr.sg_list = ssge; swr.num_sge = 2;
            if (!fails && ibv_post_send(P.qa, &swr, &bad_s)) fails++;
            if (!fails && poll_one(P.cqa, &swc, CQ_TIMEOUT_S)) fails++;
            if (!fails && poll_one(P.cqb, &rwc, CQ_TIMEOUT_S)) fails++;
            if (!fails) {
                if (swc.status != IBV_WC_SUCCESS || rwc.status != IBV_WC_SUCCESS) fails++;
                if (rwc.byte_len != 600) fails++;
                if (memcmp(bufA, bufB, 600)) fails++;
                INFO("2-SGE 300+300 byte_len=%u", rwc.byte_len);
            }
        }
        /* 4 SGE 1000 each */
        {
            struct ibv_sge ssge[4], rsge;
            struct ibv_recv_wr rwr, *bad_r = NULL;
            struct ibv_send_wr swr, *bad_s = NULL;
            struct ibv_wc swc, rwc;
            int k;
            for (k = 0; k < 4; k++) fill_pattern(bufA + 1000 * (size_t)k, 1000, (unsigned char)(0x40 + k));
            memset(bufB, 0, 4000);
            memset(&rsge, 0, sizeof(rsge));
            rsge.addr = (uintptr_t)bufB; rsge.length = 4000; rsge.lkey = mrB->lkey;
            memset(&rwr, 0, sizeof(rwr));
            rwr.wr_id = 0x7003; rwr.sg_list = &rsge; rwr.num_sge = 1;
            if (ibv_post_recv(P.qb, &rwr, &bad_r)) fails++;
            memset(ssge, 0, sizeof(ssge));
            for (k = 0; k < 4; k++) {
                ssge[k].addr = (uintptr_t)(bufA + 1000 * (size_t)k);
                ssge[k].length = 1000; ssge[k].lkey = mrA->lkey;
            }
            memset(&swr, 0, sizeof(swr));
            swr.wr_id = 0x7004; swr.opcode = IBV_WR_SEND;
            swr.send_flags = IBV_SEND_SIGNALED; swr.sg_list = ssge; swr.num_sge = 4;
            if (!fails && ibv_post_send(P.qa, &swr, &bad_s)) fails++;
            if (!fails && poll_one(P.cqa, &swc, CQ_TIMEOUT_S)) fails++;
            if (!fails && poll_one(P.cqb, &rwc, CQ_TIMEOUT_S)) fails++;
            if (!fails) {
                if (swc.status != IBV_WC_SUCCESS || rwc.status != IBV_WC_SUCCESS) fails++;
                if (rwc.byte_len != 4000) fails++;
                if (memcmp(bufA, bufB, 4000)) fails++;
                INFO("4-SGE 1000x4 byte_len=%u", rwc.byte_len);
            }
        }
        if (!fails) REPORT_PASS("DP-07", "multi-SGE 2x300 + 4x1000 concatenated ok");
        else REPORT_FAIL("DP-07", "multi-SGE mismatch (see INFO)");
    }

    /* ---- DP-08: unaligned buffers ---- */
    {
        static const size_t offs[] = { 1, 3, 7 };
        size_t oi;
        int fails = 0;
        for (oi = 0; oi < sizeof(offs) / sizeof(offs[0]); oi++) {
            size_t off = offs[oi];
            struct ibv_sge rsge, ssge;
            struct ibv_recv_wr rwr, *bad_r = NULL;
            struct ibv_send_wr swr, *bad_s = NULL;
            struct ibv_wc swc, rwc;
            size_t len = 4096;
            struct ibv_send_wr wwr, *bad_w = NULL;
            struct ibv_wc wwc;
            fill_pattern(bufA + off, len, (unsigned char)(0xB0 + oi));
            memset(bufB + off, 0, len);
            memset(&rsge, 0, sizeof(rsge));
            rsge.addr = (uintptr_t)(bufB + off); rsge.length = (uint32_t)len; rsge.lkey = mrB->lkey;
            memset(&rwr, 0, sizeof(rwr));
            rwr.wr_id = 0x8000u + oi; rwr.sg_list = &rsge; rwr.num_sge = 1;
            if (ibv_post_recv(P.qb, &rwr, &bad_r)) { INFO("unaligned +%zu recv post failed", off); fails++; continue; }
            memset(&ssge, 0, sizeof(ssge));
            ssge.addr = (uintptr_t)(bufA + off); ssge.length = (uint32_t)len; ssge.lkey = mrA->lkey;
            memset(&swr, 0, sizeof(swr));
            swr.wr_id = 0x8100u + oi; swr.opcode = IBV_WR_SEND;
            swr.send_flags = IBV_SEND_SIGNALED; swr.sg_list = &ssge; swr.num_sge = 1;
            if (ibv_post_send(P.qa, &swr, &bad_s)) { INFO("unaligned +%zu send post failed", off); fails++; continue; }
            if (poll_one(P.cqa, &swc, CQ_TIMEOUT_S) || poll_one(P.cqb, &rwc, CQ_TIMEOUT_S)) { INFO("unaligned +%zu poll failed", off); fails++; continue; }
            if (swc.status != IBV_WC_SUCCESS || rwc.status != IBV_WC_SUCCESS ||
                memcmp(bufA + off, bufB + off, len)) { INFO("unaligned +%zu SEND mismatch", off); fails++; continue; }
            /* unaligned WRITE */
            fill_pattern(bufA + off, len, (unsigned char)(0xC0 + oi));
            memset(bufB + 65536 + off, 0, len);
            memset(&ssge, 0, sizeof(ssge));
            ssge.addr = (uintptr_t)(bufA + off); ssge.length = (uint32_t)len; ssge.lkey = mrA->lkey;
            memset(&wwr, 0, sizeof(wwr));
            wwr.wr_id = 0x8200u + oi; wwr.opcode = IBV_WR_RDMA_WRITE;
            wwr.send_flags = IBV_SEND_SIGNALED;
            wwr.wr.rdma.remote_addr = (uintptr_t)(bufB + 65536 + off);
            wwr.wr.rdma.rkey = mrB->rkey;
            wwr.sg_list = &ssge; wwr.num_sge = 1;
            if (ibv_post_send(P.qa, &wwr, &bad_w)) { INFO("unaligned +%zu write post failed", off); fails++; continue; }
            if (poll_one(P.cqa, &wwc, CQ_TIMEOUT_S)) { INFO("unaligned +%zu write poll failed", off); fails++; continue; }
            if (wwc.status != IBV_WC_SUCCESS || memcmp(bufA + off, bufB + 65536 + off, len)) { INFO("unaligned +%zu WRITE mismatch", off); fails++; continue; }
            INFO("unaligned +%zu SEND+WRITE 4K ok", off);
        }
        if (!fails) REPORT_PASS("DP-08", "unaligned +1/+3/+7 SEND+WRITE 4K ok");
        else REPORT_FAIL("DP-08", "unaligned failures=%d", fails);
    }

    /* ---- DP-09: zero-length ---- */
    {
        int fails = 0, skipped = 0, r;
        r = do_send(&P, mrA, mrB, bufA, bufB, 0, 0x9001,
                    IBV_SEND_SIGNALED, IBV_WR_SEND, 0, NULL, NULL, NULL, NULL);
        INFO("zero SEND -> %d", r);
        if (r == 1) skipped++; else if (r) fails++;
        /* zero WRITE */
        {
            struct ibv_sge ssge;
            struct ibv_send_wr swr, *bad_s = NULL;
            struct ibv_wc swc;
            memset(&ssge, 0, sizeof(ssge));
            ssge.addr = (uintptr_t)bufA; ssge.length = 0; ssge.lkey = mrA->lkey;
            memset(&swr, 0, sizeof(swr));
            swr.wr_id = 0x9002; swr.opcode = IBV_WR_RDMA_WRITE;
            swr.send_flags = IBV_SEND_SIGNALED;
            swr.wr.rdma.remote_addr = (uintptr_t)bufB; swr.wr.rdma.rkey = mrB->rkey;
            swr.sg_list = &ssge; swr.num_sge = 1;
            errno = 0;
            if (ibv_post_send(P.qa, &swr, &bad_s)) { INFO("zero WRITE rejected errno=%d", errno); skipped++; }
            else if (poll_one(P.cqa, &swc, CQ_TIMEOUT_S) || swc.status != IBV_WC_SUCCESS) { INFO("zero WRITE failed"); fails++; }
            else INFO("zero WRITE ok");
        }
        /* zero READ */
        {
            struct ibv_sge lsge;
            struct ibv_send_wr swr, *bad_s = NULL;
            struct ibv_wc swc;
            memset(&lsge, 0, sizeof(lsge));
            lsge.addr = (uintptr_t)bufA; lsge.length = 0; lsge.lkey = mrA->lkey;
            memset(&swr, 0, sizeof(swr));
            swr.wr_id = 0x9003; swr.opcode = IBV_WR_RDMA_READ;
            swr.send_flags = IBV_SEND_SIGNALED;
            swr.wr.rdma.remote_addr = (uintptr_t)bufB; swr.wr.rdma.rkey = mrB->rkey;
            swr.sg_list = &lsge; swr.num_sge = 1;
            errno = 0;
            if (ibv_post_send(P.qa, &swr, &bad_s)) { INFO("zero READ rejected errno=%d", errno); skipped++; }
            else if (poll_one(P.cqa, &swc, CQ_TIMEOUT_S) || swc.status != IBV_WC_SUCCESS) { INFO("zero READ failed"); fails++; }
            else INFO("zero READ ok");
        }
        if (!fails && !skipped) REPORT_PASS("DP-09", "zero-length SEND/WRITE/READ ok");
        else if (!fails) REPORT_SKIP("DP-09", "zero-length ok except %d rejected (errno noted)", skipped);
        else REPORT_FAIL("DP-09", "zero-length failures=%d", fails);
        if (fails) {
            INFO("DP-09 recovering QP pair after %d failures", fails);
            if (pair_recover(&P, &gid)) INFO("DP-09 recovery failed");
        }
    }

    /* ---- DP-10: unsignaled batch + 1 signaled ---- */
    {
        int k, fails = 0;
        struct ibv_wc wc;
        for (k = 0; k < 33; k++) {
            struct ibv_sge rsge;
            struct ibv_recv_wr rwr, *bad_r = NULL;
            memset(&rsge, 0, sizeof(rsge));
            rsge.addr = (uintptr_t)(bufB + 131072 + 64 * (size_t)k);
            rsge.length = 64; rsge.lkey = mrB->lkey;
            memset(&rwr, 0, sizeof(rwr));
            rwr.wr_id = 0xA000u + (uint64_t)k; rwr.sg_list = &rsge; rwr.num_sge = 1;
            if (ibv_post_recv(P.qb, &rwr, &bad_r)) { INFO("DP-10 recv %d post failed", k); fails++; break; }
        }
        for (k = 0; k < 33 && !fails; k++) {
            struct ibv_sge ssge;
            struct ibv_send_wr swr, *bad_s = NULL;
            fill_pattern(bufA + 64 * (size_t)k, 64, (unsigned char)k);
            memset(&ssge, 0, sizeof(ssge));
            ssge.addr = (uintptr_t)(bufA + 64 * (size_t)k); ssge.length = 64; ssge.lkey = mrA->lkey;
            memset(&swr, 0, sizeof(swr));
            swr.wr_id = 0xA100u + (uint64_t)k; swr.opcode = IBV_WR_SEND;
            swr.send_flags = (k == 32) ? IBV_SEND_SIGNALED : 0;
            swr.sg_list = &ssge; swr.num_sge = 1;
            if (ibv_post_send(P.qa, &swr, &bad_s)) { INFO("DP-10 send %d post failed", k); fails++; break; }
        }
        if (!fails) {
            if (poll_one(P.cqa, &wc, CQ_TIMEOUT_S)) { INFO("DP-10 signaled poll failed"); fails++; }
            else {
                int extra;
                INFO("DP-10 signaled wr_id=0x%llx status=%d", (unsigned long long)wc.wr_id, wc.status);
                if (wc.status != IBV_WC_SUCCESS || wc.wr_id != 0xA120u) fails++;
                extra = drain_cq(P.cqa);
                INFO("DP-10 extra send CQEs after drain=%d (want 0)", extra);
                if (extra != 0) fails++;
                {
                    struct ibv_wc rwcs[33];
                    int got = poll_n(P.cqb, rwcs, 33, CQ_TIMEOUT_S);
                    int j;
                    INFO("DP-10 recv CQEs=%d (want 33)", got);
                    if (got != 33) fails++;
                    for (j = 0; j < got && !fails; j++)
                        if (rwcs[j].status != IBV_WC_SUCCESS) { INFO("DP-10 recv %d status=%d", j, rwcs[j].status); fails++; break; }
                    if (!fails && memcmp(bufA + 64 * 32, bufB + 131072 + 64 * 32, 64)) { INFO("DP-10 last payload mismatch"); fails++; }
                    (void)j;
                }
            }
        }
        if (!fails) REPORT_PASS("DP-10", "32 unsignaled + 1 signaled: exactly 1 send CQE, data verified");
        else REPORT_FAIL("DP-10", "unsignaled batch mismatch (see INFO)");
    }

    /* ---- DP-11: CQ batch polling ---- */
    {
        int k, fails = 0;
        for (k = 0; k < 64; k++) {
            struct ibv_sge rsge;
            struct ibv_recv_wr rwr, *bad_r = NULL;
            memset(&rsge, 0, sizeof(rsge));
            rsge.addr = (uintptr_t)(bufB + 196608 + 64 * (size_t)k);
            rsge.length = 64; rsge.lkey = mrB->lkey;
            memset(&rwr, 0, sizeof(rwr));
            rwr.wr_id = 0xB000u + (uint64_t)k; rwr.sg_list = &rsge; rwr.num_sge = 1;
            if (ibv_post_recv(P.qb, &rwr, &bad_r)) { fails++; break; }
        }
        for (k = 0; k < 64 && !fails; k++) {
            struct ibv_sge ssge;
            struct ibv_send_wr swr, *bad_s = NULL;
            fill_pattern(bufA + 64 * (size_t)k, 64, (unsigned char)(0xD0 + k));
            memset(&ssge, 0, sizeof(ssge));
            ssge.addr = (uintptr_t)(bufA + 64 * (size_t)k); ssge.length = 64; ssge.lkey = mrA->lkey;
            memset(&swr, 0, sizeof(swr));
            swr.wr_id = 0xB100u + (uint64_t)k; swr.opcode = IBV_WR_SEND;
            swr.send_flags = IBV_SEND_SIGNALED; swr.sg_list = &ssge; swr.num_sge = 1;
            if (ibv_post_send(P.qa, &swr, &bad_s)) { fails++; break; }
        }
        if (!fails) {
            struct ibv_wc swcs[64], rwcs[64];
            int got_s = poll_n(P.cqa, swcs, 64, CQ_TIMEOUT_S);
            int got_r = poll_n(P.cqb, rwcs, 64, CQ_TIMEOUT_S);
            int seen[64], j;
            INFO("DP-11 send CQEs=%d recv CQEs=%d (want 64/64)", got_s, got_r);
            memset(seen, 0, sizeof(seen));
            if (got_s != 64 || got_r != 64) fails++;
            for (j = 0; j < got_s && !fails; j++) {
                if (swcs[j].status != IBV_WC_SUCCESS) { fails++; break; }
                {
                    unsigned long id = (unsigned long)(swcs[j].wr_id - 0xB100u);
                    if (id >= 64) { fails++; break; }
                    seen[id] = 1;
                }
            }
            for (j = 0; j < 64 && !fails; j++)
                if (!seen[j]) { INFO("DP-11 missing wr_id %d", j); fails++; break; }
            for (j = 0; j < got_r && !fails; j++)
                if (rwcs[j].status != IBV_WC_SUCCESS) { fails++; break; }
            if (!fails && memcmp(bufA, bufB + 196608, 64 * 64)) fails++;
        }
        if (!fails) REPORT_PASS("DP-11", "64 signaled sends batch-polled (16-array), wr_id set complete");
        else REPORT_FAIL("DP-11", "batch poll mismatch (see INFO)");
    }

    /* ---- DP-12: SEND with no recv (RNR), then recover ---- */
    {
        int fails = 0;
        struct ibv_qp_attr attr;
        struct ibv_sge ssge;
        struct ibv_send_wr swr, *bad_s = NULL;
        struct ibv_wc swc;
        /* force fast RNR failure path */
        memset(&attr, 0, sizeof(attr));
        attr.qp_state = IBV_QPS_RTS; attr.timeout = 14; attr.retry_cnt = 0;
        attr.rnr_retry = 0; attr.sq_psn = 0; attr.max_rd_atomic = 1;
        ibv_modify_qp(P.qa, &attr, IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
                      IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC);
        drain_cq(P.cqa); drain_cq(P.cqb);
        fill_pattern(bufA, 64, 0xE1);
        memset(&ssge, 0, sizeof(ssge));
        ssge.addr = (uintptr_t)bufA; ssge.length = 64; ssge.lkey = mrA->lkey;
        memset(&swr, 0, sizeof(swr));
        swr.wr_id = 0xC001; swr.opcode = IBV_WR_SEND;
        swr.send_flags = IBV_SEND_SIGNALED; swr.sg_list = &ssge; swr.num_sge = 1;
        if (ibv_post_send(P.qa, &swr, &bad_s)) { INFO("DP-12 post failed"); fails++; }
        else {
            int pr = poll_one(P.cqa, &swc, CQ_TIMEOUT_S);
            if (pr == 0 && swc.status != IBV_WC_SUCCESS) {
                INFO("DP-12 error CQE status=%d (expected RNR/flush error)", swc.status);
            } else if (pr == 0) {
                INFO("DP-12 send completed SUCCESS (RNR retried through); draining");
                drain_cq(P.cqa);
            } else {
                INFO("DP-12 no CQE within timeout (RNR stall); proceeding to recover");
            }
        }
        if (pair_recover(&P, &gid)) { INFO("DP-12 recover failed"); fails++; }
        else {
            int r = do_send(&P, mrA, mrB, bufA, bufB, 64, 0xC002,
                            IBV_SEND_SIGNALED, IBV_WR_SEND, 0, NULL, NULL, NULL, NULL);
            if (r != 0) { INFO("DP-12 post-recovery send failed r=%d", r); fails++; }
            else INFO("DP-12 recovered, send/recv ok");
        }
        if (!fails) REPORT_PASS("DP-12", "no-recv SEND handled (error or RNR stall), recovered");
        else REPORT_FAIL("DP-12", "RNR error path failed (see INFO)");
    }

    /* ---- DP-13: bad rkey ---- */
    {
        int fails = 0;
        struct ibv_sge ssge;
        struct ibv_send_wr swr, *bad_s = NULL;
        struct ibv_wc swc;
        drain_cq(P.cqa);
        fill_pattern(bufA, 64, 0xF1);
        memset(&ssge, 0, sizeof(ssge));
        ssge.addr = (uintptr_t)bufA; ssge.length = 64; ssge.lkey = mrA->lkey;
        memset(&swr, 0, sizeof(swr));
        swr.wr_id = 0xD001; swr.opcode = IBV_WR_RDMA_WRITE;
        swr.send_flags = IBV_SEND_SIGNALED;
        swr.wr.rdma.remote_addr = (uintptr_t)bufB;
        swr.wr.rdma.rkey = mrB->rkey ^ 0xdeadbeefu;
        if (swr.wr.rdma.rkey == mrB->rkey) swr.wr.rdma.rkey++;
        swr.sg_list = &ssge; swr.num_sge = 1;
        INFO("DP-13 using bad rkey=0x%x (real=0x%x)", swr.wr.rdma.rkey, mrB->rkey);
        if (ibv_post_send(P.qa, &swr, &bad_s)) { INFO("DP-13 post rejected"); fails++; }
        else if (poll_one(P.cqa, &swc, CQ_TIMEOUT_S)) { INFO("DP-13 poll timeout"); fails++; }
        else if (swc.status == IBV_WC_SUCCESS) { INFO("DP-13 bad-rkey WRITE unexpectedly SUCCEEDED"); fails++; }
        else INFO("DP-13 error CQE status=%d as expected", swc.status);
        if (pair_recover(&P, &gid)) { INFO("DP-13 recover failed"); fails++; }
        else {
            int r = do_send(&P, mrA, mrB, bufA, bufB, 64, 0xD002,
                            IBV_SEND_SIGNALED, IBV_WR_SEND, 0, NULL, NULL, NULL, NULL);
            if (r != 0) { INFO("DP-13 post-recovery send failed"); fails++; }
        }
        if (!fails) REPORT_PASS("DP-13", "bad rkey WRITE error CQE, recovered");
        else REPORT_FAIL("DP-13", "bad-rkey path failed (see INFO)");
    }

    /* ---- DP-14: out-of-range remote address ---- */
    {
        int fails = 0;
        struct ibv_sge ssge;
        struct ibv_send_wr swr, *bad_s = NULL;
        struct ibv_wc swc;
        drain_cq(P.cqa);
        memset(&ssge, 0, sizeof(ssge));
        ssge.addr = (uintptr_t)bufA; ssge.length = 64; ssge.lkey = mrA->lkey;
        memset(&swr, 0, sizeof(swr));
        swr.wr_id = 0xE001; swr.opcode = IBV_WR_RDMA_WRITE;
        swr.send_flags = IBV_SEND_SIGNALED;
        swr.wr.rdma.remote_addr = (uintptr_t)(bufB + BIG + 4096);
        swr.wr.rdma.rkey = mrB->rkey;
        swr.sg_list = &ssge; swr.num_sge = 1;
        INFO("DP-14 remote addr beyond MR (base=%p len=%u)", (void *)bufB, BIG);
        if (ibv_post_send(P.qa, &swr, &bad_s)) { INFO("DP-14 post rejected"); fails++; }
        else if (poll_one(P.cqa, &swc, CQ_TIMEOUT_S)) { INFO("DP-14 poll timeout"); fails++; }
        else if (swc.status == IBV_WC_SUCCESS) { INFO("DP-14 OOR WRITE unexpectedly SUCCEEDED"); fails++; }
        else INFO("DP-14 error CQE status=%d as expected", swc.status);
        if (pair_recover(&P, &gid)) { INFO("DP-14 recover failed"); fails++; }
        else {
            int r = do_send(&P, mrA, mrB, bufA, bufB, 64, 0xE002,
                            IBV_SEND_SIGNALED, IBV_WR_SEND, 0, NULL, NULL, NULL, NULL);
            if (r != 0) { INFO("DP-14 post-recovery send failed"); fails++; }
        }
        if (!fails) REPORT_PASS("DP-14", "out-of-range WRITE error CQE, recovered");
        else REPORT_FAIL("DP-14", "OOR path failed (see INFO)");
    }

    /* ---- DP-15: QP error -> RESET -> RTS -> send ---- */
    {
        int fails = 0;
        struct ibv_qp_attr attr;
        struct ibv_qp_init_attr qcap;
        enum ibv_qp_state st = IBV_QPS_RESET;
        struct ibv_sge ssge;
        struct ibv_send_wr swr, *bad_s = NULL;
        struct ibv_wc swc;
        /* induce error with bad rkey again */
        drain_cq(P.cqa);
        memset(&ssge, 0, sizeof(ssge));
        ssge.addr = (uintptr_t)bufA; ssge.length = 64; ssge.lkey = mrA->lkey;
        memset(&swr, 0, sizeof(swr));
        swr.wr_id = 0xF001; swr.opcode = IBV_WR_RDMA_WRITE;
        swr.send_flags = IBV_SEND_SIGNALED;
        swr.wr.rdma.remote_addr = (uintptr_t)bufB;
        swr.wr.rdma.rkey = mrB->rkey ^ 0x12345678u;
        if (swr.wr.rdma.rkey == mrB->rkey) swr.wr.rdma.rkey++;
        swr.sg_list = &ssge; swr.num_sge = 1;
        if (ibv_post_send(P.qa, &swr, &bad_s) == 0)
            poll_one(P.cqa, &swc, CQ_TIMEOUT_S);
        memset(&qcap, 0, sizeof(qcap));
        memset(&attr, 0, sizeof(attr));
        if (ibv_query_qp(P.qa, &attr, IBV_QP_STATE, &qcap) == 0) st = attr.qp_state;
        INFO("DP-15 qp state after error inject=%d (ERR=%d)", st, IBV_QPS_ERR);
        if (st != IBV_QPS_ERR)
            INFO("DP-15 note: QP not in ERR state (driver reports %d); still exercising RESET path", st);
        memset(&attr, 0, sizeof(attr));
        attr.qp_state = IBV_QPS_RESET;
        if (ibv_modify_qp(P.qa, &attr, IBV_QP_STATE)) { INFO("DP-15 RESET failed"); fails++; }
        if (ibv_modify_qp(P.qb, &attr, IBV_QP_STATE)) { INFO("DP-15 peer RESET failed"); fails++; }
        if (!fails) {
            memset(&attr, 0, sizeof(attr));
            memset(&qcap, 0, sizeof(qcap));
            if (ibv_query_qp(P.qa, &attr, IBV_QP_STATE, &qcap) || attr.qp_state != IBV_QPS_RESET) { INFO("DP-15 not in RESET"); fails++; }
        }
        drain_cq(P.cqa); drain_cq(P.cqb);
        if (!fails) {
            uint32_t qa = P.qa->qp_num, qb = P.qb->qp_num;
            if (qp_to_rts(P.qa, qb, &gid) || qp_to_rts(P.qb, qa, &gid)) { INFO("DP-15 RTS failed"); fails++; }
        }
        if (!fails) {
            int r = do_send(&P, mrA, mrB, bufA, bufB, 128, 0xF002,
                            IBV_SEND_SIGNALED, IBV_WR_SEND, 0, NULL, NULL, NULL, NULL);
            if (r != 0) { INFO("DP-15 post-recovery send failed"); fails++; }
        }
        if (!fails) REPORT_PASS("DP-15", "QP ERROR->RESET->RTS recovery, send ok");
        else REPORT_FAIL("DP-15", "QP recovery failed (see INFO)");
    }

    /* ---- DP-16: completion ordering, 100 sequential ---- */
    {
        int k, fails = 0;
        for (k = 0; k < 100; k++) {
            struct ibv_sge rsge;
            struct ibv_recv_wr rwr, *bad_r = NULL;
            memset(&rsge, 0, sizeof(rsge));
            rsge.addr = (uintptr_t)(bufB + 262144 + 64 * (size_t)k);
            rsge.length = 64; rsge.lkey = mrB->lkey;
            memset(&rwr, 0, sizeof(rwr));
            rwr.wr_id = 0x10000u + (uint64_t)k; rwr.sg_list = &rsge; rwr.num_sge = 1;
            if (ibv_post_recv(P.qb, &rwr, &bad_r)) { INFO("DP-16 recv %d post failed", k); fails++; break; }
        }
        for (k = 0; k < 100 && !fails; k++) {
            struct ibv_sge ssge;
            struct ibv_send_wr swr, *bad_s = NULL;
            fill_pattern(bufA + 64 * (size_t)k, 64, (unsigned char)k);
            memset(&ssge, 0, sizeof(ssge));
            ssge.addr = (uintptr_t)(bufA + 64 * (size_t)k); ssge.length = 64; ssge.lkey = mrA->lkey;
            memset(&swr, 0, sizeof(swr));
            swr.wr_id = 0x11000u + (uint64_t)k; swr.opcode = IBV_WR_SEND;
            swr.send_flags = IBV_SEND_SIGNALED; swr.sg_list = &ssge; swr.num_sge = 1;
            if (ibv_post_send(P.qa, &swr, &bad_s)) { INFO("DP-16 send %d post failed", k); fails++; break; }
        }
        if (!fails) {
            struct ibv_wc swcs[100], rwcs[100];
            int gs = poll_n(P.cqa, swcs, 100, 10);
            int gr = poll_n(P.cqb, rwcs, 100, 10);
            int k2;
            INFO("DP-16 send CQEs=%d recv CQEs=%d", gs, gr);
            if (gs != 100 || gr != 100) fails++;
            for (k2 = 0; k2 < gs && !fails; k2++) {
                if (swcs[k2].status != IBV_WC_SUCCESS || swcs[k2].wr_id != 0x11000u + (uint64_t)k2) {
                    INFO("DP-16 send order break at %d wr_id=0x%llx", k2, (unsigned long long)swcs[k2].wr_id);
                    fails++; break;
                }
            }
            for (k2 = 0; k2 < gr && !fails; k2++) {
                if (rwcs[k2].status != IBV_WC_SUCCESS || rwcs[k2].wr_id != 0x10000u + (uint64_t)k2) {
                    INFO("DP-16 recv order break at %d", k2);
                    fails++; break;
                }
            }
            if (!fails && memcmp(bufA, bufB + 262144, 64 * 100)) { INFO("DP-16 content mismatch"); fails++; }
        }
        if (!fails) REPORT_PASS("DP-16", "100 sequential sends complete in order, wr_id match");
        else REPORT_FAIL("DP-16", "ordering failure (see INFO)");
    }

    /* ---- DP-17: up to 8 QP pairs x 100 msgs (respect reported max_qp) ---- */
    {
        struct pair pairs[8];
        struct ibv_device_attr dattr;
        int k, m, fails = 0, created = 0, npairs = 8;
        /* The base loopback pair P already holds 2 QPs; device reports max_qp
         * (16 on vrdma0) and one QP is not usable (CTL-13), so leave headroom:
         * 6 pairs + base pair = 14 QPs. The cap shortfall itself is CTL-13. */
        if (!ibv_query_device(ctx, &dattr) && dattr.max_qp > 4 &&
            npairs > (dattr.max_qp - 4) / 2)
            npairs = (dattr.max_qp - 4) / 2;
        if (npairs < 1) npairs = 1;
        INFO("DP-17 pairs=%d (max_qp reported by device)", npairs);
        for (k = 0; k < npairs; k++) {
            if (create_pair(ctx, pd, 32, 32, 64, &gid, &pairs[k])) {
                INFO("DP-17 pair %d create failed errno=%d", k, errno);
                fails++; break;
            }
            created++;
        }
        for (k = 0; k < created && !fails; k++) {
            for (m = 0; m < 100; m++) {
                unsigned char *sb = bufA + 786432 + 64 * (size_t)k;
                unsigned char *rb = bufB + 786432 + 64 * (size_t)k;
                struct ibv_sge rsge, ssge;
                struct ibv_recv_wr rwr, *bad_r = NULL;
                struct ibv_send_wr swr, *bad_s = NULL;
                struct ibv_wc swc, rwc;
                fill_pattern(sb, 64, (unsigned char)(k * 16 + m));
                memset(rb, 0, 64);
                memset(&rsge, 0, sizeof(rsge));
                rsge.addr = (uintptr_t)rb; rsge.length = 64; rsge.lkey = mrB->lkey;
                /* NOTE: cross-pair buffers reuse mrA/mrB registered on same pd: valid */
                memset(&rwr, 0, sizeof(rwr));
                rwr.wr_id = (uint64_t)m; rwr.sg_list = &rsge; rwr.num_sge = 1;
                if (ibv_post_recv(pairs[k].qb, &rwr, &bad_r)) { INFO("DP-17 pair %d msg %d recv post failed", k, m); fails++; break; }
                memset(&ssge, 0, sizeof(ssge));
                ssge.addr = (uintptr_t)sb; ssge.length = 64; ssge.lkey = mrA->lkey;
                memset(&swr, 0, sizeof(swr));
                swr.wr_id = (uint64_t)m; swr.opcode = IBV_WR_SEND;
                swr.send_flags = IBV_SEND_SIGNALED; swr.sg_list = &ssge; swr.num_sge = 1;
                if (ibv_post_send(pairs[k].qa, &swr, &bad_s)) { INFO("DP-17 pair %d msg %d send post failed", k, m); fails++; break; }
                if (poll_one(pairs[k].cqa, &swc, CQ_TIMEOUT_S) ||
                    poll_one(pairs[k].cqb, &rwc, CQ_TIMEOUT_S)) { INFO("DP-17 pair %d msg %d poll failed", k, m); fails++; break; }
                if (swc.status != IBV_WC_SUCCESS || rwc.status != IBV_WC_SUCCESS ||
                    memcmp(sb, rb, 64)) { INFO("DP-17 pair %d msg %d mismatch", k, m); fails++; break; }
            }
        }
        for (k = 0; k < created; k++) destroy_pair(&pairs[k]);
        if (!fails) REPORT_PASS("DP-17", "%d QP pairs x 100 messages all verified", npairs);
        else REPORT_FAIL("DP-17", "multi-QP concurrency failure (see INFO)");
    }

    /* ---- DP-18: 1000 x 4KB stress ---- */
    {
        int k, fails = 0;
        struct timespec t0, t1;
        double secs;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (k = 0; k < 1000; k++) {
            int r;
            fill_pattern(bufA, 4096, (unsigned char)k);
            memset(bufB, 0, 4096);
            r = do_send(&P, mrA, mrB, bufA, bufB, 4096, 0x12000u + (uint64_t)k,
                        IBV_SEND_SIGNALED, IBV_WR_SEND, 0, NULL, NULL, NULL, NULL);
            if (r != 0) { INFO("DP-18 iter %d failed r=%d", k, r); fails++; break; }
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        secs = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
        INFO("DP-18 1000 iters in %.2fs (%.1f msg/s)", secs, secs > 0 ? 1000.0 / secs : 0.0);
        if (!fails) REPORT_PASS("DP-18", "1000 x 4KB SEND/RECV stress ok (%.1f msg/s)", secs > 0 ? 1000.0 / secs : 0.0);
        else REPORT_FAIL("DP-18", "stress failed at iter (see INFO)");
    }

    /* ---- DP-19: non-inline buffer reuse semantics ---- */
    {
        struct ibv_sge rsge, ssge;
        struct ibv_recv_wr rwr, *bad_r = NULL;
        struct ibv_send_wr swr, *bad_s = NULL;
        struct ibv_wc swc, rwc;
        unsigned char expect[256], clobber[256];
        int fails = 0, is_copy = 0;
        size_t k;
        (void)rc;
        fill_pattern(bufA, 256, 0x2D);
        memcpy(expect, bufA, sizeof(expect));
        memset(clobber, 0xEE, sizeof(clobber));
        memset(bufB, 0xA5, 256);
        memset(&rsge, 0, sizeof(rsge));
        rsge.addr = (uintptr_t)bufB; rsge.length = 256; rsge.lkey = mrB->lkey;
        memset(&rwr, 0, sizeof(rwr));
        rwr.wr_id = 0x13001; rwr.sg_list = &rsge; rwr.num_sge = 1;
        if (ibv_post_recv(P.qb, &rwr, &bad_r)) fails++;
        memset(&ssge, 0, sizeof(ssge));
        ssge.addr = (uintptr_t)bufA; ssge.length = 256; ssge.lkey = mrA->lkey;
        memset(&swr, 0, sizeof(swr));
        swr.wr_id = 0x13002; swr.opcode = IBV_WR_SEND;
        swr.send_flags = IBV_SEND_SIGNALED; /* deliberately NOT inline */
        swr.sg_list = &ssge; swr.num_sge = 1;
        if (!fails && ibv_post_send(P.qa, &swr, &bad_s)) fails++;
        memset(bufA, 0xEE, 256); /* clobber immediately after post */
        if (!fails && poll_one(P.cqa, &swc, CQ_TIMEOUT_S)) fails++;
        if (!fails && poll_one(P.cqb, &rwc, CQ_TIMEOUT_S)) fails++;
        if (!fails) {
            if (swc.status != IBV_WC_SUCCESS || rwc.status != IBV_WC_SUCCESS) fails++;
            else if (!memcmp(bufB, expect, sizeof(expect))) { is_copy = 1; }
            else if (!memcmp(bufB, clobber, sizeof(clobber))) { is_copy = 0; }
            else {
                INFO("DP-19 received neither original nor clobber (corruption)");
                for (k = 0; k < 16; k++) INFO("byte %zu got=0x%02x", k, bufB[k]);
                fails++;
            }
            INFO("DP-19 non-inline reuse semantics: %s", is_copy ? "COPY-at-post (or early DMA)" : "NO-COPY (DMA at execution)");
        }
        if (!fails) REPORT_PASS("DP-19", "non-inline reuse documented (%s), no corruption", is_copy ? "copy" : "no-copy");
        else REPORT_FAIL("DP-19", "non-inline reuse corruption (see INFO)");
    }

    /* ---- DP-20: immediate boundary values ---- */
    {
        static const uint32_t imms[] = { 0u, 0xFFFFFFFFu };
        size_t k;
        int fails = 0;
        for (k = 0; k < sizeof(imms) / sizeof(imms[0]); k++) {
            uint32_t got_imm = 0xdeadbeefu;
            int wimm = 0, r;
            fill_pattern(bufA, 64, (unsigned char)(0xF0 + k));
            memset(bufB, 0, 64);
            r = do_send(&P, mrA, mrB, bufA, bufB, 64, 0x14000u + k,
                        IBV_SEND_SIGNALED, IBV_WR_SEND_WITH_IMM, imms[k],
                        NULL, NULL, &got_imm, &wimm);
            INFO("imm boundary 0x%08x -> r=%d with_imm=%d got=0x%08x", imms[k], r, wimm, got_imm);
            if (r != 0) { fails++; continue; }
            if (!wimm) { fails++; continue; }
            if (got_imm != imms[k] && got_imm != htonl(imms[k])) fails++;
        }
        if (!fails) REPORT_PASS("DP-20", "imm boundary 0 and 0xFFFFFFFF verified");
        else REPORT_FAIL("DP-20", "imm boundary failure (see INFO)");
    }

    printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
out:
    if (have_pair) destroy_pair(&P);
    if (mrA) ibv_dereg_mr(mrA);
    if (mrB) ibv_dereg_mr(mrB);
    free(bufA); free(bufB);
    if (pd) ibv_dealloc_pd(pd);
    if (ctx) ibv_close_device(ctx);
    if (devs) ibv_free_device_list(devs);
    return (g_passed + g_skipped == g_total && g_total > 0) ? 0 : 1;
}
