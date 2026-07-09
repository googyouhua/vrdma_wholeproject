/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026
 *
 * RC bandwidth microbench (ib_send_bw / ib_write_bw style), libibverbs only.
 *
 * Intended for linux-rdma/rdma-core: copy to libibverbs/examples/vrdma_ib_bw.c
 * and append examples-CMakeLists.append (in this directory) to
 * libibverbs/examples/CMakeLists.txt, then rebuild (cmake/ninja).
 * Installed binary: ibv_vrdma_bw (same naming style as ibv_rc_pingpong).
 *
 * QP/GID exchange wire format follows libibverbs/examples/rc_pingpong.c and
 * pingpong.c (BSD / GPL dual license there).
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <endian.h>
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <infiniband/verbs.h>

enum {
	WR_SEND = 1,
	WR_RECV = 2,
	WR_WRITE = 3,
};

#define BW_STALL_REPORT_USEC    5000000ULL
#define BW_STALL_ABORT_USEC     30000000ULL
#define BW_SIGNAL_EVERY_DEFAULT 64U
#define BW_POSTLIST_DEFAULT     8U

static uint64_t
recv_wr_id(int slot)
{
	return ((uint64_t)(uint32_t)slot << 32) | (uint64_t)WR_RECV;
}

static bool
wr_id_is_recv(uint64_t wid)
{
	return (wid & 0xffffffffULL) == (uint64_t)WR_RECV;
}

static int
recv_slot_from_wr_id(uint64_t wid)
{
	return (int)(uint32_t)(wid >> 32);
}

static uint64_t
send_wr_id(int slot)
{
	return ((uint64_t)(uint32_t)slot << 32) | (uint64_t)WR_SEND;
}

static bool
wr_id_is_send(uint64_t wid)
{
	return (wid & 0xffffffffULL) == (uint64_t)WR_SEND;
}

static int
send_slot_from_wr_id(uint64_t wid)
{
	return (int)(uint32_t)(wid >> 32);
}

static uint64_t
write_wr_id(int slot)
{
	return ((uint64_t)(uint32_t)slot << 32) | (uint64_t)WR_WRITE;
}

static bool
wr_id_is_write(uint64_t wid)
{
	return (wid & 0xffffffffULL) == (uint64_t)WR_WRITE;
}

static int
write_slot_from_wr_id(uint64_t wid)
{
	return (int)(uint32_t)(wid >> 32);
}

enum bw_mode {
	MODE_SEND = 0,
	MODE_WRITE = 1,
};

struct pp_dest {
	uint32_t lid;
	uint32_t qpn;
	uint32_t psn;
	union ibv_gid gid;
};

struct bw_ctx {
	struct ibv_context *context;
	struct ibv_pd *pd;
	struct ibv_mr *mr;
	struct ibv_cq *cq_send;
	struct ibv_cq *cq_recv;
	struct ibv_qp *qp;
	char *buf;
	size_t size;
	int send_flags;
	struct ibv_port_attr portinfo;
	uint32_t max_send_wr;
	uint32_t max_recv_wr;
};

struct bw_tx_window {
	int *slots;
	int cap;
	int head;
	int tail;
	int count;
};

/* Drain CQ entries (used to clear stray completions on virtio-rdma). */
static void
bw_drain_cq(struct ibv_cq *cq)
{
	struct ibv_wc junk[32];
	int n;

	if (!cq)
		return;
	while ((n = ibv_poll_cq(cq, 32, junk)) > 0)
		;
}

static int
bw_tx_window_init(struct bw_tx_window *w, int cap)
{
	if (!w || cap <= 0)
		return -1;

	memset(w, 0, sizeof(*w));
	w->slots = calloc((size_t)cap, sizeof(*w->slots));
	if (!w->slots)
		return -1;
	w->cap = cap;
	return 0;
}

static void
bw_tx_window_fini(struct bw_tx_window *w)
{
	if (!w)
		return;

	free(w->slots);
	memset(w, 0, sizeof(*w));
}

static int
bw_tx_window_push(struct bw_tx_window *w, int slot)
{
	if (!w || !w->slots || w->count >= w->cap)
		return -1;

	w->slots[w->tail] = slot;
	w->tail = (w->tail + 1) % w->cap;
	w->count++;
	return 0;
}

static int
bw_tx_window_complete(struct bw_tx_window *w, int complete_slot,
		      int *slot_stk, int *sp, int tx_use)
{
	int reclaimed = 0;

	if (!w || !w->slots || !slot_stk || !sp || tx_use <= 0)
		return -1;

	while (w->count > 0) {
		int slot = w->slots[w->head];

		w->head = (w->head + 1) % w->cap;
		w->count--;

		if (*sp >= tx_use)
			return -1;
		slot_stk[(*sp)++] = slot;
		reclaimed++;

		if (slot == complete_slot)
			return reclaimed;
	}

	return -1;
}

static bool
bw_should_signal(uint64_t sent, uint64_t n_msgs, int outstanding, int tx_use,
		 unsigned int signal_every)
{
	if (signal_every <= 1)
		return true;
	if (sent + 1 >= n_msgs)
		return true;
	/* Keep at least one signaled WR in flight before the send window fills. */
	if (outstanding + 1 >= tx_use)
		return true;
	return ((sent + 1) % signal_every) == 0;
}

static unsigned int
bw_wr_send_flags(const struct bw_ctx *c, bool signaled)
{
	unsigned int flags = c ? (unsigned int)c->send_flags : 0U;

	if (signaled)
		flags |= IBV_SEND_SIGNALED;
	return flags;
}

static int
bw_post_batch(struct bw_ctx *c, enum bw_mode mode, const int *slots, int nslots,
	      uint64_t sent, uint64_t n_msgs, int outstanding, int tx_use,
	      unsigned int signal_every, uint64_t remote_addr, uint32_t rkey,
	      struct ibv_sge *sges, struct ibv_send_wr *wrs)
{
	struct ibv_send_wr *bad = NULL;
	int i;

	if (!c || !slots || !sges || !wrs || nslots <= 0)
		return -1;

	memset(wrs, 0, (size_t)nslots * sizeof(*wrs));

	for (i = 0; i < nslots; i++) {
		int slot = slots[i];
		bool signaled = bw_should_signal(sent + (uint64_t)i, n_msgs,
						 outstanding + i, tx_use,
						 signal_every);

		sges[i].addr =
			(uintptr_t)(c->buf + (size_t)slot * c->size);
		sges[i].length = (uint32_t)c->size;
		sges[i].lkey = c->mr->lkey;

		wrs[i].wr_id =
			(mode == MODE_WRITE) ? write_wr_id(slot) : send_wr_id(slot);
		wrs[i].next = (i + 1 < nslots) ? &wrs[i + 1] : NULL;
		wrs[i].sg_list = &sges[i];
		wrs[i].num_sge = 1;
		wrs[i].opcode =
			(mode == MODE_WRITE) ? IBV_WR_RDMA_WRITE : IBV_WR_SEND;
		wrs[i].send_flags = bw_wr_send_flags(c, signaled);

		if (mode == MODE_WRITE) {
			wrs[i].wr.rdma.remote_addr = remote_addr;
			wrs[i].wr.rdma.rkey = rkey;
		}
	}

