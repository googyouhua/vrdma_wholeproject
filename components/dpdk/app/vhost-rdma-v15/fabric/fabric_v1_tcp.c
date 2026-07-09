/* SPDX-License-Identifier: BSD-3-Clause */

#include "../rdma_common.h"
#include "fabric.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/uio.h>
#include <linux/errqueue.h>

#include <rte_cycles.h>
#include <rte_log.h>
#include <rte_malloc.h>

int vrdma_fabric_v1_init(const struct vrdma_fabric_cfg *cfg);
void vrdma_fabric_v1_fini(void);
int vrdma_fabric_v1_publish_mem(int backend_id, const struct vrdma_mem_table *mem);
int vrdma_fabric_v1_register_backend(int backend_id, const uint8_t *gid, int gid_len);
void vrdma_fabric_v1_register_qp(struct vrdma_dev *dev, uint32_t qpn);
void vrdma_fabric_v1_unregister_qp(uint32_t qpn);
int vrdma_fabric_v1_poll(void);
int vrdma_fabric_v1_send_wr(int dst_backend, const struct vrdma_fabric_wr_msg *wr,
			    const void *data, uint32_t data_len, uint64_t req_id);
int vrdma_fabric_v1_send_wr_direct(int dst_backend,
				   const struct vrdma_fabric_wr_msg *wr,
				   const struct iovec *payload_iov,
				   int payload_iovcnt, uint32_t data_len,
				   uint64_t req_id);
int vrdma_fabric_v1_flush_tx(void);
int vrdma_fabric_v1_send_resp(int dst_backend, uint64_t req_id, uint32_t status,
			      const void *data, uint32_t data_len);
int vrdma_fabric_v1_send_resp_direct(int dst_backend, uint64_t req_id,
				     uint32_t status,
				     const struct iovec *payload_iov,
				     int payload_iovcnt, uint32_t data_len);
int vrdma_fabric_v1_request_sync(const char *reason, uint32_t qpn,
				 uint32_t remote_qpn, const uint8_t *gid);
struct vrdma_fabric_peer *vrdma_fabric_v1_lookup_qp(uint32_t qpn);
const struct vrdma_fabric_peer *vrdma_fabric_v1_lookup_remote_qp(uint32_t qpn);
int vrdma_fabric_v1_lookup_remote_backend_hint(uint32_t qpn);
int vrdma_fabric_v1_get_backend_id(void);
int vrdma_fabric_v1_register_gid(int backend_id, const uint8_t *gid, int gid_len);
int vrdma_fabric_v1_unregister_gid(int backend_id, const uint8_t *gid, int gid_len);
int vrdma_fabric_v1_route_gid(const uint8_t *gid, int gid_len);
int vrdma_fabric_v1_backend_gid_count(int backend_id);
enum vrdma_fabric_transport vrdma_fabric_v1_get_transport(void);
bool vrdma_fabric_v1_remote_mem_fast_path_capable(void);
int vrdma_fabric_v1_register_mr(int backend_id, const struct vrdma_mr *mr);
int vrdma_fabric_v1_unregister_mr(int backend_id, uint32_t rkey);
const struct vrdma_mem_table *vrdma_fabric_v1_get_remote_mem(int backend_id);
const struct vrdma_remote_mr *vrdma_fabric_v1_get_remote_mr(int backend_id,
							    uint32_t rkey);
const struct vrdma_fabric_ops *vrdma_fabric_v1_tcp_ops(void);

RTE_LOG_REGISTER_SUFFIX(vrdma_fabric_logtype, vrdma_fabric, INFO);
#define RTE_LOGTYPE_VRDMA_FABRIC vrdma_fabric_logtype

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT 0
#endif
#ifndef MSG_MORE
#define MSG_MORE 0
#endif
#ifndef MSG_ZEROCOPY
#define MSG_ZEROCOPY 0x4000000
#endif
#ifndef SO_ZEROCOPY
#define SO_ZEROCOPY 60
#endif
#ifndef SCM_ZEROCOPY
#define SCM_ZEROCOPY 61
#endif
#ifndef SO_EE_ORIGIN_ZEROCOPY
#define SO_EE_ORIGIN_ZEROCOPY 5
#endif
#define FABRIC_TCP_ZC_DRAIN_MAX 64
#ifndef SO_SNDBUFFORCE
#define SO_SNDBUFFORCE 32
#endif
#ifndef SO_RCVBUFFORCE
#define SO_RCVBUFFORCE 33
#endif

#define VRDMA_FABRIC_MAX_BACKENDS 64
#define VRDMA_FABRIC_MAX_MSG (sizeof(struct vrdma_fabric_msg_hdr) + \
			      sizeof(struct vrdma_fabric_wr_msg) + \
			      VRDMA_FABRIC_MAX_DATA)
#define VRDMA_FABRIC_RESP_BATCH_MAX 64
#define VRDMA_FABRIC_WR_BATCH_MAX 256
#define VRDMA_FABRIC_WR_BATCH_DEFAULT 256
#define VRDMA_FABRIC_WR_BATCH_TINY_DEFAULT 256
#define VRDMA_FABRIC_WR_BATCH_SMALL_DEFAULT 256
#define VRDMA_FABRIC_WR_BATCH_LARGE_DEFAULT 256
#define VRDMA_FABRIC_WR_BATCH_COPY_MAX_DEFAULT 16384
#define VRDMA_FABRIC_WR_BATCH_COPY_MAX_LIMIT 16384
#define VRDMA_FABRIC_RESP_DATA_BATCH_MAX_DEFAULT 16384
/*
 * Keep latency-sensitive small WRs independent from throughput knobs.
 * Large/medium tuning may change VRDMA_WR_BATCH_COPY_MAX or direct-RX
 * thresholds, but payloads up to this size stay in the small-packet class.
 */
#define VRDMA_FABRIC_TINY_PKT_MAX_DEFAULT 512
#define VRDMA_FABRIC_SMALL_PKT_MAX_DEFAULT 1500
#define VRDMA_FABRIC_LARGE_PKT_MIN_DEFAULT 8192
#define VRDMA_FABRIC_WR_BATCH_MSG_MAX \
	(sizeof(struct vrdma_fabric_msg_hdr) + \
	 sizeof(struct vrdma_fabric_wr_msg) + \
	 VRDMA_FABRIC_WR_BATCH_COPY_MAX_LIMIT)
#define VRDMA_FABRIC_WR_BATCH_BUF_SIZE \
	(VRDMA_FABRIC_WR_BATCH_MAX * VRDMA_FABRIC_WR_BATCH_MSG_MAX)
#define VRDMA_FABRIC_TXQ_DEPTH 256
#define VRDMA_FABRIC_TXQ_DRAIN_BATCH_MAX 64
#define VRDMA_FABRIC_TXQ_DRAIN_BATCH_DEFAULT 32
#define VRDMA_FABRIC_TXQ_SLOT_SIZE (256 * 1024)
#define VRDMA_FABRIC_ASYNC_TX_COPY_MAX_DEFAULT 8192
#define VRDMA_FABRIC_ASYNC_TX_WR_BATCH_COPY_MAX_DEFAULT \
	VRDMA_FABRIC_TXQ_SLOT_SIZE
#define VRDMA_FABRIC_RESP_DIRECT_SEND_MIN_DEFAULT 0
#define VRDMA_FABRIC_RESP_DATA_SYNC_FLUSH_MAX_DEFAULT 0
#define VRDMA_FABRIC_RESP_BATCH_SYNC_SEND_MAX_DEFAULT 2048
#define VRDMA_FABRIC_TCP_SEND_IOV_MAX \
	((2 + VRDMA_FABRIC_IOV_MAX) > VRDMA_FABRIC_TXQ_DRAIN_BATCH_MAX ? \
	 (2 + VRDMA_FABRIC_IOV_MAX) : VRDMA_FABRIC_TXQ_DRAIN_BATCH_MAX)
#define VRDMA_TCP_DEFAULT_BUF_SIZE (16 * 1024 * 1024)
#define VRDMA_TCP_NOTSENT_LOWAT_DEFAULT 16384
#define VRDMA_TCP_ZEROCOPY_DEFAULT_MIN (32 * 1024)
#define VRDMA_FABRIC_DIRECT_RX_IOV_MAX VRDMA_FABRIC_IOV_MAX
#define VRDMA_FABRIC_DIRECT_RX_BATCH_DEFAULT 8
#define VRDMA_FABRIC_DIRECT_RX_BATCH_MAX 128
#define VRDMA_FABRIC_DIRECT_RX_SKIP_MAX 32
#define VRDMA_FABRIC_RX_EMPTY_SKIP_MAX 1024
#define VRDMA_FABRIC_RX_EMPTY_SKIP_DEFAULT 8
#define VRDMA_FABRIC_CHANNELS_DEFAULT 1
#define VRDMA_FABRIC_CHANNELS_MAX 8
#define VRDMA_FABRIC_MSG_FLAG_CHANNEL_MASK 0xffu
#define VRDMA_FABRIC_RESP_ROUTE_SIZE 4096
/*
 * 32K WRITE is faster on the normal stream-RX path in the dual-host TCP setup:
 * it amortizes recv/copy better than one direct readv per WR. Keep direct-RX
 * for 64K+ where avoiding the extra payload copy wins consistently.
 */
#define VRDMA_FABRIC_DIRECT_RX_MIN_DEFAULT 65536

enum vrdma_fabric_wr_batch_class {
	VRDMA_FABRIC_WR_BATCH_NONE = 0,
	VRDMA_FABRIC_WR_BATCH_TINY,
	VRDMA_FABRIC_WR_BATCH_SMALL,
	VRDMA_FABRIC_WR_BATCH_MEDIUM,
	VRDMA_FABRIC_WR_BATCH_LARGE,
};

static uint32_t fabric_tiny_pkt_max(void);
static uint32_t fabric_small_pkt_max(void);
static bool fabric_is_tcp(void);

static struct vrdma_fabric_peer *peer_table[VRDMA_MAX_QP];
static struct vrdma_fabric_peer *peer_remote_table[VRDMA_MAX_QP];
static uint64_t local_qp_gen[VRDMA_MAX_QP];
static int remote_qpn_backend_hint[VRDMA_MAX_QP];

struct vrdma_fabric_gid_route {
	int backend_id;
	uint8_t gid[16];
	bool valid;
};

struct vrdma_fabric_remote {
	int backend_id;
	struct vrdma_mem_table mem;
	void *maps[RTE_VHOST_MEMORY_MAX_NREGIONS];
	size_t map_len[RTE_VHOST_MEMORY_MAX_NREGIONS];
	struct vrdma_remote_mr *mrs[VRDMA_MAX_MR];
};

struct vrdma_fabric_client {
	int fd;
	int backend_id;
	uint8_t rx_buf[VRDMA_FABRIC_MAX_MSG * 2];
	size_t rx_len;
	uint8_t resp_batch[VRDMA_FABRIC_RESP_BATCH_MAX *
			   (sizeof(struct vrdma_fabric_msg_hdr) +
			    sizeof(struct vrdma_fabric_resp_msg))];
	size_t resp_batch_len;
	uint32_t resp_batch_count;
	uint8_t wr_batch[VRDMA_FABRIC_WR_BATCH_BUF_SIZE];
	size_t wr_batch_len;
	uint32_t wr_batch_count;
	enum vrdma_fabric_wr_batch_class wr_batch_class;
	bool wr_batch_sync_flush;
	uint32_t channel_id;
	uint32_t direct_rx_skip;
	uint32_t rx_empty_skip;
};

struct vrdma_fabric_channel {
	int fd;
	uint32_t channel_id;
	uint8_t rx_buf[VRDMA_FABRIC_MAX_MSG * 2];
	size_t rx_len;
	uint8_t resp_batch[VRDMA_FABRIC_RESP_BATCH_MAX *
			   (sizeof(struct vrdma_fabric_msg_hdr) +
			    sizeof(struct vrdma_fabric_resp_msg))];
	size_t resp_batch_len;
	uint32_t resp_batch_count;
	uint8_t wr_batch[VRDMA_FABRIC_WR_BATCH_BUF_SIZE];
	size_t wr_batch_len;
	uint32_t wr_batch_count;
	enum vrdma_fabric_wr_batch_class wr_batch_class;
	bool wr_batch_sync_flush;
	uint32_t direct_rx_skip;
	uint32_t rx_empty_skip;
};

struct vrdma_fabric_resp_route {
	uint64_t req_id;
	int backend_id;
	int fd;
	bool valid;
};

struct vrdma_fabric_tx_entry {
	int fd;
	size_t len;
};

struct vrdma_fabric_tx_queue {
	struct vrdma_fabric_tx_entry entries[VRDMA_FABRIC_TXQ_DEPTH];
	uint8_t *bufs;
	uint16_t head;
	uint16_t tail;
	uint16_t count;
	bool failed;
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t cond;
	bool thread_started;
	bool stop;
	uint64_t gen;
	uint32_t queue_id;
};

static struct vrdma_fabric_client fabric_clients[VRDMA_FABRIC_MAX_BACKENDS];
static struct vrdma_fabric_channel fabric_channels[VRDMA_FABRIC_CHANNELS_MAX];
static struct vrdma_fabric_resp_route fabric_resp_routes[VRDMA_FABRIC_RESP_ROUTE_SIZE];
static struct vrdma_fabric_gid_route gid_routes[VRDMA_FABRIC_MAX_BACKENDS * VRDMA_MAX_GID];
static struct vrdma_fabric_remote remote_backends[VRDMA_FABRIC_MAX_BACKENDS];
static int fabric_sock = -1;
static int fabric_listen = -1;
static bool fabric_is_broker;
static int fabric_backend_id = -1;
static uint32_t fabric_channel_num = VRDMA_FABRIC_CHANNELS_DEFAULT;
static enum vrdma_fabric_transport fabric_transport = VRDMA_FABRIC_TRANSPORT_NONE;
static char fabric_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
static char fabric_remote_endpoint[256];
static uint64_t fabric_qp_epoch = 1;
static bool fabric_resp_batch_flushing;
static bool fabric_wr_batch_flushing;
static uint64_t fabric_next_retry_ns;
static struct vrdma_fabric_tx_queue fabric_txqs[VRDMA_FABRIC_CHANNELS_MAX];
static bool fabric_txqs_initialized;

enum vrdma_fabric_profile_slot {
	VRDMA_FABRIC_PROF_SEND_IOV,
	VRDMA_FABRIC_PROF_STREAM_RX,
	VRDMA_FABRIC_PROF_STREAM_RECV,
	VRDMA_FABRIC_PROF_STREAM_TAIL_FLUSH,
	VRDMA_FABRIC_PROF_STREAM_PARSE,
	VRDMA_FABRIC_PROF_STREAM_CQ_FLUSH,
	VRDMA_FABRIC_PROF_STREAM_WR_FLUSH,
	VRDMA_FABRIC_PROF_STREAM_RESP_FLUSH,
	VRDMA_FABRIC_PROF_HANDLE_PAYLOAD,
	VRDMA_FABRIC_PROF_DATA_BATCH_QUEUE,
	VRDMA_FABRIC_PROF_TXQ_ENQUEUE,
	VRDMA_FABRIC_PROF_MAX,
};

enum vrdma_fabric_profile_counter_slot {
	VRDMA_FABRIC_CNT_WR_FLUSH_GENERIC,
	VRDMA_FABRIC_CNT_WR_FLUSH_FULL,
	VRDMA_FABRIC_CNT_WR_FLUSH_CLASS,
	VRDMA_FABRIC_CNT_WR_FLUSH_EXPLICIT,
	VRDMA_FABRIC_CNT_WR_FLUSH_STREAM,
	VRDMA_FABRIC_CNT_WR_FLUSH_ORDER,
	VRDMA_FABRIC_CNT_WR_FLUSH_ORDINARY,
	VRDMA_FABRIC_CNT_RESP_FLUSH_GENERIC,
	VRDMA_FABRIC_CNT_RESP_FLUSH_FULL,
	VRDMA_FABRIC_CNT_RESP_FLUSH_STREAM,
	VRDMA_FABRIC_CNT_RESP_FLUSH_ORDER,
	VRDMA_FABRIC_CNT_RESP_FLUSH_ORDINARY,
	VRDMA_FABRIC_CNT_RESP_FLUSH_DIRECT_RX,
	VRDMA_FABRIC_CNT_STREAM_RX_BATCH,
	VRDMA_FABRIC_CNT_STREAM_RX_DIRECT_BATCH,
	VRDMA_FABRIC_CNT_STREAM_RX_RECV_OK,
	VRDMA_FABRIC_CNT_STREAM_RX_RECV_BATCH,
	VRDMA_FABRIC_CNT_STREAM_RX_RECV_EAGAIN,
	VRDMA_FABRIC_CNT_STREAM_RX_RECV_EINTR,
	VRDMA_FABRIC_CNT_STREAM_RX_RECV_ERR,
	VRDMA_FABRIC_CNT_STREAM_RX_EMPTY,
	VRDMA_FABRIC_CNT_STREAM_RX_PARTIAL,
	VRDMA_FABRIC_CNT_STREAM_RX_SKIP,
	VRDMA_FABRIC_CNT_DIRECT_RX_NO_PREFIX,
	VRDMA_FABRIC_CNT_DIRECT_RX_BELOW_PROBE,
	VRDMA_FABRIC_CNT_DIRECT_RX_NOT_WR,
	VRDMA_FABRIC_CNT_DIRECT_RX_BROKER_SKIP,
	VRDMA_FABRIC_CNT_DIRECT_RX_SIZE_SKIP,
	VRDMA_FABRIC_CNT_DIRECT_RX_INCOMPLETE,
	VRDMA_FABRIC_CNT_DIRECT_RX_NO_IOV,
	VRDMA_FABRIC_CNT_DIRECT_RX_HIT,
	VRDMA_FABRIC_CNT_DIRECT_RESP_RX_NOT_RESP,
	VRDMA_FABRIC_CNT_DIRECT_RESP_RX_SIZE_SKIP,
	VRDMA_FABRIC_CNT_DIRECT_RESP_RX_INCOMPLETE,
	VRDMA_FABRIC_CNT_DIRECT_RESP_RX_NO_IOV,
	VRDMA_FABRIC_CNT_DIRECT_RESP_RX_HIT,
	VRDMA_FABRIC_CNT_TXQ_ENQUEUE,
	VRDMA_FABRIC_CNT_TXQ_EAGAIN,
	VRDMA_FABRIC_CNT_TXQ_DRAIN,
	VRDMA_FABRIC_CNT_TXQ_SYNC_FALLBACK,
	VRDMA_FABRIC_CNT_MAX,
};

enum vrdma_fabric_flush_reason {
	VRDMA_FABRIC_FLUSH_GENERIC,
	VRDMA_FABRIC_FLUSH_FULL,
	VRDMA_FABRIC_FLUSH_CLASS_CHANGE,
	VRDMA_FABRIC_FLUSH_EXPLICIT,
	VRDMA_FABRIC_FLUSH_STREAM_RX,
	VRDMA_FABRIC_FLUSH_RESP_ORDER,
	VRDMA_FABRIC_FLUSH_ORDINARY_SEND,
	VRDMA_FABRIC_FLUSH_DIRECT_RX_RESP,
	VRDMA_FABRIC_FLUSH_SYNC_CHANGE,
};

struct vrdma_fabric_profile_stat {
	uint64_t count;
	uint64_t cycles;
	uint64_t bytes;
	uint64_t aux0;
	uint64_t aux1;
};

static struct vrdma_fabric_profile_stat fabric_profile_stats[VRDMA_FABRIC_PROF_MAX];
static struct vrdma_fabric_profile_stat fabric_profile_counters[VRDMA_FABRIC_CNT_MAX];

static const char *
fabric_profile_name(enum vrdma_fabric_profile_slot slot)
{
	switch (slot) {
	case VRDMA_FABRIC_PROF_SEND_IOV:
		return "send_iov";
	case VRDMA_FABRIC_PROF_STREAM_RX:
		return "stream_rx";
	case VRDMA_FABRIC_PROF_STREAM_RECV:
		return "stream_recv";
	case VRDMA_FABRIC_PROF_STREAM_TAIL_FLUSH:
		return "stream_tail_flush";
	case VRDMA_FABRIC_PROF_STREAM_PARSE:
		return "stream_parse";
	case VRDMA_FABRIC_PROF_STREAM_CQ_FLUSH:
		return "stream_cq_flush";
	case VRDMA_FABRIC_PROF_STREAM_WR_FLUSH:
		return "stream_wr_flush";
	case VRDMA_FABRIC_PROF_STREAM_RESP_FLUSH:
		return "stream_resp_flush";
	case VRDMA_FABRIC_PROF_HANDLE_PAYLOAD:
		return "handle_payload";
	case VRDMA_FABRIC_PROF_DATA_BATCH_QUEUE:
		return "data_batch_queue";
	case VRDMA_FABRIC_PROF_TXQ_ENQUEUE:
		return "txq_enqueue";
	default:
		return "unknown";
	}
}

static const char *
fabric_profile_counter_name(enum vrdma_fabric_profile_counter_slot slot)
{
	switch (slot) {
	case VRDMA_FABRIC_CNT_WR_FLUSH_GENERIC:
		return "cnt_wr_flush_generic";
	case VRDMA_FABRIC_CNT_WR_FLUSH_FULL:
		return "cnt_wr_flush_full";
	case VRDMA_FABRIC_CNT_WR_FLUSH_CLASS:
		return "cnt_wr_flush_class";
	case VRDMA_FABRIC_CNT_WR_FLUSH_EXPLICIT:
		return "cnt_wr_flush_explicit";
	case VRDMA_FABRIC_CNT_WR_FLUSH_STREAM:
		return "cnt_wr_flush_stream";
	case VRDMA_FABRIC_CNT_WR_FLUSH_ORDER:
		return "cnt_wr_flush_order";
	case VRDMA_FABRIC_CNT_WR_FLUSH_ORDINARY:
		return "cnt_wr_flush_ordinary";
	case VRDMA_FABRIC_CNT_RESP_FLUSH_GENERIC:
		return "cnt_resp_flush_generic";
	case VRDMA_FABRIC_CNT_RESP_FLUSH_FULL:
		return "cnt_resp_flush_full";
	case VRDMA_FABRIC_CNT_RESP_FLUSH_STREAM:
		return "cnt_resp_flush_stream";
	case VRDMA_FABRIC_CNT_RESP_FLUSH_ORDER:
		return "cnt_resp_flush_order";
	case VRDMA_FABRIC_CNT_RESP_FLUSH_ORDINARY:
		return "cnt_resp_flush_ordinary";
	case VRDMA_FABRIC_CNT_RESP_FLUSH_DIRECT_RX:
		return "cnt_resp_flush_direct";
	case VRDMA_FABRIC_CNT_STREAM_RX_BATCH:
		return "cnt_stream_rx_batch";
	case VRDMA_FABRIC_CNT_STREAM_RX_DIRECT_BATCH:
		return "cnt_stream_rx_direct";
	case VRDMA_FABRIC_CNT_STREAM_RX_RECV_OK:
		return "cnt_stream_rx_recv_ok";
	case VRDMA_FABRIC_CNT_STREAM_RX_RECV_BATCH:
		return "cnt_stream_rx_recv_batch";
	case VRDMA_FABRIC_CNT_STREAM_RX_RECV_EAGAIN:
		return "cnt_stream_rx_recv_eagain";
	case VRDMA_FABRIC_CNT_STREAM_RX_RECV_EINTR:
		return "cnt_stream_rx_recv_eintr";
	case VRDMA_FABRIC_CNT_STREAM_RX_RECV_ERR:
		return "cnt_stream_rx_recv_err";
	case VRDMA_FABRIC_CNT_STREAM_RX_EMPTY:
		return "cnt_stream_rx_empty";
	case VRDMA_FABRIC_CNT_STREAM_RX_PARTIAL:
		return "cnt_stream_rx_partial";
	case VRDMA_FABRIC_CNT_STREAM_RX_SKIP:
		return "cnt_stream_rx_skip";
	case VRDMA_FABRIC_CNT_DIRECT_RX_NO_PREFIX:
		return "cnt_direct_no_prefix";
	case VRDMA_FABRIC_CNT_DIRECT_RX_BELOW_PROBE:
		return "cnt_direct_below_probe";
	case VRDMA_FABRIC_CNT_DIRECT_RX_NOT_WR:
		return "cnt_direct_not_wr";
	case VRDMA_FABRIC_CNT_DIRECT_RX_BROKER_SKIP:
		return "cnt_direct_broker_skip";
	case VRDMA_FABRIC_CNT_DIRECT_RX_SIZE_SKIP:
		return "cnt_direct_size_skip";
	case VRDMA_FABRIC_CNT_DIRECT_RX_INCOMPLETE:
		return "cnt_direct_incomplete";
	case VRDMA_FABRIC_CNT_DIRECT_RX_NO_IOV:
		return "cnt_direct_no_iov";
	case VRDMA_FABRIC_CNT_DIRECT_RX_HIT:
		return "cnt_direct_hit";
	case VRDMA_FABRIC_CNT_DIRECT_RESP_RX_NOT_RESP:
		return "cnt_direct_resp_not_resp";
	case VRDMA_FABRIC_CNT_DIRECT_RESP_RX_SIZE_SKIP:
		return "cnt_direct_resp_size_skip";
	case VRDMA_FABRIC_CNT_DIRECT_RESP_RX_INCOMPLETE:
		return "cnt_direct_resp_incomplete";
	case VRDMA_FABRIC_CNT_DIRECT_RESP_RX_NO_IOV:
		return "cnt_direct_resp_no_iov";
	case VRDMA_FABRIC_CNT_DIRECT_RESP_RX_HIT:
		return "cnt_direct_resp_hit";
	case VRDMA_FABRIC_CNT_TXQ_ENQUEUE:
		return "cnt_txq_enqueue";
	case VRDMA_FABRIC_CNT_TXQ_EAGAIN:
		return "cnt_txq_eagain";
	case VRDMA_FABRIC_CNT_TXQ_DRAIN:
		return "cnt_txq_drain";
	case VRDMA_FABRIC_CNT_TXQ_SYNC_FALLBACK:
		return "cnt_txq_sync_fallback";
	default:
		return "cnt_unknown";
	}
}

static void
fabric_profile_count(enum vrdma_fabric_profile_counter_slot slot,
		     uint64_t bytes, uint64_t aux0, uint64_t aux1)
{
	struct vrdma_fabric_profile_stat *s;
	uint64_t interval;
	uint64_t avg_bytes;
	uint64_t avg_aux0;
	uint64_t avg_aux1;

	if (slot >= VRDMA_FABRIC_CNT_MAX || !vrdma_profile_enabled())
		return;

	s = &fabric_profile_counters[slot];
	s->count++;
	s->bytes += bytes;
	s->aux0 += aux0;
	s->aux1 += aux1;

	interval = vrdma_profile_interval();
	if ((s->count % interval) != 0)
		return;

	avg_bytes = s->bytes / s->count;
	avg_aux0 = s->aux0 / s->count;
	avg_aux1 = s->aux1 / s->count;

	RTE_LOG(WARNING, VRDMA_FABRIC,
		"profile fabric %-20s count=%llu avg_cycles=0 avg_ns=0 avg_bytes=%llu avg_aux0=%llu avg_aux1=%llu\n",
		fabric_profile_counter_name(slot),
		(unsigned long long)s->count,
		(unsigned long long)avg_bytes,
		(unsigned long long)avg_aux0,
		(unsigned long long)avg_aux1);
}

static enum vrdma_fabric_profile_counter_slot
fabric_wr_flush_counter(enum vrdma_fabric_flush_reason reason)
{
	switch (reason) {
	case VRDMA_FABRIC_FLUSH_FULL:
		return VRDMA_FABRIC_CNT_WR_FLUSH_FULL;
	case VRDMA_FABRIC_FLUSH_CLASS_CHANGE:
		return VRDMA_FABRIC_CNT_WR_FLUSH_CLASS;
	case VRDMA_FABRIC_FLUSH_EXPLICIT:
		return VRDMA_FABRIC_CNT_WR_FLUSH_EXPLICIT;
	case VRDMA_FABRIC_FLUSH_STREAM_RX:
		return VRDMA_FABRIC_CNT_WR_FLUSH_STREAM;
	case VRDMA_FABRIC_FLUSH_RESP_ORDER:
		return VRDMA_FABRIC_CNT_WR_FLUSH_ORDER;
	case VRDMA_FABRIC_FLUSH_ORDINARY_SEND:
		return VRDMA_FABRIC_CNT_WR_FLUSH_ORDINARY;
	case VRDMA_FABRIC_FLUSH_SYNC_CHANGE:
		return VRDMA_FABRIC_CNT_WR_FLUSH_CLASS;
	default:
		return VRDMA_FABRIC_CNT_WR_FLUSH_GENERIC;
	}
}

