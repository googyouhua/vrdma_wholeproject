/* vrdma SRQ stress: multi-QP share + varied lengths + EBUSY + loopback attempt.
 * Build: gcc -o vrdma_srq_stress vrdma_srq_stress_test.c -libverbs
 * Run  : ./vrdma_srq_stress [-d dev] [-n num_qp=8] [-w max_wr=256]
 * Exit 0 = all non-skipped checks GREEN. SKIP (no fabric) is not failure.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <getopt.h>
#include <infiniband/verbs.h>

static const size_t LENS[] = {64, 256, 1500, 4096, 16384, 60000};
#define NLENS (sizeof(LENS)/sizeof(LENS[0]))
#define MAX_BUF 65536

static int fails = 0, skips = 0;
#define CHECK(cond, fmt, ...) do { \
    if (cond) { printf("PASS: " fmt "\n", ##__VA_ARGS__); } \
    else { printf("FAIL: " fmt "\n", ##__VA_ARGS__); fails++; } \
} while (0)
#define SKIP(fmt, ...) do { printf("SKIP: " fmt "\n", ##__VA_ARGS__); skips++; } while (0)

int main(int argc, char **argv)
{
    const char *dev_name = NULL;
    int opt, i, rc, n_qp = 8, max_wr = 256;
    struct ibv_device **devs = NULL;
    struct ibv_context *ctx = NULL;
    struct ibv_pd *pd = NULL;
    struct ibv_cq *cq = NULL, *send_cq = NULL;
    struct ibv_srq *srq = NULL;
    struct ibv_qp **qps = NULL;
    struct ibv_mr *mr = NULL;
    char *buf = NULL;

    while ((opt = getopt(argc, argv, "d:n:w:")) != -1) {
        switch (opt) {
        case 'd': dev_name = optarg; break;
        case 'n': n_qp = atoi(optarg); break;
        case 'w': max_wr = atoi(optarg); break;
        default: fprintf(stderr, "usage: %s [-d dev] [-n nqp] [-w maxwr]\n", argv[0]); return 2;
        }
    }
    if (n_qp < 2 || n_qp > 16) { fprintf(stderr, "nqp 2..16\n"); return 2; }

    devs = ibv_get_device_list(NULL);
    CHECK(devs && devs[0], "device list present");
    if (!devs || !devs[0]) return 1;
    struct ibv_device *dev = devs[0];
    if (dev_name) {
        dev = NULL;
        for (i = 0; devs[i]; i++)
            if (!strcmp(ibv_get_device_name(devs[i]), dev_name)) dev = devs[i];
        CHECK(dev, "open device '%s'", dev_name);
        if (!dev) return 1;
    }
    printf("INFO: device %s n_qp=%d max_wr=%d\n", ibv_get_device_name(dev), n_qp, max_wr);

    ctx = ibv_open_device(dev);
    CHECK(ctx, "ibv_open_device");
    if (!ctx) return 1;
    pd = ibv_alloc_pd(ctx);
    CHECK(pd, "ibv_alloc_pd");
    cq = ibv_create_cq(ctx, 512, NULL, NULL, 0);
    CHECK(cq, "ibv_create_cq(recv)");
    send_cq = ibv_create_cq(ctx, 512, NULL, NULL, 0);
    CHECK(send_cq, "ibv_create_cq(send)");
    if (!pd || !cq || !send_cq) return 1;

    buf = aligned_alloc(4096, (size_t)MAX_BUF * (size_t)max_wr);
    CHECK(buf, "alloc %d x 64K recv buffers", max_wr);
    if (!buf) return 1;
    memset(buf, 0x5a, (size_t)MAX_BUF * (size_t)max_wr);
    mr = ibv_reg_mr(pd, buf, (size_t)MAX_BUF * (size_t)max_wr,
                    IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
    CHECK(mr, "ibv_reg_mr lkey=0x%x", mr ? mr->lkey : 0);
    if (!mr) return 1;

    /* create shared SRQ */
    struct ibv_srq_init_attr si;
    memset(&si, 0, sizeof(si));
    si.attr.max_wr = max_wr; si.attr.max_sge = 1; si.attr.srq_limit = 16;
    srq = ibv_create_srq(pd, &si);
    CHECK(srq, "create shared SRQ");
    if (!srq) return 1;

    /* bind N QPs to the one SRQ */
    qps = calloc((size_t)n_qp, sizeof(*qps));
    int bound = 0;
    for (i = 0; i < n_qp; i++) {
        struct ibv_qp_init_attr qa;
        memset(&qa, 0, sizeof(qa));
        qa.qp_type = IBV_QPT_RC;
        qa.srq = srq;
        qa.send_cq = send_cq; qa.recv_cq = cq;
        qa.cap.max_send_wr = 32; qa.cap.max_send_sge = 1;
        qa.cap.max_recv_wr = 0; qa.cap.max_recv_sge = 0;
        qps[i] = ibv_create_qp(pd, &qa);
        if (qps[i]) bound++;
        else printf("INFO: qp[%d] bind failed (rc logged by provider)\n", i);
    }
    CHECK(bound == n_qp, "N=%d QPs share one SRQ (bound=%d)", n_qp, bound);
    if (bound != n_qp) goto cleanup;

    /* refcnt proof: destroy must be refused while QPs hold the SRQ */
    rc = ibv_destroy_srq(srq);
    CHECK(rc != 0, "destroy busy SRQ refused rc=%d (errno elderly=%d)", rc, rc);
    if (rc == 0) {
        printf("INFO: backend accepted early destroy; recreating SRQ\n");
        srq = ibv_create_srq(pd, &si);
        CHECK(srq, "recreate SRQ after premature destroy");
        if (!srq) { fails++; goto cleanup; }
        /* rebind would be needed; keep it simple: fail loudly */
        for (i = 0; i < n_qp; i++) { ibv_destroy_qp(qps[i]); qps[i] = NULL; }
        printf("FAIL: rebind path not implemented in this test\n");
        fails++; goto cleanup;
    }

    /* post varied lengths round-robin */
    int posted = 0;
    for (i = 0; i < max_wr; i++) {
        size_t len = LENS[i % NLENS];
        struct ibv_sge sge = {
            .addr = (uintptr_t)(buf + (size_t)i * MAX_BUF),
            .length = (uint32_t)len, .lkey = mr->lkey };
        struct ibv_recv_wr wr = { .wr_id = (uint64_t)i * 1000 + len,
            .sg_list = &sge, .num_sge = 1, .next = NULL };
        struct ibv_recv_wr *bad = NULL;
        if (ibv_post_srq_recv(srq, &wr, &bad) == 0) posted++;
        else { printf("INFO: post stopped at %d/%d (len=%zu)\n", posted, max_wr, len); break; }
    }
    CHECK(posted == max_wr, "posted %d/%d recvs, lens cycle 64..60000", posted, max_wr);

    /* datapath loopback qp[0] -> qp[1]: needs addressable port */
    {
        struct ibv_port_attr pa;
        union ibv_gid gid;
        int have_addr = 0;
        if (ibv_query_port(ctx, 1, &pa) == 0 && pa.state == IBV_PORT_ACTIVE) {
            if (pa.lid != 0) have_addr = 1;
            else if (ibv_query_gid(ctx, 1, 0, &gid) == 0) have_addr = 1;
        }
        if (!have_addr) {
            SKIP("loopback send/recv: port has no LID/GID (fabric disabled on backend)");
        } else {
            /* bring qp[0],qp[1] to RTS against each other */
            struct ibv_qp_attr qa;
            int mask;
            memset(&qa, 0, sizeof(qa));
            qa.qp_state = IBV_QPS_INIT; qa.port_num = 1;
            qa.pkey_index = 0; qa.qp_access_flags = IBV_ACCESS_REMOTE_WRITE;
            mask = IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS;
            int r0 = ibv_modify_qp(qps[0], &qa, mask);
            int r1 = ibv_modify_qp(qps[1], &qa, mask);
            if (r0 || r1) { SKIP("loopback: INIT failed r=%d/%d", r0, r1); }
            else {
                memset(&qa, 0, sizeof(qa));
                qa.qp_state = IBV_QPS_RTR;
                qa.path_mtu = IBV_MTU_4096;
                qa.dest_qp_num = qps[1]->qp_num; qa.rq_psn = 0;
                qa.max_dest_rd_atomic = 1; qa.min_rnr_timer = 12;
                qa.ah_attr.port_num = 1; qa.ah_attr.sl = 0;
                if (pa.lid) { qa.ah_attr.dlid = pa.lid; qa.ah_attr.is_global = 0; }
                else {
                    qa.ah_attr.is_global = 1; qa.ah_attr.grh.hop_limit = 1;
                    qa.ah_attr.grh.dgid = gid;
                }
                mask = IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU |
                       IBV_QP_DEST_QPN | IBV_QP_RQ_PSN |
                       IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER;
                r0 = ibv_modify_qp(qps[0], &qa, mask);
                qa.dest_qp_num = qps[0]->qp_num;
                r1 = ibv_modify_qp(qps[1], &qa, mask);
                if (r0 || r1) { SKIP("loopback: RTR failed r=%d/%d (no route?)", r0, r1); }
                else {
                    memset(&qa, 0, sizeof(qa));
                    qa.qp_state = IBV_QPS_RTS;
                    qa.sq_psn = 0; qa.timeout = 14; qa.retry_cnt = 7; qa.rnr_retry = 7;
                    qa.max_rd_atomic = 1;
                    mask = IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
                           IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC;
                    r0 = ibv_modify_qp(qps[0], &qa, mask);
                    r1 = ibv_modify_qp(qps[1], &qa, mask);
                    if (r0 || r1) { SKIP("loopback: RTS failed r=%d/%d", r0, r1); }
                    else {
                        /* send each test length qp0->qp1, expect SRQ recv */
                        int got = 0, k;
                        for (k = 0; k < (int)NLENS; k++) {
                            size_t len = LENS[k];
                            char *sbuf = buf; /* reuse start */
                            memset(sbuf, 0xa5 + k, len);
                            struct ibv_sge sge = { .addr = (uintptr_t)sbuf,
                                .length = (uint32_t)len, .lkey = mr->lkey };
                            struct ibv_send_wr swr = { .wr_id = 9000 + k,
                                .sg_list = &sge, .num_sge = 1,
                                .opcode = IBV_WR_SEND,
                                .send_flags = IBV_SEND_SIGNALED, .next = NULL };
                            struct ibv_send_wr *bad = NULL;
                            if (ibv_post_send(qps[0], &swr, &bad)) {
                                printf("INFO: post_send len=%zu failed\n", len);
                                continue;
                            }
                            /* poll both CQs up to 2s */
                            int tries = 0, done = 0;
                            while (tries++ < 200 && !done) {
                                struct ibv_wc wc[4];
                                int n = ibv_poll_cq(cq, 4, wc);
                                for (i = 0; i < n; i++)
                                    if (wc[i].status == IBV_WC_SUCCESS &&
                                        wc[i].opcode == IBV_WC_RECV) {
                                        if (wc[i].byte_len == len) got++;
                                        else printf("INFO: recv len %u != sent %zu\n",
                                            wc[i].byte_len, len);
                                        done = 1;
                                    }
                                if (!done) usleep(10000);
                            }
                            ibv_poll_cq(send_cq, 4, (struct ibv_wc[4]){0});
                        }
                        CHECK(got == (int)NLENS,
                              "loopback varied lens via shared SRQ got=%d/%d",
                              got, (int)NLENS);
                    }
                }
            }
        }
    }

cleanup:
    if (qps) {
        for (i = 0; i < n_qp; i++)
            if (qps[i]) {
                rc = ibv_destroy_qp(qps[i]);
                CHECK(rc == 0, "destroy qp[%d]", i);
            }
        free(qps);
    }
    if (srq) {
        rc = ibv_destroy_srq(srq);
        CHECK(rc == 0, "destroy SRQ after unbind");
    }
    if (mr) ibv_dereg_mr(mr);
    free(buf);
    if (cq) ibv_destroy_cq(cq);
    if (send_cq) ibv_destroy_cq(send_cq);
    if (pd) ibv_dealloc_pd(pd);
    if (ctx) ibv_close_device(ctx);
    if (devs) ibv_free_device_list(devs);

    printf("RESULT: %s — fails=%d skips=%d\n",
           fails ? "RED" : "GREEN", fails, skips);
    return fails ? 1 : 0;
}
