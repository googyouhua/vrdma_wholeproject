/* SPDX-License-Identifier: BSD-3-Clause */

#include "rdma_common.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>

#include <rte_cycles.h>
#include <rte_log.h>
#include <rte_malloc.h>
#include <rte_per_lcore.h>

RTE_LOG_REGISTER_SUFFIX(vrdma_data_logtype, vrdma_data, INFO);
#define RTE_LOGTYPE_VRDMA_DATA vrdma_data_logtype

#define VRDMA_FABRIC_MAX_PENDING 1024
#define VRDMA_PENDING_TIMEOUT_MS 5000
#define VRDMA_V2_READ_PENDING_TIMEOUT_MS_DEFAULT 30000U
#define VRDMA_ROUTE_LOG_MAX      64
#define VRDMA_WQE_PARSE_OK       0
#define VRDMA_WQE_PARSE_DEFER    1
#define VRDMA_WQE_PARSE_FALLBACK 2
#define VRDMA_WQE_PARSE_ERR      -1
#define VRDMA_WQE_SNAPSHOT_MAX   (RTE_MAX(sizeof(struct vrdma_cmd_post_send), \
					  sizeof(struct virtio_rdma_cmd_post_send)) + \
				  VRDMA_MAX_INLINE)
#define VRDMA_REMOTE_SEND_PENDING_MAX 4096
#define VRDMA_PENDING_SLOT_MASK  (VRDMA_FABRIC_MAX_PENDING - 1U)
#define VRDMA_PENDING_SLOT_BITS  __builtin_ctz(VRDMA_FABRIC_MAX_PENDING)
#define VRDMA_USED_PUBLISH_BATCH_DEFAULT 64U
#define VRDMA_USED_PUBLISH_BATCH_MAX     1024U
#define VRDMA_REMOTE_CQ_BATCH_DEFAULT    64U
#define VRDMA_REMOTE_CQ_BATCH_MAX        1024U
#define VRDMA_PENDING_TIMEOUT_CHECK_US   1000U
#define VRDMA_V2_READ_PENDING_HIGH_WM    (VRDMA_FABRIC_MAX_PENDING - 64U)
#define VRDMA_V2_DEFERRED_READ_MAX       4096U
#define VRDMA_V2_DEFERRED_READ_DRAIN_BUDGET 64U
#define VRDMA_V2_READ_RETRY_MAX          4U
#define VRDMA_SIGNAL_ALL_WR              0U
#define VRDMA_V2_WRITE_ACK_FAST_MIN_BYTES_DEFAULT 65536U

#if (VRDMA_FABRIC_MAX_PENDING & VRDMA_PENDING_SLOT_MASK) != 0
#error "VRDMA_FABRIC_MAX_PENDING must be a power of two"
#endif

enum vrdma_route_log_kind {
	VRDMA_ROUTE_LOG_LOCAL_GID = 1,
	VRDMA_ROUTE_LOG_LOCAL_QPN_FALLBACK,
	VRDMA_ROUTE_LOG_REMOTE_GID,
	VRDMA_ROUTE_LOG_REMOTE_QPN_FALLBACK,
};

struct vrdma_pending_req {
	struct vrdma_pending_req *resp_ready_next;
	struct vrdma_pending_req *resp_ready_prev;
	uint64_t req_id;
	struct vrdma_dev *dev;
	int dst_backend;
	enum vrdma_fabric_backend_kind fabric_route;
	uint32_t qpn;
	uint64_t qp_instance_id;
	uint32_t timeout_ms;
	uint32_t send_cqn;
	uint32_t opcode;
	uint64_t wr_id;
	uint32_t imm_data;
	uint32_t wc_flags;
	uint32_t byte_len;
	uint32_t status;
	uint32_t resp_byte_len;
	uint32_t num_sge;
	uint32_t retry_count;
	uint64_t timeout_tsc;
	struct vrdma_sge sge[VRDMA_MAX_SGE];
	struct vrdma_fabric_wr_msg retry_wr;
	bool send_cqe;
	bool resp_ready;
	bool resp_ready_queued;
	bool retry_valid;
};

struct vrdma_route_log_entry {
	bool valid;
	uint8_t kind;
	int src_backend;
	int src_vid;
	int dst_vid;
	uint32_t src_qpn;
	uint32_t dst_qpn;
	uint32_t opcode;
	uint8_t gid[16];
};

struct vrdma_remote_send_pending {
	struct vrdma_remote_send_pending *next;
	struct vrdma_fabric_wr_msg wr;
	int src_backend;
	enum vrdma_fabric_backend_kind resp_route;
	uint64_t req_id;
	uint32_t data_len;
	uint8_t data[];
};

struct vrdma_v2_deferred_read {
	struct vrdma_v2_deferred_read *next;
	struct vrdma_dev *dev;
	uint32_t qpn;
	uint64_t qp_instance_id;
	int dst_backend;
	uint32_t remote_qpn;
	uint64_t wr_id;
	uint32_t send_flags;
	uint32_t send_wc_flags;
	struct vrdma_sge sge;
	union vrdma_wr_union u;
	uint8_t dgid[16];
	bool has_dgid;
};

struct vrdma_read_resp_cache {
	void *buf;
	uint32_t cap;
};

static RTE_DEFINE_PER_LCORE(struct vrdma_read_resp_cache, vrdma_read_resp_cache);

struct vrdma_remote_target_cache {
	bool valid;
	int src_backend;
	uint32_t qpn;
	uint8_t dgid[16];
	struct vrdma_dev *dev;
	struct vrdma_qp *qp;
};

static struct vrdma_pending_req *pending_reqs[VRDMA_FABRIC_MAX_PENDING];
static struct vrdma_pending_req pending_req_pool[VRDMA_FABRIC_MAX_PENDING];
static bool pending_req_in_use[VRDMA_FABRIC_MAX_PENDING];
static uint16_t pending_req_free_stack[VRDMA_FABRIC_MAX_PENDING];
static uint16_t pending_req_free_count;
static uint32_t pending_req_active_count;
static uint64_t pending_next_timeout_tsc;
static uint64_t pending_next_scan_tsc;
static bool pending_req_pool_ready;
static struct vrdma_route_log_entry route_logs[VRDMA_ROUTE_LOG_MAX];
static struct vrdma_remote_send_pending *remote_send_pending_head;
static struct vrdma_remote_send_pending *remote_send_pending_tail;
static struct vrdma_v2_deferred_read *deferred_read_head;
static struct vrdma_v2_deferred_read *deferred_read_tail;
static uint64_t pending_next_id = 1;
static enum vrdma_rq_full_mode rq_full_mode = VRDMA_RQ_FULL_DROP;
static uint32_t route_log_next;
static uint32_t remote_send_pending_count;
static uint32_t deferred_read_count;
static uint32_t pending_resp_ready_count;
static struct vrdma_pending_req *pending_resp_ready_head;
static struct vrdma_pending_req *pending_resp_ready_tail;
static uint64_t cq_push_no_avail_warn_count;
static uint64_t deferred_send_cq_push_fail_warn_count;
static uint64_t pending_resp_cq_retry_fail_warn_count;
static uint64_t direct_resp_cq_retry_fail_warn_count;
static uint64_t pending_read_backpressure_warn_count;
static uint64_t pending_read_mismatch_warn_count;
static uint64_t deferred_read_enqueue_warn_count;
static uint64_t deferred_read_drain_warn_count;
static uint64_t deferred_read_sq_absorb_warn_count;
static uint64_t deferred_read_sq_stop_warn_count;
static uint64_t v2_read_submit_diag_count;
static uint64_t v2_read_resp_tx_diag_count;
static uint64_t v2_read_resp_rx_diag_count;
static uint64_t v2_read_retry_warn_count;
static uint64_t v2_read_retry_fail_warn_count;

struct vrdma_remote_cq_batch {
	struct vrdma_dev *dev;
	uint32_t cqn;
	uint64_t published;
	bool notify_required;
};

struct vrdma_cq_fast_cache {
	struct vrdma_dev *dev;
	uint32_t cqn;
	struct vrdma_cq *cq;
	struct vrdma_vq *vq;
	bool valid;
};

static struct vrdma_remote_cq_batch remote_cq_batch;
static struct vrdma_cq_fast_cache write_ack_cq_cache;
static struct vrdma_remote_target_cache remote_target_cache[VRDMA_MAX_QP];

static uint32_t vrdma_page_limited_len(uint64_t addr, uint32_t len);

enum vrdma_write_ack_fast_skip_reason {
	VRDMA_WRITE_ACK_FAST_SKIP_OPCODE,
	VRDMA_WRITE_ACK_FAST_SKIP_RESP,
	VRDMA_WRITE_ACK_FAST_SKIP_UNSIGNALED,
	VRDMA_WRITE_ACK_FAST_SKIP_DEV,
	VRDMA_WRITE_ACK_FAST_SKIP_QP,
	VRDMA_WRITE_ACK_FAST_SKIP_CQ,
	VRDMA_WRITE_ACK_FAST_SKIP_MAX,
};

static uint64_t write_ack_fast_skip_count[VRDMA_WRITE_ACK_FAST_SKIP_MAX];

static bool
vrdma_log_first_then_pow2(uint64_t *counter)
{
	uint64_t n;

	if (!counter)
		return true;
	n = ++*counter;
	return n <= 16 || (n & (n - 1)) == 0;
}

static const char *
vrdma_write_ack_fast_skip_name(enum vrdma_write_ack_fast_skip_reason reason)
{
	switch (reason) {
	case VRDMA_WRITE_ACK_FAST_SKIP_OPCODE:
		return "opcode";
	case VRDMA_WRITE_ACK_FAST_SKIP_RESP:
		return "resp";
	case VRDMA_WRITE_ACK_FAST_SKIP_UNSIGNALED:
		return "unsignaled";
	case VRDMA_WRITE_ACK_FAST_SKIP_DEV:
		return "dev";
	case VRDMA_WRITE_ACK_FAST_SKIP_QP:
		return "qp";
	case VRDMA_WRITE_ACK_FAST_SKIP_CQ:
		return "cq";
	default:
		return "unknown";
	}
}

static void
vrdma_write_ack_fast_log_skip(enum vrdma_write_ack_fast_skip_reason reason,
			      const struct vrdma_pending_req *req,
			      uint64_t req_id, uint32_t status,
			      uint32_t data_len, int ret)
{
	uint64_t *counter;

	if (reason >= VRDMA_WRITE_ACK_FAST_SKIP_MAX)
		return;

	counter = &write_ack_fast_skip_count[reason];
	if (!vrdma_log_first_then_pow2(counter))
		return;

	RTE_LOG(WARNING, VRDMA_DATA,
		"write ack fast skip: reason=%s count=%llu req_id=%llu opcode=%u send_cqe=%u dev=%p qpn=%u cqn=%u status=%u data_len=%u ret=%d\n",
		vrdma_write_ack_fast_skip_name(reason),
		(unsigned long long)*counter,
		(unsigned long long)req_id,
		req ? req->opcode : UINT32_MAX,
		req && req->send_cqe ? 1U : 0U,
		req ? (void *)req->dev : NULL,
		req ? req->qpn : UINT32_MAX,
		req ? req->send_cqn : UINT32_MAX,
		status, data_len, ret);
}

static bool
vrdma_data_path_verbose(void)
{
	static int cached = -1;

	return vrdma_env_flag_cached("VRDMA_VERBOSE_DATA_PATH", &cached);
}

static bool
vrdma_v2_write_ack_fast_complete_enabled(void)
{
	static int cached = -1;

	return vrdma_env_flag_cached("VRDMA_V2_WRITE_ACK_FAST_COMPLETE", &cached);
}

static uint32_t
vrdma_env_u32_cached_local(const char *name, uint32_t defval, uint32_t minval,
			   uint32_t maxval, uint32_t *cache)
{
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (*cache != UINT32_MAX)
		return *cache;

	env = getenv(name);
	if (!env || env[0] == '\0') {
		*cache = defval;
		return *cache;
	}

	val = strtoul(env, &end, 0);
	if (end == env)
		val = defval;
	if (val < minval)
		val = minval;
	if (val > maxval)
		val = maxval;
	*cache = (uint32_t)val;
	return *cache;
}

static uint32_t
vrdma_v2_write_ack_fast_min_bytes(void)
{
	static uint32_t cached = UINT32_MAX;

	return vrdma_env_u32_cached_local("VRDMA_V2_DIRECT_WR_RX_MIN_BYTES",
					  VRDMA_V2_WRITE_ACK_FAST_MIN_BYTES_DEFAULT,
					  0, VRDMA_FABRIC_MAX_DATA, &cached);
}

static bool
vrdma_v2_write_ack_batch_complete_enabled(void)
{
	static int cached = -1;

	return vrdma_env_flag_cached("VRDMA_V2_WRITE_ACK_BATCH_COMPLETE", &cached);
}

static uint32_t
vrdma_used_publish_batch(void)
{
	static uint32_t cached;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached)
		return cached;

	env = getenv("VRDMA_USED_PUBLISH_BATCH");
	if (!env || env[0] == '\0') {
		cached = VRDMA_USED_PUBLISH_BATCH_DEFAULT;
		return cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env || val == 0)
		val = VRDMA_USED_PUBLISH_BATCH_DEFAULT;
	if (val > VRDMA_USED_PUBLISH_BATCH_MAX)
		val = VRDMA_USED_PUBLISH_BATCH_MAX;
	cached = (uint32_t)val;
	return cached;
}

static uint32_t
vrdma_remote_cq_batch_max(void)
{
	static uint32_t cached = UINT32_MAX;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached != UINT32_MAX)
		return cached;

	env = getenv("VRDMA_REMOTE_CQ_BATCH");
	if (!env || env[0] == '\0') {
		cached = VRDMA_REMOTE_CQ_BATCH_DEFAULT;
		return cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env)
		val = VRDMA_REMOTE_CQ_BATCH_DEFAULT;
	if (val > VRDMA_REMOTE_CQ_BATCH_MAX)
		val = VRDMA_REMOTE_CQ_BATCH_MAX;
	cached = (uint32_t)val;
	return cached;
}

static bool
vrdma_sq_used_before_flush(void)
{
	static int cached = -1;
	const char *env;

	if (cached != -1)
		return cached != 0;

	env = getenv("VRDMA_SQ_USED_BEFORE_FLUSH");
	cached = (!env || env[0] == '\0' || strcmp(env, "0") != 0) ? 1 : 0;
	return cached != 0;
}

static bool
vrdma_sq_tail_flush_enabled(void)
{
	static int cached = -1;

	return vrdma_env_flag_cached("VRDMA_SQ_TAIL_FLUSH", &cached);
}

static bool
vrdma_sq_flush_on_publish_enabled(void)
{
	static int cached = -1;

	return vrdma_env_flag_cached("VRDMA_SQ_FLUSH_ON_PUBLISH", &cached);
}

enum vrdma_data_profile_slot {
	VRDMA_DATA_PROF_SUBMIT_REMOTE_WR,
	VRDMA_DATA_PROF_REMOTE_SEND_TOTAL,
	VRDMA_DATA_PROF_REMOTE_SEND_COPY,
	VRDMA_DATA_PROF_REMOTE_SEND_CQ,
	VRDMA_DATA_PROF_REMOTE_WRITE_TOTAL,
	VRDMA_DATA_PROF_REMOTE_WRITE_COPY,
	VRDMA_DATA_PROF_REMOTE_RESP,
	VRDMA_DATA_PROF_SGL_BUILD_IOV,
	VRDMA_DATA_PROF_CQ_PUSH,
	VRDMA_DATA_PROF_SQ_PROCESS,
	VRDMA_DATA_PROF_SQ_PROCESS_ACTIVE,
	VRDMA_DATA_PROF_SQ_PROCESS_EMPTY,
	VRDMA_DATA_PROF_SQ_DESC_CHAIN,
	VRDMA_DATA_PROF_SQ_MAP_DESC,
	VRDMA_DATA_PROF_SQ_PARSE_WQE,
	VRDMA_DATA_PROF_SQ_FAST_PARSE_WQE,
	VRDMA_DATA_PROF_WQE_SNAPSHOT,
	VRDMA_DATA_PROF_SGE_READY,
	VRDMA_DATA_PROF_SQ_HANDLE_SEND,
	VRDMA_DATA_PROF_SQ_USED_DEFER,
	VRDMA_DATA_PROF_SQ_CQ_DEFER,
	VRDMA_DATA_PROF_SEND_TRY_REMOTE,
	VRDMA_DATA_PROF_SEND_REMOTE_READY,
	VRDMA_DATA_PROF_SEND_SUBMIT_REMOTE,
	VRDMA_DATA_PROF_HANDLE_SEND_INIT,
	VRDMA_DATA_PROF_HANDLE_SEND_ROUTE,
	VRDMA_DATA_PROF_HANDLE_SEND_DISPATCH,
	VRDMA_DATA_PROF_HANDLE_SEND_RETURN,
	VRDMA_DATA_PROF_SUBMIT_REMOTE_FLAGS,
	VRDMA_DATA_PROF_SUBMIT_REMOTE_ALLOC,
	VRDMA_DATA_PROF_SUBMIT_REMOTE_FILL,
	VRDMA_DATA_PROF_SUBMIT_REMOTE_PENDING,
	VRDMA_DATA_PROF_SUBMIT_REMOTE_TX,
	VRDMA_DATA_PROF_SUBMIT_REMOTE_COMPLETE,
	VRDMA_DATA_PROF_REMOTE_WRITE_FAST_PATH,
	VRDMA_DATA_PROF_REMOTE_READ_FAST_PATH,
	VRDMA_DATA_PROF_USED_PUBLISH,
	VRDMA_DATA_PROF_REMOTE_TARGET_LOOKUP,
	VRDMA_DATA_PROF_REMOTE_PAYLOAD_PREPARE,
	VRDMA_DATA_PROF_DATA_PROCESS,
	VRDMA_DATA_PROF_REMOTE_READ_SERVER_TOTAL,
	VRDMA_DATA_PROF_REMOTE_READ_BUILD_IOV,
	VRDMA_DATA_PROF_REMOTE_READ_SEND_RESP,
	VRDMA_DATA_PROF_REMOTE_READ_COPY_FALLBACK,
	VRDMA_DATA_PROF_REMOTE_RESP_LOOKUP,
	VRDMA_DATA_PROF_REMOTE_RESP_COMPLETE,
	VRDMA_DATA_PROF_REMOTE_RESP_TAKE,
	VRDMA_DATA_PROF_REMOTE_RESP_FREE,
	VRDMA_DATA_PROF_PENDING_COMPLETE,
	VRDMA_DATA_PROF_PENDING_READ_NO_COPY,
	VRDMA_DATA_PROF_PENDING_READ_COPY_FAST,
	VRDMA_DATA_PROF_PENDING_READ_COPY_SGL,
	VRDMA_DATA_PROF_PENDING_CQ_LOOKUP,
	VRDMA_DATA_PROF_PENDING_CQ_BUILD,
	VRDMA_DATA_PROF_PENDING_CQ_PUSH,
	VRDMA_DATA_PROF_WRITE_ACK_FAST_CQ,
	VRDMA_DATA_PROF_WRITE_ACK_FAST_COMPLETE,
	VRDMA_DATA_PROF_WRITE_ACK_BATCH_COMPLETE,
	VRDMA_DATA_PROF_WRITE_ACK_BATCH_FALLBACK,
	VRDMA_DATA_PROF_MAX,
};

struct vrdma_data_profile_stat {
	uint64_t count;
	uint64_t cycles;
	uint64_t bytes;
};

static struct vrdma_data_profile_stat data_profile_stats[VRDMA_DATA_PROF_MAX];

static const char *
vrdma_data_profile_name(enum vrdma_data_profile_slot slot)
{
	switch (slot) {
	case VRDMA_DATA_PROF_SUBMIT_REMOTE_WR:
		return "submit_remote_wr";
	case VRDMA_DATA_PROF_REMOTE_SEND_TOTAL:
		return "remote_send_total";
	case VRDMA_DATA_PROF_REMOTE_SEND_COPY:
		return "remote_send_copy";
	case VRDMA_DATA_PROF_REMOTE_SEND_CQ:
		return "remote_send_cq";
	case VRDMA_DATA_PROF_REMOTE_WRITE_TOTAL:
		return "remote_write_total";
	case VRDMA_DATA_PROF_REMOTE_WRITE_COPY:
		return "remote_write_copy";
	case VRDMA_DATA_PROF_REMOTE_RESP:
		return "remote_resp";
	case VRDMA_DATA_PROF_SGL_BUILD_IOV:
		return "sgl_build_iov";
	case VRDMA_DATA_PROF_CQ_PUSH:
		return "cq_push";
	case VRDMA_DATA_PROF_SQ_PROCESS:
		return "sq_process";
	case VRDMA_DATA_PROF_SQ_PROCESS_ACTIVE:
		return "sq_process_active";
	case VRDMA_DATA_PROF_SQ_PROCESS_EMPTY:
		return "sq_process_empty";
	case VRDMA_DATA_PROF_SQ_DESC_CHAIN:
		return "sq_desc_chain";
	case VRDMA_DATA_PROF_SQ_MAP_DESC:
		return "sq_map_desc";
	case VRDMA_DATA_PROF_SQ_PARSE_WQE:
		return "sq_parse_wqe";
	case VRDMA_DATA_PROF_SQ_FAST_PARSE_WQE:
		return "sq_fast_parse_wqe";
	case VRDMA_DATA_PROF_WQE_SNAPSHOT:
		return "wqe_snapshot";
	case VRDMA_DATA_PROF_SGE_READY:
		return "sge_ready";
	case VRDMA_DATA_PROF_SQ_HANDLE_SEND:
		return "sq_handle_send";
	case VRDMA_DATA_PROF_SQ_USED_DEFER:
		return "sq_used_defer";
	case VRDMA_DATA_PROF_SQ_CQ_DEFER:
		return "sq_cq_defer";
	case VRDMA_DATA_PROF_SEND_TRY_REMOTE:
		return "send_try_remote";
	case VRDMA_DATA_PROF_SEND_REMOTE_READY:
		return "send_remote_ready";
	case VRDMA_DATA_PROF_SEND_SUBMIT_REMOTE:
		return "send_submit_remote";
	case VRDMA_DATA_PROF_HANDLE_SEND_INIT:
		return "handle_send_init";
	case VRDMA_DATA_PROF_HANDLE_SEND_ROUTE:
		return "handle_send_route";
	case VRDMA_DATA_PROF_HANDLE_SEND_DISPATCH:
		return "handle_send_dispatch";
	case VRDMA_DATA_PROF_HANDLE_SEND_RETURN:
		return "handle_send_return";
	case VRDMA_DATA_PROF_SUBMIT_REMOTE_FLAGS:
		return "submit_remote_flags";
	case VRDMA_DATA_PROF_SUBMIT_REMOTE_ALLOC:
		return "submit_remote_alloc";
	case VRDMA_DATA_PROF_SUBMIT_REMOTE_FILL:
		return "submit_remote_fill";
	case VRDMA_DATA_PROF_SUBMIT_REMOTE_PENDING:
		return "submit_remote_pending";
	case VRDMA_DATA_PROF_SUBMIT_REMOTE_TX:
		return "submit_remote_tx";
	case VRDMA_DATA_PROF_SUBMIT_REMOTE_COMPLETE:
		return "submit_remote_complete";
	case VRDMA_DATA_PROF_REMOTE_WRITE_FAST_PATH:
		return "remote_write_fast_path";
	case VRDMA_DATA_PROF_REMOTE_READ_FAST_PATH:
		return "remote_read_fast_path";
	case VRDMA_DATA_PROF_USED_PUBLISH:
		return "used_publish";
	case VRDMA_DATA_PROF_REMOTE_TARGET_LOOKUP:
		return "remote_target_lookup";
	case VRDMA_DATA_PROF_REMOTE_PAYLOAD_PREPARE:
		return "remote_payload_prepare";
	case VRDMA_DATA_PROF_DATA_PROCESS:
		return "data_process";
	case VRDMA_DATA_PROF_REMOTE_READ_SERVER_TOTAL:
		return "remote_read_server_total";
	case VRDMA_DATA_PROF_REMOTE_READ_BUILD_IOV:
		return "remote_read_build_iov";
	case VRDMA_DATA_PROF_REMOTE_READ_SEND_RESP:
		return "remote_read_send_resp";
	case VRDMA_DATA_PROF_REMOTE_READ_COPY_FALLBACK:
		return "remote_read_copy_fallback";
	case VRDMA_DATA_PROF_REMOTE_RESP_LOOKUP:
		return "remote_resp_lookup";
	case VRDMA_DATA_PROF_REMOTE_RESP_COMPLETE:
		return "remote_resp_complete";
	case VRDMA_DATA_PROF_REMOTE_RESP_TAKE:
		return "remote_resp_take";
	case VRDMA_DATA_PROF_REMOTE_RESP_FREE:
		return "remote_resp_free";
	case VRDMA_DATA_PROF_PENDING_COMPLETE:
		return "pending_complete";
	case VRDMA_DATA_PROF_PENDING_READ_NO_COPY:
		return "pending_read_no_copy";
	case VRDMA_DATA_PROF_PENDING_READ_COPY_FAST:
		return "pending_read_copy_fast";
	case VRDMA_DATA_PROF_PENDING_READ_COPY_SGL:
		return "pending_read_copy_sgl";
	case VRDMA_DATA_PROF_PENDING_CQ_LOOKUP:
		return "pending_cq_lookup";
	case VRDMA_DATA_PROF_PENDING_CQ_BUILD:
		return "pending_cq_build";
	case VRDMA_DATA_PROF_PENDING_CQ_PUSH:
		return "pending_cq_push";
	case VRDMA_DATA_PROF_WRITE_ACK_FAST_CQ:
		return "write_ack_fast_cq";
	case VRDMA_DATA_PROF_WRITE_ACK_FAST_COMPLETE:
		return "write_ack_fast_complete";
	case VRDMA_DATA_PROF_WRITE_ACK_BATCH_COMPLETE:
		return "write_ack_batch_complete";
	case VRDMA_DATA_PROF_WRITE_ACK_BATCH_FALLBACK:
		return "write_ack_batch_fallback";
	default:
		return "unknown";
	}
}

static void
vrdma_profile_add(enum vrdma_data_profile_slot slot, uint64_t start,
		  uint64_t bytes)
{
	struct vrdma_data_profile_stat *s;
	uint64_t interval;
	uint64_t avg_cycles;
	uint64_t avg_bytes;
	uint64_t avg_ns;
	uint64_t hz;

	if (!start || slot >= VRDMA_DATA_PROF_MAX)
		return;

	s = &data_profile_stats[slot];
	s->count++;
	s->cycles += rte_get_timer_cycles() - start;
	s->bytes += bytes;

	interval = vrdma_profile_interval();
	if ((s->count % interval) != 0)
		return;

	avg_cycles = s->cycles / s->count;
	avg_bytes = s->bytes / s->count;
	hz = rte_get_timer_hz();
	avg_ns = hz ? (avg_cycles * 1000000000ULL) / hz : 0;

	RTE_LOG(WARNING, VRDMA_DATA,
		"profile data %-20s count=%llu avg_cycles=%llu avg_ns=%llu avg_bytes=%llu\n",
		vrdma_data_profile_name(slot),
		(unsigned long long)s->count,
		(unsigned long long)avg_cycles,
		(unsigned long long)avg_ns,
		(unsigned long long)avg_bytes);
}

static bool
vrdma_remote_resp_always(void)
{
	static int cached = -1;
	const char *env;

	if (cached != -1)
		return cached;

	env = getenv("VRDMA_REMOTE_RESP_MODE");
	cached = (env && (!strcmp(env, "always") || !strcmp(env, "per_wr"))) ?
		 1 : 0;
	return cached;
}

static bool
vrdma_remote_wr_requires_resp(uint32_t opcode)
{
	switch (opcode) {
	case VRDMA_WR_RDMA_READ:
	case VRDMA_WR_ATOMIC_CMP_AND_SWP:
	case VRDMA_WR_ATOMIC_FETCH_AND_ADD:
		return true;
	default:
		return false;
	}
}

static bool
vrdma_remote_wr_v2_requires_ack(uint32_t opcode)
{
	if (!vrdma_runtime_is_v2())
		return false;

	switch (opcode) {
	case VRDMA_WR_RDMA_WRITE:
	case VRDMA_WR_RDMA_WRITE_WITH_IMM:
		return true;
	default:
		return false;
	}
}

static bool
vrdma_remote_wr_needs_resp(uint32_t opcode)
{
	return vrdma_remote_resp_always() ||
	       vrdma_remote_wr_requires_resp(opcode) ||
	       vrdma_remote_wr_v2_requires_ack(opcode);
}

static uint32_t
vrdma_remote_wr_estimate_data_len(struct vrdma_sge *sgl, uint32_t num_sge,
				  uint32_t inline_len, uint32_t opcode)
{
	uint64_t total = 0;
	uint32_t i;

	switch (opcode) {
	case VRDMA_WR_SEND:
	case VRDMA_WR_SEND_WITH_IMM:
	case VRDMA_WR_SEND_WITH_INV:
	case VRDMA_WR_RDMA_WRITE:
	case VRDMA_WR_RDMA_WRITE_WITH_IMM:
		if (inline_len)
			return inline_len;
		for (i = 0; i < num_sge; i++)
			total += sgl[i].length;
		return total > UINT32_MAX ? UINT32_MAX : (uint32_t)total;
	default:
		return 0;
	}
}

static bool
vrdma_remote_wr_can_complete_local(uint32_t opcode)
{
	switch (opcode) {
	case VRDMA_WR_SEND:
	case VRDMA_WR_SEND_WITH_IMM:
	case VRDMA_WR_SEND_WITH_INV:
	case VRDMA_WR_RDMA_WRITE:
	case VRDMA_WR_RDMA_WRITE_WITH_IMM:
		return true;
	default:
		return false;
	}
}

static int
vrdma_ib_wr_to_vrdma_opcode(uint32_t ib_opcode, uint32_t *opcode)
{
	if (!opcode)
		return -1;

	switch (ib_opcode) {
	case 0: /* IBV_WR_RDMA_WRITE / IB_WR_RDMA_WRITE */
		*opcode = VRDMA_WR_RDMA_WRITE;
		return 0;
	case 1: /* IBV_WR_RDMA_WRITE_WITH_IMM / IB_WR_RDMA_WRITE_WITH_IMM */
		*opcode = VRDMA_WR_RDMA_WRITE_WITH_IMM;
		return 0;
	case 2: /* IBV_WR_SEND / IB_WR_SEND */
		*opcode = VRDMA_WR_SEND;
		return 0;
	case 3: /* IBV_WR_SEND_WITH_IMM / IB_WR_SEND_WITH_IMM */
		*opcode = VRDMA_WR_SEND_WITH_IMM;
		return 0;
	case 4: /* IBV_WR_RDMA_READ / IB_WR_RDMA_READ */
		*opcode = VRDMA_WR_RDMA_READ;
		return 0;
	case 5: /* IBV_WR_ATOMIC_CMP_AND_SWP / IB_WR_ATOMIC_CMP_AND_SWP */
		*opcode = VRDMA_WR_ATOMIC_CMP_AND_SWP;
		return 0;
	case 6: /* IBV_WR_ATOMIC_FETCH_AND_ADD / IB_WR_ATOMIC_FETCH_AND_ADD */
		*opcode = VRDMA_WR_ATOMIC_FETCH_AND_ADD;
		return 0;
	case 7: /* IBV_WR_LOCAL_INV / IB_WR_LOCAL_INV */
		*opcode = VRDMA_WR_LOCAL_INV;
		return 0;
	case 9: /* IBV_WR_SEND_WITH_INV / IB_WR_SEND_WITH_INV */
		*opcode = VRDMA_WR_SEND_WITH_INV;
		return 0;
	default:
		return -1;
	}
}

static void
vrdma_pending_pool_init(void)
{
	uint32_t i;

	if (pending_req_pool_ready)
		return;

	for (i = 0; i < VRDMA_FABRIC_MAX_PENDING; i++)
		pending_req_free_stack[i] = VRDMA_FABRIC_MAX_PENDING - 1U - i;
	pending_req_free_count = VRDMA_FABRIC_MAX_PENDING;
	pending_req_pool_ready = true;
}

static uint32_t
vrdma_pending_slot_from_req_id(uint64_t req_id)
{
	return (uint32_t)(req_id & VRDMA_PENDING_SLOT_MASK);
}

static bool
vrdma_tsc_before(uint64_t a, uint64_t b)
{
	return (int64_t)(a - b) < 0;
}

static void
vrdma_pending_resp_ready_enqueue(struct vrdma_pending_req *req)
{
	if (!req || req->resp_ready_queued)
		return;

	req->resp_ready_prev = pending_resp_ready_tail;
	req->resp_ready_next = NULL;
	if (pending_resp_ready_tail)
		pending_resp_ready_tail->resp_ready_next = req;
	else
		pending_resp_ready_head = req;
	pending_resp_ready_tail = req;
	req->resp_ready_queued = true;
}

static void
vrdma_pending_resp_ready_unlink(struct vrdma_pending_req *req)
{
	if (!req || !req->resp_ready_queued)
		return;

	if (req->resp_ready_prev)
		req->resp_ready_prev->resp_ready_next = req->resp_ready_next;
	else
		pending_resp_ready_head = req->resp_ready_next;
	if (req->resp_ready_next)
		req->resp_ready_next->resp_ready_prev = req->resp_ready_prev;
	else
		pending_resp_ready_tail = req->resp_ready_prev;

	req->resp_ready_next = NULL;
	req->resp_ready_prev = NULL;
	req->resp_ready_queued = false;
}

static void
vrdma_pending_clear_resp_ready(struct vrdma_pending_req *req)
{
	if (!req)
		return;

	vrdma_pending_resp_ready_unlink(req);
	if (!req->resp_ready)
		return;

	req->resp_ready = false;
	req->status = 0;
	req->resp_byte_len = 0;
	if (pending_resp_ready_count)
		pending_resp_ready_count--;
}

static void
vrdma_pending_mark_resp_ready(struct vrdma_pending_req *req, uint32_t status,
			      uint32_t byte_len)
{
	if (!req)
		return;

	if (!req->resp_ready)
		pending_resp_ready_count++;
	req->resp_ready = true;
	req->status = status;
	req->resp_byte_len = byte_len;
	vrdma_pending_resp_ready_enqueue(req);
	/*
	 * The remote response has arrived and READ data, if any, has already
	 * been copied into the guest SGE. This is no longer a fabric timeout;
	 * it is waiting for the guest to repost CQ descriptors.
	 */
	req->timeout_ms = 0;
	req->timeout_tsc = 0;
}

static uint64_t
vrdma_pending_timeout_check_interval_tsc(void)
{
	static uint64_t interval_tsc;
	uint64_t hz;

	if (interval_tsc)
		return interval_tsc;

	hz = rte_get_timer_hz();
	if (!hz)
		return 0;

	interval_tsc = hz * VRDMA_PENDING_TIMEOUT_CHECK_US / 1000000ULL;
	if (!interval_tsc)
		interval_tsc = 1;
	return interval_tsc;
}

static uint32_t
vrdma_v2_read_pending_timeout_ms(void)
{
	static uint32_t cached;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached)
		return cached;

	cached = VRDMA_V2_READ_PENDING_TIMEOUT_MS_DEFAULT;
	env = getenv("VRDMA_V2_READ_PENDING_TIMEOUT_MS");
	if (!env || env[0] == '\0')
		return cached;

	val = strtoul(env, &end, 0);
	if (end == env || val == 0 || val > 600000UL)
		return cached;

	cached = (uint32_t)val;
	return cached;
}

static uint32_t
vrdma_pending_timeout_ms_for_opcode(uint32_t opcode)
{
	if (vrdma_runtime_is_v2() && opcode == VRDMA_WR_RDMA_READ)
		return vrdma_v2_read_pending_timeout_ms();
	return VRDMA_PENDING_TIMEOUT_MS;
}

static void
vrdma_pending_track_add(struct vrdma_pending_req *req)
{
	if (pending_req_active_count < VRDMA_FABRIC_MAX_PENDING)
		pending_req_active_count++;

	if (!req || !req->timeout_tsc)
		return;

	if (!pending_next_timeout_tsc ||
	    vrdma_tsc_before(req->timeout_tsc, pending_next_timeout_tsc))
		pending_next_timeout_tsc = req->timeout_tsc;
}