static enum vrdma_fabric_profile_counter_slot
fabric_resp_flush_counter(enum vrdma_fabric_flush_reason reason)
{
	switch (reason) {
	case VRDMA_FABRIC_FLUSH_FULL:
		return VRDMA_FABRIC_CNT_RESP_FLUSH_FULL;
	case VRDMA_FABRIC_FLUSH_STREAM_RX:
		return VRDMA_FABRIC_CNT_RESP_FLUSH_STREAM;
	case VRDMA_FABRIC_FLUSH_RESP_ORDER:
		return VRDMA_FABRIC_CNT_RESP_FLUSH_ORDER;
	case VRDMA_FABRIC_FLUSH_ORDINARY_SEND:
		return VRDMA_FABRIC_CNT_RESP_FLUSH_ORDINARY;
	case VRDMA_FABRIC_FLUSH_DIRECT_RX_RESP:
		return VRDMA_FABRIC_CNT_RESP_FLUSH_DIRECT_RX;
	default:
		return VRDMA_FABRIC_CNT_RESP_FLUSH_GENERIC;
	}
}

static void
fabric_profile_add_detail(enum vrdma_fabric_profile_slot slot, uint64_t start,
			  uint64_t bytes, uint64_t aux0, uint64_t aux1)
{
	struct vrdma_fabric_profile_stat *s;
	uint64_t interval;
	uint64_t avg_cycles;
	uint64_t avg_bytes;
	uint64_t avg_ns;
	uint64_t avg_aux0;
	uint64_t avg_aux1;
	uint64_t hz;

	if (!start || slot >= VRDMA_FABRIC_PROF_MAX)
		return;

	s = &fabric_profile_stats[slot];
	s->count++;
	s->cycles += rte_get_timer_cycles() - start;
	s->bytes += bytes;
	s->aux0 += aux0;
	s->aux1 += aux1;

	interval = vrdma_profile_interval();
	if ((s->count % interval) != 0)
		return;

	avg_cycles = s->cycles / s->count;
	avg_bytes = s->bytes / s->count;
	avg_aux0 = s->aux0 / s->count;
	avg_aux1 = s->aux1 / s->count;
	hz = rte_get_timer_hz();
	avg_ns = hz ? (avg_cycles * 1000000000ULL) / hz : 0;

	if (slot == VRDMA_FABRIC_PROF_SEND_IOV) {
		RTE_LOG(WARNING, VRDMA_FABRIC,
			"profile fabric %-20s count=%llu avg_cycles=%llu avg_ns=%llu avg_bytes=%llu avg_eagain=%llu avg_partial=%llu\n",
			fabric_profile_name(slot),
			(unsigned long long)s->count,
			(unsigned long long)avg_cycles,
			(unsigned long long)avg_ns,
			(unsigned long long)avg_bytes,
			(unsigned long long)avg_aux0,
			(unsigned long long)avg_aux1);
	} else {
		RTE_LOG(WARNING, VRDMA_FABRIC,
			"profile fabric %-20s count=%llu avg_cycles=%llu avg_ns=%llu avg_bytes=%llu\n",
			fabric_profile_name(slot),
			(unsigned long long)s->count,
			(unsigned long long)avg_cycles,
			(unsigned long long)avg_ns,
			(unsigned long long)avg_bytes);
	}
}

static void
fabric_profile_add(enum vrdma_fabric_profile_slot slot, uint64_t start,
		   uint64_t bytes)
{
	fabric_profile_add_detail(slot, start, bytes, 0, 0);
}

static bool
fabric_verbose_data_rx(void)
{
	static int cached = -1;

	return vrdma_env_flag_cached("VRDMA_VERBOSE_FABRIC_DATA", &cached);
}

static bool
fabric_resp_batch_enabled(void)
{
	static int cached = -1;

	return vrdma_env_default_on("VRDMA_RESP_BATCH", &cached);
}

static bool
fabric_tcp_direct_rx_enabled(void)
{
	static int cached = -1;
	const char *env;

	if (cached != -1)
		return cached;

	env = getenv("VRDMA_TCP_DIRECT_RX");
	cached = (!env || env[0] == '\0' || strcmp(env, "0") != 0) ? 1 : 0;
	return cached;
}

static bool
fabric_tcp_direct_resp_rx_enabled(void)
{
	static int cached = -1;

	return vrdma_env_flag_cached("VRDMA_TCP_DIRECT_RESP_RX", &cached);
}

static bool
fabric_tcp_direct_rx_flush_resp_enabled(void)
{
	static int cached = -1;
	const char *env;

	if (cached != -1)
		return cached != 0;

	env = getenv("VRDMA_TCP_DIRECT_RX_FLUSH_RESP");
	cached = (!env || env[0] == '\0' || strcmp(env, "0") != 0) ? 1 : 0;
	return cached != 0;
}

static uint32_t
fabric_tcp_direct_rx_batch(void)
{
	static uint32_t cached;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached)
		return cached;

	env = getenv("VRDMA_TCP_DIRECT_RX_BATCH");
	if (!env || env[0] == '\0') {
		cached = VRDMA_FABRIC_DIRECT_RX_BATCH_DEFAULT;
		return cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env || val == 0)
		val = VRDMA_FABRIC_DIRECT_RX_BATCH_DEFAULT;
	if (val > VRDMA_FABRIC_DIRECT_RX_BATCH_MAX)
		val = VRDMA_FABRIC_DIRECT_RX_BATCH_MAX;
	cached = (uint32_t)val;
	return cached;
}

static uint32_t
fabric_tcp_rx_empty_skip_budget(void)
{
	static uint32_t cached;
	static bool initialized;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (initialized)
		return cached;

	env = getenv("VRDMA_TCP_RX_EMPTY_SKIP");
	if (!env || env[0] == '\0') {
		initialized = true;
		cached = VRDMA_FABRIC_RX_EMPTY_SKIP_DEFAULT;
		return cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env)
		val = 0;
	if (val > VRDMA_FABRIC_RX_EMPTY_SKIP_MAX)
		val = VRDMA_FABRIC_RX_EMPTY_SKIP_MAX;
	cached = (uint32_t)val;
	initialized = true;
	return cached;
}

static bool
fabric_async_tx_enabled(void)
{
	static int cached = -1;
	const char *env;

	if (cached != -1)
		return cached != 0;

	env = getenv("VRDMA_ASYNC_TX");
	cached = (!env || env[0] == '\0' || strcmp(env, "0") != 0) ? 1 : 0;
	return cached != 0;
}

static bool
fabric_wr_batch_sync_flush_enabled(void)
{
	static int cached = -1;

	return vrdma_env_default_on("VRDMA_WR_BATCH_SYNC_FLUSH", &cached);
}

static bool
fabric_read_req_async_enabled(void)
{
	static int cached = -1;

	return vrdma_env_flag_cached("VRDMA_READ_REQ_ASYNC", &cached);
}

static bool
fabric_read_req_batch_enabled(void)
{
	static int cached = -1;

	return vrdma_env_default_on("VRDMA_READ_REQ_BATCH", &cached);
}

static size_t
fabric_async_tx_copy_max(void)
{
	static size_t cached = SIZE_MAX;
	const char *env;
	char *end = NULL;
	unsigned long long val;

	if (cached != SIZE_MAX)
		return cached;

	env = getenv("VRDMA_ASYNC_TX_COPY_MAX");
	if (!env || env[0] == '\0') {
		cached = VRDMA_FABRIC_ASYNC_TX_COPY_MAX_DEFAULT;
		return cached;
	}

	val = strtoull(env, &end, 0);
	if (end == env)
		val = VRDMA_FABRIC_ASYNC_TX_COPY_MAX_DEFAULT;
	if (val > VRDMA_FABRIC_TXQ_SLOT_SIZE)
		val = VRDMA_FABRIC_TXQ_SLOT_SIZE;
	cached = (size_t)val;
	return cached;
}

static size_t
fabric_async_tx_wr_batch_copy_max(void)
{
	static size_t cached = SIZE_MAX;
	const char *env;
	char *end = NULL;
	unsigned long long val;

	if (cached != SIZE_MAX)
		return cached;

	env = getenv("VRDMA_ASYNC_TX_WR_BATCH_COPY_MAX");
	if (!env || env[0] == '\0') {
		cached = VRDMA_FABRIC_ASYNC_TX_WR_BATCH_COPY_MAX_DEFAULT;
		return cached;
	}

	val = strtoull(env, &end, 0);
	if (end == env)
		val = VRDMA_FABRIC_ASYNC_TX_WR_BATCH_COPY_MAX_DEFAULT;
	if (val > VRDMA_FABRIC_TXQ_SLOT_SIZE)
		val = VRDMA_FABRIC_TXQ_SLOT_SIZE;
	cached = (size_t)val;
	return cached;
}

static uint32_t
fabric_tcp_direct_rx_min(void)
{
	static uint32_t cached = UINT32_MAX;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached != UINT32_MAX)
		return cached;

	env = getenv("VRDMA_TCP_DIRECT_RX_MIN");
	if (!env || env[0] == '\0') {
		cached = VRDMA_FABRIC_DIRECT_RX_MIN_DEFAULT;
		return cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env)
		val = VRDMA_FABRIC_DIRECT_RX_MIN_DEFAULT;
	if (val > VRDMA_FABRIC_MAX_DATA)
		val = VRDMA_FABRIC_MAX_DATA;
	cached = (uint32_t)val;
	return cached;
}

static uint32_t
fabric_tcp_direct_rx_probe_min(void)
{
	uint32_t small_max = fabric_small_pkt_max();
	uint32_t direct_min = fabric_tcp_direct_rx_min();

	if (direct_min <= small_max)
		return small_max + 1;
	return direct_min;
}

static bool
fabric_tcp_direct_rx_allowed(uint32_t data_len)
{
	if (data_len <= fabric_small_pkt_max())
		return false;
	return data_len >= fabric_tcp_direct_rx_min();
}

static bool
fabric_wr_batch_enabled(void)
{
	static int cached = -1;

	return vrdma_env_default_on("VRDMA_WR_BATCH", &cached);
}

static bool
fabric_apply_remote_unreg(void)
{
	static int cached = -1;

	return vrdma_env_flag_cached("VRDMA_FABRIC_APPLY_UNREG", &cached);
}

static uint32_t
fabric_tiny_pkt_max(void)
{
	return VRDMA_FABRIC_TINY_PKT_MAX_DEFAULT;
}

static uint32_t
fabric_small_pkt_max(void)
{
	return VRDMA_FABRIC_SMALL_PKT_MAX_DEFAULT;
}

static uint32_t
fabric_large_pkt_min(void)
{
	return VRDMA_FABRIC_LARGE_PKT_MIN_DEFAULT;
}

static uint32_t
fabric_wr_batch_tiny_max(void)
{
	static uint32_t cached;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached)
		return cached;

	env = getenv("VRDMA_WR_BATCH_TINY_MAX");
	if (!env || env[0] == '\0') {
		cached = VRDMA_FABRIC_WR_BATCH_TINY_DEFAULT;
		return cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env || val == 0)
		val = VRDMA_FABRIC_WR_BATCH_TINY_DEFAULT;
	if (val > VRDMA_FABRIC_WR_BATCH_MAX)
		val = VRDMA_FABRIC_WR_BATCH_MAX;
	cached = (uint32_t)val;
	return cached;
}

static uint32_t
fabric_wr_batch_small_max(void)
{
	static uint32_t cached;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached)
		return cached;

	env = getenv("VRDMA_WR_BATCH_SMALL_MAX");
	if (!env || env[0] == '\0') {
		cached = VRDMA_FABRIC_WR_BATCH_SMALL_DEFAULT;
		return cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env || val == 0)
		val = VRDMA_FABRIC_WR_BATCH_SMALL_DEFAULT;
	if (val > VRDMA_FABRIC_WR_BATCH_MAX)
		val = VRDMA_FABRIC_WR_BATCH_MAX;
	cached = (uint32_t)val;
	return cached;
}

static uint32_t
fabric_wr_batch_max(void)
{
	static uint32_t cached;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached)
		return cached;

	env = getenv("VRDMA_WR_BATCH_MAX");
	if (!env || env[0] == '\0') {
		cached = VRDMA_FABRIC_WR_BATCH_DEFAULT;
		return cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env || val == 0)
		val = VRDMA_FABRIC_WR_BATCH_DEFAULT;
	if (val > VRDMA_FABRIC_WR_BATCH_MAX)
		val = VRDMA_FABRIC_WR_BATCH_MAX;
	cached = (uint32_t)val;
	return cached;
}

static uint32_t
fabric_wr_batch_large_max(void)
{
	static uint32_t cached;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached)
		return cached;

	env = getenv("VRDMA_WR_BATCH_LARGE_MAX");
	if (!env || env[0] == '\0') {
		cached = VRDMA_FABRIC_WR_BATCH_LARGE_DEFAULT;
		return cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env || val == 0)
		val = VRDMA_FABRIC_WR_BATCH_LARGE_DEFAULT;
	if (val > VRDMA_FABRIC_WR_BATCH_MAX)
		val = VRDMA_FABRIC_WR_BATCH_MAX;
	cached = (uint32_t)val;
	return cached;
}

static uint32_t
fabric_wr_batch_copy_max(void)
{
	static uint32_t cached;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached)
		return cached;

	env = getenv("VRDMA_WR_BATCH_COPY_MAX");
	if (!env || env[0] == '\0') {
		cached = VRDMA_FABRIC_WR_BATCH_COPY_MAX_DEFAULT;
		return cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env)
		val = VRDMA_FABRIC_WR_BATCH_COPY_MAX_DEFAULT;
	if (val > VRDMA_FABRIC_WR_BATCH_COPY_MAX_LIMIT)
		val = VRDMA_FABRIC_WR_BATCH_COPY_MAX_LIMIT;
	cached = (uint32_t)val;
	return cached;
}

static uint32_t
fabric_resp_data_batch_max(void)
{
	static uint32_t cached = UINT32_MAX;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached != UINT32_MAX)
		return cached;

	env = getenv("VRDMA_RESP_DATA_BATCH_MAX");
	if (!env || env[0] == '\0') {
		cached = VRDMA_FABRIC_RESP_DATA_BATCH_MAX_DEFAULT;
		return cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env)
		val = VRDMA_FABRIC_RESP_DATA_BATCH_MAX_DEFAULT;
	if (val > VRDMA_FABRIC_WR_BATCH_COPY_MAX_LIMIT)
		val = VRDMA_FABRIC_WR_BATCH_COPY_MAX_LIMIT;
	cached = (uint32_t)val;
	return cached;
}

static uint32_t
fabric_resp_direct_send_min(void)
{
	static uint32_t cached = UINT32_MAX;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached != UINT32_MAX)
		return cached;

	env = getenv("VRDMA_RESP_DIRECT_SEND_MIN");
	if (!env || env[0] == '\0') {
		cached = VRDMA_FABRIC_RESP_DIRECT_SEND_MIN_DEFAULT;
		return cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env)
		val = VRDMA_FABRIC_RESP_DIRECT_SEND_MIN_DEFAULT;
	if (val > VRDMA_FABRIC_MAX_DATA)
		val = VRDMA_FABRIC_MAX_DATA;
	cached = (uint32_t)val;
	return cached;
}

static bool
fabric_resp_should_direct_send(uint32_t data_len)
{
	uint32_t min = fabric_resp_direct_send_min();

	return min != 0 && data_len >= min;
}

static uint32_t
fabric_resp_data_sync_flush_max(void)
{
	static uint32_t cached = UINT32_MAX;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached != UINT32_MAX)
		return cached;

	env = getenv("VRDMA_RESP_DATA_SYNC_FLUSH_MAX");
	if (!env || env[0] == '\0') {
		cached = VRDMA_FABRIC_RESP_DATA_SYNC_FLUSH_MAX_DEFAULT;
		return cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env)
		val = VRDMA_FABRIC_RESP_DATA_SYNC_FLUSH_MAX_DEFAULT;
	if (val > VRDMA_FABRIC_MAX_DATA)
		val = VRDMA_FABRIC_MAX_DATA;
	cached = (uint32_t)val;
	return cached;
}

static uint32_t
fabric_resp_batch_sync_send_max(void)
{
	static uint32_t cached = UINT32_MAX;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached != UINT32_MAX)
		return cached;

	env = getenv("VRDMA_RESP_BATCH_SYNC_SEND_MAX");
	if (!env || env[0] == '\0') {
		cached = VRDMA_FABRIC_RESP_BATCH_SYNC_SEND_MAX_DEFAULT;
		return cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env)
		val = VRDMA_FABRIC_RESP_BATCH_SYNC_SEND_MAX_DEFAULT;
	if (val > VRDMA_FABRIC_TXQ_SLOT_SIZE)
		val = VRDMA_FABRIC_TXQ_SLOT_SIZE;
	cached = (uint32_t)val;
	return cached;
}

static bool
fabric_resp_batch_should_sync_send(size_t len, uint32_t count,
				   enum vrdma_fabric_flush_reason reason)
{
	uint32_t max = fabric_resp_batch_sync_send_max();

	if (!fabric_is_tcp() || max == 0 || len == 0 || len > max || count == 0)
		return false;

	switch (reason) {
	case VRDMA_FABRIC_FLUSH_FULL:
	case VRDMA_FABRIC_FLUSH_STREAM_RX:
	case VRDMA_FABRIC_FLUSH_RESP_ORDER:
	case VRDMA_FABRIC_FLUSH_DIRECT_RX_RESP:
		return true;
	default:
		return false;
	}
}

static enum vrdma_fabric_wr_batch_class
fabric_wr_batch_class_for_len(uint32_t data_len)
{
	if (!data_len)
		return VRDMA_FABRIC_WR_BATCH_NONE;
	if (data_len <= fabric_tiny_pkt_max())
		return VRDMA_FABRIC_WR_BATCH_TINY;
	if (data_len <= fabric_small_pkt_max())
		return VRDMA_FABRIC_WR_BATCH_SMALL;
	if (data_len <= fabric_wr_batch_copy_max())
		return data_len >= fabric_large_pkt_min() ?
		       VRDMA_FABRIC_WR_BATCH_LARGE :
		       VRDMA_FABRIC_WR_BATCH_MEDIUM;
	return VRDMA_FABRIC_WR_BATCH_NONE;
}

static uint32_t
fabric_wr_batch_max_for_class(enum vrdma_fabric_wr_batch_class batch_class)
{
	if (batch_class == VRDMA_FABRIC_WR_BATCH_TINY)
		return fabric_wr_batch_tiny_max();
	if (batch_class == VRDMA_FABRIC_WR_BATCH_SMALL)
		return fabric_wr_batch_small_max();
	if (batch_class == VRDMA_FABRIC_WR_BATCH_LARGE)
		return fabric_wr_batch_large_max();
	if (batch_class == VRDMA_FABRIC_WR_BATCH_MEDIUM)
		return fabric_wr_batch_max();
	return 1;
}

static bool fabric_tcp_zerocopy_enabled(void);
static size_t fabric_tcp_zerocopy_min(void);

#ifndef SO_EE_CODE_ZEROCOPY_COPIED
#define SO_EE_CODE_ZEROCOPY_COPIED 1
#endif

static bool fabric_tcp_zc_runtime_disabled;

static bool
fabric_tcp_zc_usable(void)
{
	return fabric_tcp_zerocopy_enabled() && !fabric_tcp_zc_runtime_disabled;
}

static void
fabric_tcp_zc_note_copied_fallback(int fd)
{
	if (fabric_tcp_zc_runtime_disabled)
		return;
	fabric_tcp_zc_runtime_disabled = true;
	RTE_LOG(WARNING, VRDMA_FABRIC,
		"TCP zerocopy disabled after kernel copy fallback fd=%d\n",
		fd);
}

static bool
fabric_tcp_zc_drain_one(int fd)
{
	char control[256];
	struct msghdr msg = { 0 };
	struct cmsghdr *cm;
	bool got = false;

	msg.msg_control = control;
	msg.msg_controllen = sizeof(control);
	if (recvmsg(fd, &msg, MSG_ERRQUEUE | MSG_DONTWAIT) < 0)
		return false;

	for (cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
		struct sock_extended_err *ee;

		if (cm->cmsg_len < CMSG_LEN(sizeof(*ee)))
			continue;
		ee = (struct sock_extended_err *)CMSG_DATA(cm);
		if (ee->ee_origin != SO_EE_ORIGIN_ZEROCOPY)
			continue;
		got = true;
		if (ee->ee_code == SO_EE_CODE_ZEROCOPY_COPIED)
			fabric_tcp_zc_note_copied_fallback(fd);
	}
	return got;
}

static void
fabric_tcp_zc_wait_complete(int fd)
{
	unsigned int i;

	for (i = 0; i < 1000; i++) {
		if (fabric_tcp_zc_drain_one(fd))
			return;
		usleep(50);
	}
	RTE_LOG(WARNING, VRDMA_FABRIC,
		"zerocopy completion timeout fd=%d\n", fd);
}

static void
fabric_tcp_zc_poll_fd(int fd)
{
	if (!fabric_tcp_zc_usable())
		return;
	while (fabric_tcp_zc_drain_one(fd))
		;
}

static bool
fabric_tcp_zerocopy_enabled(void)
{
	static int cached = -1;
	const char *env;

	if (cached != -1)
		return cached != 0;

	env = getenv("VRDMA_TCP_ZEROCOPY");
	if (!env || env[0] == '\0' || strcmp(env, "0") == 0) {
		cached = 0;
		return false;
	}

	cached = 1;
	RTE_LOG(INFO, VRDMA_FABRIC,
		"TCP zerocopy enabled min=%zu bytes\n",
		fabric_tcp_zerocopy_min());
	return true;
}

static bool
fabric_tcp_buf_force_enabled(void)
{
	static int cached = -1;
	const char *env;

	if (cached != -1)
		return cached;

	/*
	 * Default force=1 so 16M SO_SNDBUF/SO_RCVBUF is actually applied.
	 * 222 TCP client path was stuck at ~4M without force and limited cwnd.
	 */
	env = getenv("VRDMA_TCP_BUF_FORCE");
	if (!env || env[0] == '\0')
		cached = 1;
	else
		cached = (strcmp(env, "0") != 0) ? 1 : 0;
	return cached;
}

static size_t
fabric_tcp_zerocopy_min(void)
{
	static size_t cached;
	const char *env;
	char *end = NULL;
	unsigned long long val;

	if (cached)
		return cached;

	env = getenv("VRDMA_TCP_ZEROCOPY_MIN");
	if (!env || env[0] == '\0') {
		cached = VRDMA_TCP_ZEROCOPY_DEFAULT_MIN;
		return cached;
	}

	val = strtoull(env, &end, 0);
	if (end == env || val == 0)
		val = VRDMA_TCP_ZEROCOPY_DEFAULT_MIN;
	cached = (size_t)val;
	return cached;
}

static int
fabric_tcp_notsent_lowat(void)
{
	static int cached = -2;
	const char *env;
	char *end = NULL;
	long val;

	if (cached != -2)
		return cached;

	env = getenv("VRDMA_TCP_NOTSENT_LOWAT");
	if (!env || env[0] == '\0') {
		cached = VRDMA_TCP_NOTSENT_LOWAT_DEFAULT;
		return cached;
	}
	if (strcmp(env, "0") == 0) {
		cached = -1;
		return cached;
	}

	val = strtol(env, &end, 0);
	if (end == env || val < 0)
		val = -1;
	if (val > INT32_MAX)
		val = INT32_MAX;
	cached = (int)val;
	return cached;
}

static uint32_t
fabric_txq_drain_batch_limit(void)
{
	static uint32_t cached;
	static bool initialized;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (initialized)
		return cached;

	env = getenv("VRDMA_FABRIC_TXQ_DRAIN_BATCH");
	if (!env || env[0] == '\0') {
		cached = VRDMA_FABRIC_TXQ_DRAIN_BATCH_DEFAULT;
		initialized = true;
		return cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env || val == 0)
		val = VRDMA_FABRIC_TXQ_DRAIN_BATCH_DEFAULT;
	if (val > VRDMA_FABRIC_TXQ_DRAIN_BATCH_MAX)
		val = VRDMA_FABRIC_TXQ_DRAIN_BATCH_MAX;
	cached = (uint32_t)val;
	initialized = true;
	return cached;
}

static bool
fabric_tcp_msg_more_enabled(void)
{
	static int cached = -1;
	const char *env;

	if (cached != -1)
		return cached != 0;

	/*
	 * MSG_MORE can regress 222 TCP client TX on aarch64 in MTU9000 tests;
	 * keep off by default, enable with VRDMA_TCP_MSG_MORE=1 for experiments.
	 */
	env = getenv("VRDMA_TCP_MSG_MORE");
	if (!env || env[0] == '\0')
		cached = 0;
	else
		cached = (strcmp(env, "0") != 0) ? 1 : 0;
	return cached != 0;
}

static bool
fabric_msg_is_data(uint16_t type)
{
	return type == VRDMA_FABRIC_MSG_WR ||
	       type == VRDMA_FABRIC_MSG_WR_RESP;
}

static struct vrdma_fabric_remote *fabric_remote_get(int backend_id, bool create);
static void fabric_remote_clear(struct vrdma_fabric_remote *remote);
static void fabric_gid_purge_backend(int backend_id);
static void fabric_peer_purge_backend(int backend_id);
static void fabric_sync_state_to_client(int fd, int dst_backend);
static void fabric_reset_remote_state(void);
static int fabric_send_hello(void);
static void fabric_replay_local_state(void);
static void fabric_handle_client_disconnect(const char *reason);
static int fabric_resp_batch_flush_fd(int fd,
				      enum vrdma_fabric_flush_reason reason);
static int fabric_wr_batch_flush_fd(int fd,
				    enum vrdma_fabric_flush_reason reason);
static int fabric_txq_prepare(void);
static void fabric_txq_stop_worker(void);
static void fabric_txq_drop_fd(int fd, const char *reason);
static int fabric_send_iov(int fd, struct iovec *iov, int iovcnt,
			   const int *fds, int nfds);
static int fabric_send_iov_tcp_now(int fd, struct iovec *iov, int iovcnt,
				   size_t total, uint64_t prof_start,
				   bool allow_zerocopy);
static int fabric_send_iov_unix(int fd, struct iovec *iov, int iovcnt,
				const int *fds, int nfds, size_t total,
				uint64_t prof_start);
static int fabric_send_iov_sync(int fd, struct iovec *iov, int iovcnt);
static int fabric_copy_iov_to_buf(void *dst, uint32_t dst_len,
				  const struct iovec *iov, int iovcnt);
static int fabric_handle_hello(const struct vrdma_fabric_msg_hdr *hdr,
			       int src_fd);
static int fabric_handle_qp_reg_msg(const struct vrdma_fabric_msg_hdr *hdr,
				    const uint8_t *payload,
				    uint32_t payload_len);
static int fabric_handle_qp_unreg_msg(const struct vrdma_fabric_msg_hdr *hdr,
				      const uint8_t *payload,
				      uint32_t payload_len);
static int fabric_handle_memtable_msg(const struct vrdma_fabric_msg_hdr *hdr,
				      const uint8_t *payload,
				      uint32_t payload_len,
				      int *fds, int nfds);
static int fabric_handle_gid_reg_msg(const struct vrdma_fabric_msg_hdr *hdr,
				     const uint8_t *payload,
				     uint32_t payload_len);
static int fabric_handle_gid_unreg_msg(const struct vrdma_fabric_msg_hdr *hdr,
				       const uint8_t *payload,
				       uint32_t payload_len);
static int fabric_handle_mr_reg_msg(const struct vrdma_fabric_msg_hdr *hdr,
				    const uint8_t *payload,
				    uint32_t payload_len);
static int fabric_handle_mr_unreg_msg(const struct vrdma_fabric_msg_hdr *hdr,
				      const uint8_t *payload,
				      uint32_t payload_len);
static int fabric_handle_wr_msg(const struct vrdma_fabric_msg_hdr *hdr,
				const uint8_t *payload, uint32_t payload_len,
				int src_fd);
static int fabric_handle_wr_resp_msg(const struct vrdma_fabric_msg_hdr *hdr,
				     const uint8_t *payload,
				     uint32_t payload_len);
static void fabric_reset_globals(void);
static int fabric_init_tcp_client(const char *path);
static int fabric_init_tcp_broker(const char *path);
static int fabric_init_unix(const char *path);
static int fabric_parse_tcp_endpoint(const char *endpoint, char *host,
				     size_t host_len, char *port,
				     size_t port_len);
static void fabric_log_runtime_config(const char *path);

static uint64_t
fabric_make_qp_epoch(void)
{
	struct timespec ts;
	uint64_t epoch;

	if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
		ts.tv_sec = 0;
		ts.tv_nsec = 0;
	}

	epoch = ((uint64_t)(uint32_t)ts.tv_sec << 32) ^
		(uint64_t)(uint32_t)ts.tv_nsec ^
		((uint64_t)(uint32_t)getpid() << 16);
	if (epoch == 0)
		epoch = 1;
	return epoch;
}

