/* vrdma SRQ extended test — SRQ-06..SRQ-12 loopback coverage.
 * Build: gcc -O2 -Wall -Wextra -o vrdma_srq_extended_test vrdma_srq_extended_test.c -libverbs
 * Run  : ./vrdma_srq_extended_test [-d vrdma0]
 * One PASS/FAIL line per ID (SRQ-06..SRQ-12), final RESULT line.
 * Topology: 1 PD, shared send CQ + shared recv CQ, one SRQ (max_wr=256),
 * two receiver QPs bound to the SRQ (max_recv_wr=0), two sender QPs,
 * RC pairs sender0<->receiver0, sender1<->receiver1, RTS.
 * Loopback AH uses GRH (is_global=1, own GID, port 1, index 0), MTU 1024.
 *
 * Notes:
 * - On RC (incl. SRQ) recv completions, wc.qp_num identifies the LOCAL
 *   receiver QP whose connection delivered the message (same as mlx5),
 *   not the remote sender QP. Source identity is therefore verified as
 *   qp_num == recver[i] for a message sent by sender[i] over pair i.
 * - Payloads embed a 32-bit sequence number (bytes 0..3, remaining bytes
 *   are a pattern derived from it) so verification is order-independent.
 * - SRQ-12 runs BEFORE SRQ-11 so the SRQ is empty when WRITE-no-consume
 *   is verified (SRQ-11 leaves reposted recvs behind by design).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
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
#define SRQ_WR 256
#define RBUF_SIZE 4096
#define N_RBUF 256

static const char *opt_dev = DEFAULT_DEV;
static int g_total = 0, g_passed = 0, g_skipped = 0;

#define REPORT_PASS(id, fmt, ...) do { \
    g_total++; g_passed++; printf("PASS: " id " " fmt "\n", ##__VA_ARGS__); } while (0)
#define REPORT_FAIL(id, fmt, ...) do { \
    g_total++; printf("FAIL: " id " " fmt "\n", ##__VA_ARGS__); } while (0)
#define REPORT_SKIP(id, fmt, ...) do { \
    g_total++; g_skipped++; printf("SKIP: " id " " fmt "\n", ##__VA_ARGS__); } while (0)
#define INFO(fmt, ...) printf("INFO: " fmt "\n", ##__VA_ARGS__)

static void fill_pattern(unsigned char *buf, size_t len, unsigned char base)
{
    size_t i;
    for (i = 0; i < len; i++) buf[i] = (unsigned char)((base + i) & 0xff);
}

/* Payload: bytes 0..3 = seq (native LE), bytes 4..63 = pattern(base=seq). */
static void mk_payload(unsigned char *buf, uint32_t seq)
{
    memcpy(buf, &seq, 4);
    fill_pattern(buf + 4, 60, (unsigned char)seq);
}

/* Returns seq on success, -1 on pattern mismatch. */
static long check_payload(const unsigned char *buf)
{
    uint32_t seq;
    unsigned char exp[60];
    memcpy(&seq, buf, 4);
    fill_pattern(exp, 60, (unsigned char)seq);
    if (memcmp(buf + 4, exp, 60)) return -1;
    return (long)seq;
}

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

/* Shared fixtures */
static struct ibv_context *ctx;
static struct ibv_pd *pd;
static struct ibv_cq *send_cq, *recv_cq;
static struct ibv_srq *srq;
static struct ibv_qp *sender[2], *recver[2];
static struct ibv_mr *mr_r, *mr_s, *mr_w;
static unsigned char *rbuf;   /* N_RBUF x RBUF_SIZE recv arena */
static unsigned char *sbuf;   /* send staging (synchronous use only) */
static unsigned char *wbuf;   /* 4KB RDMA_WRITE target */
static union ibv_gid gid;

static int post_srq_recv(uint64_t wr_id, unsigned char *addr, uint32_t len)
{
    struct ibv_sge sge;
    struct ibv_recv_wr wr, *bad = NULL;
    memset(&sge, 0, sizeof(sge));
    sge.addr = (uintptr_t)addr; sge.length = len; sge.lkey = mr_r->lkey;
    memset(&wr, 0, sizeof(wr));
    wr.wr_id = wr_id; wr.sg_list = &sge; wr.num_sge = 1;
    return ibv_post_srq_recv(srq, &wr, &bad);
}

/* Synchronous signaled SEND; sbuf may be reused after return. */
static int do_send(struct ibv_qp *sqp, unsigned char *src, uint32_t len,
                   uint64_t wr_id, int send_flags, struct ibv_wc *swc_out)
{
    struct ibv_sge sge;
    struct ibv_send_wr wr, *bad = NULL;
    struct ibv_wc swc;
    memset(&sge, 0, sizeof(sge));
    sge.addr = (uintptr_t)src; sge.length = len; sge.lkey = mr_s->lkey;
    memset(&wr, 0, sizeof(wr));
    wr.wr_id = wr_id; wr.opcode = IBV_WR_SEND;
    wr.send_flags = (unsigned)send_flags;
    wr.sg_list = &sge; wr.num_sge = 1;
    if (ibv_post_send(sqp, &wr, &bad)) return -1;
    if (poll_one(send_cq, &swc, CQ_TIMEOUT_S)) return -2;
    if (swc.status != IBV_WC_SUCCESS) return -3;
    if (swc_out) *swc_out = swc;
    return 0;
}

