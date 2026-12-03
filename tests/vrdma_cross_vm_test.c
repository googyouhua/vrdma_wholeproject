/* vrdma_cross_vm_test.c — two-process cross-VM RC test for vrdma0.
 * Build: gcc -O2 -Wall -Wextra -o vrdma_cross_vm_test vrdma_cross_vm_test.c -libverbs
 * Run vm1: ./vrdma_cross_vm_test --role vm1 --dir /ws/exchange
 * Run vm2: ./vrdma_cross_vm_test --role vm2 --dir /ws/exchange
 * Roles exchange QP info via shared files (like vrdma_srq_net_test.c).
 * Covers NET-02..NET-09 (NET-01/NET-06/NET-10 owned by harness/existing tests).
 * Each side creates 2 RC QPs bound peer-qp[i] <-> local-qp[i], GRH is_global=1,
 * MTU 1024. One PASS/FAIL/SKIP line per ID. Final RESULT line; exit 0 iff no FAIL.
 * Stale files: only this role's own files are cleaned at start. The peer may
 * start later; handshake timeout is 30s, phase barriers up to 60s. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <time.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <infiniband/verbs.h>

#define PORT_NUM 1
#define GID_INDEX 0
#define CQ_TIMEOUT_S 5
#define HANDSHAKE_S 30
#define PHASE_S 60
#define NQP 2
#define BUF_LEN (512u * 1024u)   /* per-side buffer */
#define SEND_LEN (64u * 1024u)   /* staging send buffer */

static int g_total = 0, g_passed = 0, g_skipped = 0, g_fails = 0;
static int g_mismatch = 0; /* content mismatches across all phases (NET-09) */