static void
fabric_log_runtime_config(const char *path)
{
	RTE_LOG(WARNING, VRDMA_FABRIC,
		"v1 runtime config path=%s async_tx=%d async_copy_max=%zu async_wr_batch_copy_max=%zu wr_batch=%d wr_batch_tiny_max=%u wr_batch_small_max=%u wr_batch_max=%u wr_batch_large_max=%u wr_batch_copy_max=%u resp_batch=%d resp_data_batch_max=%u resp_direct_send_min=%u resp_data_sync_flush_max=%u resp_batch_sync_send_max=%u direct_rx=%d direct_resp_rx=%d direct_rx_min=%u direct_rx_probe_min=%u direct_rx_batch=%u direct_rx_flush_resp=%d read_req_batch=%d read_req_async=%d wr_batch_sync_flush=%d tcp_buf_force=%d\n",
		path && path[0] ? path : "(none)",
		fabric_async_tx_enabled() ? 1 : 0,
		fabric_async_tx_copy_max(),
		fabric_async_tx_wr_batch_copy_max(),
		fabric_wr_batch_enabled() ? 1 : 0,
		fabric_wr_batch_tiny_max(),
		fabric_wr_batch_small_max(),
		fabric_wr_batch_max(),
		fabric_wr_batch_large_max(),
		fabric_wr_batch_copy_max(),
		fabric_resp_batch_enabled() ? 1 : 0,
		fabric_resp_data_batch_max(),
		fabric_resp_direct_send_min(),
		fabric_resp_data_sync_flush_max(),
		fabric_resp_batch_sync_send_max(),
		fabric_tcp_direct_rx_enabled() ? 1 : 0,
		fabric_tcp_direct_resp_rx_enabled() ? 1 : 0,
		fabric_tcp_direct_rx_min(),
		fabric_tcp_direct_rx_probe_min(),
		fabric_tcp_direct_rx_batch(),
		fabric_tcp_direct_rx_flush_resp_enabled() ? 1 : 0,
		fabric_read_req_batch_enabled() ? 1 : 0,
		fabric_read_req_async_enabled() ? 1 : 0,
		fabric_wr_batch_sync_flush_enabled() ? 1 : 0,
		fabric_tcp_buf_force_enabled() ? 1 : 0);
}

static uint64_t
fabric_now_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;

	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint64_t
fabric_next_local_qp_gen(uint32_t qpn)
{
	uint64_t next;

	if (qpn >= VRDMA_MAX_QP)
		return 0;

	next = local_qp_gen[qpn] + 1;
	if (next == 0)
		next = 1;
	local_qp_gen[qpn] = next;
	return next;
}

static const char *
fabric_msg_type_name(uint16_t type)
{
	switch (type) {
	case VRDMA_FABRIC_MSG_HELLO:
		return "HELLO";
	case VRDMA_FABRIC_MSG_QP_REG:
		return "QP_REG";
	case VRDMA_FABRIC_MSG_QP_UNREG:
		return "QP_UNREG";
	case VRDMA_FABRIC_MSG_MEMTABLE:
		return "MEMTABLE";
	case VRDMA_FABRIC_MSG_GID_REG:
		return "GID_REG";
	case VRDMA_FABRIC_MSG_GID_UNREG:
		return "GID_UNREG";
	case VRDMA_FABRIC_MSG_MR_REG:
		return "MR_REG";
	case VRDMA_FABRIC_MSG_MR_UNREG:
		return "MR_UNREG";
	case VRDMA_FABRIC_MSG_WR:
		return "WR";
	case VRDMA_FABRIC_MSG_WR_RESP:
		return "WR_RESP";
	default:
		return "UNKNOWN";
	}
}

static bool
fabric_enabled(void)
{
	return fabric_sock >= 0 || fabric_listen >= 0 ||
	       fabric_channels[0].fd >= 0;
}

static bool
fabric_is_tcp(void)
{
	return fabric_transport == VRDMA_FABRIC_TRANSPORT_TCP;
}

static void
fabric_close_fd(int *fd)
{
	if (*fd >= 0) {
		close(*fd);
		*fd = -1;
	}
}

static void
fabric_channel_reset(struct vrdma_fabric_channel *ch, uint32_t channel_id)
{
	if (!ch)
		return;
	ch->fd = -1;
	ch->channel_id = channel_id;
	ch->rx_len = 0;
	ch->resp_batch_len = 0;
	ch->resp_batch_count = 0;
	ch->wr_batch_len = 0;
	ch->wr_batch_count = 0;
	ch->wr_batch_class = VRDMA_FABRIC_WR_BATCH_NONE;
	ch->wr_batch_sync_flush = false;
	ch->direct_rx_skip = 0;
	ch->rx_empty_skip = 0;
}

static uint32_t
fabric_configured_channel_num(void)
{
	const char *env = getenv("VRDMA_FABRIC_CHANNELS");
	char *end = NULL;
	long val;

	if (!env || env[0] == '\0')
		return VRDMA_FABRIC_CHANNELS_DEFAULT;
	val = strtol(env, &end, 0);
	if (end == env || val <= 0)
		return VRDMA_FABRIC_CHANNELS_DEFAULT;
	if (val > VRDMA_FABRIC_CHANNELS_MAX)
		val = VRDMA_FABRIC_CHANNELS_MAX;
	return (uint32_t)val;
}

static struct vrdma_fabric_channel *
fabric_channel_for_fd(int fd)
{
	uint32_t i;

	for (i = 0; i < fabric_channel_num && i < VRDMA_FABRIC_CHANNELS_MAX; i++) {
		if (fabric_channels[i].fd == fd)
			return &fabric_channels[i];
	}
	return NULL;
}

static struct vrdma_fabric_channel *
fabric_channel_get(uint32_t channel_id)
{
	if (channel_id >= fabric_channel_num ||
	    channel_id >= VRDMA_FABRIC_CHANNELS_MAX)
		return NULL;
	if (fabric_channels[channel_id].fd < 0)
		return NULL;
	return &fabric_channels[channel_id];
}

static struct vrdma_fabric_channel *
fabric_channel_pick(uint32_t key)
{
	struct vrdma_fabric_channel *ch;
	uint32_t i;

	if (fabric_channel_num <= 1)
		return fabric_channel_get(0);
	ch = fabric_channel_get(key % fabric_channel_num);
	if (ch)
		return ch;
	for (i = 0; i < fabric_channel_num; i++) {
		ch = fabric_channel_get(i);
		if (ch)
			return ch;
	}
	return NULL;
}

static int
fabric_control_fd(void)
{
	struct vrdma_fabric_channel *ch;

	ch = fabric_channel_get(0);
	if (ch)
		return ch->fd;
	return fabric_sock;
}

static void
fabric_resp_route_store(uint64_t req_id, int backend_id, int fd)
{
	struct vrdma_fabric_resp_route *route;

	if (!req_id || fd < 0 || backend_id < 0)
		return;
	route = &fabric_resp_routes[req_id % VRDMA_FABRIC_RESP_ROUTE_SIZE];
	route->req_id = req_id;
	route->backend_id = backend_id;
	route->fd = fd;
	route->valid = true;
}

static int
fabric_resp_route_lookup(uint64_t req_id, int backend_id)
{
	struct vrdma_fabric_resp_route *route;

	if (!req_id)
		return -1;
	route = &fabric_resp_routes[req_id % VRDMA_FABRIC_RESP_ROUTE_SIZE];
	if (!route->valid || route->req_id != req_id)
		return -1;
	if (backend_id >= 0 && route->backend_id != backend_id)
		return -1;
	return route->fd;
}

static void
fabric_resp_route_clear_fd(int fd)
{
	int i;

	if (fd < 0)
		return;
	for (i = 0; i < (int)RTE_DIM(fabric_resp_routes); i++) {
		if (fabric_resp_routes[i].valid &&
		    fabric_resp_routes[i].fd == fd)
			memset(&fabric_resp_routes[i], 0,
			       sizeof(fabric_resp_routes[i]));
	}
}

static void
fabric_reset_remote_state(void)
{
	int i;

	for (i = 0; i < VRDMA_FABRIC_MAX_BACKENDS; i++) {
		if (remote_backends[i].backend_id >= 0) {
			fabric_remote_clear(&remote_backends[i]);
			remote_backends[i].backend_id = -1;
		}
	}

	for (i = 0; i < (int)RTE_DIM(gid_routes); i++) {
		if (!gid_routes[i].valid)
			continue;
		if (gid_routes[i].backend_id == fabric_backend_id)
			continue;
		gid_routes[i].valid = false;
		memset(gid_routes[i].gid, 0, sizeof(gid_routes[i].gid));
		gid_routes[i].backend_id = -1;
	}

	for (i = 0; i < VRDMA_MAX_QP; i++) {
		if (peer_remote_table[i]) {
			rte_free(peer_remote_table[i]);
			peer_remote_table[i] = NULL;
		}
		if (peer_table[i] && peer_table[i]->is_remote) {
			rte_free(peer_table[i]);
			peer_table[i] = NULL;
		}
		if (remote_qpn_backend_hint[i] >= 0 &&
		    remote_qpn_backend_hint[i] != fabric_backend_id)
			remote_qpn_backend_hint[i] = -1;
	}
}

static struct vrdma_fabric_client *
fabric_client_for_fd(int fd)
{
	int i;

	for (i = 0; i < VRDMA_FABRIC_MAX_BACKENDS; i++) {
		if (fabric_clients[i].fd == fd)
			return &fabric_clients[i];
	}
	return NULL;
}

static int
fabric_client_idx_for_fd(int fd)
{
	int i;

	for (i = 0; i < VRDMA_FABRIC_MAX_BACKENDS; i++) {
		if (fabric_clients[i].fd == fd)
			return i;
	}
	return -1;
}

static struct vrdma_fabric_client *
fabric_client_for_backend_channel(int backend_id, uint32_t channel_id)
{
	struct vrdma_fabric_client *fallback = NULL;
	int i;

	for (i = 0; i < VRDMA_FABRIC_MAX_BACKENDS; i++) {
		if (fabric_clients[i].fd < 0 ||
		    fabric_clients[i].backend_id != backend_id)
			continue;
		if (!fallback)
			fallback = &fabric_clients[i];
		if (fabric_clients[i].channel_id == channel_id)
			return &fabric_clients[i];
	}
	return fallback;
}

static bool
fabric_backend_has_other_client(int backend_id, int exclude_fd)
{
	int i;

	if (backend_id < 0)
		return false;
	for (i = 0; i < VRDMA_FABRIC_MAX_BACKENDS; i++) {
		if (fabric_clients[i].fd >= 0 &&
		    fabric_clients[i].fd != exclude_fd &&
		    fabric_clients[i].backend_id == backend_id)
			return true;
	}
	return false;
}

static void
fabric_client_remove_idx(int idx)
{
	int backend_id;
	struct vrdma_fabric_remote *remote;

	if (idx < 0 || idx >= VRDMA_FABRIC_MAX_BACKENDS)
		return;
	if (fabric_clients[idx].fd >= 0) {
		fabric_wr_batch_flush_fd(fabric_clients[idx].fd,
					  VRDMA_FABRIC_FLUSH_GENERIC);
		fabric_resp_batch_flush_fd(fabric_clients[idx].fd,
					    VRDMA_FABRIC_FLUSH_GENERIC);
		fabric_txq_drop_fd(fabric_clients[idx].fd, "client-remove");
		fabric_resp_route_clear_fd(fabric_clients[idx].fd);
	}
	backend_id = fabric_clients[idx].backend_id;
	if (backend_id >= 0 &&
	    !fabric_backend_has_other_client(backend_id, fabric_clients[idx].fd)) {
		RTE_LOG(INFO, VRDMA_FABRIC,
			"client remove idx=%d fd=%d backend=%d broker=%d\n",
			idx, fabric_clients[idx].fd, backend_id, fabric_is_broker);
		vrdma_data_abort_backend_reqs(backend_id, 1);
		remote = fabric_remote_get(backend_id, false);
		if (remote) {
			fabric_remote_clear(remote);
			remote->backend_id = -1;
		}
		fabric_gid_purge_backend(backend_id);
		fabric_peer_purge_backend(backend_id);
	}
	fabric_close_fd(&fabric_clients[idx].fd);
	fabric_clients[idx].backend_id = -1;
	fabric_clients[idx].rx_len = 0;
	fabric_clients[idx].resp_batch_len = 0;
	fabric_clients[idx].resp_batch_count = 0;
	fabric_clients[idx].wr_batch_len = 0;
	fabric_clients[idx].wr_batch_count = 0;
	fabric_clients[idx].wr_batch_class = VRDMA_FABRIC_WR_BATCH_NONE;
	fabric_clients[idx].wr_batch_sync_flush = false;
	fabric_clients[idx].channel_id = 0;
	fabric_clients[idx].direct_rx_skip = 0;
	fabric_clients[idx].rx_empty_skip = 0;
}

static struct vrdma_fabric_client *
fabric_client_add(int fd)
{
	int i;

	for (i = 0; i < VRDMA_FABRIC_MAX_BACKENDS; i++) {
			if (fabric_clients[i].fd < 0) {
				fabric_clients[i].fd = fd;
				fabric_clients[i].backend_id = -1;
				fabric_clients[i].rx_len = 0;
				fabric_clients[i].resp_batch_len = 0;
				fabric_clients[i].resp_batch_count = 0;
				fabric_clients[i].wr_batch_len = 0;
				fabric_clients[i].wr_batch_count = 0;
				fabric_clients[i].wr_batch_class =
					VRDMA_FABRIC_WR_BATCH_NONE;
				fabric_clients[i].wr_batch_sync_flush = false;
				fabric_clients[i].channel_id = 0;
				fabric_clients[i].direct_rx_skip = 0;
				fabric_clients[i].rx_empty_skip = 0;
				RTE_LOG(INFO, VRDMA_FABRIC,
				"client add idx=%d fd=%d broker=%d\n",
				i, fd, fabric_is_broker);
			return &fabric_clients[i];
		}
	}
	return NULL;
}

static void
fabric_txq_init_once(void)
{
	uint32_t i;

	if (fabric_txqs_initialized)
		return;

	for (i = 0; i < VRDMA_FABRIC_CHANNELS_MAX; i++) {
		struct vrdma_fabric_tx_queue *q = &fabric_txqs[i];

		pthread_mutex_init(&q->lock, NULL);
		pthread_cond_init(&q->cond, NULL);
		q->queue_id = i;
	}
	fabric_txqs_initialized = true;
}

static uint32_t
fabric_txq_idx_for_fd(int fd)
{
	struct vrdma_fabric_channel *ch;
	struct vrdma_fabric_client *client;

	if (fd < 0)
		return 0;

	ch = fabric_channel_for_fd(fd);
	if (ch && ch->channel_id < VRDMA_FABRIC_CHANNELS_MAX)
		return ch->channel_id;

	client = fabric_client_for_fd(fd);
	if (client && client->channel_id < VRDMA_FABRIC_CHANNELS_MAX)
		return client->channel_id;

	return 0;
}

static struct vrdma_fabric_tx_queue *
fabric_txq_for_fd(int fd)
{
	uint32_t idx = fabric_txq_idx_for_fd(fd);

	if (idx >= VRDMA_FABRIC_CHANNELS_MAX)
		idx = 0;
	return &fabric_txqs[idx];
}

static void
fabric_txq_reset_locked(struct vrdma_fabric_tx_queue *q)
{
	memset(q->entries, 0, sizeof(q->entries));
	q->head = 0;
	q->tail = 0;
	q->count = 0;
}

static void
fabric_txq_reset(void)
{
	uint32_t i;

	fabric_txq_init_once();
	for (i = 0; i < VRDMA_FABRIC_CHANNELS_MAX; i++) {
		struct vrdma_fabric_tx_queue *q = &fabric_txqs[i];

		pthread_mutex_lock(&q->lock);
		q->gen++;
		fabric_txq_reset_locked(q);
		pthread_cond_broadcast(&q->cond);
		pthread_mutex_unlock(&q->lock);
	}
}

static uint8_t *
fabric_txq_slot_buf(struct vrdma_fabric_tx_queue *q, uint32_t idx)
{
	if (!q || !q->bufs || idx >= VRDMA_FABRIC_TXQ_DEPTH)
		return NULL;

	return q->bufs + ((size_t)idx * VRDMA_FABRIC_TXQ_SLOT_SIZE);
}

static bool
fabric_async_tx_active_fd(int fd)
{
	struct vrdma_fabric_tx_queue *q;

	fabric_txq_init_once();
	q = fabric_txq_for_fd(fd);

	return fabric_async_tx_enabled() &&
	       fabric_is_tcp() &&
	       fd >= 0 &&
	       q->bufs &&
	       q->thread_started &&
	       !q->stop;
}

static bool
fabric_txq_in_worker(void)
{
	uint32_t i;

	fabric_txq_init_once();
	for (i = 0; i < VRDMA_FABRIC_CHANNELS_MAX; i++) {
		struct vrdma_fabric_tx_queue *q = &fabric_txqs[i];

		if (q->thread_started && pthread_equal(pthread_self(), q->thread))
			return true;
	}
	return false;
}

static bool
fabric_txq_has_fd_locked(struct vrdma_fabric_tx_queue *q, int fd)
{
	uint16_t idx = q->head;
	uint16_t i;

	for (i = 0; i < q->count; i++) {
		if (q->entries[idx].fd == fd)
			return true;
		idx = (uint16_t)((idx + 1U) % VRDMA_FABRIC_TXQ_DEPTH);
	}
	return false;
}

static int
fabric_txq_wait_fd_idle(int fd)
{
	struct vrdma_fabric_tx_queue *q;

	if (fd < 0 || fabric_txq_in_worker())
		return 0;

	q = fabric_txq_for_fd(fd);
	pthread_mutex_lock(&q->lock);
	while (fabric_async_tx_active_fd(fd) && fabric_txq_has_fd_locked(q, fd))
		pthread_cond_wait(&q->cond, &q->lock);
	pthread_mutex_unlock(&q->lock);
	return 0;
}

static void
fabric_txq_fail_fd(int fd, const char *reason)
{
	int idx;

	if (fd < 0)
		return;

	if (!fabric_is_broker && fabric_channel_for_fd(fd)) {
		fabric_handle_client_disconnect(reason);
		return;
	}

	idx = fabric_client_idx_for_fd(fd);
	if (idx >= 0)
		fabric_client_remove_idx(idx);
}

static void *
fabric_txq_worker(void *arg)
{
	struct vrdma_fabric_tx_queue *q = arg;
	struct iovec iov[VRDMA_FABRIC_TXQ_DRAIN_BATCH_MAX];
	uint32_t drain_batch = fabric_txq_drain_batch_limit();
	int i;

	for (;;) {
		uint32_t idx;
		uint64_t gen;
		uint64_t prof_start;
		size_t total = 0;
		int iovcnt = 0;
		int fd;
		int ret;

		pthread_mutex_lock(&q->lock);
		while (!q->stop && q->count == 0)
			pthread_cond_wait(&q->cond, &q->lock);
		if (q->stop) {
			pthread_mutex_unlock(&q->lock);
			break;
		}

		fd = q->entries[q->head].fd;
		gen = q->gen;
		idx = q->head & (VRDMA_FABRIC_TXQ_DEPTH - 1U);
		for (i = 0; i < (int)q->count &&
		     iovcnt < (int)drain_batch; i++) {
			idx &= (VRDMA_FABRIC_TXQ_DEPTH - 1U);
			struct vrdma_fabric_tx_entry *ent = &q->entries[idx];
			uint8_t *buf = fabric_txq_slot_buf(q, idx);

			if (ent->fd != fd)
				break;
			if (!buf || ent->len == 0) {
				pthread_mutex_unlock(&q->lock);
				fabric_txq_fail_fd(fd, "async-tx-invalid");
				goto next_batch;
			}
			iov[iovcnt].iov_base = buf;
			iov[iovcnt].iov_len = ent->len;
			total += ent->len;
			iovcnt++;
			idx++;
			if (idx == VRDMA_FABRIC_TXQ_DEPTH)
				idx = 0;
		}
		prof_start = vrdma_profile_tsc();
		pthread_mutex_unlock(&q->lock);

		fabric_profile_count(VRDMA_FABRIC_CNT_TXQ_DRAIN, total, iovcnt, 0);
		ret = fabric_send_iov_tcp_now(fd, iov, iovcnt, total, prof_start,
					      false);

		pthread_mutex_lock(&q->lock);
		if (gen != q->gen) {
			pthread_mutex_unlock(&q->lock);
			goto next_batch;
		}
		if (ret != 0) {
			pthread_mutex_unlock(&q->lock);
			fabric_txq_fail_fd(fd, "async-tx-send-failed");
			goto next_batch;
		}

		for (i = 0; i < iovcnt; i++) {
			struct vrdma_fabric_tx_entry *ent =
				&q->entries[q->head];

			ent->fd = -1;
			ent->len = 0;
			q->head = (uint16_t)((q->head + 1U) %
					     VRDMA_FABRIC_TXQ_DEPTH);
			q->count--;
		}
		pthread_cond_broadcast(&q->cond);
		pthread_mutex_unlock(&q->lock);

next_batch:
		;
	}

	return NULL;
}

static int
fabric_txq_prepare(void)
{
	size_t total_len;
	uint32_t queues;
	uint32_t i;

	if (!fabric_async_tx_enabled())
		return -EOPNOTSUPP;

	fabric_txq_init_once();
	total_len = (size_t)VRDMA_FABRIC_TXQ_DEPTH *
		    VRDMA_FABRIC_TXQ_SLOT_SIZE;

	queues = fabric_channel_num;
	if (queues == 0)
		queues = 1;
	if (queues > VRDMA_FABRIC_CHANNELS_MAX)
		queues = VRDMA_FABRIC_CHANNELS_MAX;

	for (i = 0; i < queues; i++) {
		struct vrdma_fabric_tx_queue *q = &fabric_txqs[i];
		int rc;

		if (q->thread_started)
			continue;
		if (q->failed)
			return -ENOMEM;
		if (!q->bufs) {
			q->bufs = rte_zmalloc_socket("vrdma_fabric_txq",
						     total_len,
						     RTE_CACHE_LINE_SIZE,
						     SOCKET_ID_ANY);
			if (!q->bufs) {
				q->failed = true;
				RTE_LOG(WARNING, VRDMA_FABRIC,
					"async tx disabled: alloc failed queue=%u bytes=%zu depth=%u slot=%u\n",
					i, total_len, VRDMA_FABRIC_TXQ_DEPTH,
					VRDMA_FABRIC_TXQ_SLOT_SIZE);
				return -ENOMEM;
			}
		}

		pthread_mutex_lock(&q->lock);
		q->stop = false;
		fabric_txq_reset_locked(q);
		pthread_mutex_unlock(&q->lock);

		rc = pthread_create(&q->thread, NULL, fabric_txq_worker, q);
		if (rc != 0) {
			RTE_LOG(WARNING, VRDMA_FABRIC,
				"async tx disabled: thread create failed queue=%u rc=%d\n",
				i, rc);
			q->failed = true;
			return -1;
		}
		q->thread_started = true;
	}

	RTE_LOG(INFO, VRDMA_FABRIC,
		"async tx enabled queues=%u depth=%u slot=%u drain_batch=%u copy_max=%zu wr_batch_copy_max=%zu\n",
		queues, VRDMA_FABRIC_TXQ_DEPTH, VRDMA_FABRIC_TXQ_SLOT_SIZE,
		fabric_txq_drain_batch_limit(),
		fabric_async_tx_copy_max(), fabric_async_tx_wr_batch_copy_max());
	return 0;
}

static void
fabric_txq_drop_fd(int fd, const char *reason)
{
	struct vrdma_fabric_tx_queue *q;
	uint16_t old_count;

	if (fd < 0)
		return;

	q = fabric_txq_for_fd(fd);
	if (!q->thread_started)
		return;

	pthread_mutex_lock(&q->lock);
	old_count = q->count;
	if (old_count) {
		q->gen++;
		fabric_txq_reset_locked(q);
		RTE_LOG(WARNING, VRDMA_FABRIC,
			"async tx drop fd=%d queue=%u pending=%u reason=%s\n",
			fd, q->queue_id, old_count,
			reason ? reason : "(unknown)");
	}
	pthread_cond_broadcast(&q->cond);
	pthread_mutex_unlock(&q->lock);
}

static int
fabric_txq_enqueue_iov(int fd, struct iovec *iov, int iovcnt, size_t total)
{
	struct vrdma_fabric_tx_queue *q;
	struct vrdma_fabric_tx_entry *ent;
	uint8_t *dst;
	size_t copied = 0;
	size_t copy_max;
	uint64_t prof_start;
	int i;

	if (iovcnt <= 0 || total == 0 || total > VRDMA_FABRIC_TXQ_SLOT_SIZE)
		return -EOPNOTSUPP;
	copy_max = fabric_wr_batch_flushing ?
		fabric_async_tx_wr_batch_copy_max() : fabric_async_tx_copy_max();
	if (copy_max == 0 || total > copy_max)
		return -EOPNOTSUPP;

	q = fabric_txq_for_fd(fd);
	pthread_mutex_lock(&q->lock);
	if (!fabric_async_tx_active_fd(fd)) {
		pthread_mutex_unlock(&q->lock);
		return -EOPNOTSUPP;
	}
	if (q->count >= VRDMA_FABRIC_TXQ_DEPTH) {
		pthread_mutex_unlock(&q->lock);
		fabric_profile_count(VRDMA_FABRIC_CNT_TXQ_EAGAIN, total, 0, 0);
		return -EAGAIN;
	}
	prof_start = vrdma_profile_tsc();

	ent = &q->entries[q->tail];
	dst = fabric_txq_slot_buf(q, q->tail);
	if (!dst) {
		pthread_mutex_unlock(&q->lock);
		return -1;
	}

	for (i = 0; i < iovcnt; i++) {
		if (!iov[i].iov_len)
			continue;
		memcpy(dst + copied, iov[i].iov_base, iov[i].iov_len);
		copied += iov[i].iov_len;
	}
	if (copied != total) {
		pthread_mutex_unlock(&q->lock);
		return -1;
	}

	ent->fd = fd;
	ent->len = total;
	q->tail = (uint16_t)((q->tail + 1U) % VRDMA_FABRIC_TXQ_DEPTH);
	q->count++;
	fabric_profile_count(VRDMA_FABRIC_CNT_TXQ_ENQUEUE, total,
			     q->count, q->queue_id);
	pthread_cond_signal(&q->cond);
	pthread_mutex_unlock(&q->lock);
	fabric_profile_add(VRDMA_FABRIC_PROF_TXQ_ENQUEUE, prof_start, total);
	return 0;
}

static void
fabric_txq_stop_worker(void)
{
	int client_fds[VRDMA_FABRIC_MAX_BACKENDS];
	int channel_fds[VRDMA_FABRIC_CHANNELS_MAX];
	int i;

	fabric_txq_init_once();
	for (i = 0; i < VRDMA_FABRIC_CHANNELS_MAX; i++) {
		if (fabric_txqs[i].thread_started)
			break;
	}
	if (i == VRDMA_FABRIC_CHANNELS_MAX)
		return;

	for (i = 0; i < VRDMA_FABRIC_CHANNELS_MAX; i++)
		channel_fds[i] = fabric_channels[i].fd;
	for (i = 0; i < VRDMA_FABRIC_MAX_BACKENDS; i++)
		client_fds[i] = fabric_clients[i].fd;

	for (i = 0; i < VRDMA_FABRIC_CHANNELS_MAX; i++) {
		struct vrdma_fabric_tx_queue *q = &fabric_txqs[i];

		if (!q->thread_started)
			continue;
		pthread_mutex_lock(&q->lock);
		q->stop = true;
		q->gen++;
		fabric_txq_reset_locked(q);
		pthread_cond_broadcast(&q->cond);
		pthread_mutex_unlock(&q->lock);
	}

	for (i = 0; i < VRDMA_FABRIC_CHANNELS_MAX; i++) {
		if (channel_fds[i] >= 0)
			shutdown(channel_fds[i], SHUT_RDWR);
	}
	for (i = 0; i < VRDMA_FABRIC_MAX_BACKENDS; i++) {
		if (client_fds[i] >= 0)
			shutdown(client_fds[i], SHUT_RDWR);
	}

	for (i = 0; i < VRDMA_FABRIC_CHANNELS_MAX; i++) {
		struct vrdma_fabric_tx_queue *q = &fabric_txqs[i];

		if (!q->thread_started)
			continue;
		pthread_join(q->thread, NULL);
		q->thread_started = false;
		q->stop = false;
		q->gen = 0;
		pthread_mutex_lock(&q->lock);
		fabric_txq_reset_locked(q);
		pthread_mutex_unlock(&q->lock);
	}
}