static void
vrdma_pending_track_remove(struct vrdma_pending_req *req)
{
	vrdma_pending_clear_resp_ready(req);
	if (pending_req_active_count)
		pending_req_active_count--;

	if (!pending_req_active_count) {
		pending_next_timeout_tsc = 0;
		pending_next_scan_tsc = 0;
	}
}

static struct vrdma_pending_req *
vrdma_pending_alloc(void)
{
	uint16_t idx;

	vrdma_pending_pool_init();
	if (!pending_req_free_count)
		return NULL;

	idx = pending_req_free_stack[--pending_req_free_count];
	pending_req_in_use[idx] = true;
	memset(&pending_req_pool[idx], 0, sizeof(pending_req_pool[idx]));
	return &pending_req_pool[idx];
}

static void
vrdma_pending_free(struct vrdma_pending_req *req)
{
	ptrdiff_t idx;

	if (!req)
		return;

	idx = req - pending_req_pool;
	if (idx < 0 || idx >= VRDMA_FABRIC_MAX_PENDING)
		return;
	if (!pending_req_in_use[idx])
		return;

	pending_req_in_use[idx] = false;
	if (pending_req_free_count < VRDMA_FABRIC_MAX_PENDING)
		pending_req_free_stack[pending_req_free_count++] = (uint16_t)idx;
}

static bool
vrdma_user_cq_notify_always(void)
{
	static int cached = -1;
	const char *env;

	if (cached != -1)
		return cached;

	env = getenv("VRDMA_USER_CQ_NOTIFY_MODE");
	cached = (env && (!strcmp(env, "always") || !strcmp(env, "per_cqe"))) ?
		 1 : 0;
	return cached;
}

#define VRDMA_DATA_PATH_LOG(fmt, ...) \
	do { \
		if (vrdma_data_path_verbose()) \
			RTE_LOG(INFO, VRDMA_DATA, fmt, ##__VA_ARGS__); \
	} while (0)

static struct vrdma_mr *vrdma_find_mr_by_lkey(struct vrdma_dev *dev,
						 uint32_t lkey);
static void *vrdma_mr_contig_hva(struct vrdma_dev *dev, struct vrdma_mr *mr,
				 uint64_t addr, uint32_t max_len,
				 uint32_t *chunk_len);
static uint32_t vrdma_copy_buf_to_sgl(struct vrdma_dev *dev,
					 const struct vrdma_sge *sge,
					 uint32_t num_sge,
					 const void *src, uint32_t src_len);
static uint32_t vrdma_copy_buf_to_single_sge_fast(struct vrdma_dev *dev,
						  const struct vrdma_sge *sge,
						  const void *src,
						  uint32_t src_len);
static int vrdma_cq_push(struct vrdma_dev *dev, uint32_t cqn,
			    struct vrdma_cqe *cqe);
static int vrdma_cq_push_defer(struct vrdma_dev *dev, uint32_t cqn,
			       struct vrdma_cqe *cqe, bool *notify_required);
static void vrdma_publish_deferred_cq(struct vrdma_dev *dev, uint32_t cqn,
				      uint64_t published, bool notify_required);
static void vrdma_build_cqe(struct vrdma_cqe *cqe, uint64_t wr_id,
				   uint32_t opcode, uint32_t byte_len,
				   uint32_t qp_num, uint32_t src_qp,
				   uint32_t wc_flags, uint32_t imm_data,
				   uint32_t inv_rkey, uint32_t status);
static uint32_t vrdma_wr_to_wc(uint32_t opcode);
static void vrdma_v2_deferred_read_free(struct vrdma_v2_deferred_read *entry);

static void *
vrdma_mr_contig_hva(struct vrdma_dev *dev, struct vrdma_mr *mr,
		    uint64_t addr, uint32_t max_len, uint32_t *chunk_len)
{
	uint64_t offset;
	uint64_t page_idx;
	uint64_t page_off;
	uint64_t gpa;
	uint64_t len64;
	uint64_t mr_end;
	uint32_t len;
	void *hva;

	if (chunk_len)
		*chunk_len = 0;
	if (!dev || !mr || max_len == 0)
		return NULL;

	if (mr->is_dma) {
		uint32_t dma_chunk = 0;

		hva = vrdma_mr_dma_map_hva(dev, mr, addr, max_len,
					    &dma_chunk);
		if (!hva || dma_chunk == 0)
			return NULL;
		if (chunk_len)
			*chunk_len = dma_chunk;
		return hva;
	}

	mr_end = mr->iova + mr->length;
	if (mr_end < mr->iova)
		return NULL;
	if (!mr->pages || mr->npages == 0 || addr < mr->iova || addr >= mr_end)
		return NULL;
	if ((uint64_t)max_len > mr_end - addr)
		max_len = (uint32_t)(mr_end - addr);
	if (!max_len)
		return NULL;

	if (mr->flat_contig && mr->flat_hva) {
		offset = addr - mr->iova;

		if (offset >= mr->flat_len)
			return NULL;

		len = max_len;
		if ((uint64_t)len > mr->flat_len - offset)
			len = (uint32_t)(mr->flat_len - offset);
		if (chunk_len)
			*chunk_len = len;
		return (uint8_t *)mr->flat_hva + offset;
	}

	offset = addr - mr->iova;
	/* NOTE: iova is usually NOT page-aligned (malloc buffers), so both
	 * page_idx and page_off must be derived from the absolute address.
	 * Using bare offset>>12 keeps byte 4080 of a ...010-based buffer
	 * in page 0 instead of page 1 and corrupts +-16 bytes around it. */
	page_idx = (addr - (mr->iova & ~(uint64_t)(VRDMA_PAGE_SIZE - 1))) >>
		   VRDMA_PAGE_SHIFT;
	page_off = addr & (VRDMA_PAGE_SIZE - 1);
	if (page_idx >= mr->npages)
		return NULL;

	gpa = mr->pages[page_idx] + page_off;
	len = vrdma_page_limited_len(addr, max_len);
	while (len < max_len) {
		uint64_t next_idx = page_idx + ((page_off + len) >> VRDMA_PAGE_SHIFT);
		uint32_t add;

		if (next_idx >= mr->npages)
			break;
		if (mr->pages[next_idx] != mr->pages[next_idx - 1] + VRDMA_PAGE_SIZE)
			break;

		add = max_len - len;
		if (add > VRDMA_PAGE_SIZE)
			add = VRDMA_PAGE_SIZE;
		len += add;
	}

	len64 = len;
	hva = vrdma_gpa_to_hva(dev, gpa, &len64);
	if (!hva || len64 == 0)
		return NULL;
	if (len64 > len)
		len64 = len;
	if (chunk_len)
		*chunk_len = (uint32_t)len64;
	return hva;
}

static bool
vrdma_cq_should_notify(struct vrdma_cq *cq)
{
	if (!cq)
		return false;

	if (!cq->is_user)
		return true;

	/*
	 * User-space bandwidth tests poll CQ memory directly, so a host-side
	 * kick for every CQE mostly adds exit/interrupt overhead. Keep one-shot
	 * event semantics when the guest explicitly arms the CQ.
	 */
	if (cq->notify_armed) {
		cq->notify_armed = false;
		return true;
	}

	return vrdma_user_cq_notify_always();
}

static bool
vrdma_data_ensure_vq_ready(struct vrdma_dev *dev, uint16_t vq_id,
			   const char *kind, uint32_t obj_id)
{
	struct vrdma_vq *vq;
	static uint32_t log_count;
	bool was_ready;

	if (!dev || vq_id >= VRDMA_MAX_VQS)
		return false;

	vq = &dev->vqs[vq_id];
	was_ready = vq->enabled && vq->vring.desc &&
		    vq->vring.avail && vq->vring.used;
	if (was_ready)
		return true;

	if (vrdma_dev_sync_vring_base(dev, vq_id, true) != 0) {
		if (log_count < 64) {
			RTE_LOG(WARNING, VRDMA_DATA,
				"%s vq not ready: obj=%u vq=%u enabled=%u desc=%p avail=%p used=%p\n",
				kind ? kind : "data", obj_id, vq_id,
				vq->enabled ? 1 : 0, (void *)vq->vring.desc,
				(void *)vq->vring.avail, (void *)vq->vring.used);
			log_count++;
		}
		return false;
	}

	if (log_count < 64) {
		RTE_LOG(INFO, VRDMA_DATA,
			"%s vq lazy-ready: obj=%u vq=%u shared_avail=%u shared_used=%u local_avail=%u local_used=%u desc=%p\n",
			kind ? kind : "data", obj_id, vq_id,
			rte_le_to_cpu_16(vq->vring.avail->idx),
			rte_le_to_cpu_16(vq->vring.used->idx),
			vq->last_avail, vq->last_used,
			(void *)vq->vring.desc);
		log_count++;
	}

	return vq->enabled && vq->vring.desc && vq->vring.avail && vq->vring.used;
}

static __rte_always_inline bool
vrdma_data_vq_ready_fast(const struct vrdma_vq *vq)
{
	return vq && vq->enabled && vq->vring.desc && vq->vring.avail &&
	       vq->vring.used;
}

static __rte_always_inline bool
vrdma_data_vq_has_avail_fast(const struct vrdma_vq *vq)
{
	uint16_t avail_idx;

	if (!vq || !vq->vring.avail)
		return false;

	avail_idx = rte_le_to_cpu_16(vq->vring.avail->idx);
	return vq->last_avail != avail_idx;
}

static __rte_always_inline bool
vrdma_data_vq_poll_needed(struct vrdma_dev *dev, uint16_t vq_id)
{
	struct vrdma_vq *vq;

	if (!dev || vq_id >= VRDMA_MAX_VQS)
		return false;

	vq = &dev->vqs[vq_id];
	return !vrdma_data_vq_ready_fast(vq) ||
	       vrdma_data_vq_has_avail_fast(vq);
}

void
vrdma_data_set_rq_full_mode(enum vrdma_rq_full_mode mode)
{
	if (mode == VRDMA_RQ_FULL_BACKPRESSURE)
		rq_full_mode = mode;
	else
		rq_full_mode = VRDMA_RQ_FULL_DROP;
}

enum vrdma_rq_full_mode
vrdma_data_get_rq_full_mode(void)
{
	return rq_full_mode;
}

static struct vrdma_pending_req *
vrdma_pending_peek(uint64_t req_id)
{
	uint32_t idx = vrdma_pending_slot_from_req_id(req_id);
	struct vrdma_pending_req *req;

	if (!req_id)
		return NULL;

	req = pending_reqs[idx];
	if (!req || req->req_id != req_id)
		return NULL;

	return req;
}

int
vrdma_data_pending_opcode(uint64_t req_id, uint32_t *opcode)
{
	struct vrdma_pending_req *req;

	if (opcode)
		*opcode = UINT32_MAX;
	if (!req_id || !opcode)
		return -EINVAL;

	req = vrdma_pending_peek(req_id);
	if (!req)
		return -ENOENT;

	*opcode = req->opcode;
	return 0;
}

static struct vrdma_pending_req *
vrdma_pending_take(uint64_t req_id)
{
	uint32_t idx = vrdma_pending_slot_from_req_id(req_id);
	struct vrdma_pending_req *req;

	if (!req_id)
		return NULL;

	req = pending_reqs[idx];
	if (!req || req->req_id != req_id)
		return NULL;

	if (vrdma_data_path_verbose() &&
	    (req_id <= 8 || (req_id & 0xffU) == 0)) {
		RTE_LOG(INFO, VRDMA_DATA,
			"pending req remove: req_id=%llu slot=%u qpn=%u opcode=%u wr_id=0x%llx\n",
			(unsigned long long)req_id, idx, req->qpn,
			req->opcode, (unsigned long long)req->wr_id);
	}

	pending_reqs[idx] = NULL;
	vrdma_pending_track_remove(req);
	return req;
}

static int
vrdma_pending_requeue_resp_ready(struct vrdma_pending_req *req, uint64_t req_id,
				 uint32_t status, uint32_t byte_len)
{
	uint32_t idx = vrdma_pending_slot_from_req_id(req_id);
	ptrdiff_t pool_idx;

	if (!req || req->req_id != req_id)
		return -EINVAL;

	pool_idx = req - pending_req_pool;
	if (pool_idx < 0 || pool_idx >= VRDMA_FABRIC_MAX_PENDING ||
	    (uint32_t)pool_idx != idx)
		return -EINVAL;
	if (!pending_req_in_use[idx] || pending_reqs[idx])
		return -EBUSY;

	vrdma_pending_mark_resp_ready(req, status, byte_len);
	pending_reqs[idx] = req;
	vrdma_pending_track_add(req);
	return 0;
}

static void
vrdma_pending_remove(uint64_t req_id)
{
	struct vrdma_pending_req *req = vrdma_pending_take(req_id);

	if (req)
		vrdma_pending_free(req);
}

static uint64_t
vrdma_pending_add(struct vrdma_pending_req *req)
{
	ptrdiff_t idx;

	if (!req)
		return 0;

	idx = req - pending_req_pool;
	if (idx < 0 || idx >= VRDMA_FABRIC_MAX_PENDING)
		return 0;
	if (!pending_req_in_use[idx] || pending_reqs[idx])
		return 0;

	req->req_id = (pending_next_id++ << VRDMA_PENDING_SLOT_BITS) |
		      (uint64_t)idx;
	pending_reqs[idx] = req;
	vrdma_pending_track_add(req);
	if (vrdma_data_path_verbose() &&
	    (req->req_id <= 8 || (req->req_id & 0xffU) == 0)) {
		RTE_LOG(INFO, VRDMA_DATA,
			"pending req add: req_id=%llu slot=%u qpn=%u inst=%llu dst_backend=%d opcode=%u wr_id=0x%llx send_cqe=%u byte_len=%u\n",
			(unsigned long long)req->req_id, (uint32_t)idx, req->qpn,
			(unsigned long long)req->qp_instance_id,
			req->dst_backend, req->opcode,
			(unsigned long long)req->wr_id,
			req->send_cqe ? 1U : 0U, req->byte_len);
	}
	return req->req_id;
}

static int
vrdma_sgl_build_iov(struct vrdma_dev *dev, const struct vrdma_sge *sge,
		    uint32_t num_sge, struct iovec *iov, int max_iov,
		    uint32_t total_len)
{
	uint32_t i;
	uint32_t copied = 0;
	uint64_t prof_start;
	int iovcnt = 0;
	int ret = -1;

	prof_start = vrdma_profile_tsc();
	if (!dev || !iov || max_iov <= 0)
		goto out;

	for (i = 0; i < num_sge && copied < total_len; i++) {
		struct vrdma_mr *mr = vrdma_find_mr_by_lkey(dev, sge[i].lkey);
		uint32_t off = 0;

		if (!mr)
			goto out;

		while (off < sge[i].length && copied < total_len) {
			uint32_t len = sge[i].length - off;
			uint32_t chunk_len = 0;
			void *src;

			if (len > total_len - copied)
				len = total_len - copied;
			src = vrdma_mr_contig_hva(dev, mr, sge[i].addr + off,
						   len, &chunk_len);
			if (!src || !chunk_len)
				goto out;

			if (iovcnt > 0 &&
			    (uint8_t *)iov[iovcnt - 1].iov_base +
			    iov[iovcnt - 1].iov_len == src) {
				iov[iovcnt - 1].iov_len += chunk_len;
			} else {
				if (iovcnt >= max_iov)
					goto out;
				iov[iovcnt].iov_base = src;
				iov[iovcnt].iov_len = chunk_len;
				iovcnt++;
			}
			copied += chunk_len;
			off += chunk_len;
		}
	}

	if (copied == total_len)
		ret = iovcnt;
out:
	vrdma_profile_add(VRDMA_DATA_PROF_SGL_BUILD_IOV, prof_start, copied);
	return ret;
}

static uint64_t
vrdma_pending_timeout_deadline_tsc(uint32_t timeout_ms)
{
	uint64_t hz;

	if (!timeout_ms)
		return 0;

	hz = rte_get_timer_hz();
	if (!hz)
		return 0;

	return rte_get_timer_cycles() + hz * timeout_ms / 1000;
}

int
vrdma_data_retry_remote_read(uint64_t req_id, const char *reason)
{
	struct vrdma_pending_req *req;
	int ret;

	if (!vrdma_runtime_is_v2() || !req_id)
		return -EINVAL;

	req = vrdma_pending_peek(req_id);
	if (!req || req->opcode != VRDMA_WR_RDMA_READ || !req->retry_valid)
		return -ENOENT;
	if (req->resp_ready)
		return 0;
	if (req->retry_count >= VRDMA_V2_READ_RETRY_MAX)
		return -EAGAIN;

	ret = vrdma_fabric_send_wr_routed(req->dst_backend, &req->retry_wr, NULL, 0,
					  req_id, req->fabric_route);
	if (ret != 0) {
		if (vrdma_log_first_then_pow2(&v2_read_retry_fail_warn_count)) {
			RTE_LOG(WARNING, VRDMA_DATA,
				"V2 READ retry tx failed: count=%llu req_id=%llu backend=%d qpn=%u wr_id=0x%llx len=%u retry=%u reason=%s ret=%d\n",
				(unsigned long long)v2_read_retry_fail_warn_count,
				(unsigned long long)req_id, req->dst_backend, req->qpn,
				(unsigned long long)req->wr_id, req->byte_len,
				req->retry_count, reason ? reason : "unknown", ret);
		}
		return ret;
	}

	req->retry_count++;
	req->timeout_tsc = vrdma_pending_timeout_deadline_tsc(req->timeout_ms);
	if (!pending_next_timeout_tsc ||
	    (req->timeout_tsc && vrdma_tsc_before(req->timeout_tsc,
						  pending_next_timeout_tsc)))
		pending_next_timeout_tsc = req->timeout_tsc;
	pending_next_scan_tsc = 0;

	if (vrdma_log_first_then_pow2(&v2_read_retry_warn_count)) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"V2 READ retry: count=%llu req_id=%llu backend=%d qpn=%u wr_id=0x%llx len=%u retry=%u/%u reason=%s\n",
			(unsigned long long)v2_read_retry_warn_count,
			(unsigned long long)req_id, req->dst_backend, req->qpn,
			(unsigned long long)req->wr_id, req->byte_len,
			req->retry_count, VRDMA_V2_READ_RETRY_MAX,
			reason ? reason : "unknown");
	}

	return 0;
}

static bool
vrdma_remote_cq_batch_matches(struct vrdma_dev *dev, uint32_t cqn)
{
	return remote_cq_batch.published &&
	       remote_cq_batch.dev == dev &&
	       remote_cq_batch.cqn == cqn;
}

static uint16_t
vrdma_cq_avail_count(struct vrdma_dev *dev, uint32_t cqn)
{
	struct vrdma_cq *cq;
	struct vrdma_vq *vq;
	uint16_t avail_idx;

	if (!dev || cqn >= VRDMA_MAX_CQ)
		return 0;

	cq = dev->cqs[cqn];
	if (!cq || cq->vq_id >= VRDMA_MAX_VQS)
		return 0;

	vq = &dev->vqs[cq->vq_id];
	if (!vq->enabled || !vq->vring.desc || !vq->vring.avail ||
	    !vq->vring.used)
		return 0;

	avail_idx = rte_le_to_cpu_16(vq->vring.avail->idx);
	return (uint16_t)(avail_idx - vq->last_avail);
}

void
vrdma_data_flush_remote_cq_batch(void)
{
	if (!remote_cq_batch.published)
		return;

	vrdma_publish_deferred_cq(remote_cq_batch.dev, remote_cq_batch.cqn,
				  remote_cq_batch.published,
				  remote_cq_batch.notify_required);
	memset(&remote_cq_batch, 0, sizeof(remote_cq_batch));
}

static int
vrdma_remote_cq_push(struct vrdma_dev *dev, uint32_t cqn,
		     struct vrdma_cqe *cqe)
{
	uint32_t batch_max = vrdma_remote_cq_batch_max();
	bool notify = false;
	int ret;

	if (!batch_max)
		return vrdma_cq_push(dev, cqn, cqe);

	if (remote_cq_batch.published &&
	    (remote_cq_batch.dev != dev || remote_cq_batch.cqn != cqn))
		vrdma_data_flush_remote_cq_batch();

	if (vrdma_runtime_is_v2() &&
	    vrdma_remote_cq_batch_matches(dev, cqn) &&
	    vrdma_cq_avail_count(dev, cqn) <= batch_max)
		vrdma_data_flush_remote_cq_batch();

	ret = vrdma_cq_push_defer(dev, cqn, cqe, &notify);
	if (ret != 0 && vrdma_runtime_is_v2() &&
	    vrdma_remote_cq_batch_matches(dev, cqn)) {
		vrdma_data_flush_remote_cq_batch();
		ret = vrdma_cq_push_defer(dev, cqn, cqe, &notify);
	}
	if (ret != 0)
		return ret;

	remote_cq_batch.dev = dev;
	remote_cq_batch.cqn = cqn;
	remote_cq_batch.published++;
	remote_cq_batch.notify_required =
		remote_cq_batch.notify_required || notify;

	if (remote_cq_batch.published >= batch_max)
		vrdma_data_flush_remote_cq_batch();

	return 0;
}

static int
vrdma_pending_complete(struct vrdma_pending_req *req, uint64_t req_id,
		       uint32_t status, const void *data, uint32_t data_len,
		       uint32_t *completed_status,
		       uint32_t *completed_byte_len)
{
	struct vrdma_cqe cqe;
	struct vrdma_qp *qp = NULL;
	uint32_t byte_len = 0;
	uint64_t prof_start;
	uint64_t step_start;
	int cq_rc;

	prof_start = vrdma_profile_tsc();
	if (!req)
		return 0;

	if (status == 0) {
		switch (req->opcode) {
		case VRDMA_WR_RDMA_READ:
			if (data_len < req->byte_len) {
				status = 1;
			} else if (!data) {
				byte_len = req->byte_len;
				vrdma_profile_add(VRDMA_DATA_PROF_PENDING_READ_NO_COPY,
						  prof_start, byte_len);
			} else {
				if (req->num_sge == 1) {
					step_start = vrdma_profile_tsc();
					byte_len = vrdma_copy_buf_to_single_sge_fast(
						req->dev, &req->sge[0],
						data, req->byte_len);
					vrdma_profile_add(VRDMA_DATA_PROF_PENDING_READ_COPY_FAST,
							  step_start, byte_len);
				}
				if (byte_len < req->byte_len) {
					step_start = vrdma_profile_tsc();
					byte_len = vrdma_copy_buf_to_sgl(
						req->dev, req->sge,
						req->num_sge, data,
						req->byte_len);
					vrdma_profile_add(VRDMA_DATA_PROF_PENDING_READ_COPY_SGL,
							  step_start, byte_len);
				}
				if (byte_len < req->byte_len)
					status = 1;
			}
			if (status != 0 &&
			    vrdma_log_first_then_pow2(
				    &pending_read_mismatch_warn_count)) {
				RTE_LOG(WARNING, VRDMA_DATA,
					"V2 READ completion mismatch: count=%llu req_id=%llu qpn=%u cqn=%u wr_id=0x%llx expected=%u data_len=%u copied=%u num_sge=%u\n",
					(unsigned long long)pending_read_mismatch_warn_count,
					(unsigned long long)req_id, req->qpn,
					req->send_cqn,
					(unsigned long long)req->wr_id,
					req->byte_len, data_len, byte_len,
					req->num_sge);
			}
			break;
		case VRDMA_WR_ATOMIC_CMP_AND_SWP:
		case VRDMA_WR_ATOMIC_FETCH_AND_ADD:
			if (data_len < sizeof(uint64_t) || req->num_sge == 0) {
				status = 1;
				break;
			}
			{
				struct vrdma_sge *sge = &req->sge[0];
				struct vrdma_mr *lmr = vrdma_find_mr_by_lkey(req->dev,
									    sge->lkey);
				uint64_t *dst = vrdma_mr_to_hva(req->dev, lmr,
							       sge->addr,
							       sizeof(uint64_t));
				if (!dst) {
					status = 1;
					break;
				}
				memcpy(dst, data, sizeof(uint64_t));
				byte_len = sizeof(uint64_t);
			}
			break;
		default:
			byte_len = req->byte_len;
			break;
		}
	}

	if (completed_status)
		*completed_status = status;
	if (completed_byte_len)
		*completed_byte_len = byte_len;

	if (req->send_cqe) {
		step_start = vrdma_profile_tsc();
		if (req->dev && req->qpn < VRDMA_MAX_QP)
			qp = req->dev->qps[req->qpn];
		vrdma_profile_add(VRDMA_DATA_PROF_PENDING_CQ_LOOKUP,
				  step_start, req->send_cqn);

		if (!qp || qp->instance_id != req->qp_instance_id ||
		    qp->send_cqn != req->send_cqn) {
			RTE_LOG(WARNING, VRDMA_DATA,
				"WR completion stale dropped: req_id=%llu qpn=%u req_inst=%llu cur_inst=%llu req_cqn=%u cur_cqn=%u status=%u opcode=%u\n",
				(unsigned long long)req_id, req->qpn,
				(unsigned long long)req->qp_instance_id,
				(unsigned long long)(qp ? qp->instance_id : 0),
				req->send_cqn,
				qp ? qp->send_cqn : UINT32_MAX,
				status, req->opcode);
		} else {
			step_start = vrdma_profile_tsc();
			vrdma_build_cqe(&cqe, req->wr_id, vrdma_wr_to_wc(req->opcode),
					byte_len, qp->qpn, 0, req->wc_flags,
					req->imm_data, 0, status);
			vrdma_profile_add(VRDMA_DATA_PROF_PENDING_CQ_BUILD,
					  step_start, byte_len);
			step_start = vrdma_profile_tsc();
			if (req->opcode == VRDMA_WR_RDMA_READ)
				cq_rc = vrdma_remote_cq_push(req->dev,
							     qp->send_cqn,
							     &cqe);
			else
				cq_rc = vrdma_cq_push(req->dev, qp->send_cqn,
						      &cqe);
			vrdma_profile_add(VRDMA_DATA_PROF_PENDING_CQ_PUSH,
					  step_start, byte_len);
			if (cq_rc != 0) {
				RTE_LOG(WARNING, VRDMA_DATA,
					"WR completion CQ push failed: req_id=%llu qpn=%u inst=%llu cqn=%u wr_id=0x%llx opcode=%u status=%u byte_len=%u wc_flags=0x%x\n",
					(unsigned long long)req_id, qp->qpn,
					(unsigned long long)req->qp_instance_id,
					qp->send_cqn,
					(unsigned long long)req->wr_id,
					req->opcode, status, byte_len,
					req->wc_flags);
				return cq_rc;
			}
		}
	}

	vrdma_profile_add(VRDMA_DATA_PROF_PENDING_COMPLETE, prof_start,
			  byte_len);
	return 0;
}

static int
vrdma_pending_retry_completions(struct vrdma_dev *dev)
{
	struct vrdma_pending_req *req;
	uint32_t budget;
	int completed = 0;

	if (!vrdma_runtime_is_v2() || !pending_resp_ready_count || !dev)
		return 0;

	req = pending_resp_ready_head;
	budget = pending_resp_ready_count;
	while (req && budget--) {
		struct vrdma_pending_req *next = req->resp_ready_next;
		uint32_t idx;
		int ret;

		if (!req->resp_ready || req->dev != dev) {
			req = next;
			continue;
		}
		idx = vrdma_pending_slot_from_req_id(req->req_id);
		if (!req->req_id || pending_reqs[idx] != req) {
			vrdma_pending_clear_resp_ready(req);
			req = next;
			continue;
		}
		if (req->send_cqe && vrdma_cq_avail_count(dev, req->send_cqn) == 0) {
			req = next;
			continue;
		}

		ret = vrdma_pending_complete(req, req->req_id, req->status, NULL,
					     req->resp_byte_len, NULL, NULL);
		if (ret != 0) {
			req = next;
			continue;
		}

		pending_reqs[idx] = NULL;
		vrdma_pending_track_remove(req);
		vrdma_pending_free(req);
		completed++;
		req = next;
	}

	return completed;
}

int
vrdma_data_handle_write_ack_batch(const uint64_t *req_ids, uint16_t count)
{
	struct vrdma_pending_req *reqs[VRDMA_REMOTE_CQ_BATCH_MAX];
	struct vrdma_dev *dev = NULL;
	struct vrdma_qp *qp = NULL;
	uint32_t cqn = UINT32_MAX;
	uint64_t prof_start;
	uint64_t step_start;
	uint16_t old_last_avail = 0;
	uint16_t old_last_used = 0;
	uint16_t i;
	bool notify = false;

	if (!req_ids || count == 0 || count > VRDMA_REMOTE_CQ_BATCH_MAX)
		return -EINVAL;
	if (!vrdma_runtime_is_v2() ||
	    !vrdma_v2_write_ack_batch_complete_enabled())
		return -EOPNOTSUPP;

	memset(reqs, 0, sizeof(reqs));
	prof_start = vrdma_profile_tsc();

	for (i = 0; i < count; i++) {
		struct vrdma_pending_req *req;

		req = vrdma_pending_peek(req_ids[i]);
		if (!req ||
		    (req->opcode != VRDMA_WR_RDMA_WRITE &&
		     req->opcode != VRDMA_WR_RDMA_WRITE_WITH_IMM) ||
		    !req->send_cqe || !req->dev || req->qpn >= VRDMA_MAX_QP) {
			vrdma_profile_add(VRDMA_DATA_PROF_WRITE_ACK_BATCH_FALLBACK,
					  prof_start, i);
			return -EOPNOTSUPP;
		}

		qp = req->dev->qps[req->qpn];
		if (!qp || qp->instance_id != req->qp_instance_id ||
		    qp->send_cqn != req->send_cqn) {
			vrdma_profile_add(VRDMA_DATA_PROF_WRITE_ACK_BATCH_FALLBACK,
					  prof_start, i);
			return -EOPNOTSUPP;
		}

		if (i == 0) {
			dev = req->dev;
			cqn = req->send_cqn;
		} else if (dev != req->dev || cqn != req->send_cqn) {
			vrdma_profile_add(VRDMA_DATA_PROF_WRITE_ACK_BATCH_FALLBACK,
					  prof_start, i);
			return -EOPNOTSUPP;
		}

		reqs[i] = req;
	}

	if (!dev || cqn >= VRDMA_MAX_CQ ||
	    vrdma_cq_avail_count(dev, cqn) < count) {
		vrdma_profile_add(VRDMA_DATA_PROF_WRITE_ACK_BATCH_FALLBACK,
				  prof_start, count);
		return -EAGAIN;
	}

	if (dev->cqs[cqn] && dev->cqs[cqn]->vq_id < VRDMA_MAX_VQS) {
		struct vrdma_vq *vq = &dev->vqs[dev->cqs[cqn]->vq_id];

		old_last_avail = vq->last_avail;
		old_last_used = vq->last_used;
	}

	step_start = vrdma_profile_tsc();
	for (i = 0; i < count; i++) {
		struct vrdma_pending_req *req = reqs[i];
		struct vrdma_cqe cqe;
		bool one_notify = false;
		int ret;

		qp = req->dev->qps[req->qpn];
		vrdma_build_cqe(&cqe, req->wr_id, VRDMA_WC_RDMA_WRITE,
				req->byte_len, qp->qpn, 0, req->wc_flags,
				req->imm_data, 0, 0);
		ret = vrdma_cq_push_defer(dev, cqn, &cqe, &one_notify);
		if (ret != 0) {
			if (dev->cqs[cqn] && dev->cqs[cqn]->vq_id < VRDMA_MAX_VQS) {
				struct vrdma_vq *vq =
					&dev->vqs[dev->cqs[cqn]->vq_id];

				vq->last_avail = old_last_avail;
				vq->last_used = old_last_used;
			}
			vrdma_profile_add(VRDMA_DATA_PROF_WRITE_ACK_BATCH_FALLBACK,
					  prof_start, i);
			return ret;
		}
		notify = notify || one_notify;
	}

	vrdma_publish_deferred_cq(dev, cqn, count, notify);
	vrdma_profile_add(VRDMA_DATA_PROF_WRITE_ACK_FAST_CQ, step_start,
			  count);

	for (i = 0; i < count; i++) {
		struct vrdma_pending_req *req;

		req = vrdma_pending_take(req_ids[i]);
		if (req)
			vrdma_pending_free(req);
	}

	vrdma_profile_add(VRDMA_DATA_PROF_WRITE_ACK_BATCH_COMPLETE,
			  prof_start, count);
	return 0;
}

static bool
vrdma_v2_read_should_backpressure(struct vrdma_dev *dev, struct vrdma_qp *qp)
{
	uint16_t cq_avail = 0;

	if (!vrdma_runtime_is_v2() || !dev || !qp)
		return false;

	if (pending_req_active_count >= VRDMA_V2_READ_PENDING_HIGH_WM)
		goto backpressure;
	if (pending_resp_ready_count >= VRDMA_REMOTE_CQ_BATCH_DEFAULT)
		goto backpressure;

	cq_avail = vrdma_cq_avail_count(dev, qp->send_cqn);
	if (cq_avail == 0 && pending_req_active_count)
		goto backpressure;

	return false;

backpressure:
	if (vrdma_log_first_then_pow2(&pending_read_backpressure_warn_count)) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"V2 READ backpressure: count=%llu qpn=%u cqn=%u pending=%u resp_ready=%u cq_avail=%u\n",
			(unsigned long long)pending_read_backpressure_warn_count,
			qp->qpn, qp->send_cqn, pending_req_active_count,
			pending_resp_ready_count, cq_avail);
	}
	return true;
}

static uint32_t
vrdma_v2_deferred_read_abort(struct vrdma_dev *dev, uint32_t qpn,
			     uint64_t qp_instance_id)
{
	struct vrdma_v2_deferred_read *prev = NULL;
	struct vrdma_v2_deferred_read *cur = deferred_read_head;
	uint32_t removed = 0;

	while (cur) {
		struct vrdma_v2_deferred_read *next = cur->next;
		bool match = true;

		if (dev && cur->dev != dev)
			match = false;
		if (qpn != UINT32_MAX && cur->qpn != qpn)
			match = false;
		if (qp_instance_id && cur->qp_instance_id != qp_instance_id)
			match = false;

		if (!match) {
			prev = cur;
			cur = next;
			continue;
		}

		if (prev)
			prev->next = next;
		else
			deferred_read_head = next;
		if (deferred_read_tail == cur)
			deferred_read_tail = prev;
		if (deferred_read_count)
			deferred_read_count--;
		vrdma_v2_deferred_read_free(cur);
		removed++;
		cur = next;
	}

	if (removed) {
		RTE_LOG(INFO, VRDMA_DATA,
			"V2 READ deferred abort: qpn=%u inst=%llu removed=%u queued=%u\n",
			qpn, (unsigned long long)qp_instance_id, removed,
			deferred_read_count);
	}

	return removed;
}

static uint32_t
vrdma_v2_deferred_read_abort_backend(int backend_id)
{
	struct vrdma_v2_deferred_read *prev = NULL;
	struct vrdma_v2_deferred_read *cur = deferred_read_head;
	uint32_t removed = 0;

	while (cur) {
		struct vrdma_v2_deferred_read *next = cur->next;

		if (cur->dst_backend != backend_id) {
			prev = cur;
			cur = next;
			continue;
		}

		if (prev)
			prev->next = next;
		else
			deferred_read_head = next;
		if (deferred_read_tail == cur)
			deferred_read_tail = prev;
		if (deferred_read_count)
			deferred_read_count--;
		vrdma_v2_deferred_read_free(cur);
		removed++;
		cur = next;
	}

	if (removed) {
		RTE_LOG(INFO, VRDMA_DATA,
			"V2 READ deferred backend abort: backend=%d removed=%u queued=%u\n",
			backend_id, removed, deferred_read_count);
	}

	return removed;
}

uint32_t
vrdma_data_abort_qp_reqs(struct vrdma_dev *dev, uint32_t qpn,
			 uint64_t qp_instance_id)
{
	uint32_t i;
	uint32_t removed = 0;
	uint32_t deferred_removed;

	if (!dev || qpn >= VRDMA_MAX_QP)
		return 0;

	for (i = 0; i < VRDMA_FABRIC_MAX_PENDING; i++) {
		struct vrdma_pending_req *req = pending_reqs[i];

		if (!req)
			continue;
		if (req->dev != dev || req->qpn != qpn)
			continue;
		if (qp_instance_id && req->qp_instance_id != qp_instance_id)
			continue;

		pending_reqs[i] = NULL;
		vrdma_pending_track_remove(req);
		vrdma_pending_free(req);
		removed++;
	}

	deferred_removed = vrdma_v2_deferred_read_abort(dev, qpn, qp_instance_id);

	if (removed) {
		RTE_LOG(INFO, VRDMA_DATA,
			"pending req abort: qpn=%u inst=%llu removed=%u\n",
			qpn, (unsigned long long)qp_instance_id, removed);
	}

	return removed + deferred_removed;
}