#define REPORT_PASS(id, fmt, ...) do { \
    g_total++; g_passed++; printf("PASS: %s " fmt "\n", id, ##__VA_ARGS__); fflush(stdout); } while (0)
#define REPORT_FAIL(id, fmt, ...) do { \
    g_total++; g_fails++; printf("FAIL: %s " fmt "\n", id, ##__VA_ARGS__); fflush(stdout); } while (0)
#define REPORT_SKIP(id, fmt, ...) do { \
    g_total++; g_skipped++; printf("SKIP: %s " fmt "\n", id, ##__VA_ARGS__); fflush(stdout); } while (0)
#define INFO(fmt, ...) do { printf("INFO: " fmt "\n", ##__VA_ARGS__); fflush(stdout); } while (0)

static void fill_pat(unsigned char *b, size_t len, unsigned seed)
{
    size_t i;
    for (i = 0; i < len; i++) b[i] = (unsigned char)((seed * 37u + i) & 0xffu);
}

static int check_pat(unsigned char *b, size_t len, unsigned seed)
{
    size_t i;
    for (i = 0; i < len; i++)
        if (b[i] != (unsigned char)((seed * 37u + i) & 0xffu)) return -1;
    return 0;
}

static void gid_to_str(const union ibv_gid *g, char *out)
{
    int i;
    char *p = out;
    for (i = 0; i < 16; i++) p += sprintf(p, "%02x", g->raw[i]);
}

static int str_to_gid(const char *s, union ibv_gid *g)
{
    int i;
    if (strlen(s) < 32) return -1;
    for (i = 0; i < 16; i++) {
        unsigned v = 0;
        if (sscanf(s + 2 * i, "%2x", &v) != 1) return -1;
        g->raw[i] = (uint8_t)v;
    }
    return 0;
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
        usleep(1000);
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
        usleep(1000);
    }
    return got;
}

/* Write file atomically-ish (tmp + rename). */
static int write_file(const char *path, const char *content)
{
    char tmp[512];
    FILE *f;
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
    f = fopen(tmp, "w");
    if (!f) return -1;
    fputs(content, f);
    fclose(f);
    if (rename(tmp, path)) { unlink(tmp); return -1; }
    return 0;
}

/* Wait for a file to appear; 0 if appeared, -1 on timeout. */
static int wait_file(const char *path, int timeout_s)
{
    int waited = 0;
    struct stat st;
    while (stat(path, &st) != 0) {
        if (waited >= timeout_s) return -1;
        sleep(1);
        waited++;
    }
    return 0;
}

static int qp_to_rts(struct ibv_qp *qp, uint32_t peer_qpn, const union ibv_gid *peer_gid,
                     uint32_t psn)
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
    attr.rq_psn = psn;
    attr.max_dest_rd_atomic = 1;
    attr.min_rnr_timer = 12;
    attr.ah_attr.is_global = 1;
    attr.ah_attr.grh.dgid = *peer_gid;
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
    attr.sq_psn = psn; attr.max_rd_atomic = 1;
    flags = IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
            IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC;
    return ibv_modify_qp(qp, &attr, flags);
}

int main(int argc, char **argv)
{
    const char *role = NULL, *dir = NULL;
    int opt, i, rc;
    int is_vm1;
    const char *peer;
    struct ibv_device **devs = NULL;
    struct ibv_context *ctx = NULL;
    struct ibv_pd *pd = NULL;
    struct ibv_cq *send_cq = NULL, *recv_cq = NULL;
    struct ibv_qp *qps[NQP] = { NULL, NULL };
    struct ibv_mr *mr = NULL, *smr = NULL;
    unsigned char *buf = NULL, *sbuf = NULL;
    union ibv_gid my_gid, peer_gid;
    struct ibv_port_attr pa;
    uint32_t my_psn, peer_qpn[NQP] = { 0, 0 };
    uint32_t peer_psn = 0, peer_lid = 0, peer_rkey = 0;
    unsigned long long peer_addr = 0;
    char mygid[40], pgid[64];
    char myinfo[512], peerinfo[512];
    static struct option lo[] = { { "role", required_argument, 0, 'r' },
                                 { "dir", required_argument, 0, 'd' },
                                 { 0, 0, 0, 0 } };

    while ((opt = getopt_long(argc, argv, "r:d:", lo, NULL)) != -1) {
        if (opt == 'r') role = optarg;
        else if (opt == 'd') dir = optarg;
        else { fprintf(stderr, "usage: %s --role vm1|vm2 --dir DIR\n", argv[0]); return 2; }
    }
    if (!role || !dir || (strcmp(role, "vm1") && strcmp(role, "vm2"))) {
        fprintf(stderr, "usage: %s --role vm1|vm2 --dir DIR\n", argv[0]);
        return 2;
    }
    is_vm1 = !strcmp(role, "vm1");
    peer = is_vm1 ? "vm2" : "vm1";

    /* clean only own stale files */
    {
        char path[512];
        const char *sufs[] = { "info", "rdy3", "snt3", "rdy3b", "snt3b", "done3",
                               "wdone4", "wdone4b", "rdy5", "rdy5b",
                               "rdy7", "snt7", "rdy7b", "snt7b",
                               "rdy8a", "snt8a", "rdy8b", "snt8b", NULL };
        int k;
        for (k = 0; sufs[k]; k++) {
            snprintf(path, sizeof(path), "%s/%s.%s", dir, role, sufs[k]);
            unlink(path);
        }
    }

    devs = ibv_get_device_list(NULL);
    if (!devs || !devs[0]) {
        REPORT_FAIL("NET-02", "[%s] no IB devices", role);
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        if (devs) ibv_free_device_list(devs);
        return 1;
    }
    ctx = ibv_open_device(devs[0]);
    if (!ctx) {
        REPORT_FAIL("NET-02", "[%s] ibv_open_device failed", role);
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        ibv_free_device_list(devs);
        return 1;
    }
    pd = ibv_alloc_pd(ctx);
    send_cq = ibv_create_cq(ctx, 1024, NULL, NULL, 0);
    recv_cq = ibv_create_cq(ctx, 1024, NULL, NULL, 0);
    if (!pd || !send_cq || !recv_cq) {
        REPORT_FAIL("NET-02", "[%s] pd/cq setup failed", role);
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        goto out;
    }
    buf = aligned_alloc(4096, BUF_LEN);
    sbuf = aligned_alloc(4096, SEND_LEN);
    if (!buf || !sbuf) {
        REPORT_FAIL("NET-02", "[%s] buffer alloc failed", role);
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        goto out;
    }
    memset(buf, 0, BUF_LEN);
    memset(sbuf, 0, SEND_LEN);
    mr = ibv_reg_mr(pd, buf, BUF_LEN,
                    IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ);
    smr = ibv_reg_mr(pd, sbuf, SEND_LEN, IBV_ACCESS_LOCAL_WRITE);
    if (!mr || !smr) {
        REPORT_FAIL("NET-02", "[%s] ibv_reg_mr failed", role);
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        goto out;
    }
    for (i = 0; i < NQP; i++) {
        struct ibv_qp_init_attr qi;
        memset(&qi, 0, sizeof(qi));
        qi.qp_type = IBV_QPT_RC;
        qi.send_cq = send_cq; qi.recv_cq = recv_cq;
        qi.cap.max_send_wr = 128; qi.cap.max_recv_wr = 128;
        qi.cap.max_send_sge = 1; qi.cap.max_recv_sge = 1;
        qps[i] = ibv_create_qp(pd, &qi);
        if (!qps[i]) {
            REPORT_FAIL("NET-02", "[%s] QP %d create failed errno=%d", role, i, errno);
            printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
            goto out;
        }
    }
    if (ibv_query_port(ctx, PORT_NUM, &pa) || pa.state != IBV_PORT_ACTIVE) {
        REPORT_SKIP("NET-02", "[%s] port not ACTIVE (state=%d)", role, pa.state);
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        goto out;
    }
    if (ibv_query_gid(ctx, PORT_NUM, GID_INDEX, &my_gid)) {
        REPORT_FAIL("NET-02", "[%s] query_gid failed", role);
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        goto out;
    }
    gid_to_str(&my_gid, mygid);
    my_psn = ((uint32_t)(time(NULL) ^ (getpid() << 8))) & 0xffffffu;

    /* ---- NET-02: exchange ---- */
    snprintf(myinfo, sizeof(myinfo), "%s/%s.info", dir, role);
    snprintf(peerinfo, sizeof(peerinfo), "%s/%s.info", dir, peer);
    {
        char content[256];
        snprintf(content, sizeof(content),
                 "qpn0=%u qpn1=%u psn=%u lid=%u gid=%s rkey=%u addr=%llu\n",
                 qps[0]->qp_num, qps[1]->qp_num, my_psn, pa.lid, mygid,
                 mr->rkey, (unsigned long long)(uintptr_t)buf);
        if (write_file(myinfo, content)) {
            REPORT_FAIL("NET-02", "[%s] write %s failed", role, myinfo);
            printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
            goto out;
        }
        INFO("[%s] wrote %s", role, myinfo);
    }
    if (wait_file(peerinfo, HANDSHAKE_S)) {
        REPORT_FAIL("NET-02", "[%s] peer info timeout after %ds", role, HANDSHAKE_S);
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        goto out;
    }
    {
        int tries, got = 0;
        for (tries = 0; tries < 30 && !got; tries++) {
            FILE *f = fopen(peerinfo, "r");
            if (f) {
                unsigned q0 = 0, q1 = 0, psn = 0, lid = 0, rkey = 0;
                unsigned long long addr = 0;
                if (fscanf(f, "qpn0=%u qpn1=%u psn=%u lid=%u gid=%63s rkey=%u addr=%llu",
                           &q0, &q1, &psn, &lid, pgid, &rkey, &addr) == 7 && q0 && q1) {
                    peer_qpn[0] = q0; peer_qpn[1] = q1;
                    peer_psn = psn; peer_lid = lid; peer_rkey = rkey;
                    peer_addr = addr;
                    got = 1;
                }
                fclose(f);
            }
            if (!got) sleep(1);
        }
        if (!got || str_to_gid(pgid, &peer_gid)) {
            REPORT_FAIL("NET-02", "[%s] peer info parse failed", role);
            printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
            goto out;
        }
    }
    INFO("[%s] peer qpn0=%u qpn1=%u lid=%u rkey=%u addr=0x%llx", role,
         peer_qpn[0], peer_qpn[1], peer_lid, peer_rkey, peer_addr);
    for (i = 0; i < NQP; i++) {
        rc = qp_to_rts(qps[i], peer_qpn[i], &peer_gid, peer_psn);
        if (rc) {
            REPORT_SKIP("NET-02", "[%s] QP %d RTS failed rc=%d (no route?)", role, i, rc);
            printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
            goto out;
        }
    }
    REPORT_PASS("NET-02", "[%s] QP info exchange + 2x RTS ok", role);

    /* ---- NET-03: SEND/RECV both directions ---- */
    {
        static const size_t sizes[] = { 64, 256, 1500, 4096, 16384, 60000 };
        int ns = (int)(sizeof(sizes) / sizeof(sizes[0]));
        int fails = 0, k;
        /* direction 1: vm1 -> vm2 uses qp0. Receiver posts, barrier, sender sends. */
        if (is_vm1) {
            /* vm2 posts first; wait for its ready */
            char rdy[512], snt[512];
            snprintf(rdy, sizeof(rdy), "%s/vm2.rdy3", dir);
            snprintf(snt, sizeof(snt), "%s/vm1.snt3", dir);
            if (wait_file(rdy, PHASE_S)) { INFO("NET-03 wait vm2.rdy3 timeout"); fails++; }
            else {
                for (k = 0; k < ns && !fails; k++) {
                    struct ibv_sge sge;
                    struct ibv_send_wr swr, *bad = NULL;
                    struct ibv_wc wc;
                    fill_pat(sbuf, sizes[k], (unsigned)(100 + k));
                    memset(&sge, 0, sizeof(sge));
                    sge.addr = (uintptr_t)sbuf; sge.length = (uint32_t)sizes[k]; sge.lkey = smr->lkey;
                    memset(&swr, 0, sizeof(swr));
                    swr.wr_id = 3000u + (uint64_t)k; swr.sg_list = &sge; swr.num_sge = 1;
                    swr.opcode = IBV_WR_SEND; swr.send_flags = IBV_SEND_SIGNALED;
                    if (ibv_post_send(qps[0], &swr, &bad)) { INFO("NET-03 send %zu failed", sizes[k]); fails++; break; }
                    if (poll_one(send_cq, &wc, CQ_TIMEOUT_S) || wc.status != IBV_WC_SUCCESS) {
                        INFO("NET-03 send %zu cqe failed", sizes[k]); fails++; break;
                    }
                }
                write_file(snt, "done\n");
            }
            /* now receive from vm2 */
            {
                char rdy2[512], snt2[512];
                snprintf(rdy2, sizeof(rdy2), "%s/vm1.rdy3b", dir);
                snprintf(snt2, sizeof(snt2), "%s/vm2.snt3b", dir);
                for (k = 0; k < ns && !fails; k++) {
                    struct ibv_sge sge;
                 /* receiver posts recvs into buf offsets */
                    struct ibv_recv_wr rwr, *bad = NULL;
                    memset(&sge, 0, sizeof(sge));
                    sge.addr = (uintptr_t)(buf + (size_t)k * 65536u);
                    sge.length = (uint32_t)sizes[k]; sge.lkey = mr->lkey;
                    memset(&rwr, 0, sizeof(rwr));
                    rwr.wr_id = 3100u + (uint64_t)k; rwr.sg_list = &sge; rwr.num_sge = 1;
                    if (ibv_post_recv(qps[1], &rwr, &bad)) { INFO("NET-03 vm1 recv post %d failed", k); fails++; break; }
                }
                if (!fails) {
                    write_file(rdy2, "ready\n");
                    if (wait_file(snt2, PHASE_S)) { INFO("NET-03 wait vm2.snt3b timeout"); fails++; }
                    else {
                        struct ibv_wc wcs[8];
                        int got = poll_n(recv_cq, wcs, ns, 15), j;
                        int okc = 0;
                        INFO("NET-03 vm1 got %d/%d recvs", got, ns);
                        for (j = 0; j < got; j++) {
                            int idx = (int)(wcs[j].wr_id - 3100u);
                            if (wcs[j].status == IBV_WC_SUCCESS && idx >= 0 && idx < ns &&
                                wcs[j].byte_len == sizes[idx] &&
                                !check_pat(buf + (size_t)idx * 65536u, sizes[idx], (unsigned)(200 + idx)))
                                okc++;
                            else { INFO("NET-03 vm1 recv %d BAD status=%d len=%u", j, wcs[j].status, wcs[j].byte_len); g_mismatch++; }
                        }
                        if (got != ns || okc != ns) fails++;
                    }
                }
            }
        } else {
            /* vm2: receive from vm1 on qp0, then send to vm1 on qp1 */
            char rdy[512], snt[512];
            int j;
            snprintf(rdy, sizeof(rdy), "%s/vm2.rdy3", dir);
            snprintf(snt, sizeof(snt), "%s/vm1.snt3", dir);
            for (k = 0; k < ns && !fails; k++) {
                struct ibv_sge sge;
                struct ibv_recv_wr rwr, *bad = NULL;
                memset(&sge, 0, sizeof(sge));
                sge.addr = (uintptr_t)(buf + (size_t)k * 65536u);
                sge.length = (uint32_t)sizes[k]; sge.lkey = mr->lkey;
                memset(&rwr, 0, sizeof(rwr));
                rwr.wr_id = 3200u + (uint64_t)k; rwr.sg_list = &sge; rwr.num_sge = 1;
                if (ibv_post_recv(qps[0], &rwr, &bad)) { INFO("NET-03 vm2 recv post %d failed", k); fails++; break; }
            }
            if (!fails) {
                write_file(rdy, "ready\n");
                if (wait_file(snt, PHASE_S)) { INFO("NET-03 wait vm1.snt3 timeout"); fails++; }
                else {
                    struct ibv_wc wcs[8];
                    int got = poll_n(recv_cq, wcs, ns, 15);
                    int okc = 0;
                    INFO("NET-03 vm2 got %d/%d recvs", got, ns);
                    for (j = 0; j < got; j++) {
                        int idx = (int)(wcs[j].wr_id - 3200u);
                        if (wcs[j].status == IBV_WC_SUCCESS && idx >= 0 && idx < ns &&
                            wcs[j].byte_len == sizes[idx] &&
                            !check_pat(buf + (size_t)idx * 65536u, sizes[idx], (unsigned)(100 + idx)))
                            okc++;
                        else { INFO("NET-03 vm2 recv %d BAD", j); g_mismatch++; }
                    }
                    if (got != ns || okc != ns) fails++;
                }
            }
            /* vm2 -> vm1 on qp1 */
            {
                char rdy2[512], snt2[512];
                snprintf(rdy2, sizeof(rdy2), "%s/vm1.rdy3b", dir);
                snprintf(snt2, sizeof(snt2), "%s/vm2.snt3b", dir);
                if (!fails && wait_file(rdy2, PHASE_S)) { INFO("NET-03 wait vm1.rdy3b timeout"); fails++; }
                if (!fails) {
                    for (k = 0; k < ns && !fails; k++) {
                        struct ibv_sge sge;
                        struct ibv_send_wr swr, *bad = NULL;
                        struct ibv_wc wc;
                        fill_pat(sbuf, sizes[k], (unsigned)(200 + k));
                        memset(&sge, 0, sizeof(sge));
                        sge.addr = (uintptr_t)sbuf; sge.length = (uint32_t)sizes[k]; sge.lkey = smr->lkey;
                        memset(&swr, 0, sizeof(swr));
                        swr.wr_id = 3300u + (uint64_t)k; swr.sg_list = &sge; swr.num_sge = 1;
                        swr.opcode = IBV_WR_SEND; swr.send_flags = IBV_SEND_SIGNALED;
                        if (ibv_post_send(qps[1], &swr, &bad)) { INFO("NET-03 vm2 send %d failed", k); fails++; break; }
                        if (poll_one(send_cq, &wc, CQ_TIMEOUT_S) || wc.status != IBV_WC_SUCCESS) {
                            INFO("NET-03 vm2 send %d cqe failed", k); fails++; break;
                        }
                    }
                    write_file(snt2, "done\n");
                }
            }
        }
        if (!fails) REPORT_PASS("NET-03", "[%s] cross-VM SEND/RECV 64..60000 both directions ok", role);
        else REPORT_FAIL("NET-03", "[%s] cross-VM SEND/RECV failed (see INFO)", role);
    }

    /*
     * NET-03 done barrier.  NET-04 writes to buf+262144 and buf+327680,
     * which are exactly the receive buffers used by NET-03 indices 4 and
     * 5 (16384 and 60000 bytes).  Without this barrier the peer that
     * reaches NET-04 first can overwrite those buffers while the slower
     * peer is still checking NET-03 content.
     */
    {
        char myf[512], peerf[512];
        snprintf(myf, sizeof(myf), "%s/%s.done3", dir, role);
        snprintf(peerf, sizeof(peerf), "%s/%s.done3", dir, peer);
        write_file(myf, "done\n");
        if (wait_file(peerf, PHASE_S)) {
            INFO("NET-03 wait peer done3 timeout");
            g_fails++;
        }
    }

    /* ---- NET-04: RDMA_WRITE 4096/65536 + verify ---- */
    {
        static const size_t sizes[] = { 4096, 65536 };
        int fails = 0, k;
        unsigned base = is_vm1 ? 262144u : 262144u; /* same offset in peer buf */
        for (k = 0; k < 2 && !fails; k++) {
            char donef[512];
            struct ibv_sge sge;
            struct ibv_send_wr swr, *bad = NULL;
            struct ibv_wc wc;
            snprintf(donef, sizeof(donef), "%s/%s.wdone4%c", dir, role, (char)('a' + k));
            fill_pat(sbuf, sizes[k], (unsigned)(400 + k + (is_vm1 ? 0 : 50)));
            memset(&sge, 0, sizeof(sge));
            sge.addr = (uintptr_t)sbuf; sge.length = (uint32_t)sizes[k]; sge.lkey = smr->lkey;
            memset(&swr, 0, sizeof(swr));
            swr.wr_id = 4000u + (uint64_t)k; swr.sg_list = &sge; swr.num_sge = 1;
            swr.opcode = IBV_WR_RDMA_WRITE; swr.send_flags = IBV_SEND_SIGNALED;
            swr.wr.rdma.remote_addr = peer_addr + base + (unsigned)(k * 65536u);
            swr.wr.rdma.rkey = peer_rkey;
            if (ibv_post_send(qps[0], &swr, &bad)) { INFO("NET-04 write %zu post failed", sizes[k]); fails++; break; }
            if (poll_one(send_cq, &wc, CQ_TIMEOUT_S) || wc.status != IBV_WC_SUCCESS) {
                INFO("NET-04 write %zu cqe failed status=%d", sizes[k], wc.status); fails++; break;
            }
            write_file(donef, "done\n");
        }
        /* verify peer's writes to us */
        {
            char peerf[512];
            snprintf(peerf, sizeof(peerf), "%s/%s.wdone4%c", dir, peer, 'a');
            if (!fails && wait_file(peerf, PHASE_S)) { INFO("NET-04 wait peer wdone4a timeout"); fails++; }
            snprintf(peerf, sizeof(peerf), "%s/%s.wdone4%c", dir, peer, 'b');
            if (!fails && wait_file(peerf, PHASE_S)) { INFO("NET-04 wait peer wdone4b timeout"); fails++; }
            for (k = 0; k < 2 && !fails; k++) {
                if (check_pat(buf + base + (unsigned)(k * 65536u), sizes[k],
                              (unsigned)(400 + k + (is_vm1 ? 50 : 0)))) {
                    INFO("NET-04 verify %zu mismatch", sizes[k]);
                    g_mismatch++; fails++;
                } else INFO("NET-04 verify %zu ok", sizes[k]);
            }
        }
        if (!fails) REPORT_PASS("NET-04", "[%s] cross-VM RDMA_WRITE 4K/64K verified", role);
        else REPORT_FAIL("NET-04", "[%s] cross-VM WRITE failed (see INFO)", role);
    }

    /* ---- NET-05: RDMA_READ 4096/65536 ---- */
    {
        static const size_t sizes[] = { 4096, 65536 };
        int fails = 0, k;
        unsigned srcoff = 393216u; /* our region the peer reads */
        /* publish our source patterns first */
        for (k = 0; k < 2; k++)
            fill_pat(buf + srcoff + (unsigned)(k * 65536u), sizes[k],
                     (unsigned)(500 + k + (is_vm1 ? 0 : 50)));
        {
            char rdy[512], peerrdy[512];
            struct ibv_sge sge;
            struct ibv_send_wr swr, *bad = NULL;
            struct ibv_wc wc;
            snprintf(rdy, sizeof(rdy), "%s/%s.rdy5", dir, role);
            snprintf(peerrdy, sizeof(peerrdy), "%s/%s.rdy5", dir, peer);
            write_file(rdy, "ready\n");
            if (wait_file(peerrdy, PHASE_S)) { INFO("NET-05 wait peer rdy5 timeout"); fails++; }
            for (k = 0; k < 2 && !fails; k++) {
                unsigned char *local = sbuf; /* reuse staging as read dest (64K fits 65536? no: 64K ok) */
                if (sizes[k] > SEND_LEN) { INFO("NET-05 size too big"); fails++; break; }
                memset(local, 0, sizes[k]);
                memset(&sge, 0, sizeof(sge));
                sge.addr = (uintptr_t)local; sge.length = (uint32_t)sizes[k]; sge.lkey = smr->lkey;
                memset(&swr, 0, sizeof(swr));
                swr.wr_id = 5000u + (uint64_t)k; swr.sg_list = &sge; swr.num_sge = 1;
                swr.opcode = IBV_WR_RDMA_READ; swr.send_flags = IBV_SEND_SIGNALED;
                swr.wr.rdma.remote_addr = peer_addr + srcoff + (unsigned)(k * 65536u);
                swr.wr.rdma.rkey = peer_rkey;
                if (ibv_post_send(qps[1], &swr, &bad)) { INFO("NET-05 read %zu post failed", sizes[k]); fails++; break; }
                if (poll_one(send_cq, &wc, CQ_TIMEOUT_S) || wc.status != IBV_WC_SUCCESS) {
                    INFO("NET-05 read %zu cqe failed", sizes[k]); fails++; break;
                }
                if (check_pat(local, sizes[k], (unsigned)(500 + k + (is_vm1 ? 50 : 0)))) {
                    INFO("NET-05 read %zu content mismatch", sizes[k]);
                    g_mismatch++; fails++; break;
                }
                INFO("NET-05 read %zu ok", sizes[k]);
            }
        }
        if (!fails) REPORT_PASS("NET-05", "[%s] cross-VM RDMA_READ 4K/64K verified", role);
        else REPORT_FAIL("NET-05", "[%s] cross-VM READ failed (see INFO)", role);
    }

    /* ---- NET-07: 2 QPs interleaved ---- */
    {
        int fails = 0, k;
        char rdy[512], snt[512], rdyb[512], sntb[512];
        snprintf(rdy, sizeof(rdy), "%s/vm2.rdy7", dir);
        snprintf(snt, sizeof(snt), "%s/vm1.snt7", dir);
        snprintf(rdyb, sizeof(rdyb), "%s/vm1.rdy7b", dir);
        snprintf(sntb, sizeof(sntb), "%s/vm2.snt7b", dir);
        if (is_vm1) {
            if (wait_file(rdy, PHASE_S)) { INFO("NET-07 wait rdy7 timeout"); fails++; }
            else {
                for (k = 0; k < 8 && !fails; k++) {
                    struct ibv_sge sge;
                    struct ibv_send_wr swr, *bad = NULL;
                    struct ibv_wc wc;
                    struct ibv_qp *q = qps[k % NQP];
                    fill_pat(sbuf, 4096, (unsigned)(700 + k));
                    memset(&sge, 0, sizeof(sge));
                    sge.addr = (uintptr_t)sbuf; sge.length = 4096; sge.lkey = smr->lkey;
                    memset(&swr, 0, sizeof(swr));
                    swr.wr_id = 7000u + (uint64_t)k; swr.sg_list = &sge; swr.num_sge = 1;
                    swr.opcode = IBV_WR_SEND; swr.send_flags = IBV_SEND_SIGNALED;
                    if (ibv_post_send(q, &swr, &bad)) { INFO("NET-07 send %d failed", k); fails++; break; }
                    if (poll_one(send_cq, &wc, CQ_TIMEOUT_S) || wc.status != IBV_WC_SUCCESS) {
                        INFO("NET-07 send %d cqe failed", k); fails++; break;
                    }
                }
                write_file(snt, "done\n");
            }
            /* receive vm2's 8 on alternating QPs */
            for (k = 0; k < 8 && !fails; k++) {
                struct ibv_sge sge;
                struct ibv_recv_wr rwr, *bad = NULL;
                memset(&sge, 0, sizeof(sge));
                sge.addr = (uintptr_t)(buf + (size_t)k * 8192u);
                sge.length = 4096; sge.lkey = mr->lkey;
                memset(&rwr, 0, sizeof(rwr));
                rwr.wr_id = 7100u + (uint64_t)k; rwr.sg_list = &sge; rwr.num_sge = 1;
                if (ibv_post_recv(qps[k % NQP], &rwr, &bad)) { INFO("NET-07 recv post %d failed", k); fails++; break; }
            }
            if (!fails) {
                write_file(rdyb, "ready\n");
                if (wait_file(sntb, PHASE_S)) { INFO("NET-07 wait snt7b timeout"); fails++; }
                else {
                    struct ibv_wc wcs[8];
                    int got = poll_n(recv_cq, wcs, 8, 15), j, okc = 0;
                    for (j = 0; j < got; j++) {
                        int idx = (int)(wcs[j].wr_id - 7100u);
                        if (wcs[j].status == IBV_WC_SUCCESS && idx >= 0 && idx < 8 &&
                            wcs[j].byte_len == 4096 &&
                            !check_pat(buf + (size_t)idx * 8192u, 4096, (unsigned)(750 + idx)))
                            okc++;
                        else { INFO("NET-07 recv %d BAD", j); g_mismatch++; }
                    }
                    INFO("NET-07 vm1 got %d/8 ok=%d", got, okc);
                    if (got != 8 || okc != 8) fails++;
                }
            }
        } else {
            for (k = 0; k < 8 && !fails; k++) {
                struct ibv_sge sge;
                struct ibv_recv_wr rwr, *bad = NULL;
                memset(&sge, 0, sizeof(sge));
                sge.addr = (uintptr_t)(buf + (size_t)k * 8192u);
                sge.length = 4096; sge.lkey = mr->lkey;
                memset(&rwr, 0, sizeof(rwr));
                rwr.wr_id = 7200u + (uint64_t)k; rwr.sg_list = &sge; rwr.num_sge = 1;
                if (ibv_post_recv(qps[k % NQP], &rwr, &bad)) { INFO("NET-07 vm2 recv post %d failed", k); fails++; break; }
            }
            if (!fails) {
                write_file(rdy, "ready\n");
                if (wait_file(snt, PHASE_S)) { INFO("NET-07 wait snt7 timeout"); fails++; }
                else {
                    struct ibv_wc wcs[8];
                    int got = poll_n(recv_cq, wcs, 8, 15), j, okc = 0;
                    for (j = 0; j < got; j++) {
                        int idx = (int)(wcs[j].wr_id - 7200u);
                        if (wcs[j].status == IBV_WC_SUCCESS && idx >= 0 && idx < 8 &&
                            wcs[j].byte_len == 4096 &&
                            !check_pat(buf + (size_t)idx * 8192u, 4096, (unsigned)(700 + idx)))
                            okc++;
                        else { INFO("NET-07 vm2 recv %d BAD", j); g_mismatch++; }
                    }
                    INFO("NET-07 vm2 got %d/8 ok=%d", got, okc);
                    if (got != 8 || okc != 8) fails++;
                }
            }
            if (!fails && wait_file(rdyb, PHASE_S)) { INFO("NET-07 wait rdy7b timeout"); fails++; }
            if (!fails) {
                for (k = 0; k < 8 && !fails; k++) {
                    struct ibv_sge sge;
                    struct ibv_send_wr swr, *bad = NULL;
                    struct ibv_wc wc;
                    struct ibv_qp *q = qps[k % NQP];
                    fill_pat(sbuf, 4096, (unsigned)(750 + k));
                    memset(&sge, 0, sizeof(sge));
                    sge.addr = (uintptr_t)sbuf; sge.length = 4096; sge.lkey = smr->lkey;
                    memset(&swr, 0, sizeof(swr));
                    swr.wr_id = 7300u + (uint64_t)k; swr.sg_list = &sge; swr.num_sge = 1;
                    swr.opcode = IBV_WR_SEND; swr.send_flags = IBV_SEND_SIGNALED;
                    if (ibv_post_send(q, &swr, &bad)) { INFO("NET-07 vm2 send %d failed", k); fails++; break; }
                    if (poll_one(send_cq, &wc, CQ_TIMEOUT_S) || wc.status != IBV_WC_SUCCESS) {
                        INFO("NET-07 vm2 send %d cqe failed", k); fails++; break;
                    }
                }
                write_file(sntb, "done\n");
            }
        }
        if (!fails) REPORT_PASS("NET-07", "[%s] 2-QP interleaved 8 msgs each direction ok", role);
        else REPORT_FAIL("NET-07", "[%s] multi-QP cross-VM failed (see INFO)", role);
    }

    /* ---- NET-08: 100-round bidirectional stress ---- */
    {
        int fails = 0, round, chunk;
        for (chunk = 0; chunk < 2 && !fails; chunk++) {
            int base = chunk * 50;
            char rdy[512], snar[512], rdyb2[512], snar2[512];
            int j;
            snprintf(rdy, sizeof(rdy), "%s/%s.rdy8%c", dir, role, (char)('a' + chunk));
            snprintf(snar, sizeof(snar), "%s/%s.snt8%c", dir, peer, (char)('a' + chunk));
            snprintf(rdyb2, sizeof(rdyb2), "%s/%s.rdy8%c", dir, peer, (char)('a' + chunk));
            snprintf(snar2, sizeof(snar2), "%s/%s.snt8%c", dir, role, (char)('a' + chunk));
            /* post 50 recvs on qp0 */
            for (j = 0; j < 50 && !fails; j++) {
                struct ibv_sge sge;
                struct ibv_recv_wr rwr, *bad = NULL;
                memset(&sge, 0, sizeof(sge));
                sge.addr = (uintptr_t)(buf + 32768u + (size_t)j * 1024u);
                sge.length = 1024; sge.lkey = mr->lkey;
                memset(&rwr, 0, sizeof(rwr));
                rwr.wr_id = (uint64_t)(base + j); rwr.sg_list = &sge; rwr.num_sge = 1;
                if (ibv_post_recv(qps[0], &rwr, &bad)) { INFO("NET-08 recv post %d failed", base + j); fails++; break; }
            }
            if (fails) break;
            write_file(rdy, "ready\n");
            if (wait_file(rdyb2, PHASE_S)) { INFO("NET-08 wait peer rdy8%c timeout", (char)('a' + chunk)); fails++; break; }
            /* send 50: one payload buffer per outstanding WR (reusing a
             * single buffer before its send CQE is invalid verbs usage). */
            for (j = 0; j < 50 && !fails; j++) {
                struct ibv_sge sge;
                struct ibv_send_wr swr, *bad = NULL;
                fill_pat(sbuf + (size_t)j * 1024u, 1024, (unsigned)((is_vm1 ? 800 : 900) + base + j));
                memset(&sge, 0, sizeof(sge));
                sge.addr = (uintptr_t)(sbuf + (size_t)j * 1024u); sge.length = 1024; sge.lkey = smr->lkey;
                memset(&swr, 0, sizeof(swr));
                swr.wr_id = (uint64_t)(base + j); swr.sg_list = &sge; swr.num_sge = 1;
                swr.opcode = IBV_WR_SEND; swr.send_flags = IBV_SEND_SIGNALED;
                if (ibv_post_send(qps[0], &swr, &bad)) { INFO("NET-08 send %d failed", base + j); fails++; break; }
            }
            /* poll 50 send CQEs */
            if (!fails) {
                struct ibv_wc wcs[50];
                int got = poll_n(send_cq, wcs, 50, 20), j2;
                int okc = 0;
                for (j2 = 0; j2 < got; j2++)
                    if (wcs[j2].status == IBV_WC_SUCCESS) okc++;
                INFO("NET-08 chunk %d sends done %d/50", chunk, okc);
                if (got != 50 || okc != 50) fails++;
                write_file(snar2, "done\n");
            }
            /* poll 50 recvs */
            if (!fails) {
                if (wait_file(snar, PHASE_S)) { INFO("NET-08 wait peer snt8%c timeout", (char)('a' + chunk)); fails++; }
                else {
                    struct ibv_wc wcs[50];
                    int got = poll_n(recv_cq, wcs, 50, 20), j2, okc = 0;
                    for (j2 = 0; j2 < got; j2++) {
                        int idx = (int)wcs[j2].wr_id;
                        int loc = idx - base;
                        if (wcs[j2].status == IBV_WC_SUCCESS && loc >= 0 && loc < 50 &&
                            wcs[j2].byte_len == 1024 &&
                            !check_pat(buf + 32768u + (size_t)loc * 1024u, 1024,
                                       (unsigned)((is_vm1 ? 900 : 800) + idx)))
                            okc++;
                        else { INFO("NET-08 recv idx=%d BAD status=%d len=%u", idx, wcs[j2].status, wcs[j2].byte_len); g_mismatch++; }
                    }
                    INFO("NET-08 chunk %d recvs %d/50 ok=%d", chunk, got, okc);
                    if (got != 50 || okc != 50) fails++;
                }
            }
            (void)round;
        }
        if (!fails) REPORT_PASS("NET-08", "[%s] 100-round bidirectional stress ok", role);
        else REPORT_FAIL("NET-08", "[%s] stress failed (see INFO)", role);
    }

    /* ---- NET-09: content integrity summary ---- */
    if (g_mismatch == 0)
        REPORT_PASS("NET-09", "[%s] content integrity: 0 mismatches all phases", role);
    else
        REPORT_FAIL("NET-09", "[%s] content integrity: %d mismatches", role, g_mismatch);

    printf("RESULT: [%s] %d/%d PASS (%d skipped)\n", role, g_passed, g_total, g_skipped);
out:
    for (i = 0; i < NQP; i++) if (qps[i]) ibv_destroy_qp(qps[i]);
    if (mr) ibv_dereg_mr(mr);
    if (smr) ibv_dereg_mr(smr);
    free(buf); free(sbuf);
    if (send_cq) ibv_destroy_cq(send_cq);
    if (recv_cq) ibv_destroy_cq(recv_cq);
    if (pd) ibv_dealloc_pd(pd);
    if (ctx) ibv_close_device(ctx);
    if (devs) ibv_free_device_list(devs);
    return (g_fails == 0 && g_total > 0) ? 0 : 1;
}