static struct vrdma_fabric_remote *
fabric_remote_get(int backend_id, bool create)
{
	int i;

	for (i = 0; i < VRDMA_FABRIC_MAX_BACKENDS; i++) {
		if (remote_backends[i].backend_id == backend_id)
			return &remote_backends[i];
	}
	if (!create)
		return NULL;
	for (i = 0; i < VRDMA_FABRIC_MAX_BACKENDS; i++) {
		if (remote_backends[i].backend_id < 0) {
			remote_backends[i].backend_id = backend_id;
			return &remote_backends[i];
		}
	}
	return NULL;
}

static void
fabric_remote_clear(struct vrdma_fabric_remote *remote)
{
	int i;

	if (!remote)
		return;
	for (i = 0; i < RTE_VHOST_MEMORY_MAX_NREGIONS; i++) {
		if (remote->maps[i]) {
			munmap(remote->maps[i], remote->map_len[i]);
			remote->maps[i] = NULL;
			remote->map_len[i] = 0;
		}
		if (remote->mem.fds[i] >= 0) {
			close(remote->mem.fds[i]);
			remote->mem.fds[i] = -1;
		}
	}
	for (i = 0; i < VRDMA_MAX_MR; i++) {
		if (remote->mrs[i]) {
			rte_free(remote->mrs[i]->pages);
			rte_free(remote->mrs[i]);
			remote->mrs[i] = NULL;
		}
	}
	memset(&remote->mem, 0, sizeof(remote->mem));
}

static bool
fabric_gid_is_zero(const uint8_t *gid)
{
	int i;

	for (i = 0; i < 16; i++) {
		if (gid[i] != 0)
			return false;
	}
	return true;
}

static int
fabric_gid_add(int backend_id, const uint8_t *gid)
{
	int i;
	char gid_buf[40];

	if (fabric_gid_is_zero(gid))
		return 0;
	for (i = 0; i < (int)RTE_DIM(gid_routes); i++) {
		if (gid_routes[i].valid &&
		    gid_routes[i].backend_id != backend_id &&
		    memcmp(gid_routes[i].gid, gid, sizeof(gid_routes[i].gid)) == 0) {
			vrdma_format_gid(gid, gid_buf, sizeof(gid_buf));
			RTE_LOG(ERR, VRDMA_FABRIC,
				"gid collision: gid=%s existing_backend=%d new_backend=%d slot=%d\n",
				gid_buf, gid_routes[i].backend_id, backend_id, i);
			return -1;
		}
	}
	for (i = 0; i < (int)RTE_DIM(gid_routes); i++) {
		if (gid_routes[i].valid &&
		    gid_routes[i].backend_id == backend_id &&
		    memcmp(gid_routes[i].gid, gid, sizeof(gid_routes[i].gid)) == 0)
			return 0;
	}
	for (i = 0; i < (int)RTE_DIM(gid_routes); i++) {
		if (!gid_routes[i].valid) {
			gid_routes[i].valid = true;
			gid_routes[i].backend_id = backend_id;
			memcpy(gid_routes[i].gid, gid, sizeof(gid_routes[i].gid));
			vrdma_format_gid(gid, gid_buf, sizeof(gid_buf));
			RTE_LOG(INFO, VRDMA_FABRIC,
				"gid add backend=%d gid=%s slot=%d local_backend=%d broker=%d\n",
				backend_id, gid_buf, i, fabric_backend_id, fabric_is_broker);
			return 0;
		}
	}

	return -1;
}

static void
fabric_gid_del(int backend_id, const uint8_t *gid)
{
	int i;
	char gid_buf[40];

	vrdma_format_gid(gid, gid_buf, sizeof(gid_buf));

	for (i = 0; i < (int)RTE_DIM(gid_routes); i++) {
		if (gid_routes[i].valid &&
		    gid_routes[i].backend_id == backend_id &&
		    memcmp(gid_routes[i].gid, gid, sizeof(gid_routes[i].gid)) == 0) {
			RTE_LOG(INFO, VRDMA_FABRIC,
				"gid del backend=%d gid=%s slot=%d local_backend=%d broker=%d\n",
				backend_id, gid_buf, i, fabric_backend_id, fabric_is_broker);
			gid_routes[i].valid = false;
			memset(gid_routes[i].gid, 0, sizeof(gid_routes[i].gid));
			gid_routes[i].backend_id = -1;
			return;
		}
	}
}

static void
fabric_gid_purge_backend(int backend_id)
{
	int i;

	for (i = 0; i < (int)RTE_DIM(gid_routes); i++) {
		if (gid_routes[i].valid && gid_routes[i].backend_id == backend_id) {
			char gid_buf[40];

			vrdma_format_gid(gid_routes[i].gid, gid_buf, sizeof(gid_buf));
			RTE_LOG(INFO, VRDMA_FABRIC,
				"gid purge backend=%d gid=%s slot=%d local_backend=%d broker=%d\n",
				backend_id, gid_buf, i, fabric_backend_id, fabric_is_broker);
			gid_routes[i].valid = false;
			memset(gid_routes[i].gid, 0, sizeof(gid_routes[i].gid));
			gid_routes[i].backend_id = -1;
		}
	}
}

static void
fabric_peer_purge_backend(int backend_id)
{
	int i;

	for (i = 0; i < VRDMA_MAX_QP; i++) {
		if (peer_table[i] && peer_table[i]->is_remote &&
		    peer_table[i]->backend_id == backend_id) {
			RTE_LOG(INFO, VRDMA_FABRIC,
				"peer purge table=peer_table backend=%d qpn=%d local_backend=%d broker=%d\n",
				backend_id, i, fabric_backend_id, fabric_is_broker);
			rte_free(peer_table[i]);
			peer_table[i] = NULL;
		}
		if (peer_remote_table[i] && peer_remote_table[i]->is_remote &&
		    peer_remote_table[i]->backend_id == backend_id) {
			RTE_LOG(INFO, VRDMA_FABRIC,
				"peer purge table=peer_remote backend=%d qpn=%d local_backend=%d broker=%d\n",
				backend_id, i, fabric_backend_id, fabric_is_broker);
			rte_free(peer_remote_table[i]);
			peer_remote_table[i] = NULL;
		}
		if (remote_qpn_backend_hint[i] == backend_id)
			remote_qpn_backend_hint[i] = -1;
	}
}

static void
fabric_client_set_backend(int fd, int backend_id)
{
	int idx;
	uint32_t channel_id;
	struct vrdma_fabric_client *client;

	if (fabric_is_broker && fabric_backend_id >= 0 &&
	    backend_id == fabric_backend_id) {
		RTE_LOG(ERR, VRDMA_FABRIC,
			"backend-id collision with broker/local backend: backend=%d fd=%d; closing client. Use globally unique -b ids on every backend.\n",
			backend_id, fd);
		idx = fabric_client_idx_for_fd(fd);
		if (idx >= 0)
			fabric_client_remove_idx(idx);
		return;
	}

	client = fabric_client_for_fd(fd);
	if (client) {
		client->backend_id = backend_id;
		channel_id = client->channel_id;
		RTE_LOG(INFO, VRDMA_FABRIC,
			"client set backend fd=%d backend=%d channel=%u broker=%d\n",
			fd, backend_id, channel_id, fabric_is_broker);
	}
}

static int
fabric_rkey_to_idx(uint32_t rkey)
{
	if (rkey < 0x2000)
		return -1;
	rkey -= 0x2000;
	if (rkey >= VRDMA_MAX_MR)
		return -1;
	return (int)rkey;
}

static bool
fabric_resp_batch_buf_for_fd(int fd, uint8_t **buf, size_t *len,
			     uint32_t *count)
{
	struct vrdma_fabric_channel *ch;
	struct vrdma_fabric_client *client;

	if (!buf || !len || !count)
		return false;

	if (!fabric_is_broker) {
		ch = fabric_channel_for_fd(fd);
		if (!ch)
			return false;
		*buf = ch->resp_batch;
		*len = ch->resp_batch_len;
		*count = ch->resp_batch_count;
		return true;
	}

	client = fabric_client_for_fd(fd);
	if (!client)
		return false;
	*buf = client->resp_batch;
	*len = client->resp_batch_len;
	*count = client->resp_batch_count;
	return true;
}

static void
fabric_resp_batch_save_for_fd(int fd, size_t len, uint32_t count)
{
	struct vrdma_fabric_channel *ch;
	struct vrdma_fabric_client *client;

	if (!fabric_is_broker) {
		ch = fabric_channel_for_fd(fd);
		if (!ch)
			return;
		ch->resp_batch_len = len;
		ch->resp_batch_count = count;
		return;
	}

	client = fabric_client_for_fd(fd);
	if (!client)
		return;
	client->resp_batch_len = len;
	client->resp_batch_count = count;
}

static int
fabric_resp_batch_flush_fd(int fd, enum vrdma_fabric_flush_reason reason)
{
	uint8_t *buf;
	size_t len;
	uint32_t count;
	struct iovec iov;
	int ret;

	if (!fabric_resp_batch_buf_for_fd(fd, &buf, &len, &count))
		return 0;
	if (!len)
		return 0;

	iov.iov_base = buf;
	iov.iov_len = len;
	fabric_profile_count(fabric_resp_flush_counter(reason), len, count, 0);
	fabric_resp_batch_flushing = true;
	/*
	 * Keep tiny no-payload WR_RESP batches aggregated, but bypass the
	 * async tx queue on latency-sensitive flush points. This specifically
	 * targets 4KB WRITE completion responses without affecting larger data
	 * responses, which do not use resp_batch.
	 */
	if (fabric_resp_batch_should_sync_send(len, count, reason))
		ret = fabric_send_iov_sync(fd, &iov, 1);
	else
		ret = fabric_send_iov(fd, &iov, 1, NULL, 0);
	fabric_resp_batch_flushing = false;
	if (ret == 0)
		fabric_resp_batch_save_for_fd(fd, 0, 0);
	return ret;
}

static int
fabric_resp_batch_queue_fd(int fd, const struct vrdma_fabric_msg_hdr *hdr,
			   const struct vrdma_fabric_resp_msg *resp)
{
	uint8_t *buf;
	size_t len;
	uint32_t count;
	size_t msg_len = sizeof(*hdr) + sizeof(*resp);

	if (!fabric_resp_batch_enabled() || !fabric_is_tcp())
		return -EOPNOTSUPP;
	if (!hdr || !resp)
		return -1;
	if (!fabric_resp_batch_buf_for_fd(fd, &buf, &len, &count))
		return -1;
	if (len + msg_len > VRDMA_FABRIC_RESP_BATCH_MAX * msg_len) {
		int ret = fabric_resp_batch_flush_fd(fd,
						     VRDMA_FABRIC_FLUSH_FULL);

		if (ret != 0)
			return ret;
		if (!fabric_resp_batch_buf_for_fd(fd, &buf, &len, &count))
			return -1;
	}

	memcpy(buf + len, hdr, sizeof(*hdr));
	memcpy(buf + len + sizeof(*hdr), resp, sizeof(*resp));
	fabric_resp_batch_save_for_fd(fd, len + msg_len, count + 1);

	if (count + 1 >= VRDMA_FABRIC_RESP_BATCH_MAX)
		return fabric_resp_batch_flush_fd(fd,
						  VRDMA_FABRIC_FLUSH_FULL);
	return 0;
}

static bool
fabric_wr_batch_buf_for_fd(int fd, uint8_t **buf, size_t *len,
			   uint32_t *count,
			   enum vrdma_fabric_wr_batch_class *batch_class,
			   bool *sync_flush)
{
	struct vrdma_fabric_channel *ch;
	struct vrdma_fabric_client *client;

	if (!buf || !len || !count)
		return false;

	if (!fabric_is_broker) {
		ch = fabric_channel_for_fd(fd);
		if (!ch)
			return false;
		*buf = ch->wr_batch;
		*len = ch->wr_batch_len;
		*count = ch->wr_batch_count;
		if (batch_class)
			*batch_class = ch->wr_batch_class;
		if (sync_flush)
			*sync_flush = ch->wr_batch_sync_flush;
		return true;
	}

	client = fabric_client_for_fd(fd);
	if (!client)
		return false;
	*buf = client->wr_batch;
	*len = client->wr_batch_len;
	*count = client->wr_batch_count;
	if (batch_class)
		*batch_class = client->wr_batch_class;
	if (sync_flush)
		*sync_flush = client->wr_batch_sync_flush;
	return true;
}

static void
fabric_wr_batch_save_for_fd(int fd, size_t len, uint32_t count,
			    enum vrdma_fabric_wr_batch_class batch_class,
			    bool sync_flush)
{
	struct vrdma_fabric_channel *ch;
	struct vrdma_fabric_client *client;

	if (!len || !count) {
		batch_class = VRDMA_FABRIC_WR_BATCH_NONE;
		sync_flush = false;
	}

	if (!fabric_is_broker) {
		ch = fabric_channel_for_fd(fd);
		if (!ch)
			return;
		ch->wr_batch_len = len;
		ch->wr_batch_count = count;
		ch->wr_batch_class = batch_class;
		ch->wr_batch_sync_flush = sync_flush;
		return;
	}

	client = fabric_client_for_fd(fd);
	if (!client)
		return;
	client->wr_batch_len = len;
	client->wr_batch_count = count;
	client->wr_batch_class = batch_class;
	client->wr_batch_sync_flush = sync_flush;
}

static int
fabric_wr_batch_flush_fd(int fd, enum vrdma_fabric_flush_reason reason)
{
	uint8_t *buf;
	size_t len;
	uint32_t count;
	struct iovec iov;
	bool sync_flush;
	int ret;

	if (fabric_wr_batch_flushing)
		return 0;
	if (!fabric_wr_batch_buf_for_fd(fd, &buf, &len, &count, NULL,
					&sync_flush))
		return 0;
	if (!len)
		return 0;

	iov.iov_base = buf;
	iov.iov_len = len;
	fabric_profile_count(fabric_wr_flush_counter(reason), len, count, 0);
	fabric_wr_batch_flushing = true;
	if (sync_flush && fabric_wr_batch_sync_flush_enabled() && fabric_is_tcp()) {
		uint64_t prof_start = vrdma_profile_tsc();

		ret = fabric_send_iov_tcp_now(fd, &iov, 1, len, prof_start, false);
	} else {
		ret = fabric_send_iov(fd, &iov, 1, NULL, 0);
	}
	fabric_wr_batch_flushing = false;
	if (ret == 0)
		fabric_wr_batch_save_for_fd(fd, 0, 0,
					    VRDMA_FABRIC_WR_BATCH_NONE, false);
	return ret;
}

static int
fabric_msg_batch_queue_iov_fd(int fd, const struct iovec *msg_iov,
			      int msg_iovcnt, uint32_t data_len,
			      bool is_resp, bool sync_flush)
{
	uint8_t *buf;
	uint8_t *p;
	uint8_t *resp_buf;
	size_t len;
	size_t msg_len = 0;
	size_t resp_len;
	uint32_t count;
	uint32_t resp_count;
	uint32_t batch_max;
	enum vrdma_fabric_wr_batch_class batch_class;
	enum vrdma_fabric_wr_batch_class queued_class;
	uint64_t prof_start = 0;
	bool queued_sync_flush;
	int ret;
	int i;

	if (!fabric_wr_batch_enabled() || !fabric_is_tcp() ||
	    fabric_wr_batch_flushing)
		return -EOPNOTSUPP;
	if (!msg_iov || msg_iovcnt <= 0)
		return -EOPNOTSUPP;
	if (is_resp && (!data_len || data_len > fabric_resp_data_batch_max()))
		return -EOPNOTSUPP;

	if (!is_resp && data_len == 0)
		batch_class = VRDMA_FABRIC_WR_BATCH_SMALL;
	else {
		batch_class = fabric_wr_batch_class_for_len(data_len);
		if (batch_class == VRDMA_FABRIC_WR_BATCH_NONE)
			return -EOPNOTSUPP;
	}

	for (i = 0; i < msg_iovcnt; i++) {
		if (!msg_iov[i].iov_base && msg_iov[i].iov_len)
			return -1;
		msg_len += msg_iov[i].iov_len;
	}
	if (!msg_len || msg_len > VRDMA_FABRIC_WR_BATCH_MSG_MAX)
		return -EOPNOTSUPP;
	if (is_resp)
		prof_start = vrdma_profile_tsc();

	/*
	 * Keep the TCP stream order when a previous no-payload response is
	 * pending before this payload-bearing response.
	 */
	if (!fabric_resp_batch_flushing &&
	    fabric_resp_batch_buf_for_fd(fd, &resp_buf, &resp_len,
					 &resp_count) &&
	    resp_len) {
		ret = fabric_wr_batch_flush_fd(fd,
					       VRDMA_FABRIC_FLUSH_RESP_ORDER);
		if (ret != 0)
			return ret;
		ret = fabric_resp_batch_flush_fd(fd,
						 VRDMA_FABRIC_FLUSH_RESP_ORDER);
		if (ret != 0)
			return ret;
	}

	if (!fabric_wr_batch_buf_for_fd(fd, &buf, &len, &count,
					&queued_class, &queued_sync_flush))
		return -EOPNOTSUPP;

	if (len && queued_class != batch_class) {
		ret = fabric_wr_batch_flush_fd(fd,
					       VRDMA_FABRIC_FLUSH_CLASS_CHANGE);
		if (ret != 0)
			return ret;
		if (!fabric_wr_batch_buf_for_fd(fd, &buf, &len, &count,
						&queued_class, &queued_sync_flush))
			return -1;
	}

	if (len && queued_sync_flush != sync_flush) {
		ret = fabric_wr_batch_flush_fd(fd,
					       VRDMA_FABRIC_FLUSH_SYNC_CHANGE);
		if (ret != 0)
			return ret;
		if (!fabric_wr_batch_buf_for_fd(fd, &buf, &len, &count,
						&queued_class, &queued_sync_flush))
			return -1;
	}

	batch_max = fabric_wr_batch_max_for_class(batch_class);
	if (len && (len + msg_len > VRDMA_FABRIC_WR_BATCH_BUF_SIZE ||
		    count >= batch_max)) {
		ret = fabric_wr_batch_flush_fd(fd,
					       VRDMA_FABRIC_FLUSH_FULL);
		if (ret != 0)
			return ret;
		if (!fabric_wr_batch_buf_for_fd(fd, &buf, &len, &count,
						&queued_class, &queued_sync_flush))
			return -1;
	}

	p = buf + len;
	for (i = 0; i < msg_iovcnt; i++) {
		if (!msg_iov[i].iov_len)
			continue;
		memcpy(p, msg_iov[i].iov_base, msg_iov[i].iov_len);
		p += msg_iov[i].iov_len;
	}

	fabric_wr_batch_save_for_fd(fd, len + msg_len, count + 1,
				    batch_class, sync_flush);
	if (is_resp)
		fabric_profile_add(VRDMA_FABRIC_PROF_DATA_BATCH_QUEUE,
				   prof_start, msg_len);
	if (count + 1 >= batch_max)
		return fabric_wr_batch_flush_fd(fd,
						VRDMA_FABRIC_FLUSH_FULL);
	return 0;
}

static int
fabric_data_batch_queue_iov_fd(int fd, const struct iovec *msg_iov,
			       int msg_iovcnt, uint32_t data_len)
{
	uint32_t sync_max = fabric_resp_data_sync_flush_max();
	bool sync_flush = sync_max != 0 && data_len <= sync_max;

	return fabric_msg_batch_queue_iov_fd(fd, msg_iov, msg_iovcnt,
					     data_len, true, sync_flush);
}

static int
fabric_read_req_batch_queue_fd(int fd, const struct vrdma_fabric_msg_hdr *hdr,
			       const struct vrdma_fabric_wr_msg *wr)
{
	uint8_t *buf;
	uint8_t *p;
	uint8_t *resp_buf;
	size_t len;
	size_t resp_len;
	size_t msg_len = sizeof(*hdr) + sizeof(*wr);
	uint32_t count;
	uint32_t resp_count;
	uint32_t batch_max;
	enum vrdma_fabric_wr_batch_class queued_class;
	bool sync_flush = !fabric_read_req_async_enabled();
	bool queued_sync_flush;
	int ret;

	if (!fabric_read_req_batch_enabled() || !fabric_wr_batch_enabled() ||
	    !fabric_is_tcp() || fabric_wr_batch_flushing || !hdr || !wr)
		return -EOPNOTSUPP;

	if (!fabric_resp_batch_flushing &&
	    fabric_resp_batch_buf_for_fd(fd, &resp_buf, &resp_len,
					 &resp_count) &&
	    resp_len) {
		ret = fabric_wr_batch_flush_fd(fd,
					       VRDMA_FABRIC_FLUSH_RESP_ORDER);
		if (ret != 0)
			return ret;
		ret = fabric_resp_batch_flush_fd(fd,
						 VRDMA_FABRIC_FLUSH_RESP_ORDER);
		if (ret != 0)
			return ret;
	}

	if (!fabric_wr_batch_buf_for_fd(fd, &buf, &len, &count,
					&queued_class, &queued_sync_flush))
		return -EOPNOTSUPP;

	if (len && queued_class != VRDMA_FABRIC_WR_BATCH_SMALL) {
		ret = fabric_wr_batch_flush_fd(fd,
					       VRDMA_FABRIC_FLUSH_CLASS_CHANGE);
		if (ret != 0)
			return ret;
		if (!fabric_wr_batch_buf_for_fd(fd, &buf, &len, &count,
						&queued_class, &queued_sync_flush))
			return -1;
	}

	if (len && queued_sync_flush != sync_flush) {
		ret = fabric_wr_batch_flush_fd(fd,
					       VRDMA_FABRIC_FLUSH_SYNC_CHANGE);
		if (ret != 0)
			return ret;
		if (!fabric_wr_batch_buf_for_fd(fd, &buf, &len, &count,
						&queued_class, &queued_sync_flush))
			return -1;
	}

	batch_max = fabric_wr_batch_max_for_class(VRDMA_FABRIC_WR_BATCH_SMALL);
	if (len && (len + msg_len > VRDMA_FABRIC_WR_BATCH_BUF_SIZE ||
		    count >= batch_max)) {
		ret = fabric_wr_batch_flush_fd(fd,
					       VRDMA_FABRIC_FLUSH_FULL);
		if (ret != 0)
			return ret;
		if (!fabric_wr_batch_buf_for_fd(fd, &buf, &len, &count,
						&queued_class, &queued_sync_flush))
			return -1;
	}

	p = buf + len;
	memcpy(p, hdr, sizeof(*hdr));
	memcpy(p + sizeof(*hdr), wr, sizeof(*wr));
	fabric_wr_batch_save_for_fd(fd, len + msg_len, count + 1,
				    VRDMA_FABRIC_WR_BATCH_SMALL, sync_flush);

	if (count + 1 >= batch_max)
		return fabric_wr_batch_flush_fd(fd,
						VRDMA_FABRIC_FLUSH_FULL);
	return 0;
}

static int
fabric_wr_batch_queue_fd(int fd, const struct vrdma_fabric_msg_hdr *hdr,
			 const struct vrdma_fabric_wr_msg *wr,
			 const struct iovec *payload_iov,
			 int payload_iovcnt, uint32_t data_len)
{
	uint8_t *buf;
	uint8_t *p;
	size_t len;
	size_t msg_len;
	size_t payload_total = 0;
	uint32_t count;
	uint32_t batch_max;
	enum vrdma_fabric_wr_batch_class batch_class;
	enum vrdma_fabric_wr_batch_class queued_class;
	int i;

	if (!fabric_wr_batch_enabled() || !fabric_is_tcp() ||
	    fabric_wr_batch_flushing)
		return -EOPNOTSUPP;
	if (!hdr || !wr || wr->opcode != VRDMA_WR_RDMA_WRITE || data_len == 0)
		return -EOPNOTSUPP;
	batch_class = fabric_wr_batch_class_for_len(data_len);
	if (batch_class == VRDMA_FABRIC_WR_BATCH_NONE)
		return -EOPNOTSUPP;
	if (payload_iovcnt <= 0 || !payload_iov)
		return -EOPNOTSUPP;
	if (!fabric_wr_batch_buf_for_fd(fd, &buf, &len, &count,
					&queued_class, NULL))
		return -EOPNOTSUPP;

	for (i = 0; i < payload_iovcnt; i++) {
		if (!payload_iov[i].iov_base && payload_iov[i].iov_len)
			return -1;
		payload_total += payload_iov[i].iov_len;
	}
	if (payload_total != data_len)
		return -EOPNOTSUPP;

	msg_len = sizeof(*hdr) + sizeof(*wr) + data_len;
	if (msg_len > VRDMA_FABRIC_WR_BATCH_MSG_MAX)
		return -EOPNOTSUPP;

	if (len && queued_class != batch_class) {
		int ret = fabric_wr_batch_flush_fd(fd,
						   VRDMA_FABRIC_FLUSH_CLASS_CHANGE);

		if (ret != 0)
			return ret;
		if (!fabric_wr_batch_buf_for_fd(fd, &buf, &len, &count,
						&queued_class, NULL))
			return -1;
	}

	batch_max = fabric_wr_batch_max_for_class(batch_class);
	if (len && (len + msg_len > VRDMA_FABRIC_WR_BATCH_BUF_SIZE ||
		    count >= batch_max)) {
		int ret = fabric_wr_batch_flush_fd(fd,
						   VRDMA_FABRIC_FLUSH_FULL);

		if (ret != 0)
			return ret;
		if (!fabric_wr_batch_buf_for_fd(fd, &buf, &len, &count,
						&queued_class, NULL))
			return -1;
	}

	p = buf + len;
	memcpy(p, hdr, sizeof(*hdr));
	p += sizeof(*hdr);
	memcpy(p, wr, sizeof(*wr));
	p += sizeof(*wr);
	for (i = 0; i < payload_iovcnt; i++) {
		if (!payload_iov[i].iov_len)
			continue;
		memcpy(p, payload_iov[i].iov_base, payload_iov[i].iov_len);
		p += payload_iov[i].iov_len;
	}

	fabric_wr_batch_save_for_fd(fd, len + msg_len, count + 1,
				    batch_class, true);
	if (count + 1 >= batch_max)
		return fabric_wr_batch_flush_fd(fd,
						VRDMA_FABRIC_FLUSH_FULL);
	return 0;
}

int
vrdma_fabric_v1_flush_tx(void)
{
	int ret = 0;
	int i;

	if (!fabric_is_tcp() || fabric_wr_batch_flushing)
		return 0;

	if (!fabric_is_broker) {
		uint32_t ch;

		for (ch = 0; ch < fabric_channel_num; ch++) {
			if (fabric_channels[ch].fd < 0)
				continue;
			if (fabric_wr_batch_flush_fd(fabric_channels[ch].fd,
						     VRDMA_FABRIC_FLUSH_EXPLICIT) != 0)
				ret = -1;
		}
		return ret;
	}

	for (i = 0; i < VRDMA_FABRIC_MAX_BACKENDS; i++) {
		struct vrdma_fabric_client *c = &fabric_clients[i];

		if (c->fd < 0)
			continue;
		if (fabric_wr_batch_flush_fd(c->fd,
					      VRDMA_FABRIC_FLUSH_EXPLICIT) != 0)
			ret = -1;
	}
	return ret;
}

static int
fabric_send_iov_tcp_now(int fd, struct iovec *iov, int iovcnt,
			size_t total, uint64_t prof_start,
			bool allow_zerocopy)
{
	struct iovec local_iov[VRDMA_FABRIC_TCP_SEND_IOV_MAX];
	size_t sent_total = 0;
	uint64_t eagain_count = 0;
	uint64_t partial_count = 0;
	int cur = 0;
	int flags;
	bool use_zerocopy;
	bool zc_used = false;
	ssize_t ret;
	struct msghdr msg;

	if (iovcnt > (int)RTE_DIM(local_iov))
		return -1;

	memcpy(local_iov, iov, sizeof(*iov) * iovcnt);
	use_zerocopy = allow_zerocopy && fabric_tcp_zc_usable() &&
		total >= fabric_tcp_zerocopy_min();

	while (sent_total < total) {
		flags = MSG_NOSIGNAL | MSG_DONTWAIT;
		if (use_zerocopy)
			flags |= MSG_ZEROCOPY;
		if (fabric_tcp_msg_more_enabled() &&
		    (iovcnt - cur > 1 || sent_total > 0))
			flags |= MSG_MORE;

		if (use_zerocopy) {
			memset(&msg, 0, sizeof(msg));
			msg.msg_iov = &local_iov[cur];
			msg.msg_iovlen = iovcnt - cur;
			ret = sendmsg(fd, &msg, flags);
		} else if (iovcnt - cur == 1) {
			ret = send(fd, local_iov[cur].iov_base,
				   local_iov[cur].iov_len, flags);
		} else {
			memset(&msg, 0, sizeof(msg));
			msg.msg_iov = &local_iov[cur];
			msg.msg_iovlen = (size_t)(iovcnt - cur);
			ret = sendmsg(fd, &msg, flags);
		}
		if (ret < 0) {
			if (errno == EINTR)
				continue;
			if (use_zerocopy &&
			    (errno == ENOBUFS || errno == EOPNOTSUPP ||
			     errno == EINVAL)) {
				use_zerocopy = false;
				continue;
			}
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				eagain_count++;
				continue;
			}
			return -1;
		}
		if (ret == 0)
			return -1;
		if (use_zerocopy)
			zc_used = true;
		sent_total += (size_t)ret;
		if (sent_total < total)
			partial_count++;
		while (cur < iovcnt && ret >= (ssize_t)local_iov[cur].iov_len) {
			ret -= (ssize_t)local_iov[cur].iov_len;
			cur++;
		}
		if (cur < iovcnt && ret > 0) {
			local_iov[cur].iov_base =
				(uint8_t *)local_iov[cur].iov_base + ret;
			local_iov[cur].iov_len -= (size_t)ret;
		}
	}

	fabric_profile_add_detail(VRDMA_FABRIC_PROF_SEND_IOV, prof_start, total,
				  eagain_count, partial_count);
	if (zc_used)
		fabric_tcp_zc_wait_complete(fd);
	return 0;
}