	return ibv_post_send(c->qp, &wrs[0], &bad);
}

static uint64_t bw_now_usec(void)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	return (uint64_t)tv.tv_sec * 1000000ULL + (uint64_t)tv.tv_usec;
}

static enum ibv_mtu pp_mtu_to_enum(int mtu)
{
	switch (mtu) {
	case 256:
		return IBV_MTU_256;
	case 512:
		return IBV_MTU_512;
	case 1024:
		return IBV_MTU_1024;
	case 2048:
		return IBV_MTU_2048;
	case 4096:
		return IBV_MTU_4096;
	default:
		return 0;
	}
}

static void wire_gid_to_gid(const char *wgid, union ibv_gid *gid)
{
	char tmp[9];
	uint32_t tmp_gid[4];
	int i;

	for (tmp[8] = 0, i = 0; i < 4; ++i) {
		uint32_t v;

		memcpy(tmp, wgid + i * 8, 8);
		sscanf(tmp, "%x", &v);
		tmp_gid[i] = be32toh(v);
	}
	memcpy(gid, tmp_gid, sizeof(*gid));
}

static void gid_to_wire_gid(const union ibv_gid *gid, char wgid[])
{
	uint32_t tmp_gid[4];
	int i;

	memcpy(tmp_gid, gid, sizeof(tmp_gid));
	for (i = 0; i < 4; ++i)
		sprintf(&wgid[i * 8], "%08x", htobe32(tmp_gid[i]));
}

static int pp_connect_qp(struct ibv_qp *qp, int port, uint32_t my_psn,
			 enum ibv_mtu mtu, int sl, struct pp_dest *dest,
			 int sgid_idx)
{
	struct ibv_qp_attr attr = {
		.qp_state = IBV_QPS_RTR,
		.path_mtu = mtu,
		.dest_qp_num = dest->qpn,
		.rq_psn = dest->psn,
		.max_dest_rd_atomic = 1,
		.min_rnr_timer = 12,
		.ah_attr = {
			.is_global = 0,
			.dlid = (uint16_t)dest->lid,
			.sl = (uint8_t)sl,
			.src_path_bits = 0,
			.port_num = (uint8_t)port,
		},
	};

	if (dest->gid.global.interface_id) {
		attr.ah_attr.is_global = 1;
		attr.ah_attr.grh.hop_limit = 1;
		attr.ah_attr.grh.dgid = dest->gid;
		attr.ah_attr.grh.sgid_index = (uint8_t)sgid_idx;
	}
	if (ibv_modify_qp(qp, &attr,
			  IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU |
				  IBV_QP_DEST_QPN | IBV_QP_RQ_PSN |
				  IBV_QP_MAX_DEST_RD_ATOMIC |
				  IBV_QP_MIN_RNR_TIMER)) {
		fprintf(stderr, "Failed to modify QP to RTR\n");
		return -1;
	}

	attr.qp_state = IBV_QPS_RTS;
	attr.timeout = 14;
	attr.retry_cnt = 7;
	attr.rnr_retry = 7;
	attr.sq_psn = my_psn;
	attr.max_rd_atomic = 1;
	if (ibv_modify_qp(qp, &attr,
			  IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
				  IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN |
				  IBV_QP_MAX_QP_RD_ATOMIC)) {
		fprintf(stderr, "Failed to modify QP to RTS\n");
		return -1;
	}
	return 0;
}

static struct pp_dest *tcp_client_exch(const char *host, int port,
				       const struct pp_dest *my_dest,
				       struct bw_ctx *ctx, int ib_port,
				       enum ibv_mtu mtu, int sl, int sgid_idx)
{
	struct addrinfo *res, *t;
	struct addrinfo hints = {.ai_socktype = SOCK_STREAM};
	struct in_addr v4probe;
	char *service;
	char msg[sizeof "0000:000000:000000:00000000000000000000000000000000"];
	int n, sockfd = -1;
	int last_errno = 0;
	struct pp_dest *rem = NULL;
	char gid[33];

	if (inet_pton(AF_INET, host, &v4probe) == 1)
		hints.ai_family = AF_INET;
	else
		hints.ai_family = AF_UNSPEC;

	if (asprintf(&service, "%d", port) < 0)
		return NULL;
	n = getaddrinfo(host, service, &hints, &res);
	free(service);
	if (n < 0) {
		fprintf(stderr, "%s\n", gai_strerror(n));
		return NULL;
	}
	for (t = res; t; t = t->ai_next) {
		sockfd = socket(t->ai_family, t->ai_socktype, t->ai_protocol);
		if (sockfd < 0) {
			last_errno = errno;
			continue;
		}
		if (connect(sockfd, t->ai_addr, t->ai_addrlen)) {
			last_errno = errno;
			close(sockfd);
			sockfd = -1;
			continue;
		}
		break;
	}
	freeaddrinfo(res);
	if (sockfd < 0) {
		fprintf(stderr,
			"TCP connect to %s:%d failed (QP exchange): %s\n"
			"Hint: start listener first; check ping, firewall, and same -p on both.\n",
			host, port, strerror(last_errno ? last_errno : ECONNREFUSED));
		return NULL;
	}

	gid_to_wire_gid(&my_dest->gid, gid);
	snprintf(msg, sizeof msg, "%04x:%06x:%06x:%s", my_dest->lid,
		 my_dest->qpn, my_dest->psn, gid);
	if (write(sockfd, msg, sizeof msg) != sizeof msg) {
		perror("write");
		goto out;
	}
	if (read(sockfd, msg, sizeof msg) != sizeof msg ||
	    write(sockfd, "done", sizeof "done") != sizeof "done") {
		perror("read/write");
		goto out;
	}
	rem = malloc(sizeof *rem);
	if (!rem)
		goto out;
	sscanf(msg, "%x:%x:%x:%s", &rem->lid, &rem->qpn, &rem->psn, gid);
	wire_gid_to_gid(gid, &rem->gid);

	if (pp_connect_qp(ctx->qp, ib_port, my_dest->psn, mtu, sl, rem,
			  sgid_idx))
		goto fail_rem;

	close(sockfd);
	return rem;
fail_rem:
	free(rem);
	rem = NULL;
out:
	close(sockfd);
	return rem;
}

static struct pp_dest *tcp_server_exch(int port, const struct pp_dest *my_dest,
				       struct bw_ctx *ctx, int ib_port,
				       enum ibv_mtu mtu, int sl, int sgid_idx)
{
	struct addrinfo *res, *t;
	struct addrinfo hints = {.ai_flags = AI_PASSIVE,
				 .ai_family = AF_UNSPEC,
				 .ai_socktype = SOCK_STREAM};
	char *service;
	char msg[sizeof "0000:000000:000000:00000000000000000000000000000000"];
	int n, sockfd = -1, connfd;
	struct pp_dest *rem = NULL;
	char gid[33];
	int yes = 1;