void
vrdma_data_abort_all_reqs(uint32_t status)
{
	uint32_t i;
	uint32_t removed = 0;

	for (i = 0; i < VRDMA_FABRIC_MAX_PENDING; i++) {
		struct vrdma_pending_req *req = pending_reqs[i];

		if (!req)
			continue;

		pending_reqs[i] = NULL;
		vrdma_pending_track_remove(req);
		(void)vrdma_pending_complete(req, req->req_id, status, NULL, 0,
					     NULL, NULL);
		vrdma_pending_free(req);
		removed++;
	}

	if (removed) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"pending req abort all: status=%u removed=%u\n",
			status, removed);
	}
	(void)vrdma_v2_deferred_read_abort(NULL, UINT32_MAX, 0);
}

void
vrdma_data_abort_backend_reqs(int backend_id, uint32_t status)
{
	uint32_t i;
	uint32_t removed = 0;

	for (i = 0; i < VRDMA_FABRIC_MAX_PENDING; i++) {
		struct vrdma_pending_req *req = pending_reqs[i];

		if (!req || req->dst_backend != backend_id)
			continue;

		pending_reqs[i] = NULL;
		vrdma_pending_track_remove(req);
		(void)vrdma_pending_complete(req, req->req_id, status, NULL, 0,
					     NULL, NULL);
		vrdma_pending_free(req);
		removed++;
	}

	if (removed) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"pending req abort: backend=%d status=%u removed=%u\n",
			backend_id, status, removed);
	}
	(void)vrdma_v2_deferred_read_abort_backend(backend_id);
}

void
vrdma_data_check_req_timeout(void)
{
	uint64_t now_tsc = rte_get_timer_cycles();
	uint64_t next_timeout_tsc = 0;
	uint64_t check_interval_tsc;
	bool saw_pending = false;
	uint32_t i;

	if (!now_tsc || !pending_req_active_count)
		return;

	if (pending_next_scan_tsc && vrdma_tsc_before(now_tsc,
						      pending_next_scan_tsc))
		return;

	if (pending_next_timeout_tsc &&
	    vrdma_tsc_before(now_tsc, pending_next_timeout_tsc)) {
		check_interval_tsc = vrdma_pending_timeout_check_interval_tsc();
		if (check_interval_tsc) {
			uint64_t next_scan_tsc = now_tsc + check_interval_tsc;

			pending_next_scan_tsc =
				vrdma_tsc_before(next_scan_tsc,
						 pending_next_timeout_tsc) ?
				next_scan_tsc : pending_next_timeout_tsc;
		} else {
			pending_next_scan_tsc = pending_next_timeout_tsc;
		}
		return;
	}

	for (i = 0; i < VRDMA_FABRIC_MAX_PENDING; i++) {
		struct vrdma_pending_req *req = pending_reqs[i];

		if (!req)
			continue;

		saw_pending = true;
		if (req->timeout_ms == 0 || req->timeout_tsc == 0)
			continue;

		if (vrdma_tsc_before(now_tsc, req->timeout_tsc)) {
			if (!next_timeout_tsc ||
			    vrdma_tsc_before(req->timeout_tsc,
					     next_timeout_tsc))
				next_timeout_tsc = req->timeout_tsc;
			continue;
		}

		if (req->opcode == VRDMA_WR_RDMA_READ &&
		    vrdma_data_retry_remote_read(req->req_id,
						 "pending-timeout") == 0) {
			if (!next_timeout_tsc ||
			    vrdma_tsc_before(req->timeout_tsc,
					     next_timeout_tsc))
				next_timeout_tsc = req->timeout_tsc;
			continue;
		}

		RTE_LOG(WARNING, VRDMA_DATA,
			"pending req timeout: req_id=%llu backend=%d qpn=%u opcode=%u timeout_ms=%u wr_id=0x%llx byte_len=%u send_cqe=%u active=%u retry=%u\n",
			(unsigned long long)req->req_id, req->dst_backend,
			req->qpn, req->opcode, req->timeout_ms,
			(unsigned long long)req->wr_id, req->byte_len,
			req->send_cqe ? 1 : 0, pending_req_active_count,
			req->retry_count);
		pending_reqs[i] = NULL;
		vrdma_pending_track_remove(req);
		(void)vrdma_pending_complete(req, req->req_id, 1, NULL, 0,
					     NULL, NULL);
		vrdma_pending_free(req);
	}

	pending_next_timeout_tsc = next_timeout_tsc;
	if (!saw_pending || !pending_req_active_count || !pending_next_timeout_tsc) {
		pending_next_scan_tsc = 0;
		return;
	}

	check_interval_tsc = vrdma_pending_timeout_check_interval_tsc();
	if (check_interval_tsc) {
		uint64_t next_scan_tsc = now_tsc + check_interval_tsc;

		pending_next_scan_tsc =
			vrdma_tsc_before(next_scan_tsc,
					 pending_next_timeout_tsc) ?
			next_scan_tsc : pending_next_timeout_tsc;
	} else {
		pending_next_scan_tsc = pending_next_timeout_tsc;
	}
}

static void
vrdma_format_bytes16(const void *buf, uint32_t len, char *out, size_t out_len)
{
	const uint8_t *bytes = buf;
	size_t off = 0;
	uint32_t i;
	uint32_t dump_len = len < 16 ? len : 16;

	if (!out_len)
		return;
	if (!buf || len == 0) {
		snprintf(out, out_len, "empty");
		return;
	}

	for (i = 0; i < dump_len && off + 3 < out_len; i++) {
		off += snprintf(out + off, out_len - off, "%02x%s",
				bytes[i], i + 1 == dump_len ? "" : " ");
	}
	if (len > dump_len && off + 4 < out_len)
		snprintf(out + off, out_len - off, " ...");
}

static bool
vrdma_bytes_all_zero(const void *buf, uint32_t len, uint32_t sample_len)
{
	const uint8_t *bytes = buf;
	uint32_t i;

	if (!buf || len == 0)
		return true;
	if (sample_len > len)
		sample_len = len;
	for (i = 0; i < sample_len; i++) {
		if (bytes[i] != 0)
			return false;
	}
	return true;
}

static int
vrdma_wqe_snapshot_if_stable(const void *buf, uint32_t len,
			     uint8_t *snapshot, size_t snapshot_len)
{
	uint64_t prof_start;
	int rc = VRDMA_WQE_PARSE_OK;

	prof_start = vrdma_profile_tsc();

	if (!buf || !snapshot || len == 0 || len > snapshot_len)
		rc = VRDMA_WQE_PARSE_ERR;
	if (rc != VRDMA_WQE_PARSE_OK)
		goto out;

	memcpy(snapshot, buf, len);
	rte_smp_rmb();
	if (memcmp(snapshot, buf, len) != 0)
		rc = VRDMA_WQE_PARSE_DEFER;

out:
	vrdma_profile_add(VRDMA_DATA_PROF_WQE_SNAPSHOT, prof_start, len);
	return rc;
}

static bool
vrdma_sge_list_ready(struct vrdma_dev *dev, const struct vrdma_sge *sge,
		     uint32_t num_sge)
{
	uint32_t i;
	uint32_t ready_len = 0;
	uint64_t prof_start;
	bool ready = false;

	prof_start = vrdma_profile_tsc();
	if (!dev || !sge || num_sge == 0)
		goto out;

	for (i = 0; i < num_sge; i++) {
		struct vrdma_mr *mr;
		uint32_t off = 0;

		/*
		 * A zero-length SGE has no memory range and its lkey is
		 * irrelevant; it neither needs an MR nor blocks the WQE.
		 * A SEND/READ/WRITE made only of zero-length SGEs is a
		 * valid zero-byte work request and must be executed.
		 */
		if (sge[i].length == 0)
			continue;

		mr = vrdma_find_mr_by_lkey(dev, sge[i].lkey);
		if (!mr)
			goto out;
		while (off < sge[i].length) {
			uint32_t chunk = sge[i].length - off;
			uint32_t chunk_len = 0;

			if (!chunk ||
			    !vrdma_mr_contig_hva(dev, mr, sge[i].addr + off,
						 chunk, &chunk_len) ||
			    !chunk_len)
				goto out;
			off += chunk_len;
			ready_len += chunk_len;
		}
	}

	ready = true;
out:
	vrdma_profile_add(VRDMA_DATA_PROF_SGE_READY, prof_start, ready_len);
	return ready;
}

static void
vrdma_log_desc_sample(const char *kind, struct vrdma_qp *qp,
			 struct vrdma_vq *vq, uint16_t desc_id,
			 struct vring_desc *d, void *buf,
			 uint32_t len, const char *reason)
{
	char bytes_buf[3 * 16 + 8];
	uint64_t addr;
	uint32_t dlen;
	uint16_t flags;
	uint16_t next;
	uint16_t qv;

	if (!kind || !qp || !vq || !d)
		return;

	addr = rte_le_to_cpu_64(d->addr);
	dlen = rte_le_to_cpu_32(d->len);
	flags = rte_le_to_cpu_16(d->flags);
	next = rte_le_to_cpu_16(d->next);
	qv = kind[0] == 'R' ? qp->rq_vq : qp->sq_vq;
	vrdma_format_bytes16(buf, len, bytes_buf, sizeof(bytes_buf));
	RTE_LOG(INFO, VRDMA_DATA,
		"%s desc qpn=%u vq=%u reason=%s desc_id=%u avail=%u used=%u addr=0x%llx len=%u flags=0x%x next=%u hva=%p bytes=%s\n",
		kind, qp->qpn, qv, reason ? reason : "sample", desc_id,
		vq->last_avail, vq->last_used, (unsigned long long)addr,
		dlen, flags, next, buf, bytes_buf);
}

static void
vrdma_maybe_log_wqe_sample(const char *kind, struct vrdma_qp *qp,
			   struct vrdma_vq *vq, uint16_t desc_id,
			   struct vring_desc *d, void *buf,
			   uint32_t len, bool suspicious,
			   const char *reason)
{
	uint32_t *seen;

	if (!kind || !qp)
		return;

	seen = kind[0] == 'R' ? &qp->rq_debug_seen : &qp->sq_debug_seen;
	if (*seen < 8 || (suspicious && ((*seen & 0x3ffU) == 0))) {
		vrdma_log_desc_sample(kind, qp, vq, desc_id, d, buf, len, reason);
	}
	(*seen)++;
}

static const uint8_t *
vrdma_gid_or_zero(const uint8_t *gid)
{
	static const uint8_t zero_gid[16];

	return gid ? gid : zero_gid;
}

static bool
vrdma_gid_is_zero(const uint8_t *gid)
{
	static const uint8_t zero_gid[16];

	return !gid || memcmp(gid, zero_gid, sizeof(zero_gid)) == 0;
}

static bool
vrdma_route_log_seen(uint8_t kind, int src_backend, int src_vid, int dst_vid,
		     uint32_t src_qpn, uint32_t dst_qpn, uint32_t opcode,
		     const uint8_t *gid)
{
	uint32_t i;
	const uint8_t *gid_key = vrdma_gid_or_zero(gid);

	for (i = 0; i < VRDMA_ROUTE_LOG_MAX; i++) {
		struct vrdma_route_log_entry *ent = &route_logs[i];

		if (!ent->valid)
			continue;
		if (ent->kind != kind || ent->src_backend != src_backend ||
		    ent->src_vid != src_vid || ent->dst_vid != dst_vid ||
		    ent->src_qpn != src_qpn || ent->dst_qpn != dst_qpn ||
		    ent->opcode != opcode)
			continue;
		if (memcmp(ent->gid, gid_key, sizeof(ent->gid)) == 0)
			return true;
	}

	return false;
}

static void
vrdma_route_log_mark(uint8_t kind, int src_backend, int src_vid, int dst_vid,
		     uint32_t src_qpn, uint32_t dst_qpn, uint32_t opcode,
		     const uint8_t *gid)
{
	struct vrdma_route_log_entry *ent = &route_logs[route_log_next % VRDMA_ROUTE_LOG_MAX];
	const uint8_t *gid_key = vrdma_gid_or_zero(gid);

	ent->valid = true;
	ent->kind = kind;
	ent->src_backend = src_backend;
	ent->src_vid = src_vid;
	ent->dst_vid = dst_vid;
	ent->src_qpn = src_qpn;
	ent->dst_qpn = dst_qpn;
	ent->opcode = opcode;
	memcpy(ent->gid, gid_key, sizeof(ent->gid));
	route_log_next++;
}

static void
vrdma_log_local_route_once(uint8_t kind, const struct vrdma_dev *src_dev,
			   uint32_t src_qpn, const struct vrdma_dev *dst_dev,
			   uint32_t dst_qpn, uint32_t opcode, const uint8_t *gid)
{
	char gid_buf[40];
	const char *via;

	if (!src_dev || !dst_dev)
		return;
	if (vrdma_route_log_seen(kind, vrdma_fabric_get_backend_id(), src_dev->vid,
				 dst_dev->vid, src_qpn, dst_qpn, opcode, gid))
		return;

	vrdma_route_log_mark(kind, vrdma_fabric_get_backend_id(), src_dev->vid,
			     dst_dev->vid, src_qpn, dst_qpn, opcode, gid);
	vrdma_format_gid(gid, gid_buf, sizeof(gid_buf));
	via = kind == VRDMA_ROUTE_LOG_LOCAL_GID ? "gid+qpn" : "qpn-fallback";
	RTE_LOG(INFO, VRDMA_DATA,
		"route local opcode=%u src_vid=%d src_if=%s src_qpn=%u dst_vid=%d dst_if=%s dst_qpn=%u dgid=%s via=%s\n",
		opcode, src_dev->vid, src_dev->ifname, src_qpn,
		dst_dev->vid, dst_dev->ifname, dst_qpn, gid_buf, via);
}

static void
vrdma_log_remote_route_once(uint8_t kind, int src_backend,
			    const struct vrdma_fabric_wr_msg *wr,
			    const struct vrdma_dev *dst_dev)
{
	char gid_buf[40];
	const char *via;

	if (!wr || !dst_dev)
		return;
	if (vrdma_route_log_seen(kind, src_backend, -1, dst_dev->vid,
				 wr->src_qpn, wr->qpn, wr->opcode, wr->dgid))
		return;

	vrdma_route_log_mark(kind, src_backend, -1, dst_dev->vid,
			     wr->src_qpn, wr->qpn, wr->opcode, wr->dgid);
	vrdma_format_gid(wr->dgid, gid_buf, sizeof(gid_buf));
	via = kind == VRDMA_ROUTE_LOG_REMOTE_GID ? "gid+qpn" : "qpn-fallback";
	RTE_LOG(INFO, VRDMA_DATA,
		"route remote opcode=%u src_backend=%d src_qpn=%u dst_vid=%d dst_if=%s dst_qpn=%u dgid=%s via=%s\n",
		wr->opcode, src_backend, wr->src_qpn,
		dst_dev->vid, dst_dev->ifname, wr->qpn, gid_buf, via);
}

static bool
vrdma_gid_matches_dev(const struct vrdma_dev *dev, const uint8_t *gid)
{
	uint32_t i;

	if (!dev || !gid)
		return false;

	for (i = 0; i < VRDMA_MAX_GID; i++) {
		if (!dev->gids[i].valid)
			continue;
		if (memcmp(dev->gids[i].gid, gid, sizeof(dev->gids[i].gid)) == 0)
			return true;
	}

	return false;
}

static void
vrdma_log_remote_route_match(struct vrdma_dev *dev,
			     const struct vrdma_fabric_wr_msg *wr,
			     int src_backend, enum vrdma_route_log_kind reason)
{
	switch (reason) {
	case VRDMA_ROUTE_LOG_REMOTE_GID:
		if (vrdma_gid_matches_dev(dev, wr->dgid))
			vrdma_log_remote_route_once(reason, src_backend, wr, dev);
		break;
	case VRDMA_ROUTE_LOG_REMOTE_QPN_FALLBACK:
		vrdma_log_remote_route_once(reason, src_backend, wr, dev);
		break;
	default:
		break;
	}
}

static struct vrdma_dev *
vrdma_find_local_dev_by_gid(uint32_t qpn, const uint8_t *gid)
{
	int vid;

	if (!gid || qpn >= VRDMA_MAX_QP)
		return NULL;

	for (vid = 0; vid < RTE_MAX_VHOST_DEVICE; vid++) {
		struct vrdma_dev *dev = vrdma_dev_get(vid);

		if (!dev || !dev->qps[qpn])
			continue;
		if (!vrdma_gid_matches_dev(dev, gid))
			continue;

		return dev;
	}

	return NULL;
}

static struct vrdma_dev *
vrdma_find_local_dev_by_qpn(uint32_t qpn, const struct vrdma_dev *exclude)
{
	int vid;

	if (qpn >= VRDMA_MAX_QP)
		return NULL;

	for (vid = 0; vid < RTE_MAX_VHOST_DEVICE; vid++) {
		struct vrdma_dev *dev = vrdma_dev_get(vid);

		if (!dev || dev == exclude || !dev->qps[qpn])
			continue;
		return dev;
	}

	return NULL;
}

static struct vrdma_fabric_peer *
vrdma_find_local_peer_by_gid(uint32_t qpn, const uint8_t *gid)
{
	struct vrdma_dev *dev;
	struct vrdma_fabric_peer *peer;

	dev = vrdma_find_local_dev_by_gid(qpn, gid);
	if (!dev)
		return NULL;

	peer = rte_zmalloc("vrdma_peer_lookup", sizeof(*peer), 0);
	if (!peer)
		return NULL;

	peer->backend_id = vrdma_fabric_get_backend_id();
	peer->dev = dev;
	peer->qpn = qpn;
	peer->is_remote = false;
	memcpy(peer->gid, gid, sizeof(peer->gid));
	return peer;
}

static void
vrdma_release_lookup_peer(struct vrdma_fabric_peer *peer)
{
	if (peer && peer->dev)
		rte_free(peer);
}

static const uint8_t *
vrdma_get_wr_dgid(struct vrdma_qp *qp, const union vrdma_wr_union *u,
		  uint32_t opcode)
{
	if (!qp)
		return NULL;

	switch (opcode) {
	case VRDMA_WR_SEND:
	case VRDMA_WR_SEND_WITH_IMM:
	case VRDMA_WR_SEND_WITH_INV:
		if (qp->type == VRDMA_QPT_UD)
			return u ? u->ud.av.dgid : NULL;
		return qp->attr.ah_attr.grh.dgid;
	case VRDMA_WR_RDMA_WRITE:
	case VRDMA_WR_RDMA_WRITE_WITH_IMM:
	case VRDMA_WR_RDMA_READ:
	case VRDMA_WR_ATOMIC_CMP_AND_SWP:
	case VRDMA_WR_ATOMIC_FETCH_AND_ADD:
		return qp->attr.ah_attr.grh.dgid;
	default:
		return NULL;
	}
}

static bool
vrdma_get_wr_remote_qpn(struct vrdma_qp *qp, const union vrdma_wr_union *u,
			uint32_t opcode, uint32_t *remote_qpn)
{
	if (!qp || !remote_qpn)
		return false;

	switch (opcode) {
	case VRDMA_WR_SEND:
	case VRDMA_WR_SEND_WITH_IMM:
	case VRDMA_WR_SEND_WITH_INV:
		if (qp->type == VRDMA_QPT_UD)
			*remote_qpn = u ? rte_le_to_cpu_32(u->ud.remote_qpn) : UINT32_MAX;
		else
			*remote_qpn = qp->attr.dest_qp_num;
		return *remote_qpn < VRDMA_MAX_QP;
	case VRDMA_WR_RDMA_WRITE:
	case VRDMA_WR_RDMA_WRITE_WITH_IMM:
	case VRDMA_WR_RDMA_READ:
	case VRDMA_WR_ATOMIC_CMP_AND_SWP:
	case VRDMA_WR_ATOMIC_FETCH_AND_ADD:
		*remote_qpn = qp->attr.dest_qp_num;
		return *remote_qpn < VRDMA_MAX_QP;
	default:
		return false;
	}
}

static int
vrdma_lookup_remote_backend_by_qpn(struct vrdma_qp *qp,
				   const union vrdma_wr_union *u,
				   uint32_t opcode)
{
	const struct vrdma_fabric_peer *peer;
	int backend_hint;
	uint32_t remote_qpn = UINT32_MAX;

	if (!vrdma_get_wr_remote_qpn(qp, u, opcode, &remote_qpn))
		return VRDMA_WQE_PARSE_ERR;

	peer = vrdma_fabric_lookup_remote_qp(remote_qpn);
	if (peer && peer->is_remote && peer->backend_id >= 0)
		return peer->backend_id;

	/*
	 * Keep a last-seen remote backend hint per qpn to bridge short windows
	 * where QP_UNREG arrives before the next QP_REG/GID route is visible.
	 */
	backend_hint = vrdma_fabric_lookup_remote_backend_hint(remote_qpn);
	if (backend_hint >= 0)
		return backend_hint;

	return -1;
}

static bool
vrdma_remote_qp_ready(uint32_t remote_qpn, int dst_backend)
{
	const struct vrdma_fabric_peer *peer;
	int backend_hint;

	if (remote_qpn >= VRDMA_MAX_QP || dst_backend < 0)
		return false;

	peer = vrdma_fabric_lookup_remote_qp(remote_qpn);
	if (peer && peer->is_remote && peer->backend_id == dst_backend)
		return true;

	/*
	 * QP_REG/QP_UNREG can briefly race across backends. If qpn->backend hint
	 * still points to dst_backend, treat the route as sendable and let the
	 * remote backend validate qpn existence.
	 */
	backend_hint = vrdma_fabric_lookup_remote_backend_hint(remote_qpn);
	return backend_hint == dst_backend;
}

static struct vrdma_fabric_peer *
vrdma_lookup_peer_for_qp(struct vrdma_dev *src_dev, struct vrdma_qp *qp,
			 const union vrdma_wr_union *u,
			 uint32_t opcode, uint32_t remote_qpn, bool *owned)
{
	const uint8_t *gid;
	char gid_buf[40];
	struct vrdma_dev *alt_dev;
	struct vrdma_fabric_peer *peer;

	if (owned)
		*owned = false;

	gid = vrdma_get_wr_dgid(qp, u, opcode);
	vrdma_format_gid(gid, gid_buf, sizeof(gid_buf));

	peer = vrdma_find_local_peer_by_gid(remote_qpn, gid);
	if (peer) {
		if (owned)
			*owned = true;
		return peer;
	}

	peer = vrdma_fabric_lookup_qp(remote_qpn);
	if (peer && peer->dev && src_dev && peer->dev == src_dev) {
		/*
		 * qpn-only fallback may resolve to ourselves when multiple local
		 * vhost devices share the same qpn. Prefer another local device.
		 */
		alt_dev = vrdma_find_local_dev_by_qpn(remote_qpn, src_dev);
		if (alt_dev) {
			struct vrdma_fabric_peer *alt_peer;

			alt_peer = rte_zmalloc("vrdma_peer_lookup", sizeof(*alt_peer), 0);
			if (alt_peer) {
				alt_peer->backend_id = vrdma_fabric_get_backend_id();
				alt_peer->dev = alt_dev;
				alt_peer->qpn = remote_qpn;
				alt_peer->is_remote = false;
				if (gid)
					memcpy(alt_peer->gid, gid, sizeof(alt_peer->gid));
				RTE_LOG(INFO, VRDMA_DATA,
					"route fallback self-hit: src_qpn=%u dst_qpn=%u src_if=%s reroute_if=%s\n",
					qp->qpn, remote_qpn, src_dev->ifname, alt_dev->ifname);
				if (owned)
					*owned = true;
				return alt_peer;
			}
		}
		RTE_LOG(WARNING, VRDMA_DATA,
			"route fallback self-hit unresolved: local_backend=%d src_qpn=%u dst_qpn=%u qpn_hint=%d src_if=%s dgid=%s opcode=%u\n",
			vrdma_fabric_get_backend_id(), qp->qpn, remote_qpn,
			vrdma_fabric_lookup_remote_backend_hint(remote_qpn),
			src_dev->ifname, gid_buf, opcode);
		if (!vrdma_gid_is_zero(gid))
			return NULL;
	}

	return peer;
}

static bool
vrdma_rq_ring_full(struct vrdma_rq_ring *rq)
{
	return rq->count == rq->size;
}

static bool
vrdma_rq_ring_empty(struct vrdma_rq_ring *rq)
{
	return rq->count == 0;
}

int
vrdma_rq_ring_push(struct vrdma_rq_ring *rq, const struct vrdma_rq_entry *ent)
{
	if (vrdma_rq_ring_full(rq))
		return -1;
	if (ent && ent->num_sge > 0) {
		const struct vrdma_sge *s = &ent->sge[0];

		VRDMA_DATA_PATH_LOG(
			"RQ ring push wr_id=0x%llx num_sge=%u sge0_addr=0x%llx sge0_len=%u sge0_lkey=0x%x tail=%u count=%u\n",
			(unsigned long long)ent->wr_id, ent->num_sge,
			(unsigned long long)s->addr, s->length, s->lkey,
			rq->tail, rq->count);
	}
	rq->entries[rq->tail] = *ent;
	rq->tail = (rq->tail + 1) % rq->size;
	rq->count++;
	return 0;
}

int
vrdma_rq_ring_pop(struct vrdma_rq_ring *rq, struct vrdma_rq_entry *ent)
{
	if (vrdma_rq_ring_empty(rq))
		return -1;
	*ent = rq->entries[rq->head];
	if (ent && ent->num_sge > 0) {
		const struct vrdma_sge *s = &ent->sge[0];

		VRDMA_DATA_PATH_LOG(
			"RQ ring pop wr_id=0x%llx num_sge=%u sge0_addr=0x%llx sge0_len=%u sge0_lkey=0x%x head=%u count=%u\n",
			(unsigned long long)ent->wr_id, ent->num_sge,
			(unsigned long long)s->addr, s->length, s->lkey,
			rq->head, rq->count);
	}
	rq->head = (rq->head + 1) % rq->size;
	rq->count--;
	return 0;
}

/*
 * Consume one receive buffer for a QP, preferring its bound SRQ.
 *
 * QPs created with is_srq share the SRQ ring; QPs without a binding
 * (legacy flow) use their private rq_ring unchanged.
 *
 * Returns 0 with *out filled on success, -1 when no buffer is posted.
 * When the SRQ depth drops to the armed srq_limit, limit_hits is
 * bumped (IBV_SRQ_LIMIT-style accounting; the guest observes it via
 * QUERY_SRQ because this backend has no async event channel).
 */
int
vrdma_srq_consume(struct vrdma_dev *dev, struct vrdma_qp *qp,
		  struct vrdma_rq_entry *out)
{
	struct vrdma_srq *srq;

	if (!dev || !qp || !out)
		return -1;
	if (!qp->is_srq || qp->srq_handle >= VRDMA_MAX_SRQ)
		return vrdma_rq_ring_pop(&qp->rq_ring, out);
	srq = dev->srqs[qp->srq_handle];
	if (!srq)
		return vrdma_rq_ring_pop(&qp->rq_ring, out);
	if (vrdma_rq_ring_pop(&srq->ring, out) != 0)
		return -1;
	if (srq->srq_limit && srq->ring.count <= srq->srq_limit) {
		srq->limit_hits++;
		RTE_LOG(INFO, VRDMA_DATA,
			"SRQ_LIMIT srqn=%u remaining=%u limit=%u hits=%llu\n",
			srq->srqn, srq->ring.count, srq->srq_limit,
			(unsigned long long)srq->limit_hits);
	}
	return 0;
}

static struct vrdma_mr *
vrdma_find_mr_by_key(struct vrdma_dev *dev, uint32_t key, uint32_t key_base)
{
	int mrn;
	struct vrdma_mr *mr;

	if (!dev || key < key_base)
		return NULL;

	mrn = (int)(key - key_base);
	if (mrn < 0 || mrn >= VRDMA_MAX_MR)
		return NULL;

	mr = dev->mrs[mrn];
	if (!mr)
		return NULL;
	if (key_base == 0x1000 && mr->lkey != key)
		return NULL;
	if (key_base == 0x2000 && mr->rkey != key)
		return NULL;

	return mr;
}

static struct vrdma_mr *
vrdma_find_mr_by_lkey(struct vrdma_dev *dev, uint32_t lkey)
{
	return vrdma_find_mr_by_key(dev, lkey, 0x1000);
}

static struct vrdma_mr *
vrdma_find_mr_by_rkey(struct vrdma_dev *dev, uint32_t rkey)
{
	return vrdma_find_mr_by_key(dev, rkey, 0x2000);
}

static uint32_t
vrdma_total_sge_len(const struct vrdma_sge *sge, uint32_t num)
{
	uint32_t i;
	uint32_t total = 0;

	for (i = 0; i < num; i++)
		total += sge[i].length;
	return total;
}

static uint32_t
vrdma_page_limited_len(uint64_t addr, uint32_t len)
{
	uint32_t page_off = addr & (VRDMA_PAGE_SIZE - 1);
	uint32_t page_rem = VRDMA_PAGE_SIZE - page_off;

	return len < page_rem ? len : page_rem;
}

static uint32_t
vrdma_copy_sgl_to_buf(struct vrdma_dev *dev, const struct vrdma_sge *sge,
		      uint32_t num, void *dst, uint32_t dst_len)
{
	uint32_t i;
	uint32_t copied = 0;
	uint8_t *out = dst;

	for (i = 0; i < num && copied < dst_len; i++) {
		struct vrdma_mr *mr = vrdma_find_mr_by_lkey(dev, sge[i].lkey);
		uint32_t off = 0;

		if (!mr) {
			RTE_LOG(WARNING, VRDMA_DATA,
				"copy_sgl_to_buf fail: lkey not found lkey=0x%x sge_idx=%u addr=0x%llx len=%u copied=%u/%u\n",
				sge[i].lkey, i, (unsigned long long)sge[i].addr,
				sge[i].length, copied, dst_len);
			break;
		}
		while (off < sge[i].length && copied < dst_len) {
			uint32_t len = sge[i].length - off;
			uint32_t chunk_len = 0;
			void *src;

			if (copied + len > dst_len)
				len = dst_len - copied;
			src = vrdma_mr_contig_hva(dev, mr, sge[i].addr + off,
						   len, &chunk_len);
			if (!src || !chunk_len) {
				RTE_LOG(WARNING, VRDMA_DATA,
					"copy_sgl_to_buf fail: mr_to_hva null lkey=0x%x sge_idx=%u addr=0x%llx len=%u copied=%u/%u mr_iova=0x%llx mr_len=0x%llx\n",
					sge[i].lkey, i,
					(unsigned long long)(sge[i].addr + off),
					len, copied, dst_len, (unsigned long long)mr->iova,
					(unsigned long long)mr->length);
				return copied;
			}
			memcpy(out + copied, src, chunk_len);
			copied += chunk_len;
			off += chunk_len;
		}
	}
	return copied;
}

static uint32_t
vrdma_copy_buf_to_sgl(struct vrdma_dev *dev, const struct vrdma_sge *sge,
		      uint32_t num, const void *src, uint32_t src_len)
{
	uint32_t i;
	uint32_t copied = 0;
	const uint8_t *in = src;

	for (i = 0; i < num && copied < src_len; i++) {
		struct vrdma_mr *mr = vrdma_find_mr_by_lkey(dev, sge[i].lkey);
		uint32_t off = 0;

		if (!mr) {
			RTE_LOG(WARNING, VRDMA_DATA,
				"copy_buf_to_sgl fail: lkey not found lkey=0x%x sge_idx=%u addr=0x%llx len=%u copied=%u/%u\n",
				sge[i].lkey, i, (unsigned long long)sge[i].addr,
				sge[i].length, copied, src_len);
			break;
		}
		while (off < sge[i].length && copied < src_len) {
			uint32_t len = sge[i].length - off;
			uint32_t chunk_len = 0;
			void *dst;

			if (copied + len > src_len)
				len = src_len - copied;
			dst = vrdma_mr_contig_hva(dev, mr, sge[i].addr + off,
						   len, &chunk_len);
			if (!dst || !chunk_len) {
				RTE_LOG(WARNING, VRDMA_DATA,
					"copy_buf_to_sgl fail: mr_to_hva null lkey=0x%x sge_idx=%u addr=0x%llx len=%u copied=%u/%u mr_iova=0x%llx mr_len=0x%llx\n",
					sge[i].lkey, i,
					(unsigned long long)(sge[i].addr + off),
					len, copied, src_len, (unsigned long long)mr->iova,
					(unsigned long long)mr->length);
				return copied;
			}
			memcpy(dst, in + copied, chunk_len);
			copied += chunk_len;
			off += chunk_len;
		}
	}
	return copied;
}

static uint32_t
vrdma_copy_buf_to_single_sge_fast(struct vrdma_dev *dev,
				  const struct vrdma_sge *sge,
				  const void *src, uint32_t src_len)
{
	struct vrdma_mr *mr;
	uint32_t chunk_len = 0;
	void *dst;

	if (!dev || !sge || !src || sge->length < src_len)
		return 0;

	mr = vrdma_find_mr_by_lkey(dev, sge->lkey);
	dst = vrdma_mr_contig_hva(dev, mr, sge->addr, src_len, &chunk_len);
	if (!dst || chunk_len < src_len)
		return 0;

	memcpy(dst, src, src_len);
	return src_len;
}

static void *
vrdma_remote_write_fast_hva(struct vrdma_dev *dev, struct vrdma_mr *rmr,
			    uint64_t remote_addr, uint32_t len)
{
	uint64_t mr_end;
	uint64_t offset;
	uint64_t hva_len;
	void *hva;

	if (!dev || !rmr || !len)
		return NULL;

	if (rmr->is_dma) {
		hva_len = len;
		hva = vrdma_gpa_to_hva(dev, remote_addr, &hva_len);
		return hva && hva_len >= len ? hva : NULL;
	}

	mr_end = rmr->iova + rmr->length;
	if (mr_end < rmr->iova || remote_addr < rmr->iova ||
	    (uint64_t)len > mr_end - remote_addr)
		return NULL;

	if (!rmr->flat_contig || !rmr->flat_hva)
		return NULL;

	offset = remote_addr - rmr->iova;
	if (offset > rmr->flat_len || (uint64_t)len > rmr->flat_len - offset)
		return NULL;

	return (uint8_t *)rmr->flat_hva + offset;
}

static uint32_t
vrdma_copy_buf_to_remote(struct vrdma_dev *remote_dev, struct vrdma_mr *rmr,
			 uint64_t remote_addr, const void *src, uint32_t src_len)
{
	uint32_t copied = 0;
	uint64_t raddr = remote_addr;
	const uint8_t *in = src;

	while (copied < src_len) {
		uint32_t chunk = src_len - copied;
		uint32_t chunk_len = 0;
		void *dst_hva;

		dst_hva = vrdma_mr_contig_hva(remote_dev, rmr, raddr, chunk,
					       &chunk_len);
		if (!dst_hva || !chunk_len)
			break;
		memcpy(dst_hva, in + copied, chunk_len);
		copied += chunk_len;
		raddr += chunk_len;
	}

	return copied;
}

static uint32_t
vrdma_copy_remote_to_buf(struct vrdma_dev *remote_dev, struct vrdma_mr *rmr,
			 uint64_t remote_addr, void *dst, uint32_t dst_len)
{
	uint32_t copied = 0;
	uint64_t raddr = remote_addr;
	uint8_t *out = dst;

	while (copied < dst_len) {
		uint32_t chunk = dst_len - copied;
		uint32_t chunk_len = 0;
		void *src_hva;

		src_hva = vrdma_mr_contig_hva(remote_dev, rmr, raddr, chunk,
					       &chunk_len);
		if (!src_hva || !chunk_len)
			break;
		memcpy(out + copied, src_hva, chunk_len);
		copied += chunk_len;
		raddr += chunk_len;
	}

	return copied;
}

