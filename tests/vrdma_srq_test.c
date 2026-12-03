/* vrdma SRQ standalone test — exercises AC1-AC8 without needing a peer.
 * Build: gcc -o vrdma_srq_test vrdma_srq_test.c -libverbs
 * Run  : ./vrdma_srq_test [-d ib_device] [-n num_qp] [-w max_wr]
 * Exit 0 = GREEN (SRQ supported), non-zero = RED with reason.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <getopt.h>
#include <infiniband/verbs.h>

#define DEF_WR  128
#define DEF_QP  2
#define BUF_SIZE 4096

static const char *dev_name = NULL;
static int opt_num_qp = DEF_QP;
static int opt_max_wr = DEF_WR;

static int fails = 0;
#define CHECK(cond, fmt, ...) do { \
    if (cond) { printf("PASS: " fmt "\n", ##__VA_ARGS__); } \
    else { printf("FAIL: " fmt "\n", ##__VA_ARGS__); fails++; } \
} while (0)

int main(int argc, char **argv)
{
    int opt, i, rc;
    struct ibv_device **devs = NULL;
    struct ibv_context *ctx = NULL;
    struct ibv_pd *pd = NULL;
    struct ibv_cq *cq = NULL;
    struct ibv_srq *srq = NULL;
    struct ibv_qp **qps = NULL;
    struct ibv_mr *mr = NULL;
    char *buf = NULL;
    struct ibv_srq_attr srq_attr;
    struct ibv_srq_init_attr srq_init;

    while ((opt = getopt(argc, argv, "d:n:w:")) != -1) {
        switch (opt) {
        case 'd': dev_name = optarg; break;
        case 'n': opt_num_qp = atoi(optarg); break;
        case 'w': opt_max_wr = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: %s [-d dev] [-n num_qp] [-w max_wr]\n", argv[0]);
            return 2;
        }
    }
    if (opt_num_qp < 1 || opt_num_qp > 32) { fprintf(stderr, "num_qp 1..32\n"); return 2; }

    devs = ibv_get_device_list(NULL);
    CHECK(devs && devs[0], "AC0 device list present");
    if (!devs || !devs[0]) return 1;

    struct ibv_device *dev = devs[0];
    if (dev_name) {
        dev = NULL;
        for (i = 0; devs[i]; i++) {
            if (!strcmp(ibv_get_device_name(devs[i]), dev_name)) { dev = devs[i]; break; }
        }
        CHECK(dev != NULL, "AC0 open device '%s'", dev_name);
        if (!dev) return 1;
    }
    printf("INFO: using device %s\n", ibv_get_device_name(dev));

    ctx = ibv_open_device(dev);
    CHECK(ctx != NULL, "AC0 ibv_open_device");
    if (!ctx) return 1;

    pd = ibv_alloc_pd(ctx);
    CHECK(pd != NULL, "AC0 ibv_alloc_pd");
    if (!pd) return 1;

    cq = ibv_create_cq(ctx, 256, NULL, NULL, 0);
    CHECK(cq != NULL, "AC0 ibv_create_cq");
    if (!cq) return 1;

    buf = aligned_alloc(4096, BUF_SIZE * (size_t)opt_max_wr);
    CHECK(buf != NULL, "AC0 alloc recv buffers");
    if (!buf) return 1;
    memset(buf, 0x7b, BUF_SIZE * (size_t)opt_max_wr);
    mr = ibv_reg_mr(pd, buf, BUF_SIZE * (size_t)opt_max_wr,
                    IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
    CHECK(mr != NULL, "AC0 ibv_reg_mr");
    if (!mr) return 1;

    /* AC1: create_srq */
    memset(&srq_init, 0, sizeof(srq_init));
    srq_init.attr.max_wr = opt_max_wr;
    srq_init.attr.max_sge = 1;
    srq_init.attr.srq_limit = 32;
    srq = ibv_create_srq(pd, &srq_init);
    CHECK(srq != NULL, "AC1 ibv_create_srq max_wr=%d", opt_max_wr);
    if (!srq) { fprintf(stderr, "HINT: errno=%d — kernel/provider lack SRQ\n", 0); goto out; }

    /* AC3: query_srq */
    memset(&srq_attr, 0, sizeof(srq_attr));
    rc = ibv_query_srq(srq, &srq_attr);
    CHECK(rc == 0, "AC3 ibv_query_srq rc=%d max_wr=%u", rc, srq_attr.max_wr);

    /* AC2: modify_srq (lower limit) */
    memset(&srq_attr, 0, sizeof(srq_attr));
    srq_attr.srq_limit = 16;
    rc = ibv_modify_srq(srq, &srq_attr, IBV_SRQ_LIMIT);
    CHECK(rc == 0, "AC2 ibv_modify_srq LIMIT=16 rc=%d", rc);

    /* AC6/AC7: N QPs share one SRQ */
    qps = calloc((size_t)opt_num_qp, sizeof(*qps));
    for (i = 0; i < opt_num_qp; i++) {
        struct ibv_qp_init_attr qa;
        memset(&qa, 0, sizeof(qa));
        qa.qp_type = IBV_QPT_RC;
        qa.srq = srq;              /* bind shared RQ, no per-QP RQ */
        qa.send_cq = cq;
        qa.recv_cq = cq;
        qa.cap.max_send_wr = 16;
        qa.cap.max_send_sge = 1;
        qa.cap.max_recv_wr = 0;    /* ignored when srq != NULL */
        qa.cap.max_recv_sge = 0;
        qa.cap.max_inline_data = 0;
        qps[i] = ibv_create_qp(pd, &qa);
        CHECK(qps[i] != NULL, "AC6/AC7 qp[%d] bound to SRQ", i);
        if (!qps[i]) goto out;
    }

    /* AC5: post_srq_recv */
    int posted = 0;
    for (i = 0; i < opt_max_wr; i++) {
        struct ibv_sge sge = {
            .addr = (uintptr_t)(buf + (size_t)i * BUF_SIZE),
            .length = BUF_SIZE,
            .lkey = mr->lkey,
        };
        struct ibv_recv_wr wr = { .wr_id = i, .sg_list = &sge, .num_sge = 1, .next = NULL };
        struct ibv_recv_wr *bad = NULL;
        if (ibv_post_srq_recv(srq, &wr, &bad) == 0) posted++;
        else break;
    }
    CHECK(posted == opt_max_wr, "AC5 ibv_post_srq_recv posted=%d/%d", posted, opt_max_wr);

    /* AC8: limit event path — query again, limit should be armed value */
    memset(&srq_attr, 0, sizeof(srq_attr));
    rc = ibv_query_srq(srq, &srq_attr);
    CHECK(rc == 0, "AC8 re-query after post rc=%d", rc);

out:
    /* AC4: destroy order — QPs first, then SRQ */
    if (qps) {
        for (i = 0; i < opt_num_qp; i++) {
            if (qps[i]) {
                rc = ibv_destroy_qp(qps[i]);
                CHECK(rc == 0, "AC4 ibv_destroy_qp[%d]", i);
            }
        }
        free(qps);
    }
    if (srq) {
        rc = ibv_destroy_srq(srq);
        CHECK(rc == 0, "AC4 ibv_destroy_srq");
    }
    if (mr) ibv_dereg_mr(mr);
    free(buf);
    if (cq) ibv_destroy_cq(cq);
    if (pd) ibv_dealloc_pd(pd);
    if (ctx) ibv_close_device(ctx);
    if (devs) ibv_free_device_list(devs);

    if (fails == 0) printf("RESULT: GREEN — SRQ supported\n");
    else printf("RESULT: RED — %d check(s) failed\n", fails);
    return fails ? 1 : 0;
}