static int
fabric_send_iov_tcp(int fd, struct iovec *iov, int iovcnt,
		    size_t total, uint64_t prof_start)
{
	int ret;

	/*
	 * Flush queued batches before ordinary messages to preserve stream order.
	 * Keep the WR and completion response queues independently drained; 64B
	 * RDMA_WRITE is very sensitive to delayed CQE returns.
	 */
	if (!fabric_wr_batch_flushing) {
		ret = fabric_wr_batch_flush_fd(fd,
					       VRDMA_FABRIC_FLUSH_ORDINARY_SEND);
		if (ret != 0)
			return ret;
	}
	if (!fabric_resp_batch_flushing) {
		ret = fabric_resp_batch_flush_fd(fd,
						 VRDMA_FABRIC_FLUSH_ORDINARY_SEND);
		if (ret != 0)
			return ret;
	}

	ret = fabric_txq_enqueue_iov(fd, iov, iovcnt, total);
	if (ret == 0)
		return 0;
	if (ret != -EAGAIN && ret != -EOPNOTSUPP)
		return ret;

	ret = fabric_txq_wait_fd_idle(fd);
	if (ret != 0)
		return ret;

	fabric_profile_count(VRDMA_FABRIC_CNT_TXQ_SYNC_FALLBACK, total, ret, 0);
	return fabric_send_iov_tcp_now(fd, iov, iovcnt, total, prof_start, true);
}

static int
fabric_send_iov_unix(int fd, struct iovec *iov, int iovcnt,
		     const int *fds, int nfds, size_t total,
		     uint64_t prof_start)
{
	struct msghdr msg;
	char cmsgbuf[CMSG_SPACE(sizeof(int) * RTE_VHOST_MEMORY_MAX_NREGIONS)];
	struct cmsghdr *cmsg;
	ssize_t ret;

	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = iov;
	msg.msg_iovlen = iovcnt;

	if (nfds > 0 && fds) {
		memset(cmsgbuf, 0, sizeof(cmsgbuf));
		msg.msg_control = cmsgbuf;
		msg.msg_controllen = CMSG_SPACE(sizeof(int) * nfds);
		cmsg = CMSG_FIRSTHDR(&msg);
		cmsg->cmsg_level = SOL_SOCKET;
		cmsg->cmsg_type = SCM_RIGHTS;
		cmsg->cmsg_len = CMSG_LEN(sizeof(int) * nfds);
		memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * nfds);
	}

	ret = sendmsg(fd, &msg, MSG_NOSIGNAL);
	if (ret < 0)
		return -1;
	fabric_profile_add(VRDMA_FABRIC_PROF_SEND_IOV, prof_start, total);
	return 0;
}

static int
fabric_send_iov(int fd, struct iovec *iov, int iovcnt,
		const int *fds, int nfds)
{
	size_t total = 0;
	uint64_t prof_start;
	int i;

	for (i = 0; i < iovcnt; i++)
		total += iov[i].iov_len;
	prof_start = vrdma_profile_tsc();

	if (fabric_is_tcp()) {
		if (nfds > 0)
			return -1;
		return fabric_send_iov_tcp(fd, iov, iovcnt, total, prof_start);
	}

	return fabric_send_iov_unix(fd, iov, iovcnt, fds, nfds, total,
				    prof_start);
}

static int
fabric_send_iov_sync(int fd, struct iovec *iov, int iovcnt)
{
	size_t total = 0;
	uint64_t prof_start;
	int ret;
	int i;

	for (i = 0; i < iovcnt; i++)
		total += iov[i].iov_len;
	prof_start = vrdma_profile_tsc();

	if (fabric_is_tcp()) {
		if (!fabric_wr_batch_flushing) {
			ret = fabric_wr_batch_flush_fd(fd,
						       VRDMA_FABRIC_FLUSH_ORDINARY_SEND);
			if (ret != 0)
				return ret;
		}
		if (!fabric_resp_batch_flushing) {
			ret = fabric_resp_batch_flush_fd(fd,
							 VRDMA_FABRIC_FLUSH_ORDINARY_SEND);
			if (ret != 0)
				return ret;
		}
		ret = fabric_txq_wait_fd_idle(fd);
		if (ret != 0)
			return ret;
		return fabric_send_iov_tcp_now(fd, iov, iovcnt, total,
					       prof_start, true);
	}

	return fabric_send_iov_unix(fd, iov, iovcnt, NULL, 0, total,
				    prof_start);
}

static int
fabric_broadcast(const struct vrdma_fabric_msg_hdr *hdr,
		 const void *payload, uint32_t payload_len,
		 const int *fds, int nfds, int exclude_backend)
{
	int i;
	int sent = 0;

	for (i = 0; i < VRDMA_FABRIC_MAX_BACKENDS; i++) {
		struct vrdma_fabric_client *c = &fabric_clients[i];
		struct iovec iov[2];

		if (c->fd < 0 || c->backend_id < 0)
			continue;
		if (exclude_backend >= 0 && c->backend_id == exclude_backend)
			continue;

		iov[0].iov_base = (void *)(uintptr_t)hdr;
		iov[0].iov_len = sizeof(*hdr);
		iov[1].iov_base = (void *)(uintptr_t)payload;
		iov[1].iov_len = payload_len;
		fabric_resp_batch_flush_fd(c->fd, VRDMA_FABRIC_FLUSH_ORDINARY_SEND);
		if (fabric_send_iov(c->fd, iov, 2, fds, nfds) == 0)
			sent++;
	}

	return sent ? 0 : -1;
}

static int
fabric_broadcast_iov(struct iovec *iov, int iovcnt,
		     const int *fds, int nfds,
		     int exclude_backend)
{
	int i;
	int sent = 0;

	for (i = 0; i < VRDMA_FABRIC_MAX_BACKENDS; i++) {
		struct vrdma_fabric_client *c = &fabric_clients[i];

		if (c->fd < 0 || c->backend_id < 0)
			continue;
		if (exclude_backend >= 0 && c->backend_id == exclude_backend)
			continue;
		fabric_resp_batch_flush_fd(c->fd, VRDMA_FABRIC_FLUSH_ORDINARY_SEND);
		if (fabric_send_iov(c->fd, iov, iovcnt, fds, nfds) == 0)
			sent++;
	}

	return sent ? 0 : -1;
}

static int
fabric_copy_iov_to_buf(void *dst, uint32_t dst_len,
		       const struct iovec *iov, int iovcnt)
{
	uint8_t *out = dst;
	uint32_t copied = 0;
	int i;

	if ((!dst_len && iovcnt != 0) || (dst_len && (!dst || !iov)))
		return -EINVAL;

	for (i = 0; i < iovcnt; i++) {
		uint32_t len;

		if (iov[i].iov_len > UINT32_MAX)
			return -E2BIG;
		len = (uint32_t)iov[i].iov_len;
		if (len > dst_len - copied)
			return -EINVAL;
		if (len)
			memcpy(out + copied, iov[i].iov_base, len);
		copied += len;
	}

	return copied == dst_len ? 0 : -EINVAL;
}

static int
fabric_send_iov_to_backend_channel(int backend_id, uint32_t channel_id,
				   struct iovec *iov, int iovcnt,
				   const int *fds, int nfds)
{
	struct vrdma_fabric_client *c;

	c = fabric_client_for_backend_channel(backend_id, channel_id);
	if (!c)
		return -1;
	fabric_resp_batch_flush_fd(c->fd, VRDMA_FABRIC_FLUSH_ORDINARY_SEND);
	return fabric_send_iov(c->fd, iov, iovcnt, fds, nfds);
}

static uint32_t
fabric_wr_channel_key(const struct vrdma_fabric_wr_msg *wr)
{
	if (!wr)
		return 0;
	if (wr->src_qpn)
		return wr->src_qpn;
	return wr->qpn;
}

static const char *
fabric_qp_table_name(struct vrdma_fabric_peer **slot, uint32_t qpn)
{
	return slot == &peer_remote_table[qpn] ? "peer_remote" : "peer_table";
}

static struct vrdma_fabric_peer **
fabric_qp_reg_pick_slot(uint32_t qpn)
{
	if (peer_table[qpn] && !peer_table[qpn]->is_remote)
		return &peer_remote_table[qpn];

	if (peer_remote_table[qpn]) {
		rte_free(peer_remote_table[qpn]);
		peer_remote_table[qpn] = NULL;
	}
	return &peer_table[qpn];
}

static bool
fabric_qp_epoch_matches(const struct vrdma_fabric_peer *peer, uint64_t epoch)
{
	return peer->qp_epoch == 0 || epoch == 0 || peer->qp_epoch == epoch;
}

static bool
fabric_qp_unreg_stale(const struct vrdma_fabric_peer *peer,
		      uint64_t gen, uint64_t epoch)
{
	if (peer->qp_epoch && epoch && peer->qp_epoch != epoch)
		return true;
	if (peer->qp_gen && peer->qp_gen != gen)
		return true;
	return false;
}

static bool
fabric_qp_try_unreg(struct vrdma_fabric_peer **slot, uint32_t qpn,
		    uint64_t gen, uint64_t epoch, int backend_id,
		    const char *table)
{
	struct vrdma_fabric_peer *peer = *slot;

	if (!peer || !peer->is_remote || peer->backend_id != backend_id)
		return false;
	if (fabric_qp_unreg_stale(peer, gen, epoch)) {
		RTE_LOG(WARNING, VRDMA_FABRIC,
			"qp unreg ignored stale backend=%d qpn=%u msg_gen=%llu msg_epoch=%llu peer_gen=%llu peer_epoch=%llu table=%s local_backend=%d broker=%d\n",
			backend_id, qpn, (unsigned long long)gen,
			(unsigned long long)epoch,
			(unsigned long long)peer->qp_gen,
			(unsigned long long)peer->qp_epoch,
			table, fabric_backend_id, fabric_is_broker);
		return false;
	}

	RTE_LOG(INFO, VRDMA_FABRIC,
		"qp unreg applied backend=%d qpn=%u gen=%llu table=%s local_backend=%d broker=%d\n",
		backend_id, qpn, (unsigned long long)gen, table,
		fabric_backend_id, fabric_is_broker);
	rte_free(peer);
	*slot = NULL;
	return true;
}

static void
fabric_handle_qp_reg(uint32_t qpn, uint64_t gen, uint64_t epoch, int backend_id)
{
	struct vrdma_fabric_peer **slot;
	struct vrdma_fabric_peer *p;

	if (qpn >= VRDMA_MAX_QP)
		return;

	remote_qpn_backend_hint[qpn] = backend_id;
	slot = fabric_qp_reg_pick_slot(qpn);

	if (*slot) {
		if ((*slot)->backend_id == backend_id) {
			bool same_epoch = fabric_qp_epoch_matches(*slot, epoch);

			if ((*slot)->qp_gen == gen && same_epoch)
				return;
			if (same_epoch && (*slot)->qp_gen &&
			    (gen == 0 || gen < (*slot)->qp_gen)) {
				RTE_LOG(WARNING, VRDMA_FABRIC,
					"qp reg ignored stale backend=%d qpn=%u gen=%llu current_gen=%llu table=%s local_backend=%d broker=%d\n",
					backend_id, qpn,
					(unsigned long long)gen,
					(unsigned long long)(*slot)->qp_gen,
					fabric_qp_table_name(slot, qpn),
					fabric_backend_id, fabric_is_broker);
				return;
			}
			if (!same_epoch) {
				RTE_LOG(INFO, VRDMA_FABRIC,
					"qp reg epoch rollover backend=%d qpn=%u old_epoch=%llu new_epoch=%llu table=%s local_backend=%d broker=%d\n",
					backend_id, qpn,
					(unsigned long long)(*slot)->qp_epoch,
					(unsigned long long)epoch,
					fabric_qp_table_name(slot, qpn),
					fabric_backend_id, fabric_is_broker);
			}
			(*slot)->qp_gen = gen;
			if (epoch)
				(*slot)->qp_epoch = epoch;
			RTE_LOG(INFO, VRDMA_FABRIC,
				"qp reg refreshed backend=%d qpn=%u gen=%llu epoch=%llu table=%s local_backend=%d broker=%d\n",
				backend_id, qpn, (unsigned long long)gen,
				(unsigned long long)(*slot)->qp_epoch,
				fabric_qp_table_name(slot, qpn),
				fabric_backend_id, fabric_is_broker);
			return;
		}
		rte_free(*slot);
		*slot = NULL;
	}

	p = rte_zmalloc("vrdma_peer", sizeof(*p), 0);
	if (!p)
		return;
	p->backend_id = backend_id;
	p->qpn = qpn;
	p->qp_gen = gen;
	p->qp_epoch = epoch;
	p->dev = NULL;
	p->is_remote = true;
	remote_qpn_backend_hint[qpn] = backend_id;
	*slot = p;
	RTE_LOG(INFO, VRDMA_FABRIC,
		"qp reg applied backend=%d qpn=%u gen=%llu epoch=%llu table=%s local_backend=%d broker=%d\n",
		backend_id, qpn, (unsigned long long)gen,
		(unsigned long long)epoch, fabric_qp_table_name(slot, qpn),
		fabric_backend_id, fabric_is_broker);
}

static void
fabric_handle_qp_unreg(uint32_t qpn, uint64_t gen, uint64_t epoch, int backend_id)
{
	if (qpn >= VRDMA_MAX_QP)
		return;

	if (fabric_qp_try_unreg(&peer_remote_table[qpn], qpn, gen, epoch,
				backend_id, "peer_remote"))
		return;

	if (!peer_table[qpn])
		return;
	fabric_qp_try_unreg(&peer_table[qpn], qpn, gen, epoch, backend_id,
			    "peer_table");
}

static void
fabric_relay_if_broker(const struct vrdma_fabric_msg_hdr *hdr,
		       const uint8_t *payload, uint32_t payload_len,
		       int *fds, int nfds)
{
	if (!fabric_is_broker)
		return;
	fabric_broadcast(hdr, payload, payload_len, fds, nfds,
			 hdr->src_backend);
}

static bool
fabric_msg_from_peer(int src_backend)
{
	return src_backend != fabric_backend_id;
}


static bool
fabric_should_deliver_local(const struct vrdma_fabric_msg_hdr *hdr)
{
	return !fabric_is_broker || hdr->dst_backend == fabric_backend_id;
}

static void
fabric_relay_to_backend(const struct vrdma_fabric_msg_hdr *hdr,
			const uint8_t *payload, uint32_t payload_len)
{
	if (!fabric_is_broker || hdr->dst_backend < 0 ||
	    hdr->dst_backend == fabric_backend_id)
		return;
	fabric_send_iov_to_backend_channel(hdr->dst_backend,
					   hdr->flags &
					   VRDMA_FABRIC_MSG_FLAG_CHANNEL_MASK,
					   (struct iovec[]) {
						{ .iov_base = (void *)(uintptr_t)hdr,
						  .iov_len = sizeof(*hdr) },
						{ .iov_base = (void *)(uintptr_t)payload,
						  .iov_len = payload_len },
					   }, 2, NULL, 0);
}

static void
fabric_dispatch_wr(const struct vrdma_fabric_msg_hdr *hdr,
		   const uint8_t *payload, uint32_t payload_len,
		   const struct vrdma_fabric_wr_msg *wr,
		   const uint8_t *data, uint32_t data_len)
{
	if (fabric_should_deliver_local(hdr))
		vrdma_data_handle_remote_wr(wr, data, data_len,
					    hdr->src_backend, hdr->req_id);
	else
		fabric_relay_to_backend(hdr, payload, payload_len);
}

static void
fabric_dispatch_wr_resp(const struct vrdma_fabric_msg_hdr *hdr,
			const uint8_t *payload, uint32_t payload_len,
			uint64_t req_id, uint32_t status,
			const uint8_t *data, uint32_t data_len)
{
	if (fabric_should_deliver_local(hdr))
		vrdma_data_handle_remote_resp(req_id, status, data, data_len);
	else
		fabric_relay_to_backend(hdr, payload, payload_len);
}

static int
fabric_handle_hello(const struct vrdma_fabric_msg_hdr *hdr, int src_fd)
{
	struct vrdma_fabric_client *client;
	uint32_t channel_id;

	if (!fabric_is_broker)
		return 0;

	channel_id = hdr->flags & VRDMA_FABRIC_MSG_FLAG_CHANNEL_MASK;
	client = fabric_client_for_fd(src_fd);
	if (client)
		client->channel_id = channel_id;
	RTE_LOG(INFO, VRDMA_FABRIC,
		"hello from backend=%d fd=%d channel=%u\n",
		hdr->src_backend, src_fd, channel_id);
	fabric_client_set_backend(src_fd, hdr->src_backend);
	if (channel_id == 0)
		fabric_sync_state_to_client(src_fd, hdr->src_backend);
	return 0;
}

static int
fabric_handle_qp_reg_msg(const struct vrdma_fabric_msg_hdr *hdr,
			 const uint8_t *payload, uint32_t payload_len)
{
	const struct vrdma_fabric_qp_msg *msg = (const void *)payload;

	if (payload_len < sizeof(*msg))
		return 0;

	fabric_relay_if_broker(hdr, payload, payload_len, NULL, 0);
	if (!fabric_msg_from_peer(hdr->src_backend))
		return 0;

	RTE_LOG(INFO, VRDMA_FABRIC,
		"apply remote QP_REG src=%d qpn=%u gen=%llu epoch=%llu local_backend=%d broker=%d\n",
		hdr->src_backend, msg->qpn,
		(unsigned long long)msg->gen,
		(unsigned long long)hdr->req_id,
		fabric_backend_id, fabric_is_broker);
	fabric_handle_qp_reg(msg->qpn, msg->gen, hdr->req_id, hdr->src_backend);
	return 0;
}

static int
fabric_handle_qp_unreg_msg(const struct vrdma_fabric_msg_hdr *hdr,
			   const uint8_t *payload, uint32_t payload_len)
{
	const struct vrdma_fabric_qp_msg *msg = (const void *)payload;

	if (payload_len < sizeof(*msg))
		return 0;

	if (!fabric_apply_remote_unreg()) {
		RTE_LOG(INFO, VRDMA_FABRIC,
			"ignore remote QP_UNREG src=%d qpn=%u gen=%llu epoch=%llu local_backend=%d broker=%d\n",
			hdr->src_backend, msg->qpn,
			(unsigned long long)msg->gen,
			(unsigned long long)hdr->req_id,
			fabric_backend_id, fabric_is_broker);
		return 0;
	}

	fabric_relay_if_broker(hdr, payload, payload_len, NULL, 0);
	if (!fabric_msg_from_peer(hdr->src_backend))
		return 0;

	fabric_handle_qp_unreg(msg->qpn, msg->gen, hdr->req_id, hdr->src_backend);
	return 0;
}

static int
fabric_handle_memtable_msg(const struct vrdma_fabric_msg_hdr *hdr,
			   const uint8_t *payload, uint32_t payload_len,
			   int *fds, int nfds)
{
	const struct vrdma_fabric_mem_msg *msg = (const void *)payload;
	struct vrdma_fabric_remote *remote;
	uint32_t n;

	if (payload_len < sizeof(*msg))
		return 0;

	fabric_relay_if_broker(hdr, payload, payload_len, fds, nfds);
	if (!fabric_msg_from_peer(hdr->src_backend))
		return 0;

	remote = fabric_remote_get(hdr->src_backend, true);
	if (!remote)
		return 0;

	fabric_remote_clear(remote);
	n = msg->nregions;
	if (n > RTE_VHOST_MEMORY_MAX_NREGIONS)
		n = RTE_VHOST_MEMORY_MAX_NREGIONS;
	remote->mem.nregions = (int)n;
	for (uint32_t i = 0; i < n; i++) {
		remote->mem.regions[i].gpa = msg->regions[i].gpa;
		remote->mem.regions[i].size = msg->regions[i].size;
		if (i < (uint32_t)nfds && fds[i] >= 0) {
			void *hva = mmap(NULL, msg->regions[i].size,
					 PROT_READ | PROT_WRITE,
					 MAP_SHARED, fds[i], 0);

			if (hva == MAP_FAILED) {
				remote->mem.regions[i].hva = NULL;
				remote->mem.fds[i] = -1;
				close(fds[i]);
				fds[i] = -1;
			} else {
				remote->mem.regions[i].hva = hva;
				remote->mem.fds[i] = fds[i];
				remote->maps[i] = hva;
				remote->map_len[i] = msg->regions[i].size;
				fds[i] = -1;
			}
		} else {
			remote->mem.regions[i].hva = NULL;
			remote->mem.fds[i] = -1;
		}
	}
	return 0;
}

static int
fabric_handle_gid_reg_msg(const struct vrdma_fabric_msg_hdr *hdr,
			  const uint8_t *payload, uint32_t payload_len)
{
	const struct vrdma_fabric_gid_msg *msg = (const void *)payload;
	char gid_buf[40];

	if (payload_len < sizeof(*msg))
		return 0;

	fabric_relay_if_broker(hdr, payload, payload_len, NULL, 0);
	if (!fabric_msg_from_peer(hdr->src_backend))
		return 0;

	vrdma_format_gid(msg->gid, gid_buf, sizeof(gid_buf));
	RTE_LOG(INFO, VRDMA_FABRIC,
		"apply remote GID_REG src=%d gid=%s local_backend=%d broker=%d\n",
		hdr->src_backend, gid_buf, fabric_backend_id, fabric_is_broker);
	fabric_gid_add(hdr->src_backend, msg->gid);
	return 0;
}

static int
fabric_handle_gid_unreg_msg(const struct vrdma_fabric_msg_hdr *hdr,
			    const uint8_t *payload, uint32_t payload_len)
{
	const struct vrdma_fabric_gid_msg *msg = (const void *)payload;

	if (payload_len < sizeof(*msg))
		return 0;

	fabric_relay_if_broker(hdr, payload, payload_len, NULL, 0);
	if (!fabric_msg_from_peer(hdr->src_backend))
		return 0;

	fabric_gid_del(hdr->src_backend, msg->gid);
	return 0;
}

static int
fabric_handle_mr_reg_msg(const struct vrdma_fabric_msg_hdr *hdr,
			 const uint8_t *payload, uint32_t payload_len)
{
	const struct vrdma_fabric_mr_msg *msg = (const void *)payload;
	const uint8_t *page_data;
	uint32_t page_len;
	struct vrdma_fabric_remote *remote;
	struct vrdma_remote_mr *rmr;
	int idx;

	if (payload_len < sizeof(*msg))
		return 0;

	page_data = payload + sizeof(*msg);
	page_len = payload_len - sizeof(*msg);

	fabric_relay_if_broker(hdr, payload, payload_len, NULL, 0);
	if (!fabric_msg_from_peer(hdr->src_backend))
		return 0;

	remote = fabric_remote_get(hdr->src_backend, true);
	if (!remote)
		return 0;

	idx = fabric_rkey_to_idx(msg->rkey);
	if (idx < 0)
		return 0;

	if (remote->mrs[idx]) {
		rte_free(remote->mrs[idx]->pages);
		rte_free(remote->mrs[idx]);
		remote->mrs[idx] = NULL;
	}

	rmr = rte_zmalloc("vrdma_remote_mr", sizeof(*rmr), 0);
	if (!rmr)
		return 0;

	rmr->rkey = msg->rkey;
	rmr->lkey = msg->lkey;
	rmr->access_flags = msg->access_flags;
	rmr->npages = msg->npages;
	rmr->is_dma = msg->is_dma;
	rmr->iova = msg->iova;
	rmr->length = msg->length;
	if (rmr->npages && page_len >= rmr->npages * sizeof(uint64_t)) {
		rmr->pages = rte_malloc("vrdma_remote_pages",
					rmr->npages * sizeof(uint64_t), 0);
		if (rmr->pages)
			memcpy(rmr->pages, page_data,
			       rmr->npages * sizeof(uint64_t));
		else
			rmr->npages = 0;
	} else if (rmr->npages) {
		rmr->npages = 0;
	}
	remote->mrs[idx] = rmr;
	return 0;
}

static int
fabric_handle_mr_unreg_msg(const struct vrdma_fabric_msg_hdr *hdr,
			   const uint8_t *payload, uint32_t payload_len)
{
	const struct vrdma_fabric_mr_msg *msg = (const void *)payload;
	struct vrdma_fabric_remote *remote;
	int idx;

	if (payload_len < sizeof(*msg))
		return 0;

	if (!fabric_apply_remote_unreg()) {
		RTE_LOG(INFO, VRDMA_FABRIC,
			"ignore remote MR_UNREG src=%d rkey=0x%x local_backend=%d broker=%d\n",
			hdr->src_backend, msg->rkey,
			fabric_backend_id, fabric_is_broker);
		return 0;
	}

	fabric_relay_if_broker(hdr, payload, payload_len, NULL, 0);
	if (!fabric_msg_from_peer(hdr->src_backend))
		return 0;

	remote = fabric_remote_get(hdr->src_backend, false);
	if (!remote)
		return 0;

	idx = fabric_rkey_to_idx(msg->rkey);
	if (idx < 0 || !remote->mrs[idx])
		return 0;

	rte_free(remote->mrs[idx]->pages);
	rte_free(remote->mrs[idx]);
	remote->mrs[idx] = NULL;
	return 0;
}

static int
fabric_handle_wr_msg(const struct vrdma_fabric_msg_hdr *hdr,
		     const uint8_t *payload, uint32_t payload_len, int src_fd)
{
	const struct vrdma_fabric_wr_msg *wr = (const void *)payload;
	const uint8_t *data;
	uint32_t data_len;

	if (payload_len < sizeof(*wr))
		return 0;

	fabric_resp_route_store(hdr->req_id, hdr->src_backend, src_fd);
	data = payload + sizeof(*wr);
	data_len = payload_len - sizeof(*wr);
	fabric_dispatch_wr(hdr, payload, payload_len, wr, data, data_len);
	return 0;
}

static int
fabric_handle_wr_resp_msg(const struct vrdma_fabric_msg_hdr *hdr,
			  const uint8_t *payload, uint32_t payload_len)
{
	const struct vrdma_fabric_resp_msg *resp = (const void *)payload;
	const uint8_t *data;
	uint32_t data_len;
	uint32_t resp_len;

	if (payload_len < sizeof(*resp))
		return 0;

	data = payload + sizeof(*resp);
	data_len = payload_len - sizeof(*resp);
	resp_len = resp->data_len;
	if (resp_len > data_len)
		resp_len = data_len;

	fabric_dispatch_wr_resp(hdr, payload, payload_len, hdr->req_id,
				resp->status, data, resp_len);
	return 0;
}

static bool
fabric_handle_data_payload_fast(const struct vrdma_fabric_msg_hdr *hdr,
				const uint8_t *payload, uint32_t payload_len,
				int src_fd)
{
	const struct vrdma_fabric_wr_msg *wr;
	const struct vrdma_fabric_resp_msg *resp;
	const uint8_t *data;
	uint32_t data_len;
	uint32_t resp_len;

	switch (hdr->type) {
	case VRDMA_FABRIC_MSG_WR:
		if (payload_len < sizeof(*wr))
			return true;

		wr = (const void *)payload;
		fabric_resp_route_store(hdr->req_id, hdr->src_backend, src_fd);
		data = payload + sizeof(*wr);
		data_len = payload_len - sizeof(*wr);
		fabric_dispatch_wr(hdr, payload, payload_len, wr, data, data_len);
		return true;
	case VRDMA_FABRIC_MSG_WR_RESP:
		if (payload_len < sizeof(*resp))
			return true;

		resp = (const void *)payload;
		data = payload + sizeof(*resp);
		data_len = payload_len - sizeof(*resp);
		resp_len = resp->data_len;
		if (resp_len > data_len)
			resp_len = data_len;

		fabric_dispatch_wr_resp(hdr, payload, payload_len, hdr->req_id,
					resp->status, data, resp_len);
		return true;
	default:
		return false;
	}
}