static int
vrdma_remote_mr_build_iov(struct vrdma_dev *dev, struct vrdma_mr *rmr,
			  uint64_t remote_addr, struct iovec *iov,
			  int max_iov, uint32_t total_len)
{
	uint32_t copied = 0;
	uint64_t raddr = remote_addr;
	int iovcnt = 0;

	if (!dev || !rmr || !iov || max_iov <= 0)
		return -1;

	while (copied < total_len) {
		uint32_t chunk = total_len - copied;
		uint32_t chunk_len = 0;
		void *src_hva;

		src_hva = vrdma_mr_contig_hva(dev, rmr, raddr, chunk,
					       &chunk_len);
		if (!src_hva || !chunk_len)
			return -1;

		if (iovcnt > 0 &&
		    (uint8_t *)iov[iovcnt - 1].iov_base +
		    iov[iovcnt - 1].iov_len == src_hva) {
			iov[iovcnt - 1].iov_len += chunk_len;
		} else {
			if (iovcnt >= max_iov)
				return -1;
			iov[iovcnt].iov_base = src_hva;
			iov[iovcnt].iov_len = chunk_len;
			iovcnt++;
		}
		copied += chunk_len;
		raddr += chunk_len;
	}

	return iovcnt;
}

static void *
vrdma_read_resp_buf_get(uint32_t len)
{
	struct vrdma_read_resp_cache *cache = &RTE_PER_LCORE(vrdma_read_resp_cache);
	void *buf;

	if (len == 0)
		return NULL;
	if (cache->cap >= len && cache->buf)
		return cache->buf;

	buf = rte_realloc(cache->buf, len, 0);
	if (!buf)
		return NULL;

	cache->buf = buf;
	cache->cap = len;
	return cache->buf;
}

static uint32_t
vrdma_copy_between_sgl(struct vrdma_dev *src_dev, const struct vrdma_sge *src,
		       uint32_t src_n, struct vrdma_dev *dst_dev,
		       const struct vrdma_sge *dst, uint32_t dst_n)
{
	uint32_t si = 0, di = 0;
	uint32_t soff = 0, doff = 0;
	uint32_t copied = 0;

	while (si < src_n && di < dst_n) {
		const struct vrdma_sge *ss = &src[si];
		const struct vrdma_sge *ds = &dst[di];
		struct vrdma_mr *smr = vrdma_find_mr_by_lkey(src_dev, ss->lkey);
		struct vrdma_mr *dmr = vrdma_find_mr_by_lkey(dst_dev, ds->lkey);
		uint32_t srem = ss->length - soff;
		uint32_t drem = ds->length - doff;
		uint32_t len = srem < drem ? srem : drem;
		uint32_t src_len = 0;
		uint32_t dst_len = 0;
		void *src_hva;
		void *dst_hva;

		if (!smr || !dmr) {
			RTE_LOG(WARNING, VRDMA_DATA,
				"copy_between_sgl fail: %s mr missing src_lkey=0x%x dst_lkey=0x%x src_idx=%u dst_idx=%u src_addr=0x%llx dst_addr=0x%llx src_len=%u dst_len=%u copied=%u\n",
				(!smr && !dmr) ? "both" : (!smr ? "src" : "dst"),
				ss->lkey, ds->lkey, si, di,
				(unsigned long long)(ss->addr + soff),
				(unsigned long long)(ds->addr + doff),
				srem, drem, copied);
			break;
		}

		if (!len)
			break;
		src_hva = vrdma_mr_contig_hva(src_dev, smr, ss->addr + soff,
					       len, &src_len);
		if (src_len < len)
			len = src_len;
		dst_hva = vrdma_mr_contig_hva(dst_dev, dmr, ds->addr + doff,
					       len, &dst_len);
		if (dst_len < len)
			len = dst_len;
		if (!src_hva || !dst_hva) {
			RTE_LOG(WARNING, VRDMA_DATA,
				"copy_between_sgl fail: %s hva null len=%u src_lkey=0x%x dst_lkey=0x%x src_addr=0x%llx dst_addr=0x%llx src_mr=[0x%llx..0x%llx) dst_mr=[0x%llx..0x%llx) copied=%u\n",
				(!src_hva && !dst_hva) ? "both" : (!src_hva ? "src" : "dst"),
				len, ss->lkey, ds->lkey,
				(unsigned long long)(ss->addr + soff),
				(unsigned long long)(ds->addr + doff),
				(unsigned long long)smr->iova,
				(unsigned long long)(smr->iova + smr->length),
				(unsigned long long)dmr->iova,
				(unsigned long long)(dmr->iova + dmr->length),
				copied);
			break;
		}

		memcpy(dst_hva, src_hva, len);
		copied += len;
		soff += len;
		doff += len;

		if (soff >= ss->length) {
			soff = 0;
			si++;
		}
		if (doff >= ds->length) {
			doff = 0;
			di++;
		}
	}

	return copied;
}

static uint32_t
vrdma_copy_from_remote(struct vrdma_dev *remote_dev, struct vrdma_mr *rmr,
		       uint64_t remote_addr, struct vrdma_dev *local_dev,
		       const struct vrdma_sge *local, uint32_t local_n)
{
	uint32_t li = 0;
	uint32_t loff = 0;
	uint32_t copied = 0;
	uint64_t raddr = remote_addr;

	while (li < local_n) {
		const struct vrdma_sge *ls = &local[li];
		struct vrdma_mr *lmr = vrdma_find_mr_by_lkey(local_dev, ls->lkey);
		uint32_t lrem = ls->length - loff;
		uint32_t len;
		uint32_t dst_len = 0;
		uint32_t src_len = 0;
		void *dst_hva;
		void *src_hva;

		if (!lmr)
			break;

		len = lrem;
		if (!len)
			break;
		dst_hva = vrdma_mr_contig_hva(local_dev, lmr, ls->addr + loff,
					       len, &dst_len);
		if (dst_len < len)
			len = dst_len;
		src_hva = vrdma_mr_contig_hva(remote_dev, rmr, raddr, len,
					       &src_len);
		if (src_len < len)
			len = src_len;
		if (!dst_hva || !src_hva)
			break;

		memcpy(dst_hva, src_hva, len);
		copied += len;
		raddr += len;
		loff += len;
		if (loff >= ls->length) {
			loff = 0;
			li++;
		}
	}

	return copied;
}

static uint32_t
vrdma_copy_to_remote(struct vrdma_dev *local_dev, const struct vrdma_sge *local,
		     uint32_t local_n, struct vrdma_dev *remote_dev,
		     struct vrdma_mr *rmr, uint64_t remote_addr)
{
	uint32_t li = 0;
	uint32_t loff = 0;
	uint32_t copied = 0;
	uint64_t raddr = remote_addr;

	while (li < local_n) {
		const struct vrdma_sge *ls = &local[li];
		struct vrdma_mr *lmr = vrdma_find_mr_by_lkey(local_dev, ls->lkey);
		uint32_t lrem = ls->length - loff;
		uint32_t len;
		uint32_t src_len = 0;
		uint32_t dst_len = 0;
		void *src_hva;
		void *dst_hva;

		if (!lmr)
			break;

		len = lrem;
		if (!len)
			break;
		src_hva = vrdma_mr_contig_hva(local_dev, lmr, ls->addr + loff,
					       len, &src_len);
		if (src_len < len)
			len = src_len;
		dst_hva = vrdma_mr_contig_hva(remote_dev, rmr, raddr, len,
					       &dst_len);
		if (dst_len < len)
			len = dst_len;
		if (!src_hva || !dst_hva)
			break;

		memcpy(dst_hva, src_hva, len);
		copied += len;
		raddr += len;
		loff += len;
		if (loff >= ls->length) {
			loff = 0;
			li++;
		}
	}

	return copied;
}

static void
vrdma_publish_used_profiled(struct vrdma_vq *vq, uint64_t published)
{
	uint64_t prof_start;

	prof_start = vrdma_profile_tsc();
	vrdma_vq_publish_used(vq);
	vrdma_profile_add(VRDMA_DATA_PROF_USED_PUBLISH, prof_start, published);
}

static int
vrdma_cq_get_desc_buf(struct vrdma_dev *dev, struct vrdma_vq *vq,
		      uint16_t desc_id, void **buf_out, uint32_t *len_out)
{
	struct vring_desc *chain[2];
	struct vring_desc *d;
	uint64_t addr;
	uint64_t map_len;
	uint32_t len;
	uint16_t flags;
	int chain_len;
	void *buf;

	if (!dev || !vq || !buf_out || !len_out || desc_id >= vq->vring.size)
		return -1;

	*buf_out = NULL;
	*len_out = 0;

	d = &vq->vring.desc[desc_id];
	flags = rte_le_to_cpu_16(d->flags);
	if (!(flags & (VRING_DESC_F_NEXT | VRING_DESC_F_INDIRECT))) {
		addr = rte_le_to_cpu_64(d->addr);
		len = rte_le_to_cpu_32(d->len);
		map_len = len;
		buf = vrdma_gpa_to_hva(dev, addr, &map_len);
		if (!buf)
			return -1;

		*buf_out = buf;
		*len_out = len;
		return 0;
	}

	chain_len = vrdma_desc_chain(dev, vq, desc_id, chain, RTE_DIM(chain));
	if (chain_len <= 0)
		return -1;

	buf = vrdma_map_desc(dev, chain[0], len_out);
	if (!buf)
		return -1;

	*buf_out = buf;
	return 0;
}

static int
vrdma_cq_push_write_ack_fast(struct vrdma_dev *dev, struct vrdma_qp *qp,
			     uint64_t wr_id, uint32_t byte_len,
			     uint32_t wc_flags, uint32_t imm_data,
			     uint32_t status)
{
	struct vrdma_cq_fast_cache *cache = &write_ack_cq_cache;
	struct vrdma_cq *cq;
	struct vrdma_vq *vq;
	struct vrdma_cqe cqe = {0};
	void *buf;
	uint64_t prof_start;
	uint16_t desc_id;
	uint32_t len;
	size_t cqe_min_len;
	size_t cqe_copy_len;
	bool should_notify;

	if (!dev || !qp || qp->send_cqn >= VRDMA_MAX_CQ)
		return -1;

	prof_start = vrdma_profile_tsc();
	if (cache->valid && cache->dev == dev && cache->cqn == qp->send_cqn) {
		cq = cache->cq;
		vq = cache->vq;
		if (cq != dev->cqs[qp->send_cqn] ||
		    !cq || cq->vq_id >= VRDMA_MAX_VQS ||
		    vq != &dev->vqs[cq->vq_id]) {
			cache->valid = false;
			cq = NULL;
			vq = NULL;
		}
	} else {
		cq = dev->cqs[qp->send_cqn];
		if (!cq || cq->vq_id >= VRDMA_MAX_VQS)
			return -1;
		vq = &dev->vqs[cq->vq_id];
		cache->dev = dev;
		cache->cqn = qp->send_cqn;
		cache->cq = cq;
		cache->vq = vq;
		cache->valid = true;
	}
	if (!cache->valid) {
		cq = dev->cqs[qp->send_cqn];
		if (!cq || cq->vq_id >= VRDMA_MAX_VQS)
			return -1;
		vq = &dev->vqs[cq->vq_id];
		cache->dev = dev;
		cache->cqn = qp->send_cqn;
		cache->cq = cq;
		cache->vq = vq;
		cache->valid = true;
	}

	if (!cq || !vq || !vq->enabled || !vq->vring.desc ||
	    !vq->vring.avail || !vq->vring.used)
		return -1;
	if (!vrdma_vq_has_avail(vq))
		return -1;

	desc_id = vrdma_vq_next_avail(vq);
	if (desc_id >= vq->vring.size) {
		vq->last_avail--;
		return -1;
	}

	if (vrdma_cq_get_desc_buf(dev, vq, desc_id, &buf, &len) != 0 ||
	    !buf) {
		vq->last_avail--;
		return -1;
	}

	cqe_min_len = offsetof(struct vrdma_cqe, port_num) + sizeof(cqe.port_num);
	if (len < cqe_min_len) {
		vq->last_avail--;
		return -1;
	}

	cqe.wr_id = wr_id;
	cqe.status = status;
	cqe.opcode = VRDMA_WC_RDMA_WRITE;
	cqe.byte_len = byte_len;
	if (wc_flags & VRDMA_WC_WITH_IMM)
		cqe.ex.imm_data = imm_data;
	cqe.qp_num = qp->qpn;
	cqe.wc_flags = wc_flags;
	cqe.port_num = 1;

	cqe_copy_len = len;
	if (cqe_copy_len > sizeof(cqe))
		cqe_copy_len = sizeof(cqe);
	memcpy(buf, &cqe, cqe_copy_len);
	vrdma_vq_push_used(vq, desc_id, (uint32_t)cqe_copy_len);
	should_notify = vrdma_cq_should_notify(cq);
	if (should_notify)
		rte_vhost_vring_call(dev->vid, cq->vq_id);

	vrdma_profile_add(VRDMA_DATA_PROF_WRITE_ACK_FAST_CQ,
			  prof_start, cqe_copy_len);
	return 0;
}

static int
vrdma_cq_push_common(struct vrdma_dev *dev, uint32_t cqn,
		     struct vrdma_cqe *cqe, bool defer_publish,
		     bool *notify_required)
{
	struct vrdma_cq *cq;
	struct vrdma_vq *vq;
	uint16_t desc_id;
	uint32_t len = 0;
	void *buf;
	size_t cqe_min_len;
	size_t cqe_copy_len;
	uint16_t shared_avail_before;
	uint16_t shared_used_before;
	uint16_t local_avail_before;
	uint16_t local_used_before;
	uint16_t shared_used_after;
	uint64_t prof_start;
	bool should_notify;

	if (notify_required)
		*notify_required = false;

	if (!dev || cqn >= VRDMA_MAX_CQ)
		return -1;
	cq = dev->cqs[cqn];
	if (!cq){
		RTE_LOG(WARNING, VRDMA_DATA, "CQ push failed: cqn=%u not found\n", cqn);
		return -1;
	}

	if (cq->vq_id >= VRDMA_MAX_VQS)
		return -1;
	vq = &dev->vqs[cq->vq_id];
	if (!vrdma_data_ensure_vq_ready(dev, cq->vq_id, "CQ", cqn))
		return -1;

	if (!vrdma_vq_has_avail(vq)) {
		if (vrdma_log_first_then_pow2(&cq_push_no_avail_warn_count)) {
			RTE_LOG(WARNING, VRDMA_DATA,
				"CQ push blocked: count=%llu cqn=%u vq=%u no avail local_avail=%u local_used=%u shared_avail=%u shared_used=%u\n",
				(unsigned long long)cq_push_no_avail_warn_count,
				cqn, cq->vq_id, vq->last_avail, vq->last_used,
				rte_le_to_cpu_16(vq->vring.avail->idx),
				rte_le_to_cpu_16(vq->vring.used->idx));
		}
		return -1;
	}

	shared_avail_before = rte_le_to_cpu_16(vq->vring.avail->idx);
	shared_used_before = rte_le_to_cpu_16(vq->vring.used->idx);
	local_avail_before = vq->last_avail;
	local_used_before = vq->last_used;
	desc_id = vrdma_vq_next_avail(vq);

	if (vrdma_cq_get_desc_buf(dev, vq, desc_id, &buf, &len) != 0)
		return -1;
	cqe_min_len = offsetof(struct vrdma_cqe, port_num) + sizeof(cqe->port_num);
	if (!buf || len < cqe_min_len) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"CQ push failed: cqn=%u len=%u need-at-least=%zu\n",
			cqn, len, cqe_min_len);
		return -1;
	}

	cqe_copy_len = len;
	if (cqe_copy_len > sizeof(*cqe))
		cqe_copy_len = sizeof(*cqe);
	if (cqe->qp_num != 0 && cqe->wr_id == 0) {
		VRDMA_DATA_PATH_LOG(
			"CQ push wr_id=0: cqn=%u qp=%u opcode=%u status=%u src_qp=%u\n",
			cqn, cqe->qp_num, cqe->opcode, cqe->status, cqe->src_qp);
	}
	prof_start = vrdma_profile_tsc();
	memcpy(buf, cqe, cqe_copy_len);
	/*
	 * Make CQE payload visible before publishing the used entry.
	 * Without this release point, the guest can observe used->idx first
	 * and poll a partially initialized completion with wr_id/opcode still 0.
	 */
	if (defer_publish) {
		vrdma_vq_push_used_defer(vq, desc_id, (uint32_t)cqe_copy_len);
		shared_used_after = vq->last_used;
	} else {
		vrdma_vq_push_used(vq, desc_id, (uint32_t)cqe_copy_len);
		shared_used_after = rte_le_to_cpu_16(vq->vring.used->idx);
	}
	VRDMA_DATA_PATH_LOG(
		"CQ push ok: cqn=%u vq=%u desc_id=%u wr_id=0x%llx opcode=%u status=%u qp=%u src_qp=%u len=%zu local_avail=%u->%u local_used=%u->%u shared_avail=%u shared_used=%u->%u buf=%p\n",
		cqn, cq->vq_id, desc_id, (unsigned long long)cqe->wr_id,
		cqe->opcode, cqe->status, cqe->qp_num, cqe->src_qp, cqe_copy_len,
		local_avail_before, vq->last_avail,
		local_used_before, vq->last_used,
		shared_avail_before, shared_used_before, shared_used_after, buf);
	should_notify = vrdma_cq_should_notify(cq);
	if (defer_publish) {
		if (notify_required)
			*notify_required = should_notify;
	} else if (should_notify) {
		rte_vhost_vring_call(dev->vid, cq->vq_id);
	}
	vrdma_profile_add(VRDMA_DATA_PROF_CQ_PUSH, prof_start, cqe_copy_len);
	return 0;
}

static int
vrdma_cq_push(struct vrdma_dev *dev, uint32_t cqn, struct vrdma_cqe *cqe)
{
	return vrdma_cq_push_common(dev, cqn, cqe, false, NULL);
}

static int
vrdma_cq_push_defer(struct vrdma_dev *dev, uint32_t cqn,
		    struct vrdma_cqe *cqe, bool *notify_required)
{
	return vrdma_cq_push_common(dev, cqn, cqe, true, notify_required);
}

static void
vrdma_publish_deferred_cq(struct vrdma_dev *dev, uint32_t cqn,
			  uint64_t published, bool notify_required)
{
	struct vrdma_cq *cq;

	if (!published || !dev || cqn >= VRDMA_MAX_CQ)
		return;

	cq = dev->cqs[cqn];
	if (!cq || cq->vq_id >= VRDMA_MAX_VQS)
		return;

	vrdma_publish_used_profiled(&dev->vqs[cq->vq_id], published);
	if (notify_required)
		rte_vhost_vring_call(dev->vid, cq->vq_id);
}

static int
vrdma_decode_user_wr(union vrdma_wr_union *dst,
		     const struct virtio_rdma_cmd_post_send *cmd,
		     uint32_t opcode, uint8_t qp_type)
{
	if (!dst || !cmd)
		return -1;

	memset(dst, 0, sizeof(*dst));

	switch (opcode) {
	case VRDMA_WR_SEND:
	case VRDMA_WR_SEND_WITH_IMM:
	case VRDMA_WR_SEND_WITH_INV:
		if (qp_type != VRDMA_QPT_UD)
			break;
		dst->ud.remote_qpn = cmd->wr.ud.remote_qpn;
		dst->ud.remote_qkey = cmd->wr.ud.remote_qkey;
		dst->ud.av.port = (uint8_t)cmd->wr.ud.av.port;
		dst->ud.av.pdn = (uint8_t)cmd->wr.ud.av.pdn;
		dst->ud.av.sl_tclass_flowlabel =
			(uint16_t)cmd->wr.ud.av.sl_tclass_flowlabel;
		memcpy(dst->ud.av.dgid, cmd->wr.ud.av.dgid,
		       sizeof(dst->ud.av.dgid));
		dst->ud.av.gid_index = cmd->wr.ud.av.gid_index;
		dst->ud.av.stat_rate = cmd->wr.ud.av.stat_rate;
		dst->ud.av.hop_limit = cmd->wr.ud.av.hop_limit;
		memcpy(dst->ud.av.dmac, cmd->wr.ud.av.dmac,
		       sizeof(dst->ud.av.dmac));
		break;
	case VRDMA_WR_RDMA_WRITE:
	case VRDMA_WR_RDMA_WRITE_WITH_IMM:
	case VRDMA_WR_RDMA_READ:
		dst->rdma.remote_addr = cmd->wr.rdma.remote_addr;
		dst->rdma.rkey = cmd->wr.rdma.rkey;
		break;
	case VRDMA_WR_ATOMIC_CMP_AND_SWP:
	case VRDMA_WR_ATOMIC_FETCH_AND_ADD:
		dst->atomic.remote_addr = cmd->wr.atomic.remote_addr;
		dst->atomic.compare_add = cmd->wr.atomic.compare_add;
		dst->atomic.swap = cmd->wr.atomic.swap;
		dst->atomic.rkey = cmd->wr.atomic.rkey;
		break;
	case VRDMA_WR_REG_MR:
		dst->reg.mrn = cmd->wr.reg.mrn;
		dst->reg.key = cmd->wr.reg.key;
		dst->reg.access = cmd->wr.reg.access;
		break;
	default:
		break;
	}

	return 0;
}

static bool
vrdma_wqe_is_kernel_abi(struct vrdma_qp *qp, uint32_t len,
			uint32_t expected_user __rte_unused,
			uint32_t expected_kernel)
{
	if (!qp)
		return false;
	if (qp->abi == VRDMA_QP_ABI_KERNEL)
		return true;
	if (qp->abi == VRDMA_QP_ABI_USER)
		return false;
	/* Userspace QPs only ever post the userspace ABI; an inline WQE
	 * has len == cmd + payload, which would otherwise look like a
	 * kernel WQE to the length heuristic below. */
	if (qp->is_user)
		return false;
	if (len >= expected_kernel &&
	    (len - expected_kernel) < sizeof(struct vrdma_sge))
		return true;
	return false;
}

static uint32_t
vrdma_wqe_expected_len(uint32_t base_len, uint32_t nsge, uint32_t sge_len)
{
	if (nsge > VRDMA_MAX_SGE)
		return UINT32_MAX;
	if (sge_len && nsge > (UINT32_MAX - base_len) / sge_len)
		return UINT32_MAX;
	return base_len + nsge * sge_len;
}

static bool
vrdma_wqe_len_fits(uint32_t len, uint32_t expected_len, uint32_t sge_len)
{
	if (expected_len == UINT32_MAX || len < expected_len)
		return false;
	return len - expected_len < sge_len;
}

static bool
vrdma_detect_recv_abi(struct vrdma_qp *qp, void *buf, uint32_t len,
		      uint32_t *nsge, uint32_t *expected_user,
		      uint32_t *expected_kernel)
{
	struct virtio_rdma_cmd_post_recv *ucmd = buf;
	struct vrdma_cmd_post_recv *kcmd = buf;
	uint32_t user_nsge = rte_le_to_cpu_32(ucmd->num_sge);
	uint32_t kernel_nsge = 0;
	bool user_fit;
	bool kernel_fit = false;
	bool kernel_external_fit = false;

	*expected_user = vrdma_wqe_expected_len(sizeof(*ucmd), user_nsge,
						sizeof(struct virtio_rdma_sge));
	user_fit = vrdma_wqe_len_fits(len, *expected_user,
				      sizeof(struct virtio_rdma_sge));
	*expected_kernel = sizeof(*kcmd);

	if (len >= sizeof(*kcmd)) {
		kernel_nsge = rte_le_to_cpu_32(kcmd->num_sge);
		*expected_kernel = vrdma_wqe_expected_len(sizeof(*kcmd),
							  kernel_nsge,
							  sizeof(struct vrdma_sge));
		kernel_fit = vrdma_wqe_len_fits(len, *expected_kernel,
						sizeof(struct vrdma_sge));
		kernel_external_fit = len == sizeof(*kcmd) &&
				      kernel_nsge > 0 && kcmd->sge_list;
	}

	if (qp && qp->abi == VRDMA_QP_ABI_KERNEL) {
		*nsge = kernel_nsge;
		return true;
	}
	if (qp && qp->abi == VRDMA_QP_ABI_USER) {
		*nsge = user_nsge;
		return false;
	}

	if (qp && qp->is_user) {
		*nsge = user_nsge;
		return false;
	}
	if (kernel_fit || kernel_external_fit) {
		*nsge = kernel_nsge;
		return true;
	}
	if (user_fit) {
		*nsge = user_nsge;
		return false;
	}

	*nsge = user_nsge;
	return false;
}

static void
vrdma_wqe_note_abi(struct vrdma_qp *qp, bool is_kernel, bool abi_unknown)
{
	if (abi_unknown && qp)
		qp->abi = is_kernel ? VRDMA_QP_ABI_KERNEL : VRDMA_QP_ABI_USER;
}

static int
vrdma_send_wqe_finish(struct vrdma_dev *dev, struct vrdma_qp *qp,
		      void *buf, uint32_t len, uint32_t nsge,
		      uint32_t expected_user, uint32_t expected_kernel,
		      bool is_kernel, struct vrdma_sge *sgl, uint32_t *num_sge,
		      uint32_t inline_len, uint64_t wr_id, uint32_t opcode,
		      bool abi_unknown)
{
	uint32_t ilen = inline_len;

	if (*num_sge > 0 && !vrdma_sge_list_ready(dev, sgl, *num_sge))
		return VRDMA_WQE_PARSE_DEFER;
	/*
	 * Guest may publish avail idx before the whole WQE payload is visible
	 * to the backend. wr_id==0 is a valid verbs value, so only defer on
	 * genuinely empty non-inline payloads.
	 */
	if (qp && qp->qpn != 0 && ilen == 0 && *num_sge == 0)
		return VRDMA_WQE_PARSE_DEFER;
	if (*num_sge == 0 && ilen == 0 &&
	    vrdma_bytes_all_zero(buf, len, 16))
		return VRDMA_WQE_PARSE_DEFER;
	if (*num_sge == 0) {
		char bytes_buf[3 * 16 + 8];

		vrdma_format_bytes16(buf, len, bytes_buf, sizeof(bytes_buf));
		RTE_LOG(WARNING, VRDMA_DATA,
			"SQ suspicious WQE qpn=%u abi=%s len=%u nsge=%u expected_user=%u expected_kernel=%u wr_id=0x%llx num_sge=%u inline_len=%u opcode=%u bytes=%s\n",
			qp ? qp->qpn : UINT32_MAX,
			is_kernel ? "kernel" : "user",
			len, nsge, expected_user, expected_kernel,
			(unsigned long long)wr_id, *num_sge, ilen, opcode,
			bytes_buf);
	}
	vrdma_wqe_note_abi(qp, is_kernel, abi_unknown);
	return VRDMA_WQE_PARSE_OK;
}

static int
vrdma_parse_kernel_send_wqe(struct vrdma_dev *dev __rte_unused, struct vrdma_qp *qp,
			    void *buf, uint32_t len, uint32_t nsge,
			    struct vrdma_sge *sgl, uint32_t *num_sge,
			    uint32_t *opcode, uint32_t *send_flags,
			    uint64_t *wr_id, uint32_t *imm_data,
			    uint32_t *inv_rkey, uint8_t *inline_buf,
			    uint32_t *inline_len, union vrdma_wr_union *u,
			    bool abi_unknown)
{
	struct vrdma_cmd_post_send *cmd = buf;
	uint32_t raw_opcode;

	*send_flags = cmd->send_flags;
	raw_opcode = rte_le_to_cpu_32(cmd->opcode);
	if (vrdma_ib_wr_to_vrdma_opcode(raw_opcode, opcode) != 0) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"SQ parse failed: unsupported kernel opcode=%u qpn=%u\n",
			raw_opcode, qp ? qp->qpn : UINT32_MAX);
		return VRDMA_WQE_PARSE_ERR;
	}
	*wr_id = rte_le_to_cpu_64(cmd->wr_id);
	*imm_data = rte_le_to_cpu_32(cmd->ex.imm_data);
	*inv_rkey = rte_le_to_cpu_32(cmd->ex.invalidate_rkey);
	if (u)
		memcpy(u, &cmd->wr, sizeof(*u));

	if (cmd->send_flags & VRDMA_SEND_INLINE) {
		uint32_t inline_payload_len;

		if (len < sizeof(*cmd))
			return VRDMA_WQE_PARSE_ERR;
		inline_payload_len = len - sizeof(*cmd);
		if (inline_payload_len > VRDMA_MAX_INLINE)
			return VRDMA_WQE_PARSE_ERR;
		if (qp->attr.cap.max_inline_data &&
		    inline_payload_len > qp->attr.cap.max_inline_data)
			return VRDMA_WQE_PARSE_ERR;
		if (inline_buf)
			memcpy(inline_buf, (uint8_t *)buf + sizeof(*cmd),
			       inline_payload_len);
		if (inline_len)
			*inline_len = inline_payload_len;
		*num_sge = 0;
		vrdma_wqe_note_abi(qp, true, abi_unknown);
		return VRDMA_WQE_PARSE_OK;
	}

	*num_sge = nsge;
	if (*num_sge > VRDMA_MAX_SGE)
		return VRDMA_WQE_PARSE_ERR;
	if (len < sizeof(*cmd) + nsge * sizeof(struct vrdma_sge))
		return VRDMA_WQE_PARSE_ERR;
	memcpy(sgl, (uint8_t *)buf + sizeof(*cmd),
	       nsge * sizeof(struct vrdma_sge));
	return VRDMA_WQE_PARSE_OK;
}

static int
vrdma_parse_user_send_wqe(struct vrdma_dev *dev __rte_unused,
			  struct vrdma_qp *qp, void *buf, uint32_t len,
			  uint32_t nsge, struct vrdma_sge *sgl,
			  uint32_t *num_sge, uint32_t *opcode,
			  uint32_t *send_flags, uint64_t *wr_id,
			  uint32_t *imm_data, uint32_t *inv_rkey,
			  uint8_t *inline_buf, uint32_t *inline_len,
			  union vrdma_wr_union *u, bool abi_unknown)
{
	struct virtio_rdma_cmd_post_send *cmd = buf;
	uint32_t raw_opcode;

	*send_flags = cmd->send_flags;
	raw_opcode = rte_le_to_cpu_32(cmd->opcode);
	if (vrdma_ib_wr_to_vrdma_opcode(raw_opcode, opcode) != 0) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"SQ parse failed: unsupported user opcode=%u qpn=%u\n",
			raw_opcode, qp ? qp->qpn : UINT32_MAX);
		return VRDMA_WQE_PARSE_ERR;
	}
	*wr_id = rte_le_to_cpu_64(cmd->wr_id);
	*imm_data = rte_le_to_cpu_32(cmd->ex.imm_data);
	*inv_rkey = rte_le_to_cpu_32(cmd->ex.invalidate_rkey);
	if (u && vrdma_decode_user_wr(u, cmd, *opcode, qp->type) != 0)
		return VRDMA_WQE_PARSE_ERR;

	if (*send_flags & VRDMA_SEND_INLINE) {
		uint32_t inline_payload_len;

		if (len < sizeof(*cmd))
			return VRDMA_WQE_PARSE_ERR;
		inline_payload_len = len - sizeof(*cmd);
		if (inline_payload_len > VRDMA_MAX_INLINE)
			return VRDMA_WQE_PARSE_ERR;
		if (qp->attr.cap.max_inline_data &&
		    inline_payload_len > qp->attr.cap.max_inline_data)
			return VRDMA_WQE_PARSE_ERR;
		if (inline_buf)
			memcpy(inline_buf, (uint8_t *)buf + sizeof(*cmd),
			       inline_payload_len);
		if (inline_len)
			*inline_len = inline_payload_len;
		*num_sge = 0;
		RTE_LOG(INFO, VRDMA_DATA,
			"SQ user inline wqe qpn=%u payload=%u opcode=%u\n",
			qp ? qp->qpn : UINT32_MAX, inline_payload_len,
			*opcode);
		vrdma_wqe_note_abi(qp, false, abi_unknown);
		return VRDMA_WQE_PARSE_OK;
	}

	*num_sge = nsge;
	if (*num_sge > VRDMA_MAX_SGE)
		return VRDMA_WQE_PARSE_ERR;
	if (len < sizeof(*cmd) + nsge * sizeof(struct virtio_rdma_sge))
		return VRDMA_WQE_PARSE_ERR;
	memcpy(sgl, (uint8_t *)buf + sizeof(*cmd),
	       nsge * sizeof(struct virtio_rdma_sge));
	return VRDMA_WQE_PARSE_OK;
}

static int
vrdma_parse_user_rc_rdma_fast_wqe(struct vrdma_dev *dev, struct vrdma_qp *qp,
				  void *buf, uint32_t len,
				  struct vrdma_sge *sgl, uint32_t *num_sge,
				  uint32_t *opcode, uint32_t *send_flags,
				  uint64_t *wr_id, uint32_t *imm_data,
				  uint32_t *inv_rkey,
				  union vrdma_wr_union *u)
{
	struct virtio_rdma_cmd_post_send *cmd = buf;
	struct virtio_rdma_sge *src;
	uint64_t prof_start;
	uint32_t vrdma_opcode;
	uint32_t raw_opcode;
	int rc;

	prof_start = vrdma_profile_tsc();
	if (!dev || !qp || qp->abi != VRDMA_QP_ABI_USER ||
	    qp->type != VRDMA_QPT_RC ||
	    len != sizeof(*cmd) + sizeof(*src) ||
	    rte_le_to_cpu_32(cmd->num_sge) != 1 ||
	    (cmd->send_flags & VRDMA_SEND_INLINE))
		goto fallback;

	raw_opcode = rte_le_to_cpu_32(cmd->opcode);
	if (raw_opcode == 0)
		vrdma_opcode = VRDMA_WR_RDMA_WRITE;
	else if (raw_opcode == 4)
		vrdma_opcode = VRDMA_WR_RDMA_READ;
	else
		goto fallback;

	src = (struct virtio_rdma_sge *)((uint8_t *)buf + sizeof(*cmd));
	sgl[0].addr = src->addr;
	sgl[0].length = src->length;
	sgl[0].lkey = src->lkey;
	*num_sge = 1;

	rc = vrdma_send_wqe_finish(dev, qp, buf, len, 1,
				   sizeof(*cmd) + sizeof(*src),
				   sizeof(struct vrdma_cmd_post_send) +
				   sizeof(struct vrdma_sge),
				   false, sgl, num_sge, 0,
				   rte_le_to_cpu_64(cmd->wr_id),
				   vrdma_opcode, false);
	if (rc != VRDMA_WQE_PARSE_OK)
		return rc;

	*opcode = vrdma_opcode;
	*send_flags = cmd->send_flags;
	*wr_id = rte_le_to_cpu_64(cmd->wr_id);
	*imm_data = 0;
	*inv_rkey = 0;
	u->rdma.remote_addr = cmd->wr.rdma.remote_addr;
	u->rdma.rkey = cmd->wr.rdma.rkey;
	vrdma_profile_add(VRDMA_DATA_PROF_SQ_FAST_PARSE_WQE, prof_start,
			  sizeof(*cmd) + sizeof(*src));
	return VRDMA_WQE_PARSE_OK;

fallback:
	vrdma_profile_add(VRDMA_DATA_PROF_SQ_FAST_PARSE_WQE, prof_start, 0);
	return VRDMA_WQE_PARSE_FALLBACK;
}

static int
vrdma_parse_send_wqe(struct vrdma_dev *dev, struct vrdma_qp *qp,
		      void *buf, uint32_t len, struct vrdma_sge *sgl,
		      uint32_t *num_sge, uint32_t *opcode, uint32_t *send_flags,
		      uint64_t *wr_id, uint32_t *imm_data, uint32_t *inv_rkey,
		      uint8_t *inline_buf, uint32_t *inline_len,
		      union vrdma_wr_union *u)
{
	uint8_t snapshot[VRDMA_WQE_SNAPSHOT_MAX];
	uint32_t nsge;
	uint32_t expected_user;
	uint32_t expected_kernel;
	bool is_kernel;
	bool abi_unknown;
	int snap_rc;
	int rc;

	if (inline_len)
		*inline_len = 0;

	snap_rc = vrdma_wqe_snapshot_if_stable(buf, len, snapshot,
					       sizeof(snapshot));
	if (snap_rc != VRDMA_WQE_PARSE_OK)
		return snap_rc;
	buf = snapshot;

	if (len < sizeof(struct virtio_rdma_cmd_post_send))
		return -1;

	rc = vrdma_parse_user_rc_rdma_fast_wqe(dev, qp, buf, len, sgl,
					       num_sge, opcode, send_flags,
					       wr_id, imm_data, inv_rkey, u);
	if (rc == VRDMA_WQE_PARSE_OK)
		return rc;
	if (rc != VRDMA_WQE_PARSE_FALLBACK)
		return rc;