	if (asprintf(&service, "%d", port) < 0)
		return NULL;
	n = getaddrinfo(NULL, service, &hints, &res);
	free(service);
	if (n < 0)
		return NULL;
	for (t = res; t; t = t->ai_next) {
		sockfd = socket(t->ai_family, t->ai_socktype, t->ai_protocol);
		if (sockfd < 0)
			continue;
		setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &yes,
			   sizeof yes);
		if (!bind(sockfd, t->ai_addr, t->ai_addrlen))
			break;
		close(sockfd);
		sockfd = -1;
	}
	freeaddrinfo(res);
	if (sockfd < 0 || listen(sockfd, 1) < 0) {
		perror("bind/listen");
		if (sockfd >= 0)
			close(sockfd);
		return NULL;
	}
	fprintf(stderr,
		"TCP port %d: waiting for peer (QP/GID exchange). Start client now.\n",
		port);
	connfd = accept(sockfd, NULL, NULL);
	close(sockfd);
	if (connfd < 0) {
		perror("accept");
		return NULL;
	}

	if (read(connfd, msg, sizeof msg) != sizeof msg) {
		perror("read");
		goto out_c;
	}
	rem = malloc(sizeof *rem);
	if (!rem)
		goto out_c;
	sscanf(msg, "%x:%x:%x:%s", &rem->lid, &rem->qpn, &rem->psn, gid);
	wire_gid_to_gid(gid, &rem->gid);

	if (pp_connect_qp(ctx->qp, ib_port, my_dest->psn, mtu, sl, rem,
			  sgid_idx)) {
		free(rem);
		rem = NULL;
		goto out_c;
	}

	gid_to_wire_gid(&my_dest->gid, gid);
	snprintf(msg, sizeof msg, "%04x:%06x:%06x:%s", my_dest->lid,
		 my_dest->qpn, my_dest->psn, gid);
	if (write(connfd, msg, sizeof msg) != sizeof msg ||
	    read(connfd, msg, sizeof msg) != sizeof "done") {
		free(rem);
		rem = NULL;
	}
out_c:
	close(connfd);
	return rem;
}

static void bw_close(struct bw_ctx *c)
{
	if (!c)
		return;
	if (c->qp)
		ibv_destroy_qp(c->qp);
	if (c->cq_recv) {
		ibv_destroy_cq(c->cq_recv);
		c->cq_recv = NULL;
	}
	if (c->cq_send) {
		ibv_destroy_cq(c->cq_send);
		c->cq_send = NULL;
	}
	if (c->mr)
		ibv_dereg_mr(c->mr);
	if (c->pd)
		ibv_dealloc_pd(c->pd);
	if (c->context)
		ibv_close_device(c->context);
	free(c->buf);
	free(c);
}

static struct bw_ctx *bw_open(struct ibv_device *dev, size_t msg_size,
			      size_t alloc_len, int send_cq_cqe,
			      int recv_cq_cqe, int max_send, int max_recv,
			      int ib_port, int mr_access,
			      unsigned int qp_init_access)
{
	struct bw_ctx *c = calloc(1, sizeof *c);
	struct ibv_qp_init_attr qi = {
		.send_cq = NULL,
		.recv_cq = NULL,
		.cap.max_send_wr = (uint32_t)max_send,
		.cap.max_recv_wr = (uint32_t)max_recv,
		.cap.max_send_sge = 1,
		.cap.max_recv_sge = 1,
		.qp_type = IBV_QPT_RC,
	};
	size_t bytes;

	if (!c)
		return NULL;
	c->size = msg_size;
	bytes = alloc_len ? alloc_len : msg_size;
	if (posix_memalign((void **)&c->buf, 4096, bytes))
		goto err;
	memset(c->buf, 0x5a, bytes);

	c->context = ibv_open_device(dev);
	if (!c->context)
		goto err;
	c->pd = ibv_alloc_pd(c->context);
	if (!c->pd)
		goto err;
	c->mr = ibv_reg_mr(c->pd, c->buf, bytes, mr_access);
	if (!c->mr)
		goto err;
	if (send_cq_cqe < 1)
		send_cq_cqe = 1;
	if (recv_cq_cqe < 1)
		recv_cq_cqe = 1;
	c->cq_send = ibv_create_cq(c->context, send_cq_cqe, NULL, NULL, 0);
	if (!c->cq_send)
		goto err;
	c->cq_recv = ibv_create_cq(c->context, recv_cq_cqe, NULL, NULL, 0);
	if (!c->cq_recv)
		goto err;
	qi.send_cq = c->cq_send;
	qi.recv_cq = c->cq_recv;
	c->qp = ibv_create_qp(c->pd, &qi);
	if (!c->qp)
		goto err;

	{
		struct ibv_qp_attr qattr;
		struct ibv_qp_init_attr qinit = {};

		if (ibv_query_qp(c->qp, &qattr, IBV_QP_CAP, &qinit)) {
			fprintf(stderr, "ibv_query_qp CAP failed\n");
			goto err;
		}
		c->max_send_wr = qinit.cap.max_send_wr;
		c->max_recv_wr = qinit.cap.max_recv_wr;
	}

	{
		struct ibv_qp_attr attr = {.qp_state = IBV_QPS_INIT,
					  .pkey_index = 0,
					  .port_num = (uint8_t)ib_port,
					  .qp_access_flags = qp_init_access};
		if (ibv_modify_qp(c->qp, &attr,
				  IBV_QP_STATE | IBV_QP_PKEY_INDEX |
					  IBV_QP_PORT | IBV_QP_ACCESS_FLAGS)) {
			fprintf(stderr, "modify INIT failed\n");
			goto err;
		}
	}
	c->send_flags = 0;
	return c;
err:
	bw_close(c);
	return NULL;
}

static int post_recv_slot(struct bw_ctx *c, int slot)
{
	struct ibv_sge list = {
		.addr = (uintptr_t)(c->buf + (size_t)slot * c->size),
		.length = (uint32_t)c->size,
		.lkey = c->mr->lkey,
	};
	struct ibv_recv_wr wr = {.wr_id = recv_wr_id(slot),
				  .sg_list = &list,
				  .num_sge = 1};
	struct ibv_recv_wr *bad;

	return ibv_post_recv(c->qp, &wr, &bad);
}

static int post_send_slot(struct bw_ctx *c, int slot, unsigned int send_flags)
{
	struct ibv_sge list = {
		.addr = (uintptr_t)(c->buf + (size_t)slot * c->size),
		.length = (uint32_t)c->size,
		.lkey = c->mr->lkey,
	};
	struct ibv_send_wr swr = {.wr_id = send_wr_id(slot),
				  .sg_list = &list,
				  .num_sge = 1,
				  .opcode = IBV_WR_SEND,
				  .send_flags = send_flags};
	struct ibv_send_wr *bad;

	return ibv_post_send(c->qp, &swr, &bad);
}

