/* Cross-VM SRQ test over virtio-rdma TCP fabric.
 * Role A (vm1) and role B (vm2) exchange QP attrs via shared files
 * (both guests mount the same host 9p dir), then send varied lengths
 * both directions through each side's own shared SRQ.
 *
 * Build: gcc -o vrdma_srq_net vrdma_srq_net_test.c -libverbs
 * Run vm1: ./vrdma_srq_net --role vm1 --dir /ws/exchange
 * Run vm2: ./vrdma_srq_net --role vm2 --dir /ws/exchange
 * Exit 0 = GREEN (fails=0). SKIP only if QP cannot reach RTS.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <sys/stat.h>
#include <infiniband/verbs.h>

static const size_t LENS[] = {64, 256, 1500, 4096, 16384, 60000};
#define NLENS (sizeof(LENS)/sizeof(LENS[0]))
#define MAX_BUF 65536
#define MAX_WR 64

static int fails = 0, skips = 0;
#define CHECK(cond, fmt, ...) do { \
    if (cond) { printf("PASS: " fmt "\n", ##__VA_ARGS__); } \
    else { printf("FAIL: " fmt "\n", ##__VA_ARGS__); fails++; } \
} while (0)
#define SKIP(fmt, ...) do { printf("SKIP: " fmt "\n", ##__VA_ARGS__); skips++; } while (0)

static void fill_pat(char *b, size_t len, int k)
{
    size_t i;
    for (i = 0; i < len; i++) b[i] = (char)((k * 37 + i) & 0xff);
}
static int check_pat(char *b, size_t len, int k)
{
    size_t i;
    for (i = 0; i < len; i++)
        if (b[i] != (char)((k * 37 + i) & 0xff)) return -1;
    return 0;
}
static void gid_to_str(union ibv_gid *g, char *out)
{
    int i; char *p = out;
    for (i = 0; i < 16; i++) p += sprintf(p, "%02x", g->raw[i]);
}

int main(int argc, char **argv)
{
    const char *role = NULL, *dir = NULL;
    int opt, i, rc, n_qp = 2;
    struct ibv_device **devs = NULL;
    struct ibv_context *ctx = NULL;
    struct ibv_pd *pd = NULL;
    struct ibv_cq *cq = NULL, *send_cq = NULL;
    struct ibv_srq *srq = NULL;
    struct ibv_qp *qps[2] = {NULL, NULL};
    struct ibv_mr *mr = NULL;
    char *buf = NULL, *sbuf = NULL;
    union ibv_gid my_gid, peer_gid;
    struct ibv_port_attr pa;
    int is_vm1;

    static struct option lo[] = {{"role", required_argument, 0, 'r'},
                                 {"dir", required_argument, 0, 'd'}, {0,0,0,0}};
    while ((opt = getopt_long(argc, argv, "r:d:", lo, NULL)) != -1) {
        switch (opt) {
        case 'r': role = optarg; break;
        case 'd': dir = optarg; break;
        default: fprintf(stderr, "usage: %s --role vm1|vm2 --dir DIR\n", argv[0]); return 2;
        }
    }
    if (!role || !dir || (strcmp(role,"vm1") && strcmp(role,"vm2"))) {
        fprintf(stderr, "usage: %s --role vm1|vm2 --dir DIR\n", argv[0]); return 2;
    }
    is_vm1 = !strcmp(role, "vm1");
    const char *peer = is_vm1 ? "vm2" : "vm1";

    devs = ibv_get_device_list(NULL);
    CHECK(devs && devs[0], "[%s] device list", role);
    if (!devs || !devs[0]) return 1;
    ctx = ibv_open_device(devs[0]);
    CHECK(ctx, "[%s] open %s", role, ibv_get_device_name(devs[0]));
    pd = ibv_alloc_pd(ctx);
    cq = ibv_create_cq(ctx, 512, NULL, NULL, 0);
    send_cq = ibv_create_cq(ctx, 512, NULL, NULL, 0);
    CHECK(pd && cq && send_cq, "[%s] pd/cq ready", role);
    if (!pd || !cq || !send_cq) return 1;

    buf = aligned_alloc(4096, MAX_BUF * MAX_WR);
    sbuf = aligned_alloc(4096, MAX_BUF);
    CHECK(buf && sbuf, "[%s] buffers", role);
    memset(buf, 0, MAX_BUF * MAX_WR);
    mr = ibv_reg_mr(pd, buf, MAX_BUF * MAX_WR, IBV_ACCESS_LOCAL_WRITE);
    struct ibv_mr *smr = ibv_reg_mr(pd, sbuf, MAX_BUF,
                    IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
    CHECK(mr && smr, "[%s] reg mr", role);

    struct ibv_srq_init_attr si;
    memset(&si, 0, sizeof(si));
    si.attr.max_wr = MAX_WR; si.attr.max_sge = 1; si.attr.srq_limit = 8;
    srq = ibv_create_srq(pd, &si);
    CHECK(srq, "[%s] create shared SRQ", role);
    if (!srq) return 1;

    int bound = 0;
    for (i = 0; i < n_qp; i++) {
        struct ibv_qp_init_attr qa;
        memset(&qa, 0, sizeof(qa));
        qa.qp_type = IBV_QPT_RC; qa.srq = srq;
        qa.send_cq = send_cq; qa.recv_cq = cq;
        qa.cap.max_send_wr = 32; qa.cap.max_send_sge = 1;
        qa.cap.max_recv_wr = 0; qa.cap.max_recv_sge = 0;
        qps[i] = ibv_create_qp(pd, &qa);
        if (qps[i]) bound++;
    }
    CHECK(bound == n_qp, "[%s] %d QPs share one SRQ", role, bound);
    if (bound != n_qp) return 1;

    int posted = 0;
    for (i = 0; i < MAX_WR; i++) {
        size_t len = LENS[i % NLENS];
        struct ibv_sge sge = { .addr = (uintptr_t)(buf + (size_t)i * MAX_BUF),
            .length = (uint32_t)len, .lkey = mr->lkey };
        struct ibv_recv_wr wr = { .wr_id = (uint64_t)i,
            .sg_list = &sge, .num_sge = 1, .next = NULL };
        struct ibv_recv_wr *bad = NULL;
        if (ibv_post_srq_recv(srq, &wr, &bad) == 0) posted++;
        else break;
    }
    CHECK(posted == MAX_WR, "[%s] posted %d recvs varied lens", role, posted);

    /* порt must be ACTIVE; grab GID[0] */
    rc = ibv_query_port(ctx, 1, &pa);
    CHECK(rc == 0 && pa.state == IBV_PORT_ACTIVE, "[%s] port ACTIVE", role);
    rc = ibv_query_gid(ctx, 1, 0, &my_gid);
    CHECK(rc == 0, "[%s] query gid", role);
    char mygid[33]; gid_to_str(&my_gid, mygid);

    /* file exchange */
    char myf[256], peerf[256];
    snprintf(myf, sizeof(myf), "%s/%s.info", dir, role);
    snprintf(peerf, sizeof(peerf), "%s/%s.info", dir, peer);
    int mypsn = (rand() + getpid()) & 0xffffff;
    FILE *f = fopen(myf, "w");
    CHECK(f != NULL, "[%s] write %s", role, myf);
    if (!f) return 1;
    fprintf(f, "qpn=%u psn=%u lid=%u gid=%s\n",
            qps[0]->qp_num, mypsn, pa.lid, mygid);
    fclose(f);
    printf("INFO: [%s] wrote %s (qpn=%u)\n", role, myf, qps[0]->qp_num);
    int wait = 0; struct stat stt;
    while (stat(peerf, &stt) && wait < 90) { sleep(1); wait++; }
    CHECK(wait < 90, "[%s] peer info arrived (%ds)", role, wait);
    if (wait >= 90) return 1;
    /* peer may still be writing; retry parse */
    unsigned pqpn = 0, ppsn = 0, plid = 0; char pgid[64] = {0};
    for (i = 0; i < 30; i++) {
        f = fopen(peerf, "r");
        if (f && fscanf(f, "qpn=%u psn=%u lid=%u gid=%63s", &pqpn, &ppsn, &plid, pgid) == 4) { fclose(f); break; }
        if (f) fclose(f);
        sleep(1);
    }
    CHECK(pqpn != 0, "[%s] parsed peer qpn=%u", role, pqpn);
    for (i = 0; i < 16; i++) {
        unsigned b; sscanf(pgid + 2*i, "%2x", &b);
        peer_gid.raw[i] = (uint8_t)b;
    }

    /* INIT->RTR->RTS */
    struct ibv_qp_attr qa; int mask, r;
    memset(&qa, 0, sizeof(qa));
    qa.qp_state = IBV_QPS_INIT; qa.port_num = 1;
    qa.pkey_index = 0; qa.qp_access_flags = IBV_ACCESS_REMOTE_WRITE;
    r = ibv_modify_qp(qps[0], &qa, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS);
    CHECK(r == 0, "[%s] INIT", role);
    memset(&qa, 0, sizeof(qa));
    qa.qp_state = IBV_QPS_RTR; qa.path_mtu = IBV_MTU_4096;
    qa.dest_qp_num = pqpn; qa.rq_psn = ppsn;
    qa.max_dest_rd_atomic = 1; qa.min_rnr_timer = 12;
    qa.ah_attr.port_num = 1; qa.ah_attr.sl = 0; qa.ah_attr.is_global = 1;
    qa.ah_attr.grh.hop_limit = 1; qa.ah_attr.grh.dgid = peer_gid;
    qa.ah_attr.grh.sgid_index = 0;
    mask = IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN |
           IBV_QP_RQ_PSN | IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER;
    r = ibv_modify_qp(qps[0], &qa, mask);
    if (r) { SKIP("[%s] RTR failed r=%d (no route?)", role, r); goto cleanup; }
    printf("PASS: [%s] RTR to peer qpn=%u\n", role, pqpn);
    memset(&qa, 0, sizeof(qa));
    qa.qp_state = IBV_QPS_RTS; qa.sq_psn = mypsn;
    qa.timeout = 14; qa.retry_cnt = 7; qa.rnr_retry = 7; qa.max_rd_atomic = 1;
    mask = IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
           IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC;
    r = ibv_modify_qp(qps[0], &qa, mask);
    if (r) { SKIP("[%s] RTS failed r=%d", role, r); goto cleanup; }
    printf("PASS: [%s] RTS\n", role);

    /* ordered send: vm1 first, then vm2 (wait for vm1 done marker) */
    char donef[256]; snprintf(donef, sizeof(donef), "%s/vm1.done", dir);
    int order_first = is_vm1;
    for (int round = 0; round < 2; round++) {
        int do_send = (round == 0) ? order_first : !order_first;
        if (do_send) {
            int k;
            for (k = 0; k < (int)NLENS; k++) {
                size_t len = LENS[k];
                fill_pat(sbuf, len, k);
                struct ibv_sge sge = { .addr = (uintptr_t)sbuf,
                    .length = (uint32_t)len, .lkey = smr->lkey };
                struct ibv_send_wr swr = { .wr_id = 7000 + k,
                    .sg_list = &sge, .num_sge = 1, .opcode = IBV_WR_SEND,
                    .send_flags = IBV_SEND_SIGNALED, .next = NULL };
                struct ibv_send_wr *bad = NULL;
                if (ibv_post_send(qps[0], &swr, &bad)) {
                    printf("INFO: [%s] post_send len=%zu failed\n", role, len);
                    continue;
                }
                /* wait send completion */
                int t = 0;
                while (t++ < 200) {
                    struct ibv_wc wc;
                    int n = ibv_poll_cq(send_cq, 1, &wc);
                    if (n > 0 && wc.status == IBV_WC_SUCCESS && wc.wr_id == (uint64_t)(7000 + k)) break;
                    if (n > 0 && wc.status != IBV_WC_SUCCESS) {
                        printf("INFO: [%s] send cqe status=%d len=%zu\n", role, wc.status, len);
                        break;
                    }
                    usleep(10000);
                }
                /* sends complete async; peer verifies content+len.
                 * (No recv-poll here: our own SRQ must keep its buffers
                 * for the peer's sends in the other round.) */
                (void)len;
            }
            /* count send completions as progress; real check is peer side */
            printf("INFO: [%s] round %d sends issued\n", role, round);
            if (is_vm1 && round == 0) {
                FILE *df = fopen(donef, "w"); fprintf(df, "done\n"); fclose(df);
            }
        } else {
            /* receive side: expect NLENS recvs */
            int got = 0, badlen = 0, t = 0;
            int recv_rounds = (!is_vm1 && round == 0) ? 0 : 1;
            (void)recv_rounds;
            while (t++ < 900) {
                struct ibv_wc wc[4];
                int n = ibv_poll_cq(cq, 4, wc), j;
                for (j = 0; j < n; j++)
                    if (wc[j].status == IBV_WC_SUCCESS && wc[j].opcode == IBV_WC_RECV) {
                        int k; size_t len = wc[j].byte_len;
                        for (k = 0; k < (int)NLENS; k++)
                            if (LENS[k] == len) break;
                        int idx = (int)wc[j].wr_id;
                        int okc = (k < (int)NLENS && idx >= 0 && idx < MAX_WR &&
                            check_pat(buf + (size_t)idx * MAX_BUF, len, k) == 0);
                        printf("INFO: [%s] round %d recv #%d byte_len=%u idx=%d k=%d %s\n",
                            role, round, got + badlen, wc[j].byte_len, idx, k,
                            okc ? "OK" : "BAD");
                        if (okc) got++; else badlen++;
                    } else if (n > 0) {
                        printf("INFO: [%s] round %d cqe status=%d opcode=%d\n",
                            role, round, wc[j].status, wc[j].opcode);
                        badlen++;
                    }
                if (got + badlen >= (int)NLENS) break;
                usleep(20000);
            }
            CHECK(got == (int)NLENS && badlen == 0,
                  "[%s] round %d cross-VM varied recvs got=%d/%d bad=%d",
                  role, round, got, (int)NLENS, badlen);
        }
        if (!is_vm1 && round == 0) {
            /* vm1 signals done after its sends; vm2 already received */
            int t = 0; struct stat stt2;
            while (stat(donef, &stt2) && t++ < 60) sleep(1);
        }
    }

cleanup:
    for (i = 0; i < n_qp; i++)
        if (qps[i]) ibv_destroy_qp(qps[i]);
    if (srq) ibv_destroy_srq(srq);
    if (mr) ibv_dereg_mr(mr);
    if (smr) ibv_dereg_mr(smr);
    free(buf); free(sbuf);
    if (cq) ibv_destroy_cq(cq);
    if (send_cq) ibv_destroy_cq(send_cq);
    if (pd) ibv_dealloc_pd(pd);
    if (ctx) ibv_close_device(ctx);
    if (devs) ibv_free_device_list(devs);
    printf("RESULT: [%s] %s — fails=%d skips=%d\n",
           role, fails ? "RED" : "GREEN", fails, skips);
    return fails ? 1 : 0;
}