	nsge = rte_le_to_cpu_32(*(uint32_t *)buf);
	expected_user = sizeof(struct virtio_rdma_cmd_post_send) +
			nsge * sizeof(struct virtio_rdma_sge);
	expected_kernel = sizeof(struct vrdma_cmd_post_send) +
			nsge * sizeof(struct vrdma_sge);
	is_kernel = vrdma_wqe_is_kernel_abi(qp, len, expected_user,
					    expected_kernel);
	abi_unknown = qp && qp->abi == VRDMA_QP_ABI_UNKNOWN;

	if (is_kernel) {
		rc = vrdma_parse_kernel_send_wqe(dev, qp, buf, len, nsge, sgl,
						 num_sge, opcode, send_flags,
						 wr_id, imm_data, inv_rkey,
						 inline_buf, inline_len, u,
						 abi_unknown);
	} else {
		rc = vrdma_parse_user_send_wqe(dev, qp, buf, len, nsge, sgl,
					       num_sge, opcode, send_flags,
					       wr_id, imm_data, inv_rkey,
					       inline_buf, inline_len, u,
					       abi_unknown);
	}
	if (rc != VRDMA_WQE_PARSE_OK)
		return rc;

	/* Inline paths already finalized ABI and must not be deferred,
	 * including zero-length inline sends (inline_len == 0). */
	if (*send_flags & VRDMA_SEND_INLINE)
		return VRDMA_WQE_PARSE_OK;

	return vrdma_send_wqe_finish(dev, qp, buf, len, nsge, expected_user,
				     expected_kernel, is_kernel, sgl, num_sge,
				     inline_len ? *inline_len : 0, *wr_id,
				     *opcode, abi_unknown);
}

static int
vrdma_parse_kernel_recv_wqe(struct vrdma_dev *dev, void *buf, uint32_t len,
			    uint32_t nsge, struct vrdma_rq_entry *ent)
{
	struct vrdma_cmd_post_recv *cmd = buf;
	struct vrdma_sge *sgl = NULL;
	uint64_t map_len = 0;

	ent->wr_id = rte_le_to_cpu_64(cmd->wr_id);
	ent->num_sge = nsge;
	if (ent->num_sge > VRDMA_MAX_SGE)
		return VRDMA_WQE_PARSE_ERR;
	if (len >= sizeof(*cmd) + nsge * sizeof(struct vrdma_sge))
		sgl = (struct vrdma_sge *)((uint8_t *)buf + sizeof(*cmd));
	else if (cmd->sge_list) {
		map_len = nsge * sizeof(struct vrdma_sge);
		sgl = vrdma_gpa_to_hva(dev, (uint64_t)(uintptr_t)cmd->sge_list,
				       &map_len);
	}
	if (!sgl)
		return VRDMA_WQE_PARSE_ERR;
	memcpy(ent->sge, sgl, nsge * sizeof(struct vrdma_sge));
	return VRDMA_WQE_PARSE_OK;
}

static int
vrdma_parse_user_recv_wqe(void *buf, uint32_t len, uint32_t nsge,
			  struct vrdma_rq_entry *ent)
{
	struct virtio_rdma_cmd_post_recv *cmd = buf;
	struct vrdma_sge *sgl;

	ent->wr_id = rte_le_to_cpu_64(cmd->wr_id);
	ent->num_sge = nsge;
	if (ent->num_sge > VRDMA_MAX_SGE)
		return VRDMA_WQE_PARSE_ERR;
	if (len < sizeof(*cmd) + nsge * sizeof(struct virtio_rdma_sge))
		return VRDMA_WQE_PARSE_ERR;
	sgl = (struct vrdma_sge *)((uint8_t *)buf + sizeof(*cmd));
	memcpy(ent->sge, sgl, nsge * sizeof(struct virtio_rdma_sge));
	return VRDMA_WQE_PARSE_OK;
}

static int
vrdma_recv_wqe_finish(struct vrdma_dev *dev, struct vrdma_qp *qp,
		      void *buf, uint32_t len, uint32_t nsge,
		      uint32_t expected_user, uint32_t expected_kernel,
		      bool is_kernel, struct vrdma_rq_entry *ent,
		      bool abi_unknown)
{
	if (ent->num_sge > 0) {
		const struct vrdma_sge *s = &ent->sge[0];

		VRDMA_DATA_PATH_LOG(
			"RQ parse qpn=%u abi=%s len=%u wr_id=0x%llx num_sge=%u sge0_addr=0x%llx sge0_len=%u sge0_lkey=0x%x\n",
			qp ? qp->qpn : UINT32_MAX,
			is_kernel ? "kernel" : "user",
			len, (unsigned long long)ent->wr_id, ent->num_sge,
			(unsigned long long)s->addr, s->length, s->lkey);
	}

	if (qp && qp->qpn != 0) {
		if (ent->num_sge == 0)
			return VRDMA_WQE_PARSE_DEFER;
		if (!vrdma_sge_list_ready(dev, ent->sge, ent->num_sge))
			return VRDMA_WQE_PARSE_DEFER;
	}

	if (ent->num_sge == 0) {
		char bytes_buf[3 * 16 + 8];
		bool zeroed = vrdma_bytes_all_zero(buf, len, 16);

		if (zeroed)
			return VRDMA_WQE_PARSE_DEFER;

		vrdma_format_bytes16(buf, len, bytes_buf, sizeof(bytes_buf));
		RTE_LOG(WARNING, VRDMA_DATA,
			"RQ suspicious WQE qpn=%u abi=%s len=%u nsge=%u expected_user=%u expected_kernel=%u wr_id=0x%llx num_sge=%u zeroed=%d bytes=%s\n",
			qp ? qp->qpn : UINT32_MAX,
			is_kernel ? "kernel" : "user",
			len, nsge, expected_user, expected_kernel,
			(unsigned long long)ent->wr_id, ent->num_sge, zeroed,
			bytes_buf);
	}
	vrdma_wqe_note_abi(qp, is_kernel, abi_unknown);
	return VRDMA_WQE_PARSE_OK;
}

static int
vrdma_parse_recv_wqe(struct vrdma_dev *dev, struct vrdma_qp *qp,
		      void *buf, uint32_t len, struct vrdma_rq_entry *ent)
{
	uint8_t snapshot[VRDMA_WQE_SNAPSHOT_MAX];
	uint32_t nsge;
	uint32_t expected_user;
	uint32_t expected_kernel;
	bool is_kernel;
	bool abi_unknown;
	int snap_rc;
	int rc;

	snap_rc = vrdma_wqe_snapshot_if_stable(buf, len, snapshot,
					       sizeof(snapshot));
	if (snap_rc != VRDMA_WQE_PARSE_OK)
		return snap_rc;
	buf = snapshot;

	if (len < sizeof(struct virtio_rdma_cmd_post_recv))
		return VRDMA_WQE_PARSE_ERR;

	is_kernel = vrdma_detect_recv_abi(qp, buf, len, &nsge,
					  &expected_user, &expected_kernel);
	abi_unknown = qp && qp->abi == VRDMA_QP_ABI_UNKNOWN;

	if (is_kernel)
		rc = vrdma_parse_kernel_recv_wqe(dev, buf, len, nsge, ent);
	else
		rc = vrdma_parse_user_recv_wqe(buf, len, nsge, ent);
	if (rc != VRDMA_WQE_PARSE_OK)
		return rc;

	return vrdma_recv_wqe_finish(dev, qp, buf, len, nsge, expected_user,
				     expected_kernel, is_kernel, ent,
				     abi_unknown);
}

static void
vrdma_build_cqe(struct vrdma_cqe *cqe, uint64_t wr_id, uint32_t opcode,
		 uint32_t byte_len, uint32_t qp_num, uint32_t src_qp,
		 uint32_t wc_flags, uint32_t imm_data, uint32_t inv_rkey,
		 uint32_t status)
{
	memset(cqe, 0, sizeof(*cqe));
	cqe->wr_id = wr_id;
	cqe->status = status;
	cqe->opcode = opcode;
	cqe->byte_len = byte_len;
	cqe->qp_num = qp_num;
	cqe->src_qp = src_qp;
	cqe->wc_flags = wc_flags;
	if (wc_flags & VRDMA_WC_WITH_IMM)
		cqe->ex.imm_data = imm_data;
	if (wc_flags & VRDMA_WC_WITH_INV)
		cqe->ex.invalidate_rkey = inv_rkey;
	cqe->port_num = 1;
}

static bool
vrdma_qp_can_send(struct vrdma_qp *qp)
{
	if (!qp)
		return false;
	if (qp->attr.qp_state == VRDMA_QPS_ERR ||
	    qp->attr.qp_state == VRDMA_QPS_RESET)
		return false;
	if (qp->type == VRDMA_QPT_RC)
		return qp->attr.qp_state == VRDMA_QPS_RTS;
	return qp->attr.qp_state >= VRDMA_QPS_RTS;
}

static bool
vrdma_should_signal(struct vrdma_qp *qp, uint32_t send_flags)
{
	if (!qp)
		return true;
	if (qp->sq_sig_type == VRDMA_SIGNAL_ALL_WR)
		return true;
	return (send_flags & VRDMA_SEND_SIGNALED) != 0;
}

static bool
vrdma_mr_access_ok(struct vrdma_mr *mr, uint32_t need)
{
	if (!mr)
		return false;
	if (mr->is_dma)
		return true;
	return (mr->access_flags & need) == need;
}

static bool
vrdma_remote_mr_access_ok(const struct vrdma_remote_mr *mr, uint32_t need)
{
	if (!mr)
		return false;
	if (mr->is_dma)
		return true;
	return (mr->access_flags & need) == need;
}

static void *
vrdma_remote_mr_contig_hva(int backend_id, const struct vrdma_remote_mr *mr,
			   uint64_t addr, uint32_t max_len,
			   uint32_t *chunk_len)
{
	const struct vrdma_mem_table *mem;
	uint64_t offset;
	uint64_t page_idx;
	uint64_t page_off;
	uint64_t gpa;
	uint64_t len64;
	uint64_t mr_end;
	uint32_t len;
	void *hva;

	if (chunk_len)
		*chunk_len = 0;
	if (!mr || max_len == 0)
		return NULL;

	mem = vrdma_fabric_get_remote_mem(backend_id);
	if (!mem)
		return NULL;

	if (mr->is_dma) {
		len64 = max_len;
		hva = vrdma_mem_to_hva(mem, addr, &len64);
		if (!hva || len64 == 0)
			return NULL;
		if (len64 > max_len)
			len64 = max_len;
		if (chunk_len)
			*chunk_len = (uint32_t)len64;
		return hva;
	}

	mr_end = mr->iova + mr->length;
	if (mr_end < mr->iova)
		return NULL;
	if (!mr->pages || mr->npages == 0 || addr < mr->iova || addr >= mr_end)
		return NULL;
	if ((uint64_t)max_len > mr_end - addr)
		max_len = (uint32_t)(mr_end - addr);
	if (!max_len)
		return NULL;

	offset = addr - mr->iova;
	/* Same unaligned-iova rule as above: derive both from addr. */
	page_idx = (addr - (mr->iova & ~(uint64_t)(VRDMA_PAGE_SIZE - 1))) >>
		   VRDMA_PAGE_SHIFT;
	page_off = addr & (VRDMA_PAGE_SIZE - 1);
	if (page_idx >= mr->npages)
		return NULL;

	gpa = mr->pages[page_idx] + page_off;
	len = vrdma_page_limited_len(addr, max_len);
	while (len < max_len) {
		uint64_t next_idx = page_idx + ((page_off + len) >> VRDMA_PAGE_SHIFT);
		uint32_t add;

		if (next_idx >= mr->npages)
			break;
		if (mr->pages[next_idx] != mr->pages[next_idx - 1] + VRDMA_PAGE_SIZE)
			break;

		add = max_len - len;
		if (add > VRDMA_PAGE_SIZE)
			add = VRDMA_PAGE_SIZE;
		len += add;
	}

	len64 = len;
	hva = vrdma_mem_to_hva(mem, gpa, &len64);
	if (!hva || len64 == 0)
		return NULL;
	if (len64 > len)
		len64 = len;
	if (chunk_len)
		*chunk_len = (uint32_t)len64;
	return hva;
}

static void *
vrdma_remote_mr_to_hva(int backend_id, const struct vrdma_remote_mr *mr,
		       uint64_t addr, uint32_t length)
{
	uint32_t len = 0;
	void *hva;

	hva = vrdma_remote_mr_contig_hva(backend_id, mr, addr, length, &len);
	return hva && len >= length ? hva : NULL;
}

static uint32_t
vrdma_copy_buf_to_remote_mr(int backend_id, const struct vrdma_remote_mr *mr,
			    uint64_t remote_addr, const void *src,
			    uint32_t src_len)
{
	uint32_t copied = 0;
	uint64_t raddr = remote_addr;
	const uint8_t *in = src;

	while (copied < src_len) {
		uint32_t chunk = src_len - copied;
		uint32_t chunk_len = 0;
		void *dst_hva;

		dst_hva = vrdma_remote_mr_contig_hva(backend_id, mr, raddr,
						     chunk, &chunk_len);
		if (!dst_hva || !chunk_len)
			break;
		memcpy(dst_hva, in + copied, chunk_len);
		copied += chunk_len;
		raddr += chunk_len;
	}

	return copied;
}

static uint32_t
vrdma_copy_to_remote_mr(struct vrdma_dev *local_dev,
			const struct vrdma_sge *local, uint32_t local_n,
			int backend_id, const struct vrdma_remote_mr *mr,
			uint64_t remote_addr)
{
	uint32_t li = 0;
	uint32_t loff = 0;
	uint32_t copied = 0;
	uint64_t raddr = remote_addr;

	while (li < local_n) {
		const struct vrdma_sge *ls = &local[li];
		struct vrdma_mr *lmr = vrdma_find_mr_by_lkey(local_dev, ls->lkey);
		uint32_t lrem = ls->length - loff;
		uint32_t len;
		uint32_t src_len = 0;
		uint32_t dst_len = 0;
		void *src_hva;
		void *dst_hva;

		if (!lmr)
			break;

		len = lrem;
		if (!len)
			break;
		src_hva = vrdma_mr_contig_hva(local_dev, lmr, ls->addr + loff,
					       len, &src_len);
		if (src_len < len)
			len = src_len;
		dst_hva = vrdma_remote_mr_contig_hva(backend_id, mr, raddr,
						     len, &dst_len);
		if (dst_len < len)
			len = dst_len;
		if (!src_hva || !dst_hva)
			break;

		memcpy(dst_hva, src_hva, len);
		copied += len;
		raddr += len;
		loff += len;
		if (loff >= ls->length) {
			loff = 0;
			li++;
		}
	}

	return copied;
}

static uint32_t
vrdma_copy_from_remote_mr(int backend_id, const struct vrdma_remote_mr *mr,
			  uint64_t remote_addr, struct vrdma_dev *local_dev,
			  const struct vrdma_sge *local, uint32_t local_n)
{
	uint32_t li = 0;
	uint32_t loff = 0;
	uint32_t copied = 0;
	uint64_t raddr = remote_addr;

	while (li < local_n) {
		const struct vrdma_sge *ls = &local[li];
		struct vrdma_mr *lmr = vrdma_find_mr_by_lkey(local_dev, ls->lkey);
		uint32_t lrem = ls->length - loff;
		uint32_t len;
		uint32_t dst_len = 0;
		uint32_t src_len = 0;
		void *dst_hva;
		void *src_hva;

		if (!lmr)
			break;

		len = lrem;
		if (!len)
			break;
		dst_hva = vrdma_mr_contig_hva(local_dev, lmr, ls->addr + loff,
					       len, &dst_len);
		if (dst_len < len)
			len = dst_len;
		src_hva = vrdma_remote_mr_contig_hva(backend_id, mr, raddr,
						     len, &src_len);
		if (src_len < len)
			len = src_len;
		if (!dst_hva || !src_hva)
			break;

		memcpy(dst_hva, src_hva, len);
		copied += len;
		raddr += len;
		loff += len;
		if (loff >= ls->length) {
			loff = 0;
			li++;
		}
	}

	return copied;
}

static int
vrdma_get_dst_backend(struct vrdma_qp *qp, const union vrdma_wr_union *u,
		      uint32_t opcode)
{
	const uint8_t *gid;
	int backend_id;
	int backend_hint = -1;
	int local_backend;
	char gid_buf[40];
	uint32_t remote_qpn = UINT32_MAX;
	bool have_remote_qpn;
	bool cacheable;

	gid = vrdma_get_wr_dgid(qp, u, opcode);
	local_backend = vrdma_fabric_get_backend_id();
	have_remote_qpn = vrdma_get_wr_remote_qpn(qp, u, opcode, &remote_qpn);
	cacheable = qp && qp->type == VRDMA_QPT_RC && gid && have_remote_qpn &&
		    (opcode == VRDMA_WR_RDMA_WRITE ||
		     opcode == VRDMA_WR_RDMA_WRITE_WITH_IMM ||
		     opcode == VRDMA_WR_RDMA_READ ||
		     opcode == VRDMA_WR_ATOMIC_CMP_AND_SWP ||
		     opcode == VRDMA_WR_ATOMIC_FETCH_AND_ADD);

	if (cacheable && qp->route_cache_valid &&
	    qp->route_cache_remote_qpn == remote_qpn &&
	    memcmp(qp->route_cache_dgid, gid, sizeof(qp->route_cache_dgid)) == 0)
		return qp->route_cache_backend;

	if (!gid) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"route backend unresolved: local_backend=%d qpn=%u remote_qpn=%u opcode=%u reason=no-dgid\n",
			local_backend, qp ? qp->qpn : UINT32_MAX,
			have_remote_qpn ? remote_qpn : UINT32_MAX, opcode);
		return -1;
	}

	backend_id = vrdma_fabric_route_gid(gid, 16);
	if (backend_id < 0)
		backend_id = vrdma_lookup_remote_backend_by_qpn(qp, u, opcode);
	if (backend_id < 0) {
		if (have_remote_qpn)
			backend_hint = vrdma_fabric_lookup_remote_backend_hint(remote_qpn);
		vrdma_format_gid(gid, gid_buf, sizeof(gid_buf));
		RTE_LOG(WARNING, VRDMA_DATA,
			"route backend unresolved: local_backend=%d qpn=%u remote_qpn=%u qpn_hint=%d opcode=%u dgid=%s\n",
			local_backend, qp ? qp->qpn : UINT32_MAX,
			have_remote_qpn ? remote_qpn : UINT32_MAX,
			backend_hint, opcode, gid_buf);
		vrdma_fabric_request_sync("route-unresolved",
					  qp ? qp->qpn : UINT32_MAX,
					  have_remote_qpn ? remote_qpn : UINT32_MAX,
					  gid);
		if (cacheable)
			qp->route_cache_valid = false;
	} else if (cacheable) {
		qp->route_cache_valid = true;
		qp->route_cache_remote_qpn = remote_qpn;
		qp->route_cache_backend = backend_id;
		memcpy(qp->route_cache_dgid, gid, sizeof(qp->route_cache_dgid));
	}
	return backend_id;
}

static bool
vrdma_remote_mr_fast_path_allowed(int dst_backend)
{
	int gid_count;

	if (!vrdma_fabric_remote_mem_fast_path_capable())
		return false;

	/* backend + rkey is only unambiguous when the remote backend exposes a single gid/device. */
	gid_count = vrdma_fabric_backend_gid_count(dst_backend);
	return gid_count == 1;
}

static struct vrdma_pending_req *
vrdma_remote_wr_alloc_pending(struct vrdma_dev *dev, struct vrdma_qp *qp,
			      int dst_backend, uint32_t opcode, uint64_t wr_id,
			      uint32_t imm_data, uint32_t wc_flags,
			      bool needs_resp, bool send_cqe,
			      struct vrdma_sge *sgl, uint32_t num_sge)
{
	struct vrdma_pending_req *req;

	if (!needs_resp)
		return NULL;

	req = vrdma_pending_alloc();
	if (!req)
		return NULL;

	req->dev = dev;
	req->dst_backend = dst_backend;
	req->qpn = qp->qpn;
	req->qp_instance_id = qp->instance_id;
	req->timeout_ms = vrdma_pending_timeout_ms_for_opcode(opcode);
	req->timeout_tsc =
		vrdma_pending_timeout_deadline_tsc(req->timeout_ms);
	req->send_cqn = qp->send_cqn;
	req->opcode = opcode;
	req->wr_id = wr_id;
	req->imm_data = imm_data;
	req->wc_flags = wc_flags;
	req->byte_len = 0;
	req->send_cqe = send_cqe;

	if (opcode == VRDMA_WR_RDMA_READ ||
	    opcode == VRDMA_WR_ATOMIC_CMP_AND_SWP ||
	    opcode == VRDMA_WR_ATOMIC_FETCH_AND_ADD) {
		req->num_sge = num_sge;
		if (num_sge)
			memcpy(req->sge, sgl, num_sge * sizeof(struct vrdma_sge));
	}

	return req;
}

static void
vrdma_v2_deferred_read_free(struct vrdma_v2_deferred_read *entry)
{
	rte_free(entry);
}

static int
vrdma_remote_wr_prepare_data_payload(struct vrdma_dev *dev,
				     struct vrdma_pending_req *req,
				     struct vrdma_sge *sgl, uint32_t num_sge,
				     const uint8_t *inline_buf, uint32_t inline_len,
				     const uint8_t **payload,
				     struct iovec *payload_iov,
				     int *payload_iovcnt, uint32_t *payload_len,
				     uint32_t *expected_len)
{
	struct vrdma_mr *mr;
	uint64_t prof_start;
	uint32_t chunk_len;
	uint32_t total_len;
	void *hva;
	int ret = -1;

	prof_start = vrdma_profile_tsc();

	*expected_len = inline_len ? inline_len :
			vrdma_total_sge_len(sgl, num_sge);
	if (inline_len) {
		*payload = inline_buf;
		*payload_len = inline_len;
		*payload_iovcnt = 0;
	} else if (num_sge == 1) {
		total_len = *expected_len;
		if (total_len > VRDMA_FABRIC_MAX_DATA)
			goto out;
		mr = vrdma_find_mr_by_lkey(dev, sgl[0].lkey);
		if (!mr)
			goto out;
		hva = vrdma_mr_contig_hva(dev, mr, sgl[0].addr, total_len,
					  &chunk_len);
		if (hva && chunk_len >= total_len) {
			payload_iov[0].iov_base = hva;
			payload_iov[0].iov_len = total_len;
			*payload_iovcnt = 1;
		} else {
			*payload_iovcnt = vrdma_sgl_build_iov(dev, sgl, num_sge,
							      payload_iov,
							      VRDMA_FABRIC_IOV_MAX,
							      total_len);
			if (*payload_iovcnt < 0)
				goto out;
		}
		*payload_len = total_len;
		*payload = NULL;
	} else {
		total_len = *expected_len;
		if (total_len > VRDMA_FABRIC_MAX_DATA)
			goto out;
		*payload_iovcnt = vrdma_sgl_build_iov(dev, sgl, num_sge,
						      payload_iov,
						      VRDMA_FABRIC_IOV_MAX,
						      total_len);
		if (*payload_iovcnt < 0)
			goto out;
		*payload_len = total_len;
		*payload = NULL;
	}
	if (req)
		req->byte_len = *expected_len;
	ret = 0;
out:
	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_PAYLOAD_PREPARE,
			  prof_start, ret == 0 ? *payload_len : 0);
	return ret;
}

static int
vrdma_remote_wr_fill_msg(struct vrdma_qp *qp, union vrdma_wr_union *u,
			 uint32_t remote_qpn, uint32_t opcode,
			 uint64_t wr_id, uint32_t imm_data, uint32_t inv_rkey,
			 uint32_t send_flags, struct vrdma_fabric_wr_msg *wr,
			 struct vrdma_dev *dev, struct vrdma_pending_req *req,
			 struct vrdma_sge *sgl, uint32_t num_sge,
			 const uint8_t *inline_buf, uint32_t inline_len,
			 const uint8_t **payload, struct iovec *payload_iov,
			 int *payload_iovcnt, uint32_t *payload_len,
			 uint32_t *expected_len)
{
	const uint8_t *dgid;

	dgid = vrdma_get_wr_dgid(qp, u, opcode);
	if (dgid)
		memcpy(wr->dgid, dgid, sizeof(wr->dgid));

	wr->qpn = remote_qpn;
	wr->src_qpn = qp->qpn;
	wr->opcode = opcode;
	wr->send_flags = send_flags;
	wr->imm_data = imm_data;
	wr->inv_rkey = inv_rkey;
	wr->wr_id = wr_id;
	if (qp->type == VRDMA_QPT_UD)
		wr->qkey = rte_le_to_cpu_32(u->ud.remote_qkey);

	*payload = NULL;
	*payload_iovcnt = 0;
	*payload_len = 0;
	*expected_len = 0;

	switch (opcode) {
	case VRDMA_WR_SEND:
	case VRDMA_WR_SEND_WITH_IMM:
	case VRDMA_WR_SEND_WITH_INV:
	case VRDMA_WR_RDMA_WRITE:
	case VRDMA_WR_RDMA_WRITE_WITH_IMM:
		if (opcode == VRDMA_WR_RDMA_WRITE ||
		    opcode == VRDMA_WR_RDMA_WRITE_WITH_IMM) {
			wr->remote_addr = rte_le_to_cpu_64(u->rdma.remote_addr);
			wr->rkey = rte_le_to_cpu_32(u->rdma.rkey);
		}
		if (vrdma_remote_wr_prepare_data_payload(dev, req, sgl, num_sge,
							 inline_buf, inline_len,
							 payload, payload_iov,
							 payload_iovcnt,
							 payload_len,
							 expected_len) != 0)
			return -1;
		wr->data_len = *payload_len;
		break;
		case VRDMA_WR_RDMA_READ:
			wr->remote_addr = rte_le_to_cpu_64(u->rdma.remote_addr);
			wr->rkey = rte_le_to_cpu_32(u->rdma.rkey);
			wr->data_len = vrdma_total_sge_len(sgl, num_sge);
			*expected_len = wr->data_len;
			if (req)
				req->byte_len = wr->data_len;
			break;
	case VRDMA_WR_ATOMIC_CMP_AND_SWP:
	case VRDMA_WR_ATOMIC_FETCH_AND_ADD:
		wr->remote_addr = rte_le_to_cpu_64(u->atomic.remote_addr);
		wr->rkey = rte_le_to_cpu_32(u->atomic.rkey);
		wr->atomic_compare_add = rte_le_to_cpu_64(u->atomic.compare_add);
		wr->atomic_swap = rte_le_to_cpu_64(u->atomic.swap);
		wr->data_len = sizeof(uint64_t);
		*expected_len = sizeof(uint64_t);
		if (req)
			req->byte_len = sizeof(uint64_t);
		break;
	default:
		return -1;
	}

	return 0;
}

static int
vrdma_hybrid_set_pending_route(struct vrdma_pending_req *req,
			       uint32_t route_len)
{
	if (!req || !vrdma_runtime_is_hybrid())
		return 0;
	return vrdma_fabric_resolve_route(route_len, &req->fabric_route);
}

static int
vrdma_remote_wr_transmit(int dst_backend, struct vrdma_fabric_wr_msg *wr,
			 struct vrdma_dev *dev, struct vrdma_sge *sgl,
			 uint32_t num_sge, const uint8_t *payload,
			 struct iovec *payload_iov, int payload_iovcnt,
			 uint32_t payload_len, uint64_t req_id,
			 struct vrdma_pending_req *req)
{
	void *payload_buf = NULL;
	uint32_t copied_len;
	int ret;
	enum vrdma_fabric_backend_kind route = VRDMA_FABRIC_BACKEND_TCP;

	if (req && vrdma_runtime_is_hybrid())
		route = req->fabric_route;

	if (payload_iovcnt > 0) {
		if (vrdma_runtime_is_hybrid()) {
			ret = vrdma_fabric_send_wr_direct_routed(dst_backend, wr,
								 payload_iov,
								 payload_iovcnt,
								 payload_len,
								 req_id, route);
		} else {
			ret = vrdma_fabric_send_wr_direct(dst_backend, wr, payload_iov,
							  payload_iovcnt, payload_len,
							  req_id);
		}
		if (ret == -EOPNOTSUPP) {
			payload_buf = rte_malloc(NULL, payload_len, 0);
			if (!payload_buf) {
				if (req)
					vrdma_pending_remove(req_id);
				return -1;
			}
			copied_len = vrdma_copy_sgl_to_buf(dev, sgl, num_sge,
							   payload_buf,
							   payload_len);
			if (copied_len < payload_len) {
				rte_free(payload_buf);
				if (req)
					vrdma_pending_remove(req_id);
				return -1;
			}
			if (vrdma_runtime_is_hybrid()) {
				ret = vrdma_fabric_send_wr_routed(dst_backend, wr,
								  payload_buf,
								  payload_len,
								  req_id, route);
			} else {
				ret = vrdma_fabric_send_wr(dst_backend, wr, payload_buf,
							    payload_len, req_id);
			}
		}
	} else if (vrdma_runtime_is_hybrid()) {
		ret = vrdma_fabric_send_wr_routed(dst_backend, wr, payload,
						  payload_len, req_id, route);
	} else {
		ret = vrdma_fabric_send_wr(dst_backend, wr, payload,
					   payload_len, req_id);
	}

	if (payload_buf)
		rte_free(payload_buf);
	if (ret != 0 && ret != -EAGAIN) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"remote WR tx failed: dst_backend=%d dst_qpn=%u src_qpn=%u opcode=%u payload_len=%u req_id=%llu ret=%d\n",
			dst_backend, wr ? wr->qpn : UINT32_MAX,
			wr ? wr->src_qpn : UINT32_MAX,
			wr ? wr->opcode : UINT32_MAX, payload_len,
			(unsigned long long)req_id, ret);
	}
	if (ret != 0 && req)
		vrdma_pending_remove(req_id);
	return ret;
}

static void
vrdma_remote_wr_try_local_complete(struct vrdma_dev *dev, struct vrdma_qp *qp,
				   bool complete_local, uint64_t wr_id,
				   uint32_t opcode, uint32_t expected_len,
				   uint32_t send_flags, uint32_t wc_flags,
				   uint32_t imm_data,
				   struct vrdma_cqe *deferred_cqe,
				   bool *deferred_cqe_valid)
{
	struct vrdma_cqe cqe;

	if (!complete_local)
		return;

	vrdma_build_cqe(&cqe, wr_id, vrdma_wr_to_wc(opcode), expected_len,
			qp->qpn, 0, wc_flags, imm_data, 0, 0);
	if (deferred_cqe && deferred_cqe_valid) {
		*deferred_cqe = cqe;
		*deferred_cqe_valid = true;
	} else if (vrdma_cq_push(dev, qp->send_cqn, &cqe) != 0) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"local remote SEND/WRITE CQ push failed: qpn=%u cqn=%u wr_id=0x%llx opcode=%u byte_len=%u flags=0x%x\n",
			qp->qpn, qp->send_cqn, (unsigned long long)wr_id, opcode,
			expected_len, send_flags);
	}
}

static int
vrdma_submit_remote_wr(struct vrdma_dev *dev, struct vrdma_qp *qp,
		       int dst_backend, uint32_t remote_qpn,
		       struct vrdma_sge *sgl, uint32_t num_sge,
		       const uint8_t *inline_buf, uint32_t inline_len,
		       union vrdma_wr_union *u,
		       uint32_t opcode, uint64_t wr_id, uint32_t imm_data,
		       uint32_t inv_rkey, uint32_t send_flags, uint32_t wc_flags,
		       struct vrdma_cqe *deferred_cqe,
		       bool *deferred_cqe_valid)
{
	struct vrdma_pending_req *req;
	struct vrdma_fabric_wr_msg wr = {0};
	const uint8_t *payload = NULL;
	struct iovec payload_iov[VRDMA_FABRIC_IOV_MAX];
	int payload_iovcnt = 0;
	uint32_t payload_len = 0;
	uint32_t expected_len = 0;
	uint64_t req_id = 0;
	uint64_t prof_start;
	uint64_t step_start;
	bool complete_local;
	bool send_cqe;
	bool needs_resp;
	int ret;

	if (!dev || !qp || !u)
		return -1;

	if (deferred_cqe_valid)
		*deferred_cqe_valid = false;

	prof_start = vrdma_profile_tsc();
	step_start = vrdma_profile_tsc();
	send_cqe = vrdma_should_signal(qp, send_flags);
	needs_resp = vrdma_remote_wr_needs_resp(opcode);
	complete_local = send_cqe && !needs_resp &&
			 vrdma_remote_wr_can_complete_local(opcode);
	vrdma_profile_add(VRDMA_DATA_PROF_SUBMIT_REMOTE_FLAGS,
			   step_start, send_cqe ? 1 : 0);

	if (opcode == VRDMA_WR_RDMA_READ &&
	    vrdma_v2_read_should_backpressure(dev, qp)) {
		vrdma_profile_add(VRDMA_DATA_PROF_SUBMIT_REMOTE_WR,
				  prof_start, 0);
		return 1;
	}

	if (vrdma_runtime_is_v2() && needs_resp &&
	    (opcode == VRDMA_WR_RDMA_WRITE ||
	     opcode == VRDMA_WR_RDMA_WRITE_WITH_IMM)) {
		uint32_t est_len;

		est_len = vrdma_remote_wr_estimate_data_len(sgl, num_sge,
							    inline_len,
							    opcode);
		ret = vrdma_fabric_can_send_wr(opcode, est_len, needs_resp);
		if (ret == -EAGAIN) {
			vrdma_profile_add(VRDMA_DATA_PROF_SUBMIT_REMOTE_WR,
					  prof_start, 0);
			return 1;
		}
		if (ret != 0) {
			vrdma_profile_add(VRDMA_DATA_PROF_SUBMIT_REMOTE_WR,
					  prof_start, 0);
			return -1;
		}
	}

	step_start = vrdma_profile_tsc();
	req = vrdma_remote_wr_alloc_pending(dev, qp, dst_backend, opcode, wr_id,
					    imm_data, wc_flags, needs_resp,
					    send_cqe, sgl, num_sge);
	vrdma_profile_add(VRDMA_DATA_PROF_SUBMIT_REMOTE_ALLOC,
			   step_start, req ? 1 : 0);
	if (needs_resp && !req)
		return -1;

	step_start = vrdma_profile_tsc();
	if (vrdma_remote_wr_fill_msg(qp, u, remote_qpn, opcode, wr_id, imm_data,
				     inv_rkey, send_flags, &wr, dev, req, sgl,
				     num_sge, inline_buf, inline_len, &payload,
				     payload_iov, &payload_iovcnt, &payload_len,
				     &expected_len) != 0) {
		vrdma_profile_add(VRDMA_DATA_PROF_SUBMIT_REMOTE_FILL,
				   step_start, 0);
		if (req)
			vrdma_pending_free(req);
		return -1;
	}
	vrdma_profile_add(VRDMA_DATA_PROF_SUBMIT_REMOTE_FILL,
			   step_start, payload_len);

	if (req && vrdma_runtime_is_hybrid()) {
		uint32_t route_len = payload_len ? payload_len : expected_len;

		if (vrdma_hybrid_set_pending_route(req, route_len) != 0) {
			vrdma_pending_free(req);
			return -1;
		}
	}

	if (req) {
		step_start = vrdma_profile_tsc();
		req_id = vrdma_pending_add(req);
		vrdma_profile_add(VRDMA_DATA_PROF_SUBMIT_REMOTE_PENDING,
				   step_start, req_id ? 1 : 0);
		if (req_id == 0) {
			vrdma_pending_free(req);
			return -1;
		}
		if (vrdma_runtime_is_v2() && opcode == VRDMA_WR_RDMA_READ) {
			req->retry_wr = wr;
			req->retry_valid = true;
		}
		if (vrdma_runtime_is_v2() && opcode == VRDMA_WR_RDMA_READ &&
		    vrdma_log_first_then_pow2(&v2_read_submit_diag_count)) {
			RTE_LOG(WARNING, VRDMA_DATA,
				"V2 READ submit diag: count=%llu req_id=%llu dst_backend=%d qpn=%u remote_qpn=%u wr_id=0x%llx len=%u num_sge=%u send_cqe=%u\n",
				(unsigned long long)v2_read_submit_diag_count,
				(unsigned long long)req_id, dst_backend, qp->qpn,
				remote_qpn, (unsigned long long)wr_id,
				expected_len, num_sge, send_cqe ? 1 : 0);
		}
	}

	step_start = vrdma_profile_tsc();
	ret = vrdma_remote_wr_transmit(dst_backend, &wr, dev, sgl, num_sge,
				       payload, payload_iov, payload_iovcnt,
				       payload_len, req_id, req);
	vrdma_profile_add(VRDMA_DATA_PROF_SUBMIT_REMOTE_TX,
			   step_start, payload_len);
	if (ret != 0) {
		if (ret == -EAGAIN)
			return 1;
		return -1;
	}

	step_start = vrdma_profile_tsc();
	vrdma_remote_wr_try_local_complete(dev, qp, complete_local, wr_id, opcode,
					   expected_len, send_flags, wc_flags,
					   imm_data, deferred_cqe,
					   deferred_cqe_valid);
	vrdma_profile_add(VRDMA_DATA_PROF_SUBMIT_REMOTE_COMPLETE,
			   step_start, complete_local ? 1 : 0);
	vrdma_profile_add(VRDMA_DATA_PROF_SUBMIT_REMOTE_WR, prof_start,
			  payload_len);
	return 0;
}