static int post_write_slot(struct bw_ctx *c, int slot, uint64_t remote_addr,
			   uint32_t rkey, unsigned int send_flags)
{
	struct ibv_sge list = {
		.addr = (uintptr_t)(c->buf + (size_t)slot * c->size),
		.length = (uint32_t)c->size,
		.lkey = c->mr->lkey,
	};
	struct ibv_send_wr swr;
	struct ibv_send_wr *bad;

	memset(&swr, 0, sizeof swr);
	swr.wr_id = write_wr_id(slot);
	swr.sg_list = &list;
	swr.num_sge = 1;
	swr.opcode = IBV_WR_RDMA_WRITE;
	swr.send_flags = send_flags;
	swr.wr.rdma.remote_addr = remote_addr;
	swr.wr.rdma.rkey = rkey;

	return ibv_post_send(c->qp, &swr, &bad);
}

static void usage(const char *a)
{
	fprintf(stderr,
		"Usage:\n"
		"  %s --listen [options]     (receiver / write target)\n"
		"  %s <host> [options]       (sender / write initiator)\n"
		"\n"
		"Options:\n"
		"  -d name     ibv device (default first)\n"
		"  -i N        IB port (default 1)\n"
		"  -g N        GID index (RoCE: required, e.g. 0)\n"
		"  -s bytes    message size (default 4096)\n"
		"  -n count    total messages (default 100000)\n"
		"  -q depth    send pipeline depth / post batch (default 64)\n"
		"  -S N        signal every N WRs (default 64, 1 = every WR)\n"
		"  -B N        WRs per ibv_post_send batch (default 8)\n"
		"  -p port     TCP exchange port (default 18516)\n"
		"  -m mtu      path MTU 256..4096 (default 1024)\n"
		"  -M mode     send | write (default send)\n",
		a, a);
}

static int exch_write_meta(int sock, bool server, uint64_t *addr,
			   uint32_t *rkey)
{
	struct {
		uint64_t addr;
		uint32_t rkey;
	} __attribute__((packed)) buf;

	if (server) {
		if (write(sock, addr, sizeof *addr) != sizeof *addr)
			return -1;
		if (write(sock, rkey, sizeof *rkey) != sizeof *rkey)
			return -1;
		return 0;
	}
	if (read(sock, &buf.addr, sizeof buf.addr) != sizeof buf.addr)
		return -1;
	if (read(sock, &buf.rkey, sizeof buf.rkey) != sizeof buf.rkey)
		return -1;
	*addr = buf.addr;
	*rkey = buf.rkey;
	return 0;
}

/* Second TCP connection for write metadata only — keeps first socket
 * protocol identical to rc_pingpong wire format. */
static int tcp_write_meta_channel(const char *host, int port, bool server,
				 uint64_t *addr, uint32_t *rkey)
{
	struct addrinfo hints = {.ai_family = AF_UNSPEC,
				 .ai_socktype = SOCK_STREAM};
	struct addrinfo *res, *t;
	char *service;
	int sock = -1, yes = 1;

	if (asprintf(&service, "%d", port) < 0)
		return -1;
	if (server) {
		hints.ai_flags = AI_PASSIVE;
		if (getaddrinfo(NULL, service, &hints, &res)) {
			free(service);
			return -1;
		}
	} else {
		if (getaddrinfo(host, service, &hints, &res)) {
			free(service);
			return -1;
		}
	}
	free(service);
	for (t = res; t; t = t->ai_next) {
		sock = socket(t->ai_family, t->ai_socktype, t->ai_protocol);
		if (sock < 0)
			continue;
		if (server) {
			setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &yes,
				   sizeof yes);
			if (bind(sock, t->ai_addr, t->ai_addrlen) ||
			    listen(sock, 1))
				close(sock), sock = -1;
			else
				break;
		} else if (!connect(sock, t->ai_addr, t->ai_addrlen))
			break;
		else
			close(sock), sock = -1;
	}
	freeaddrinfo(res);
	if (sock < 0)
		return -1;
	if (server) {
		int c = accept(sock, NULL, NULL);
		close(sock);
		if (c < 0)
			return -1;
		sock = c;
	}
	if (exch_write_meta(sock, server, addr, rkey)) {
		close(sock);
		return -1;
	}
	/* Caller closes after benchmark sync */
	return sock;
}

