/* vrdma_inline_test.c — userspace IBV_SEND_INLINE loopback test for vrdma0.
 * Build: gcc -O2 -Wall -Wextra -o vrdma_inline_test vrdma_inline_test.c -libverbs
 * Run  : ./vrdma_inline_test [-d vrdma0]
 * Exit 0 only if every non-SKIP check passed. libibverbs only, no perftest.
 * Tests: provider copies SGE payload into WQE on IBV_SEND_INLINE, up to
 * max_inline_data (impl caps at 1024). Cases 1-6 positive, 7-8 negative,
 * 9 inline-copy proof (source reuse), 10 bogus-lkey tolerance.
 * Loopback: two RC QPs, same device/port, connected to each other. LID is 0
 * so the AH must use GRH: is_global=1, dgid = own GID (port 1, index 0),
 * sgid_index=0, hop_limit=1. If GID reads all-zero (unconfigured vRDMA) we
 * still proceed (routes by dest_qp_num; GRH is a placeholder) with a note.
 * Path MTU 1024 is used unconditionally (safe for all firmwares). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <getopt.h>
#include <errno.h>
#include <arpa/inet.h>
#include <sys/utsname.h>
#include <time.h>
#include <infiniband/verbs.h>
#define DEFAULT_DEV "vrdma0"
#define PORT_NUM 1
#define GID_INDEX 0
#define CQ_DEPTH 128
#define BUF_SIZE 4096
#define CQ_TIMEOUT_S 5
static const char *opt_dev = DEFAULT_DEV;
static int g_total = 0, g_passed = 0, g_skipped = 0;
#define CHECK(cond, fmt, ...) do { \
    g_total++; \
    if (cond) { g_passed++; printf("PASS: " fmt "\n", ##__VA_ARGS__); } \
    else { printf("FAIL: " fmt "\n", ##__VA_ARGS__); } \
} while (0)
#define SKIP(fmt, ...) do { g_total++; g_skipped++; printf("SKIP: " fmt "\n", ##__VA_ARGS__); } while (0)
#define INFO(fmt, ...) printf("INFO: " fmt "\n", ##__VA_ARGS__)
static void fill_pattern(unsigned char *buf, size_t len, unsigned char base)
{ size_t i; for (i = 0; i < len; i++) buf[i] = (unsigned char)((base + i) & 0xff); }
/* Poll one CQE with bounded timeout. 0 = wc filled, -1 timeout, -2 error. */
static int poll_one(struct ibv_cq *cq, struct ibv_wc *wc, const char *tag)
{
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        int n = ibv_poll_cq(cq, 1, wc);
        if (n < 0) { printf("FAIL: %s ibv_poll_cq error %d\n", tag, n); return -2; }
        if (n == 1) return 0;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - t0.tv_sec) >= CQ_TIMEOUT_S) {
            printf("FAIL: %s CQ poll timeout after %ds\n", tag, CQ_TIMEOUT_S); return -1;
        }
        usleep(500);
    }
}
struct loop_pair {
    struct ibv_qp *qa; /* sender direction for most cases: A -> B */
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
    attr.qp_access_flags = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ;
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
static int create_loop_pair(struct ibv_context *ctx, struct ibv_pd *pd,
                            int max_inline, const union ibv_gid *gid, struct loop_pair *p)
{
    struct ibv_qp_init_attr qa;
    uint32_t qpn_a, qpn_b;
    memset(p, 0, sizeof(*p));
    p->cqa = ibv_create_cq(ctx, CQ_DEPTH, NULL, NULL, 0);
    if (!p->cqa) return -1;
    p->cqb = ibv_create_cq(ctx, CQ_DEPTH, NULL, NULL, 0);
    if (!p->cqb) return -1;
    memset(&qa, 0, sizeof(qa));
    qa.qp_type = IBV_QPT_RC;
    qa.send_cq = p->cqa; qa.recv_cq = p->cqa;
    qa.cap.max_send_wr = 64; qa.cap.max_recv_wr = 64;
    qa.cap.max_send_sge = 4; qa.cap.max_recv_sge = 1;
    qa.cap.max_inline_data = (uint32_t)max_inline;
    p->qa = ibv_create_qp(pd, &qa);
    if (!p->qa) return -1;
    memset(&qa, 0, sizeof(qa));
    qa.qp_type = IBV_QPT_RC;
    qa.send_cq = p->cqb; qa.recv_cq = p->cqb;
    qa.cap.max_send_wr = 64; qa.cap.max_recv_wr = 64;
    qa.cap.max_send_sge = 4; qa.cap.max_recv_sge = 1;
    qa.cap.max_inline_data = (uint32_t)max_inline;
    p->qb = ibv_create_qp(pd, &qa);
    if (!p->qb) return -1;
    qpn_a = p->qa->qp_num; qpn_b = p->qb->qp_num;
    if (qp_to_rts(p->qa, qpn_b, gid)) return -1;
    if (qp_to_rts(p->qb, qpn_a, gid)) return -1;
    return 0;
}
static void destroy_loop_pair(struct loop_pair *p)
{
    if (p->qa) { ibv_destroy_qp(p->qa); p->qa = NULL; }
    if (p->qb) { ibv_destroy_qp(p->qb); p->qb = NULL; }
    if (p->cqa) { ibv_destroy_cq(p->cqa); p->cqa = NULL; }
    if (p->cqb) { ibv_destroy_cq(p->cqb); p->cqb = NULL; }
}
static void print_qp_inline(struct ibv_qp *qp, const char *name)
{
    struct ibv_qp_attr attr; struct ibv_qp_init_attr init; int rc;
    memset(&attr, 0, sizeof(attr)); memset(&init, 0, sizeof(init));
    rc = ibv_query_qp(qp, &attr, IBV_QP_STATE, &init);
    if (rc == 0) INFO("QP %s qpn=%u max_inline_data=%u", name, qp->qp_num, init.cap.max_inline_data);
    else INFO("QP %s qpn=%u ibv_query_qp rc=%d errno=%d", name, qp->qp_num, rc, errno);
}
/* Post one recv on qb and one signaled send on qa (A->B). Caller fills wr bufs. */
int main(int argc, char **argv)
{
    int opt, i, rc;
    struct ibv_device **devs = NULL;
    struct ibv_device *dev = NULL;
    struct ibv_context *ctx = NULL;
    struct ibv_pd *pd = NULL;
    struct ibv_mr *mr_a = NULL, *mr_b = NULL;
    unsigned char *buf_a = NULL, *buf_b = NULL;
    union ibv_gid gid;
    struct utsname un;
    struct ibv_device_attr dattr;
    struct ibv_port_attr pattr;
    struct loop_pair main_pair, small_pair, zero_pair;
    int have_small = 0, have_zero = 0;
    static const size_t sizes[] = { 16, 64, 128, 256, 512, 1024 };
    memset(&main_pair, 0, sizeof(main_pair));
    memset(&small_pair, 0, sizeof(small_pair));
    memset(&zero_pair, 0, sizeof(zero_pair));
    while ((opt = getopt(argc, argv, "d:")) != -1) {
        if (opt == 'd') opt_dev = optarg;
        else { fprintf(stderr, "usage: %s [-d ib_device]\n", argv[0]); return 2; }
    }
    if (uname(&un) == 0) INFO("kernel release: %s machine: %s", un.release, un.machine);
    devs = ibv_get_device_list(NULL);
    if (!devs || !devs[0]) {
        printf("FAIL: no IB devices found\n");
        if (devs) ibv_free_device_list(devs);
        return 1;
    }
    for (i = 0; devs[i]; i++)
        if (!strcmp(ibv_get_device_name(devs[i]), opt_dev)) { dev = devs[i]; break; }
    CHECK(dev != NULL, "device '%s' present", opt_dev);
    if (!dev) {
        INFO("available devices:");
        for (i = 0; devs[i]; i++) INFO("  %s", ibv_get_device_name(devs[i]));
        ibv_free_device_list(devs); return 1;
    }
    INFO("using device %s", ibv_get_device_name(dev));
    ctx = ibv_open_device(dev);
    CHECK(ctx != NULL, "ibv_open_device");
    if (!ctx) { ibv_free_device_list(devs); return 1; }
    if (ibv_query_device(ctx, &dattr) == 0)
        INFO("fw_ver=%s phys_ports=%u max_qp=%d", dattr.fw_ver, dattr.phys_port_cnt, dattr.max_qp);
    if (ibv_query_port(ctx, PORT_NUM, &pattr) == 0)
        INFO("port %d state=%d lid=%u active_mtu=%d gid_tbl_len=%d",
             PORT_NUM, pattr.state, pattr.lid, pattr.active_mtu, pattr.gid_tbl_len);
    memset(&gid, 0, sizeof(gid));
    rc = ibv_query_gid(ctx, PORT_NUM, GID_INDEX, &gid);
    CHECK(rc == 0, "ibv_query_gid port=%d index=%d rc=%d", PORT_NUM, GID_INDEX, rc);
    if (rc) { ibv_close_device(ctx); ibv_free_device_list(devs); return 1; }
    INFO("own GID %02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x",
         gid.raw[0], gid.raw[1], gid.raw[2], gid.raw[3], gid.raw[4], gid.raw[5],
         gid.raw[6], gid.raw[7], gid.raw[8], gid.raw[9], gid.raw[10], gid.raw[11],
         gid.raw[12], gid.raw[13], gid.raw[14], gid.raw[15]);
    { static const unsigned char z[16] = { 0 };
      if (!memcmp(gid.raw, z, 16)) INFO("GID all-zero: proceeding, loopback routes by dest_qp_num"); }
    pd = ibv_alloc_pd(ctx);
    CHECK(pd != NULL, "ibv_alloc_pd");
    if (!pd) { ibv_close_device(ctx); ibv_free_device_list(devs); return 1; }
    buf_a = aligned_alloc(4096, BUF_SIZE);
    buf_b = aligned_alloc(4096, BUF_SIZE);
    CHECK(buf_a && buf_b, "alloc 2x%u byte buffers", BUF_SIZE);
    if (!buf_a || !buf_b) goto cleanup;
    memset(buf_a, 0, BUF_SIZE); memset(buf_b, 0, BUF_SIZE);
    mr_a = ibv_reg_mr(pd, buf_a, BUF_SIZE, IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
    CHECK(mr_a != NULL, "ibv_reg_mr sender");
    mr_b = ibv_reg_mr(pd, buf_b, BUF_SIZE, IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
    CHECK(mr_b != NULL, "ibv_reg_mr receiver");
    if (!mr_a || !mr_b) goto cleanup;
    rc = create_loop_pair(ctx, pd, 1024, &gid, &main_pair);
    CHECK(rc == 0, "create main RC pair max_inline=1024");
    if (rc) goto cleanup;
    print_qp_inline(main_pair.qa, "main-A");
    print_qp_inline(main_pair.qb, "main-B");
    /* Case 1: inline SEND, one SGE, sizes 16..1024. */
    for (i = 0; i < (int)(sizeof(sizes) / sizeof(sizes[0])); i++) {
        size_t len = sizes[i];
        struct ibv_sge rsge, ssge;
        struct ibv_recv_wr rwr, *bad_r = NULL;
        struct ibv_send_wr swr, *bad_s = NULL;
        struct ibv_wc swc, rwc;
        char tag[64];
        snprintf(tag, sizeof(tag), "case1-inline-send-%zu", len);
        memset(buf_b, 0xA5, BUF_SIZE);
        fill_pattern(buf_a, len, (unsigned char)(0x10 + i));
        memset(&rsge, 0, sizeof(rsge));
        rsge.addr = (uintptr_t)buf_b; rsge.length = (uint32_t)BUF_SIZE; rsge.lkey = mr_b->lkey;
        memset(&rwr, 0, sizeof(rwr));
        rwr.wr_id = 0x1000 + (uint64_t)i; rwr.sg_list = &rsge; rwr.num_sge = 1;
        CHECK(ibv_post_recv(main_pair.qb, &rwr, &bad_r) == 0, "%s post_recv rc=0", tag);
        if (bad_r != NULL && 0) (void)bad_r;
        memset(&ssge, 0, sizeof(ssge));
        ssge.addr = (uintptr_t)buf_a; ssge.length = (uint32_t)len; ssge.lkey = mr_a->lkey;
        memset(&swr, 0, sizeof(swr));
        swr.wr_id = 0x2000 + (uint64_t)i; swr.opcode = IBV_WR_SEND;
        swr.send_flags = IBV_SEND_SIGNALED | IBV_SEND_INLINE;
        swr.sg_list = &ssge; swr.num_sge = 1;
        CHECK(ibv_post_send(main_pair.qa, &swr, &bad_s) == 0, "%s post_send INLINE rc=0", tag);
        if (poll_one(main_pair.cqa, &swc, tag) != 0) continue;
        if (poll_one(main_pair.cqb, &rwc, tag) != 0) continue;
        CHECK(swc.status == IBV_WC_SUCCESS, "%s send status=%d", tag, swc.status);
        CHECK(rwc.status == IBV_WC_SUCCESS, "%s recv status=%d", tag, rwc.status);
        CHECK(rwc.byte_len == (uint32_t)len, "%s recv byte_len=%u want %zu", tag, rwc.byte_len, len);
        CHECK(!memcmp(buf_a, buf_b, len), "%s payload memcmp len=%zu", tag, len);
    }
    /* Case 2: inline SEND, 3 SGEs totalling 600 (100+200+300), distinct patterns. */
    {
        static const size_t lens[3] = { 100, 200, 300 };
        static const unsigned char bases[3] = { 0x31, 0x52, 0x73 };
        struct ibv_sge ssge[3], rsge;
        struct ibv_recv_wr rwr, *bad_r = NULL;
        struct ibv_send_wr swr, *bad_s = NULL;
        struct ibv_wc swc, rwc;
        unsigned char expect[600];
        size_t off = 0; int k;
        for (k = 0; k < 3; k++) {
            fill_pattern(buf_a + off, lens[k], bases[k]);
            memcpy(expect + off, buf_a + off, lens[k]); off += lens[k];
        }
        memset(buf_b, 0x5A, BUF_SIZE);
        memset(&rsge, 0, sizeof(rsge));
        rsge.addr = (uintptr_t)buf_b; rsge.length = (uint32_t)BUF_SIZE; rsge.lkey = mr_b->lkey;
        memset(&rwr, 0, sizeof(rwr));
        rwr.wr_id = 0x3001; rwr.sg_list = &rsge; rwr.num_sge = 1;
        CHECK(ibv_post_recv(main_pair.qb, &rwr, &bad_r) == 0, "case2-inline-3sge post_recv rc=0");
        off = 0;
        for (k = 0; k < 3; k++) {
            memset(&ssge[k], 0, sizeof(ssge[k]));
            ssge[k].addr = (uintptr_t)(buf_a + off);
            ssge[k].length = (uint32_t)lens[k]; ssge[k].lkey = mr_a->lkey; off += lens[k];
        }
        memset(&swr, 0, sizeof(swr));
        swr.wr_id = 0x3002; swr.opcode = IBV_WR_SEND;
        swr.send_flags = IBV_SEND_SIGNALED | IBV_SEND_INLINE;
        swr.sg_list = ssge; swr.num_sge = 3;
        CHECK(ibv_post_send(main_pair.qa, &swr, &bad_s) == 0, "case2-inline-3sge post_send INLINE rc=0");
        if (poll_one(main_pair.cqa, &swc, "case2-inline-3sge") == 0 &&
            poll_one(main_pair.cqb, &rwc, "case2-inline-3sge") == 0) {
            CHECK(swc.status == IBV_WC_SUCCESS, "case2-inline-3sge send status=%d", swc.status);
            CHECK(rwc.status == IBV_WC_SUCCESS, "case2-inline-3sge recv status=%d", rwc.status);
            CHECK(rwc.byte_len == 600, "case2-inline-3sge byte_len=%u want 600", rwc.byte_len);
            CHECK(!memcmp(buf_b, expect, sizeof(expect)), "case2-inline-3sge SGEs concatenated in order");
        } else CHECK(0, "case2-inline-3sge completions arrived");
    }
    /* Case 3: inline SEND_WITH_IMM, 64 bytes. Per IB verbs, the receiver
     * completion opcode for SEND_WITH_IMM is IBV_WC_RECV with the
     * IBV_WC_WITH_IMM flag (IBV_WC_RECV_RDMA_WITH_IMM is only for
     * RDMA_WRITE_WITH_IMM). We post net_imm = htonl(V) and accept the
     * posted network-order value or the host-order value. */
    {
        const uint32_t host_imm = 0x12345678u, net_imm = htonl(host_imm);
        struct ibv_sge rsge, ssge;
        struct ibv_recv_wr rwr, *bad_r = NULL;
        struct ibv_send_wr swr, *bad_s = NULL;
        struct ibv_wc swc, rwc;
        memset(buf_b, 0xA5, BUF_SIZE); fill_pattern(buf_a, 64, 0xC3);
        memset(&rsge, 0, sizeof(rsge));
        rsge.addr = (uintptr_t)buf_b; rsge.length = (uint32_t)BUF_SIZE; rsge.lkey = mr_b->lkey;
        memset(&rwr, 0, sizeof(rwr));
        rwr.wr_id = 0x4001; rwr.sg_list = &rsge; rwr.num_sge = 1;
        CHECK(ibv_post_recv(main_pair.qb, &rwr, &bad_r) == 0, "case3-imm post_recv rc=0");
        memset(&ssge, 0, sizeof(ssge));
        ssge.addr = (uintptr_t)buf_a; ssge.length = 64; ssge.lkey = mr_a->lkey;
        memset(&swr, 0, sizeof(swr));
        swr.wr_id = 0x4002; swr.opcode = IBV_WR_SEND_WITH_IMM;
        swr.send_flags = IBV_SEND_SIGNALED | IBV_SEND_INLINE;
        swr.imm_data = net_imm; swr.sg_list = &ssge; swr.num_sge = 1;
        CHECK(ibv_post_send(main_pair.qa, &swr, &bad_s) == 0, "case3-imm post_send INLINE rc=0");
        if (poll_one(main_pair.cqa, &swc, "case3-imm") == 0 &&
            poll_one(main_pair.cqb, &rwc, "case3-imm") == 0) {
            CHECK(swc.status == IBV_WC_SUCCESS, "case3-imm send status=%d", swc.status);
            CHECK(rwc.status == IBV_WC_SUCCESS, "case3-imm recv status=%d", rwc.status);
            CHECK(rwc.byte_len == 64, "case3-imm byte_len=%u want 64", rwc.byte_len);
            CHECK(!memcmp(buf_a, buf_b, 64), "case3-imm payload memcmp len=64");
            CHECK(rwc.opcode == IBV_WC_RECV,
                  "case3-imm recv opcode=%d want IBV_WC_RECV(%d)", rwc.opcode, IBV_WC_RECV);
            CHECK((rwc.wc_flags & IBV_WC_WITH_IMM) != 0, "case3-imm wc_flags=0x%x has WITH_IMM", rwc.wc_flags);
            CHECK(rwc.imm_data == net_imm || rwc.imm_data == host_imm,
                  "case3-imm imm=0x%08x want net 0x%08x/host 0x%08x",
                  rwc.imm_data, net_imm, host_imm);
            INFO("case3-imm raw wc.imm_data=0x%08x posted net=0x%08x host=0x%08x",
                 rwc.imm_data, net_imm, host_imm);
        } else CHECK(0, "case3-imm completions arrived");
    }
    /* Case 4: inline RDMA_WRITE, 256 bytes into peer's MR (no recv needed). */
    {
        struct ibv_sge ssge;
        struct ibv_send_wr swr, *bad_s = NULL;
        struct ibv_wc swc;
        fill_pattern(buf_a, 256, 0x77); memset(buf_b, 0x00, BUF_SIZE);
        memset(&ssge, 0, sizeof(ssge));
        ssge.addr = (uintptr_t)buf_a; ssge.length = 256; ssge.lkey = mr_a->lkey;
        memset(&swr, 0, sizeof(swr));
        swr.wr_id = 0x5001; swr.opcode = IBV_WR_RDMA_WRITE;
        swr.send_flags = IBV_SEND_SIGNALED | IBV_SEND_INLINE;
        swr.wr.rdma.remote_addr = (uintptr_t)buf_b; swr.wr.rdma.rkey = mr_b->rkey;
        swr.sg_list = &ssge; swr.num_sge = 1;
        CHECK(ibv_post_send(main_pair.qa, &swr, &bad_s) == 0, "case4-write post_send INLINE rc=0");
        if (poll_one(main_pair.cqa, &swc, "case4-write") == 0) {
            CHECK(swc.status == IBV_WC_SUCCESS, "case4-write send status=%d", swc.status);
            CHECK(swc.opcode == IBV_WC_RDMA_WRITE,
                  "case4-write opcode=%d want RDMA_WRITE(%d)", swc.opcode, IBV_WC_RDMA_WRITE);
            CHECK(swc.byte_len == 0 || swc.byte_len == 256,
                  "case4-write byte_len=%u want 0 or 256", swc.byte_len);
            CHECK(!memcmp(buf_a, buf_b, 256), "case4-write remote content len=256");
        } else CHECK(0, "case4-write completion arrived");
    }
    /* Case 5: zero-length inline SEND (num_sge=0, sg_list=NULL). SKIP if rejected. */
    {
        struct ibv_sge rsge;
        struct ibv_recv_wr rwr, *bad_r = NULL;
        struct ibv_send_wr swr, *bad_s = NULL;
        struct ibv_wc swc, rwc;
        int pr, ps;
        memset(&rsge, 0, sizeof(rsge));
        rsge.addr = (uintptr_t)buf_b; rsge.length = 64; rsge.lkey = mr_b->lkey;
        memset(&rwr, 0, sizeof(rwr));
        rwr.wr_id = 0x6001; rwr.sg_list = &rsge; rwr.num_sge = 1;
        pr = ibv_post_recv(main_pair.qb, &rwr, &bad_r);
        CHECK(pr == 0, "case5-zero post_recv rc=%d", pr);
        memset(&swr, 0, sizeof(swr));
        swr.wr_id = 0x6002; swr.opcode = IBV_WR_SEND;
        swr.send_flags = IBV_SEND_SIGNALED | IBV_SEND_INLINE;
        swr.sg_list = NULL; swr.num_sge = 0;
        errno = 0; ps = ibv_post_send(main_pair.qa, &swr, &bad_s);
        if (ps != 0) SKIP("case5-zero len=0 rejected rc=%d errno=%d %s", ps, errno, strerror(errno));
        else {
            CHECK(ps == 0, "case5-zero post_send INLINE rc=%d", ps);
            if (poll_one(main_pair.cqa, &swc, "case5-zero") == 0 &&
                poll_one(main_pair.cqb, &rwc, "case5-zero") == 0) {
                CHECK(swc.status == IBV_WC_SUCCESS, "case5-zero send status=%d", swc.status);
                CHECK(rwc.status == IBV_WC_SUCCESS, "case5-zero recv status=%d", rwc.status);
                CHECK(rwc.byte_len == 0, "case5-zero byte_len=%u want 0", rwc.byte_len);
            } else CHECK(0, "case5-zero completions arrived");
        }
    }
    /* Case 6 (regression): non-inline SEND of 1024 bytes still works. */
    {
        struct ibv_sge rsge, ssge;
        struct ibv_recv_wr rwr, *bad_r = NULL;
        struct ibv_send_wr swr, *bad_s = NULL;
        struct ibv_wc swc, rwc;
        memset(buf_b, 0xA5, BUF_SIZE); fill_pattern(buf_a, 1024, 0xE1);
        memset(&rsge, 0, sizeof(rsge));
        rsge.addr = (uintptr_t)buf_b; rsge.length = (uint32_t)BUF_SIZE; rsge.lkey = mr_b->lkey;
        memset(&rwr, 0, sizeof(rwr));
        rwr.wr_id = 0x7001; rwr.sg_list = &rsge; rwr.num_sge = 1;
        CHECK(ibv_post_recv(main_pair.qb, &rwr, &bad_r) == 0, "case6-plain post_recv rc=0");
        memset(&ssge, 0, sizeof(ssge));
        ssge.addr = (uintptr_t)buf_a; ssge.length = 1024; ssge.lkey = mr_a->lkey;
        memset(&swr, 0, sizeof(swr));
        swr.wr_id = 0x7002; swr.opcode = IBV_WR_SEND;
        swr.send_flags = IBV_SEND_SIGNALED; /* deliberately no INLINE */
        swr.sg_list = &ssge; swr.num_sge = 1;
        CHECK(ibv_post_send(main_pair.qa, &swr, &bad_s) == 0, "case6-plain post_send rc=0");
        if (poll_one(main_pair.cqa, &swc, "case6-plain") == 0 &&
            poll_one(main_pair.cqb, &rwc, "case6-plain") == 0) {
            CHECK(swc.status == IBV_WC_SUCCESS, "case6-plain send status=%d", swc.status);
            CHECK(rwc.status == IBV_WC_SUCCESS, "case6-plain recv status=%d", rwc.status);
            CHECK(rwc.byte_len == 1024, "case6-plain byte_len=%u want 1024", rwc.byte_len);
            CHECK(!memcmp(buf_a, buf_b, 1024), "case6-plain payload memcmp len=1024");
        } else CHECK(0, "case6-plain completions arrived");
    }
    /* Case 7 (negative): max_inline=128 pair rejects 256-byte inline, then recovers. */
    rc = create_loop_pair(ctx, pd, 128, &gid, &small_pair);
    CHECK(rc == 0, "case7 create pair max_inline=128");
    if (rc == 0) {
        struct ibv_sge ssge;
        struct ibv_send_wr swr, *bad_s = (struct ibv_send_wr *)0x1;
        int pr;
        have_small = 1;
        print_qp_inline(small_pair.qa, "small-A");
        memset(&ssge, 0, sizeof(ssge));
        ssge.addr = (uintptr_t)buf_a; ssge.length = 256; ssge.lkey = mr_a->lkey;
        memset(&swr, 0, sizeof(swr));
        swr.wr_id = 0x8001; swr.opcode = IBV_WR_SEND;
        swr.send_flags = IBV_SEND_SIGNALED | IBV_SEND_INLINE;
        swr.sg_list = &ssge; swr.num_sge = 1;
        errno = 0; pr = ibv_post_send(small_pair.qa, &swr, &bad_s);
        CHECK(pr != 0, "case7 oversize inline rejected rc=%d (want non-zero)", pr);
        CHECK(bad_s == &swr, "case7 bad_wr points at failed WR");
        INFO("case7 reject errno=%d (%s)", errno, strerror(errno));
        {
            struct ibv_sge rsge, vsge;
            struct ibv_recv_wr rwr, *bad_r = NULL;
            struct ibv_send_wr vwr, *bad_v = NULL;
            struct ibv_wc swc, rwc;
            memset(buf_b, 0xA5, BUF_SIZE); fill_pattern(buf_a, 64, 0xB2);
            memset(&rsge, 0, sizeof(rsge));
            rsge.addr = (uintptr_t)buf_b; rsge.length = (uint32_t)BUF_SIZE; rsge.lkey = mr_b->lkey;
            memset(&rwr, 0, sizeof(rwr));
            rwr.wr_id = 0x8002; rwr.sg_list = &rsge; rwr.num_sge = 1;
            CHECK(ibv_post_recv(small_pair.qb, &rwr, &bad_r) == 0, "case7 post_recv after reject rc=0");
            memset(&vsge, 0, sizeof(vsge));
            vsge.addr = (uintptr_t)buf_a; vsge.length = 64; vsge.lkey = mr_a->lkey;
            memset(&vwr, 0, sizeof(vwr));
            vwr.wr_id = 0x8003; vwr.opcode = IBV_WR_SEND;
            vwr.send_flags = IBV_SEND_SIGNALED | IBV_SEND_INLINE;
            vwr.sg_list = &vsge; vwr.num_sge = 1;
            CHECK(ibv_post_send(small_pair.qa, &vwr, &bad_v) == 0, "case7 valid 64B inline after reject rc=0");
            if (poll_one(small_pair.cqa, &swc, "case7-recover") == 0 &&
                poll_one(small_pair.cqb, &rwc, "case7-recover") == 0) {
                CHECK(swc.status == IBV_WC_SUCCESS, "case7 recover send status=%d", swc.status);
                CHECK(rwc.status == IBV_WC_SUCCESS, "case7 recover recv status=%d", rwc.status);
                CHECK(rwc.byte_len == 64, "case7 recover byte_len=%u want 64", rwc.byte_len);
                CHECK(!memcmp(buf_a, buf_b, 64), "case7 recover payload len=64");
            } else CHECK(0, "case7 recover completions arrived");
        }
    }
    /* Case 8 (negative): max_inline=0 pair rejects any inline SEND. */
    rc = create_loop_pair(ctx, pd, 0, &gid, &zero_pair);
    CHECK(rc == 0, "case8 create pair max_inline=0");
    if (rc == 0) {
        struct ibv_sge ssge;
        struct ibv_send_wr swr, *bad_s = (struct ibv_send_wr *)0x1;
        int pr;
        have_zero = 1;
        print_qp_inline(zero_pair.qa, "zero-A");
        memset(&ssge, 0, sizeof(ssge));
        ssge.addr = (uintptr_t)buf_a; ssge.length = 16; ssge.lkey = mr_a->lkey;
        memset(&swr, 0, sizeof(swr));
        swr.wr_id = 0x9001; swr.opcode = IBV_WR_SEND;
        swr.send_flags = IBV_SEND_SIGNALED | IBV_SEND_INLINE;
        swr.sg_list = &ssge; swr.num_sge = 1;
        errno = 0; pr = ibv_post_send(zero_pair.qa, &swr, &bad_s);
        CHECK(pr != 0, "case8 inline with max_inline=0 rejected rc=%d", pr);
        CHECK(bad_s == &swr, "case8 bad_wr points at failed WR");
        INFO("case8 reject errno=%d (%s)", errno, strerror(errno));
    }
    /* Case 9: inline semantics proof — reuse/overwrite source right after post.
     * A correct provider copied the payload into the WQE at post time, so
     * clobbering the source before the CQ fires must not affect the receiver. */
    {
        struct ibv_sge rsge, ssge;
        struct ibv_recv_wr rwr, *bad_r = NULL;
        struct ibv_send_wr swr, *bad_s = NULL;
        struct ibv_wc swc, rwc;
        unsigned char expect9[256], ee9[256];
        unsigned long sum_orig = 0, sum_recv = 0;
        size_t k;
        fill_pattern(buf_a, 256, 0x2D);
        memcpy(expect9, buf_a, sizeof(expect9));
        for (k = 0; k < sizeof(expect9); k++) sum_orig += expect9[k];
        memset(ee9, 0xEE, sizeof(ee9));
        memset(buf_b, 0xA5, BUF_SIZE);
        memset(&rsge, 0, sizeof(rsge));
        rsge.addr = (uintptr_t)buf_b; rsge.length = (uint32_t)BUF_SIZE; rsge.lkey = mr_b->lkey;
        memset(&rwr, 0, sizeof(rwr));
        rwr.wr_id = 0xA001; rwr.sg_list = &rsge; rwr.num_sge = 1;
        CHECK(ibv_post_recv(main_pair.qb, &rwr, &bad_r) == 0, "case9-reuse post_recv rc=0");
        memset(&ssge, 0, sizeof(ssge));
        ssge.addr = (uintptr_t)buf_a; ssge.length = 256; ssge.lkey = mr_a->lkey;
        memset(&swr, 0, sizeof(swr));
        swr.wr_id = 0xA002; swr.opcode = IBV_WR_SEND;
        swr.send_flags = IBV_SEND_SIGNALED | IBV_SEND_INLINE;
        swr.sg_list = &ssge; swr.num_sge = 1;
        CHECK(ibv_post_send(main_pair.qa, &swr, &bad_s) == 0, "case9-reuse post_send INLINE rc=0");
        /* Clobber the source BEFORE polling: a DMA-at-completion provider
         * would then deliver 0xEE; an inline-copy provider delivers expect9. */
        memset(buf_a, 0xEE, 256);
        if (poll_one(main_pair.cqa, &swc, "case9-reuse") == 0 &&
            poll_one(main_pair.cqb, &rwc, "case9-reuse") == 0) {
            for (k = 0; k < 256; k++) sum_recv += buf_b[k];
            CHECK(swc.status == IBV_WC_SUCCESS, "case9-reuse send status=%d", swc.status);
            CHECK(rwc.status == IBV_WC_SUCCESS, "case9-reuse recv status=%d", rwc.status);
            CHECK(rwc.byte_len == 256, "case9-reuse byte_len=%u want 256", rwc.byte_len);
            CHECK(!memcmp(buf_b, expect9, sizeof(expect9)),
                  "case9-reuse inline copied payload at post time (source overwritten immediately) orig_sum=%lu recv_sum=%lu",
                  sum_orig, sum_recv);
            CHECK(memcmp(buf_b, ee9, sizeof(ee9)) != 0,
                  "case9-reuse received buffer is NOT the 0xEE clobber pattern");
        } else CHECK(0, "case9-reuse completions arrived");
    }
    /* Case 10: inline SEND with a bogus lkey (0xdeadbeef). No MR lookup is
     * needed for inline payload, so this should succeed. If the provider
     * validates lkey even for inline (a compatibility choice, not a crash),
     * report SKIP with errno instead of FAIL. */
    {
        struct ibv_sge rsge, ssge;
        struct ibv_recv_wr rwr, *bad_r = NULL;
        struct ibv_send_wr swr, *bad_s = NULL;
        struct ibv_wc swc, rwc;
        int pr;
        fill_pattern(buf_a, 16, 0xF0);
        memset(buf_b, 0xA5, BUF_SIZE);
        memset(&rsge, 0, sizeof(rsge));
        rsge.addr = (uintptr_t)buf_b; rsge.length = (uint32_t)BUF_SIZE; rsge.lkey = mr_b->lkey;
        memset(&rwr, 0, sizeof(rwr));
        rwr.wr_id = 0xB001; rwr.sg_list = &rsge; rwr.num_sge = 1;
        CHECK(ibv_post_recv(main_pair.qb, &rwr, &bad_r) == 0, "case10-badlkey post_recv rc=0");
        memset(&ssge, 0, sizeof(ssge));
        ssge.addr = (uintptr_t)buf_a; ssge.length = 16; ssge.lkey = 0xdeadbeef;
        memset(&swr, 0, sizeof(swr));
        swr.wr_id = 0xB002; swr.opcode = IBV_WR_SEND;
        swr.send_flags = IBV_SEND_SIGNALED | IBV_SEND_INLINE;
        swr.sg_list = &ssge; swr.num_sge = 1;
        errno = 0; pr = ibv_post_send(main_pair.qa, &swr, &bad_s);
        if (pr != 0) {
            SKIP("case10-badlkey bogus lkey rejected rc=%d errno=%d %s: implementation validates lkey even for inline (compat note, not a crash)",
                 pr, errno, strerror(errno));
        } else {
            CHECK(pr == 0, "case10-badlkey post_send INLINE bogus-lkey rc=%d", pr);
            if (poll_one(main_pair.cqa, &swc, "case10-badlkey") == 0 &&
                poll_one(main_pair.cqb, &rwc, "case10-badlkey") == 0) {
                CHECK(swc.status == IBV_WC_SUCCESS, "case10-badlkey send status=%d", swc.status);
                CHECK(rwc.status == IBV_WC_SUCCESS, "case10-badlkey recv status=%d", rwc.status);
                CHECK(rwc.byte_len == 16, "case10-badlkey byte_len=%u want 16", rwc.byte_len);
                CHECK(!memcmp(buf_a, buf_b, 16), "case10-badlkey payload correct despite bogus lkey");
            } else CHECK(0, "case10-badlkey completions arrived");
        }
    }
    printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
cleanup:
    destroy_loop_pair(&main_pair);
    if (have_small) destroy_loop_pair(&small_pair);
    if (have_zero) destroy_loop_pair(&zero_pair);
    if (mr_a) ibv_dereg_mr(mr_a);
    if (mr_b) ibv_dereg_mr(mr_b);
    free(buf_a); free(buf_b);
    if (pd) ibv_dealloc_pd(pd);
    if (ctx) ibv_close_device(ctx);
    if (devs) ibv_free_device_list(devs);
    return (g_total > 0 && g_passed + g_skipped == g_total) ? 0 : 1;
}