/* Return: 0 ok, 1 defer, 2 remote completed (no local CQE), -1 error */
static int
vrdma_send_submit_remote(struct vrdma_dev *dev, struct vrdma_qp *qp,
			   int dst_backend, uint32_t remote_qpn,
			   struct vrdma_sge *sgl, uint32_t num_sge,
			   const uint8_t *inline_buf, uint32_t inline_len,
			   union vrdma_wr_union *u, uint32_t opcode,
			   uint64_t wr_id, uint32_t imm_data, uint32_t inv_rkey,
			   uint32_t send_flags, uint32_t send_wc_flags,
			   struct vrdma_cqe *deferred_cqe,
			   bool *deferred_cqe_valid)
{
	int ret;

	ret = vrdma_submit_remote_wr(dev, qp, dst_backend, remote_qpn,
				     sgl, num_sge, inline_buf, inline_len, u,
				     opcode, wr_id, imm_data, inv_rkey,
				     send_flags, send_wc_flags,
				     deferred_cqe, deferred_cqe_valid);
	if (ret > 0)
		return 1;
	if (ret < 0)
		return -1;
	return 2;
}

static void
vrdma_send_remote_qp_not_ready(struct vrdma_qp *qp, uint32_t remote_qpn,
			       int dst_backend, const uint8_t *dgid,
			       const char *reason)
{
	if ((qp->sq_debug_seen & 0x3ffU) == 0)
		RTE_LOG(WARNING, VRDMA_DATA,
			"%s remote qp not ready: qpn=%u remote_qpn=%u dst_backend=%d\n",
			reason, qp->qpn, remote_qpn, dst_backend);
	vrdma_fabric_request_sync(reason, qp->qpn, remote_qpn, dgid);
}

static uint32_t
vrdma_wr_to_wc(uint32_t opcode)
{
	switch (opcode) {
	case VRDMA_WR_RDMA_READ:
		return VRDMA_WC_RDMA_READ;
	case VRDMA_WR_RDMA_WRITE:
	case VRDMA_WR_RDMA_WRITE_WITH_IMM:
		return VRDMA_WC_RDMA_WRITE;
	case VRDMA_WR_ATOMIC_CMP_AND_SWP:
		return VRDMA_WC_COMP_SWAP;
	case VRDMA_WR_ATOMIC_FETCH_AND_ADD:
		return VRDMA_WC_FETCH_ADD;
	default:
		return VRDMA_WC_SEND;
	}
}

enum vrdma_send_result {
	VRDMA_SEND_RES_DONE,
	VRDMA_SEND_RES_DEFER,
	VRDMA_SEND_RES_REMOTE,
};

enum vrdma_sq_fast_result {
	VRDMA_SQ_FAST_FALLBACK = 0,
	VRDMA_SQ_FAST_DONE = 1,
	VRDMA_SQ_FAST_DEFER = 2,
};

struct vrdma_send_state {
	struct vrdma_dev *dev;
	struct vrdma_qp *qp;
	struct vrdma_sge *sgl;
	uint32_t num_sge;
	const uint8_t *inline_buf;
	uint32_t inline_len;
	union vrdma_wr_union *u;
	uint32_t opcode;
	uint64_t wr_id;
	uint32_t imm_data;
	uint32_t inv_rkey;
	uint32_t send_flags;
	struct vrdma_cqe *deferred_cqe;
	bool *deferred_cqe_valid;
	struct vrdma_cqe cqe;
	uint32_t byte_len;
	uint32_t recv_wc_flags;
	uint32_t send_wc_flags;
	uint32_t status;
	struct vrdma_fabric_peer *peer;
	bool lookup_peer_alloc;
	uint32_t expected_len;
	int dst_backend;
	bool is_remote;
	const uint8_t *dgid;
};

static int
vrdma_v2_deferred_read_enqueue(struct vrdma_send_state *st, uint32_t remote_qpn)
{
	struct vrdma_v2_deferred_read *entry;

	if (!vrdma_runtime_is_v2() || !st || !st->dev || !st->qp ||
	    !st->u || st->num_sge != 1 ||
	    deferred_read_count >= VRDMA_V2_DEFERRED_READ_MAX)
		return -1;

	entry = rte_zmalloc("vrdma_v2_deferred_read", sizeof(*entry), 0);
	if (!entry)
		return -1;

	entry->dev = st->dev;
	entry->qpn = st->qp->qpn;
	entry->qp_instance_id = st->qp->instance_id;
	entry->dst_backend = st->dst_backend;
	entry->remote_qpn = remote_qpn;
	entry->wr_id = st->wr_id;
	entry->send_flags = st->send_flags;
	entry->send_wc_flags = st->send_wc_flags;
	entry->sge = st->sgl[0];
	entry->u = *st->u;
	if (st->dgid) {
		memcpy(entry->dgid, st->dgid, sizeof(entry->dgid));
		entry->has_dgid = true;
	}

	if (deferred_read_tail)
		deferred_read_tail->next = entry;
	else
		deferred_read_head = entry;
	deferred_read_tail = entry;
	deferred_read_count++;

	if (vrdma_log_first_then_pow2(&deferred_read_enqueue_warn_count)) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"V2 READ deferred queued: count=%llu qpn=%u remote_qpn=%u dst_backend=%d pending=%u resp_ready=%u queued=%u\n",
			(unsigned long long)deferred_read_enqueue_warn_count,
			entry->qpn, entry->remote_qpn, entry->dst_backend,
			pending_req_active_count, pending_resp_ready_count,
			deferred_read_count);
	}

	return 0;
}

static bool
vrdma_v2_deferred_read_head_matches(struct vrdma_dev *dev, struct vrdma_qp *qp)
{
	return vrdma_runtime_is_v2() && deferred_read_head &&
	       deferred_read_head->dev == dev && deferred_read_head->qpn == qp->qpn;
}

static enum vrdma_send_result
vrdma_send_try_remote(struct vrdma_send_state *st, uint32_t remote_qpn,
		      const char *sync_reason)
{
	uint64_t prof_start;
	uint64_t step_start;
	int ret;

	prof_start = vrdma_profile_tsc();
	step_start = vrdma_profile_tsc();
	if (!vrdma_remote_qp_ready(remote_qpn, st->dst_backend)) {
		st->qp->route_cache_valid = false;
		vrdma_profile_add(VRDMA_DATA_PROF_SEND_REMOTE_READY,
				   step_start, 0);
		vrdma_send_remote_qp_not_ready(st->qp, remote_qpn,
					       st->dst_backend, st->dgid,
					       sync_reason);
		vrdma_profile_add(VRDMA_DATA_PROF_SEND_TRY_REMOTE,
				   prof_start, 0);
		return VRDMA_SEND_RES_DEFER;
	}
	vrdma_profile_add(VRDMA_DATA_PROF_SEND_REMOTE_READY, step_start, 1);

	step_start = vrdma_profile_tsc();
	ret = vrdma_send_submit_remote(st->dev, st->qp, st->dst_backend,
				       remote_qpn, st->sgl, st->num_sge,
				       st->inline_buf, st->inline_len, st->u,
				       st->opcode, st->wr_id, st->imm_data,
				       st->inv_rkey, st->send_flags,
				       st->send_wc_flags, st->deferred_cqe,
				       st->deferred_cqe_valid);
	vrdma_profile_add(VRDMA_DATA_PROF_SEND_SUBMIT_REMOTE,
			   step_start, ret == 2 ? 1 : 0);
	vrdma_profile_add(VRDMA_DATA_PROF_SEND_TRY_REMOTE, prof_start, 1);
	if (ret == 1)
		return VRDMA_SEND_RES_DEFER;
	if (ret < 0) {
		st->status = 1;
		return VRDMA_SEND_RES_DONE;
	}
	return VRDMA_SEND_RES_REMOTE;
}

static enum vrdma_send_result
vrdma_send_remote_write_fast_path(struct vrdma_send_state *st,
				  uint32_t remote_qpn)
{
	struct vrdma_pending_req *req = NULL;
	struct vrdma_fabric_wr_msg wr = {0};
	struct iovec payload_iov;
	struct vrdma_mr *mr;
	uint32_t payload_len;
	uint32_t chunk_len = 0;
	uint64_t req_id = 0;
	uint64_t prof_start;
	bool send_cqe;
	bool needs_resp;
	void *payload_hva;
	int ret;

	if (!st || st->qp->type != VRDMA_QPT_RC ||
	    st->opcode != VRDMA_WR_RDMA_WRITE || st->inline_len ||
	    st->num_sge != 1)
		return VRDMA_SEND_RES_DONE;

	prof_start = vrdma_profile_tsc();
	payload_len = st->sgl[0].length;
	if (!payload_len || payload_len > VRDMA_FABRIC_MAX_DATA)
		goto fallback;

	mr = vrdma_find_mr_by_lkey(st->dev, st->sgl[0].lkey);
	if (!mr)
		goto fallback;

	payload_hva = vrdma_mr_contig_hva(st->dev, mr, st->sgl[0].addr,
					  payload_len, &chunk_len);
	if (!payload_hva || chunk_len < payload_len)
		goto fallback;

	if (st->dgid)
		memcpy(wr.dgid, st->dgid, sizeof(wr.dgid));
	wr.qpn = remote_qpn;
	wr.src_qpn = st->qp->qpn;
	wr.opcode = st->opcode;
	wr.send_flags = st->send_flags;
	wr.wr_id = st->wr_id;
	wr.remote_addr = rte_le_to_cpu_64(st->u->rdma.remote_addr);
	wr.rkey = rte_le_to_cpu_32(st->u->rdma.rkey);
	wr.data_len = payload_len;

	send_cqe = vrdma_should_signal(st->qp, st->send_flags);
	needs_resp = vrdma_remote_wr_needs_resp(st->opcode);
	req = vrdma_remote_wr_alloc_pending(st->dev, st->qp, st->dst_backend,
					    st->opcode, st->wr_id,
					    st->imm_data, st->send_wc_flags,
					    needs_resp, send_cqe, st->sgl,
					    st->num_sge);
	if (needs_resp && !req)
		goto error;
	if (req) {
		req->byte_len = payload_len;
		req_id = vrdma_pending_add(req);
		if (!req_id) {
			vrdma_pending_free(req);
			goto error;
		}
		if (vrdma_hybrid_set_pending_route(req, payload_len) != 0) {
			vrdma_pending_remove(req_id);
			goto error;
		}
	}

	payload_iov.iov_base = payload_hva;
	payload_iov.iov_len = payload_len;
	ret = vrdma_remote_wr_transmit(st->dst_backend, &wr, st->dev,
				       st->sgl, st->num_sge, NULL,
				       &payload_iov, 1, payload_len, req_id,
				       req);
	if (ret != 0) {
		vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_WRITE_FAST_PATH,
				  prof_start, 0);
		if (ret == -EAGAIN)
			return VRDMA_SEND_RES_DEFER;
		st->status = 1;
		return VRDMA_SEND_RES_DONE;
	}

	vrdma_remote_wr_try_local_complete(st->dev, st->qp,
					   send_cqe && !needs_resp,
					   st->wr_id, st->opcode,
					   payload_len, st->send_flags,
					   st->send_wc_flags, st->imm_data,
					   st->deferred_cqe,
					   st->deferred_cqe_valid);
	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_WRITE_FAST_PATH, prof_start,
			  payload_len);
	return VRDMA_SEND_RES_REMOTE;

error:
	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_WRITE_FAST_PATH, prof_start, 0);
	st->status = 1;
	return VRDMA_SEND_RES_DONE;

fallback:
	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_WRITE_FAST_PATH, prof_start, 0);
	return VRDMA_SEND_RES_DONE;
}

static enum vrdma_send_result
vrdma_send_remote_read_fast_path(struct vrdma_send_state *st,
				 uint32_t remote_qpn)
{
	struct vrdma_pending_req *req;
	struct vrdma_fabric_wr_msg wr = {0};
	uint32_t payload_len;
	uint64_t req_id;
	uint64_t prof_start;
	int ret;

	if (!st || st->qp->type != VRDMA_QPT_RC ||
	    st->opcode != VRDMA_WR_RDMA_READ || st->inline_len ||
	    st->num_sge != 1)
		return VRDMA_SEND_RES_DONE;

	prof_start = vrdma_profile_tsc();
	payload_len = st->sgl[0].length;
	if (!payload_len || payload_len > VRDMA_FABRIC_MAX_DATA)
		goto fallback;
	if (vrdma_v2_read_should_backpressure(st->dev, st->qp)) {
		vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_READ_FAST_PATH,
				  prof_start, 0);
		if (vrdma_v2_deferred_read_enqueue(st, remote_qpn) == 0)
			return VRDMA_SEND_RES_REMOTE;
		return VRDMA_SEND_RES_DEFER;
	}

	req = vrdma_pending_alloc();
	if (!req)
		goto error;

	req->dev = st->dev;
	req->dst_backend = st->dst_backend;
	req->qpn = st->qp->qpn;
	req->qp_instance_id = st->qp->instance_id;
	req->timeout_ms = vrdma_pending_timeout_ms_for_opcode(st->opcode);
	req->timeout_tsc =
		vrdma_pending_timeout_deadline_tsc(req->timeout_ms);
	req->send_cqn = st->qp->send_cqn;
	req->opcode = st->opcode;
	req->wr_id = st->wr_id;
	req->wc_flags = st->send_wc_flags;
	req->byte_len = payload_len;
	req->num_sge = 1;
	req->sge[0] = st->sgl[0];
	req->send_cqe = vrdma_should_signal(st->qp, st->send_flags);

	req_id = vrdma_pending_add(req);
	if (!req_id) {
		vrdma_pending_free(req);
		goto error;
	}
	if (vrdma_hybrid_set_pending_route(req, payload_len) != 0) {
		vrdma_pending_remove(req_id);
		goto error;
	}

	if (st->dgid)
		memcpy(wr.dgid, st->dgid, sizeof(wr.dgid));
	wr.qpn = remote_qpn;
	wr.src_qpn = st->qp->qpn;
	wr.opcode = st->opcode;
	wr.send_flags = st->send_flags;
	wr.wr_id = st->wr_id;
	wr.remote_addr = rte_le_to_cpu_64(st->u->rdma.remote_addr);
	wr.rkey = rte_le_to_cpu_32(st->u->rdma.rkey);
	wr.data_len = payload_len;
	req->retry_wr = wr;
	req->retry_valid = true;

	ret = vrdma_remote_wr_transmit(st->dst_backend, &wr, st->dev,
				       st->sgl, st->num_sge, NULL, NULL, 0,
				       0, req_id, req);
	if (ret != 0) {
		vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_READ_FAST_PATH,
				  prof_start, 0);
		if (ret == -EAGAIN)
			return VRDMA_SEND_RES_DEFER;
		st->status = 1;
		return VRDMA_SEND_RES_DONE;
	}

	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_READ_FAST_PATH, prof_start,
			  payload_len);
	return VRDMA_SEND_RES_REMOTE;

error:
	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_READ_FAST_PATH, prof_start, 0);
	st->status = 1;
	return VRDMA_SEND_RES_DONE;

fallback:
	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_READ_FAST_PATH, prof_start, 0);
	return VRDMA_SEND_RES_DONE;
}

static enum vrdma_sq_fast_result
vrdma_try_sq_remote_write_fast(struct vrdma_dev *dev, struct vrdma_qp *qp,
			       struct vrdma_sge *sgl, uint32_t num_sge,
			       const uint8_t *inline_buf, uint32_t inline_len,
			       union vrdma_wr_union *u, uint32_t opcode,
			       uint64_t wr_id, uint32_t imm_data,
			       uint32_t send_flags,
			       struct vrdma_cqe *deferred_cqe,
			       bool *deferred_cqe_valid)
{
	struct vrdma_send_state st = {
		.dev = dev,
		.qp = qp,
		.sgl = sgl,
		.num_sge = num_sge,
		.inline_buf = inline_buf,
		.inline_len = inline_len,
		.u = u,
		.opcode = opcode,
		.wr_id = wr_id,
		.imm_data = imm_data,
		.send_flags = send_flags,
		.deferred_cqe = deferred_cqe,
		.deferred_cqe_valid = deferred_cqe_valid,
	};
	enum vrdma_send_result res;
	uint32_t remote_qpn;
	int local_backend;

	if (deferred_cqe_valid)
		*deferred_cqe_valid = false;

	if (!dev || !qp || !u || opcode != VRDMA_WR_RDMA_WRITE ||
	    qp->type != VRDMA_QPT_RC || inline_len || num_sge != 1)
		return VRDMA_SQ_FAST_FALLBACK;
	if (!vrdma_qp_can_send(qp))
		return VRDMA_SQ_FAST_FALLBACK;

	st.dgid = vrdma_get_wr_dgid(qp, u, opcode);
	if (!st.dgid)
		return VRDMA_SQ_FAST_FALLBACK;

	local_backend = vrdma_fabric_get_backend_id();
	st.dst_backend = vrdma_get_dst_backend(qp, u, opcode);
	if (st.dst_backend < 0)
		st.dst_backend = local_backend;
	if (st.dst_backend < 0 || local_backend < 0 ||
	    st.dst_backend == local_backend)
		return VRDMA_SQ_FAST_FALLBACK;
	st.is_remote = true;

	remote_qpn = qp->attr.dest_qp_num;
	if (!vrdma_remote_qp_ready(remote_qpn, st.dst_backend)) {
		qp->route_cache_valid = false;
		vrdma_send_remote_qp_not_ready(qp, remote_qpn, st.dst_backend,
					       st.dgid,
					       "write-fast-remote-qp-not-ready");
		return VRDMA_SQ_FAST_DEFER;
	}

	res = vrdma_send_remote_write_fast_path(&st, remote_qpn);
	if (res == VRDMA_SEND_RES_REMOTE)
		return VRDMA_SQ_FAST_DONE;
	if (res == VRDMA_SEND_RES_DEFER)
		return VRDMA_SQ_FAST_DEFER;
	if (!st.status)
		return VRDMA_SQ_FAST_FALLBACK;

	if (vrdma_should_signal(qp, send_flags)) {
		struct vrdma_cqe cqe;

		vrdma_build_cqe(&cqe, wr_id, vrdma_wr_to_wc(opcode),
				st.byte_len, qp->qpn, 0, st.send_wc_flags,
				imm_data, 0, st.status);
		if (deferred_cqe && deferred_cqe_valid) {
			*deferred_cqe = cqe;
			*deferred_cqe_valid = true;
		}
	}

	return VRDMA_SQ_FAST_DONE;
}

static enum vrdma_sq_fast_result
vrdma_try_sq_remote_read_fast(struct vrdma_dev *dev, struct vrdma_qp *qp,
			      struct vrdma_sge *sgl, uint32_t num_sge,
			      const uint8_t *inline_buf, uint32_t inline_len,
			      union vrdma_wr_union *u, uint32_t opcode,
			      uint64_t wr_id, uint32_t send_flags)
{
	struct vrdma_send_state st = {
		.dev = dev,
		.qp = qp,
		.sgl = sgl,
		.num_sge = num_sge,
		.inline_buf = inline_buf,
		.inline_len = inline_len,
		.u = u,
		.opcode = opcode,
		.wr_id = wr_id,
		.send_flags = send_flags,
	};
	enum vrdma_send_result res;
	uint32_t remote_qpn;
	int local_backend;
	bool force_defer;

	if (!dev || !qp || !u || opcode != VRDMA_WR_RDMA_READ ||
	    qp->type != VRDMA_QPT_RC || inline_len || num_sge != 1)
		return VRDMA_SQ_FAST_FALLBACK;
	if (!vrdma_qp_can_send(qp))
		return VRDMA_SQ_FAST_FALLBACK;

	st.dgid = vrdma_get_wr_dgid(qp, u, opcode);
	if (!st.dgid)
		return VRDMA_SQ_FAST_FALLBACK;

	local_backend = vrdma_fabric_get_backend_id();
	st.dst_backend = vrdma_get_dst_backend(qp, u, opcode);
	if (st.dst_backend < 0)
		st.dst_backend = local_backend;
	if (st.dst_backend < 0 || local_backend < 0 ||
	    st.dst_backend == local_backend)
		return VRDMA_SQ_FAST_FALLBACK;
	st.is_remote = true;
	force_defer = vrdma_v2_deferred_read_head_matches(dev, qp);

	remote_qpn = qp->attr.dest_qp_num;
	if (!vrdma_remote_qp_ready(remote_qpn, st.dst_backend)) {
		qp->route_cache_valid = false;
		vrdma_send_remote_qp_not_ready(qp, remote_qpn, st.dst_backend,
					       st.dgid,
					       "read-fast-remote-qp-not-ready");
		return VRDMA_SQ_FAST_DEFER;
	}
	if (force_defer) {
		if (vrdma_v2_deferred_read_enqueue(&st, remote_qpn) == 0)
			return VRDMA_SQ_FAST_DONE;
		return VRDMA_SQ_FAST_DEFER;
	}

	res = vrdma_send_remote_read_fast_path(&st, remote_qpn);
	if (res == VRDMA_SEND_RES_REMOTE)
		return VRDMA_SQ_FAST_DONE;
	if (res == VRDMA_SEND_RES_DEFER)
		return VRDMA_SQ_FAST_DEFER;
	return VRDMA_SQ_FAST_FALLBACK;
}

static int
vrdma_v2_deferred_read_drain(struct vrdma_dev *dev, struct vrdma_qp *qp)
{
	struct vrdma_v2_deferred_read *entry;
	int completed = 0;

	if (!vrdma_runtime_is_v2() || !dev || !qp)
		return 0;

	while (completed < (int)VRDMA_V2_DEFERRED_READ_DRAIN_BUDGET) {
		struct vrdma_pending_req *req;
		struct vrdma_fabric_wr_msg wr = {0};
		uint64_t req_id;
		int ret;

		entry = deferred_read_head;
		if (!entry)
			break;
		if (entry->dev != dev || entry->qpn != qp->qpn)
			break;
		if (qp->instance_id != entry->qp_instance_id) {
			deferred_read_head = entry->next;
			if (deferred_read_tail == entry)
				deferred_read_tail = NULL;
			deferred_read_count--;
			vrdma_v2_deferred_read_free(entry);
			completed++;
			continue;
		}
		if (vrdma_v2_read_should_backpressure(dev, qp))
			break;

		req = vrdma_pending_alloc();
		if (!req)
			break;

		req->dev = dev;
		req->dst_backend = entry->dst_backend;
		req->qpn = qp->qpn;
		req->qp_instance_id = qp->instance_id;
		req->timeout_ms =
			vrdma_pending_timeout_ms_for_opcode(VRDMA_WR_RDMA_READ);
		req->timeout_tsc =
			vrdma_pending_timeout_deadline_tsc(req->timeout_ms);
		req->send_cqn = qp->send_cqn;
		req->opcode = VRDMA_WR_RDMA_READ;
		req->wr_id = entry->wr_id;
		req->wc_flags = entry->send_wc_flags;
		req->byte_len = entry->sge.length;
		req->num_sge = 1;
		req->sge[0] = entry->sge;
		req->send_cqe = vrdma_should_signal(qp, entry->send_flags);

		req_id = vrdma_pending_add(req);
		if (!req_id) {
			vrdma_pending_free(req);
			break;
		}
		if (vrdma_hybrid_set_pending_route(req, entry->sge.length) != 0) {
			vrdma_pending_remove(req_id);
			break;
		}

		if (entry->has_dgid)
			memcpy(wr.dgid, entry->dgid, sizeof(wr.dgid));
		wr.qpn = entry->remote_qpn;
		wr.src_qpn = qp->qpn;
		wr.opcode = VRDMA_WR_RDMA_READ;
		wr.send_flags = entry->send_flags;
		wr.wr_id = entry->wr_id;
		wr.remote_addr = rte_le_to_cpu_64(entry->u.rdma.remote_addr);
			wr.rkey = rte_le_to_cpu_32(entry->u.rdma.rkey);
			wr.data_len = entry->sge.length;
			req->retry_wr = wr;
			req->retry_valid = true;

			ret = vrdma_remote_wr_transmit(entry->dst_backend, &wr, dev,
						       &entry->sge, 1, NULL, NULL, 0, 0,
					       req_id, req);
		if (ret != 0) {
			if (ret == -EAGAIN)
				break;
			vrdma_pending_remove(req_id);
		}

		deferred_read_head = entry->next;
		if (deferred_read_tail == entry)
			deferred_read_tail = NULL;
		deferred_read_count--;
		vrdma_v2_deferred_read_free(entry);
		completed++;
	}

	if (completed &&
	    vrdma_log_first_then_pow2(&deferred_read_drain_warn_count)) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"V2 READ deferred drained: count=%llu qpn=%u completed=%d queued=%u pending=%u resp_ready=%u\n",
			(unsigned long long)deferred_read_drain_warn_count,
			qp->qpn, completed, deferred_read_count,
			pending_req_active_count, pending_resp_ready_count);
	}

	return completed;
}

static bool
vrdma_send_remote_ready(struct vrdma_send_state *st, uint32_t remote_qpn,
			const char *sync_reason,
			enum vrdma_send_result *res_out)
{
	if (vrdma_remote_qp_ready(remote_qpn, st->dst_backend))
		return true;

	st->qp->route_cache_valid = false;
	vrdma_send_remote_qp_not_ready(st->qp, remote_qpn, st->dst_backend,
				       st->dgid, sync_reason);
	*res_out = VRDMA_SEND_RES_DEFER;
	return false;
}

static bool
vrdma_send_require_rc(struct vrdma_send_state *st)
{
	if (st->qp->type == VRDMA_QPT_RC)
		return true;

	st->status = 1;
	return false;
}

static struct vrdma_fabric_peer *
vrdma_send_lookup_local_peer(struct vrdma_send_state *st, uint32_t remote_qpn)
{
	st->peer = vrdma_lookup_peer_for_qp(st->dev, st->qp, st->u, st->opcode,
					    remote_qpn, &st->lookup_peer_alloc);
	if (!st->peer || !st->peer->dev) {
		st->status = 1;
		return NULL;
	}

	vrdma_log_local_route_once(st->lookup_peer_alloc ?
				   VRDMA_ROUTE_LOG_LOCAL_GID :
				   VRDMA_ROUTE_LOG_LOCAL_QPN_FALLBACK,
				   st->dev, st->qp->qpn, st->peer->dev,
				   remote_qpn, st->opcode, st->dgid);
	return st->peer;
}

static uint64_t
vrdma_atomic_run(uint64_t *ptr, uint32_t opcode, uint64_t cmp, uint64_t swp)
{
	uint64_t old;

	if (opcode == VRDMA_WR_ATOMIC_CMP_AND_SWP) {
		uint64_t expect = cmp;

		__atomic_compare_exchange_n(ptr, &expect, swp, false,
					    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
		old = expect;
	} else {
		old = __atomic_fetch_add(ptr, cmp, __ATOMIC_SEQ_CST);
	}
	return old;
}

static int
vrdma_atomic_store_to_sge0(struct vrdma_send_state *st, uint64_t old)
{
	struct vrdma_mr *lmr;
	uint64_t *dst;

	if (st->num_sge == 0)
		return 0;

	lmr = vrdma_find_mr_by_lkey(st->dev, st->sgl[0].lkey);
	dst = vrdma_mr_to_hva(st->dev, lmr, st->sgl[0].addr, sizeof(uint64_t));
	if (!dst)
		return -1;

	*dst = old;
	return 0;
}

static enum vrdma_send_result
vrdma_handle_send_message(struct vrdma_send_state *st)
{
	struct vrdma_qp *rqp;
	struct vrdma_rq_entry rqe;
	uint32_t remote_qpn;

	if (st->opcode == VRDMA_WR_SEND_WITH_IMM)
		st->recv_wc_flags |= VRDMA_WC_WITH_IMM;
	if (st->opcode == VRDMA_WR_SEND_WITH_INV)
		st->recv_wc_flags |= VRDMA_WC_WITH_INV;

	if (st->qp->type == VRDMA_QPT_UD)
		remote_qpn = rte_le_to_cpu_32(st->u->ud.remote_qpn);
	else
		remote_qpn = st->qp->attr.dest_qp_num;

	if (st->is_remote)
		return vrdma_send_try_remote(st, remote_qpn,
					     "send-remote-qp-not-ready");

	st->peer = vrdma_lookup_peer_for_qp(st->dev, st->qp, st->u, st->opcode,
					    remote_qpn, &st->lookup_peer_alloc);
	if (!st->peer || !st->peer->dev) {
		if ((st->qp->sq_debug_seen & 0x3ffU) == 0)
			RTE_LOG(WARNING, VRDMA_DATA,
				"SEND no peer dev: qpn=%u remote_qpn=%u\n",
				st->qp->qpn, remote_qpn);
		return VRDMA_SEND_RES_DEFER;
	}

	vrdma_log_local_route_once(st->lookup_peer_alloc ?
				   VRDMA_ROUTE_LOG_LOCAL_GID :
				   VRDMA_ROUTE_LOG_LOCAL_QPN_FALLBACK,
				   st->dev, st->qp->qpn, st->peer->dev,
				   remote_qpn, st->opcode, st->dgid);

	rqp = st->peer->dev->qps[remote_qpn];
	if (!rqp) {
		if ((st->qp->sq_debug_seen & 0x3ffU) == 0)
			RTE_LOG(WARNING, VRDMA_DATA,
				"SEND no rqp: qpn=%u remote_qpn=%u\n",
				st->qp->qpn, remote_qpn);
		return VRDMA_SEND_RES_DEFER;
	}

	if (vrdma_srq_consume(st->peer->dev, rqp, &rqe) != 0) {
		if ((st->qp->sq_debug_seen & 0x3ffU) == 0)
			RTE_LOG(WARNING, VRDMA_DATA,
				"SEND rq empty: qpn=%u remote_qpn=%u\n",
				st->qp->qpn, remote_qpn);
		return VRDMA_SEND_RES_DEFER;
	}

	if (st->inline_len) {
		st->expected_len = st->inline_len;
		st->byte_len = vrdma_copy_buf_to_sgl(st->peer->dev, rqe.sge,
						     rqe.num_sge, st->inline_buf,
						     st->inline_len);
	} else {
		st->expected_len = vrdma_total_sge_len(st->sgl, st->num_sge);
		st->byte_len = vrdma_copy_between_sgl(st->dev, st->sgl,
						      st->num_sge, st->peer->dev,
						      rqe.sge, rqe.num_sge);
	}

	if (st->byte_len < st->expected_len) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"SEND len mismatch: qpn=%u remote_qpn=%u opcode=%u inline_len=%u sq_num_sge=%u rq_num_sge=%u expected=%u copied=%u\n",
			st->qp->qpn, remote_qpn, st->opcode, st->inline_len,
			st->num_sge, rqe.num_sge, st->expected_len, st->byte_len);
		st->status = 1;
	}

	vrdma_build_cqe(&st->cqe, rqe.wr_id, VRDMA_WC_RECV, st->byte_len,
			remote_qpn, st->qp->qpn, st->recv_wc_flags,
			st->imm_data, st->inv_rkey, st->status);
	vrdma_cq_push(st->peer->dev, rqp->recv_cqn, &st->cqe);
	vrdma_release_lookup_peer(st->lookup_peer_alloc ? st->peer : NULL);
	st->lookup_peer_alloc = false;
	st->peer = NULL;
	return VRDMA_SEND_RES_DONE;
}

static enum vrdma_send_result
vrdma_handle_rdma_write(struct vrdma_send_state *st)
{
	struct vrdma_mr *rmr;
	const struct vrdma_remote_mr *rrmr;
	uint64_t remote_addr;

	if (!vrdma_send_require_rc(st))
		return VRDMA_SEND_RES_DONE;

	remote_addr = rte_le_to_cpu_64(st->u->rdma.remote_addr);
	if (st->is_remote) {
		enum vrdma_send_result res;

		if (!vrdma_send_remote_ready(st, st->qp->attr.dest_qp_num,
					     "write-remote-qp-not-ready", &res))
			return res;

		if (st->opcode == VRDMA_WR_RDMA_WRITE &&
		    vrdma_remote_mr_fast_path_allowed(st->dst_backend)) {
			rrmr = vrdma_fabric_get_remote_mr(st->dst_backend,
							  rte_le_to_cpu_32(st->u->rdma.rkey));
			if (vrdma_remote_mr_access_ok(rrmr, VRDMA_ACCESS_REMOTE_WRITE)) {
				if (st->inline_len) {
					st->expected_len = st->inline_len;
					st->byte_len = vrdma_copy_buf_to_remote_mr(
						st->dst_backend, rrmr, remote_addr,
						st->inline_buf, st->inline_len);
				} else {
					st->expected_len = vrdma_total_sge_len(st->sgl,
									       st->num_sge);
					st->byte_len = vrdma_copy_to_remote_mr(
						st->dev, st->sgl, st->num_sge,
						st->dst_backend, rrmr, remote_addr);
				}
				if (st->byte_len < st->expected_len) {
					RTE_LOG(WARNING, VRDMA_DATA,
						"RDMA_WRITE fast-remote len mismatch: qpn=%u dst_backend=%d expected=%u copied=%u rkey=0x%x remote_addr=0x%llx\n",
						st->qp->qpn, st->dst_backend,
						st->expected_len, st->byte_len,
						rte_le_to_cpu_32(st->u->rdma.rkey),
						(unsigned long long)remote_addr);
					st->status = 1;
				}
				return VRDMA_SEND_RES_DONE;
			}
		}
		if (st->opcode == VRDMA_WR_RDMA_WRITE) {
			res = vrdma_send_remote_write_fast_path(st,
							       st->qp->attr.dest_qp_num);
			if (res != VRDMA_SEND_RES_DONE || st->status)
				return res;
		}
		return vrdma_send_try_remote(st, st->qp->attr.dest_qp_num,
					     "write-remote-qp-not-ready");
	}

	if (!vrdma_send_lookup_local_peer(st, st->qp->attr.dest_qp_num))
		return VRDMA_SEND_RES_DONE;

	rmr = vrdma_find_mr_by_rkey(st->peer->dev,
				    rte_le_to_cpu_32(st->u->rdma.rkey));
	if (!vrdma_mr_access_ok(rmr, VRDMA_ACCESS_REMOTE_WRITE)) {
		st->status = 1;
		return VRDMA_SEND_RES_DONE;
	}

	if (st->inline_len) {
		st->expected_len = st->inline_len;
		st->byte_len = vrdma_copy_buf_to_remote(st->peer->dev, rmr,
						      remote_addr, st->inline_buf,
						      st->inline_len);
	} else {
		st->expected_len = vrdma_total_sge_len(st->sgl, st->num_sge);
		st->byte_len = vrdma_copy_to_remote(st->dev, st->sgl, st->num_sge,
						    st->peer->dev, rmr,
						    remote_addr);
	}

	if (st->byte_len < st->expected_len) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"RDMA_WRITE len mismatch: qpn=%u remote_qpn=%u expected=%u copied=%u rkey=0x%x remote_addr=0x%llx\n",
			st->qp->qpn, st->qp->attr.dest_qp_num, st->expected_len,
			st->byte_len, rte_le_to_cpu_32(st->u->rdma.rkey),
			(unsigned long long)remote_addr);
		st->status = 1;
	}

	if (st->opcode == VRDMA_WR_RDMA_WRITE_WITH_IMM) {
		struct vrdma_rq_entry rr;
		struct vrdma_qp *rq = st->peer->dev->qps[st->qp->attr.dest_qp_num];

		if (rq && vrdma_srq_consume(st->peer->dev, rq, &rr) == 0) {
			vrdma_build_cqe(&st->cqe, rr.wr_id,
					VRDMA_WC_RECV_RDMA_WITH_IMM, 0, rq->qpn,
					st->qp->qpn, VRDMA_WC_WITH_IMM,
					st->imm_data, 0, st->status);
			vrdma_cq_push(st->peer->dev, rq->recv_cqn, &st->cqe);
		}
	}

	vrdma_release_lookup_peer(st->lookup_peer_alloc ? st->peer : NULL);
	st->lookup_peer_alloc = false;
	st->peer = NULL;
	return VRDMA_SEND_RES_DONE;
}