static int run_server(enum bw_mode mode, struct ibv_device *dev, int ib_port,
		      int gidx, size_t size, uint64_t n_msgs, int rx_depth,
		      int tcp_port, enum ibv_mtu mtu)
{
	struct bw_ctx *ctx;
	struct pp_dest my_dest, *rem = NULL;
	int access = IBV_ACCESS_LOCAL_WRITE;
	int rx_use;

	if (mode == MODE_WRITE)
		access |= IBV_ACCESS_REMOTE_WRITE;

	/* Separate send/recv CQs: shared CQ on virtio-rdma can mix bogus entries. */
	ctx = bw_open(dev, size,
		      mode == MODE_SEND ? size * (size_t)rx_depth : 0,
		      32, rx_depth + 512, 1, rx_depth, ib_port, access,
		      mode == MODE_WRITE ? (IBV_ACCESS_REMOTE_WRITE |
					    IBV_ACCESS_REMOTE_READ) :
					   0);
	if (!ctx)
		return 1;

	rx_use = rx_depth;
	if (ctx->max_recv_wr < (uint32_t)rx_use) {
		fprintf(stderr,
			"Note: recv ring %u (QP max_recv_wr), default depth was %d\n",
			ctx->max_recv_wr, rx_use);
		rx_use = (int)ctx->max_recv_wr;
	}

	if (ibv_query_port(ctx->context, ib_port, &ctx->portinfo)) {
		fprintf(stderr, "query_port failed\n");
		bw_close(ctx);
		return 1;
	}
	my_dest.lid = ctx->portinfo.lid;
	if (ctx->portinfo.link_layer != IBV_LINK_LAYER_ETHERNET &&
	    !my_dest.lid) {
		fprintf(stderr, "no LID\n");
		bw_close(ctx);
		return 1;
	}
	if (ibv_query_gid(ctx->context, ib_port, gidx, &my_dest.gid)) {
		fprintf(stderr, "query_gid %d failed\n", gidx);
		bw_close(ctx);
		return 1;
	}
	my_dest.qpn = ctx->qp->qp_num;
	my_dest.psn = (uint32_t)(lrand48() & 0xffffff);

	if (mode == MODE_SEND) {
		int i;

		for (i = 0; i < rx_use; i++) {
			if (post_recv_slot(ctx, i) != 0) {
				fprintf(stderr, "post_recv slot %d failed\n", i);
				bw_close(ctx);
				return 1;
			}
		}
		fprintf(stderr,
			"server preposted %d receives before QP exchange\n",
			rx_use);
	}

	rem = tcp_server_exch(tcp_port, &my_dest, ctx, ib_port, mtu, 0, gidx);
	if (!rem) {
		bw_close(ctx);
		return 1;
	}
	free(rem);

	if (mode == MODE_SEND) {
		uint64_t completed = 0;
		uint64_t stray_rcq = 0;
		uint64_t last_progress = bw_now_usec();
		uint64_t last_report = last_progress;
		struct timeval t0, t1;

		gettimeofday(&t0, NULL);
		while (completed < n_msgs) {
			struct ibv_wc wc[32];
			int ne, i;

			do {
				bw_drain_cq(ctx->cq_send);
				ne = ibv_poll_cq(ctx->cq_recv, 32, wc);
				if (ne < 0) {
					fprintf(stderr, "poll_cq %d\n", ne);
					bw_close(ctx);
					return 1;
				}
				if (ne == 0) {
					uint64_t now = bw_now_usec();

					if (now - last_report >= BW_STALL_REPORT_USEC) {
						fprintf(stderr,
							"server wait progress: completed=%" PRIu64 "/%" PRIu64 " stray=%" PRIu64 " idle_us=%" PRIu64 "\n",
							completed, n_msgs, stray_rcq,
							now - last_progress);
						last_report = now;
					}
					if (now - last_progress >= BW_STALL_ABORT_USEC) {
						fprintf(stderr,
							"server stalled: completed=%" PRIu64 "/%" PRIu64 " stray=%" PRIu64 " idle_us=%" PRIu64 "\n",
							completed, n_msgs, stray_rcq,
							now - last_progress);
						bw_close(ctx);
						return 1;
					}
					sched_yield();
				}
				for (i = 0; i < ne; i++) {
					if (wc[i].status != IBV_WC_SUCCESS) {
						fprintf(stderr, "wc %s\n",
							ibv_wc_status_str(wc[i].status));
						bw_close(ctx);
						return 1;
					}
					if (wr_id_is_recv(wc[i].wr_id)) {
						int slot =
							recv_slot_from_wr_id(wc[i].wr_id);

						if (slot < 0 || slot >= rx_use) {
							fprintf(stderr,
								"recv wc bad slot %d\n",
								slot);
							bw_close(ctx);
							return 1;
						}
						completed++;
						last_progress = bw_now_usec();
						if (post_recv_slot(ctx, slot) != 0) {
							fprintf(stderr, "repost recv\n");
							bw_close(ctx);
							return 1;
						}
					} else {
						if (++stray_rcq > n_msgs * 8ull + 4096ull) {
							fprintf(stderr,
								"too many stray WCs on recv CQ (%" PRIu64 ")\n",
								stray_rcq);
							bw_close(ctx);
							return 1;
						}
						if (stray_rcq <= 16ull)
							fprintf(stderr,
								"note: ignoring stray WC on recv CQ (opcode %u wr_id=0x%" PRIx64 ")\n",
								wc[i].opcode, wc[i].wr_id);
					}
				}
			} while (ne > 0);
		}
		gettimeofday(&t1, NULL);
		double usec = (t1.tv_sec - t0.tv_sec) * 1e6 +
			      (t1.tv_usec - t0.tv_usec);
		double bytes = (double)size * (double)n_msgs;
		printf("server recv %" PRIu64 " msgs size %zu: %.2f MB/s  %.2f Gbit/s  (%.0f us)\n",
		       n_msgs, size, bytes / usec, bytes * 8.0 / usec / 1000.0,
		       usec);
	} else {
		/* WRITE: wait for client done on meta socket */
		uint64_t ra = (uintptr_t)ctx->buf;
		uint32_t rk = ctx->mr->rkey;
		int msock = tcp_write_meta_channel(NULL, tcp_port + 1, true,
						     &ra, &rk);
		if (msock < 0) {
			fprintf(stderr, "write meta listen failed\n");
			bw_close(ctx);
			return 1;
		}
		uint64_t done = 0;
		if (read(msock, &done, sizeof done) != sizeof done) {
			perror("read done");
			close(msock);
			bw_close(ctx);
			return 1;
		}
		close(msock);
		printf("server write target: got %" PRIu64 " writes (sync)\n",
		       done);
	}

	bw_close(ctx);
	return 0;
}