static void
fabric_close_unused_fds(int *fds, int nfds)
{
	int i;

	if (nfds <= 0 || !fds)
		return;

	for (i = 0; i < nfds; i++) {
		if (fds[i] >= 0)
			close(fds[i]);
	}
}

static int
fabric_handle_payload(const struct vrdma_fabric_msg_hdr *hdr,
		      const uint8_t *payload, uint32_t payload_len,
		      int *fds, int nfds, int src_fd)
{
	if (!fabric_msg_is_data(hdr->type) || fabric_verbose_data_rx()) {
		RTE_LOG(INFO, VRDMA_FABRIC,
			"recv msg=%s src=%d dst=%d len=%u req_id=%llu fd=%d broker=%d local_backend=%d\n",
			fabric_msg_type_name(hdr->type), hdr->src_backend,
			hdr->dst_backend, hdr->len,
			(unsigned long long)hdr->req_id, src_fd,
			fabric_is_broker, fabric_backend_id);
	}

	switch (hdr->type) {
	case VRDMA_FABRIC_MSG_HELLO:
		fabric_handle_hello(hdr, src_fd);
		break;
	case VRDMA_FABRIC_MSG_QP_REG:
		fabric_handle_qp_reg_msg(hdr, payload, payload_len);
		break;
	case VRDMA_FABRIC_MSG_QP_UNREG:
		fabric_handle_qp_unreg_msg(hdr, payload, payload_len);
		break;
	case VRDMA_FABRIC_MSG_MEMTABLE:
		fabric_handle_memtable_msg(hdr, payload, payload_len, fds, nfds);
		break;
	case VRDMA_FABRIC_MSG_GID_REG:
		fabric_handle_gid_reg_msg(hdr, payload, payload_len);
		break;
	case VRDMA_FABRIC_MSG_GID_UNREG:
		fabric_handle_gid_unreg_msg(hdr, payload, payload_len);
		break;
	case VRDMA_FABRIC_MSG_MR_REG:
		fabric_handle_mr_reg_msg(hdr, payload, payload_len);
		break;
	case VRDMA_FABRIC_MSG_MR_UNREG:
		fabric_handle_mr_unreg_msg(hdr, payload, payload_len);
		break;
	case VRDMA_FABRIC_MSG_WR:
		fabric_handle_wr_msg(hdr, payload, payload_len, src_fd);
		break;
	case VRDMA_FABRIC_MSG_WR_RESP:
		fabric_handle_wr_resp_msg(hdr, payload, payload_len);
		break;
	default:
		break;
	}

	fabric_close_unused_fds(fds, nfds);
	return 0;
}

static void
fabric_sync_state_to_client(int fd, int dst_backend)
{
	struct vrdma_fabric_msg_hdr hdr;
	struct vrdma_fabric_gid_msg gid_msg;
	struct vrdma_fabric_qp_msg qp_msg;
	struct iovec iov[2];
	int i;

	if (fd < 0)
		return;

	for (i = 0; i < (int)RTE_DIM(gid_routes); i++) {
		if (!gid_routes[i].valid || gid_routes[i].backend_id < 0)
			continue;
		if (gid_routes[i].backend_id == dst_backend)
			continue;

		memset(&hdr, 0, sizeof(hdr));
		hdr.type = VRDMA_FABRIC_MSG_GID_REG;
		hdr.len = sizeof(gid_msg);
		hdr.src_backend = gid_routes[i].backend_id;
		hdr.dst_backend = dst_backend;
		memcpy(gid_msg.gid, gid_routes[i].gid, sizeof(gid_msg.gid));

		iov[0].iov_base = &hdr;
		iov[0].iov_len = sizeof(hdr);
		iov[1].iov_base = &gid_msg;
		iov[1].iov_len = sizeof(gid_msg);
		RTE_LOG(INFO, VRDMA_FABRIC,
			"sync send msg=%s src=%d dst=%d gid=%02x%02x.. fd=%d\n",
			fabric_msg_type_name(hdr.type), hdr.src_backend,
			hdr.dst_backend, gid_msg.gid[0], gid_msg.gid[1], fd);
		fabric_send_iov(fd, iov, 2, NULL, 0);
	}

	for (i = 0; i < VRDMA_MAX_QP; i++) {
		const struct vrdma_fabric_peer *peers[2] = {
			peer_table[i],
			peer_remote_table[i],
		};
		int j;

		for (j = 0; j < 2; j++) {
			const struct vrdma_fabric_peer *peer = peers[j];

			if (!peer || peer->backend_id < 0)
				continue;
			if (peer->backend_id == dst_backend)
				continue;

			memset(&hdr, 0, sizeof(hdr));
			hdr.type = VRDMA_FABRIC_MSG_QP_REG;
			hdr.len = sizeof(qp_msg);
			hdr.src_backend = peer->backend_id;
			hdr.dst_backend = dst_backend;
			hdr.req_id = peer->qp_epoch;
			qp_msg.qpn = peer->qpn;
			qp_msg.gen = peer->qp_gen;

			iov[0].iov_base = &hdr;
			iov[0].iov_len = sizeof(hdr);
			iov[1].iov_base = &qp_msg;
			iov[1].iov_len = sizeof(qp_msg);
				RTE_LOG(INFO, VRDMA_FABRIC,
					"sync send msg=%s src=%d dst=%d qpn=%u gen=%llu fd=%d\n",
					fabric_msg_type_name(hdr.type), hdr.src_backend,
					hdr.dst_backend, qp_msg.qpn,
					(unsigned long long)qp_msg.gen, fd);
				fabric_send_iov(fd, iov, 2, NULL, 0);
			}
		}

	RTE_LOG(INFO, VRDMA_FABRIC,
		"sync done dst=%d fd=%d local_backend=%d broker=%d\n",
		dst_backend, fd, fabric_backend_id, fabric_is_broker);
}

static int
fabric_readv_exact(int fd, const struct iovec *iov, int iovcnt,
		   size_t total, uint32_t *read_len)
{
	struct iovec local_iov[VRDMA_FABRIC_DIRECT_RX_IOV_MAX + 1];
	size_t done = 0;
	int cur = 0;

	if (read_len)
		*read_len = 0;
	if (iovcnt <= 0 || iovcnt > (int)RTE_DIM(local_iov))
		return -1;

	memcpy(local_iov, iov, sizeof(*iov) * iovcnt);
	while (done < total) {
		ssize_t n = readv(fd, &local_iov[cur], iovcnt - cur);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		done += (size_t)n;
		while (cur < iovcnt && n >= (ssize_t)local_iov[cur].iov_len) {
			n -= (ssize_t)local_iov[cur].iov_len;
			cur++;
		}
		if (cur < iovcnt && n > 0) {
			local_iov[cur].iov_base =
				(uint8_t *)local_iov[cur].iov_base + n;
			local_iov[cur].iov_len -= (size_t)n;
		}
	}

	if (read_len)
		*read_len = (uint32_t)done;
	return 0;
}

static int
fabric_try_direct_remote_write_rx(int fd, size_t *rx_len,
				  uint32_t *direct_rx_skip,
				  uint32_t *msg_len_out)
{
	static uint32_t direct_rx_hits;
	uint8_t prefix[sizeof(struct vrdma_fabric_msg_hdr) +
		       sizeof(struct vrdma_fabric_wr_msg)];
	uint8_t discard_prefix[sizeof(struct vrdma_fabric_msg_hdr) +
			       sizeof(struct vrdma_fabric_wr_msg)];
	struct vrdma_fabric_msg_hdr hdr;
	struct vrdma_fabric_wr_msg wr;
	struct iovec iov[VRDMA_FABRIC_DIRECT_RX_IOV_MAX];
	struct iovec read_iov[VRDMA_FABRIC_DIRECT_RX_IOV_MAX + 1];
	size_t prefix_len = sizeof(prefix);
	size_t msg_len;
	uint32_t data_len;
	uint32_t expected_len = 0;
	uint32_t byte_len = 0;
	uint32_t probe_min;
	int available = 0;
	int iovcnt;
	ssize_t n;
	int ret;
	int i;

	if (msg_len_out)
		*msg_len_out = 0;
	if (!fabric_tcp_direct_rx_enabled() || !fabric_is_tcp() || !rx_len ||
	    *rx_len != 0)
		return 0;
	if (direct_rx_skip && *direct_rx_skip) {
		(*direct_rx_skip)--;
		return 0;
	}
	if (ioctl(fd, FIONREAD, &available) != 0 ||
	    available < (int)prefix_len) {
		if (direct_rx_skip)
			*direct_rx_skip = VRDMA_FABRIC_DIRECT_RX_SKIP_MAX;
		fabric_profile_count(VRDMA_FABRIC_CNT_DIRECT_RX_NO_PREFIX, 0,
				     available > 0 ? (uint64_t)available : 0, 0);
		return 0;
	}
	if (direct_rx_skip)
		*direct_rx_skip = 0;
	probe_min = fabric_tcp_direct_rx_probe_min();
	if (probe_min &&
	    available < (int)(prefix_len + (size_t)probe_min)) {
		if (direct_rx_skip)
			*direct_rx_skip = 1;
		fabric_profile_count(VRDMA_FABRIC_CNT_DIRECT_RX_BELOW_PROBE, 0,
				     (uint64_t)available, probe_min);
		return 0;
	}

	n = recv(fd, prefix, prefix_len, MSG_PEEK | MSG_DONTWAIT);
	if (n < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
			return 0;
		return -1;
	}
	if (n < (ssize_t)prefix_len)
		return 0;

	memcpy(&hdr, prefix, sizeof(hdr));
	if (hdr.type != VRDMA_FABRIC_MSG_WR || hdr.len < sizeof(wr)) {
		fabric_profile_count(VRDMA_FABRIC_CNT_DIRECT_RX_NOT_WR, 0,
				     hdr.type, hdr.len);
		return 0;
	}
	if (hdr.len > sizeof(wr) + VRDMA_FABRIC_MAX_DATA)
		return -1;
	if (fabric_is_broker && hdr.dst_backend != fabric_backend_id) {
		fabric_profile_count(VRDMA_FABRIC_CNT_DIRECT_RX_BROKER_SKIP, 0,
				     (uint64_t)(uint32_t)hdr.dst_backend, 0);
		return 0;
	}

	memcpy(&wr, prefix + sizeof(hdr), sizeof(wr));
	data_len = hdr.len - sizeof(wr);
	if (!fabric_tcp_direct_rx_allowed(data_len)) {
		fabric_profile_count(VRDMA_FABRIC_CNT_DIRECT_RX_SIZE_SKIP, data_len,
				     wr.opcode, 0);
		return 0;
	}
	msg_len = sizeof(hdr) + hdr.len;
	if (msg_len > VRDMA_FABRIC_MAX_MSG)
		return -1;
	if (available < (int)msg_len) {
		fabric_profile_count(VRDMA_FABRIC_CNT_DIRECT_RX_INCOMPLETE, msg_len,
				     (uint64_t)available, data_len);
		return 0;
	}

	iovcnt = vrdma_data_prepare_remote_write_iov(&wr, iov, RTE_DIM(iov),
						     data_len, &expected_len,
						     hdr.src_backend,
						     hdr.req_id);
	if (iovcnt <= 0) {
		fabric_profile_count(VRDMA_FABRIC_CNT_DIRECT_RX_NO_IOV, data_len,
				     (uint64_t)(int64_t)iovcnt, 0);
		return 0;
	}

	read_iov[0].iov_base = discard_prefix;
	read_iov[0].iov_len = prefix_len;
	for (i = 0; i < iovcnt; i++)
		read_iov[i + 1] = iov[i];

	ret = fabric_readv_exact(fd, read_iov, iovcnt + 1,
				 prefix_len + data_len, &byte_len);
	if (ret != 0)
		return -1;
	if (byte_len < prefix_len)
		return -1;
	byte_len -= prefix_len;

	vrdma_data_complete_remote_write_direct(&wr, byte_len, expected_len,
						hdr.src_backend, hdr.req_id);
	fabric_profile_count(VRDMA_FABRIC_CNT_DIRECT_RX_HIT, byte_len, iovcnt,
			     data_len);
	direct_rx_hits++;
	if (direct_rx_hits <= 4) {
		RTE_LOG(INFO, VRDMA_FABRIC,
			"direct rx RDMA_WRITE hit=%u src=%d dst=%d qpn=%u src_qpn=%u bytes=%u iovcnt=%d fd=%d\n",
			direct_rx_hits, hdr.src_backend, hdr.dst_backend,
			wr.qpn, wr.src_qpn, byte_len, iovcnt, fd);
	}
	if (msg_len_out)
		*msg_len_out = (uint32_t)msg_len;

	return 1;
}

static int
fabric_try_direct_wr_resp_rx(int fd, size_t *rx_len, uint32_t *msg_len_out)
{
	static uint32_t direct_resp_hits;
	uint8_t prefix[sizeof(struct vrdma_fabric_msg_hdr) +
		       sizeof(struct vrdma_fabric_resp_msg)];
	uint8_t discard_prefix[sizeof(struct vrdma_fabric_msg_hdr) +
			       sizeof(struct vrdma_fabric_resp_msg)];
	struct vrdma_fabric_msg_hdr hdr;
	struct vrdma_fabric_resp_msg resp;
	struct vrdma_remote_resp_direct_ctx ctx = {0};
	struct iovec payload_iov[VRDMA_FABRIC_DIRECT_RX_IOV_MAX];
	struct iovec read_iov[VRDMA_FABRIC_DIRECT_RX_IOV_MAX + 1];
	size_t prefix_len = sizeof(prefix);
	size_t msg_len;
	uint32_t payload_len;
	uint32_t byte_len = 0;
	int available = 0;
	int iovcnt;
	ssize_t n;
	int ret;
	int i;

	if (msg_len_out)
		*msg_len_out = 0;
	if (!fabric_tcp_direct_resp_rx_enabled() || !fabric_is_tcp() || !rx_len ||
	    *rx_len != 0)
		return 0;

	if (ioctl(fd, FIONREAD, &available) != 0 ||
	    available < (int)prefix_len)
		return 0;

	n = recv(fd, prefix, prefix_len, MSG_PEEK | MSG_DONTWAIT);
	if (n < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
			return 0;
		return -1;
	}
	if (n < (ssize_t)prefix_len)
		return 0;

	memcpy(&hdr, prefix, sizeof(hdr));
	if (hdr.type != VRDMA_FABRIC_MSG_WR_RESP) {
		fabric_profile_count(VRDMA_FABRIC_CNT_DIRECT_RESP_RX_NOT_RESP,
				     0, hdr.type, hdr.len);
		return 0;
	}
	if (hdr.len < sizeof(resp) ||
	    hdr.len > sizeof(resp) + VRDMA_FABRIC_MAX_DATA) {
		fabric_profile_count(VRDMA_FABRIC_CNT_DIRECT_RESP_RX_SIZE_SKIP,
				     hdr.len, 0, 0);
		return 0;
	}
	if (!fabric_should_deliver_local(&hdr))
		return 0;

	msg_len = sizeof(hdr) + hdr.len;
	if (msg_len > VRDMA_FABRIC_MAX_MSG)
		return -1;
	if (available < (int)msg_len) {
		fabric_profile_count(VRDMA_FABRIC_CNT_DIRECT_RESP_RX_INCOMPLETE,
				     msg_len, (uint64_t)available, 0);
		return 0;
	}

	memcpy(&resp, prefix + sizeof(hdr), sizeof(resp));
	payload_len = hdr.len - sizeof(resp);
	if (resp.status != 0 || !resp.data_len ||
	    resp.data_len != payload_len) {
		fabric_profile_count(VRDMA_FABRIC_CNT_DIRECT_RESP_RX_SIZE_SKIP,
				     payload_len, resp.status, resp.data_len);
		return 0;
	}

	iovcnt = vrdma_data_prepare_remote_resp_iov(hdr.req_id, resp.status,
						    payload_iov,
						    RTE_DIM(payload_iov),
						    payload_len, &ctx);
	if (iovcnt <= 0) {
		fabric_profile_count(VRDMA_FABRIC_CNT_DIRECT_RESP_RX_NO_IOV,
				     payload_len, (uint64_t)(int64_t)iovcnt, 0);
		return 0;
	}

	read_iov[0].iov_base = discard_prefix;
	read_iov[0].iov_len = prefix_len;
	for (i = 0; i < iovcnt; i++)
		read_iov[i + 1] = payload_iov[i];

	ret = fabric_readv_exact(fd, read_iov, iovcnt + 1,
				 prefix_len + payload_len, &byte_len);
	if (ret != 0) {
		vrdma_data_complete_remote_resp_direct(&ctx, hdr.req_id, 1, 0);
		return -1;
	}
	if (byte_len < prefix_len) {
		vrdma_data_complete_remote_resp_direct(&ctx, hdr.req_id, 1, 0);
		return -1;
	}
	byte_len -= prefix_len;

	if (vrdma_data_complete_remote_resp_direct(&ctx, hdr.req_id, resp.status,
						   byte_len) != 0)
		return -1;

	fabric_profile_count(VRDMA_FABRIC_CNT_DIRECT_RESP_RX_HIT, byte_len,
			     iovcnt, payload_len);
	direct_resp_hits++;
	if (direct_resp_hits <= 4) {
		RTE_LOG(INFO, VRDMA_FABRIC,
			"direct rx WR_RESP hit=%u src=%d dst=%d req_id=%llu status=%u bytes=%u iovcnt=%d fd=%d\n",
			direct_resp_hits, hdr.src_backend, hdr.dst_backend,
			(unsigned long long)hdr.req_id, resp.status, byte_len,
			iovcnt, fd);
	}
	if (msg_len_out)
		*msg_len_out = (uint32_t)msg_len;

	return 1;
}

static int
fabric_handle_stream_rx(int fd, uint8_t *rx_buf, size_t *rx_len,
			uint32_t *direct_rx_skip, uint32_t *rx_empty_skip)
{
	int handled = 0;
	size_t consumed = 0;
	size_t recv_bytes = 0;
	uint64_t prof_start;
	uint64_t recv_start;
	uint64_t parse_start;
	uint32_t recv_calls = 0;
	bool profile_enabled;
	bool verbose_data_rx;
	bool recv_eagain = false;
	ssize_t n;
	int direct_ret;

	profile_enabled = vrdma_profile_enabled();
	verbose_data_rx = fabric_verbose_data_rx();
	prof_start = profile_enabled ? rte_get_timer_cycles() : 0;
	if (rx_empty_skip && *rx_empty_skip && *rx_len == 0) {
		(*rx_empty_skip)--;
		fabric_profile_count(VRDMA_FABRIC_CNT_STREAM_RX_SKIP,
				     0, *rx_empty_skip, 0);
		return 0;
	}

	if (fabric_tcp_direct_resp_rx_enabled() && *rx_len == 0) {
		uint32_t batch_max = fabric_tcp_direct_rx_batch();
		uint32_t msg_len = 0;
		size_t direct_bytes = 0;

		while (handled < (int)batch_max) {
			direct_ret = fabric_try_direct_wr_resp_rx(fd, rx_len,
								  &msg_len);
			if (direct_ret < 0)
				return -1;
			if (direct_ret == 0)
				break;
			handled += direct_ret;
			direct_bytes += msg_len;
		}
		if (handled) {
			vrdma_data_flush_remote_cq_batch();
			fabric_profile_add(VRDMA_FABRIC_PROF_STREAM_RX, prof_start,
					   direct_bytes);
			fabric_profile_count(VRDMA_FABRIC_CNT_STREAM_RX_DIRECT_BATCH,
					     direct_bytes, handled, 1);
			return handled;
		}
	}

	if (fabric_tcp_direct_rx_enabled() && *rx_len == 0) {
		uint32_t batch_max = fabric_tcp_direct_rx_batch();
		uint32_t msg_len = 0;
		size_t direct_bytes = 0;

		while (handled < (int)batch_max) {
			direct_ret = fabric_try_direct_remote_write_rx(fd, rx_len,
								       direct_rx_skip,
								       &msg_len);
			if (direct_ret < 0)
				return -1;
			if (direct_ret == 0)
				break;
			handled += direct_ret;
			direct_bytes += msg_len;
		}
		if (handled) {
			fabric_profile_add(VRDMA_FABRIC_PROF_STREAM_RX, prof_start,
					   direct_bytes);
			fabric_profile_count(VRDMA_FABRIC_CNT_STREAM_RX_DIRECT_BATCH,
					     direct_bytes, handled, 0);
			if (fabric_tcp_direct_rx_flush_resp_enabled() &&
			    fabric_resp_batch_flush_fd(fd,
						       VRDMA_FABRIC_FLUSH_DIRECT_RX_RESP) != 0)
				return -1;
			return handled;
		}
	}

	if (*rx_len == 0) {
		int available = 0;

		if (ioctl(fd, FIONREAD, &available) == 0 && available <= 0) {
			if (rx_empty_skip)
				*rx_empty_skip = fabric_tcp_rx_empty_skip_budget();
			fabric_profile_count(VRDMA_FABRIC_CNT_STREAM_RX_EMPTY,
					     0, available, 0);
			return 0;
		}
	}

	recv_start = profile_enabled ? rte_get_timer_cycles() : 0;
	for (;;) {
		size_t recv_room;

		if (*rx_len == VRDMA_FABRIC_MAX_MSG * 2) {
			if (*rx_len < sizeof(struct vrdma_fabric_msg_hdr))
				return -1;
			break;
		}
		recv_room = VRDMA_FABRIC_MAX_MSG * 2 - *rx_len;
		n = recv(fd, rx_buf + *rx_len,
			 recv_room, MSG_DONTWAIT);
		recv_calls++;
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				recv_eagain = true;
				break;
			}
			if (errno == EINTR) {
				fabric_profile_count(VRDMA_FABRIC_CNT_STREAM_RX_RECV_EINTR,
						     0, recv_calls, 0);
				continue;
			}
			fabric_profile_count(VRDMA_FABRIC_CNT_STREAM_RX_RECV_ERR,
					     0, errno, recv_calls);
			return -1;
		}
		if (n == 0)
			return -1;
		if (direct_rx_skip)
			*direct_rx_skip = 0;
		if (rx_empty_skip)
			*rx_empty_skip = 0;
		*rx_len += (size_t)n;
		recv_bytes += (size_t)n;
		if ((size_t)n < recv_room)
			break;
	}

	if (recv_bytes)
		fabric_profile_add(VRDMA_FABRIC_PROF_STREAM_RECV, recv_start,
				   recv_bytes);
	if (recv_bytes)
		fabric_profile_count(VRDMA_FABRIC_CNT_STREAM_RX_RECV_OK,
				     recv_bytes, recv_calls, *rx_len);
	else if (recv_eagain)
		fabric_profile_count(VRDMA_FABRIC_CNT_STREAM_RX_RECV_EAGAIN,
				     0, recv_calls, *rx_len);
	if (recv_eagain && !recv_bytes && rx_empty_skip)
		*rx_empty_skip = fabric_tcp_rx_empty_skip_budget();

	parse_start = profile_enabled ? rte_get_timer_cycles() : 0;

	while (*rx_len - consumed >= sizeof(struct vrdma_fabric_msg_hdr)) {
		struct vrdma_fabric_msg_hdr *hdr;
		size_t msg_len;
		uint64_t handle_start = 0;

		hdr = (struct vrdma_fabric_msg_hdr *)(rx_buf + consumed);
		msg_len = sizeof(*hdr) + hdr->len;
		if (msg_len > VRDMA_FABRIC_MAX_MSG)
			return -1;
		if (*rx_len - consumed < msg_len)
			break;
		if (profile_enabled)
			handle_start = rte_get_timer_cycles();
		if (verbose_data_rx ||
		    !fabric_handle_data_payload_fast(hdr,
						    rx_buf + consumed + sizeof(*hdr),
						    hdr->len, fd))
			fabric_handle_payload(hdr,
					      rx_buf + consumed + sizeof(*hdr),
					      hdr->len, NULL, 0, fd);
		fabric_profile_add(VRDMA_FABRIC_PROF_HANDLE_PAYLOAD, handle_start,
				   msg_len);
		handled++;
		consumed += msg_len;
	}
	if (handled)
		fabric_profile_add(VRDMA_FABRIC_PROF_STREAM_PARSE,
				   parse_start, consumed);

	if (consumed) {
		*rx_len -= consumed;
		if (*rx_len)
			memmove(rx_buf, rx_buf + consumed, *rx_len);
	}

	if (handled)
		fabric_profile_add(VRDMA_FABRIC_PROF_STREAM_RX, prof_start,
				   consumed);
	if (handled)
		fabric_profile_count(VRDMA_FABRIC_CNT_STREAM_RX_BATCH, consumed,
				     handled, *rx_len);
	if (handled && recv_bytes)
		fabric_profile_count(VRDMA_FABRIC_CNT_STREAM_RX_RECV_BATCH,
				     recv_bytes, recv_calls, handled);
	else if (recv_bytes)
		fabric_profile_count(VRDMA_FABRIC_CNT_STREAM_RX_PARTIAL,
				     recv_bytes, recv_calls, *rx_len);
	else if (recv_eagain)
		fabric_profile_count(VRDMA_FABRIC_CNT_STREAM_RX_EMPTY,
				     0, recv_calls, *rx_len);
	if (handled) {
		uint64_t flush_start = profile_enabled ? rte_get_timer_cycles() : 0;
		uint64_t sub_start;

		sub_start = profile_enabled ? rte_get_timer_cycles() : 0;
		vrdma_data_flush_remote_cq_batch();
		fabric_profile_add(VRDMA_FABRIC_PROF_STREAM_CQ_FLUSH,
				   sub_start, handled);

		sub_start = profile_enabled ? rte_get_timer_cycles() : 0;
		if (fabric_wr_batch_flush_fd(fd,
					     VRDMA_FABRIC_FLUSH_STREAM_RX) != 0)
			return -1;
		fabric_profile_add(VRDMA_FABRIC_PROF_STREAM_WR_FLUSH,
				   sub_start, handled);

		sub_start = profile_enabled ? rte_get_timer_cycles() : 0;
		if (fabric_resp_batch_flush_fd(fd,
					       VRDMA_FABRIC_FLUSH_STREAM_RX) != 0)
			return -1;
		fabric_profile_add(VRDMA_FABRIC_PROF_STREAM_RESP_FLUSH,
				   sub_start, handled);
		fabric_profile_add(VRDMA_FABRIC_PROF_STREAM_TAIL_FLUSH,
				   flush_start, handled);
	}
	return handled;
}

static int
fabric_parse_tcp_endpoint(const char *endpoint, char *host, size_t host_len,
			  char *port, size_t port_len)
{
	const char *addr;
	const char *sep;
	size_t addr_len;

	if (!endpoint)
		return -1;
	if (strncmp(endpoint, "tcp://", 6) == 0)
		addr = endpoint + 6;
	else if (strncmp(endpoint, "tcp-listen://", 13) == 0)
		addr = endpoint + 13;
	else
		return -1;
	sep = strrchr(addr, ':');
	if (!sep || sep == addr || sep[1] == '\0')
		return -1;
	addr_len = (size_t)(sep - addr);
	if (addr_len >= host_len || strlen(sep + 1) >= port_len)
		return -1;
	memcpy(host, addr, addr_len);
	host[addr_len] = '\0';
	snprintf(port, port_len, "%s", sep + 1);
	return 0;
}

static int
fabric_set_nonblock(int fd)
{
	int flags;

	flags = fcntl(fd, F_GETFL, 0);
	if (flags < 0)
		return -1;
	if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
		return -1;
	return 0;
}

static int
fabric_set_tcp_nodelay(int fd)
{
	int one = 1;

	if (!fabric_is_tcp())
		return 0;

	if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) != 0)
		return -1;

	return 0;
}

static int
fabric_tcp_buf_size(void)
{
	static int cached = -1;
	const char *env;
	char *end = NULL;
	long val;

	if (cached >= 0)
		return cached;

	env = getenv("VRDMA_TCP_BUF_SIZE");
	if (!env || env[0] == '\0') {
		cached = VRDMA_TCP_DEFAULT_BUF_SIZE;
		return cached;
	}

	val = strtol(env, &end, 0);
	if (end == env || val <= 0)
		val = VRDMA_TCP_DEFAULT_BUF_SIZE;
	if (val > INT32_MAX)
		val = INT32_MAX;
	cached = (int)val;
	return cached;
}

static void
fabric_set_tcp_buffers(int fd)
{
	int size;
	int snd = 0;
	int rcv = 0;
	socklen_t optlen;
	bool force;

	size = fabric_tcp_buf_size();
	if (size <= 0)
		return;

	force = fabric_tcp_buf_force_enabled();
	if (force) {
		if (setsockopt(fd, SOL_SOCKET, SO_SNDBUFFORCE,
			       &size, sizeof(size)) != 0)
			setsockopt(fd, SOL_SOCKET, SO_SNDBUF,
				   &size, sizeof(size));
		if (setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE,
			       &size, sizeof(size)) != 0)
			setsockopt(fd, SOL_SOCKET, SO_RCVBUF,
				   &size, sizeof(size));
	} else {
		setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
		setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
	}

	optlen = sizeof(snd);
	getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &snd, &optlen);
	optlen = sizeof(rcv);
	getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, &optlen);
	RTE_LOG(WARNING, VRDMA_FABRIC,
		"tcp buffers requested=%d force=%d actual_snd=%d actual_rcv=%d fd=%d\n",
		size, force, snd, rcv, fd);
}