static enum vrdma_send_result
vrdma_handle_rdma_read(struct vrdma_send_state *st)
{
	struct vrdma_mr *rmr;
	const struct vrdma_remote_mr *rrmr;
	uint64_t remote_addr;

	if (!vrdma_send_require_rc(st))
		return VRDMA_SEND_RES_DONE;

	remote_addr = rte_le_to_cpu_64(st->u->rdma.remote_addr);
	if (st->is_remote) {
		enum vrdma_send_result res;

		if (!vrdma_send_remote_ready(st, st->qp->attr.dest_qp_num,
					     "read-remote-qp-not-ready", &res))
			return res;

		if (vrdma_remote_mr_fast_path_allowed(st->dst_backend)) {
			rrmr = vrdma_fabric_get_remote_mr(st->dst_backend,
							  rte_le_to_cpu_32(st->u->rdma.rkey));
			if (vrdma_remote_mr_access_ok(rrmr, VRDMA_ACCESS_REMOTE_READ)) {
				st->expected_len = vrdma_total_sge_len(st->sgl,
								       st->num_sge);
				st->byte_len = vrdma_copy_from_remote_mr(
					st->dst_backend, rrmr, remote_addr,
					st->dev, st->sgl, st->num_sge);
				if (st->byte_len < st->expected_len) {
					RTE_LOG(WARNING, VRDMA_DATA,
						"RDMA_READ fast-remote len mismatch: qpn=%u dst_backend=%d expected=%u copied=%u rkey=0x%x remote_addr=0x%llx\n",
						st->qp->qpn, st->dst_backend,
						st->expected_len, st->byte_len,
						rte_le_to_cpu_32(st->u->rdma.rkey),
						(unsigned long long)remote_addr);
					st->status = 1;
				}
				return VRDMA_SEND_RES_DONE;
			}
		}
		return vrdma_send_try_remote(st, st->qp->attr.dest_qp_num,
					     "read-remote-qp-not-ready");
	}

	if (!vrdma_send_lookup_local_peer(st, st->qp->attr.dest_qp_num))
		return VRDMA_SEND_RES_DONE;

	rmr = vrdma_find_mr_by_rkey(st->peer->dev,
				    rte_le_to_cpu_32(st->u->rdma.rkey));
	if (!vrdma_mr_access_ok(rmr, VRDMA_ACCESS_REMOTE_READ)) {
		st->status = 1;
		return VRDMA_SEND_RES_DONE;
	}

	st->expected_len = vrdma_total_sge_len(st->sgl, st->num_sge);
	st->byte_len = vrdma_copy_from_remote(st->peer->dev, rmr, remote_addr,
					      st->dev, st->sgl, st->num_sge);
	if (st->byte_len < st->expected_len) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"RDMA_READ len mismatch: qpn=%u remote_qpn=%u expected=%u copied=%u rkey=0x%x remote_addr=0x%llx\n",
			st->qp->qpn, st->qp->attr.dest_qp_num, st->expected_len,
			st->byte_len, rte_le_to_cpu_32(st->u->rdma.rkey),
			(unsigned long long)remote_addr);
		st->status = 1;
	}

	vrdma_release_lookup_peer(st->lookup_peer_alloc ? st->peer : NULL);
	st->lookup_peer_alloc = false;
	st->peer = NULL;
	return VRDMA_SEND_RES_DONE;
}

static enum vrdma_send_result
vrdma_handle_atomic_op(struct vrdma_send_state *st)
{
	struct vrdma_mr *rmr;
	const struct vrdma_remote_mr *rrmr;
	uint64_t remote_addr;
	uint64_t *ptr;
	uint64_t old;
	uint64_t cmp;
	uint64_t swp;

	if (!vrdma_send_require_rc(st))
		return VRDMA_SEND_RES_DONE;

	remote_addr = rte_le_to_cpu_64(st->u->atomic.remote_addr);
	cmp = rte_le_to_cpu_64(st->u->atomic.compare_add);
	swp = rte_le_to_cpu_64(st->u->atomic.swap);

	if (st->is_remote) {
		enum vrdma_send_result res;

		if (!vrdma_send_remote_ready(st, st->qp->attr.dest_qp_num,
					     "atomic-remote-qp-not-ready", &res))
			return res;

		if (vrdma_remote_mr_fast_path_allowed(st->dst_backend)) {
			rrmr = vrdma_fabric_get_remote_mr(st->dst_backend,
							  rte_le_to_cpu_32(st->u->atomic.rkey));
			if (vrdma_remote_mr_access_ok(rrmr, VRDMA_ACCESS_REMOTE_ATOMIC)) {
				ptr = vrdma_remote_mr_to_hva(st->dst_backend, rrmr,
							     remote_addr,
							     sizeof(uint64_t));
				if (!ptr) {
					st->status = 1;
					return VRDMA_SEND_RES_DONE;
				}
				old = vrdma_atomic_run(ptr, st->opcode, cmp, swp);
				if (vrdma_atomic_store_to_sge0(st, old) != 0)
					st->status = 1;
				st->byte_len = sizeof(uint64_t);
				return VRDMA_SEND_RES_DONE;
			}
		}
		return vrdma_send_try_remote(st, st->qp->attr.dest_qp_num,
					     "atomic-remote-qp-not-ready");
	}

	if (!vrdma_send_lookup_local_peer(st, st->qp->attr.dest_qp_num))
		return VRDMA_SEND_RES_DONE;

	rmr = vrdma_find_mr_by_rkey(st->peer->dev,
				    rte_le_to_cpu_32(st->u->atomic.rkey));
	if (!vrdma_mr_access_ok(rmr, VRDMA_ACCESS_REMOTE_ATOMIC)) {
		st->status = 1;
		return VRDMA_SEND_RES_DONE;
	}

	ptr = vrdma_mr_to_hva(st->peer->dev, rmr, remote_addr, sizeof(uint64_t));
	if (!ptr) {
		st->status = 1;
		return VRDMA_SEND_RES_DONE;
	}

	old = vrdma_atomic_run(ptr, st->opcode, cmp, swp);
	if (vrdma_atomic_store_to_sge0(st, old) != 0)
		st->status = 1;
	st->byte_len = sizeof(uint64_t);

	vrdma_release_lookup_peer(st->lookup_peer_alloc ? st->peer : NULL);
	st->lookup_peer_alloc = false;
	st->peer = NULL;
	return VRDMA_SEND_RES_DONE;
}

static int
vrdma_handle_send(struct vrdma_dev *dev, struct vrdma_qp *qp,
		  struct vrdma_sge *sgl, uint32_t num_sge,
		  const uint8_t *inline_buf, uint32_t inline_len,
		  union vrdma_wr_union *u,
		  uint32_t opcode, uint64_t wr_id, uint32_t imm_data,
		  uint32_t inv_rkey, uint32_t send_flags,
		  struct vrdma_cqe *deferred_cqe,
		  bool *deferred_cqe_valid)
{
	struct vrdma_send_state st = {
		.dev = dev,
		.qp = qp,
		.sgl = sgl,
		.num_sge = num_sge,
		.inline_buf = inline_buf,
		.inline_len = inline_len,
		.u = u,
		.opcode = opcode,
		.wr_id = wr_id,
		.imm_data = imm_data,
		.inv_rkey = inv_rkey,
		.send_flags = send_flags,
		.deferred_cqe = deferred_cqe,
		.deferred_cqe_valid = deferred_cqe_valid,
	};
	enum vrdma_send_result res;
	uint64_t prof_start;
	uint64_t step_start;
	int local_backend;
	bool do_signal;

	if (!dev || !qp || !u)
		return -1;

	prof_start = vrdma_profile_tsc();
	step_start = vrdma_profile_tsc();
	if (deferred_cqe_valid)
		*deferred_cqe_valid = false;
	vrdma_profile_add(VRDMA_DATA_PROF_HANDLE_SEND_INIT,
			   step_start, opcode);

	step_start = vrdma_profile_tsc();
	local_backend = vrdma_fabric_get_backend_id();
	st.dst_backend = vrdma_get_dst_backend(qp, u, opcode);
	if (st.dst_backend < 0)
		st.dst_backend = local_backend;
	if (st.dst_backend >= 0 && local_backend >= 0 &&
	    st.dst_backend != local_backend)
		st.is_remote = true;

	do_signal = vrdma_should_signal(qp, send_flags);
	st.dgid = vrdma_get_wr_dgid(qp, u, opcode);
	vrdma_profile_add(VRDMA_DATA_PROF_HANDLE_SEND_ROUTE,
			   step_start, st.is_remote ? 1 : 0);
	if (!vrdma_qp_can_send(qp)) {
		st.status = 1;
		goto out_cqe;
	}

	step_start = vrdma_profile_tsc();
	switch (opcode) {
	case VRDMA_WR_SEND:
	case VRDMA_WR_SEND_WITH_IMM:
	case VRDMA_WR_SEND_WITH_INV:
		res = vrdma_handle_send_message(&st);
		break;
	case VRDMA_WR_RDMA_WRITE:
	case VRDMA_WR_RDMA_WRITE_WITH_IMM:
		res = vrdma_handle_rdma_write(&st);
		break;
	case VRDMA_WR_RDMA_READ:
		res = vrdma_handle_rdma_read(&st);
		break;
	case VRDMA_WR_ATOMIC_CMP_AND_SWP:
	case VRDMA_WR_ATOMIC_FETCH_AND_ADD:
		res = vrdma_handle_atomic_op(&st);
		break;
	default:
		st.status = 1;
		res = VRDMA_SEND_RES_DONE;
		break;
	}
	vrdma_profile_add(VRDMA_DATA_PROF_HANDLE_SEND_DISPATCH,
			   step_start, opcode);

	if (res == VRDMA_SEND_RES_DEFER)
		goto out_defer;
	if (res == VRDMA_SEND_RES_REMOTE) {
		vrdma_profile_add(VRDMA_DATA_PROF_HANDLE_SEND_RETURN,
				   prof_start, 0);
		return 0;
	}

out_cqe:
	step_start = vrdma_profile_tsc();
	vrdma_release_lookup_peer(st.lookup_peer_alloc ? st.peer : NULL);
	if (!do_signal) {
		vrdma_profile_add(VRDMA_DATA_PROF_HANDLE_SEND_RETURN,
				   prof_start, 0);
		return 0;
	}

	vrdma_build_cqe(&st.cqe, wr_id, vrdma_wr_to_wc(opcode), st.byte_len,
			qp->qpn, 0, st.send_wc_flags, imm_data, 0, st.status);
	if (deferred_cqe && deferred_cqe_valid) {
		*deferred_cqe = st.cqe;
		*deferred_cqe_valid = true;
		vrdma_profile_add(VRDMA_DATA_PROF_HANDLE_SEND_RETURN,
				   prof_start, 1);
		return 0;
	}
	if (vrdma_cq_push(dev, qp->send_cqn, &st.cqe) != 0) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"local send CQ push failed: qpn=%u cqn=%u wr_id=0x%llx opcode=%u status=%u byte_len=%u flags=0x%x\n",
			qp->qpn, qp->send_cqn, (unsigned long long)wr_id,
			opcode, st.status, st.byte_len, send_flags);
	}
	vrdma_profile_add(VRDMA_DATA_PROF_HANDLE_SEND_RETURN,
			   prof_start, 1);
	return 0;

out_defer:
	vrdma_release_lookup_peer(st.lookup_peer_alloc ? st.peer : NULL);
	vrdma_profile_add(VRDMA_DATA_PROF_HANDLE_SEND_RETURN,
			   prof_start, 0);
	return 1;
}

static int
vrdma_process_rq(struct vrdma_dev *dev, struct vrdma_qp *qp)
{
	struct vrdma_vq *vq;
	int processed = 0;

	if (!dev || !qp)
		return 0;
	if (qp->rq_vq >= VRDMA_MAX_VQS)
		return 0;
	vq = &dev->vqs[qp->rq_vq];
	if (vrdma_data_vq_ready_fast(vq)) {
		if (!vrdma_data_vq_has_avail_fast(vq))
			return 0;
	} else if (!vrdma_data_ensure_vq_ready(dev, qp->rq_vq, "RQ",
					      qp->qpn)) {
		return 0;
	}

	while (vrdma_data_vq_has_avail_fast(vq)) {
		struct vring_desc *chain[4];
		uint16_t desc_id;
		int chain_len;
		uint32_t len = 0;
		void *buf;
		struct vrdma_rq_entry ent;

		if (rq_full_mode == VRDMA_RQ_FULL_BACKPRESSURE &&
		    vrdma_rq_ring_full(&qp->rq_ring))
			break;

		desc_id = vrdma_vq_next_avail(vq);
		chain_len = vrdma_desc_chain(dev, vq, desc_id, chain, RTE_DIM(chain));
		if (chain_len <= 0) {
			vq->last_avail--;
			break;
		}
		buf = vrdma_map_desc(dev, chain[0], &len);
		if (!buf || len == 0) {
			vrdma_maybe_log_wqe_sample("RQ", qp, vq, desc_id, chain[0],
						   buf, len, true, "map_failed");
			vq->last_avail--;
			break;
		}
		vrdma_maybe_log_wqe_sample("RQ", qp, vq, desc_id, chain[0],
					   buf, len, false, "before_parse");
		{
			int parse_rc;
			bool stop_loop = false;

			parse_rc = vrdma_parse_recv_wqe(dev, qp, buf, len, &ent);
			switch (parse_rc) {
			case VRDMA_WQE_PARSE_OK: {
				bool suspicious = ent.wr_id == 0 || ent.num_sge == 0;

				vrdma_maybe_log_wqe_sample("RQ", qp, vq, desc_id, chain[0],
							   buf, len, suspicious,
							   suspicious ? "parsed_suspicious" : "parsed_ok");
				if (vrdma_rq_ring_push(&qp->rq_ring, &ent) != 0) {
					RTE_LOG(WARNING, VRDMA_DATA,
						"RQ ring full qpn=%u mode=%s\n",
						qp->qpn,
						rq_full_mode == VRDMA_RQ_FULL_BACKPRESSURE ?
						"backpressure" : "drop");
					if (rq_full_mode == VRDMA_RQ_FULL_BACKPRESSURE) {
						vq->last_avail--;
						stop_loop = true;
					}
				} else {
					VRDMA_DATA_PATH_LOG(
						"RQ push qpn=%u wr_id=0x%llx num_sge=%u count=%u\n",
						qp->qpn, (unsigned long long)ent.wr_id,
						ent.num_sge, qp->rq_ring.count);
				}
				break;
			}
			case VRDMA_WQE_PARSE_DEFER:
				vrdma_maybe_log_wqe_sample("RQ", qp, vq, desc_id, chain[0],
							   buf, len, false, "defer_zeroed");
				vq->last_avail--;
				stop_loop = true;
				break;
			default:
				vrdma_maybe_log_wqe_sample("RQ", qp, vq, desc_id, chain[0],
							   buf, len, true, "parse_failed");
				RTE_LOG(WARNING, VRDMA_DATA,
					"RQ parse failed qpn=%u len=%u\n", qp->qpn, len);
				vq->last_avail--;
				stop_loop = true;
				break;
			}
			if (stop_loop)
				break;
		}
		vrdma_vq_push_used(vq, desc_id, 0);
		processed++;
	}

	if (processed && !qp->is_user)
		rte_vhost_vring_call(dev->vid, qp->rq_vq);
	return processed;
}

static int
vrdma_process_sq(struct vrdma_dev *dev, struct vrdma_qp *qp)
{
	struct vrdma_vq *vq;
	uint64_t prof_start;
	uint64_t sq_used_pending = 0;
	uint64_t cq_used_pending = 0;
	uint32_t publish_batch;
	bool cq_notify_pending = false;
	bool fabric_flush_failed = false;
	bool fabric_tx_backpressure = false;
	bool sq_used_before_flush;
	int flush_rc;
	int processed = 0;

	if (!dev || !qp)
		return 0;
	if (qp->sq_vq >= VRDMA_MAX_VQS)
		return 0;
	vq = &dev->vqs[qp->sq_vq];
	if (vrdma_data_vq_ready_fast(vq)) {
		if (!vrdma_data_vq_has_avail_fast(vq))
			return 0;
	} else if (!vrdma_data_ensure_vq_ready(dev, qp->sq_vq, "SQ",
					      qp->qpn)) {
		return 0;
	}
	if (!vrdma_qp_can_send(qp))
		return 0;

	publish_batch = vrdma_used_publish_batch();
	sq_used_before_flush = vrdma_sq_used_before_flush();
	prof_start = vrdma_profile_tsc();
	while (vrdma_data_vq_has_avail_fast(vq)) {
		struct vring_desc *chain[4];
		uint64_t step_start;
		uint16_t desc_id = vrdma_vq_next_avail(vq);
		int chain_len;
		uint32_t len = 0;
		void *buf;
		struct vrdma_sge sgl[VRDMA_MAX_SGE];
		uint32_t num_sge = 0;
		uint32_t opcode = 0;
		uint32_t send_flags = 0;
		uint64_t wr_id = 0;
		uint32_t imm_data = 0;
		uint32_t inv_rkey = 0;
		uint8_t inline_buf[VRDMA_MAX_INLINE];
		uint32_t inline_len = 0;
		union vrdma_wr_union u;
		struct vrdma_cqe deferred_cqe;
		bool deferred_cqe_valid = false;
		bool cq_notify = false;

		step_start = vrdma_profile_tsc();
		chain_len = vrdma_desc_chain(dev, vq, desc_id, chain, RTE_DIM(chain));
		vrdma_profile_add(VRDMA_DATA_PROF_SQ_DESC_CHAIN, step_start,
				   chain_len > 0 ? (uint64_t)chain_len : 0);
		if (chain_len <= 0) {
			vq->last_avail--;
			break;
		}
		step_start = vrdma_profile_tsc();
		buf = vrdma_map_desc(dev, chain[0], &len);
		vrdma_profile_add(VRDMA_DATA_PROF_SQ_MAP_DESC, step_start, len);
		if (!buf || len == 0) {
			vrdma_maybe_log_wqe_sample("SQ", qp, vq, desc_id, chain[0],
						   buf, len, true, "map_failed");
			vq->last_avail--;
			break;
		}
		vrdma_maybe_log_wqe_sample("SQ", qp, vq, desc_id, chain[0],
					   buf, len, false, "before_parse");
		{
			int parse_rc;
			bool stop_loop = false;

			step_start = vrdma_profile_tsc();
			parse_rc = vrdma_parse_send_wqe(dev, qp, buf, len, sgl, &num_sge,
							&opcode, &send_flags, &wr_id,
							&imm_data, &inv_rkey,
							inline_buf, &inline_len, &u);
			vrdma_profile_add(VRDMA_DATA_PROF_SQ_PARSE_WQE,
					   step_start, len);
			switch (parse_rc) {
			case VRDMA_WQE_PARSE_OK: {
				bool suspicious = wr_id == 0 ||
					(num_sge == 0 && inline_len == 0);
				enum vrdma_sq_fast_result fast_rc;
				int send_rc;

				step_start = vrdma_profile_tsc();
				if (vrdma_v2_deferred_read_head_matches(dev, qp) &&
				    opcode != VRDMA_WR_RDMA_READ) {
					if (vrdma_log_first_then_pow2(
						    &deferred_read_sq_stop_warn_count)) {
						RTE_LOG(WARNING, VRDMA_DATA,
							"V2 READ deferred SQ stop: count=%llu qpn=%u opcode=%u queued=%u pending=%u resp_ready=%u\n",
							(unsigned long long)
								deferred_read_sq_stop_warn_count,
							qp->qpn, opcode,
							deferred_read_count,
							pending_req_active_count,
							pending_resp_ready_count);
					}
					vq->last_avail--;
					stop_loop = true;
					break;
				}
				if (opcode == VRDMA_WR_RDMA_READ) {
					bool deferred_head =
						vrdma_v2_deferred_read_head_matches(dev, qp);
					fast_rc = vrdma_try_sq_remote_read_fast(dev, qp,
										sgl, num_sge,
										inline_buf,
										inline_len,
										&u, opcode,
										wr_id,
										send_flags);
					if (deferred_head &&
					    fast_rc == VRDMA_SQ_FAST_DONE &&
					    vrdma_log_first_then_pow2(
						    &deferred_read_sq_absorb_warn_count)) {
						RTE_LOG(WARNING, VRDMA_DATA,
							"V2 READ deferred SQ absorb: count=%llu qpn=%u queued=%u pending=%u resp_ready=%u\n",
							(unsigned long long)
								deferred_read_sq_absorb_warn_count,
							qp->qpn, deferred_read_count,
							pending_req_active_count,
							pending_resp_ready_count);
					}
				} else {
					fast_rc = vrdma_try_sq_remote_write_fast(dev, qp,
										 sgl, num_sge,
										 inline_buf,
										 inline_len,
										 &u, opcode,
										 wr_id, imm_data,
										 send_flags,
										 &deferred_cqe,
										 &deferred_cqe_valid);
				}
				if (fast_rc == VRDMA_SQ_FAST_DONE) {
					send_rc = 0;
				} else if (fast_rc == VRDMA_SQ_FAST_DEFER) {
					send_rc = 1;
				} else {
					send_rc = vrdma_handle_send(dev, qp, sgl,
								    num_sge,
								    inline_buf,
								    inline_len, &u,
								    opcode, wr_id,
								    imm_data,
								    inv_rkey,
								    send_flags,
								    &deferred_cqe,
								    &deferred_cqe_valid);
				}
				vrdma_profile_add(VRDMA_DATA_PROF_SQ_HANDLE_SEND,
						   step_start, inline_len);
				if (send_rc > 0) {
					vrdma_maybe_log_wqe_sample("SQ", qp, vq,
								   desc_id, chain[0],
								   buf, len, false,
								   "defer_send_wait");
					vq->last_avail--;
					stop_loop = true;
					break;
				}
				vrdma_maybe_log_wqe_sample("SQ", qp, vq, desc_id, chain[0],
							   buf, len, suspicious,
							   suspicious ? "parsed_suspicious" : "parsed_ok");
				VRDMA_DATA_PATH_LOG(
					"SQ wqe qpn=%u opcode=%u wr_id=0x%llx num_sge=%u inline_len=%u flags=0x%x\n",
					qp->qpn, opcode, (unsigned long long)wr_id,
					num_sge, inline_len, send_flags);
				break;
			}
			case VRDMA_WQE_PARSE_DEFER:
				vrdma_maybe_log_wqe_sample("SQ", qp, vq, desc_id, chain[0],
							   buf, len, false, "defer_zeroed");
				vq->last_avail--;
				stop_loop = true;
				break;
			default:
				vrdma_maybe_log_wqe_sample("SQ", qp, vq, desc_id, chain[0],
							   buf, len, true, "parse_failed");
				RTE_LOG(WARNING, VRDMA_DATA,
					"SQ parse failed qpn=%u len=%u\n", qp->qpn, len);
				vq->last_avail--;
				stop_loop = true;
				break;
			}
			if (stop_loop)
				break;
		}
		step_start = vrdma_profile_tsc();
		vrdma_vq_push_used_defer(vq, desc_id, 0);
		vrdma_profile_add(VRDMA_DATA_PROF_SQ_USED_DEFER,
				   step_start, 1);
		sq_used_pending++;
		step_start = vrdma_profile_tsc();
		if (deferred_cqe_valid &&
		    vrdma_cq_push_defer(dev, qp->send_cqn, &deferred_cqe,
					&cq_notify) != 0) {
			if (vrdma_log_first_then_pow2(
				    &deferred_send_cq_push_fail_warn_count)) {
				RTE_LOG(WARNING, VRDMA_DATA,
					"deferred send CQ push failed after SQ used: count=%llu qpn=%u cqn=%u wr_id=0x%llx opcode=%u status=%u byte_len=%u\n",
					(unsigned long long)
						deferred_send_cq_push_fail_warn_count,
					qp->qpn, qp->send_cqn,
					(unsigned long long)deferred_cqe.wr_id,
					deferred_cqe.opcode, deferred_cqe.status,
					deferred_cqe.byte_len);
			}
		} else if (deferred_cqe_valid) {
			cq_used_pending++;
			cq_notify_pending = cq_notify_pending || cq_notify;
		}
		vrdma_profile_add(VRDMA_DATA_PROF_SQ_CQ_DEFER,
				   step_start, deferred_cqe_valid ? 1 : 0);
		processed++;

		if ((processed % publish_batch) == 0) {
			if (sq_used_before_flush && sq_used_pending) {
				vrdma_publish_used_profiled(vq, sq_used_pending);
				sq_used_pending = 0;
			}
			if (vrdma_sq_flush_on_publish_enabled()) {
				flush_rc = vrdma_fabric_flush_tx();
				if (flush_rc != 0) {
					if (flush_rc == -EAGAIN) {
						fabric_tx_backpressure = true;
						break;
					}
					RTE_LOG(WARNING, VRDMA_DATA,
						"fabric tx flush failed while draining SQ batch: qpn=%u processed=%d pending_sq=%llu pending_cq=%llu early_sq_used=%d\n",
						qp->qpn, processed,
						(unsigned long long)sq_used_pending,
						(unsigned long long)cq_used_pending,
						sq_used_before_flush);
					fabric_flush_failed = true;
					break;
				}
			}
			if (!sq_used_before_flush && sq_used_pending) {
				vrdma_publish_used_profiled(vq, sq_used_pending);
				sq_used_pending = 0;
			}
			if (cq_used_pending) {
				vrdma_publish_deferred_cq(dev, qp->send_cqn,
							  cq_used_pending,
							  cq_notify_pending);
				cq_used_pending = 0;
				cq_notify_pending = false;
			}
		}
	}

	if (!fabric_flush_failed && sq_used_before_flush && sq_used_pending) {
		vrdma_publish_used_profiled(vq, sq_used_pending);
		sq_used_pending = 0;
	}

	if (vrdma_sq_tail_flush_enabled() &&
	    !fabric_flush_failed && !fabric_tx_backpressure && processed) {
		flush_rc = vrdma_fabric_flush_tx();
		if (flush_rc != 0) {
			if (flush_rc == -EAGAIN) {
				fabric_tx_backpressure = true;
			} else {
				RTE_LOG(WARNING, VRDMA_DATA,
					"fabric tx flush failed while draining SQ tail: qpn=%u processed=%d pending_sq=%llu pending_cq=%llu early_sq_used=%d\n",
					qp->qpn, processed,
					(unsigned long long)sq_used_pending,
					(unsigned long long)cq_used_pending,
					sq_used_before_flush);
				fabric_flush_failed = true;
			}
		}
	}

	if (!fabric_flush_failed && !sq_used_before_flush && sq_used_pending)
		vrdma_publish_used_profiled(vq, sq_used_pending);
	if (!fabric_flush_failed && cq_used_pending)
		vrdma_publish_deferred_cq(dev, qp->send_cqn, cq_used_pending,
					  cq_notify_pending);

	if (processed && !qp->is_user)
		rte_vhost_vring_call(dev->vid, qp->sq_vq);
	vrdma_profile_add(VRDMA_DATA_PROF_SQ_PROCESS, prof_start, processed);
	vrdma_profile_add(processed ? VRDMA_DATA_PROF_SQ_PROCESS_ACTIVE :
			  VRDMA_DATA_PROF_SQ_PROCESS_EMPTY,
			  prof_start, processed);
	return processed;
}

static void
vrdma_fabric_send_resp_path(int src_backend, uint64_t req_id, uint32_t status,
			    const void *data, uint32_t data_len,
			    enum vrdma_fabric_backend_kind route)
{
	if (!req_id)
		return;
	if (vrdma_runtime_is_hybrid())
		vrdma_fabric_send_resp_routed(src_backend, req_id, status, data,
					      data_len, route);
	else
		vrdma_fabric_send_resp(src_backend, req_id, status, data, data_len);
}

static int
vrdma_complete_remote_send(struct vrdma_dev *dev, struct vrdma_qp *qp,
			   const struct vrdma_fabric_wr_msg *wr,
			   const void *payload, uint32_t payload_len,
			   int src_backend, uint64_t req_id,
			   enum vrdma_fabric_backend_kind resp_route)
{
	struct vrdma_cqe cqe;
	struct vrdma_rq_entry rqe;
	uint32_t recv_wc_flags = 0;
	uint32_t expected_len;
	uint32_t byte_len = 0;
	uint32_t status = 0;
	uint64_t prof_start;
	uint64_t copy_start;
	uint64_t cq_start;
	int cq_rc;

	if (!dev || !qp || !wr)
		return -1;

	prof_start = vrdma_profile_tsc();
	if (wr->opcode == VRDMA_WR_SEND_WITH_IMM)
		recv_wc_flags |= VRDMA_WC_WITH_IMM;
	if (wr->opcode == VRDMA_WR_SEND_WITH_INV)
		recv_wc_flags |= VRDMA_WC_WITH_INV;

	if (vrdma_srq_consume(dev, qp, &rqe) != 0)
		return 1;

	expected_len = wr->data_len;
	if (payload_len < expected_len) {
		status = 1;
		expected_len = payload_len;
	}
	if (expected_len) {
		copy_start = vrdma_profile_tsc();
		byte_len = vrdma_copy_buf_to_sgl(dev, rqe.sge, rqe.num_sge,
						 payload, expected_len);
		vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_SEND_COPY, copy_start,
				  expected_len);
		if (byte_len < expected_len) {
			RTE_LOG(WARNING, VRDMA_DATA,
				"remote SEND len mismatch: dst_qpn=%u src_qpn=%u expected=%u copied=%u rq_num_sge=%u payload_len=%u\n",
				wr->qpn, wr->src_qpn, expected_len, byte_len,
				rqe.num_sge, payload_len);
			status = 1;
		}
	}

	vrdma_build_cqe(&cqe, rqe.wr_id, VRDMA_WC_RECV,
			byte_len, qp->qpn, wr->src_qpn, recv_wc_flags,
			wr->imm_data, wr->inv_rkey, status);
	cq_start = vrdma_profile_tsc();
	cq_rc = vrdma_cq_push(dev, qp->recv_cqn, &cqe);
	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_SEND_CQ, cq_start,
			  sizeof(cqe));
	if (cq_rc != 0) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"remote SEND recv CQ push failed: dst_qpn=%u recv_cqn=%u src_qpn=%u req_id=%llu wr_id=0x%llx status=%u byte_len=%u\n",
			qp->qpn, qp->recv_cqn, wr->src_qpn,
			(unsigned long long)req_id,
			(unsigned long long)rqe.wr_id, status, byte_len);
		status = 1;
	}
	if (req_id)
		vrdma_fabric_send_resp_path(src_backend, req_id, status, NULL, 0,
					    resp_route);

	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_SEND_TOTAL, prof_start,
			  payload_len);
	return 0;
}

static void
vrdma_remote_send_pending_free(struct vrdma_remote_send_pending *pending)
{
	rte_free(pending);
}

uint32_t
vrdma_data_abort_remote_send_pending(struct vrdma_dev *dev, uint32_t qpn,
				     uint32_t status)
{
	struct vrdma_remote_send_pending *prev = NULL;
	struct vrdma_remote_send_pending *cur = remote_send_pending_head;
	uint32_t removed = 0;

	while (cur) {
		struct vrdma_remote_send_pending *next = cur->next;
		bool match = cur->wr.qpn == qpn &&
			     (!dev || vrdma_gid_matches_dev(dev, cur->wr.dgid) ||
			      vrdma_find_local_dev_by_gid(cur->wr.qpn,
							  cur->wr.dgid) == NULL);

		if (!match) {
			prev = cur;
			cur = next;
			continue;
		}

		if (cur->req_id)
			vrdma_fabric_send_resp_path(cur->src_backend, cur->req_id,
						    status, NULL, 0,
						    cur->resp_route);
		if (prev)
			prev->next = next;
		else
			remote_send_pending_head = next;
		if (remote_send_pending_tail == cur)
			remote_send_pending_tail = prev;
		remote_send_pending_count--;
		vrdma_remote_send_pending_free(cur);
		removed++;
		cur = next;
	}

	if (removed) {
		RTE_LOG(INFO, VRDMA_DATA,
			"remote SEND pending abort: qpn=%u status=%u removed=%u pending=%u\n",
			qpn, status, removed, remote_send_pending_count);
	}

	return removed;
}

static int
vrdma_remote_send_pending_enqueue(const struct vrdma_fabric_wr_msg *wr,
				  const void *payload, uint32_t payload_len,
				  int src_backend, uint64_t req_id)
{
	struct vrdma_remote_send_pending *pending;

	if (!wr || payload_len > VRDMA_FABRIC_MAX_DATA ||
	    remote_send_pending_count >= VRDMA_REMOTE_SEND_PENDING_MAX)
		return -1;

	pending = rte_zmalloc("vrdma_remote_send_pending",
			      sizeof(*pending) + payload_len, 0);
	if (!pending)
		return -1;

	pending->wr = *wr;
	pending->src_backend = src_backend;
	pending->resp_route = vrdma_fabric_get_resp_route();
	pending->req_id = req_id;
	pending->data_len = payload_len;
	if (payload_len && payload)
		memcpy(pending->data, payload, payload_len);

	if (remote_send_pending_tail)
		remote_send_pending_tail->next = pending;
	else
		remote_send_pending_head = pending;
	remote_send_pending_tail = pending;
	remote_send_pending_count++;

	if (remote_send_pending_count <= 8 ||
	    (remote_send_pending_count & 0xffU) == 0) {
		RTE_LOG(INFO, VRDMA_DATA,
			"remote SEND queued: dst_qpn=%u src_qpn=%u pending=%u req_id=%llu\n",
			wr->qpn, wr->src_qpn, remote_send_pending_count,
			(unsigned long long)req_id);
	}

	return 0;
}

static bool
vrdma_remote_send_pending_matches(struct vrdma_dev *dev, struct vrdma_qp *qp,
				  const struct vrdma_remote_send_pending *pending)
{
	if (!dev || !qp || !pending || pending->wr.qpn != qp->qpn)
		return false;
	if (vrdma_gid_matches_dev(dev, pending->wr.dgid))
		return true;

	return vrdma_find_local_dev_by_gid(pending->wr.qpn,
					   pending->wr.dgid) == NULL;
}

static int
vrdma_remote_send_pending_drain(struct vrdma_dev *dev, struct vrdma_qp *qp)
{
	struct vrdma_remote_send_pending *prev = NULL;
	struct vrdma_remote_send_pending *cur = remote_send_pending_head;
	int completed = 0;

	if (!dev || !qp)
		return 0;

	while (cur) {
		struct vrdma_remote_send_pending *next = cur->next;
		int ret;

		if (!vrdma_remote_send_pending_matches(dev, qp, cur)) {
			prev = cur;
			cur = next;
			continue;
		}

		ret = vrdma_complete_remote_send(dev, qp, &cur->wr, cur->data,
						 cur->data_len, cur->src_backend,
						 cur->req_id, cur->resp_route);
		if (ret > 0)
			break;
		if (ret < 0) {
			if (cur->req_id)
				vrdma_fabric_send_resp_path(cur->src_backend,
							    cur->req_id, 1,
							    NULL, 0,
							    cur->resp_route);
		}

		if (prev)
			prev->next = next;
		else
			remote_send_pending_head = next;
		if (remote_send_pending_tail == cur)
			remote_send_pending_tail = prev;
		remote_send_pending_count--;
		vrdma_remote_send_pending_free(cur);
		completed++;
		cur = next;
	}

	if (completed) {
		RTE_LOG(INFO, VRDMA_DATA,
			"remote SEND drained: qpn=%u completed=%d pending=%u\n",
			qp->qpn, completed, remote_send_pending_count);
	}

	return completed;
}