static int run_client(enum bw_mode mode, const char *host,
		      struct ibv_device *dev, int ib_port, int gidx, size_t size,
		      uint64_t n_msgs, int tx_depth, unsigned int signal_every,
		      unsigned int post_list, int tcp_port, enum ibv_mtu mtu)
{
	struct bw_ctx *ctx;
	struct pp_dest my_dest, *rem = NULL;
	int max_recv = 4;
	int send_cq_cqe = tx_depth * 4 + 2048;
	int recv_cq_cqe = 1024;

	size_t cl_alloc =
		(mode == MODE_SEND || mode == MODE_WRITE) ? size * (size_t)tx_depth : 0;

	ctx = bw_open(dev, size, cl_alloc, send_cq_cqe, recv_cq_cqe, tx_depth,
		      max_recv, ib_port,
		      IBV_ACCESS_LOCAL_WRITE, 0);
	if (!ctx)
		return 1;
	if (ibv_query_port(ctx->context, ib_port, &ctx->portinfo)) {
		bw_close(ctx);
		return 1;
	}
	my_dest.lid = ctx->portinfo.lid;
	if (ctx->portinfo.link_layer != IBV_LINK_LAYER_ETHERNET &&
	    !my_dest.lid) {
		fprintf(stderr, "no LID\n");
		bw_close(ctx);
		return 1;
	}
	if (ibv_query_gid(ctx->context, ib_port, gidx, &my_dest.gid)) {
		fprintf(stderr, "query_gid failed\n");
		bw_close(ctx);
		return 1;
	}
	my_dest.qpn = ctx->qp->qp_num;
	my_dest.psn = (uint32_t)(lrand48() & 0xffffff);

	rem = tcp_client_exch(host, tcp_port, &my_dest, ctx, ib_port, mtu, 0,
			      gidx);
	if (!rem) {
		bw_close(ctx);
		return 1;
	}
	free(rem);

	struct timeval t0, t1;
	int tx_use = tx_depth;

	if (ctx->max_send_wr < (uint32_t)tx_use) {
		fprintf(stderr,
			"Note: pipeline depth %u (QP max_send_wr), requested -q %d\n",
			ctx->max_send_wr, tx_depth);
		tx_use = (int)ctx->max_send_wr;
	}
	if (tx_use < 1) {
		fprintf(stderr, "invalid send depth\n");
		bw_close(ctx);
		return 1;
	}

	if (mode == MODE_SEND) {
		int batch_cap =
			(int)((post_list > (unsigned int)tx_use) ? (unsigned int)tx_use :
								     post_list);
		int *slot_stk = malloc((size_t)tx_use * sizeof *slot_stk);
		int *batch_slots = malloc((size_t)batch_cap * sizeof *batch_slots);
		struct ibv_sge *sges = calloc((size_t)batch_cap, sizeof(*sges));
		struct ibv_send_wr *wrs = calloc((size_t)batch_cap, sizeof(*wrs));
		struct bw_tx_window txw;
		int sp = tx_use;
		uint64_t sent = 0, polled = 0;
		uint64_t stray_scq = 0;
		uint64_t last_progress;
		uint64_t last_report;
		int outstanding = 0;
		int si;

		if (!slot_stk || !batch_slots || !sges || !wrs) {
			fprintf(stderr, "malloc send batch state\n");
			free(wrs);
			free(sges);
			free(batch_slots);
			free(slot_stk);
			bw_close(ctx);
			return 1;
		}
		if (bw_tx_window_init(&txw, tx_use) != 0) {
			fprintf(stderr, "malloc tx window\n");
			free(wrs);
			free(sges);
			free(batch_slots);
			free(slot_stk);
			bw_close(ctx);
			return 1;
		}
		for (si = 0; si < tx_use; si++)
			slot_stk[si] = tx_use - 1 - si;

		bw_drain_cq(ctx->cq_send);
		bw_drain_cq(ctx->cq_recv);

		gettimeofday(&t0, NULL);
		last_progress = bw_now_usec();
		last_report = last_progress;
		while (polled < n_msgs || outstanding > 0) {
			while (outstanding < tx_use && sent < n_msgs) {
				int batch = tx_use - outstanding;
				int k;
				uint64_t remain = n_msgs - sent;

				if (batch > sp)
					batch = sp;
				if (batch > batch_cap)
					batch = batch_cap;
				if ((uint64_t)batch > remain)
					batch = (int)remain;
				if (batch <= 0) {
					fprintf(stderr,
						"internal: invalid send batch (batch=%d outstanding=%d sent=%" PRIu64 " polled=%" PRIu64 " sp=%d)\n",
						batch, outstanding, sent, polled, sp);
					bw_tx_window_fini(&txw);
					free(wrs);
					free(sges);
					free(batch_slots);
					free(slot_stk);
					bw_close(ctx);
					return 1;
				}

				for (k = 0; k < batch; k++) {
					if (sp <= 0) {
						fprintf(stderr,
							"internal: slot stack underflow (outstanding=%d sent=%" PRIu64 " polled=%" PRIu64 ")\n",
						outstanding, sent, polled);
						bw_tx_window_fini(&txw);
						free(wrs);
						free(sges);
						free(batch_slots);
						free(slot_stk);
						bw_close(ctx);
						return 1;
					}
					batch_slots[k] = slot_stk[--sp];
				}

				if (bw_post_batch(ctx, MODE_SEND, batch_slots, batch, sent,
						  n_msgs, outstanding, tx_use,
						  signal_every, 0, 0, sges,
						  wrs)) {
					fprintf(stderr, "post_send\n");
					bw_tx_window_fini(&txw);
					free(wrs);
					free(sges);
					free(batch_slots);
					free(slot_stk);
					bw_close(ctx);
					return 1;
				}

				for (k = 0; k < batch; k++) {
					if (bw_tx_window_push(&txw, batch_slots[k]) != 0) {
						fprintf(stderr, "tx window push\n");
						bw_tx_window_fini(&txw);
						free(wrs);
						free(sges);
						free(batch_slots);
						free(slot_stk);
						bw_close(ctx);
						return 1;
					}
				}

				outstanding += batch;
				sent += (uint64_t)batch;
			}

			{
				struct ibv_wc wc[32];
				int ne;
				int j;

				ne = ibv_poll_cq(ctx->cq_send, 32, wc);
				if (ne == 0 && outstanding > 0)
					ne = ibv_poll_cq(ctx->cq_recv, 32, wc);
				if (ne < 0) {
					fprintf(stderr, "poll_cq\n");
					bw_tx_window_fini(&txw);
					free(wrs);
					free(sges);
					free(batch_slots);
					free(slot_stk);
					bw_close(ctx);
					return 1;
				}
				if (ne == 0) {
					if (outstanding > 0) {
						uint64_t now = bw_now_usec();

						if (now - last_report >= BW_STALL_REPORT_USEC) {
							fprintf(stderr,
								"client wait progress: sent=%" PRIu64 "/%" PRIu64 " polled=%" PRIu64 " outstanding=%d stray=%" PRIu64 " idle_us=%" PRIu64 "\n",
								sent, n_msgs, polled, outstanding,
								stray_scq, now - last_progress);
							last_report = now;
						}
						if (now - last_progress >= BW_STALL_ABORT_USEC) {
							fprintf(stderr,
								"client stalled: sent=%" PRIu64 "/%" PRIu64 " polled=%" PRIu64 " outstanding=%d stray=%" PRIu64 " idle_us=%" PRIu64 "\n",
								sent, n_msgs, polled, outstanding,
								stray_scq, now - last_progress);
							bw_tx_window_fini(&txw);
							free(wrs);
							free(sges);
							free(batch_slots);
							free(slot_stk);
							bw_close(ctx);
							return 1;
						}
						sched_yield();
					}
					continue;
				}

				for (j = 0; j < ne; j++) {
					if (wc[j].status != IBV_WC_SUCCESS) {
						fprintf(stderr,
							"wc %s (opcode %u wr_id=0x%" PRIx64 ")\n",
							ibv_wc_status_str(wc[j].status),
							wc[j].opcode, wc[j].wr_id);
						bw_tx_window_fini(&txw);
						free(wrs);
						free(sges);
						free(batch_slots);
						free(slot_stk);
						bw_close(ctx);
						return 1;
					}
					if (!wr_id_is_send(wc[j].wr_id)) {
						if (++stray_scq > n_msgs * 8ull + 4096ull) {
							fprintf(stderr,
								"too many stray WCs on send CQ (%" PRIu64 ")\n",
								stray_scq);
							bw_tx_window_fini(&txw);
							free(wrs);
							free(sges);
							free(batch_slots);
							free(slot_stk);
							bw_close(ctx);
							return 1;
						}
						if (stray_scq <= 16ull)
							fprintf(stderr,
								"note: ignoring stray WC on send CQ (opcode %u wr_id=0x%" PRIx64 ")\n",
								wc[j].opcode, wc[j].wr_id);
						continue;
					}

					{
						int slot = send_slot_from_wr_id(wc[j].wr_id);
						int reclaimed;

						if (slot < 0 || slot >= tx_use) {
							fprintf(stderr,
								"send wc bad slot %d wr_id=0x%" PRIx64 "\n",
								slot, wc[j].wr_id);
							bw_tx_window_fini(&txw);
							free(wrs);
							free(sges);
							free(batch_slots);
							free(slot_stk);
							bw_close(ctx);
							return 1;
						}

						reclaimed = bw_tx_window_complete(&txw, slot,
										  slot_stk, &sp,
										  tx_use);
						if (reclaimed <= 0) {
							fprintf(stderr,
								"tx window complete failed slot %d wr_id=0x%" PRIx64 "\n",
								slot, wc[j].wr_id);
							bw_tx_window_fini(&txw);
							free(wrs);
							free(sges);
							free(batch_slots);
							free(slot_stk);
							bw_close(ctx);
							return 1;
						}
						if (reclaimed > outstanding) {
							fprintf(stderr,
								"tx window reclaimed %d > outstanding %d\n",
								reclaimed, outstanding);
							bw_tx_window_fini(&txw);
							free(wrs);
							free(sges);
							free(batch_slots);
							free(slot_stk);
							bw_close(ctx);
							return 1;
						}
						if (sp > tx_use) {
							fprintf(stderr,
								"internal: send slot stack overflow\n");
							bw_tx_window_fini(&txw);
							free(wrs);
							free(sges);
							free(batch_slots);
							free(slot_stk);
							bw_close(ctx);
							return 1;
						}

						outstanding -= reclaimed;
						polled += (uint64_t)reclaimed;
						last_progress = bw_now_usec();
					}
				}
			}
		}

		gettimeofday(&t1, NULL);
		bw_tx_window_fini(&txw);
		free(wrs);
		free(sges);
		free(batch_slots);
		free(slot_stk);
		double usec = (t1.tv_sec - t0.tv_sec) * 1e6 +
			      (t1.tv_usec - t0.tv_usec);
		double bytes = (double)size * (double)n_msgs;
		printf("client send %" PRIu64 " msgs size %zu depth %d: %.2f MB/s  %.2f Gbit/s\n",
		       n_msgs, size, tx_use, bytes / usec,
		       bytes * 8.0 / usec / 1000.0);
	} else {
		uint64_t remote_addr = 0;
		uint32_t remote_rkey = 0;
		uint64_t sent = 0, polled = 0;
		uint64_t stray_scq = 0;
		int outstanding = 0;
		int batch_cap =
			(int)((post_list > (unsigned int)tx_use) ? (unsigned int)tx_use :
								     post_list);
		struct bw_tx_window txw;
		int *slot_stk = malloc((size_t)tx_use * sizeof *slot_stk);
		int *batch_slots = malloc((size_t)batch_cap * sizeof *batch_slots);
		struct ibv_sge *sges = calloc((size_t)batch_cap, sizeof(*sges));
		struct ibv_send_wr *wrs = calloc((size_t)batch_cap, sizeof(*wrs));
		int sp = tx_use;
		int si;
		int msock = tcp_write_meta_channel(host, tcp_port + 1, false,
						     &remote_addr, &remote_rkey);

		if (msock < 0) {
			fprintf(stderr, "write meta connect failed\n");
			bw_close(ctx);
			return 1;
		}
		if (!slot_stk || !batch_slots || !sges || !wrs) {
			fprintf(stderr, "malloc write batch state\n");
			free(wrs);
			free(sges);
			free(batch_slots);
			free(slot_stk);
			close(msock);
			bw_close(ctx);
			return 1;
		}
		if (bw_tx_window_init(&txw, tx_use) != 0) {
			fprintf(stderr, "malloc tx window\n");
			free(wrs);
			free(sges);
			free(batch_slots);
			free(slot_stk);
			close(msock);
			bw_close(ctx);
			return 1;
		}
		for (si = 0; si < tx_use; si++)
			slot_stk[si] = tx_use - 1 - si;

		bw_drain_cq(ctx->cq_send);
		bw_drain_cq(ctx->cq_recv);

		gettimeofday(&t0, NULL);
		while (polled < n_msgs || outstanding > 0) {
			while (outstanding < tx_use && sent < n_msgs) {
				int batch = tx_use - outstanding;
				int k;
				uint64_t remain = n_msgs - sent;

				if (batch > sp)
					batch = sp;
				if (batch > batch_cap)
					batch = batch_cap;
				if ((uint64_t)batch > remain)
					batch = (int)remain;
				if (batch <= 0) {
					fprintf(stderr, "internal: invalid write batch\n");
					bw_tx_window_fini(&txw);
					free(wrs);
					free(sges);
					free(batch_slots);
					free(slot_stk);
					close(msock);
					bw_close(ctx);
					return 1;
				}

				for (k = 0; k < batch; k++) {
					if (sp <= 0) {
						fprintf(stderr,
							"internal: write slot stack underflow\n");
						bw_tx_window_fini(&txw);
						free(wrs);
						free(sges);
						free(batch_slots);
						free(slot_stk);
						close(msock);
						bw_close(ctx);
						return 1;
					}
					batch_slots[k] = slot_stk[--sp];
				}

				if (bw_post_batch(ctx, MODE_WRITE, batch_slots, batch, sent,
						  n_msgs, outstanding, tx_use,
						  signal_every, remote_addr,
						  remote_rkey, sges, wrs)) {
					fprintf(stderr, "post_write\n");
					bw_tx_window_fini(&txw);
					free(wrs);
					free(sges);
					free(batch_slots);
					free(slot_stk);
					close(msock);
					bw_close(ctx);
					return 1;
				}

				for (k = 0; k < batch; k++) {
					if (bw_tx_window_push(&txw, batch_slots[k]) != 0) {
						fprintf(stderr, "tx window push\n");
						bw_tx_window_fini(&txw);
						free(wrs);
						free(sges);
						free(batch_slots);
						free(slot_stk);
						close(msock);
						bw_close(ctx);
						return 1;
					}
				}

				outstanding += batch;
				sent += (uint64_t)batch;
			}

			{
				struct ibv_wc wc[32];
				int ne;
				int j;

				ne = ibv_poll_cq(ctx->cq_send, 32, wc);
				if (ne == 0 && outstanding > 0)
					ne = ibv_poll_cq(ctx->cq_recv, 32, wc);
				if (ne < 0) {
					bw_tx_window_fini(&txw);
					free(wrs);
					free(sges);
					free(batch_slots);
					free(slot_stk);
					close(msock);
					bw_close(ctx);
					return 1;
				}
				if (ne == 0) {
					if (outstanding > 0)
						sched_yield();
					continue;
				}

				for (j = 0; j < ne; j++) {
					if (wc[j].status != IBV_WC_SUCCESS) {
							fprintf(stderr, "wc %s (opcode %u)\n",
							ibv_wc_status_str(wc[j].status),
							wc[j].opcode);
						bw_tx_window_fini(&txw);
						free(wrs);
						free(sges);
						free(batch_slots);
						free(slot_stk);
						close(msock);
						bw_close(ctx);
						return 1;
					}
					if (!wr_id_is_write(wc[j].wr_id)) {
						if (++stray_scq > n_msgs * 8ull + 4096ull) {
							fprintf(stderr,
								"too many stray WCs on send CQ (%" PRIu64 ")\n",
								stray_scq);
							bw_tx_window_fini(&txw);
							free(wrs);
							free(sges);
							free(batch_slots);
							free(slot_stk);
							close(msock);
							bw_close(ctx);
							return 1;
						}
						if (stray_scq <= 16ull)
							fprintf(stderr,
								"note: ignoring stray WC on send CQ (opcode %u wr_id=0x%" PRIx64 ")\n",
								wc[j].opcode, wc[j].wr_id);
						continue;
					}

					{
						int slot = write_slot_from_wr_id(wc[j].wr_id);
						int reclaimed;

						if (slot < 0 || slot >= tx_use) {
							fprintf(stderr, "write wc bad slot %d\n",
								slot);
							bw_tx_window_fini(&txw);
							free(wrs);
							free(sges);
							free(batch_slots);
							free(slot_stk);
							close(msock);
							bw_close(ctx);
							return 1;
						}

						reclaimed = bw_tx_window_complete(&txw, slot,
										  slot_stk, &sp,
										  tx_use);
						if (reclaimed <= 0) {
							fprintf(stderr,
								"tx window complete failed slot %d\n",
								slot);
							bw_tx_window_fini(&txw);
							free(wrs);
							free(sges);
							free(batch_slots);
							free(slot_stk);
							close(msock);
							bw_close(ctx);
							return 1;
						}
						if (reclaimed > outstanding) {
							fprintf(stderr,
								"tx window reclaimed %d > outstanding %d\n",
								reclaimed, outstanding);
							bw_tx_window_fini(&txw);
							free(wrs);
							free(sges);
							free(batch_slots);
							free(slot_stk);
							close(msock);
							bw_close(ctx);
							return 1;
						}
						if (sp > tx_use) {
							fprintf(stderr,
								"internal: write slot stack overflow\n");
							bw_tx_window_fini(&txw);
							free(wrs);
							free(sges);
							free(batch_slots);
							free(slot_stk);
							close(msock);
							bw_close(ctx);
							return 1;
						}

						outstanding -= reclaimed;
						polled += (uint64_t)reclaimed;
					}
				}
			}
		}

		gettimeofday(&t1, NULL);
		bw_tx_window_fini(&txw);
		free(wrs);
		free(sges);
		free(batch_slots);
		free(slot_stk);
		double usec = (t1.tv_sec - t0.tv_sec) * 1e6 +
			      (t1.tv_usec - t0.tv_usec);
		double bytes = (double)size * (double)n_msgs;
		printf("client write %" PRIu64 " msgs: %.2f MB/s  %.2f Gbit/s\n",
		       n_msgs, bytes / usec, bytes * 8.0 / usec / 1000.0);
		uint64_t done = n_msgs;
		if (write(msock, &done, sizeof done) != sizeof done)
			perror("write done sync");
		close(msock);
	}

	bw_close(ctx);
	return 0;
}

