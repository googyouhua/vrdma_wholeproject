/* vrdma_control_plane_test.c — verbs control-plane coverage for vrdma0.
 * Build: gcc -O2 -Wall -Wextra -o vrdma_control_plane_test vrdma_control_plane_test.c -libverbs
 * Run  : ./vrdma_control_plane_test [-d vrdma0]
 * Covers CTL-01..CTL-10, CTL-15. One PASS/FAIL/SKIP line per ID, plus INFO detail.
 * Final line: RESULT: <passed>/<total> PASS (<skipped> skipped); exit 0 iff no FAIL.
 * Loopback addressing (CTL-07/08/10): GRH is_global=1 with own GID, port 1,
 * path MTU 1024 (safe for all firmwares). All-zero GID is accepted. */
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

static const char *opt_dev = DEFAULT_DEV;
static int g_total = 0, g_passed = 0, g_skipped = 0;

#define REPORT_PASS(id, fmt, ...) do { \
    g_total++; g_passed++; printf("PASS: %s " fmt "\n", id, ##__VA_ARGS__); } while (0)
#define REPORT_FAIL(id, fmt, ...) do { \
    g_total++; printf("FAIL: %s " fmt "\n", id, ##__VA_ARGS__); } while (0)
#define REPORT_SKIP(id, fmt, ...) do { \
    g_total++; g_skipped++; printf("SKIP: %s " fmt "\n", id, ##__VA_ARGS__); } while (0)
#define INFO(fmt, ...) printf("INFO: " fmt "\n", ##__VA_ARGS__)

static void drain_cq(struct ibv_cq *cq)
{
    struct ibv_wc wc;
    int n, guard = 0;
    do {
        n = ibv_poll_cq(cq, 1, &wc);
        guard++;
    } while (n > 0 && guard < 4096);
}

/* Bring an RC QP to RTS against peer_qpn using GRH loopback addressing. */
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

static int qp_query_state(struct ibv_qp *qp, enum ibv_qp_state *state)
{
    struct ibv_qp_attr attr;
    struct ibv_qp_init_attr init;
    memset(&attr, 0, sizeof(attr));
    memset(&init, 0, sizeof(init));
    if (ibv_query_qp(qp, &attr, IBV_QP_STATE, &init))
        return -1;
    *state = attr.qp_state;
    return 0;
}

int main(int argc, char **argv)
{
    int opt, i, rc;
    struct ibv_device **devs = NULL;
    struct ibv_device *dev = NULL;
    struct ibv_context *ctx = NULL;
    struct ibv_device_attr dattr;
    struct ibv_port_attr pattr;
    union ibv_gid gid;
    uint16_t pkey;

    while ((opt = getopt(argc, argv, "d:")) != -1) {
        if (opt == 'd') opt_dev = optarg;
        else { fprintf(stderr, "usage: %s [-d ib_device]\n", argv[0]); return 2; }
    }

    devs = ibv_get_device_list(NULL);
    if (!devs || !devs[0]) {
        printf("FAIL: CTL-01 no IB devices found\n");
        g_total++;
        if (devs) ibv_free_device_list(devs);
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        return 1;
    }
    for (i = 0; devs[i]; i++)
        if (!strcmp(ibv_get_device_name(devs[i]), opt_dev)) { dev = devs[i]; break; }
    if (!dev) {
        printf("FAIL: CTL-01 device '%s' not present\n", opt_dev);
        g_total++;
        INFO("available devices:");
        for (i = 0; devs[i]; i++) INFO("  %s", ibv_get_device_name(devs[i]));
        ibv_free_device_list(devs);
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        return 1;
    }
    INFO("using device %s", ibv_get_device_name(dev));
    ctx = ibv_open_device(dev);
    if (!ctx) {
        printf("FAIL: CTL-01 ibv_open_device errno=%d %s\n", errno, strerror(errno));
        g_total++;
        ibv_free_device_list(devs);
        printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
        return 1;
    }

    /* ---- CTL-01: query_device caps sane ---- */
    memset(&dattr, 0, sizeof(dattr));
    rc = ibv_query_device(ctx, &dattr);
    if (rc) {
        REPORT_FAIL("CTL-01", "ibv_query_device rc=%d errno=%d %s", rc, errno, strerror(errno));
    } else {
        INFO("caps: max_qp=%d max_cq=%d max_pd=%d max_mr=%d max_srq=%d max_qp_wr=%d "
             "max_sge=%d max_cqe=%d max_mr_size=%llu max_qp_rd_atom=%d max_qp_init_rd_atom=%d",
             dattr.max_qp, dattr.max_cq, dattr.max_pd, dattr.max_mr, dattr.max_srq,
             dattr.max_qp_wr, dattr.max_sge, dattr.max_cqe,
             (unsigned long long)dattr.max_mr_size,
             dattr.max_qp_rd_atom, dattr.max_qp_init_rd_atom);
        INFO("fw_ver=%s node_guid=%016llx phys_ports=%u",
             dattr.fw_ver, (unsigned long long)dattr.node_guid, dattr.phys_port_cnt);
        if (dattr.max_qp > 0 && dattr.max_cq > 0 && dattr.max_pd > 0 &&
            dattr.max_mr > 0 && dattr.max_qp_wr > 0 && dattr.max_sge > 0 &&
            dattr.max_cqe > 0 && dattr.max_srq > 0)
            REPORT_PASS("CTL-01", "query_device caps sane (qp=%d cq=%d pd=%d mr=%d srq=%d wr=%d sge=%d cqe=%d)",
                        dattr.max_qp, dattr.max_cq, dattr.max_pd, dattr.max_mr,
                        dattr.max_srq, dattr.max_qp_wr, dattr.max_sge, dattr.max_cqe);
        else
            REPORT_FAIL("CTL-01", "query_device caps unreasonable (see INFO above)");
    }

    /* ---- CTL-02: query_port ---- */
    memset(&pattr, 0, sizeof(pattr));
    rc = ibv_query_port(ctx, PORT_NUM, &pattr);
    if (rc) {
        REPORT_FAIL("CTL-02", "ibv_query_port rc=%d errno=%d", rc, errno);
    } else {
        INFO("port %d state=%d lid=%u active_mtu=%d gid_tbl_len=%d sm_lid=%u speed=%u",
             PORT_NUM, pattr.state, pattr.lid, pattr.active_mtu,
             pattr.gid_tbl_len, pattr.sm_lid, (unsigned)pattr.active_speed);
        if (pattr.state == IBV_PORT_ACTIVE && pattr.active_mtu >= IBV_MTU_1024 &&
            pattr.gid_tbl_len > 0)
            REPORT_PASS("CTL-02", "port ACTIVE mtu=%d lid=%u gid_tbl_len=%d",
                        pattr.active_mtu, pattr.lid, pattr.gid_tbl_len);
        else
            REPORT_FAIL("CTL-02", "port state=%d mtu=%d gid_tbl_len=%d (want ACTIVE/>=1024/>0)",
                        pattr.state, pattr.active_mtu, pattr.gid_tbl_len);
    }

    /* ---- CTL-03: query_gid / query_pkey ---- */
    memset(&gid, 0, sizeof(gid));
    rc = ibv_query_gid(ctx, PORT_NUM, GID_INDEX, &gid);
    if (rc) {
        REPORT_FAIL("CTL-03", "ibv_query_gid rc=%d errno=%d", rc, errno);
    } else {
        INFO("gid[%d] %02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x",
             GID_INDEX,
             gid.raw[0], gid.raw[1], gid.raw[2], gid.raw[3], gid.raw[4], gid.raw[5],
             gid.raw[6], gid.raw[7], gid.raw[8], gid.raw[9], gid.raw[10], gid.raw[11],
             gid.raw[12], gid.raw[13], gid.raw[14], gid.raw[15]);
        rc = ibv_query_pkey(ctx, PORT_NUM, 0, &pkey);
        if (rc)
            REPORT_FAIL("CTL-03", "ibv_query_pkey rc=%d errno=%d", rc, errno);
        else {
            INFO("pkey[0]=0x%04x", pkey);
            REPORT_PASS("CTL-03", "query_gid+query_pkey ok pkey=0x%04x", pkey);
        }
    }

    /* ---- CTL-04: 8 PDs ---- */
    {
        struct ibv_pd *pds[8];
        int ok = 1, k;
        for (k = 0; k < 8; k++) {
            pds[k] = ibv_alloc_pd(ctx);
            if (!pds[k]) { ok = 0; INFO("pd %d alloc failed errno=%d", k, errno); break; }
        }
        for (k = 0; k < 8; k++)
            if (pds[k]) ibv_dealloc_pd(pds[k]);
        if (ok) REPORT_PASS("CTL-04", "8 PDs create/destroy ok");
        else REPORT_FAIL("CTL-04", "PD alloc failed (see INFO)");
    }

    /* ---- CTL-05: MR register/dereg ---- */
    {
        struct ibv_pd *pd = ibv_alloc_pd(ctx);
        int fails = 0;
        if (!pd) {
            REPORT_FAIL("CTL-05", "ibv_alloc_pd errno=%d", errno);
        } else {
            static const int perms[] = {
                IBV_ACCESS_LOCAL_WRITE,
                IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE,
                IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ
            };
            static const char *pnames[] = { "LW", "LW|RW", "LW|RW|RR" };
            size_t pi;
            char *buf4k = aligned_alloc(4096, 4096);
            char *buf1m = aligned_alloc(4096, 1048576);
            char *bufua = aligned_alloc(4096, 8192);
            if (!buf4k || !buf1m || !bufua) {
                REPORT_FAIL("CTL-05", "buffer alloc failed");
                fails = 1;
            } else {
                memset(buf4k, 0, 4096);
                memset(buf1m, 0, 1048576);
                memset(bufua, 0, 8192);
                for (pi = 0; pi < sizeof(perms) / sizeof(perms[0]); pi++) {
                    struct ibv_mr *m;
                    m = ibv_reg_mr(pd, buf4k, 4096, perms[pi]);
                    if (!m || m->lkey == 0) { INFO("4K %s reg failed", pnames[pi]); fails++; }
                    else {
                        INFO("4K %s lkey=0x%x rkey=0x%x", pnames[pi], m->lkey, m->rkey);
                        if ((perms[pi] & (IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ)) &&
                            m->rkey == 0) { INFO("4K %s rkey zero with remote perms", pnames[pi]); fails++; }
                        ibv_dereg_mr(m);
                    }
                    m = ibv_reg_mr(pd, buf1m, 1048576, perms[pi]);
                    if (!m || m->lkey == 0) { INFO("1M %s reg failed", pnames[pi]); fails++; }
                    else {
                        INFO("1M %s lkey=0x%x rkey=0x%x", pnames[pi], m->lkey, m->rkey);
                        if ((perms[pi] & (IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ)) &&
                            m->rkey == 0) { INFO("1M %s rkey zero with remote perms", pnames[pi]); fails++; }
                        ibv_dereg_mr(m);
                    }
                }
                /* unaligned addresses */
                {
                    struct ibv_mr *m1 = ibv_reg_mr(pd, bufua + 1, 4000,
                        IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
                    struct ibv_mr *m3 = ibv_reg_mr(pd, bufua + 3, 4000,
                        IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
                    INFO("unaligned +1 lkey=0x%x +3 lkey=0x%x",
                         m1 ? m1->lkey : 0, m3 ? m3->lkey : 0);
                    if (!m1 || !m3 || m1->lkey == 0 || m3->lkey == 0) fails++;
                    if (m1) ibv_dereg_mr(m1);
                    if (m3) ibv_dereg_mr(m3);
                }
            }
            free(buf4k); free(buf1m); free(bufua);
            ibv_dealloc_pd(pd);
            if (!fails) REPORT_PASS("CTL-05", "MR 4K/1M/unaligned/perm-combos reg/dereg ok");
            else REPORT_FAIL("CTL-05", "MR failures=%d (see INFO)", fails);
        }
    }

    /* ---- CTL-06: CQ depths + empty poll ---- */
    {
        static const int depths[] = { 16, 256, 1024 };
        size_t di;
        int fails = 0;
        for (di = 0; di < sizeof(depths) / sizeof(depths[0]); di++) {
            struct ibv_cq *cq = ibv_create_cq(ctx, depths[di], NULL, NULL, 0);
            struct ibv_wc wc;
            int n;
            if (!cq) { INFO("CQ depth %d create failed errno=%d", depths[di], errno); fails++; continue; }
            n = ibv_poll_cq(cq, 1, &wc);
            INFO("CQ depth %d empty poll=%d (want 0)", depths[di], n);
            if (n != 0) fails++;
            ibv_destroy_cq(cq);
        }
        if (!fails) REPORT_PASS("CTL-06", "CQ 16/256/1024 create, empty poll=0, destroy ok");
        else REPORT_FAIL("CTL-06", "CQ failures=%d", fails);
    }

    /* ---- CTL-07: RC QP lifecycle ---- */
    {
        struct ibv_pd *pd = ibv_alloc_pd(ctx);
        struct ibv_cq *cq = NULL;
        struct ibv_qp *qp = NULL, *peer = NULL;
        struct ibv_qp_init_attr qinit;
        struct ibv_qp_attr attr;
        enum ibv_qp_state st;
        int fails = 0;
        if (pd) cq = ibv_create_cq(ctx, 64, NULL, NULL, 0);
        if (pd && cq) {
            memset(&qinit, 0, sizeof(qinit));
            qinit.qp_type = IBV_QPT_RC;
            qinit.send_cq = cq; qinit.recv_cq = cq;
            qinit.cap.max_send_wr = 16; qinit.cap.max_recv_wr = 16;
            qinit.cap.max_send_sge = 2; qinit.cap.max_recv_sge = 1;
            qp = ibv_create_qp(pd, &qinit);
            peer = ibv_create_qp(pd, &qinit);
        }
        if (!qp || !peer) {
            REPORT_FAIL("CTL-07", "RC QP create failed errno=%d", errno);
            fails = 1;
        } else {
            INFO("RC qp=%u peer=%u created (RESET)", qp->qp_num, peer->qp_num);
            if (qp_query_state(qp, &st) || st != IBV_QPS_RESET) { INFO("after create state=%d want RESET", st); fails++; }
            memset(&attr, 0, sizeof(attr));
            attr.qp_state = IBV_QPS_INIT; attr.pkey_index = 0; attr.port_num = PORT_NUM;
            attr.qp_access_flags = IBV_ACCESS_LOCAL_WRITE;
            if (ibv_modify_qp(qp, &attr, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS)) { INFO("INIT rc!=0"); fails++; }
            else if (qp_query_state(qp, &st) || st != IBV_QPS_INIT) { INFO("after INIT state=%d", st); fails++; }
            memset(&attr, 0, sizeof(attr));
            attr.qp_state = IBV_QPS_RTR; attr.path_mtu = IBV_MTU_1024;
            attr.dest_qp_num = peer->qp_num; attr.rq_psn = 0;
            attr.max_dest_rd_atomic = 1; attr.min_rnr_timer = 12;
            attr.ah_attr.is_global = 1; attr.ah_attr.grh.dgid = gid;
            attr.ah_attr.grh.sgid_index = GID_INDEX; attr.ah_attr.grh.hop_limit = 1;
            attr.ah_attr.port_num = PORT_NUM;
            if (ibv_modify_qp(qp, &attr, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU |
                              IBV_QP_DEST_QPN | IBV_QP_RQ_PSN |
                              IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER)) { INFO("RTR rc!=0"); fails++; }
            else if (qp_query_state(qp, &st) || st != IBV_QPS_RTR) { INFO("after RTR state=%d", st); fails++; }
            memset(&attr, 0, sizeof(attr));
            attr.qp_state = IBV_QPS_RTS; attr.timeout = 14; attr.retry_cnt = 7;
            attr.rnr_retry = 7; attr.sq_psn = 0; attr.max_rd_atomic = 1;
            if (ibv_modify_qp(qp, &attr, IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
                              IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC)) { INFO("RTS rc!=0"); fails++; }
            else if (qp_query_state(qp, &st) || st != IBV_QPS_RTS) { INFO("after RTS state=%d", st); fails++; }
            memset(&attr, 0, sizeof(attr));
            attr.qp_state = IBV_QPS_RESET;
            if (ibv_modify_qp(qp, &attr, IBV_QP_STATE)) { INFO("RESET rc!=0"); fails++; }
            else if (qp_query_state(qp, &st) || st != IBV_QPS_RESET) { INFO("after RESET state=%d", st); fails++; }
            drain_cq(cq);
            ibv_destroy_qp(qp); ibv_destroy_qp(peer);
        }
        if (cq) ibv_destroy_cq(cq);
        if (pd) ibv_dealloc_pd(pd);
        if (!fails) REPORT_PASS("CTL-07", "RC QP create->INIT->RTR->RTS->RESET->destroy, query verified");
        else REPORT_FAIL("CTL-07", "lifecycle mismatch (see INFO)");
    }

    /* ---- CTL-08: illegal INIT->RTS must be rejected ---- */
    {
        struct ibv_pd *pd = ibv_alloc_pd(ctx);
        struct ibv_cq *cq = NULL;
        struct ibv_qp *qp = NULL;
        struct ibv_qp_init_attr qinit;
        struct ibv_qp_attr attr;
        int rc2;
        if (pd) cq = ibv_create_cq(ctx, 16, NULL, NULL, 0);
        if (pd && cq) {
            memset(&qinit, 0, sizeof(qinit));
            qinit.qp_type = IBV_QPT_RC;
            qinit.send_cq = cq; qinit.recv_cq = cq;
            qinit.cap.max_send_wr = 16; qinit.cap.max_recv_wr = 16;
            qinit.cap.max_send_sge = 1; qinit.cap.max_recv_sge = 1;
            qp = ibv_create_qp(pd, &qinit);
        }
        if (!qp) {
            REPORT_FAIL("CTL-08", "setup QP create failed errno=%d", errno);
        } else {
            memset(&attr, 0, sizeof(attr));
            attr.qp_state = IBV_QPS_INIT; attr.pkey_index = 0; attr.port_num = PORT_NUM;
            attr.qp_access_flags = IBV_ACCESS_LOCAL_WRITE;
            rc2 = ibv_modify_qp(qp, &attr, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS);
            if (rc2) {
                REPORT_FAIL("CTL-08", "setup INIT failed rc=%d", rc2);
            } else {
                memset(&attr, 0, sizeof(attr));
                attr.qp_state = IBV_QPS_RTS; attr.timeout = 14; attr.retry_cnt = 7;
                attr.rnr_retry = 7; attr.sq_psn = 0; attr.max_rd_atomic = 1;
                errno = 0;
                rc2 = ibv_modify_qp(qp, &attr, IBV_QP_STATE | IBV_QP_TIMEOUT |
                                    IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY |
                                    IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC);
                INFO("INIT->RTS direct rc=%d errno=%d %s", rc2, errno, strerror(errno));
                if (rc2 != 0)
                    REPORT_PASS("CTL-08", "illegal INIT->RTS rejected rc=%d errno=%d", rc2, errno);
                else
                    REPORT_FAIL("CTL-08", "illegal INIT->RTS accepted (must be rejected)");
            }
            drain_cq(cq);
            ibv_destroy_qp(qp);
        }
        if (cq) ibv_destroy_cq(cq);
        if (pd) ibv_dealloc_pd(pd);
    }

    /* ---- CTL-09: capacity validation ---- */
    {
        struct ibv_pd *pd = ibv_alloc_pd(ctx);
        struct ibv_cq *cq = NULL;
        int subfail = 0;
        if (pd) cq = ibv_create_cq(ctx, 16, NULL, NULL, 0);
        if (!pd || !cq) {
            REPORT_FAIL("CTL-09", "setup failed");
        } else {
            struct ibv_qp_init_attr qinit;
            struct ibv_qp *qp;
            struct ibv_qp_attr qattr;
            struct ibv_qp_init_attr qcap;
            /* (a) max_send_wr far above device max */
            memset(&qinit, 0, sizeof(qinit));
            qinit.qp_type = IBV_QPT_RC; qinit.send_cq = cq; qinit.recv_cq = cq;
            qinit.cap.max_send_wr = dattr.max_qp_wr + 4096;
            qinit.cap.max_recv_wr = 16;
            qinit.cap.max_send_sge = 1; qinit.cap.max_recv_sge = 1;
            errno = 0;
            qp = ibv_create_qp(pd, &qinit);
            INFO("oversize send_wr=%d create qp=%p errno=%d %s",
                 qinit.cap.max_send_wr, (void *)qp, errno, strerror(errno));
            if (!qp) {
                INFO("oversize max_send_wr rejected (acceptable)");
            } else {
                memset(&qattr, 0, sizeof(qattr)); memset(&qcap, 0, sizeof(qcap));
                if (ibv_query_qp(qp, &qattr, IBV_QP_STATE, &qcap) == 0) {
                    INFO("oversize max_send_wr clamped actual=%d devmax=%d",
                         qcap.cap.max_send_wr, dattr.max_qp_wr);
                    if ((int)qcap.cap.max_send_wr > dattr.max_qp_wr) { INFO("cap exceeds device max!"); subfail++; }
                }
                ibv_destroy_qp(qp);
            }
            /* (b) max_sge above device max */
            memset(&qinit, 0, sizeof(qinit));
            qinit.qp_type = IBV_QPT_RC; qinit.send_cq = cq; qinit.recv_cq = cq;
            qinit.cap.max_send_wr = 16; qinit.cap.max_recv_wr = 16;
            qinit.cap.max_send_sge = (uint32_t)(dattr.max_sge + 8);
            qinit.cap.max_recv_sge = 1;
            errno = 0;
            qp = ibv_create_qp(pd, &qinit);
            INFO("oversize send_sge=%d create qp=%p errno=%d %s",
                 qinit.cap.max_send_sge, (void *)qp, errno, strerror(errno));
            if (!qp) {
                INFO("oversize max_sge rejected (acceptable)");
            } else {
                memset(&qattr, 0, sizeof(qattr)); memset(&qcap, 0, sizeof(qcap));
                if (ibv_query_qp(qp, &qattr, IBV_QP_STATE, &qcap) == 0) {
                    INFO("oversize max_sge clamped actual=%d devmax=%d",
                         qcap.cap.max_send_sge, dattr.max_sge);
                    if ((int)qcap.cap.max_send_sge > dattr.max_sge) { INFO("sge exceeds device max!"); subfail++; }
                }
                ibv_destroy_qp(qp);
            }
            /* (c) max_inline_data 1MB must be rejected or clamped to <=1024 */
            memset(&qinit, 0, sizeof(qinit));
            qinit.qp_type = IBV_QPT_RC; qinit.send_cq = cq; qinit.recv_cq = cq;
            qinit.cap.max_send_wr = 16; qinit.cap.max_recv_wr = 16;
            qinit.cap.max_send_sge = 1; qinit.cap.max_recv_sge = 1;
            qinit.cap.max_inline_data = 1u << 20;
            errno = 0;
            qp = ibv_create_qp(pd, &qinit);
            INFO("inline 1MB create qp=%p errno=%d %s",
                 (void *)qp, errno, strerror(errno));
            if (!qp) {
                INFO("inline 1MB rejected (required behavior ok)");
            } else {
                memset(&qattr, 0, sizeof(qattr)); memset(&qcap, 0, sizeof(qcap));
                if (ibv_query_qp(qp, &qattr, IBV_QP_STATE, &qcap) == 0)
                    INFO("inline 1MB clamped actual_inline=%u", qcap.cap.max_inline_data);
                if (qcap.cap.max_inline_data > 1024) { INFO("inline cap >1024!"); subfail++; }
                else INFO("inline 1MB clamped to <=1024 (acceptable)");
                ibv_destroy_qp(qp);
            }
        }
        drain_cq(cq);
        if (cq) ibv_destroy_cq(cq);
        if (pd) ibv_dealloc_pd(pd);
        if (!subfail) REPORT_PASS("CTL-09", "oversize wr/sge rejected-or-clamped, inline>1024 rejected-or-clamped");
        else REPORT_FAIL("CTL-09", "capacity validation mismatch (see INFO)");
    }

    /* ---- CTL-10: AH create/destroy ---- */
    {
        struct ibv_pd *pd = ibv_alloc_pd(ctx);
        if (!pd) {
            REPORT_FAIL("CTL-10", "ibv_alloc_pd errno=%d", errno);
        } else {
            struct ibv_ah_attr ahattr;
            struct ibv_ah *ah;
            memset(&ahattr, 0, sizeof(ahattr));
            ahattr.is_global = 1;
            ahattr.grh.dgid = gid;
            ahattr.grh.sgid_index = GID_INDEX;
            ahattr.grh.hop_limit = 1;
            ahattr.port_num = PORT_NUM;
            errno = 0;
            ah = ibv_create_ah(pd, &ahattr);
            if (!ah) {
                REPORT_FAIL("CTL-10", "ibv_create_ah rc failed errno=%d %s", errno, strerror(errno));
            } else {
                INFO("AH created handle=%p", (void *)ah);
                if (ibv_destroy_ah(ah))
                    REPORT_FAIL("CTL-10", "ibv_destroy_ah failed errno=%d", errno);
                else
                    REPORT_PASS("CTL-10", "AH create/destroy with GRH is_global=1 ok");
            }
            ibv_dealloc_pd(pd);
        }
    }

    /* ---- CTL-15: UD/UC QP probe ---- */
    {
        struct ibv_pd *pd = ibv_alloc_pd(ctx);
        struct ibv_cq *cq = NULL;
        int ud_ok = 0, uc_ok = 0, ud_err = 0, uc_err = 0;
        if (pd) cq = ibv_create_cq(ctx, 16, NULL, NULL, 0);
        if (!pd || !cq) {
            REPORT_FAIL("CTL-15", "setup failed");
        } else {
            struct ibv_qp_init_attr qinit;
            struct ibv_qp *qp;
            memset(&qinit, 0, sizeof(qinit));
            qinit.qp_type = IBV_QPT_UD; qinit.send_cq = cq; qinit.recv_cq = cq;
            qinit.cap.max_send_wr = 16; qinit.cap.max_recv_wr = 16;
            qinit.cap.max_send_sge = 1; qinit.cap.max_recv_sge = 1;
            errno = 0;
            qp = ibv_create_qp(pd, &qinit);
            if (qp) { ud_ok = 1; INFO("UD create succeeded qpn=%u", qp->qp_num); ibv_destroy_qp(qp); }
            else { ud_err = errno; INFO("UD create failed errno=%d %s", errno, strerror(errno)); }
            memset(&qinit, 0, sizeof(qinit));
            qinit.qp_type = IBV_QPT_UC; qinit.send_cq = cq; qinit.recv_cq = cq;
            qinit.cap.max_send_wr = 16; qinit.cap.max_recv_wr = 16;
            qinit.cap.max_send_sge = 1; qinit.cap.max_recv_sge = 1;
            errno = 0;
            qp = ibv_create_qp(pd, &qinit);
            if (qp) { uc_ok = 1; INFO("UC create succeeded qpn=%u", qp->qp_num); ibv_destroy_qp(qp); }
            else { uc_err = errno; INFO("UC create failed errno=%d %s", errno, strerror(errno)); }
            (void)qp_to_rts; /* referenced for symmetry; datapath lives in vrdma_datapath_test */
            if (!ud_ok && !uc_ok &&
                (ud_err == EOPNOTSUPP || ud_err == EINVAL) &&
                (uc_err == EOPNOTSUPP || uc_err == EINVAL))
                REPORT_SKIP("CTL-15", "UD/UC not supported (UD errno=%d UC errno=%d)", ud_err, uc_err);
            else
                REPORT_PASS("CTL-15", "UD %s UC %s (no datapath attempted)",
                            ud_ok ? "supported" : "unsupported",
                            uc_ok ? "supported" : "unsupported");
        }
        drain_cq(cq);
        if (cq) ibv_destroy_cq(cq);
        if (pd) ibv_dealloc_pd(pd);
    }

    printf("RESULT: %d/%d PASS (%d skipped)\n", g_passed, g_total, g_skipped);
    ibv_close_device(ctx);
    ibv_free_device_list(devs);
    return (g_passed + g_skipped == g_total && g_total > 0) ? 0 : 1;
}