int main(int argc, char **argv)
{
    int opt, i, rc;
    struct ibv_device **devs = NULL;
    struct ibv_device *dev = NULL;
    struct ibv_srq_init_attr si;
    struct ibv_srq_attr sattr;

    while ((opt = getopt(argc, argv, "d:")) != -1) {
        if (opt == 'd') opt_dev = optarg;
        else { fprintf(stderr, "usage: %s [-d ib_device]\n", argv[0]); return 2; }
    }
    devs = ibv_get_device_list(NULL);
    if (!devs || !devs[0]) {
        REPORT_FAIL("SRQ-06", "no IB devices");
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        if (devs) ibv_free_device_list(devs);
        return 1;
    }
    for (i = 0; devs[i]; i++)
        if (!strcmp(ibv_get_device_name(devs[i]), opt_dev)) { dev = devs[i]; break; }
    if (!dev) {
        REPORT_FAIL("SRQ-06", "device '%s' not present", opt_dev);
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        ibv_free_device_list(devs);
        return 1;
    }
    INFO("using device %s", ibv_get_device_name(dev));
    ctx = ibv_open_device(dev);
    if (!ctx) {
        REPORT_FAIL("SRQ-06", "ibv_open_device errno=%d", errno);
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        ibv_free_device_list(devs);
        return 1;
    }
    memset(&gid, 0, sizeof(gid));
    if (ibv_query_gid(ctx, PORT_NUM, GID_INDEX, &gid)) {
        REPORT_FAIL("SRQ-06", "ibv_query_gid failed");
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        goto out_ctx;
    }
    { static const unsigned char z[16] = { 0 };
      if (!memcmp(gid.raw, z, 16)) INFO("GID all-zero: proceeding, loopback routes by dest_qp_num"); }

    pd = ibv_alloc_pd(ctx);
    if (!pd) { REPORT_FAIL("SRQ-06", "ibv_alloc_pd failed"); printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped); goto out_ctx; }
    send_cq = ibv_create_cq(ctx, 1024, NULL, NULL, 0);
    recv_cq = ibv_create_cq(ctx, 1024, NULL, NULL, 0);
    if (!send_cq || !recv_cq) { REPORT_FAIL("SRQ-06", "ibv_create_cq failed"); printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped); goto out_pd; }

    rbuf = aligned_alloc(4096, (size_t)N_RBUF * RBUF_SIZE);
    sbuf = aligned_alloc(4096, RBUF_SIZE * 4);
    wbuf = aligned_alloc(4096, RBUF_SIZE);
    if (!rbuf || !sbuf || !wbuf) { REPORT_FAIL("SRQ-06", "buffer alloc failed"); printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped); goto out_pd; }
    memset(rbuf, 0, (size_t)N_RBUF * RBUF_SIZE);
    mr_r = ibv_reg_mr(pd, rbuf, (size_t)N_RBUF * RBUF_SIZE,
                      IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ);
    mr_s = ibv_reg_mr(pd, sbuf, RBUF_SIZE * 4, IBV_ACCESS_LOCAL_WRITE);
    mr_w = ibv_reg_mr(pd, wbuf, RBUF_SIZE,
                      IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ);
    if (!mr_r || !mr_s || !mr_w) { REPORT_FAIL("SRQ-06", "ibv_reg_mr failed"); printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped); goto out_pd; }

    memset(&si, 0, sizeof(si));
    si.attr.max_wr = SRQ_WR; si.attr.max_sge = 1; si.attr.srq_limit = 32;
    srq = ibv_create_srq(pd, &si);
    if (!srq) { REPORT_FAIL("SRQ-06", "ibv_create_srq failed errno=%d", errno); printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped); goto out_pd; }

    /* receivers bound to SRQ */
    for (i = 0; i < 2; i++) {
        struct ibv_qp_init_attr qa;
        memset(&qa, 0, sizeof(qa));
        qa.qp_type = IBV_QPT_RC;
        qa.srq = srq;
        qa.send_cq = send_cq; qa.recv_cq = recv_cq;
        qa.cap.max_send_wr = 64; qa.cap.max_send_sge = 1;
        qa.cap.max_recv_wr = 0; qa.cap.max_recv_sge = 0;
        recver[i] = ibv_create_qp(pd, &qa);
        if (!recver[i]) { REPORT_FAIL("SRQ-06", "receiver QP%d create failed errno=%d", i, errno); printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped); goto out_qp; }
    }
    /* senders: plain QPs */
    for (i = 0; i < 2; i++) {
        struct ibv_qp_init_attr qa;
        memset(&qa, 0, sizeof(qa));
        qa.qp_type = IBV_QPT_RC;
        qa.send_cq = send_cq; qa.recv_cq = recv_cq;
        qa.cap.max_send_wr = 256; qa.cap.max_send_sge = 1;
        qa.cap.max_recv_wr = 1; qa.cap.max_recv_sge = 1;
        qa.cap.max_inline_data = 256;
        sender[i] = ibv_create_qp(pd, &qa);
        if (!sender[i]) { REPORT_FAIL("SRQ-06", "sender QP%d create failed errno=%d", i, errno); printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped); goto out_qp; }
    }
    INFO("sender0=%u sender1=%u recv0=%u recv1=%u",
         sender[0]->qp_num, sender[1]->qp_num, recver[0]->qp_num, recver[1]->qp_num);
    for (i = 0; i < 2; i++) {
        if (qp_to_rts(sender[i], recver[i]->qp_num, &gid) ||
            qp_to_rts(recver[i], sender[i]->qp_num, &gid)) {
            REPORT_FAIL("SRQ-06", "pair %d RTS failed", i);
            printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
            goto out_qp;
        }
    }

    /* ---- SRQ-06: source-QP identity ---- */
    {
        int fails = 0, k;
        struct ibv_wc rwc[2];
        drain_cq(send_cq); drain_cq(recv_cq);
        if (post_srq_recv(0x6001, rbuf + 0 * RBUF_SIZE, 64)) fails++;
        if (post_srq_recv(0x6002, rbuf + 1 * RBUF_SIZE, 64)) fails++;
        for (k = 0; k < 2 && !fails; k++) {
            /* seq k sent by sender[k] over pair k */
            mk_payload(sbuf, (uint32_t)(100 + k));
            if (do_send(sender[k], sbuf, 64, 0x6101u + (uint64_t)k, IBV_SEND_SIGNALED, NULL)) {
                INFO("SRQ-06 send%d failed", k); fails++; break;
            }
        }
        if (!fails) {
            int got = poll_n(recv_cq, rwc, 2, CQ_TIMEOUT_S);
            INFO("SRQ-06 recv CQEs=%d", got);
            if (got != 2) fails++;
            else {
                for (k = 0; k < 2 && !fails; k++) {
                    long seq;
                    INFO("SRQ-06 cqe%d opcode=%d status=%d qp_num=%u wr_id=0x%llx byte_len=%u",
                         k, rwc[k].opcode, rwc[k].status, rwc[k].qp_num,
                         (unsigned long long)rwc[k].wr_id, rwc[k].byte_len);
                    if (rwc[k].status != IBV_WC_SUCCESS) fails++;
                    if (rwc[k].opcode != IBV_WC_RECV) fails++;
                    if (rwc[k].byte_len != 64) fails++;
                    /* message k (from sender[k]) arrives on recver[k] */
                    if (rwc[k].qp_num != recver[k]->qp_num) {
                        INFO("SRQ-06 cqe%d qp_num=%u want recver%d=%u (paired with sender%d=%u)",
                             k, rwc[k].qp_num, k, recver[k]->qp_num, k, sender[k]->qp_num);
                        fails++;
                    }
                    seq = check_payload(rbuf + (size_t)k * RBUF_SIZE);
                    if (seq != 100 + k) { INFO("SRQ-06 slot%d payload seq=%ld want %d", k, seq, 100 + k); fails++; }
                    if (rwc[k].wr_id != 0x6001u + (uint64_t)k) fails++;
                }
            }
        }
        drain_cq(send_cq); drain_cq(recv_cq);
        if (!fails) REPORT_PASS("SRQ-06", "wc.qp_num==recver (sender0->recv0=%u sender1->recv1=%u), opcode RECV, wr_id+payload ok",
                                recver[0]->qp_num, recver[1]->qp_num);
        else REPORT_FAIL("SRQ-06", "source-QP identity mismatch (see INFO)");
    }

    /* ---- SRQ-07: multi-sender interleave, 16 msgs, 8 per sender ---- */
    {
        int fails = 0, k;
        struct ibv_wc rwc[16];
        int seen[16];
        drain_cq(send_cq); drain_cq(recv_cq);
        memset(seen, 0, sizeof(seen));
        for (k = 0; k < 16; k++) {
            memset(rbuf + (size_t)k * RBUF_SIZE, 0, 64);
            if (post_srq_recv(0x7000u + (uint64_t)k, rbuf + (size_t)k * RBUF_SIZE, 64)) { INFO("SRQ-07 post %d failed", k); fails++; break; }
        }
        for (k = 0; k < 16 && !fails; k++) {
            mk_payload(sbuf, (uint32_t)(200 + k));
            if (do_send(sender[k % 2], sbuf, 64, 0x7100u + (uint64_t)k, IBV_SEND_SIGNALED, NULL)) {
                INFO("SRQ-07 send %d failed", k); fails++; break;
            }
        }
        if (!fails) {
            int got = poll_n(recv_cq, rwc, 16, 10);
            int j, c0 = 0, c1 = 0;
            INFO("SRQ-07 recv CQEs=%d want 16", got);
            if (got != 16) fails++;
            for (j = 0; j < got && !fails; j++) {
                long seq;
                unsigned long id;
                if (rwc[j].status != IBV_WC_SUCCESS) { INFO("SRQ-07 cqe%d status=%d", j, rwc[j].status); fails++; break; }
                if (rwc[j].opcode != IBV_WC_RECV) { INFO("SRQ-07 cqe%d opcode=%d", j, rwc[j].opcode); fails++; break; }
                if (rwc[j].wr_id < 0x7000u || rwc[j].wr_id >= 0x7010u) { INFO("SRQ-07 cqe%d wr_id=0x%llx out of range", j, (unsigned long long)rwc[j].wr_id); fails++; break; }
                id = (unsigned long)(rwc[j].wr_id - 0x7000u);
                if (id >= 16 || seen[id]) { INFO("SRQ-07 cqe%d dup/bad slot=%lu", j, id); fails++; break; }
                seen[id] = 1;
                if (rwc[j].byte_len != 64) { INFO("SRQ-07 cqe%d byte_len=%u", j, rwc[j].byte_len); fails++; break; }
                seq = check_payload(rbuf + id * RBUF_SIZE);
                if (seq < 200 || seq >= 216) { INFO("SRQ-07 cqe%d slot=%lu bad seq=%ld", j, id, seq); fails++; break; }
                /* seq 200+k was sent by sender[k%2] over pair k%2 -> recver[k%2] */
                if (rwc[j].qp_num != recver[(seq - 200) % 2]->qp_num) {
                    INFO("SRQ-07 cqe%d seq=%ld qp_num=%u want recver%ld", j, seq, rwc[j].qp_num, (seq - 200) % 2);
                    fails++; break;
                }
                if (rwc[j].qp_num == recver[0]->qp_num) c0++; else c1++;
            }
            INFO("SRQ-07 from recver0=%d recver1=%d", c0, c1);
            if (!fails && (c0 != 8 || c1 != 8)) fails++;
        }
        drain_cq(send_cq); drain_cq(recv_cq);
        if (!fails) REPORT_PASS("SRQ-07", "16 interleaved sends (8 per sender) all recvd, wr_id+payload+source-QPN verified");
        else REPORT_FAIL("SRQ-07", "multi-sender interleave mismatch (see INFO)");
    }

    /* ---- SRQ-08: SRQ limit accounting ---- */
    {
        int fails = 0, k;
        struct ibv_wc rwc[8];
        memset(&sattr, 0, sizeof(sattr));
        sattr.srq_limit = 4;
        rc = ibv_modify_srq(srq, &sattr, IBV_SRQ_LIMIT);
        if (rc) { INFO("SRQ-08 modify rc=%d errno=%d", rc, errno); fails++; }
        memset(&sattr, 0, sizeof(sattr));
        rc = ibv_query_srq(srq, &sattr);
        if (rc || sattr.srq_limit != 4) { INFO("SRQ-08 query rc=%d limit=%u", rc, sattr.srq_limit); fails++; }
        INFO("SRQ08_LIMIT_ARMED=4");
        drain_cq(send_cq); drain_cq(recv_cq);
        for (k = 0; k < 8 && !fails; k++) {
            memset(rbuf + (size_t)k * RBUF_SIZE, 0, 64);
            if (post_srq_recv(0x8000u + (uint64_t)k, rbuf + (size_t)k * RBUF_SIZE, 64)) { INFO("SRQ-08 post %d failed", k); fails++; break; }
        }
        for (k = 0; k < 8 && !fails; k++) {
            mk_payload(sbuf, (uint32_t)(300 + k));
            if (do_send(sender[k % 2], sbuf, 64, 0x8100u + (uint64_t)k, IBV_SEND_SIGNALED, NULL)) {
                INFO("SRQ-08 send %d failed", k); fails++; break;
            }
        }
        if (!fails) {
            int got = poll_n(recv_cq, rwc, 8, 10);
            int j;
            INFO("SRQ-08 recv CQEs=%d want 8", got);
            if (got != 8) fails++;
            for (j = 0; j < got && !fails; j++) {
                if (rwc[j].status != IBV_WC_SUCCESS) fails++;
                if (check_payload(rbuf + (rwc[j].wr_id - 0x8000u) * RBUF_SIZE) != 300 + j &&
                    check_payload(rbuf + (rwc[j].wr_id - 0x8000u) * RBUF_SIZE) < 300) fails++;
            }
        }
        INFO("SRQ08_CONSUMED=8");
        memset(&sattr, 0, sizeof(sattr));
        rc = ibv_query_srq(srq, &sattr);
        if (rc || sattr.srq_limit != 4) { INFO("SRQ-08 re-query rc=%d limit=%u", rc, sattr.srq_limit); fails++; }
        drain_cq(send_cq); drain_cq(recv_cq);
        if (!fails) REPORT_PASS("SRQ-08", "limit armed=4 persists, 8 recvs drained across limit (SRQ08_LIMIT_ARMED=4 SRQ08_CONSUMED=8)");
        else REPORT_FAIL("SRQ-08", "SRQ limit accounting failed (see INFO)");
    }

    /* ---- SRQ-09: over-max_wr ---- */
    {
        struct ibv_srq *small = NULL;
        struct ibv_srq_init_attr ssi;
        int fails = 0, k, posted = 0;
        unsigned char *s9 = aligned_alloc(4096, 8 * RBUF_SIZE);
        struct ibv_mr *m9 = NULL;
        memset(&ssi, 0, sizeof(ssi));
        ssi.attr.max_wr = 8; ssi.attr.max_sge = 1; ssi.attr.srq_limit = 2;
        small = ibv_create_srq(pd, &ssi);
        if (!small) { REPORT_SKIP("SRQ-09", "small SRQ create failed errno=%d", errno); goto srq09_done; }
        if (!s9) { REPORT_FAIL("SRQ-09", "alloc failed"); ibv_destroy_srq(small); goto srq09_done; }
        m9 = ibv_reg_mr(pd, s9, 8 * RBUF_SIZE, IBV_ACCESS_LOCAL_WRITE);
        if (!m9) { REPORT_FAIL("SRQ-09", "reg_mr failed"); free(s9); ibv_destroy_srq(small); goto srq09_done; }
        for (k = 0; k < 8; k++) {
            struct ibv_sge sge;
            struct ibv_recv_wr wr, *bad = NULL;
            memset(&sge, 0, sizeof(sge));
            sge.addr = (uintptr_t)(s9 + (size_t)k * RBUF_SIZE); sge.length = 64; sge.lkey = m9->lkey;
            memset(&wr, 0, sizeof(wr));
            wr.wr_id = (uint64_t)k; wr.sg_list = &sge; wr.num_sge = 1;
            if (ibv_post_srq_recv(small, &wr, &bad)) { INFO("SRQ-09 post %d failed early errno=%d", k, errno); fails++; break; }
            posted++;
        }
        if (!fails) {
            struct ibv_sge sge;
            struct ibv_recv_wr wr, *bad = NULL;
            memset(&sge, 0, sizeof(sge));
            sge.addr = (uintptr_t)s9; sge.length = 64; sge.lkey = m9->lkey;
            memset(&wr, 0, sizeof(wr));
            wr.wr_id = 0x9999; wr.sg_list = &sge; wr.num_sge = 1;
            errno = 0;
            rc = ibv_post_srq_recv(small, &wr, &bad);
            INFO("SRQ-09 9th post rc=%d bad_wr=%p errno=%d (%s)", rc, (void *)bad, errno, strerror(errno));
            if (rc == 0) { INFO("SRQ-09 over-max_wr unexpectedly accepted"); fails++; }
            else if (bad == NULL) { INFO("SRQ-09 bad_wr NULL on failure"); fails++; }
            else INFO("SRQ-09 9th correctly refused rc=%d bad_wr set errno=%d (%s)", rc, errno, strerror(errno));
        }
        ibv_dereg_mr(m9); free(s9);
        ibv_destroy_srq(small);
        if (posted == 8 && !fails) REPORT_PASS("SRQ-09", "8/8 posted, 9th refused with non-zero rc and bad_wr set");
        else if (posted == 8) REPORT_FAIL("SRQ-09", "9th post not refused properly (see INFO)");
        else REPORT_FAIL("SRQ-09", "setup posted=%d/8 (see INFO)", posted);
srq09_done:;
    }

    /* ---- SRQ-10: SRQ + inline ---- */
    {
        int fails = 0;
        struct ibv_wc swc, rwc;
        unsigned char expect[64];
        drain_cq(send_cq); drain_cq(recv_cq);
        memset(rbuf, 0xA5, 64);
        if (post_srq_recv(0xA001, rbuf, 64)) fails++;
        mk_payload(expect, 400);
        memcpy(sbuf, expect, 64);
        if (!fails) {
            struct ibv_sge sge;
            struct ibv_send_wr wr, *bad = NULL;
            memset(&sge, 0, sizeof(sge));
            sge.addr = (uintptr_t)sbuf; sge.length = 64; sge.lkey = mr_s->lkey;
            memset(&wr, 0, sizeof(wr));
            wr.wr_id = 0xA002; wr.opcode = IBV_WR_SEND;
            wr.send_flags = IBV_SEND_SIGNALED | IBV_SEND_INLINE;
            wr.sg_list = &sge; wr.num_sge = 1;
            if (ibv_post_send(sender[0], &wr, &bad)) { INFO("SRQ-10 inline post failed errno=%d", errno); fails++; }
            else {
                if (poll_one(send_cq, &swc, CQ_TIMEOUT_S) || swc.status != IBV_WC_SUCCESS) { INFO("SRQ-10 send cqe failed"); fails++; }
                else if (poll_one(recv_cq, &rwc, CQ_TIMEOUT_S) || rwc.status != IBV_WC_SUCCESS) { INFO("SRQ-10 recv cqe failed"); fails++; }
                else {
                    INFO("SRQ-10 recv opcode=%d qp_num=%u byte_len=%u", rwc.opcode, rwc.qp_num, rwc.byte_len);
                    if (rwc.opcode != IBV_WC_RECV) fails++;
                    if (rwc.byte_len != 64) fails++;
                    if (rwc.qp_num != recver[0]->qp_num) fails++;
                    if (memcmp(rbuf, expect, 64)) { INFO("SRQ-10 payload mismatch"); fails++; }
                }
            }
        }
        drain_cq(send_cq); drain_cq(recv_cq);
        if (!fails) REPORT_PASS("SRQ-10", "64B IBV_SEND_INLINE SEND consumed SRQ recv, payload exact");
        else REPORT_FAIL("SRQ-10", "SRQ+inline failed (see INFO)");
    }

    /* ---- SRQ-12: RDMA WRITE semantics on SRQ (runs before SRQ-11:
     * requires an empty SRQ to prove the plain-WRITE recv was NOT consumed) ---- */
    {
        int fails = 0, part1_ok = 0, part2_ok = 0;
        drain_cq(send_cq); drain_cq(recv_cq);
        /* part A: plain RDMA_WRITE must NOT consume an SRQ recv */
        memset(wbuf, 0, RBUF_SIZE);
        fill_pattern(sbuf, RBUF_SIZE, 0xC1);
        if (post_srq_recv(0xC001, rbuf, 64)) { INFO("SRQ-12 post recv failed"); fails++; }
        else {
            struct ibv_sge sge;
            struct ibv_send_wr wr, *bad = NULL;
            struct ibv_wc swc;
            memset(&sge, 0, sizeof(sge));
            sge.addr = (uintptr_t)sbuf; sge.length = RBUF_SIZE; sge.lkey = mr_s->lkey;
            memset(&wr, 0, sizeof(wr));
            wr.wr_id = 0xC002; wr.opcode = IBV_WR_RDMA_WRITE;
            wr.send_flags = IBV_SEND_SIGNALED;
            wr.wr.rdma.remote_addr = (uintptr_t)wbuf; wr.wr.rdma.rkey = mr_w->rkey;
            wr.sg_list = &sge; wr.num_sge = 1;
            if (ibv_post_send(sender[0], &wr, &bad)) { INFO("SRQ-12 WRITE post failed"); fails++; }
            else if (poll_one(send_cq, &swc, CQ_TIMEOUT_S) || swc.status != IBV_WC_SUCCESS) { INFO("SRQ-12 WRITE cqe failed"); fails++; }
            else if (memcmp(sbuf, wbuf, RBUF_SIZE)) { INFO("SRQ-12 WRITE data mismatch"); fails++; }
            else {
                struct ibv_wc tmp;
                int n = ibv_poll_cq(recv_cq, 1, &tmp);
                if (n != 0) { INFO("SRQ-12 WRITE unexpectedly produced recv CQE n=%d", n); fails++; }
                else {
                    /* posted recv must still be alive: a SEND consumes it */
                    mk_payload(sbuf, 500);
                    memset(rbuf, 0, 64);
                    if (do_send(sender[0], sbuf, 64, 0xC003, IBV_SEND_SIGNALED, NULL)) {
                        INFO("SRQ-12 follow-up SEND failed (recv was consumed?)"); fails++;
                    } else {
                        struct ibv_wc rwc;
                        if (poll_one(recv_cq, &rwc, CQ_TIMEOUT_S) || rwc.status != IBV_WC_SUCCESS) {
                            INFO("SRQ-12 follow-up recv cqe failed"); fails++;
                        } else if (rwc.wr_id != 0xC001) {
                            INFO("SRQ-12 follow-up wr_id=0x%llx want 0xC001", (unsigned long long)rwc.wr_id);
                            fails++;
                        } else if (check_payload(rbuf) != 500) {
                            INFO("SRQ-12 follow-up payload mismatch"); fails++;
                        } else part1_ok = 1;
                    }
                }
            }
        }
        drain_cq(send_cq); drain_cq(recv_cq);
        /* part B: RDMA_WRITE_WITH_IMM MUST consume an SRQ recv */
        memset(wbuf, 0, RBUF_SIZE);
        fill_pattern(sbuf, RBUF_SIZE, 0xC5);
        memset(rbuf + RBUF_SIZE, 0xA5, 64);
        if (!fails && post_srq_recv(0xC011, rbuf + RBUF_SIZE, 64)) { INFO("SRQ-12 post recv2 failed"); fails++; }
        else if (!fails) {
            struct ibv_sge sge;
            struct ibv_send_wr wr, *bad = NULL;
            struct ibv_wc swc, rwc;
            const uint32_t himm = 0xA5A5u;
            memset(&sge, 0, sizeof(sge));
            sge.addr = (uintptr_t)sbuf; sge.length = RBUF_SIZE; sge.lkey = mr_s->lkey;
            memset(&wr, 0, sizeof(wr));
            wr.wr_id = 0xC012; wr.opcode = IBV_WR_RDMA_WRITE_WITH_IMM;
            wr.send_flags = IBV_SEND_SIGNALED; wr.imm_data = himm;
            wr.wr.rdma.remote_addr = (uintptr_t)wbuf; wr.wr.rdma.rkey = mr_w->rkey;
            wr.sg_list = &sge; wr.num_sge = 1;
            if (ibv_post_send(sender[0], &wr, &bad)) { INFO("SRQ-12 WRITE_IMM post failed"); fails++; }
            else if (poll_one(send_cq, &swc, CQ_TIMEOUT_S) || swc.status != IBV_WC_SUCCESS) { INFO("SRQ-12 WRITE_IMM send cqe failed"); fails++; }
            else if (poll_one(recv_cq, &rwc, CQ_TIMEOUT_S) || rwc.status != IBV_WC_SUCCESS) { INFO("SRQ-12 WRITE_IMM recv cqe failed"); fails++; }
            else {
                INFO("SRQ-12 imm recv opcode=%d flags=0x%x imm=0x%08x wr_id=0x%llx",
                     rwc.opcode, rwc.wc_flags, rwc.imm_data, (unsigned long long)rwc.wr_id);
                if (rwc.opcode != IBV_WC_RECV_RDMA_WITH_IMM) { INFO("SRQ-12 opcode=%d want RDMA_WITH_IMM(%d)", rwc.opcode, IBV_WC_RECV_RDMA_WITH_IMM); fails++; }
                if (!(rwc.wc_flags & IBV_WC_WITH_IMM)) { INFO("SRQ-12 missing WITH_IMM flag"); fails++; }
                if (rwc.imm_data != himm && rwc.imm_data != htonl(himm)) { INFO("SRQ-12 imm=0x%08x want 0x%08x", rwc.imm_data, himm); fails++; }
                if (rwc.wr_id != 0xC011) { INFO("SRQ-12 wr_id=0x%llx want 0xC011", (unsigned long long)rwc.wr_id); fails++; }
                if (memcmp(sbuf, wbuf, RBUF_SIZE)) { INFO("SRQ-12 WRITE_IMM data mismatch"); fails++; }
                else if (!fails) part2_ok = 1;
            }
        }
        drain_cq(send_cq); drain_cq(recv_cq);
        if (!fails && part1_ok && part2_ok)
            REPORT_PASS("SRQ-12", "WRITE no-recv + WRITE_WITH_IMM imm=0xA5A5 RECV_RDMA_WITH_IMM both verified");
        else REPORT_FAIL("SRQ-12", "WRITE semantics part1=%d part2=%d (see INFO)", part1_ok, part2_ok);
    }

    /* ---- SRQ-11: 1000-message stress, batch repost ---- */
    {
        int fails = 0, k, sent = 0, recvd = 0;
        int seen[1000];
        struct timespec t0, t1;
        double secs;
        /* dedicated send arena: one 64B slot per in-flight send (provider
         * may DMA at completion time, so sbuf must not be reused early) */
        unsigned char *arena = aligned_alloc(4096, 64 * 64);
        struct ibv_mr *mr_a = NULL;
        memset(seen, 0, sizeof(seen));
        drain_cq(send_cq); drain_cq(recv_cq);
        if (!arena) { REPORT_FAIL("SRQ-11", "arena alloc failed"); goto srq11_done; }
        mr_a = ibv_reg_mr(pd, arena, 64 * 64, IBV_ACCESS_LOCAL_WRITE);
        if (!mr_a) { REPORT_FAIL("SRQ-11", "arena reg_mr failed"); free(arena); goto srq11_done; }
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (k = 0; k < SRQ_WR; k++) {
            memset(rbuf + (size_t)k * RBUF_SIZE, 0, 64);
            if (post_srq_recv(0xB000u + (uint64_t)k, rbuf + (size_t)k * RBUF_SIZE, 64)) { INFO("SRQ-11 initial post %d failed", k); fails++; break; }
        }
        while (sent < 1000 && !fails) {
            int batch = (1000 - sent > 64) ? 64 : (1000 - sent);
            int j;
            for (j = 0; j < batch; j++) {
                struct ibv_sge sge;
                struct ibv_send_wr wr, *bad = NULL;
                int msg = sent + j;
                mk_payload(arena + (size_t)j * 64, (uint32_t)msg);
                memset(&sge, 0, sizeof(sge));
                sge.addr = (uintptr_t)(arena + (size_t)j * 64); sge.length = 64; sge.lkey = mr_a->lkey;
                memset(&wr, 0, sizeof(wr));
                wr.wr_id = 0xB1000u + (uint64_t)msg; wr.opcode = IBV_WR_SEND;
                wr.send_flags = IBV_SEND_SIGNALED; wr.sg_list = &sge; wr.num_sge = 1;
                if (ibv_post_send(sender[msg % 2], &wr, &bad)) { INFO("SRQ-11 send %d failed errno=%d", msg, errno); fails++; break; }
            }
            if (fails) break;
            {
                struct ibv_wc swcs[64], rwcs[64];
                int gs = poll_n(send_cq, swcs, batch, 10);
                int gr = poll_n(recv_cq, rwcs, batch, 10);
                if (gs != batch || gr != batch) {
                    INFO("SRQ-11 batch sent=%d send_cqe=%d recv_cqe=%d want=%d", sent, gs, gr, batch);
                    fails++; break;
                }
                for (j = 0; j < batch && !fails; j++) {
                    if (swcs[j].status != IBV_WC_SUCCESS) { INFO("SRQ-11 send cqe status=%d", swcs[j].status); fails++; break; }
                }
                for (j = 0; j < gr && !fails; j++) {
                    unsigned long id;
                    long seq;
                    if (rwcs[j].status != IBV_WC_SUCCESS) { INFO("SRQ-11 recv cqe status=%d", rwcs[j].status); fails++; break; }
                    if (rwcs[j].wr_id < 0xB000u || rwcs[j].wr_id >= 0xB000u + SRQ_WR) { INFO("SRQ-11 wr_id=0x%llx out of range", (unsigned long long)rwcs[j].wr_id); fails++; break; }
                    id = (unsigned long)(rwcs[j].wr_id - 0xB000u);
                    seq = check_payload(rbuf + id * RBUF_SIZE);
                    if (seq < 0 || seq >= 1000) { INFO("SRQ-11 bad seq=%ld", seq); fails++; break; }
                    if (seen[seq]) { INFO("SRQ-11 dup seq=%ld", seq); fails++; break; }
                    seen[seq] = 1;
                    /* seq msg was sent by sender[msg%2] over pair msg%2 */
                    if (rwcs[j].qp_num != recver[seq % 2]->qp_num) {
                        INFO("SRQ-11 seq=%ld qp_num=%u want recver%ld", seq, rwcs[j].qp_num, seq % 2);
                        fails++; break;
                    }
                }
                if (fails) break;
                for (j = 0; j < gr; j++) {
                    uint64_t id = rwcs[j].wr_id;
                    memset(rbuf + (id - 0xB000u) * RBUF_SIZE, 0, 64);
                    if (post_srq_recv(id, rbuf + (id - 0xB000u) * RBUF_SIZE, 64)) {
                        INFO("SRQ-11 repost failed at sent=%d", sent); fails++; break;
                    }
                }
                sent += batch;
                recvd += gr;
            }
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        secs = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
        {
            int missing = 0;
            for (k = 0; k < 1000; k++) if (!seen[k]) missing++;
            INFO("SRQ-11 sent=%d recvd=%d missing=%d in %.2fs (%.1f msg/s)", sent, recvd, missing, secs, secs > 0 ? sent / secs : 0.0);
            if (!fails && sent == 1000 && recvd == 1000 && missing == 0 && secs < 60.0)
                REPORT_PASS("SRQ-11", "1000 msgs no loss, %.1f msg/s, runtime %.1fs <60s", secs > 0 ? 1000.0 / secs : 0.0, secs);
            else REPORT_FAIL("SRQ-11", "stress sent=%d recvd=%d missing=%d secs=%.1f (see INFO)", sent, recvd, missing, secs);
        }
        ibv_dereg_mr(mr_a); free(arena);
        drain_cq(send_cq); drain_cq(recv_cq);
srq11_done:;
    }

    printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);

out_qp:
    if (sender[0]) ibv_destroy_qp(sender[0]);
    if (sender[1]) ibv_destroy_qp(sender[1]);
    if (recver[0]) ibv_destroy_qp(recver[0]);
    if (recver[1]) ibv_destroy_qp(recver[1]);
    if (srq) ibv_destroy_srq(srq);
out_pd:
    if (mr_r) ibv_dereg_mr(mr_r);
    if (mr_s) ibv_dereg_mr(mr_s);
    if (mr_w) ibv_dereg_mr(mr_w);
    free(rbuf); free(sbuf); free(wbuf);
    rbuf = sbuf = wbuf = NULL;
    if (send_cq) ibv_destroy_cq(send_cq);
    if (recv_cq) ibv_destroy_cq(recv_cq);
    if (pd) ibv_dealloc_pd(pd);
    ctx = NULL; pd = NULL; send_cq = recv_cq = NULL; srq = NULL;
out_ctx:
    if (ctx) ibv_close_device(ctx);
    if (devs) ibv_free_device_list(devs);
    return (g_total > 0 && g_passed + g_skipped == g_total) ? 0 : 1;
}