static void
fabric_set_tcp_low_latency_opts(int fd)
{
	int one = 1;

	if (!fabric_is_tcp())
		return;

	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef TCP_QUICKACK
	setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof(one));
#endif
#ifdef TCP_NOTSENT_LOWAT
	{
		int lowat = fabric_tcp_notsent_lowat();

		if (lowat >= 0)
			setsockopt(fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT,
				   &lowat, sizeof(lowat));
	}
#endif
	if (fabric_tcp_zc_usable())
		setsockopt(fd, SOL_SOCKET, SO_ZEROCOPY, &one, sizeof(one));
}

static int
fabric_tcp_connect(const char *endpoint)
{
	struct addrinfo hints;
	struct addrinfo *res = NULL;
	struct addrinfo *rp;
	char host[NI_MAXHOST];
	char port[NI_MAXSERV];
	int fd = -1;

	if (fabric_parse_tcp_endpoint(endpoint, host, sizeof(host),
				      port, sizeof(port)) != 0)
		return -1;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;

	if (getaddrinfo(host, port, &hints, &res) != 0)
		return -1;

	for (rp = res; rp; rp = rp->ai_next) {
		fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
		if (fd < 0)
			continue;
		fabric_set_tcp_buffers(fd);
		fabric_set_tcp_low_latency_opts(fd);
		if (fabric_set_tcp_nodelay(fd) == 0 &&
		    connect(fd, rp->ai_addr, rp->ai_addrlen) == 0 &&
		    fabric_set_nonblock(fd) == 0)
			break;
		close(fd);
		fd = -1;
	}

	freeaddrinfo(res);
	return fd;
}

static void
fabric_handle_client_disconnect(const char *reason)
{
	uint32_t i;
	bool any = false;

	for (i = 0; i < fabric_channel_num; i++) {
		if (fabric_channels[i].fd >= 0) {
			any = true;
			break;
		}
	}
	if (!any && fabric_sock < 0)
		return;
	for (i = 0; i < fabric_channel_num; i++) {
		struct vrdma_fabric_channel *ch = &fabric_channels[i];

		if (ch->fd < 0)
			continue;
		fabric_wr_batch_flush_fd(ch->fd, VRDMA_FABRIC_FLUSH_EXPLICIT);
		fabric_resp_batch_flush_fd(ch->fd, VRDMA_FABRIC_FLUSH_EXPLICIT);
		fabric_txq_drop_fd(ch->fd, reason);
		fabric_resp_route_clear_fd(ch->fd);
		fabric_close_fd(&ch->fd);
		ch->rx_len = 0;
		ch->resp_batch_len = 0;
		ch->resp_batch_count = 0;
		ch->wr_batch_len = 0;
		ch->wr_batch_count = 0;
		ch->wr_batch_class = VRDMA_FABRIC_WR_BATCH_NONE;
		ch->wr_batch_sync_flush = false;
		ch->direct_rx_skip = 0;
		ch->rx_empty_skip = 0;
	}

	RTE_LOG(WARNING, VRDMA_FABRIC,
		"fabric client disconnected: transport=%d endpoint=%s channels=%u reason=%s\n",
		(int)fabric_transport,
		fabric_remote_endpoint[0] ? fabric_remote_endpoint :
		(fabric_path[0] ? fabric_path : "(none)"),
		fabric_channel_num, reason ? reason : "(unknown)");
	fabric_sock = -1;
	vrdma_data_abort_all_reqs(1);
	fabric_reset_remote_state();
	if (fabric_is_tcp() && !fabric_is_broker)
		fabric_next_retry_ns = fabric_now_ns();
}

static int
fabric_send_hello(void)
{
	struct vrdma_fabric_msg_hdr hdr;
	struct iovec iov;
	uint32_t i;
	int ret = 0;

	if (!fabric_enabled() || fabric_is_broker || fabric_backend_id < 0)
		return 0;

	for (i = 0; i < fabric_channel_num; i++) {
		struct vrdma_fabric_channel *ch = fabric_channel_get(i);

		if (!ch)
			continue;
		memset(&hdr, 0, sizeof(hdr));
		hdr.type = VRDMA_FABRIC_MSG_HELLO;
		hdr.len = 0;
		hdr.src_backend = fabric_backend_id;
		hdr.dst_backend = -1;
		hdr.flags = ch->channel_id & VRDMA_FABRIC_MSG_FLAG_CHANNEL_MASK;
		RTE_LOG(INFO, VRDMA_FABRIC,
			"send msg=%s src=%d dst=%d fd=%d channel=%u transport=%d\n",
			fabric_msg_type_name(hdr.type), hdr.src_backend,
			hdr.dst_backend, ch->fd, ch->channel_id,
			(int)fabric_transport);
		iov.iov_base = &hdr;
		iov.iov_len = sizeof(hdr);
		if (fabric_send_iov(ch->fd, &iov, 1, NULL, 0) != 0)
			ret = -1;
	}
	return ret;
}

int
vrdma_fabric_v1_request_sync(const char *reason, uint32_t qpn,
			  uint32_t remote_qpn, const uint8_t *gid)
{
	static uint64_t last_req_ns;
	uint64_t now_ns;
	char gid_buf[40];
	int ret;
	int fd;

	fd = fabric_control_fd();
	if (!fabric_enabled() || fabric_is_broker || fd < 0)
		return -1;

	now_ns = fabric_now_ns();
	if (now_ns && last_req_ns && now_ns - last_req_ns < 1000000000ULL)
		return 0;

	if (gid)
		vrdma_format_gid(gid, gid_buf, sizeof(gid_buf));
	else
		snprintf(gid_buf, sizeof(gid_buf), "(null)");

	RTE_LOG(WARNING, VRDMA_FABRIC,
		"sync request: backend=%d reason=%s qpn=%u remote_qpn=%u gid=%s transport=%d fd=%d\n",
		fabric_backend_id, reason ? reason : "(unspecified)", qpn,
		remote_qpn, gid_buf, (int)fabric_transport, fd);

	ret = fabric_send_hello();
	if (ret == 0 && now_ns)
		last_req_ns = now_ns;
	return ret;
}

static void
fabric_replay_local_state(void)
{
	int vid;

	if (!fabric_enabled() || fabric_is_broker || fabric_backend_id < 0)
		return;

	RTE_LOG(INFO, VRDMA_FABRIC,
		"replay local state backend=%d transport=%d\n",
		fabric_backend_id, (int)fabric_transport);

	for (vid = 0; vid < RTE_MAX_VHOST_DEVICE; vid++) {
		struct vrdma_dev *dev = vrdma_dev_get(vid);
		int i;

		if (!dev)
			continue;

		vrdma_fabric_v1_publish_mem(fabric_backend_id, &dev->local_mem);

		for (i = 0; i < VRDMA_MAX_GID; i++) {
			if (!dev->gids[i].valid)
				continue;
			vrdma_fabric_v1_register_gid(fabric_backend_id, dev->gids[i].gid,
						  sizeof(dev->gids[i].gid));
		}

		for (i = 0; i < VRDMA_MAX_MR; i++) {
			if (!dev->mrs[i])
				continue;
			vrdma_fabric_v1_register_mr(fabric_backend_id, dev->mrs[i]);
		}
	}

	for (vid = 0; vid < VRDMA_MAX_QP; vid++) {
		if (!peer_table[vid] || peer_table[vid]->is_remote)
			continue;
		vrdma_fabric_v1_register_qp(peer_table[vid]->dev, vid);
	}
}

static void
fabric_try_reconnect(void)
{
	uint32_t i;
	uint64_t now_ns;

	if (!fabric_is_tcp() || fabric_is_broker || fabric_channel_get(0) ||
	    fabric_remote_endpoint[0] == '\0')
		return;

	now_ns = fabric_now_ns();
	if (fabric_next_retry_ns && now_ns < fabric_next_retry_ns)
		return;

	for (i = 0; i < fabric_channel_num; i++) {
		int fd = fabric_tcp_connect(fabric_remote_endpoint);

		if (fd < 0) {
			fabric_handle_client_disconnect("partial-reconnect");
			fabric_next_retry_ns = now_ns + 1000000000ULL;
			return;
		}
		fabric_channels[i].fd = fd;
		fabric_channels[i].channel_id = i;
		fabric_channels[i].rx_len = 0;
		fabric_channels[i].resp_batch_len = 0;
		fabric_channels[i].resp_batch_count = 0;
		fabric_channels[i].wr_batch_len = 0;
		fabric_channels[i].wr_batch_count = 0;
		fabric_channels[i].wr_batch_class = VRDMA_FABRIC_WR_BATCH_NONE;
		fabric_channels[i].wr_batch_sync_flush = false;
		if (i == 0)
			fabric_sock = fd;
	}
	fabric_next_retry_ns = 0;
	RTE_LOG(INFO, VRDMA_FABRIC,
		"fabric client reconnected endpoint=%s backend=%d channels=%u\n",
		fabric_remote_endpoint, fabric_backend_id, fabric_channel_num);
	if (fabric_send_hello() == 0)
		fabric_replay_local_state();
	else
		fabric_handle_client_disconnect("hello-send-failed");
}

static int
fabric_tcp_listen(const char *endpoint)
{
	struct addrinfo hints;
	struct addrinfo *res = NULL;
	struct addrinfo *rp;
	char host[NI_MAXHOST];
	char port[NI_MAXSERV];
	int fd = -1;
	int one = 1;

	if (!endpoint || strncmp(endpoint, "tcp-listen://", 13) != 0)
		return -1;
	if (fabric_parse_tcp_endpoint(endpoint, host, sizeof(host),
				      port, sizeof(port)) != 0)
		return -1;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_PASSIVE;

	if (getaddrinfo(host, port, &hints, &res) != 0)
		return -1;

	for (rp = res; rp; rp = rp->ai_next) {
		fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
		if (fd < 0)
			continue;
		fabric_set_tcp_buffers(fd);
		setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		if (bind(fd, rp->ai_addr, rp->ai_addrlen) == 0 &&
		    listen(fd, 16) == 0 &&
		    fabric_set_nonblock(fd) == 0)
			break;
		close(fd);
		fd = -1;
	}

	freeaddrinfo(res);
	return fd;
}

static int
fabric_recv_one(int fd)
{
	if (fabric_is_tcp()) {
		struct vrdma_fabric_client *client;
		struct vrdma_fabric_channel *ch;

		if (!fabric_is_broker) {
			ch = fabric_channel_for_fd(fd);
			if (!ch)
				return -1;
			return fabric_handle_stream_rx(fd, ch->rx_buf,
						       &ch->rx_len,
						       &ch->direct_rx_skip,
						       &ch->rx_empty_skip);
		}
		client = fabric_client_for_fd(fd);
		if (!client)
			return -1;
		return fabric_handle_stream_rx(fd, client->rx_buf, &client->rx_len,
					       &client->direct_rx_skip,
					       &client->rx_empty_skip);
	}

	uint8_t buf[VRDMA_FABRIC_MAX_MSG];
	char cmsgbuf[CMSG_SPACE(sizeof(int) * RTE_VHOST_MEMORY_MAX_NREGIONS)];
	struct msghdr msg;
	struct iovec iov;
	struct vrdma_fabric_msg_hdr *hdr;
	struct cmsghdr *cmsg;
	int fds[RTE_VHOST_MEMORY_MAX_NREGIONS];
	int nfds = 0;
	ssize_t n;

	memset(&msg, 0, sizeof(msg));
	memset(fds, 0xff, sizeof(fds));
	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cmsgbuf;
	msg.msg_controllen = sizeof(cmsgbuf);

	n = recvmsg(fd, &msg, MSG_DONTWAIT);
	if (n < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			return 0;
		return -1;
	}
	if (n == 0)
		return -1;

	for (cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
		if (cmsg->cmsg_level == SOL_SOCKET &&
		    cmsg->cmsg_type == SCM_RIGHTS) {
			nfds = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
			if (nfds > RTE_VHOST_MEMORY_MAX_NREGIONS)
				nfds = RTE_VHOST_MEMORY_MAX_NREGIONS;
			memcpy(fds, CMSG_DATA(cmsg), sizeof(int) * nfds);
			break;
		}
	}

	if ((size_t)n < sizeof(*hdr))
		return 0;
	hdr = (struct vrdma_fabric_msg_hdr *)buf;
	if (hdr->len > (uint32_t)(n - sizeof(*hdr)))
		return 0;

	fabric_handle_payload(hdr, buf + sizeof(*hdr), hdr->len,
			      fds, nfds, fd);
	return 1;
}

static void
fabric_reset_globals(void)
{
	int i;

	memset(peer_table, 0, sizeof(peer_table));
	memset(peer_remote_table, 0, sizeof(peer_remote_table));
	memset(local_qp_gen, 0, sizeof(local_qp_gen));
	for (i = 0; i < VRDMA_MAX_QP; i++)
		remote_qpn_backend_hint[i] = -1;
	for (i = 0; i < VRDMA_FABRIC_MAX_BACKENDS; i++) {
		fabric_clients[i].fd = -1;
		fabric_clients[i].backend_id = -1;
		fabric_clients[i].rx_len = 0;
		fabric_clients[i].resp_batch_len = 0;
		fabric_clients[i].resp_batch_count = 0;
		fabric_clients[i].wr_batch_len = 0;
		fabric_clients[i].wr_batch_count = 0;
		fabric_clients[i].wr_batch_class = VRDMA_FABRIC_WR_BATCH_NONE;
	}
	for (i = 0; i < VRDMA_FABRIC_CHANNELS_MAX; i++)
		fabric_channel_reset(&fabric_channels[i], (uint32_t)i);
	memset(fabric_resp_routes, 0, sizeof(fabric_resp_routes));
	memset(gid_routes, 0, sizeof(gid_routes));
	for (i = 0; i < VRDMA_FABRIC_MAX_BACKENDS; i++) {
		remote_backends[i].backend_id = -1;
		memset(&remote_backends[i].mem, 0, sizeof(remote_backends[i].mem));
		for (int j = 0; j < RTE_VHOST_MEMORY_MAX_NREGIONS; j++) {
			remote_backends[i].mem.fds[j] = -1;
			remote_backends[i].maps[j] = NULL;
			remote_backends[i].map_len[j] = 0;
		}
		for (int j = 0; j < VRDMA_MAX_MR; j++)
			remote_backends[i].mrs[j] = NULL;
	}
	fabric_sock = -1;
	fabric_listen = -1;
	fabric_is_broker = false;
	fabric_channel_num = VRDMA_FABRIC_CHANNELS_DEFAULT;
	fabric_transport = VRDMA_FABRIC_TRANSPORT_NONE;
	fabric_qp_epoch = fabric_make_qp_epoch();
	fabric_resp_batch_flushing = false;
	fabric_wr_batch_flushing = false;
	fabric_txq_reset();
	fabric_next_retry_ns = 0;
	memset(fabric_path, 0, sizeof(fabric_path));
	memset(fabric_remote_endpoint, 0, sizeof(fabric_remote_endpoint));
}

static int
fabric_init_tcp_client(const char *path)
{
	uint32_t i;

	snprintf(fabric_remote_endpoint, sizeof(fabric_remote_endpoint),
		 "%s", path);
	fabric_transport = VRDMA_FABRIC_TRANSPORT_TCP;
	fabric_channel_num = fabric_configured_channel_num();
	fabric_txq_prepare();

	for (i = 0; i < fabric_channel_num; i++) {
		int fd = fabric_tcp_connect(path);

		if (fd < 0) {
			fabric_handle_client_disconnect("initial-connect-failed");
			fabric_next_retry_ns = fabric_now_ns();
			RTE_LOG(WARNING, VRDMA_FABRIC,
				"fabric initial connect failed: endpoint=%s channel=%u channels=%u, will retry in poll loop\n",
				fabric_remote_endpoint, i, fabric_channel_num);
			return 0;
		}
		fabric_channels[i].fd = fd;
		fabric_channels[i].channel_id = i;
		if (i == 0)
			fabric_sock = fd;
	}
	RTE_LOG(INFO, VRDMA_FABRIC,
		"fabric tcp client connected endpoint=%s channels=%u\n",
		fabric_remote_endpoint, fabric_channel_num);
	return 0;
}

static int
fabric_init_tcp_broker(const char *path)
{
	fabric_channel_num = fabric_configured_channel_num();
	fabric_listen = fabric_tcp_listen(path);
	if (fabric_listen < 0)
		return -1;
	fabric_transport = VRDMA_FABRIC_TRANSPORT_TCP;
	fabric_is_broker = true;
	fabric_txq_prepare();
	return 0;
}

static int
fabric_init_unix_connect(int fd, struct sockaddr_un *addr)
{
	if (connect(fd, (struct sockaddr *)addr, sizeof(*addr)) != 0)
		return -1;
	fabric_sock = fd;
	fabric_is_broker = false;
	fabric_transport = VRDMA_FABRIC_TRANSPORT_UNIX;
	return 0;
}

static int
fabric_init_unix(const char *path)
{
	struct sockaddr_un addr;
	int fd;

	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(fabric_path, sizeof(fabric_path), "%s", path);
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -1;
	if (fabric_init_unix_connect(fd, &addr) == 0)
		return 0;
	close(fd);

	fabric_listen = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0);
	if (fabric_listen < 0)
		return -1;

	unlink(fabric_path);
	if (bind(fabric_listen, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		if (errno == EADDRINUSE) {
			fabric_close_fd(&fabric_listen);
			fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0);
			if (fd >= 0 &&
			    fabric_init_unix_connect(fd, &addr) == 0)
				return 0;
			if (fd >= 0)
				close(fd);
		}
		fabric_close_fd(&fabric_listen);
		return -1;
	}
	if (listen(fabric_listen, 16) < 0) {
		fabric_close_fd(&fabric_listen);
		return -1;
	}

	fabric_is_broker = true;
	fabric_transport = VRDMA_FABRIC_TRANSPORT_UNIX;
	return 0;
}

int vrdma_fabric_v1_init(const struct vrdma_fabric_cfg *cfg)
{
	const char *path = cfg ? cfg->path : NULL;

	if (cfg && cfg->mode == VRDMA_RUNTIME_MODE_V2) {
		RTE_LOG(ERR, VRDMA_FABRIC,
			"refusing to start V1 TCP fabric in V2 mode\n");
		return -EINVAL;
	}

	fabric_reset_globals();

	if (!path || path[0] == '\0')
		return 0;

	fabric_log_runtime_config(path);

	if (strncmp(path, "tcp://", 6) == 0)
		return fabric_init_tcp_client(path);
	if (strncmp(path, "tcp-listen://", 13) == 0)
		return fabric_init_tcp_broker(path);

	return fabric_init_unix(path);
}

void vrdma_fabric_v1_fini(void)
{
	int i;

	for (i = 0; i < VRDMA_MAX_QP; i++) {
		if (peer_table[i]) {
			rte_free(peer_table[i]);
			peer_table[i] = NULL;
		}
		if (peer_remote_table[i]) {
			rte_free(peer_remote_table[i]);
			peer_remote_table[i] = NULL;
		}
	}
	for (i = 0; i < VRDMA_FABRIC_MAX_BACKENDS; i++) {
		if (remote_backends[i].backend_id >= 0) {
			fabric_remote_clear(&remote_backends[i]);
			remote_backends[i].backend_id = -1;
		}
	}
	for (i = 0; i < VRDMA_FABRIC_MAX_BACKENDS; i++)
		fabric_client_remove_idx(i);
	fabric_txq_stop_worker();
	for (i = 0; i < VRDMA_FABRIC_CHANNELS_MAX; i++)
		fabric_close_fd(&fabric_channels[i].fd);
	fabric_close_fd(&fabric_sock);
	fabric_close_fd(&fabric_listen);
	if (fabric_is_broker && fabric_path[0])
		unlink(fabric_path);
	fabric_transport = VRDMA_FABRIC_TRANSPORT_NONE;
	fabric_resp_batch_flushing = false;
	fabric_wr_batch_flushing = false;
	for (i = 0; i < VRDMA_FABRIC_CHANNELS_MAX; i++) {
		rte_free(fabric_txqs[i].bufs);
		fabric_txqs[i].bufs = NULL;
		fabric_txqs[i].failed = false;
	}
	fabric_next_retry_ns = 0;
	memset(fabric_resp_routes, 0, sizeof(fabric_resp_routes));
	memset(fabric_remote_endpoint, 0, sizeof(fabric_remote_endpoint));
}

int vrdma_fabric_v1_register_backend(int backend_id, const uint8_t *gid, int gid_len)
{
	if (gid_len > (int)sizeof(((struct vrdma_fabric_peer *)0)->gid))
		return -1;
	if (gid && gid_len == (int)sizeof(((struct vrdma_fabric_peer *)0)->gid) &&
	    fabric_gid_add(backend_id, gid) != 0)
		return -1;

	fabric_backend_id = backend_id;
	RTE_LOG(INFO, VRDMA_FABRIC,
		"register backend=%d broker=%d enabled=%d path=%s\n",
		backend_id, fabric_is_broker, fabric_enabled(),
		fabric_path[0] ? fabric_path : "(none)");
	if (!fabric_enabled() || fabric_is_broker)
		return 0;
	return fabric_send_hello();
}

int vrdma_fabric_v1_get_backend_id(void)
{
	return fabric_backend_id;
}

int vrdma_fabric_v1_register_gid(int backend_id, const uint8_t *gid, int gid_len)
{
	struct vrdma_fabric_msg_hdr hdr;
	struct vrdma_fabric_gid_msg msg;
	struct iovec iov[2];
	char gid_buf[40];

	if (!gid || gid_len != (int)sizeof(msg.gid))
		return -1;

	if (fabric_gid_add(backend_id, gid) != 0)
		return -1;
	if (!fabric_enabled())
		return 0;

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = VRDMA_FABRIC_MSG_GID_REG;
	hdr.len = sizeof(msg);
	hdr.src_backend = backend_id;
	hdr.dst_backend = -1;
	memcpy(msg.gid, gid, sizeof(msg.gid));
	vrdma_format_gid(gid, gid_buf, sizeof(gid_buf));
	RTE_LOG(INFO, VRDMA_FABRIC,
		"send msg=%s src=%d dst=%d gid=%s broker=%d\n",
		fabric_msg_type_name(hdr.type), hdr.src_backend,
		hdr.dst_backend, gid_buf, fabric_is_broker);

	iov[0].iov_base = &hdr;
	iov[0].iov_len = sizeof(hdr);
	iov[1].iov_base = &msg;
	iov[1].iov_len = sizeof(msg);

	if (fabric_is_broker)
		return fabric_broadcast(&hdr, &msg, sizeof(msg), NULL, 0, hdr.src_backend);

	return fabric_send_iov(fabric_control_fd(), iov, 2, NULL, 0);
}

int vrdma_fabric_v1_unregister_gid(int backend_id, const uint8_t *gid, int gid_len)
{
	struct vrdma_fabric_msg_hdr hdr;
	struct vrdma_fabric_gid_msg msg;
	struct iovec iov[2];
	char gid_buf[40];

	if (!gid || gid_len != (int)sizeof(msg.gid))
		return -1;

	fabric_gid_del(backend_id, gid);
	if (!fabric_enabled())
		return 0;

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = VRDMA_FABRIC_MSG_GID_UNREG;
	hdr.len = sizeof(msg);
	hdr.src_backend = backend_id;
	hdr.dst_backend = -1;
	memcpy(msg.gid, gid, sizeof(msg.gid));
	vrdma_format_gid(gid, gid_buf, sizeof(gid_buf));
	RTE_LOG(INFO, VRDMA_FABRIC,
		"send msg=%s src=%d dst=%d gid=%s broker=%d\n",
		fabric_msg_type_name(hdr.type), hdr.src_backend,
		hdr.dst_backend, gid_buf, fabric_is_broker);

	iov[0].iov_base = &hdr;
	iov[0].iov_len = sizeof(hdr);
	iov[1].iov_base = &msg;
	iov[1].iov_len = sizeof(msg);

	if (fabric_is_broker)
		return fabric_broadcast(&hdr, &msg, sizeof(msg), NULL, 0, hdr.src_backend);

	return fabric_send_iov(fabric_control_fd(), iov, 2, NULL, 0);
}

int vrdma_fabric_v1_route_gid(const uint8_t *gid, int gid_len)
{
	int i;

	if (!gid || gid_len != 16)
		return -1;
	if (fabric_gid_is_zero(gid))
		return fabric_backend_id;
	for (i = 0; i < (int)RTE_DIM(gid_routes); i++) {
		if (!gid_routes[i].valid)
			continue;
		if (memcmp(gid_routes[i].gid, gid, 16) == 0)
			return gid_routes[i].backend_id;
	}
	return -1;
}

int vrdma_fabric_v1_backend_gid_count(int backend_id)
{
	int i;
	int count = 0;

	if (backend_id < 0)
		return 0;

	for (i = 0; i < (int)RTE_DIM(gid_routes); i++) {
		if (!gid_routes[i].valid)
			continue;
		if (gid_routes[i].backend_id != backend_id)
			continue;
		count++;
	}

	return count;
}

enum vrdma_fabric_transport
vrdma_fabric_v1_get_transport(void)
{
	return fabric_transport;
}

static uint32_t
vrdma_fabric_v1_get_path_mtu(void)
{
	return 5;
}

bool
vrdma_fabric_v1_remote_mem_fast_path_capable(void)
{
	return fabric_transport == VRDMA_FABRIC_TRANSPORT_UNIX;
}

int vrdma_fabric_v1_register_mr(int backend_id, const struct vrdma_mr *mr)
{
	struct vrdma_fabric_msg_hdr hdr;
	struct vrdma_fabric_mr_msg msg;
	struct iovec iov[3];
	uint32_t pages_len = 0;
	int iovcnt = 2;

	if (!mr || backend_id < 0)
		return -1;
	if (!fabric_enabled())
		return 0;

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = VRDMA_FABRIC_MSG_MR_REG;
	hdr.src_backend = backend_id;
	hdr.dst_backend = -1;

	memset(&msg, 0, sizeof(msg));
	msg.rkey = mr->rkey;
	msg.lkey = mr->lkey;
	msg.access_flags = mr->access_flags;
	msg.npages = mr->npages;
	msg.is_dma = mr->is_dma ? 1 : 0;
	msg.iova = mr->iova;
	msg.length = mr->length;

	if (!mr->is_dma && mr->npages) {
		pages_len = mr->npages * sizeof(uint64_t);
		if (pages_len + sizeof(msg) > VRDMA_FABRIC_MAX_DATA)
			pages_len = 0;
	}
	if (pages_len)
		hdr.len = sizeof(msg) + pages_len;
	else {
		msg.npages = 0;
		hdr.len = sizeof(msg);
	}

	iov[0].iov_base = &hdr;
	iov[0].iov_len = sizeof(hdr);
	iov[1].iov_base = &msg;
	iov[1].iov_len = sizeof(msg);
	if (pages_len) {
		iov[2].iov_base = (void *)(uintptr_t)mr->pages;
		iov[2].iov_len = pages_len;
		iovcnt = 3;
	}

	if (fabric_is_broker)
		return fabric_broadcast_iov(iov, iovcnt, NULL, 0, hdr.src_backend);

	return fabric_send_iov(fabric_control_fd(), iov, iovcnt, NULL, 0);
}

int vrdma_fabric_v1_unregister_mr(int backend_id, uint32_t rkey)
{
	struct vrdma_fabric_msg_hdr hdr;
	struct vrdma_fabric_mr_msg msg;
	struct iovec iov[2];

	if (backend_id < 0)
		return -1;
	if (!fabric_enabled())
		return 0;

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = VRDMA_FABRIC_MSG_MR_UNREG;
	hdr.len = sizeof(msg);
	hdr.src_backend = backend_id;
	hdr.dst_backend = -1;

	memset(&msg, 0, sizeof(msg));
	msg.rkey = rkey;

	iov[0].iov_base = &hdr;
	iov[0].iov_len = sizeof(hdr);
	iov[1].iov_base = &msg;
	iov[1].iov_len = sizeof(msg);

	if (fabric_is_broker)
		return fabric_broadcast(&hdr, &msg, sizeof(msg), NULL, 0, hdr.src_backend);

	return fabric_send_iov(fabric_control_fd(), iov, 2, NULL, 0);
}

const struct vrdma_mem_table *vrdma_fabric_v1_get_remote_mem(int backend_id)
{
	struct vrdma_fabric_remote *remote;

	remote = fabric_remote_get(backend_id, false);
	if (!remote)
		return NULL;
	return &remote->mem;
}