int vrdma_data_process_lcore(struct vrdma_dev *dev, uint32_t qp_mask_slice)
{
	uint64_t prof_start;
	uint32_t qp_mask;
	bool is_v2;
	int processed = 0;

	if (!dev)
		return 0;
	if (!dev->running || dev->shutting_down)
		return 0;

	is_v2 = vrdma_runtime_is_v2();
	prof_start = vrdma_profile_tsc();
	if (is_v2)
		processed += vrdma_pending_retry_completions(dev);

	qp_mask = dev->qp_active_mask & qp_mask_slice;
	while (qp_mask) {
		uint32_t qpn = __builtin_ctz(qp_mask);
		struct vrdma_qp *qp = dev->qps[qpn];

		qp_mask &= qp_mask - 1U;
		if (!dev->running || dev->shutting_down)
			break;
		if (!qp)
			continue;
		if (vrdma_data_vq_poll_needed(dev, qp->rq_vq))
			processed += vrdma_process_rq(dev, qp);
		processed += vrdma_remote_send_pending_drain(dev, qp);
	}

	qp_mask = dev->qp_active_mask & qp_mask_slice;
	while (qp_mask) {
		uint32_t qpn = __builtin_ctz(qp_mask);
		struct vrdma_qp *qp = dev->qps[qpn];

		qp_mask &= qp_mask - 1U;
		if (!dev->running || dev->shutting_down)
			break;
		if (!qp)
			continue;
		if (is_v2)
			processed += vrdma_v2_deferred_read_drain(dev, qp);
		if (vrdma_data_vq_poll_needed(dev, qp->sq_vq))
			processed += vrdma_process_sq(dev, qp);
	}
	if (is_v2)
		processed += vrdma_pending_retry_completions(dev);
	if (!processed)
		(void)vrdma_fabric_flush_tx();
	if (is_v2)
		vrdma_data_flush_remote_cq_batch();

	if (processed)
			vrdma_profile_add(VRDMA_DATA_PROF_DATA_PROCESS, prof_start, processed);
	return processed;
}

int vrdma_data_process(struct vrdma_dev *dev)
{
	return vrdma_data_process_lcore(dev, UINT32_MAX);
}

int vrdma_data_prepare_remote_write_iov(const struct vrdma_fabric_wr_msg *wr,
					struct iovec *iov, int max_iov,
					uint32_t data_len,
					uint32_t *expected_len,
					int src_backend, uint64_t req_id)
{
	struct vrdma_fabric_peer *peer;
	struct vrdma_dev *dev;
	struct vrdma_qp *qp;
	struct vrdma_mr *rmr;
	uint64_t raddr;
	uint32_t copied = 0;
	int iovcnt = 0;

	if (expected_len)
		*expected_len = 0;
	if (!wr || !iov || max_iov <= 0)
		return -EINVAL;
	if (wr->opcode != VRDMA_WR_RDMA_WRITE)
		return -EOPNOTSUPP;
	if (wr->data_len == 0 || data_len != wr->data_len)
		return -EOPNOTSUPP;

	dev = vrdma_find_local_dev_by_gid(wr->qpn, wr->dgid);
	if (!dev) {
		dev = vrdma_find_local_dev_by_qpn(wr->qpn, NULL);
		if (dev)
			vrdma_log_remote_route_match(dev, wr, src_backend,
				VRDMA_ROUTE_LOG_REMOTE_QPN_FALLBACK);
	}
	if (!dev) {
		peer = vrdma_fabric_lookup_qp(wr->qpn);
		if (!peer || !peer->dev)
			return -ENOENT;
		dev = peer->dev;
		vrdma_log_remote_route_match(dev, wr, src_backend,
			VRDMA_ROUTE_LOG_REMOTE_QPN_FALLBACK);
	} else {
		vrdma_log_remote_route_match(dev, wr, src_backend,
			VRDMA_ROUTE_LOG_REMOTE_GID);
	}

	qp = dev->qps[wr->qpn];
	if (!qp)
		return -ENOENT;

	rmr = vrdma_find_mr_by_rkey(dev, wr->rkey);
	if (!vrdma_mr_access_ok(rmr, VRDMA_ACCESS_REMOTE_WRITE))
		return -EACCES;

	raddr = wr->remote_addr;
	while (copied < data_len) {
		uint32_t chunk = data_len - copied;
		uint32_t chunk_len = 0;
		void *dst_hva;

		if (iovcnt >= max_iov)
			return -E2BIG;

		dst_hva = vrdma_mr_contig_hva(dev, rmr, raddr, chunk,
					       &chunk_len);
		if (!dst_hva || !chunk_len)
			return -EFAULT;

		iov[iovcnt].iov_base = dst_hva;
		iov[iovcnt].iov_len = chunk_len;
		iovcnt++;
		copied += chunk_len;
		raddr += chunk_len;
	}

	if (expected_len)
		*expected_len = data_len;
	(void)req_id;
	return iovcnt;
}

static bool
vrdma_remote_target_cache_lookup(const struct vrdma_fabric_wr_msg *wr,
				 int src_backend, struct vrdma_dev **dev_out,
				 struct vrdma_qp **qp_out)
{
	struct vrdma_remote_target_cache *ent;
	struct vrdma_qp *qp;

	if (!wr || wr->qpn >= VRDMA_MAX_QP)
		return false;

	ent = &remote_target_cache[wr->qpn];
	if (!ent->valid || ent->src_backend != src_backend ||
	    ent->qpn != wr->qpn ||
	    memcmp(ent->dgid, wr->dgid, sizeof(ent->dgid)) != 0 ||
	    !ent->dev)
		return false;

	qp = ent->dev->qps[wr->qpn];
	if (!qp || qp != ent->qp) {
		ent->valid = false;
		return false;
	}

	if (dev_out)
		*dev_out = ent->dev;
	if (qp_out)
		*qp_out = qp;
	return true;
}

static void
vrdma_remote_target_cache_store(const struct vrdma_fabric_wr_msg *wr,
				int src_backend, struct vrdma_dev *dev,
				struct vrdma_qp *qp)
{
	struct vrdma_remote_target_cache *ent;

	if (!wr || wr->qpn >= VRDMA_MAX_QP || !dev || !qp)
		return;

	ent = &remote_target_cache[wr->qpn];
	ent->valid = true;
	ent->src_backend = src_backend;
	ent->qpn = wr->qpn;
	memcpy(ent->dgid, wr->dgid, sizeof(ent->dgid));
	ent->dev = dev;
	ent->qp = qp;
}

void
vrdma_data_invalidate_remote_target_cache(uint32_t qpn)
{
	struct vrdma_remote_target_cache *ent;

	if (qpn >= VRDMA_MAX_QP)
		return;

	ent = &remote_target_cache[qpn];
	ent->valid = false;
	ent->dev = NULL;
	ent->qp = NULL;
}

static struct vrdma_dev *
vrdma_resolve_remote_wr_target(const struct vrdma_fabric_wr_msg *wr,
			       int src_backend, uint64_t req_id,
			       struct vrdma_qp **qp_out)
{
	struct vrdma_dev *dev;
	struct vrdma_fabric_peer *peer;
	struct vrdma_qp *qp = NULL;
	uint64_t prof_start;
	uint64_t cache_hit = 0;

	prof_start = vrdma_profile_tsc();
	if (vrdma_remote_target_cache_lookup(wr, src_backend, &dev, &qp)) {
		if (qp_out)
			*qp_out = qp;
		vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_TARGET_LOOKUP,
				  prof_start, 1);
		return dev;
	}

	dev = vrdma_find_local_dev_by_gid(wr->qpn, wr->dgid);
	if (!dev) {
		dev = vrdma_find_local_dev_by_qpn(wr->qpn, NULL);
		if (dev)
			vrdma_log_remote_route_match(dev, wr, src_backend,
				VRDMA_ROUTE_LOG_REMOTE_QPN_FALLBACK);
	}
	if (!dev) {
		peer = vrdma_fabric_lookup_qp(wr->qpn);
		if (!peer || !peer->dev) {
			char gid_buf[40];

			vrdma_format_gid(wr->dgid, gid_buf, sizeof(gid_buf));
			RTE_LOG(WARNING, VRDMA_DATA,
				"remote WR drop: no local dev for dst_qpn=%u src_qpn=%u opcode=%u src_backend=%d req_id=%llu dgid=%s\n",
				wr->qpn, wr->src_qpn, wr->opcode, src_backend,
				(unsigned long long)req_id, gid_buf);
			vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_TARGET_LOOKUP,
					  prof_start, cache_hit);
			return NULL;
		}
		dev = peer->dev;
		vrdma_log_remote_route_match(dev, wr, src_backend,
			VRDMA_ROUTE_LOG_REMOTE_QPN_FALLBACK);
	} else {
		vrdma_log_remote_route_match(dev, wr, src_backend,
			VRDMA_ROUTE_LOG_REMOTE_GID);
	}

	qp = dev->qps[wr->qpn];
	if (!qp) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"remote WR drop: dst_qpn=%u missing on dev=%s src_qpn=%u opcode=%u src_backend=%d\n",
			wr->qpn, dev->ifname, wr->src_qpn, wr->opcode,
			src_backend);
		vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_TARGET_LOOKUP,
				  prof_start, cache_hit);
		return NULL;
	}
	vrdma_remote_target_cache_store(wr, src_backend, dev, qp);
	if (qp_out)
		*qp_out = qp;
	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_TARGET_LOOKUP, prof_start,
			  cache_hit);
	return dev;
}

static void
vrdma_remote_wr_reply(int src_backend, uint64_t req_id, uint32_t status,
		      const void *data, uint32_t data_len)
{
	vrdma_fabric_send_resp_path(src_backend, req_id, status, data, data_len,
				    vrdma_fabric_get_resp_route());
}

static void
vrdma_remote_write_ack(int src_backend, uint64_t req_id, uint32_t status)
{
	int ret;

	if (!req_id)
		return;
	if (status != 0) {
		vrdma_fabric_send_resp(src_backend, req_id, status, NULL, 0);
		return;
	}

	ret = vrdma_fabric_send_write_ack(src_backend, req_id);
	if (ret != 0)
		vrdma_fabric_send_resp(src_backend, req_id, 0, NULL, 0);
}

static int
vrdma_handle_remote_send_wr(struct vrdma_dev *dev, struct vrdma_qp *qp,
			   const struct vrdma_fabric_wr_msg *wr,
			   const void *payload, uint32_t payload_len,
			   int src_backend, uint64_t req_id)
{
	if (vrdma_complete_remote_send(dev, qp, wr, payload, payload_len,
				       src_backend, req_id,
				       vrdma_fabric_get_resp_route()) == 0)
		return 0;

	vrdma_process_rq(dev, qp);
	if (vrdma_complete_remote_send(dev, qp, wr, payload, payload_len,
				       src_backend, req_id,
				       vrdma_fabric_get_resp_route()) == 0)
		return 0;

	if (qp->type == VRDMA_QPT_RC &&
	    vrdma_remote_send_pending_enqueue(wr, payload, payload_len,
					      src_backend, req_id) == 0) {
		RTE_LOG(INFO, VRDMA_DATA,
			"remote SEND rq empty/backpressure: dst_qpn=%u src_qpn=%u src_backend=%d req_id=%llu pending=%u\n",
			wr->qpn, wr->src_qpn, src_backend,
			(unsigned long long)req_id, remote_send_pending_count);
		return 0;
	}

	if (rq_full_mode == VRDMA_RQ_FULL_BACKPRESSURE &&
	    vrdma_remote_send_pending_enqueue(wr, payload, payload_len,
					      src_backend, req_id) == 0)
		return 0;

	RTE_LOG(WARNING, VRDMA_DATA,
		"remote SEND rq empty/drop: dst_qpn=%u src_qpn=%u src_backend=%d req_id=%llu mode=%s pending=%u\n",
		wr->qpn, wr->src_qpn, src_backend,
		(unsigned long long)req_id,
		rq_full_mode == VRDMA_RQ_FULL_BACKPRESSURE ? "backpressure" : "drop",
		remote_send_pending_count);
	return 1;
}

static uint32_t
vrdma_handle_remote_write_wr(struct vrdma_dev *dev, struct vrdma_qp *qp,
			     const struct vrdma_fabric_wr_msg *wr,
			     const void *payload, uint32_t payload_len)
{
	struct vrdma_cqe cqe;
	struct vrdma_mr *rmr;
	uint64_t prof_start;
	uint64_t copy_start;
	uint32_t status = 0;
	uint32_t byte_len = 0;
	uint32_t expected_len;

	prof_start = vrdma_profile_tsc();
	rmr = vrdma_find_mr_by_rkey(dev, wr->rkey);
	if (!vrdma_mr_access_ok(rmr, VRDMA_ACCESS_REMOTE_WRITE))
		return 1;

	expected_len = wr->data_len;
	if (payload_len < expected_len) {
		status = 1;
		expected_len = payload_len;
	}
	if (expected_len) {
		void *dst_hva;

		copy_start = vrdma_profile_tsc();
		dst_hva = vrdma_remote_write_fast_hva(dev, rmr,
						      wr->remote_addr,
						      expected_len);
		if (dst_hva) {
			memcpy(dst_hva, payload, expected_len);
			byte_len = expected_len;
		} else {
			byte_len = vrdma_copy_buf_to_remote(dev, rmr,
							    wr->remote_addr,
							    payload,
							    expected_len);
		}
		vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_WRITE_COPY, copy_start,
				  expected_len);
		if (byte_len < expected_len) {
			RTE_LOG(WARNING, VRDMA_DATA,
				"remote RDMA_WRITE len mismatch: dst_qpn=%u src_qpn=%u expected=%u copied=%u rkey=0x%x remote_addr=0x%llx payload_len=%u\n",
				wr->qpn, wr->src_qpn, expected_len, byte_len,
				wr->rkey, (unsigned long long)wr->remote_addr,
				payload_len);
			status = 1;
		}
	}

	if (wr->opcode == VRDMA_WR_RDMA_WRITE_WITH_IMM) {
		struct vrdma_rq_entry rr;

		if (vrdma_srq_consume(dev, qp, &rr) == 0) {
			vrdma_build_cqe(&cqe, rr.wr_id, VRDMA_WC_RECV_RDMA_WITH_IMM,
					0, qp->qpn, wr->src_qpn, VRDMA_WC_WITH_IMM,
					wr->imm_data, 0, status);
			vrdma_cq_push(dev, qp->recv_cqn, &cqe);
		}
	}

	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_WRITE_TOTAL, prof_start,
			  expected_len);
	return status;
}

static int
vrdma_handle_remote_read_wr(struct vrdma_dev *dev,
			    const struct vrdma_fabric_wr_msg *wr,
			    int src_backend, uint64_t req_id)
{
	struct vrdma_mr *rmr;
	struct iovec resp_iov[VRDMA_FABRIC_IOV_MAX];
	void *resp = NULL;
	uint64_t prof_start;
	uint64_t step_start;
	uint32_t resp_len = 0;
	uint32_t status = 0;
	uint32_t byte_len;
	int resp_iovcnt;

	prof_start = vrdma_profile_tsc();
	rmr = vrdma_find_mr_by_rkey(dev, wr->rkey);
	if (!vrdma_mr_access_ok(rmr, VRDMA_ACCESS_REMOTE_READ)) {
		vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_READ_SERVER_TOTAL,
				  prof_start, 0);
		return 1;
	}
	if (wr->data_len > VRDMA_FABRIC_MAX_DATA) {
		vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_READ_SERVER_TOTAL,
				  prof_start, 0);
		return 1;
	}

	if (wr->data_len) {
		step_start = vrdma_profile_tsc();
		resp_iovcnt = vrdma_remote_mr_build_iov(dev, rmr,
							wr->remote_addr,
							resp_iov,
							VRDMA_FABRIC_IOV_MAX,
							wr->data_len);
		vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_READ_BUILD_IOV,
				  step_start, wr->data_len);
		if (resp_iovcnt > 0) {
			int direct_ret;

			step_start = vrdma_profile_tsc();
			direct_ret = vrdma_fabric_send_resp_direct(src_backend, req_id, 0,
								   resp_iov, resp_iovcnt,
								   wr->data_len);
			vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_READ_SEND_RESP,
					  step_start, wr->data_len);
			if (vrdma_runtime_is_v2() &&
			    vrdma_log_first_then_pow2(&v2_read_resp_tx_diag_count)) {
				RTE_LOG(WARNING, VRDMA_DATA,
					"V2 READ resp tx diag: count=%llu req_id=%llu src_backend=%d qpn=%u src_qpn=%u len=%u iovcnt=%d direct_ret=%d rkey=0x%x remote_addr=0x%llx\n",
					(unsigned long long)v2_read_resp_tx_diag_count,
					(unsigned long long)req_id, src_backend,
					wr->qpn, wr->src_qpn, wr->data_len,
					resp_iovcnt, direct_ret, wr->rkey,
					(unsigned long long)wr->remote_addr);
			}
			if (direct_ret == 0) {
				vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_READ_SERVER_TOTAL,
						  prof_start, wr->data_len);
				return 0;
			}
		} else if (vrdma_runtime_is_v2() &&
			   vrdma_log_first_then_pow2(&v2_read_resp_tx_diag_count)) {
			RTE_LOG(WARNING, VRDMA_DATA,
				"V2 READ resp tx diag: count=%llu req_id=%llu src_backend=%d qpn=%u src_qpn=%u len=%u iovcnt=%d direct_ret=%d rkey=0x%x remote_addr=0x%llx\n",
				(unsigned long long)v2_read_resp_tx_diag_count,
				(unsigned long long)req_id, src_backend, wr->qpn,
				wr->src_qpn, wr->data_len, resp_iovcnt, -EFAULT,
				wr->rkey, (unsigned long long)wr->remote_addr);
		}

		resp = vrdma_read_resp_buf_get(wr->data_len);
		if (!resp) {
			vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_READ_SERVER_TOTAL,
					  prof_start, 0);
			return 1;
		}

		step_start = vrdma_profile_tsc();
		byte_len = vrdma_copy_remote_to_buf(dev, rmr, wr->remote_addr,
						    resp, wr->data_len);
		vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_READ_COPY_FALLBACK,
				  step_start, wr->data_len);
		if (byte_len < wr->data_len)
			status = 1;
		resp_len = (status == 0) ? wr->data_len : 0;
	}

	vrdma_remote_wr_reply(src_backend, req_id, status, resp, resp_len);
	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_READ_SERVER_TOTAL,
			  prof_start, resp_len);
	return 0;
}

static int
vrdma_handle_remote_atomic_wr(struct vrdma_dev *dev,
			      const struct vrdma_fabric_wr_msg *wr,
			      int src_backend, uint64_t req_id)
{
	struct vrdma_mr *rmr;
	uint64_t *ptr;
	uint64_t old;
	uint64_t cmp = wr->atomic_compare_add;
	uint64_t swp = wr->atomic_swap;
	uint32_t status = 0;

	rmr = vrdma_find_mr_by_rkey(dev, wr->rkey);
	if (!vrdma_mr_access_ok(rmr, VRDMA_ACCESS_REMOTE_ATOMIC))
		return 1;

	ptr = vrdma_mr_to_hva(dev, rmr, wr->remote_addr, sizeof(uint64_t));
	if (!ptr)
		return 1;

	old = vrdma_atomic_run(ptr, wr->opcode, cmp, swp);
	vrdma_remote_wr_reply(src_backend, req_id, status, &old, sizeof(old));
	return 0;
}

void vrdma_data_complete_remote_write_direct(const struct vrdma_fabric_wr_msg *wr,
					     uint32_t byte_len,
					     uint32_t expected_len,
					     int src_backend,
					     uint64_t req_id)
{
	uint32_t status = byte_len < expected_len ? 1 : 0;

	if (!wr)
		return;

	if (status) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"remote RDMA_WRITE direct len mismatch: dst_qpn=%u src_qpn=%u expected=%u copied=%u rkey=0x%x remote_addr=0x%llx\n",
			wr->qpn, wr->src_qpn, expected_len, byte_len, wr->rkey,
			(unsigned long long)wr->remote_addr);
	}

	if (req_id && status == 0) {
		vrdma_remote_write_ack(src_backend, req_id, status);
	} else if (req_id &&
		   vrdma_fabric_send_resp(src_backend, req_id, status, NULL, 0) != 0) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"remote RDMA_WRITE direct resp send failed: dst_qpn=%u src_qpn=%u req_id=%llu status=%u\n",
			wr->qpn, wr->src_qpn, (unsigned long long)req_id,
			status);
	}
}

int vrdma_data_handle_remote_write_noack(const struct vrdma_fabric_wr_msg *wr,
					 const void *data, uint32_t data_len,
					 int src_backend, uint64_t req_id,
					 uint32_t *status_out)
{
	struct vrdma_dev *dev;
	struct vrdma_qp *qp;
	uint32_t status = 0;

	if (status_out)
		*status_out = 1;
	if (!wr)
		return -EINVAL;
	if (wr->opcode != VRDMA_WR_RDMA_WRITE &&
	    wr->opcode != VRDMA_WR_RDMA_WRITE_WITH_IMM)
		return -EOPNOTSUPP;

	dev = vrdma_resolve_remote_wr_target(wr, src_backend, req_id, &qp);
	if (!dev) {
		status = 1;
		goto out;
	}

	status = vrdma_handle_remote_write_wr(dev, qp, wr, data, data_len);

out:
	if (status != 0) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"remote WR status error: dst_qpn=%u src_qpn=%u opcode=%u status=%u src_backend=%d req_id=%llu\n",
			wr->qpn, wr->src_qpn, wr->opcode, status, src_backend,
			(unsigned long long)req_id);
	}
	if (status_out)
		*status_out = status;
	return 0;
}

int vrdma_data_handle_remote_wr(const struct vrdma_fabric_wr_msg *wr,
				const void *data, uint32_t data_len,
				int src_backend, uint64_t req_id)
{
	struct vrdma_dev *dev;
	struct vrdma_qp *qp;
	uint32_t status = 0;
	const void *payload = data;
	uint32_t payload_len = data_len;
	unsigned int target_worker = 0;

	if (!wr)
		return -1;

	/*
	 * Fabric RX still arrives on the main lcore.  Keep the qpn->worker
	 * decision visible so the later per-worker RX ring can replace this
	 * direct main-lcore handler without changing routing semantics.
	 */
	if (vrdma_fabric_dispatch_qpn(wr->qpn, &target_worker) == 0 &&
	    vrdma_multi_lcore_num_workers() > 1) {
		RTE_LOG(DEBUG, VRDMA_DATA,
			"fabric dispatch qpn=%u -> worker %u (main-lcore handle)\n",
			wr->qpn, target_worker);
	}

	dev = vrdma_resolve_remote_wr_target(wr, src_backend, req_id, &qp);
	if (!dev)
		goto out_resp;

	switch (wr->opcode) {
	case VRDMA_WR_SEND:
	case VRDMA_WR_SEND_WITH_IMM:
	case VRDMA_WR_SEND_WITH_INV:
		status = vrdma_handle_remote_send_wr(dev, qp, wr, payload,
						     payload_len, src_backend,
						     req_id);
		if (status == 0)
			return 0;
		break;
	case VRDMA_WR_RDMA_WRITE:
	case VRDMA_WR_RDMA_WRITE_WITH_IMM:
		status = vrdma_handle_remote_write_wr(dev, qp, wr, payload,
						      payload_len);
		break;
	case VRDMA_WR_RDMA_READ:
		return vrdma_handle_remote_read_wr(dev, wr, src_backend, req_id);
	case VRDMA_WR_ATOMIC_CMP_AND_SWP:
	case VRDMA_WR_ATOMIC_FETCH_AND_ADD:
		return vrdma_handle_remote_atomic_wr(dev, wr, src_backend, req_id);
	default:
		status = 1;
		break;
	}

out_resp:
	if (status != 0) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"remote WR status error: dst_qpn=%u src_qpn=%u opcode=%u status=%u src_backend=%d req_id=%llu\n",
			wr ? wr->qpn : UINT32_MAX, wr ? wr->src_qpn : UINT32_MAX,
			wr ? wr->opcode : UINT32_MAX, status, src_backend,
			(unsigned long long)req_id);
	}
	if (wr && (wr->opcode == VRDMA_WR_RDMA_WRITE ||
		   wr->opcode == VRDMA_WR_RDMA_WRITE_WITH_IMM))
		vrdma_remote_write_ack(src_backend, req_id, status);
	else
		vrdma_remote_wr_reply(src_backend, req_id, status, NULL, 0);
	return 0;
}

int vrdma_data_prepare_remote_resp_iov(uint64_t req_id, uint32_t status,
				       struct iovec *iov, int max_iov,
				       uint32_t data_len,
				       struct vrdma_remote_resp_direct_ctx *ctx)
{
	struct vrdma_pending_req *req;
	int iovcnt;

	if (ctx) {
		ctx->req = NULL;
		ctx->expected_len = 0;
	}
	if (!ctx || !iov || max_iov <= 0 || !req_id || status != 0)
		return -EINVAL;

	req = vrdma_pending_peek(req_id);
	if (!req || req->opcode != VRDMA_WR_RDMA_READ || !req->byte_len ||
	    data_len != req->byte_len || !req->num_sge)
		return -EOPNOTSUPP;

	iovcnt = vrdma_sgl_build_iov(req->dev, req->sge, req->num_sge, iov,
				     max_iov, req->byte_len);
	if (iovcnt <= 0)
		return iovcnt ? iovcnt : -EFAULT;

	req = vrdma_pending_take(req_id);
	if (!req)
		return -ENOENT;

	ctx->req = req;
	ctx->expected_len = req->byte_len;
	return iovcnt;
}

int vrdma_data_prepare_remote_resp_iov_peek(uint64_t req_id, uint32_t status,
					    struct iovec *iov, int max_iov,
					    uint32_t data_len)
{
	struct vrdma_pending_req *req;
	int iovcnt;

	if (!iov || max_iov <= 0 || !req_id || status != 0)
		return -EINVAL;

	req = vrdma_pending_peek(req_id);
	if (!req || req->opcode != VRDMA_WR_RDMA_READ || !req->byte_len ||
	    data_len != req->byte_len || !req->num_sge)
		return -EOPNOTSUPP;

	iovcnt = vrdma_sgl_build_iov(req->dev, req->sge, req->num_sge, iov,
				     max_iov, req->byte_len);
	if (iovcnt <= 0)
		return iovcnt ? iovcnt : -EFAULT;

	return iovcnt;
}

int vrdma_data_complete_remote_resp_direct(
	struct vrdma_remote_resp_direct_ctx *ctx, uint64_t req_id,
	uint32_t status, uint32_t byte_len)
{
	struct vrdma_pending_req *req;
	uint32_t completed_status = status;
	uint32_t completed_byte_len = 0;
	uint64_t prof_start;
	uint64_t step_start;
	int ret;

	if (!ctx || !ctx->req)
		return -EINVAL;

	prof_start = vrdma_profile_tsc();
	req = ctx->req;
	ctx->req = NULL;

	if (byte_len < ctx->expected_len)
		status = 1;
	step_start = vrdma_profile_tsc();
	ret = vrdma_pending_complete(req, req_id, status, NULL, byte_len,
				     &completed_status, &completed_byte_len);
	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_RESP_COMPLETE, step_start,
			  byte_len);
	if (ret != 0 && vrdma_runtime_is_v2() &&
	    req->opcode == VRDMA_WR_RDMA_READ) {
		ret = vrdma_pending_requeue_resp_ready(req, req_id,
						       completed_status,
						       completed_byte_len);
		if (ret == 0) {
			if (vrdma_log_first_then_pow2(
				    &direct_resp_cq_retry_fail_warn_count)) {
				RTE_LOG(WARNING, VRDMA_DATA,
					"remote direct resp completion deferred: count=%llu req_id=%llu qpn=%u cqn=%u wr_id=0x%llx status=%u byte_len=%u\n",
					(unsigned long long)direct_resp_cq_retry_fail_warn_count,
					(unsigned long long)req_id, req->qpn,
					req->send_cqn,
					(unsigned long long)req->wr_id,
					completed_status, completed_byte_len);
			}
			vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_RESP, prof_start,
					  byte_len);
			return 0;
		}
		RTE_LOG(WARNING, VRDMA_DATA,
			"remote direct resp completion requeue failed: req_id=%llu qpn=%u cqn=%u wr_id=0x%llx ret=%d\n",
			(unsigned long long)req_id, req->qpn, req->send_cqn,
			(unsigned long long)req->wr_id, ret);
	}
	step_start = vrdma_profile_tsc();
	vrdma_pending_free(req);
	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_RESP_FREE, step_start,
			  req_id);
	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_RESP, prof_start, byte_len);
	return 0;
}

int vrdma_data_complete_remote_resp_direct_id(uint64_t req_id,
					      uint32_t status,
					      uint32_t byte_len)
{
	struct vrdma_pending_req *req;
	uint32_t completed_status = status;
	uint32_t completed_byte_len = 0;
	uint64_t prof_start;
	uint64_t step_start;
	int ret;

	if (!req_id)
		return -EINVAL;

	prof_start = vrdma_profile_tsc();
	step_start = vrdma_profile_tsc();
	req = vrdma_pending_peek(req_id);
	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_RESP_LOOKUP, step_start,
			  req_id);
	if (!req)
		return -ENOENT;

	if (byte_len < req->byte_len)
		status = 1;
	step_start = vrdma_profile_tsc();
	ret = vrdma_pending_complete(req, req_id, status, NULL, byte_len,
				     &completed_status, &completed_byte_len);
	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_RESP_COMPLETE, step_start,
			  byte_len);
	if (ret == 0) {
		step_start = vrdma_profile_tsc();
		req = vrdma_pending_take(req_id);
		vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_RESP_TAKE,
				  step_start, req_id);
		if (req) {
			step_start = vrdma_profile_tsc();
			vrdma_pending_free(req);
			vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_RESP_FREE,
					  step_start, req_id);
		}
	} else if (req->opcode == VRDMA_WR_RDMA_READ) {
		vrdma_pending_mark_resp_ready(req, completed_status,
					      completed_byte_len);
		if (vrdma_log_first_then_pow2(
			    &direct_resp_cq_retry_fail_warn_count)) {
			RTE_LOG(WARNING, VRDMA_DATA,
				"remote direct-id resp completion deferred: count=%llu req_id=%llu qpn=%u cqn=%u wr_id=0x%llx status=%u byte_len=%u\n",
				(unsigned long long)direct_resp_cq_retry_fail_warn_count,
				(unsigned long long)req_id, req->qpn, req->send_cqn,
				(unsigned long long)req->wr_id, completed_status,
				completed_byte_len);
		}
	}

	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_RESP, prof_start, byte_len);
	return 0;
}

int vrdma_data_handle_remote_resp(uint64_t req_id, uint32_t status,
	const void *data, uint32_t data_len)
{
	struct vrdma_pending_req *req;
	struct vrdma_qp *qp;
	uint32_t completed_status = status;
	uint32_t completed_byte_len = 0;
	uint64_t prof_start;
	uint64_t step_start;
	int ret;

	if (!req_id)
		return -1;

	prof_start = vrdma_profile_tsc();
	step_start = vrdma_profile_tsc();
	req = vrdma_runtime_is_v2() ?
		vrdma_pending_peek(req_id) : vrdma_pending_take(req_id);
	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_RESP_LOOKUP, step_start,
			  req_id);
	if (!req) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"remote resp drop: req_id=%llu status=%u data_len=%u no pending req\n",
			(unsigned long long)req_id, status, data_len);
		return -1;
	}
	if (vrdma_data_path_verbose() &&
	    (req_id <= 8 || (req_id & 0xffU) == 0)) {
		RTE_LOG(INFO, VRDMA_DATA,
			"remote resp match: req_id=%llu qpn=%u opcode=%u wr_id=0x%llx status=%u data_len=%u\n",
			(unsigned long long)req_id, req->qpn, req->opcode,
			(unsigned long long)req->wr_id, status, data_len);
	}
	if (vrdma_runtime_is_v2() && req->opcode == VRDMA_WR_RDMA_READ &&
	    (data_len >= 8192 || status != 0) &&
	    vrdma_log_first_then_pow2(&v2_read_resp_rx_diag_count)) {
		RTE_LOG(WARNING, VRDMA_DATA,
			"V2 READ resp rx diag: count=%llu req_id=%llu qpn=%u wr_id=0x%llx status=%u data_len=%u expected=%u num_sge=%u\n",
			(unsigned long long)v2_read_resp_rx_diag_count,
			(unsigned long long)req_id, req->qpn,
			(unsigned long long)req->wr_id, status, data_len,
			req->byte_len, req->num_sge);
	}

	if (vrdma_runtime_is_v2() &&
	    vrdma_v2_write_ack_fast_complete_enabled() &&
	    req->byte_len >= vrdma_v2_write_ack_fast_min_bytes()) {
		int fast_ret = -1;

		if (req->opcode != VRDMA_WR_RDMA_WRITE &&
		    req->opcode != VRDMA_WR_RDMA_WRITE_WITH_IMM) {
			vrdma_write_ack_fast_log_skip(
				VRDMA_WRITE_ACK_FAST_SKIP_OPCODE, req, req_id,
				status, data_len, 0);
		} else if (status != 0 || data_len != 0) {
			vrdma_write_ack_fast_log_skip(
				VRDMA_WRITE_ACK_FAST_SKIP_RESP, req, req_id,
				status, data_len, 0);
		} else if (!req->send_cqe) {
			vrdma_write_ack_fast_log_skip(
				VRDMA_WRITE_ACK_FAST_SKIP_UNSIGNALED, req,
				req_id, status, data_len, 0);
		} else if (!req->dev || req->qpn >= VRDMA_MAX_QP) {
			vrdma_write_ack_fast_log_skip(
				VRDMA_WRITE_ACK_FAST_SKIP_DEV, req, req_id,
				status, data_len, 0);
		} else {
			step_start = vrdma_profile_tsc();
			qp = req->dev->qps[req->qpn];
			if (!qp || qp->instance_id != req->qp_instance_id ||
			    qp->send_cqn != req->send_cqn) {
				vrdma_write_ack_fast_log_skip(
					VRDMA_WRITE_ACK_FAST_SKIP_QP, req,
					req_id, status, data_len, 0);
			} else {
				fast_ret = vrdma_cq_push_write_ack_fast(
					req->dev, qp, req->wr_id,
					req->byte_len, req->wc_flags,
					req->imm_data, 0);
				if (fast_ret == 0) {
					req = vrdma_pending_take(req_id);
					if (req)
						vrdma_pending_free(req);
					vrdma_profile_add(
						VRDMA_DATA_PROF_WRITE_ACK_FAST_COMPLETE,
						step_start, data_len);
					vrdma_profile_add(
						VRDMA_DATA_PROF_REMOTE_RESP,
						prof_start, data_len);
					return 0;
				}
				vrdma_write_ack_fast_log_skip(
					VRDMA_WRITE_ACK_FAST_SKIP_CQ, req,
					req_id, status, data_len, fast_ret);
			}
		}
	}

	step_start = vrdma_profile_tsc();
	ret = vrdma_pending_complete(req, req_id, status, data, data_len,
				     &completed_status, &completed_byte_len);
	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_RESP_COMPLETE, step_start,
			  data_len);
	if (ret == 0) {
		if (vrdma_runtime_is_v2()) {
			step_start = vrdma_profile_tsc();
			req = vrdma_pending_take(req_id);
			vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_RESP_TAKE,
					  step_start, req_id);
		}
		if (req) {
			step_start = vrdma_profile_tsc();
			vrdma_pending_free(req);
			vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_RESP_FREE,
					  step_start, req_id);
		}
	} else if (vrdma_runtime_is_v2() &&
		   req->opcode == VRDMA_WR_RDMA_READ) {
		vrdma_pending_mark_resp_ready(req, completed_status,
					      completed_byte_len);
		if (vrdma_log_first_then_pow2(
			    &pending_resp_cq_retry_fail_warn_count)) {
			RTE_LOG(WARNING, VRDMA_DATA,
				"remote resp completion deferred: count=%llu req_id=%llu qpn=%u cqn=%u wr_id=0x%llx status=%u byte_len=%u ret=%d\n",
				(unsigned long long)pending_resp_cq_retry_fail_warn_count,
				(unsigned long long)req_id, req->qpn, req->send_cqn,
				(unsigned long long)req->wr_id, completed_status,
				completed_byte_len, ret);
		}
	} else {
		if (vrdma_runtime_is_v2()) {
			step_start = vrdma_profile_tsc();
			req = vrdma_pending_take(req_id);
			vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_RESP_TAKE,
					  step_start, req_id);
		}
		if (req) {
			step_start = vrdma_profile_tsc();
			vrdma_pending_free(req);
			vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_RESP_FREE,
					  step_start, req_id);
		}
	}
	vrdma_profile_add(VRDMA_DATA_PROF_REMOTE_RESP, prof_start, data_len);
	return 0;
}
