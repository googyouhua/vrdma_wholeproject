/* vrdma_robustness_test.c — process-level robustness for vrdma0.
 * Build: gcc -O2 -Wall -Wextra -o vrdma_robustness_test vrdma_robustness_test.c -libverbs
 * Run  : ./vrdma_robustness_test [-d vrdma0]
 * Covers ROB-05 (4 child processes loopback), ROB-06 (SIGKILL child with
 * pending unsignaled WRs, device still usable), ROB-08 (4096 CQE batch drain).
 * NOTE: ROB-01 (module unload/reload) is owned by the execution harness via
 * shell (modprobe), not by this program. One PASS/FAIL/SKIP line per ID.
 * Final RESULT line; exit 0 iff no FAIL. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <getopt.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/select.h>
#include <sys/time.h>
#include <arpa/inet.h>
#include <infiniband/verbs.h>

#define DEFAULT_DEV "vrdma0"
#define PORT_NUM 1
#define GID_INDEX 0
#define CQ_TIMEOUT_S 5

static const char *opt_dev = DEFAULT_DEV;
static int g_total = 0, g_passed = 0, g_skipped = 0;

#define REPORT_PASS(id, fmt, ...) do { \
    g_total++; g_passed++; printf("PASS: %s " fmt "\n", id, ##__VA_ARGS__); } while (0)
#define REPORT_FAIL(id, fmt, ...) do { \
    g_total++; printf("FAIL: %s " fmt "\n", id, ##__VA_ARGS__); } while (0)
#define REPORT_SKIP(id, fmt, ...) do { \
    g_total++; g_skipped++; printf("SKIP: %s " fmt "\n", id, ##__VA_ARGS__); } while (0)
#define INFO(fmt, ...) do { printf("INFO: " fmt "\n", ##__VA_ARGS__); fflush(stdout); } while (0)

static void fill_pattern(unsigned char *buf, size_t len, unsigned char base)
{
    size_t i;
    for (i = 0; i < len; i++) buf[i] = (unsigned char)((base + i) & 0xff);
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

static struct ibv_device *find_dev(struct ibv_device **devs)
{
    int i;
    for (i = 0; devs[i]; i++)
        if (!strcmp(ibv_get_device_name(devs[i]), opt_dev)) return devs[i];
    return NULL;
}

/* Child body for ROB-05: own context, pair, 50 SEND/RECV. Returns exit code. */
static int child_loopback(int childno)
{
    struct ibv_device **devs = NULL;
    struct ibv_device *dev = NULL;
    struct ibv_context *ctx = NULL;
    struct ibv_pd *pd = NULL;
    struct ibv_cq *cqa = NULL, *cqb = NULL;
    struct ibv_qp *qa = NULL, *qb = NULL;
    struct ibv_mr *mra = NULL, *mrb = NULL;
    unsigned char *bufA = NULL, *bufB = NULL;
    union ibv_gid gid;
    int k, rc = 1;
    devs = ibv_get_device_list(NULL);
    if (!devs || !devs[0]) goto done;
    dev = find_dev(devs);
    if (!dev) goto done;
    ctx = ibv_open_device(dev);
    if (!ctx) goto done;
    if (ibv_query_gid(ctx, PORT_NUM, GID_INDEX, &gid)) goto done;
    pd = ibv_alloc_pd(ctx);
    bufA = aligned_alloc(4096, 4096);
    bufB = aligned_alloc(4096, 4096);
    if (!pd || !bufA || !bufB) goto done;
    cqa = ibv_create_cq(ctx, 64, NULL, NULL, 0);
    cqb = ibv_create_cq(ctx, 64, NULL, NULL, 0);
    if (!cqa || !cqb) goto done;
    mra = ibv_reg_mr(pd, bufA, 4096, IBV_ACCESS_LOCAL_WRITE);
    mrb = ibv_reg_mr(pd, bufB, 4096, IBV_ACCESS_LOCAL_WRITE);
    if (!mra || !mrb) goto done;
    {
        struct ibv_qp_init_attr qi;
        memset(&qi, 0, sizeof(qi));
        qi.qp_type = IBV_QPT_RC; qi.send_cq = cqa; qi.recv_cq = cqa;
        qi.cap.max_send_wr = 16; qi.cap.max_recv_wr = 16;
        qi.cap.max_send_sge = 1; qi.cap.max_recv_sge = 1;
        qa = ibv_create_qp(pd, &qi);
        memset(&qi, 0, sizeof(qi));
        qi.qp_type = IBV_QPT_RC; qi.send_cq = cqb; qi.recv_cq = cqb;
        qi.cap.max_send_wr = 16; qi.cap.max_recv_wr = 16;
        qi.cap.max_send_sge = 1; qi.cap.max_recv_sge = 1;
        qb = ibv_create_qp(pd, &qi);
    }
    if (!qa || !qb) goto done;
    if (qp_to_rts(qa, qb->qp_num, &gid)) goto done;
    if (qp_to_rts(qb, qa->qp_num, &gid)) goto done;
    rc = 0;
    for (k = 0; k < 50 && rc == 0; k++) {
        struct ibv_sge rsge, ssge;
        struct ibv_recv_wr rwr, *bad_r = NULL;
        struct ibv_send_wr swr, *bad_s = NULL;
        struct ibv_wc swc, rwc;
        fill_pattern(bufA, 256, (unsigned char)(childno * 50 + k));
        memset(bufB, 0, 256);
        memset(&rsge, 0, sizeof(rsge));
        rsge.addr = (uintptr_t)bufB; rsge.length = 256; rsge.lkey = mrb->lkey;
        memset(&rwr, 0, sizeof(rwr));
        rwr.wr_id = (uint64_t)k; rwr.sg_list = &rsge; rwr.num_sge = 1;
        if (ibv_post_recv(qb, &rwr, &bad_r)) { rc = 1; break; }
        memset(&ssge, 0, sizeof(ssge));
        ssge.addr = (uintptr_t)bufA; ssge.length = 256; ssge.lkey = mra->lkey;
        memset(&swr, 0, sizeof(swr));
        swr.wr_id = (uint64_t)k; swr.opcode = IBV_WR_SEND;
        swr.send_flags = IBV_SEND_SIGNALED; swr.sg_list = &ssge; swr.num_sge = 1;
        if (ibv_post_send(qa, &swr, &bad_s)) { rc = 1; break; }
        if (poll_one(cqa, &swc, CQ_TIMEOUT_S)) { rc = 1; break; }
        if (poll_one(cqb, &rwc, CQ_TIMEOUT_S)) { rc = 1; break; }
        if (swc.status != IBV_WC_SUCCESS || rwc.status != IBV_WC_SUCCESS) { rc = 1; break; }
        if (memcmp(bufA, bufB, 256)) { rc = 1; break; }
    }
done:
    if (qa) ibv_destroy_qp(qa);
    if (qb) ibv_destroy_qp(qb);
    if (cqa) ibv_destroy_cq(cqa);
    if (cqb) ibv_destroy_cq(cqb);
    if (mra) ibv_dereg_mr(mra);
    if (mrb) ibv_dereg_mr(mrb);
    free(bufA); free(bufB);
    if (pd) ibv_dealloc_pd(pd);
    if (ctx) ibv_close_device(ctx);
    if (devs) ibv_free_device_list(devs);
    return rc;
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
        REPORT_FAIL("ROB-05", "no IB devices");
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        if (devs) ibv_free_device_list(devs);
        return 1;
    }
    dev = find_dev(devs);
    if (!dev) {
        REPORT_FAIL("ROB-05", "device '%s' not present", opt_dev);
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        ibv_free_device_list(devs);
        return 1;
    }

    /* ---- ROB-05: 4 forked children, each loopback ---- */
    {
        pid_t pids[4];
        int k, fails = 0, launched = 0;
        for (k = 0; k < 4; k++) {
            pid_t pid = fork();
            if (pid < 0) { INFO("fork %d failed errno=%d", k, errno); fails++; break; }
            if (pid == 0) {
                int rc = child_loopback(k);
                fflush(stdout);
                _exit(rc ? 1 : 0);
            }
            pids[k] = pid;
            launched++;
        }
        for (k = 0; k < launched; k++) {
            int status = 0;
            pid_t w = waitpid(pids[k], &status, 0);
            INFO("child %d pid=%d wait=%d status=0x%x", k, (int)pids[k], (int)w, status);
            if (w < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) fails++;
        }
        if (!fails && launched == 4) REPORT_PASS("ROB-05", "4 children x 50 SEND/RECV all exit 0");
        else REPORT_FAIL("ROB-05", "child failures=%d launched=%d", fails, launched);
    }

    /* ---- ROB-06: SIGKILL child with pending WRs, device still usable ---- */
    {
        int pipefd[2] = { -1, -1 };
        pid_t pid = -1;
        int fails = 0;
        if (pipe(pipefd)) {
            REPORT_FAIL("ROB-06", "pipe failed errno=%d", errno);
            fails = 1;
        } else {
            pid = fork();
            if (pid < 0) {
                REPORT_FAIL("ROB-06", "fork failed errno=%d", errno);
                fails = 1;
            } else if (pid == 0) {
                /* child: build pair, post unsignaled sends, signal parent, sleep */
                struct ibv_device **d2 = ibv_get_device_list(NULL);
                struct ibv_device *dv = d2 ? find_dev(d2) : NULL;
                struct ibv_context *cx = dv ? ibv_open_device(dv) : NULL;
                struct ibv_pd *pd = cx ? ibv_alloc_pd(cx) : NULL;
                struct ibv_cq *cqa = cx ? ibv_create_cq(cx, 64, NULL, NULL, 0) : NULL;
                struct ibv_cq *cqb = cx ? ibv_create_cq(cx, 64, NULL, NULL, 0) : NULL;
                unsigned char *bA = aligned_alloc(4096, 4096);
                unsigned char *bB = aligned_alloc(4096, 4096);
                struct ibv_mr *ma = (pd && bA) ? ibv_reg_mr(pd, bA, 4096, IBV_ACCESS_LOCAL_WRITE) : NULL;
                struct ibv_mr *mb = (pd && bB) ? ibv_reg_mr(pd, bB, 4096, IBV_ACCESS_LOCAL_WRITE) : NULL;
                struct ibv_qp *qa = NULL, *qb = NULL;
                union ibv_gid gid;
                int j;
                memset(&gid, 0, sizeof(gid));
                if (cx) ibv_query_gid(cx, PORT_NUM, GID_INDEX, &gid);
                if (pd && cqa && cqb && ma && mb) {
                    struct ibv_qp_init_attr qi;
                    memset(&qi, 0, sizeof(qi));
                    qi.qp_type = IBV_QPT_RC; qi.send_cq = cqa; qi.recv_cq = cqa;
                    qi.cap.max_send_wr = 32; qi.cap.max_recv_wr = 32;
                    qi.cap.max_send_sge = 1; qi.cap.max_recv_sge = 1;
                    qa = ibv_create_qp(pd, &qi);
                    memset(&qi, 0, sizeof(qi));
                    qi.qp_type = IBV_QPT_RC; qi.send_cq = cqb; qi.recv_cq = cqb;
                    qi.cap.max_send_wr = 32; qi.cap.max_recv_wr = 32;
                    qi.cap.max_send_sge = 1; qi.cap.max_recv_sge = 1;
                    qb = ibv_create_qp(pd, &qi);
                }
                if (qa && qb && qp_to_rts(qa, qb->qp_num, &gid) == 0 &&
                    qp_to_rts(qb, qa->qp_num, &gid) == 0) {
                    for (j = 0; j < 16; j++) {
                        struct ibv_sge rsge, ssge;
                        struct ibv_recv_wr rwr, *br = NULL;
                        struct ibv_send_wr swr, *bs = NULL;
                        memset(&rsge, 0, sizeof(rsge));
                        rsge.addr = (uintptr_t)bB; rsge.length = 64; rsge.lkey = mb->lkey;
                        memset(&rwr, 0, sizeof(rwr));
                        rwr.wr_id = (uint64_t)j; rwr.sg_list = &rsge; rwr.num_sge = 1;
                        ibv_post_recv(qb, &rwr, &br);
                        memset(bA, (int)j, 64);
                        memset(&ssge, 0, sizeof(ssge));
                        ssge.addr = (uintptr_t)bA; ssge.length = 64; ssge.lkey = ma->lkey;
                        memset(&swr, 0, sizeof(swr));
                        swr.wr_id = (uint64_t)j; swr.opcode = IBV_WR_SEND;
                        swr.send_flags = 0; /* unsignaled */
                        swr.sg_list = &ssge; swr.num_sge = 1;
                        ibv_post_send(qa, &swr, &bs);
                    }
                }
                /* tell parent we have pending WRs, then wait to be killed */
                { ssize_t wn = write(pipefd[1], "R", 1); (void)wn; }
                for (;;) pause();
                _exit(0); /* unreachable */
            } else {
                char c = 0;
                ssize_t nr;
                struct ibv_context *ctx = NULL;
                /* wait for child readiness (with bound) */
                struct timespec t0;
                int ready = 0;
                clock_gettime(CLOCK_MONOTONIC, &t0);
                while ((long)(time(NULL)) >= 0) { /* bounded below by poll */
                    fd_set rfds;
                    struct timeval tv = { 1, 0 };
                    FD_ZERO(&rfds);
                    FD_SET(pipefd[0], &rfds);
                    nr = select(pipefd[0] + 1, &rfds, NULL, NULL, &tv);
                    if (nr > 0) { ready = (read(pipefd[0], &c, 1) == 1); break; }
                    {
                        struct timespec now;
                        clock_gettime(CLOCK_MONOTONIC, &now);
                        if ((long)(now.tv_sec - t0.tv_sec) >= 10) break;
                    }
                }
                INFO("ROB-06 child ready=%d", ready);
                sleep(1);
                kill(pid, SIGKILL);
                {
                    int status = 0;
                    waitpid(pid, &status, 0);
                    INFO("ROB-06 child reaped sigkilled=%d", WIFSIGNALED(status) ? (int)WTERMSIG(status) : -1);
                }
                close(pipefd[0]); close(pipefd[1]);
                /* fresh device use must still work */
                ctx = ibv_open_device(dev);
                if (!ctx) { INFO("ROB-06 reopen failed errno=%d", errno); fails++; }
                else {
                    struct ibv_pd *pd = ibv_alloc_pd(ctx);
                    struct ibv_cq *cqa = ctx ? ibv_create_cq(ctx, 64, NULL, NULL, 0) : NULL;
                    struct ibv_cq *cqb = ctx ? ibv_create_cq(ctx, 64, NULL, NULL, 0) : NULL;
                    unsigned char *bA = aligned_alloc(4096, 4096);
                    unsigned char *bB = aligned_alloc(4096, 4096);
                    struct ibv_mr *ma = NULL, *mb = NULL;
                    struct ibv_qp *qa = NULL, *qb = NULL;
                    union ibv_gid gid;
                    memset(&gid, 0, sizeof(gid));
                    ibv_query_gid(ctx, PORT_NUM, GID_INDEX, &gid);
                    if (pd && bA && bB) {
                        ma = ibv_reg_mr(pd, bA, 4096,
                                        IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
                        mb = ibv_reg_mr(pd, bB, 4096,
                                        IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
                    }
                    if (pd && cqa && cqb && ma && mb) {
                        struct ibv_qp_init_attr qi;
                        memset(&qi, 0, sizeof(qi));
                        qi.qp_type = IBV_QPT_RC; qi.send_cq = cqa; qi.recv_cq = cqa;
                        qi.cap.max_send_wr = 16; qi.cap.max_recv_wr = 16;
                        qi.cap.max_send_sge = 1; qi.cap.max_recv_sge = 1;
                        qa = ibv_create_qp(pd, &qi);
                        memset(&qi, 0, sizeof(qi));
                        qi.qp_type = IBV_QPT_RC; qi.send_cq = cqb; qi.recv_cq = cqb;
                        qi.cap.max_send_wr = 16; qi.cap.max_recv_wr = 16;
                        qi.cap.max_send_sge = 1; qi.cap.max_recv_sge = 1;
                        qb = ibv_create_qp(pd, &qi);
                    }
                    if (qa && qb && qp_to_rts(qa, qb->qp_num, &gid) == 0 &&
                        qp_to_rts(qb, qa->qp_num, &gid) == 0) {
                        struct ibv_sge rsge, ssge;
                        struct ibv_recv_wr rwr, *br = NULL;
                        struct ibv_send_wr swr, *bs = NULL;
                        struct ibv_wc swc, rwc;
                        fill_pattern(bA, 128, 0x66);
                        memset(bB, 0, 128);
                        memset(&rsge, 0, sizeof(rsge));
                        rsge.addr = (uintptr_t)bB; rsge.length = 128; rsge.lkey = mb->lkey;
                        memset(&rwr, 0, sizeof(rwr));
                        rwr.wr_id = 1; rwr.sg_list = &rsge; rwr.num_sge = 1;
                        memset(&ssge, 0, sizeof(ssge));
                        ssge.addr = (uintptr_t)bA; ssge.length = 128; ssge.lkey = ma->lkey;
                        memset(&swr, 0, sizeof(swr));
                        swr.wr_id = 2; swr.opcode = IBV_WR_SEND;
                        swr.send_flags = IBV_SEND_SIGNALED; swr.sg_list = &ssge; swr.num_sge = 1;
                        if (ibv_post_recv(qb, &rwr, &br) ||
                            ibv_post_send(qa, &swr, &bs) ||
                            poll_one(cqa, &swc, CQ_TIMEOUT_S) ||
                            poll_one(cqb, &rwc, CQ_TIMEOUT_S) ||
                            swc.status != IBV_WC_SUCCESS || rwc.status != IBV_WC_SUCCESS ||
                            memcmp(bA, bB, 128)) {
                            INFO("ROB-06 post-kill SEND/RECV failed");
                            fails++;
                        } else {
                            INFO("ROB-06 post-kill SEND/RECV ok");
                        }
                    } else {
                        INFO("ROB-06 fresh pair setup failed");
                        fails++;
                    }
                    if (qa) ibv_destroy_qp(qa);
                    if (qb) ibv_destroy_qp(qb);
                    if (ma) ibv_dereg_mr(ma);
                    if (mb) ibv_dereg_mr(mb);
                    free(bA); free(bB);
                    if (cqa) ibv_destroy_cq(cqa);
                    if (cqb) ibv_destroy_cq(cqb);
                    if (pd) ibv_dealloc_pd(pd);
                    ibv_close_device(ctx);
                }
            }
        }
        if (!fails) REPORT_PASS("ROB-06", "SIGKILL with pending WRs; fresh SEND/RECV works");
        else REPORT_FAIL("ROB-06", "device unusable after SIGKILL (see INFO)");
    }

    /* ---- ROB-08: 4096 signaled 16B sends, batch drain ---- */
    {
        struct ibv_context *ctx = ibv_open_device(dev);
        struct ibv_pd *pd = NULL;
        struct ibv_cq *cqa = NULL, *cqb = NULL;
        struct ibv_qp *qa = NULL, *qb = NULL;
        struct ibv_mr *ma = NULL, *mb = NULL;
        unsigned char *bA = NULL, *bB = NULL;
        union ibv_gid gid;
        int fails = 0, total_posted = 0, total_cqe = 0;
        struct timespec t0, t1;
        memset(&gid, 0, sizeof(gid));
        if (ctx) {
            ibv_query_gid(ctx, PORT_NUM, GID_INDEX, &gid);
            pd = ibv_alloc_pd(ctx);
            cqa = ibv_create_cq(ctx, 1024, NULL, NULL, 0);
            cqb = ibv_create_cq(ctx, 1024, NULL, NULL, 0);
            bA = aligned_alloc(4096, 4096);
            bB = aligned_alloc(4096, 4096 * 128);
        }
        if (pd && bA && bB && cqa && cqb) {
            ma = ibv_reg_mr(pd, bA, 4096, IBV_ACCESS_LOCAL_WRITE);
            mb = ibv_reg_mr(pd, bB, 4096 * 128, IBV_ACCESS_LOCAL_WRITE);
        }
        if (pd && cqa && cqb && ma && mb) {
            struct ibv_qp_init_attr qi;
            memset(&qi, 0, sizeof(qi));
            qi.qp_type = IBV_QPT_RC; qi.send_cq = cqa; qi.recv_cq = cqa;
            qi.cap.max_send_wr = 512; qi.cap.max_recv_wr = 512;
            qi.cap.max_send_sge = 1; qi.cap.max_recv_sge = 1;
            qa = ibv_create_qp(pd, &qi);
            memset(&qi, 0, sizeof(qi));
            qi.qp_type = IBV_QPT_RC; qi.send_cq = cqb; qi.recv_cq = cqb;
            qi.cap.max_send_wr = 512; qi.cap.max_recv_wr = 512;
            qi.cap.max_send_sge = 1; qi.cap.max_recv_sge = 1;
            qb = ibv_create_qp(pd, &qi);
        }
        if (!qa || !qb || qp_to_rts(qa, qb->qp_num, &gid) || qp_to_rts(qb, qa->qp_num, &gid)) {
            REPORT_FAIL("ROB-08", "setup failed");
            fails = 1;
        } else {
            int batch;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            for (batch = 0; batch < 32 && !fails; batch++) {
                int j;
                for (j = 0; j < 128; j++) {
                    struct ibv_sge rsge;
                    struct ibv_recv_wr rwr, *br = NULL;
                    memset(&rsge, 0, sizeof(rsge));
                    rsge.addr = (uintptr_t)(bB + 4096 * (size_t)j);
                    rsge.length = 16; rsge.lkey = mb->lkey;
                    memset(&rwr, 0, sizeof(rwr));
                    rwr.wr_id = (uint64_t)(batch * 128 + j);
                    rwr.sg_list = &rsge; rwr.num_sge = 1;
                    if (ibv_post_recv(qb, &rwr, &br)) { INFO("batch %d recv %d post failed", batch, j); fails++; break; }
                }
                for (j = 0; j < 128 && !fails; j++) {
                    struct ibv_sge ssge;
                    struct ibv_send_wr swr, *bs = NULL;
                    fill_pattern(bA, 16, (unsigned char)(batch * 128 + j));
                    memset(&ssge, 0, sizeof(ssge));
                    ssge.addr = (uintptr_t)bA; ssge.length = 16; ssge.lkey = ma->lkey;
                    memset(&swr, 0, sizeof(swr));
                    swr.wr_id = (uint64_t)(batch * 128 + j);
                    swr.opcode = IBV_WR_SEND;
                    swr.send_flags = IBV_SEND_SIGNALED;
                    swr.sg_list = &ssge; swr.num_sge = 1;
                    if (ibv_post_send(qa, &swr, &bs)) { INFO("batch %d send %d post failed", batch, j); fails++; break; }
                    total_posted++;
                }
                if (!fails) {
                    struct ibv_wc wcs[128];
                    int got_s = 0, got_r = 0, guard = 0;
                    while (got_s < 128 && guard++ < 20000) {
                        int n = ibv_poll_cq(cqa, 128 - got_s, wcs + got_s);
                        if (n < 0) { fails++; break; }
                        got_s += n;
                        if (got_s < 128) usleep(500);
                    }
                    guard = 0;
                    while (got_r < 128 && guard++ < 20000) {
                        int n = ibv_poll_cq(cqb, 128 - got_r, wcs + got_r);
                        if (n < 0) { fails++; break; }
                        got_r += n;
                        if (got_r < 128) usleep(500);
                    }
                    if (got_s != 128 || got_r != 128) { INFO("batch %d got s=%d r=%d", batch, got_s, got_r); fails++; }
                    else {
                        int j2;
                        for (j2 = 0; j2 < 128; j2++) {
                            if (wcs[j2].status != IBV_WC_SUCCESS ||
                                wcs[j2].wr_id != (uint64_t)(batch * 128 + j2)) {
                                INFO("batch %d order/status break at %d", batch, j2);
                                fails++;
                                break;
                            }
                        }
                        total_cqe += got_s;
                    }
                }
            }
            clock_gettime(CLOCK_MONOTONIC, &t1);
            {
                double secs = (double)(t1.tv_sec - t0.tv_sec) +
                              (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
                INFO("ROB-08 posted=%d cqe=%d in %.2fs (%.1f completions/s)",
                     total_posted, total_cqe, secs, secs > 0 ? (double)total_cqe / secs : 0.0);
                if (!fails && total_posted == 4096 && total_cqe == 4096)
                    REPORT_PASS("ROB-08", "4096 CQEs drained in order (%.1f completions/s)",
                                secs > 0 ? (double)total_cqe / secs : 0.0);
                else
                    REPORT_FAIL("ROB-08", "posted=%d cqe=%d fails=%d", total_posted, total_cqe, fails);
            }
        }
        if (qa) ibv_destroy_qp(qa);
        if (qb) ibv_destroy_qp(qb);
        if (ma) ibv_dereg_mr(ma);
        if (mb) ibv_dereg_mr(mb);
        free(bA); free(bB);
        if (cqa) ibv_destroy_cq(cqa);
        if (cqb) ibv_destroy_cq(cqb);
        if (pd) ibv_dealloc_pd(pd);
        if (ctx) ibv_close_device(ctx);
    }

    printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
    ibv_free_device_list(devs);
    return (g_passed + g_skipped == g_total && g_total > 0) ? 0 : 1;
}