int main(int argc, char **argv)
{
	const char *ib_devname = NULL;
	const char *server_host = NULL;
	bool listen = false;
	int ib_port = 1;
	int gidx = -1;
	size_t size = 4096;
	uint64_t n_msgs = 100000;
	int tx_depth = 64;
	int rx_depth = 512;
	unsigned int signal_every = BW_SIGNAL_EVERY_DEFAULT;
	unsigned int post_list = BW_POSTLIST_DEFAULT;
	int tcp_port = 18516;
	enum ibv_mtu mtu = IBV_MTU_1024;
	enum bw_mode mode = MODE_SEND;
	struct ibv_device **list;
	struct ibv_device *dev;

	static struct option lo[] = {{"listen", no_argument, NULL, 'L'},
				       {"signal-every", required_argument, NULL, 'S'},
				       {"post-list", required_argument, NULL, 'B'},
				       {"help", no_argument, NULL, 'h'},
				       {NULL, 0, NULL, 0}};
	int c;

	while ((c = getopt_long(argc, argv, "d:i:g:s:n:q:S:B:p:m:M:Lh", lo,
				NULL)) != -1) {
		switch (c) {
		case 'd':
			ib_devname = optarg;
			break;
		case 'i':
			ib_port = atoi(optarg);
			break;
		case 'g':
			gidx = atoi(optarg);
			break;
		case 's':
			size = (size_t)strtoul(optarg, NULL, 0);
			break;
		case 'n':
			n_msgs = strtoull(optarg, NULL, 0);
			break;
		case 'q':
			tx_depth = atoi(optarg);
			break;
		case 'S':
			signal_every = (unsigned int)strtoul(optarg, NULL, 0);
			break;
		case 'B':
			post_list = (unsigned int)strtoul(optarg, NULL, 0);
			break;
		case 'p':
			tcp_port = atoi(optarg);
			break;
		case 'm':
			mtu = pp_mtu_to_enum(atoi(optarg));
			if (!mtu) {
				usage(argv[0]);
				return 1;
			}
			break;
		case 'M':
			if (!strcmp(optarg, "write"))
				mode = MODE_WRITE;
			else if (!strcmp(optarg, "send"))
				mode = MODE_SEND;
			else {
				usage(argv[0]);
				return 1;
			}
			break;
		case 'L':
			listen = true;
			break;
		case 'h':
			usage(argv[0]);
			return 0;
		default:
			usage(argv[0]);
			return 1;
		}
	}

	if (gidx < 0) {
		fprintf(stderr, "GID index (-g) is required for RoCE/vRDMA\n");
		return 1;
	}
	if (optind < argc)
		server_host = argv[optind];

	if (!listen && !server_host) {
		usage(argv[0]);
		return 1;
	}
	if (listen && server_host) {
		fprintf(stderr, "use either --listen or <host>\n");
		return 1;
	}
	if (signal_every == 0) {
		fprintf(stderr, "signal-every must be >= 1\n");
		return 1;
	}
	if (post_list == 0) {
		fprintf(stderr, "post-list must be >= 1\n");
		return 1;
	}

	srand48(getpid() ^ time(NULL));

	fprintf(stderr,
		"ibv_vrdma_bw: build %s %s (prepost RQ + stall diagnostics, signal-every=%u post-list=%u)\n",
		__DATE__, __TIME__, signal_every, post_list);

	list = ibv_get_device_list(NULL);
	if (!list || !list[0]) {
		fprintf(stderr, "no IB device\n");
		return 1;
	}
	dev = list[0];
	if (ib_devname) {
		int i;
		for (i = 0; list[i]; i++)
			if (!strcmp(ibv_get_device_name(list[i]), ib_devname))
				break;
		dev = list[i];
		if (!dev) {
			fprintf(stderr, "device %s not found\n", ib_devname);
			ibv_free_device_list(list);
			return 1;
		}
	}

	int ret;
	int recv_ring = rx_depth;

	/* Listener: recv ring must cover at least the client's pipeline (-q). */
	if (listen && tx_depth > recv_ring)
		recv_ring = tx_depth;

	if (listen)
		ret = run_server(mode, dev, ib_port, gidx, size, n_msgs,
				 recv_ring, tcp_port, mtu);
	else
		ret = run_client(mode, server_host, dev, ib_port, gidx, size,
				 n_msgs, tx_depth, signal_every, post_list,
				 tcp_port, mtu);

	ibv_free_device_list(list);
	return ret;
}