const struct vrdma_remote_mr *vrdma_fabric_v1_get_remote_mr(int backend_id,
							 uint32_t rkey)
{
	struct vrdma_fabric_remote *remote;
	int idx;

	remote = fabric_remote_get(backend_id, false);
	if (!remote)
		return NULL;
	idx = fabric_rkey_to_idx(rkey);
	if (idx < 0)
		return NULL;
	return remote->mrs[idx];
}

int vrdma_fabric_v1_publish_mem(int backend_id, const struct vrdma_mem_table *mem)
{
	struct vrdma_fabric_msg_hdr hdr;
	struct vrdma_fabric_mem_msg msg;
	struct iovec iov[2];
	int fds[RTE_VHOST_MEMORY_MAX_NREGIONS];
	int nfds = 0;
	int i;

	if (!fabric_enabled() || !mem)
		return 0;
	if (fabric_is_tcp())
		return 0;

	memset(&msg, 0, sizeof(msg));
	if (mem->nregions > RTE_VHOST_MEMORY_MAX_NREGIONS)
		msg.nregions = RTE_VHOST_MEMORY_MAX_NREGIONS;
	else
		msg.nregions = mem->nregions;

	for (i = 0; i < (int)msg.nregions; i++) {
		msg.regions[i].gpa = mem->regions[i].gpa;
		msg.regions[i].size = mem->regions[i].size;
		if (mem->fds[i] >= 0)
			fds[nfds++] = mem->fds[i];
	}

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = VRDMA_FABRIC_MSG_MEMTABLE;
	hdr.len = sizeof(msg);
	hdr.src_backend = backend_id;
	hdr.dst_backend = -1;

	iov[0].iov_base = &hdr;
	iov[0].iov_len = sizeof(hdr);
	iov[1].iov_base = &msg;
	iov[1].iov_len = sizeof(msg);

	if (fabric_is_broker)
		return fabric_broadcast(&hdr, &msg, sizeof(msg), fds, nfds,
					hdr.src_backend);

	return fabric_send_iov(fabric_control_fd(), iov, 2, fds, nfds);
}

struct vrdma_fabric_peer *vrdma_fabric_v1_lookup_qp(uint32_t qpn)
{
	if (qpn >= VRDMA_MAX_QP)
		return NULL;
	return peer_table[qpn];
}

const struct vrdma_fabric_peer *vrdma_fabric_v1_lookup_remote_qp(uint32_t qpn)
{
	if (qpn >= VRDMA_MAX_QP)
		return NULL;
	if (peer_remote_table[qpn] && peer_remote_table[qpn]->is_remote)
		return peer_remote_table[qpn];
	if (peer_table[qpn] && peer_table[qpn]->is_remote)
		return peer_table[qpn];
	return NULL;
}

int vrdma_fabric_v1_lookup_remote_backend_hint(uint32_t qpn)
{
	int backend_id;

	if (qpn >= VRDMA_MAX_QP)
		return -1;
	backend_id = remote_qpn_backend_hint[qpn];
	if (backend_id < 0 || backend_id == fabric_backend_id)
		return -1;
	return backend_id;
}

void vrdma_fabric_v1_register_qp(struct vrdma_dev *dev, uint32_t qpn)
{
	struct vrdma_fabric_peer *p;
	struct vrdma_fabric_msg_hdr hdr;
	struct vrdma_fabric_qp_msg msg;
	struct iovec iov[2];
	bool new_local = false;

	if (qpn >= VRDMA_MAX_QP)
		return;
	if (peer_table[qpn] && peer_table[qpn]->is_remote) {
		if (peer_remote_table[qpn])
			rte_free(peer_remote_table[qpn]);
		peer_remote_table[qpn] = peer_table[qpn];
		peer_table[qpn] = NULL;
	}
	if (!peer_table[qpn]) {
		p = rte_zmalloc("vrdma_peer", sizeof(*p), 0);
		if (!p)
			return;
		peer_table[qpn] = p;
		new_local = true;
	}
	p = peer_table[qpn];
	if (new_local || p->qp_gen == 0)
		p->qp_gen = fabric_next_local_qp_gen(qpn);
	p->dev = dev;
	p->qpn = qpn;
	p->backend_id = fabric_backend_id;
	p->is_remote = false;
	p->qp_epoch = fabric_qp_epoch;
	RTE_LOG(INFO, VRDMA_FABRIC,
		"qp reg local backend=%d qpn=%u gen=%llu epoch=%llu if=%s broker=%d\n",
		fabric_backend_id, qpn, (unsigned long long)p->qp_gen,
		(unsigned long long)p->qp_epoch,
		dev ? dev->ifname : "(null)", fabric_is_broker);

	if (!fabric_enabled())
		return;

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = VRDMA_FABRIC_MSG_QP_REG;
	hdr.len = sizeof(msg);
	hdr.src_backend = fabric_backend_id;
	hdr.dst_backend = -1;
	hdr.req_id = p->qp_epoch;
	msg.qpn = qpn;
	msg.gen = p->qp_gen;
	RTE_LOG(INFO, VRDMA_FABRIC,
		"send msg=%s src=%d dst=%d qpn=%u gen=%llu epoch=%llu broker=%d\n",
		fabric_msg_type_name(hdr.type), hdr.src_backend,
		hdr.dst_backend, qpn, (unsigned long long)msg.gen,
		(unsigned long long)hdr.req_id, fabric_is_broker);

	iov[0].iov_base = &hdr;
	iov[0].iov_len = sizeof(hdr);
	iov[1].iov_base = &msg;
	iov[1].iov_len = sizeof(msg);

	if (fabric_is_broker)
		fabric_broadcast(&hdr, &msg, sizeof(msg), NULL, 0, hdr.src_backend);
	else
		fabric_send_iov(fabric_control_fd(), iov, 2, NULL, 0);
}

void vrdma_fabric_v1_unregister_qp(uint32_t qpn)
{
	struct vrdma_fabric_msg_hdr hdr;
	struct vrdma_fabric_qp_msg msg;
	struct iovec iov[2];
	uint64_t local_gen = 0;
	uint64_t local_epoch = fabric_qp_epoch;

	if (qpn >= VRDMA_MAX_QP)
		return;
	local_gen = local_qp_gen[qpn];
	if (peer_table[qpn]) {
			bool was_local = !peer_table[qpn]->is_remote;
			uint64_t peer_gen = peer_table[qpn]->qp_gen;
			uint64_t peer_epoch = peer_table[qpn]->qp_epoch;

			if (was_local)
				local_gen = peer_gen;
			if (was_local && peer_epoch)
				local_epoch = peer_epoch;

			RTE_LOG(INFO, VRDMA_FABRIC,
				"qp unreg local backend=%d qpn=%u gen=%llu epoch=%llu was_local=%d broker=%d\n",
				fabric_backend_id, qpn, (unsigned long long)local_gen,
				(unsigned long long)local_epoch, was_local, fabric_is_broker);

		rte_free(peer_table[qpn]);
		peer_table[qpn] = NULL;
		/*
		 * Keep peer_remote_table[qpn] separate. Restoring it into
		 * peer_table[qpn] leaves a remote peer with dev == NULL that
		 * fabric_lookup_qp() matches, so vrdma_resolve_remote_wr_target()
		 * logs "no local dev" for in-flight RDMA writes.
		 */
		(void)vrdma_fabric_v1_flush_tx();
	}

	if (!fabric_enabled())
		return;

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = VRDMA_FABRIC_MSG_QP_UNREG;
	hdr.len = sizeof(msg);
	hdr.src_backend = fabric_backend_id;
	hdr.dst_backend = -1;
	hdr.req_id = local_epoch;
	msg.qpn = qpn;
	msg.gen = local_gen;
	RTE_LOG(INFO, VRDMA_FABRIC,
		"send msg=%s src=%d dst=%d qpn=%u gen=%llu epoch=%llu broker=%d\n",
		fabric_msg_type_name(hdr.type), hdr.src_backend,
		hdr.dst_backend, qpn, (unsigned long long)msg.gen,
		(unsigned long long)hdr.req_id, fabric_is_broker);

	iov[0].iov_base = &hdr;
	iov[0].iov_len = sizeof(hdr);
	iov[1].iov_base = &msg;
	iov[1].iov_len = sizeof(msg);

	if (fabric_is_broker)
		fabric_broadcast(&hdr, &msg, sizeof(msg), NULL, 0, hdr.src_backend);
	else
		fabric_send_iov(fabric_control_fd(), iov, 2, NULL, 0);
}

int vrdma_fabric_v1_poll(void)
{
	int handled = 0;

	if (fabric_is_tcp() && !fabric_is_broker && !fabric_channel_get(0))
		fabric_try_reconnect();

	if (!fabric_enabled())
		return 0;

	if (fabric_is_broker) {
		for (;;) {
			int fd = accept4(fabric_listen, NULL, NULL, SOCK_NONBLOCK);
			if (fd < 0) {
				if (errno == EAGAIN || errno == EWOULDBLOCK)
					break;
				break;
			}
			fabric_set_tcp_buffers(fd);
			fabric_set_tcp_low_latency_opts(fd);
			if (fabric_set_tcp_nodelay(fd) != 0) {
				close(fd);
				continue;
			}
			if (!fabric_client_add(fd))
				close(fd);
			else
				handled++;
		}

		for (;;) {
			int i;
			int did = 0;

			for (i = 0; i < VRDMA_FABRIC_MAX_BACKENDS; i++) {
				if (fabric_clients[i].fd < 0)
					continue;
				int ret = fabric_recv_one(fabric_clients[i].fd);
				if (ret < 0) {
					fabric_client_remove_idx(i);
					continue;
				}
				if (ret > 0) {
					did++;
					handled++;
				}
			}
			if (did == 0)
				break;
		}
		if (fabric_tcp_zerocopy_enabled()) {
			int i;

			for (i = 0; i < VRDMA_FABRIC_MAX_BACKENDS; i++) {
				if (fabric_clients[i].fd >= 0)
					fabric_tcp_zc_poll_fd(fabric_clients[i].fd);
			}
		}
	} else {
		for (;;) {
			uint32_t ch;
			int did = 0;

			for (ch = 0; ch < fabric_channel_num; ch++) {
				if (fabric_channels[ch].fd < 0)
					continue;
				int ret = fabric_recv_one(fabric_channels[ch].fd);
				if (ret < 0) {
					fabric_handle_client_disconnect("recv-failed");
					return handled;
				}
				if (ret > 0) {
					did++;
					handled++;
				}
			}
			if (did == 0)
				break;
		}
		if (fabric_tcp_zerocopy_enabled()) {
			uint32_t ch;

			for (ch = 0; ch < fabric_channel_num; ch++) {
				if (fabric_channels[ch].fd >= 0)
					fabric_tcp_zc_poll_fd(fabric_channels[ch].fd);
			}
		}
	}

	return handled;
}

int vrdma_fabric_v1_send_wr(int dst_backend, const struct vrdma_fabric_wr_msg *wr,
			 const void *data, uint32_t data_len, uint64_t req_id)
{
	struct vrdma_fabric_msg_hdr hdr;
	struct iovec iov[3];
	struct iovec payload_iov = { 0 };
	int iovcnt = 2;
	int ret;
	int fd;
	uint32_t channel_id;
	bool prefer_sync;

	if (!fabric_enabled() || !wr)
		return -1;

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = VRDMA_FABRIC_MSG_WR;
	hdr.len = sizeof(*wr) + data_len;
	hdr.src_backend = fabric_backend_id;
	hdr.dst_backend = dst_backend;
	hdr.req_id = req_id;
	channel_id = fabric_wr_channel_key(wr) % fabric_channel_num;
	hdr.flags = channel_id & VRDMA_FABRIC_MSG_FLAG_CHANNEL_MASK;

	iov[0].iov_base = &hdr;
	iov[0].iov_len = sizeof(hdr);
	iov[1].iov_base = (void *)(uintptr_t)wr;
	iov[1].iov_len = sizeof(*wr);
	if (data_len && data) {
		iov[2].iov_base = (void *)(uintptr_t)data;
		iov[2].iov_len = data_len;
		iovcnt = 3;
		payload_iov = iov[2];
	}
	prefer_sync = (wr->opcode == VRDMA_WR_RDMA_READ &&
		       !fabric_read_req_async_enabled()) ||
		      wr->opcode == VRDMA_WR_ATOMIC_CMP_AND_SWP ||
		      wr->opcode == VRDMA_WR_ATOMIC_FETCH_AND_ADD;

	if (fabric_is_broker) {
		if (dst_backend == fabric_backend_id) {
			vrdma_data_handle_remote_wr(wr, data, data_len,
						    hdr.src_backend, req_id);
			return 0;
		}
		if (data_len && data) {
			struct vrdma_fabric_client *c;

			c = fabric_client_for_backend_channel(dst_backend,
							      channel_id);
			if (!c)
				return -1;
			ret = fabric_wr_batch_queue_fd(c->fd, &hdr, wr,
						       &payload_iov, 1,
						       data_len);
			if (ret == 0)
				return 0;
			if (ret != -EOPNOTSUPP)
				return ret;
		}
		if (wr->opcode == VRDMA_WR_RDMA_READ && !data_len) {
			struct vrdma_fabric_client *c;

			c = fabric_client_for_backend_channel(dst_backend,
							      channel_id);
			if (!c)
				return -1;
			ret = fabric_read_req_batch_queue_fd(c->fd, &hdr, wr);
			if (ret == 0)
				return 0;
			if (ret != -EOPNOTSUPP)
				return ret;
		}
		if (prefer_sync) {
			struct vrdma_fabric_client *c;

			c = fabric_client_for_backend_channel(dst_backend,
							      channel_id);
			if (!c)
				return -1;
			ret = fabric_send_iov_sync(c->fd, iov, iovcnt);
		} else {
			ret = fabric_send_iov_to_backend_channel(dst_backend,
								 channel_id, iov,
								 iovcnt, NULL, 0);
		}
	} else {
		struct vrdma_fabric_channel *ch = fabric_channel_pick(channel_id);

		if (!ch)
			return -1;
		fd = ch->fd;
		if (data_len && data) {
			ret = fabric_wr_batch_queue_fd(fd, &hdr, wr,
						       &payload_iov, 1,
						       data_len);
			if (ret == 0)
				return 0;
			if (ret != -EOPNOTSUPP)
				return ret;
		}
		if (wr->opcode == VRDMA_WR_RDMA_READ && !data_len) {
			ret = fabric_read_req_batch_queue_fd(fd, &hdr, wr);
			if (ret == 0)
				return 0;
			if (ret != -EOPNOTSUPP)
				return ret;
		}
		if (prefer_sync)
			ret = fabric_send_iov_sync(fd, iov, iovcnt);
		else
			ret = fabric_send_iov(fd, iov, iovcnt, NULL, 0);
	}

	if (ret != 0) {
		RTE_LOG(WARNING, VRDMA_FABRIC,
			"send msg=%s failed src=%d dst=%d req_id=%llu qpn=%u src_qpn=%u opcode=%u data_len=%u broker=%d transport=%d\n",
			fabric_msg_type_name(hdr.type), hdr.src_backend,
			hdr.dst_backend, (unsigned long long)hdr.req_id,
			wr->qpn, wr->src_qpn, wr->opcode, data_len,
			fabric_is_broker, (int)fabric_transport);
	}

	return ret;
}

const struct vrdma_fabric_ops *
vrdma_fabric_v1_tcp_ops(void)
{
	static const struct vrdma_fabric_ops ops = {
		.init = vrdma_fabric_v1_init,
		.fini = vrdma_fabric_v1_fini,
		.publish_mem = vrdma_fabric_v1_publish_mem,
		.register_backend = vrdma_fabric_v1_register_backend,
		.register_qp = vrdma_fabric_v1_register_qp,
		.unregister_qp = vrdma_fabric_v1_unregister_qp,
		.poll = vrdma_fabric_v1_poll,
		.send_wr = vrdma_fabric_v1_send_wr,
		.send_wr_direct = vrdma_fabric_v1_send_wr_direct,
		.flush_tx = vrdma_fabric_v1_flush_tx,
		.send_resp = vrdma_fabric_v1_send_resp,
		.send_resp_direct = vrdma_fabric_v1_send_resp_direct,
		.request_sync = vrdma_fabric_v1_request_sync,
		.lookup_qp = vrdma_fabric_v1_lookup_qp,
		.lookup_remote_qp = vrdma_fabric_v1_lookup_remote_qp,
		.lookup_remote_backend_hint = vrdma_fabric_v1_lookup_remote_backend_hint,
		.get_backend_id = vrdma_fabric_v1_get_backend_id,
		.register_gid = vrdma_fabric_v1_register_gid,
		.unregister_gid = vrdma_fabric_v1_unregister_gid,
		.route_gid = vrdma_fabric_v1_route_gid,
		.backend_gid_count = vrdma_fabric_v1_backend_gid_count,
		.get_transport = vrdma_fabric_v1_get_transport,
		.get_path_mtu = vrdma_fabric_v1_get_path_mtu,
		.remote_mem_fast_path_capable =
			vrdma_fabric_v1_remote_mem_fast_path_capable,
		.register_mr = vrdma_fabric_v1_register_mr,
		.unregister_mr = vrdma_fabric_v1_unregister_mr,
		.get_remote_mem = vrdma_fabric_v1_get_remote_mem,
		.get_remote_mr = vrdma_fabric_v1_get_remote_mr,
	};

	return &ops;
}

int vrdma_fabric_v1_send_wr_direct(int dst_backend,
				const struct vrdma_fabric_wr_msg *wr,
				const struct iovec *payload_iov,
				int payload_iovcnt, uint32_t data_len,
				uint64_t req_id)
{
	struct vrdma_fabric_msg_hdr hdr;
	struct iovec iov[2 + VRDMA_FABRIC_IOV_MAX];
	int iovcnt = 2;
	int ret;
	int fd;
	uint32_t channel_id;
	int i;

	if (!fabric_enabled() || !wr)
		return -1;
	if (payload_iovcnt < 0 || payload_iovcnt > VRDMA_FABRIC_IOV_MAX)
		return -1;
	if ((data_len && !payload_iov) || (!data_len && payload_iovcnt != 0))
		return -1;

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = VRDMA_FABRIC_MSG_WR;
	hdr.len = sizeof(*wr) + data_len;
	hdr.src_backend = fabric_backend_id;
	hdr.dst_backend = dst_backend;
	hdr.req_id = req_id;
	channel_id = fabric_wr_channel_key(wr) % fabric_channel_num;
	hdr.flags = channel_id & VRDMA_FABRIC_MSG_FLAG_CHANNEL_MASK;

	iov[0].iov_base = &hdr;
	iov[0].iov_len = sizeof(hdr);
	iov[1].iov_base = (void *)(uintptr_t)wr;
	iov[1].iov_len = sizeof(*wr);

	for (i = 0; i < payload_iovcnt; i++) {
		iov[2 + i] = payload_iov[i];
		iovcnt++;
	}

	if (fabric_is_broker) {
		if (dst_backend == fabric_backend_id)
			return -EOPNOTSUPP;
		{
			struct vrdma_fabric_client *c;

			c = fabric_client_for_backend_channel(dst_backend,
							      channel_id);
			if (!c)
				return -1;
			ret = fabric_wr_batch_queue_fd(c->fd, &hdr, wr,
						       payload_iov,
						       payload_iovcnt,
						       data_len);
			if (ret == 0)
				return 0;
			if (ret != -EOPNOTSUPP)
				return ret;
		}
		ret = fabric_send_iov_to_backend_channel(dst_backend,
							 channel_id, iov,
							 iovcnt, NULL, 0);
	} else {
		struct vrdma_fabric_channel *ch = fabric_channel_pick(channel_id);

		if (!ch)
			return -1;
		fd = ch->fd;
		ret = fabric_wr_batch_queue_fd(fd, &hdr, wr,
					       payload_iov, payload_iovcnt,
					       data_len);
		if (ret == 0)
			return 0;
		if (ret != -EOPNOTSUPP)
			return ret;
		ret = fabric_send_iov(fd, iov, iovcnt, NULL, 0);
	}

	if (ret != 0) {
		RTE_LOG(WARNING, VRDMA_FABRIC,
			"send direct msg=%s failed src=%d dst=%d req_id=%llu qpn=%u src_qpn=%u opcode=%u data_len=%u iovcnt=%d broker=%d transport=%d\n",
			fabric_msg_type_name(hdr.type), hdr.src_backend,
			hdr.dst_backend, (unsigned long long)hdr.req_id,
			wr->qpn, wr->src_qpn, wr->opcode, data_len, iovcnt,
			fabric_is_broker, (int)fabric_transport);
	}

	return ret;
}

int vrdma_fabric_v1_send_resp_direct(int dst_backend, uint64_t req_id,
				     uint32_t status,
				     const struct iovec *payload_iov,
				     int payload_iovcnt, uint32_t data_len)
{
	struct vrdma_fabric_msg_hdr hdr;
	struct vrdma_fabric_resp_msg resp;
	struct iovec iov[2 + VRDMA_FABRIC_IOV_MAX];
	int iovcnt = 2;
	int ret;
	int fd = -1;
	uint32_t channel_id;
	int i;

	if (!fabric_enabled())
		return -1;
	if (payload_iovcnt < 0 || payload_iovcnt > VRDMA_FABRIC_IOV_MAX)
		return -EINVAL;
	if ((data_len && !payload_iov) || (!data_len && payload_iovcnt != 0))
		return -EINVAL;

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = VRDMA_FABRIC_MSG_WR_RESP;
	hdr.len = sizeof(resp) + data_len;
	hdr.src_backend = fabric_backend_id;
	hdr.dst_backend = dst_backend;
	hdr.req_id = req_id;
	channel_id = req_id ? (uint32_t)(req_id % fabric_channel_num) : 0;
	hdr.flags = channel_id & VRDMA_FABRIC_MSG_FLAG_CHANNEL_MASK;

	memset(&resp, 0, sizeof(resp));
	resp.status = status;
	resp.data_len = data_len;

	if (fabric_is_broker && dst_backend == fabric_backend_id) {
		void *tmp = NULL;

		if (!data_len) {
			vrdma_data_handle_remote_resp(req_id, status, NULL, 0);
			return 0;
		}
		if (payload_iovcnt == 1 &&
		    payload_iov[0].iov_len == data_len) {
			vrdma_data_handle_remote_resp(req_id, status,
						     payload_iov[0].iov_base,
						     data_len);
			return 0;
		}

		tmp = rte_malloc("vrdma_resp_direct_loopback", data_len, 0);
		if (!tmp)
			return -ENOMEM;
		ret = fabric_copy_iov_to_buf(tmp, data_len, payload_iov,
					     payload_iovcnt);
		if (ret == 0)
			vrdma_data_handle_remote_resp(req_id, status, tmp,
						     data_len);
		rte_free(tmp);
		return ret;
	}

	iov[0].iov_base = &hdr;
	iov[0].iov_len = sizeof(hdr);
	iov[1].iov_base = &resp;
	iov[1].iov_len = sizeof(resp);
	for (i = 0; i < payload_iovcnt; i++) {
		iov[2 + i] = payload_iov[i];
		iovcnt++;
	}

	if (fabric_is_broker) {
		struct vrdma_fabric_client *c;

		fd = fabric_resp_route_lookup(req_id, dst_backend);
		if (fd < 0) {
			c = fabric_client_for_backend_channel(dst_backend,
							      channel_id);
			if (!c)
				return -1;
			fd = c->fd;
		}
		if (data_len && !fabric_resp_should_direct_send(data_len)) {
			ret = fabric_data_batch_queue_iov_fd(fd, iov, iovcnt,
							     data_len);
			if (ret == 0)
				return 0;
			if (ret != -EOPNOTSUPP)
				return ret;
		}
		ret = fabric_send_iov(fd, iov, iovcnt, NULL, 0);
	} else {
		struct vrdma_fabric_channel *ch = fabric_channel_pick(channel_id);

		if (!ch)
			return -1;
		fd = ch->fd;
		if (data_len && !fabric_resp_should_direct_send(data_len)) {
			ret = fabric_data_batch_queue_iov_fd(fd, iov,
							     iovcnt, data_len);
			if (ret == 0)
				return 0;
			if (ret != -EOPNOTSUPP)
				return ret;
		}
		ret = fabric_send_iov(fd, iov, iovcnt, NULL, 0);
	}

	if (ret != 0) {
		RTE_LOG(WARNING, VRDMA_FABRIC,
			"send direct msg=%s failed src=%d dst=%d req_id=%llu status=%u data_len=%u iovcnt=%d broker=%d transport=%d\n",
			fabric_msg_type_name(hdr.type), hdr.src_backend,
			hdr.dst_backend, (unsigned long long)hdr.req_id,
			status, data_len, iovcnt, fabric_is_broker,
			(int)fabric_transport);
	}

	return ret;
}

int vrdma_fabric_v1_send_resp(int dst_backend, uint64_t req_id, uint32_t status,
			   const void *data, uint32_t data_len)
{
	struct vrdma_fabric_msg_hdr hdr;
	struct vrdma_fabric_resp_msg resp;
	struct iovec iov[3];
	int iovcnt = 2;
	int ret;
	int fd = -1;
	uint32_t channel_id;

	if (!fabric_enabled())
		return -1;

	memset(&hdr, 0, sizeof(hdr));
	hdr.type = VRDMA_FABRIC_MSG_WR_RESP;
	hdr.len = sizeof(resp) + data_len;
	hdr.src_backend = fabric_backend_id;
	hdr.dst_backend = dst_backend;
	hdr.req_id = req_id;
	channel_id = req_id ? (uint32_t)(req_id % fabric_channel_num) : 0;
	hdr.flags = channel_id & VRDMA_FABRIC_MSG_FLAG_CHANNEL_MASK;

	resp.status = status;
	resp.data_len = data_len;

	iov[0].iov_base = &hdr;
	iov[0].iov_len = sizeof(hdr);
	iov[1].iov_base = &resp;
	iov[1].iov_len = sizeof(resp);
	if (data_len && data) {
		iov[2].iov_base = (void *)(uintptr_t)data;
		iov[2].iov_len = data_len;
		iovcnt = 3;
	}

	if (fabric_is_broker) {
		if (dst_backend == fabric_backend_id) {
			vrdma_data_handle_remote_resp(req_id, status, data, data_len);
			return 0;
		}
		if (data_len && !fabric_resp_should_direct_send(data_len)) {
			struct vrdma_fabric_client *c;

			fd = fabric_resp_route_lookup(req_id, dst_backend);
			if (fd < 0) {
				c = fabric_client_for_backend_channel(dst_backend,
								      channel_id);
				if (!c)
					return -1;
				fd = c->fd;
			}
			ret = fabric_data_batch_queue_iov_fd(fd, iov, iovcnt,
							     data_len);
			if (ret == 0)
				return 0;
			if (ret != -EOPNOTSUPP)
				return ret;
		}
		if (!data_len) {
			struct vrdma_fabric_client *c;

			fd = fabric_resp_route_lookup(req_id, dst_backend);
			if (fd < 0) {
				c = fabric_client_for_backend_channel(dst_backend,
								      channel_id);
				if (!c)
					return -1;
				fd = c->fd;
			}
			ret = fabric_resp_batch_queue_fd(fd, &hdr, &resp);
			if (ret == 0)
				return 0;
			if (ret != -EOPNOTSUPP)
				return ret;
		}
		if (fd < 0) {
			struct vrdma_fabric_client *c;

			c = fabric_client_for_backend_channel(dst_backend,
							      channel_id);
			if (!c)
				return -1;
			fd = c->fd;
		}
		ret = fabric_send_iov(fd, iov, iovcnt, NULL, 0);
	} else {
		struct vrdma_fabric_channel *ch = fabric_channel_pick(channel_id);

		if (!ch)
			return -1;
		fd = ch->fd;
		if (data_len && !fabric_resp_should_direct_send(data_len)) {
			ret = fabric_data_batch_queue_iov_fd(fd, iov,
							     iovcnt, data_len);
			if (ret == 0)
				return 0;
			if (ret != -EOPNOTSUPP)
				return ret;
		}
		if (!data_len) {
			ret = fabric_resp_batch_queue_fd(fd, &hdr, &resp);
			if (ret == 0)
				return 0;
			if (ret != -EOPNOTSUPP)
				return ret;
		}
		ret = fabric_send_iov(fd, iov, iovcnt, NULL, 0);
	}

	if (ret != 0) {
		RTE_LOG(WARNING, VRDMA_FABRIC,
			"send msg=%s failed src=%d dst=%d req_id=%llu status=%u data_len=%u broker=%d transport=%d\n",
			fabric_msg_type_name(hdr.type), hdr.src_backend,
			hdr.dst_backend, (unsigned long long)hdr.req_id,
			status, data_len, fabric_is_broker,
			(int)fabric_transport);
	}

	return ret;
}
