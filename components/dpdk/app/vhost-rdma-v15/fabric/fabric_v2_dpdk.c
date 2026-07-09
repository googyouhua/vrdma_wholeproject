/* SPDX-License-Identifier: BSD-3-Clause */

#include "../rdma_common.h"
#include "fabric.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <limits.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef __aarch64__
#include <arm_neon.h>
#endif

#include <rte_branch_prediction.h>
#include <rte_byteorder.h>
#include <rte_common.h>
#include <rte_cycles.h>
#include <rte_ether.h>
#include <rte_ethdev.h>
#include <rte_flow.h>
#include <rte_ip.h>
#include <rte_log.h>
#include <rte_memcpy.h>
#include <rte_tcp.h>
#include <rte_malloc.h>
#include <rte_mbuf.h>
#include <rte_mempool.h>
#include <rte_pause.h>
#include <rte_prefetch.h>

RTE_LOG_REGISTER_SUFFIX(vrdma_fabric_v2_logtype, vrdma_fabric_v2, INFO);
#define RTE_LOGTYPE_VRDMA_FABRIC_V2 vrdma_fabric_v2_logtype

#define VRDMA_V2_ETHERTYPE 0xA55A
#define VRDMA_FABRIC_TCP_PORT 5566U
#define VRDMA_V2_MAX_QUEUES 64
#define VRDMA_V2_NB_MBUF 32768
#define VRDMA_V2_MBUF_CACHE 256
#define VRDMA_V2_RX_DESC 4096
#define VRDMA_V2_TX_DESC 2048
#define VRDMA_V2_BURST 64
#define VRDMA_V2_RX_DRAIN_BUDGET 512
#define VRDMA_V2_SMALL_TX_BATCH_DEFAULT 32
#define VRDMA_V2_SMALL_TX_BATCH_MAX VRDMA_V2_BURST
#define VRDMA_V2_SMALL_TX_MAX_BYTES_DEFAULT 512
#define VRDMA_V2_SMALL_TX_FLUSH_MIN_DEFAULT 8
#define VRDMA_V2_SMALL_TX_FLUSH_DELAY_US_DEFAULT 2
#define VRDMA_V2_REASSEMBLY_SCAN_INTERVAL_MS 100
#define VRDMA_V2_HELLO_GID_MAX 16
#define VRDMA_V2_MAX_BACKENDS 64
#define VRDMA_V2_REQID_F_PRESENT 0x1
#define VRDMA_V2_FRAG_F_PRESENT 0x2
#define VRDMA_V2_PAIRED_NET_BUF_SIZE 4096
#define VRDMA_V2_REASSEMBLY_MAX 4096
#define VRDMA_V2_REASSEMBLY_RANGE_MAX 256
#define VRDMA_V2_REASSEMBLY_TIMEOUT_SEC 5
#define VRDMA_V2_TX_RETRY_MAX 4096
#define VRDMA_V2_STATS_LOG_INTERVAL_MS_DEFAULT 0
#define VRDMA_V2_FRAG_TX_PACE_EVERY_DEFAULT 0
#define VRDMA_V2_FRAG_TX_PACE_PAUSE_DEFAULT 0
#define VRDMA_V2_FRAG_WR_WINDOW_DEFAULT 4096
#define VRDMA_V2_FRAG_RESP_WINDOW_DEFAULT 4096
#define VRDMA_V2_FRAG_WR_TRACK_MAX 4096
#define VRDMA_V2_DIRECT_WR_RX_MIN_BYTES_DEFAULT 65536
#define VRDMA_V2_WR_ACK_BATCH_MAX 64
#define VRDMA_V2_WR_ACK_BATCH_MAX_DEFAULT 32
#define VRDMA_V2_WR_ACK_BATCH_FLUSH_MIN_DEFAULT 8
#define VRDMA_V2_WR_ACK_BATCH_FLUSH_DELAY_US_DEFAULT 2
#define VRDMA_V2_WR_TX_BATCH_MAX 64
#define VRDMA_V2_WR_TX_BATCH_MAX_DEFAULT 32
#define VRDMA_V2_WR_TX_BATCH_BUF_MAX 16384
#define VRDMA_V2_WR_TX_BATCH_HDR_LEN 4
#define VRDMA_V2_WR_TX_BATCH_BYTES_DEFAULT 8192
#define VRDMA_V2_WR_TX_BATCH_ITEM_MAX_DEFAULT 1024
#define VRDMA_V2_WR_TX_BATCH_FLUSH_MIN_DEFAULT 8
#define VRDMA_V2_WR_TX_BATCH_FLUSH_DELAY_US_DEFAULT 2
#define VRDMA_V2_COPY_AUTO_U64_MIN_BYTES 8192U

typedef uint64_t v2_u64_alias_t __attribute__((__may_alias__));

static const struct rte_ether_addr v2_broadcast_mac = {
	.addr_bytes = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff},
};

static bool
v2_env_flag_enabled(const char *name)
{
	const char *env = getenv(name);

	if (!env || env[0] == '\0')
		return false;
	if (strcmp(env, "0") == 0 ||
	    strcasecmp(env, "false") == 0 ||
	    strcasecmp(env, "no") == 0)
		return false;
	return true;
}

static bool
v2_disable_bridge_bypass(void)
{
	static int cached = -1;

	if (cached < 0)
		cached = v2_env_flag_enabled("VRDMA_V2_DISABLE_BRIDGE_BYPASS") ? 1 : 0;
	return cached != 0;
}

static bool
v2_direct_resp_rx_enabled(void)
{
	static int cached = -1;

	if (cached < 0)
		cached = v2_env_flag_enabled("VRDMA_V2_DIRECT_RESP_RX") ? 1 : 0;
	return cached != 0;
}

static bool
v2_direct_wr_rx_enabled(void)
{
	static int cached = -1;

	if (cached < 0)
		cached = v2_env_flag_enabled("VRDMA_V2_DIRECT_WR_RX") ? 1 : 0;
	return cached != 0;
}

static uint32_t
v2_env_u32_cached(const char *name, uint32_t defval, uint32_t minval,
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
v2_direct_wr_rx_min_bytes(void)
{
	static uint32_t cached = UINT32_MAX;

	return v2_env_u32_cached("VRDMA_V2_DIRECT_WR_RX_MIN_BYTES",
				 VRDMA_V2_DIRECT_WR_RX_MIN_BYTES_DEFAULT,
				 0, VRDMA_FABRIC_MAX_DATA, &cached);
}

static uint32_t
v2_rx_drain_budget(void)
{
	static uint32_t cached = UINT32_MAX;

	return v2_env_u32_cached("VRDMA_V2_RX_DRAIN_BUDGET",
				 VRDMA_V2_RX_DRAIN_BUDGET,
				 VRDMA_V2_BURST, 65536, &cached);
}

static uint32_t
v2_stats_log_interval_ms(void)
{
	static uint32_t cached = UINT32_MAX;

	return v2_env_u32_cached("VRDMA_V2_STATS_LOG_INTERVAL_MS",
				 VRDMA_V2_STATS_LOG_INTERVAL_MS_DEFAULT,
				 0, 600000, &cached);
}

static uint32_t
v2_frag_tx_pace_every(void)
{
	static uint32_t cached = UINT32_MAX;

	return v2_env_u32_cached("VRDMA_V2_FRAG_TX_PACE_EVERY",
				 VRDMA_V2_FRAG_TX_PACE_EVERY_DEFAULT,
				 0, 1024, &cached);
}

static uint32_t
v2_frag_tx_pace_pause(void)
{
	static uint32_t cached = UINT32_MAX;

	return v2_env_u32_cached("VRDMA_V2_FRAG_TX_PACE_PAUSE",
				 VRDMA_V2_FRAG_TX_PACE_PAUSE_DEFAULT,
				 0, 1000000, &cached);
}

enum v2_copy_backend_mode {
	V2_COPY_BACKEND_LIBC = 0,
	V2_COPY_BACKEND_U64,
	V2_COPY_BACKEND_RTE,
	V2_COPY_BACKEND_NEON,
};

static const char *
v2_copy_backend_name(int mode)
{
	switch (mode) {
	case V2_COPY_BACKEND_U64:
		return "u64";
	case V2_COPY_BACKEND_RTE:
		return "rte";
	case V2_COPY_BACKEND_NEON:
		return "neon";
	case V2_COPY_BACKEND_LIBC:
	default:
		return "libc";
	}
}

static int
v2_copy_backend_mode(void)
{
	static int cached = -1;
	static int logged;
	static int auto_u64_default;
	const char *env;

	if (cached < 0) {
		cached = V2_COPY_BACKEND_LIBC;
		auto_u64_default = 0;
		env = getenv("VRDMA_V2_COPY_BACKEND");
		if (env && env[0] != '\0') {
			if (strcmp(env, "u64") == 0)
				cached = V2_COPY_BACKEND_U64;
			else if (strcmp(env, "rte") == 0)
				cached = V2_COPY_BACKEND_RTE;
#ifdef __aarch64__
			else if (strcmp(env, "neon") == 0)
				cached = V2_COPY_BACKEND_NEON;
#endif
		} else {
#ifdef __aarch64__
			auto_u64_default = 1;
#endif
		}
	}

	if (!logged) {
		if (auto_u64_default && cached == V2_COPY_BACKEND_LIBC) {
			RTE_LOG(INFO, VRDMA_FABRIC_V2,
				"copy backend selected: libc(auto-u64-mismatch-aware threshold=%u)\n",
				VRDMA_V2_COPY_AUTO_U64_MIN_BYTES);
		} else {
			RTE_LOG(INFO, VRDMA_FABRIC_V2,
				"copy backend selected: %s\n",
				v2_copy_backend_name(cached));
		}
		logged = 1;
	}
	return cached;
}

static inline void
v2_copy_bytes_u64(void *dst, const void *src, size_t len)
{
	uint8_t *d = dst;
	const uint8_t *s = src;

	while (len >= 32) {
		*(v2_u64_alias_t *)(void *)(d + 0) =
			*(const v2_u64_alias_t *)(const void *)(s + 0);
		*(v2_u64_alias_t *)(void *)(d + 8) =
			*(const v2_u64_alias_t *)(const void *)(s + 8);
		*(v2_u64_alias_t *)(void *)(d + 16) =
			*(const v2_u64_alias_t *)(const void *)(s + 16);
		*(v2_u64_alias_t *)(void *)(d + 24) =
			*(const v2_u64_alias_t *)(const void *)(s + 24);
		d += 32;
		s += 32;
		len -= 32;
	}

	while (len >= 8) {
		*(v2_u64_alias_t *)(void *)d =
			*(const v2_u64_alias_t *)(const void *)s;
		d += 8;
		s += 8;
		len -= 8;
	}

	while (len > 0) {
		*d++ = *s++;
		len--;
	}
}

#ifdef __aarch64__
static bool
v2_copy_backend_auto_u64_enabled(void)
{
	static int cached = -1;

	if (cached < 0) {
		(void)v2_copy_backend_mode();
		cached = 0;
		if (getenv("VRDMA_V2_COPY_BACKEND") == NULL ||
		    getenv("VRDMA_V2_COPY_BACKEND")[0] == '\0')
			cached = 1;
	}

	return cached != 0;
}

static inline bool
v2_copy_bytes_prefers_u64(const void *dst, const void *src, size_t len)
{
	uintptr_t d = (uintptr_t)dst;
	uintptr_t s = (uintptr_t)src;

	if (len >= VRDMA_V2_COPY_AUTO_U64_MIN_BYTES)
		return true;

	/* The aarch64 hot path is much slower when src/dst relative alignment mismatches. */
	return ((d ^ s) & 0x3fU) != 0;
}

static inline void
v2_copy_bytes_neon(void *dst, const void *src, size_t len)
{
	uint8_t *d = dst;
	const uint8_t *s = src;

	while (len >= 64) {
		uint8x16_t v0 = vld1q_u8(s + 0);
		uint8x16_t v1 = vld1q_u8(s + 16);
		uint8x16_t v2 = vld1q_u8(s + 32);
		uint8x16_t v3 = vld1q_u8(s + 48);

		vst1q_u8(d + 0, v0);
		vst1q_u8(d + 16, v1);
		vst1q_u8(d + 32, v2);
		vst1q_u8(d + 48, v3);
		d += 64;
		s += 64;
		len -= 64;
	}

	while (len >= 16) {
		uint8x16_t v = vld1q_u8(s);

		vst1q_u8(d, v);
		d += 16;
		s += 16;
		len -= 16;
	}

	if (len > 0)
		v2_copy_bytes_u64(d, s, len);
}
#endif

static inline void
v2_copy_bytes(void *dst, const void *src, size_t len)
{
	switch (v2_copy_backend_mode()) {
	case V2_COPY_BACKEND_U64:
		v2_copy_bytes_u64(dst, src, len);
		return;
	case V2_COPY_BACKEND_RTE:
		rte_memcpy(dst, src, len);
		return;
#ifdef __aarch64__
	case V2_COPY_BACKEND_NEON:
		v2_copy_bytes_neon(dst, src, len);
		return;
#endif
	case V2_COPY_BACKEND_LIBC:
	default:
#ifdef __aarch64__
		if (v2_copy_backend_auto_u64_enabled() &&
		    v2_copy_bytes_prefers_u64(dst, src, len)) {
			v2_copy_bytes_u64(dst, src, len);
			return;
		}
#endif
		memcpy(dst, src, len);
		return;
	}
}

static uint32_t
v2_frag_wr_window(void)
{
	static uint32_t cached = UINT32_MAX;

	return v2_env_u32_cached("VRDMA_V2_FRAG_WR_WINDOW",
				 VRDMA_V2_FRAG_WR_WINDOW_DEFAULT,
				 0, VRDMA_V2_FRAG_WR_TRACK_MAX, &cached);
}

static uint32_t
v2_frag_resp_window(void)
{
	static uint32_t cached = UINT32_MAX;

	return v2_env_u32_cached("VRDMA_V2_FRAG_RESP_WINDOW",
				 VRDMA_V2_FRAG_RESP_WINDOW_DEFAULT,
				 0, VRDMA_V2_FRAG_WR_TRACK_MAX, &cached);
}

static bool
v2_small_tx_batch_enabled(void)
{
	static int cached = -1;
	const char *env;

	if (cached >= 0)
		return cached != 0;

	env = getenv("VRDMA_V2_SMALL_TX_BATCH");
	cached = (!env || env[0] == '\0' || strcmp(env, "0") != 0) ? 1 : 0;
	return cached != 0;
}

static uint16_t
v2_small_tx_batch_max(void)
{
	static uint16_t cached;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached)
		return cached;

	env = getenv("VRDMA_V2_SMALL_TX_BATCH_MAX");
	if (!env || env[0] == '\0') {
		cached = VRDMA_V2_SMALL_TX_BATCH_DEFAULT;
		return cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env || val == 0)
		val = VRDMA_V2_SMALL_TX_BATCH_DEFAULT;
	if (val > VRDMA_V2_SMALL_TX_BATCH_MAX)
		val = VRDMA_V2_SMALL_TX_BATCH_MAX;
	cached = (uint16_t)val;
	return cached;
}

static uint32_t
v2_small_tx_max_bytes(void)
{
	static uint32_t cached;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached)
		return cached;

	env = getenv("VRDMA_V2_SMALL_TX_MAX_BYTES");
	if (!env || env[0] == '\0') {
		cached = VRDMA_V2_SMALL_TX_MAX_BYTES_DEFAULT;
		return cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env || val == 0)
		val = VRDMA_V2_SMALL_TX_MAX_BYTES_DEFAULT;
	if (val > UINT16_MAX)
		val = UINT16_MAX;
	cached = (uint32_t)val;
	return cached;
}

static bool
v2_small_tx_defer_flush_enabled(void)
{
	static int cached = -1;
	const char *env;

	if (cached >= 0)
		return cached != 0;

	env = getenv("VRDMA_V2_SMALL_TX_DEFER_FLUSH");
	cached = (env && env[0] != '\0' && strcmp(env, "0") != 0) ? 1 : 0;
	return cached != 0;
}

static uint16_t
v2_small_tx_flush_min(void)
{
	static uint16_t cached;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached)
		return cached;

	env = getenv("VRDMA_V2_SMALL_TX_FLUSH_MIN");
	if (!env || env[0] == '\0') {
		cached = VRDMA_V2_SMALL_TX_FLUSH_MIN_DEFAULT;
		return cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env)
		val = VRDMA_V2_SMALL_TX_FLUSH_MIN_DEFAULT;
	if (val == 0)
		val = 1;
	if (val > VRDMA_V2_SMALL_TX_BATCH_MAX)
		val = VRDMA_V2_SMALL_TX_BATCH_MAX;
	cached = (uint16_t)val;
	return cached;
}

static uint64_t
v2_small_tx_flush_delay_tsc(void)
{
	static uint64_t cached = UINT64_MAX;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached != UINT64_MAX)
		return cached;

	env = getenv("VRDMA_V2_SMALL_TX_FLUSH_DELAY_US");
	if (!env || env[0] == '\0') {
		val = VRDMA_V2_SMALL_TX_FLUSH_DELAY_US_DEFAULT;
	} else {
		val = strtoul(env, &end, 0);
		if (end == env)
			val = VRDMA_V2_SMALL_TX_FLUSH_DELAY_US_DEFAULT;
	}

	cached = (rte_get_tsc_hz() * val) / 1000000ULL;
	if (val && cached == 0)
		cached = 1;
	return cached;
}

static bool
v2_wr_ack_batch_enabled(void)
{
	static int cached = -1;

	if (cached < 0)
		cached = v2_env_flag_enabled("VRDMA_V2_WR_ACK_BATCH") ? 1 : 0;
	return cached != 0;
}

static bool
v2_wr_ack_flush_on_tx_enabled(void)
{
	static int cached = -1;
	const char *env;

	if (cached >= 0)
		return cached != 0;

	env = getenv("VRDMA_V2_WR_ACK_FLUSH_ON_TX");
	cached = (!env || env[0] == '\0' || strcmp(env, "0") != 0) ? 1 : 0;
	return cached != 0;
}

static uint32_t
v2_wr_ack_batch_max(void)
{
	static uint32_t cached = UINT32_MAX;

	return v2_env_u32_cached("VRDMA_V2_WR_ACK_BATCH_MAX",
				 VRDMA_V2_WR_ACK_BATCH_MAX_DEFAULT,
				 1, VRDMA_V2_WR_ACK_BATCH_MAX, &cached);
}

static uint32_t
v2_wr_ack_batch_flush_min(void)
{
	static uint32_t cached = UINT32_MAX;

	return v2_env_u32_cached("VRDMA_V2_WR_ACK_BATCH_FLUSH_MIN",
				 VRDMA_V2_WR_ACK_BATCH_FLUSH_MIN_DEFAULT,
				 1, VRDMA_V2_WR_ACK_BATCH_MAX, &cached);
}

static uint64_t
v2_wr_ack_batch_flush_delay_tsc(void)
{
	static uint64_t cached = UINT64_MAX;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached != UINT64_MAX)
		return cached;

	env = getenv("VRDMA_V2_WR_ACK_BATCH_FLUSH_DELAY_US");
	if (!env || env[0] == '\0') {
		val = VRDMA_V2_WR_ACK_BATCH_FLUSH_DELAY_US_DEFAULT;
	} else {
		val = strtoul(env, &end, 0);
		if (end == env)
			val = VRDMA_V2_WR_ACK_BATCH_FLUSH_DELAY_US_DEFAULT;
	}

	cached = (rte_get_tsc_hz() * val) / 1000000ULL;
	if (val && cached == 0)
		cached = 1;
	return cached;
}

static bool
v2_wr_tx_batch_enabled(void)
{
	static int cached = -1;

	if (cached < 0)
		cached = v2_env_flag_enabled("VRDMA_V2_WR_TX_BATCH") ? 1 : 0;
	return cached != 0;
}

static uint32_t
v2_wr_tx_batch_max(void)
{
	static uint32_t cached = UINT32_MAX;

	return v2_env_u32_cached("VRDMA_V2_WR_TX_BATCH_MAX",
				 VRDMA_V2_WR_TX_BATCH_MAX_DEFAULT,
				 1, VRDMA_V2_WR_TX_BATCH_MAX, &cached);
}

static uint32_t
v2_wr_tx_batch_item_max(void)
{
	static uint32_t cached = UINT32_MAX;

	return v2_env_u32_cached("VRDMA_V2_WR_TX_BATCH_ITEM_MAX",
				 VRDMA_V2_WR_TX_BATCH_ITEM_MAX_DEFAULT,
				 0, VRDMA_FABRIC_MAX_DATA, &cached);
}

static uint32_t
v2_wr_tx_batch_bytes(void)
{
	static uint32_t cached = UINT32_MAX;

	return v2_env_u32_cached("VRDMA_V2_WR_TX_BATCH_BYTES",
				 VRDMA_V2_WR_TX_BATCH_BYTES_DEFAULT,
				 VRDMA_V2_WR_TX_BATCH_HDR_LEN,
				 VRDMA_V2_WR_TX_BATCH_BUF_MAX, &cached);
}

static uint32_t
v2_wr_tx_batch_flush_min(void)
{
	static uint32_t cached = UINT32_MAX;

	return v2_env_u32_cached("VRDMA_V2_WR_TX_BATCH_FLUSH_MIN",
				 VRDMA_V2_WR_TX_BATCH_FLUSH_MIN_DEFAULT,
				 1, VRDMA_V2_WR_TX_BATCH_MAX, &cached);
}

static uint64_t
v2_wr_tx_batch_flush_delay_tsc(void)
{
	static uint64_t cached = UINT64_MAX;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached != UINT64_MAX)
		return cached;

	env = getenv("VRDMA_V2_WR_TX_BATCH_FLUSH_DELAY_US");
	if (!env || env[0] == '\0') {
		val = VRDMA_V2_WR_TX_BATCH_FLUSH_DELAY_US_DEFAULT;
	} else {
		val = strtoul(env, &end, 0);
		if (end == env)
			val = VRDMA_V2_WR_TX_BATCH_FLUSH_DELAY_US_DEFAULT;
	}

	cached = (rte_get_tsc_hz() * val) / 1000000ULL;
	if (val && cached == 0)
		cached = 1;
	return cached;
}

enum vrdma_v2_msg_type {
	VRDMA_V2_MSG_HELLO = 1,
	VRDMA_V2_MSG_HELLO_ACK = 2,
	VRDMA_V2_MSG_WR = 3,
	VRDMA_V2_MSG_WR_RESP = 4,
	VRDMA_V2_MSG_QP_REG = 5,
	VRDMA_V2_MSG_QP_UNREG = 6,
	VRDMA_V2_MSG_GID_REG = 7,
	VRDMA_V2_MSG_GID_UNREG = 8,
	VRDMA_V2_MSG_MR_REG = 9,
	VRDMA_V2_MSG_MR_UNREG = 10,
	VRDMA_V2_MSG_FRAG_ACK = 11,
	VRDMA_V2_MSG_WR_ACK_BATCH = 12,
	VRDMA_V2_MSG_WR_BATCH = 13,
};

struct vrdma_v2_hdr {
	uint8_t version;
	uint8_t msg_type;
	uint16_t hdr_len;
	uint16_t payload_len;
	uint16_t flags;
	uint32_t src_backend;
	uint32_t dst_backend;
} __rte_packed;

struct vrdma_v2_hello {
	uint8_t gid[VRDMA_V2_HELLO_GID_MAX];
	uint16_t gid_len;
	uint16_t reserved;
} __rte_packed;

struct vrdma_v2_frag_hdr {
	uint32_t frag_id;
	uint32_t total_len;
	uint32_t offset;
} __rte_packed;

struct vrdma_v2_frag_ack {
	uint64_t req_id;
	uint32_t frag_id;
	uint32_t frag_count;
	uint8_t msg_type;
	uint8_t reserved[7];
} __rte_packed;

struct vrdma_v2_wr_ack_batch_msg {
	uint16_t count;
	uint16_t reserved;
} __rte_packed;

struct vrdma_v2_wr_batch_msg {
	uint16_t count;
	uint16_t reserved;
} __rte_packed;

struct vrdma_v2_wr_batch_entry {
	uint64_t req_id;
	uint32_t data_len;
	uint32_t reserved;
	struct vrdma_fabric_wr_msg wr;
} __rte_packed;

struct vrdma_v2_peer {
	bool seen;
	bool ready;
	int backend_id;
	uint8_t gid[VRDMA_V2_HELLO_GID_MAX];
	uint16_t gid_len;
	struct rte_ether_addr mac;
};

struct vrdma_v2_gid_route {
	int backend_id;
	uint8_t gid[16];
	bool valid;
};

struct vrdma_v2_remote {
	int backend_id;
	struct vrdma_remote_mr *mrs[VRDMA_MAX_MR];
};

struct vrdma_v2_reassembly_range {
	uint32_t offset;
	uint32_t len;
};

struct vrdma_v2_iov_cursor {
	int idx;
	uint32_t pos;
};

struct vrdma_v2_stats {
	uint64_t hello_tx;
	uint64_t hello_ack_tx;
	uint64_t hello_rx;
	uint64_t hello_ack_rx;
	uint64_t wr_tx;
	uint64_t wr_rx;
	uint64_t wr_resp_tx;
	uint64_t wr_resp_rx;
	uint64_t wr_ack_batch_tx;
	uint64_t wr_ack_batch_rx;
	uint64_t wr_ack_batch_items_tx;
	uint64_t wr_ack_batch_items_rx;
	uint64_t wr_batch_tx;
	uint64_t wr_batch_rx;
	uint64_t wr_batch_items_tx;
	uint64_t wr_batch_items_rx;
	uint64_t rx_drop;
	uint64_t pf_to_tap_tx;
	uint64_t pf_to_tap_drop;
	uint64_t tap_to_pf_tx;
	uint64_t tap_to_pf_drop;
	uint64_t frag_tx;
	uint64_t frag_rx;
	uint64_t frag_reassembly_drop;
	uint64_t frag_reassembly_oom;
	uint64_t frag_reassembly_invalid;
	uint64_t tx_retry;
	uint64_t tx_retry_fail;
	uint64_t tx_alloc_fail;
	uint64_t direct_resp_complete_fail;
	uint64_t frag_wr_window_defer;
	uint64_t frag_wr_precheck_defer;
	uint64_t frag_wr_window_release;
	uint64_t frag_wr_window_unknown_resp;
	uint64_t frag_resp_window_defer;
	uint64_t frag_resp_window_release;
	uint64_t frag_resp_ack_tx;
	uint64_t frag_resp_ack_rx;
	uint64_t frag_resp_ack_unknown;
};

struct vrdma_v2_paired_net {
	bool enabled;
	int fd;
	uint32_t ifindex;
	char ifname[IFNAMSIZ];
	bool bridge_bypass;
	char bridge_name[IFNAMSIZ];
	bool paired_mac_valid;
	struct rte_ether_addr paired_mac;
	uint64_t next_retry_tsc;
};

struct vrdma_v2_tx_batch {
	struct rte_mbuf *pkts[VRDMA_V2_SMALL_TX_BATCH_MAX];
	uint16_t count;
	uint64_t first_tsc;
};

struct vrdma_v2_wr_ack_batch {
	uint64_t req_ids[VRDMA_V2_WR_ACK_BATCH_MAX];
	uint16_t count;
	int dst_backend;
	uint64_t first_tsc;
};

struct vrdma_v2_wr_tx_batch {
	uint8_t buf[VRDMA_V2_WR_TX_BATCH_BUF_MAX];
	uint32_t len;
	uint16_t count;
	int dst_backend;
	uint64_t first_tsc;
};

struct vrdma_v2_frag_wr_track {
	uint64_t req_id;
	uint32_t frag_count;
};

struct vrdma_v2_reassembly {
	bool in_use;
	uint8_t msg_type;
	int32_t src_backend;
	uint64_t req_id;
	uint32_t frag_id;
	uint32_t total_len;
	uint32_t received_len;
	uint8_t *buf;
	uint64_t last_tsc;
	uint16_t range_cnt;
	struct vrdma_v2_reassembly_range ranges[VRDMA_V2_REASSEMBLY_RANGE_MAX];
	bool direct_resp;
	struct vrdma_remote_resp_direct_ctx direct_resp_ctx;
	struct iovec direct_resp_iov[VRDMA_FABRIC_IOV_MAX];
	int direct_resp_iovcnt;
	struct vrdma_v2_iov_cursor direct_resp_iov_cursor;
	uint32_t direct_resp_status;
	uint32_t direct_resp_data_len;
	uint32_t direct_resp_copied_len;
	bool direct_wr;
	struct vrdma_fabric_wr_msg direct_wr_msg;
	struct iovec direct_wr_iov[VRDMA_FABRIC_IOV_MAX];
	int direct_wr_iovcnt;
	struct vrdma_v2_iov_cursor direct_wr_iov_cursor;
	uint32_t direct_wr_expected_len;
	uint32_t direct_wr_copied_len;
};

struct vrdma_v2_state {
	bool initialized;
	uint16_t port_id;
	uint16_t queue_num;
	uint16_t mtu;
	int backend_id;
	struct rte_mempool *mbuf_pool;
	struct rte_ether_addr local_mac;
	bool peer_mac_configured;
	struct rte_ether_addr configured_peer_mac;
	struct rte_flow *rx_flow;
	bool hybrid_rx_isolate;
	struct vrdma_v2_peer peer;
	struct vrdma_fabric_peer *peer_table[VRDMA_MAX_QP];
	struct vrdma_fabric_peer *peer_remote_table[VRDMA_MAX_QP];
	uint64_t local_qp_gen[VRDMA_MAX_QP];
	uint32_t next_frag_id;
	int remote_qpn_backend_hint[VRDMA_MAX_QP];
	struct vrdma_v2_gid_route gid_routes[VRDMA_V2_MAX_BACKENDS * VRDMA_MAX_GID];
	struct vrdma_v2_remote remotes[VRDMA_V2_MAX_BACKENDS];
	struct vrdma_v2_reassembly reassembly[VRDMA_V2_REASSEMBLY_MAX];
	struct vrdma_v2_reassembly *reassembly_last;
	struct vrdma_v2_stats stats;
	struct vrdma_v2_paired_net paired_net;
	bool paired_mac_port_installed;
	struct rte_ether_addr paired_mac_port_addr;
	struct vrdma_v2_tx_batch small_tx;
	struct vrdma_v2_wr_ack_batch wr_ack_batch;
	struct vrdma_v2_wr_tx_batch wr_tx_batch;
	struct vrdma_v2_frag_wr_track frag_wr_track[VRDMA_V2_FRAG_WR_TRACK_MAX];
	struct vrdma_v2_frag_wr_track frag_resp_track[VRDMA_V2_FRAG_WR_TRACK_MAX];
	uint32_t frag_wr_inflight;
	uint32_t frag_resp_inflight;
	uint64_t next_reassembly_scan_tsc;
	uint64_t next_stats_log_tsc;
};

static struct vrdma_v2_state g_v2;
static uint64_t v2_wr_resp_rx_diag_count;
static uint64_t v2_tx_alloc_fail_warn_count;
static uint64_t v2_frag_tx_fail_warn_count;
static uint64_t v2_reassembly_oom_warn_count;
static uint64_t v2_reassembly_invalid_warn_count;
static uint64_t v2_reassembly_timeout_warn_count;

static int v2_send_packet(uint8_t msg_type, int dst_backend,
			  const void *meta, uint16_t meta_len,
			  const struct iovec *payload_iov,
			  int payload_iovcnt, uint32_t payload_len,
			  uint64_t req_id, uint16_t extra_flags);
static int v2_flush_wr_tx_batch_if_due(bool force);
static int v2_send_resp(int dst_backend, uint64_t req_id, uint32_t status,
			const void *data, uint32_t data_len);
static int v2_send_msg_with_optional_frag(uint8_t msg_type, int dst_backend,
					  uint64_t req_id,
					  const struct iovec *payload_iov,
					  int payload_iovcnt,
					  uint32_t payload_len);

enum vrdma_v2_profile_slot {
	VRDMA_V2_PROF_SEND_PACKET,
	VRDMA_V2_PROF_TX_ALLOC,
	VRDMA_V2_PROF_TX_COPY,
	VRDMA_V2_PROF_TX_BURST,
	VRDMA_V2_PROF_SEND_MSG,
	VRDMA_V2_PROF_SLICE_IOV,
	VRDMA_V2_PROF_REASSEMBLY_FEED,
	VRDMA_V2_PROF_POLL,
	VRDMA_V2_PROF_HANDLE_WR,
	VRDMA_V2_PROF_HANDLE_RESP,
	VRDMA_V2_PROF_DIRECT_RESP_PREP,
	VRDMA_V2_PROF_DIRECT_RESP_COPY,
	VRDMA_V2_PROF_DIRECT_RESP_COMPLETE,
	VRDMA_V2_PROF_DIRECT_WR_PREP,
	VRDMA_V2_PROF_DIRECT_WR_COPY,
	VRDMA_V2_PROF_DIRECT_WR_COMPLETE,
	VRDMA_V2_PROF_TX_BATCH_FLUSH,
	VRDMA_V2_PROF_MAX,
};

struct vrdma_v2_profile_stat {
	uint64_t count;
	uint64_t cycles;
	uint64_t bytes;
	uint64_t aux0;
	uint64_t aux1;
};

static struct vrdma_v2_profile_stat v2_profile_stats[VRDMA_V2_PROF_MAX];

static const char *
v2_profile_name(enum vrdma_v2_profile_slot slot)
{
	switch (slot) {
	case VRDMA_V2_PROF_SEND_PACKET:
		return "send_packet";
	case VRDMA_V2_PROF_TX_ALLOC:
		return "tx_alloc";
	case VRDMA_V2_PROF_TX_COPY:
		return "tx_copy";
	case VRDMA_V2_PROF_TX_BURST:
		return "tx_burst";
	case VRDMA_V2_PROF_SEND_MSG:
		return "send_msg";
	case VRDMA_V2_PROF_SLICE_IOV:
		return "slice_iov";
	case VRDMA_V2_PROF_REASSEMBLY_FEED:
		return "reassembly_feed";
	case VRDMA_V2_PROF_POLL:
		return "poll";
	case VRDMA_V2_PROF_HANDLE_WR:
		return "handle_wr";
	case VRDMA_V2_PROF_HANDLE_RESP:
		return "handle_resp";
	case VRDMA_V2_PROF_DIRECT_RESP_PREP:
		return "direct_resp_prep";
	case VRDMA_V2_PROF_DIRECT_RESP_COPY:
		return "direct_resp_copy";
	case VRDMA_V2_PROF_DIRECT_RESP_COMPLETE:
		return "direct_resp_complete";
	case VRDMA_V2_PROF_DIRECT_WR_PREP:
		return "direct_wr_prep";
	case VRDMA_V2_PROF_DIRECT_WR_COPY:
		return "direct_wr_copy";
	case VRDMA_V2_PROF_DIRECT_WR_COMPLETE:
		return "direct_wr_complete";
	case VRDMA_V2_PROF_TX_BATCH_FLUSH:
		return "tx_batch_flush";
	default:
		return "unknown";
	}
}

static void
v2_profile_add_detail(enum vrdma_v2_profile_slot slot, uint64_t start,
		      uint64_t bytes, uint64_t aux0, uint64_t aux1)
{
	struct vrdma_v2_profile_stat *s;
	uint64_t interval;
	uint64_t avg_cycles;
	uint64_t avg_bytes;
	uint64_t avg_aux0;
	uint64_t avg_aux1;
	uint64_t avg_ns;
	uint64_t hz;

	if (!start || slot >= VRDMA_V2_PROF_MAX)
		return;

	s = &v2_profile_stats[slot];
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

	RTE_LOG(WARNING, VRDMA_FABRIC_V2,
		"profile fabric_v2 %-18s count=%llu avg_cycles=%llu avg_ns=%llu avg_bytes=%llu avg_aux0=%llu avg_aux1=%llu\n",
		v2_profile_name(slot),
		(unsigned long long)s->count,
		(unsigned long long)avg_cycles,
		(unsigned long long)avg_ns,
		(unsigned long long)avg_bytes,
		(unsigned long long)avg_aux0,
		(unsigned long long)avg_aux1);
}

static void
v2_profile_add(enum vrdma_v2_profile_slot slot, uint64_t start, uint64_t bytes)
{
	v2_profile_add_detail(slot, start, bytes, 0, 0);
}

static int v2_flush_tx(void);

static bool
v2_log_first_then_pow2(uint64_t *counter)
{
	uint64_t n;

	if (!counter)
		return true;
	n = ++*counter;
	return n <= 16 || (n & (n - 1)) == 0;
}

static int
v2_tx_burst_retry(struct rte_mbuf **pkts, uint16_t count)
{
	uint16_t sent = 0;
	uint32_t retry = 0;

	if (count == 0)
		return 0;

	while (sent < count) {
		uint16_t nb_tx;

		nb_tx = rte_eth_tx_burst(g_v2.port_id, 0, &pkts[sent],
					 count - sent);
		if (nb_tx) {
			sent += nb_tx;
			retry = 0;
			continue;
		}
		if (retry++ >= VRDMA_V2_TX_RETRY_MAX)
			break;
		rte_pause();
	}

	if (sent == count)
		return 0;

	g_v2.stats.tx_retry += retry;
	g_v2.stats.tx_retry_fail++;
	while (sent < count)
		rte_pktmbuf_free(pkts[sent++]);
	return -EIO;
}

static int
v2_flush_small_tx_batch(void)
{
	struct vrdma_v2_tx_batch *batch = &g_v2.small_tx;
	uint64_t prof_start;
	uint16_t count;
	int ret;

	if (batch->count == 0)
		return 0;

	count = batch->count;
	batch->count = 0;
	batch->first_tsc = 0;
	prof_start = vrdma_profile_tsc();
	ret = v2_tx_burst_retry(batch->pkts, count);
	memset(batch->pkts, 0, count * sizeof(batch->pkts[0]));
	v2_profile_add_detail(VRDMA_V2_PROF_TX_BATCH_FLUSH, prof_start,
			      count, ret == 0 ? count : 0, ret);
	return ret;
}

static int
v2_flush_wr_ack_batch(void)
{
	struct vrdma_v2_wr_ack_batch *batch = &g_v2.wr_ack_batch;
	struct vrdma_v2_wr_ack_batch_msg msg;
	struct iovec iov[2];
	uint16_t count;
	int ret;

	if (batch->count == 0)
		return 0;

	count = batch->count;
	memset(&msg, 0, sizeof(msg));
	msg.count = count;
	iov[0].iov_base = &msg;
	iov[0].iov_len = sizeof(msg);
	iov[1].iov_base = batch->req_ids;
	iov[1].iov_len = count * sizeof(batch->req_ids[0]);

	batch->count = 0;
	batch->first_tsc = 0;
	ret = v2_send_packet(VRDMA_V2_MSG_WR_ACK_BATCH, batch->dst_backend,
			     NULL, 0, iov, 2, sizeof(msg) + iov[1].iov_len,
			     0, 0);
	if (ret == 0) {
		g_v2.stats.wr_ack_batch_tx++;
		g_v2.stats.wr_ack_batch_items_tx += count;
	} else {
		uint16_t i;

		for (i = 0; i < count; i++) {
			struct vrdma_fabric_resp_msg resp;
			struct iovec resp_iov;

			memset(&resp, 0, sizeof(resp));
			resp.status = 0;
			resp.data_len = 0;
			resp_iov.iov_base = &resp;
			resp_iov.iov_len = sizeof(resp);
			ret = v2_send_msg_with_optional_frag(VRDMA_V2_MSG_WR_RESP,
							     batch->dst_backend,
							     batch->req_ids[i],
							     &resp_iov, 1,
							     sizeof(resp));
			if (ret != 0)
				break;
		}
	}
	memset(batch->req_ids, 0, count * sizeof(batch->req_ids[0]));
	return ret;
}

static int
v2_flush_wr_ack_batch_if_due(bool force)
{
	struct vrdma_v2_wr_ack_batch *batch = &g_v2.wr_ack_batch;
	uint64_t delay;
	uint64_t now;

	if (batch->count == 0)
		return 0;
	if (force || batch->count >= v2_wr_ack_batch_flush_min())
		return v2_flush_wr_ack_batch();

	delay = v2_wr_ack_batch_flush_delay_tsc();
	if (delay == 0)
		return v2_flush_wr_ack_batch();

	now = rte_get_tsc_cycles();
	if (!batch->first_tsc) {
		batch->first_tsc = now;
		return 0;
	}
	if (now - batch->first_tsc >= delay)
		return v2_flush_wr_ack_batch();
	return 0;
}

static int
v2_queue_wr_ack(int dst_backend, uint64_t req_id)
{
	struct vrdma_v2_wr_ack_batch *batch = &g_v2.wr_ack_batch;
	int ret;

	if (!v2_wr_ack_batch_enabled() || !req_id)
		return -EOPNOTSUPP;
	if (!g_v2.peer.ready)
		return -EAGAIN;
	if (batch->count && batch->dst_backend != dst_backend) {
		ret = v2_flush_wr_ack_batch();
		if (ret != 0)
			return ret;
	}
	if (batch->count >= v2_wr_ack_batch_max()) {
		ret = v2_flush_wr_ack_batch();
		if (ret != 0)
			return ret;
	}
	if (batch->count == 0) {
		batch->dst_backend = dst_backend;
		batch->first_tsc = rte_get_tsc_cycles();
	}
	batch->req_ids[batch->count++] = req_id;
	return v2_flush_wr_ack_batch_if_due(false);
}

static int
v2_queue_wr_ack_many(int dst_backend, const uint64_t *req_ids, uint16_t count)
{
	struct vrdma_v2_wr_ack_batch *batch = &g_v2.wr_ack_batch;
	uint16_t i;
	int ret;

	if (!v2_wr_ack_batch_enabled() || !req_ids || count == 0)
		return -EOPNOTSUPP;
	if (!g_v2.peer.ready)
		return -EAGAIN;

	for (i = 0; i < count; i++) {
		if (!req_ids[i])
			continue;
		if (batch->count && batch->dst_backend != dst_backend) {
			ret = v2_flush_wr_ack_batch();
			if (ret != 0)
				return ret;
		}
		if (batch->count >= v2_wr_ack_batch_max()) {
			ret = v2_flush_wr_ack_batch();
			if (ret != 0)
				return ret;
		}
		if (batch->count == 0) {
			batch->dst_backend = dst_backend;
			batch->first_tsc = rte_get_tsc_cycles();
		}
		batch->req_ids[batch->count++] = req_ids[i];
	}

	return v2_flush_wr_ack_batch_if_due(false);
}

static uint32_t
v2_wr_tx_batch_effective_bytes(void)
{
	uint32_t bytes = v2_wr_tx_batch_bytes();
	uint32_t mtu_room = 0;

	if (g_v2.mtu > sizeof(struct vrdma_v2_hdr))
		mtu_room = g_v2.mtu - sizeof(struct vrdma_v2_hdr);
	if (mtu_room && bytes > mtu_room)
		bytes = mtu_room;
	return bytes;
}

static void
v2_wr_tx_batch_reset(struct vrdma_v2_wr_tx_batch *batch)
{
	if (!batch)
		return;
	batch->len = 0;
	batch->count = 0;
	batch->dst_backend = -1;
	batch->first_tsc = 0;
}

static int
v2_wr_tx_batch_copy_iov(uint8_t *dst, const struct iovec *payload_iov,
			int payload_iovcnt, uint32_t data_len)
{
	uint32_t copied = 0;
	int i;

	if (!data_len)
		return 0;
	if (!dst || !payload_iov || payload_iovcnt <= 0)
		return -EINVAL;

	for (i = 0; i < payload_iovcnt; i++) {
		size_t len = payload_iov[i].iov_len;

		if (!len)
			continue;
		if (!payload_iov[i].iov_base)
			return -EINVAL;
		if (len > data_len - copied)
			return -EINVAL;
		memcpy(dst + copied, payload_iov[i].iov_base, len);
		copied += len;
		if (copied == data_len)
			break;
	}

	return copied == data_len ? 0 : -EINVAL;
}

static int
v2_flush_wr_tx_batch(void)
{
	struct vrdma_v2_wr_tx_batch *batch = &g_v2.wr_tx_batch;
	struct vrdma_v2_wr_batch_msg *msg;
	struct iovec iov;
	uint16_t count;
	uint32_t len;
	int dst_backend;
	int ret;

	if (batch->count == 0)
		return 0;

	count = batch->count;
	len = batch->len;
	dst_backend = batch->dst_backend;
	msg = (struct vrdma_v2_wr_batch_msg *)(uintptr_t)batch->buf;
	msg->count = count;
	msg->reserved = 0;
	iov.iov_base = batch->buf;
	iov.iov_len = len;

	/*
	 * Reset before sending. v2_send_packet() may flush ACKs first, and ACK
	 * flushing itself goes through v2_send_packet(); keeping this batch
	 * visible there would recurse.
	 */
	v2_wr_tx_batch_reset(batch);
	ret = v2_send_packet(VRDMA_V2_MSG_WR_BATCH, dst_backend,
			     NULL, 0, &iov, 1, len, 0, 0);
	if (ret == 0) {
		g_v2.stats.wr_batch_tx++;
		g_v2.stats.wr_batch_items_tx += count;
		g_v2.stats.wr_tx += count;
	}
	return ret;
}

static int
v2_flush_wr_tx_batch_if_due(bool force)
{
	struct vrdma_v2_wr_tx_batch *batch = &g_v2.wr_tx_batch;
	uint64_t delay;
	uint64_t now;

	if (batch->count == 0)
		return 0;
	if (force || batch->count >= v2_wr_tx_batch_flush_min())
		return v2_flush_wr_tx_batch();

	delay = v2_wr_tx_batch_flush_delay_tsc();
	if (delay == 0)
		return v2_flush_wr_tx_batch();

	now = rte_get_tsc_cycles();
	if (!batch->first_tsc) {
		batch->first_tsc = now;
		return 0;
	}
	if (now - batch->first_tsc >= delay)
		return v2_flush_wr_tx_batch();
	return 0;
}

static int
v2_wr_tx_batch_enqueue(int dst_backend, const struct vrdma_fabric_wr_msg *wr,
		       const struct iovec *payload_iov, int payload_iovcnt,
		       uint32_t data_len, uint64_t req_id)
{
	struct vrdma_v2_wr_tx_batch *batch = &g_v2.wr_tx_batch;
	struct vrdma_v2_wr_batch_entry entry;
	struct vrdma_v2_wr_batch_msg msg;
	uint32_t batch_max;
	uint32_t batch_bytes;
	uint32_t entry_len;
	uint8_t *dst;
	int ret;

	if (!v2_wr_tx_batch_enabled() || !g_v2.peer.ready || !wr || !req_id)
		return -EOPNOTSUPP;
	if (wr->opcode != VRDMA_WR_RDMA_WRITE &&
	    wr->opcode != VRDMA_WR_RDMA_WRITE_WITH_IMM)
		return -EOPNOTSUPP;
	if (wr->data_len != data_len)
		return -EOPNOTSUPP;
	if (data_len > v2_wr_tx_batch_item_max())
		return -EOPNOTSUPP;
	if (payload_iovcnt < 0 || payload_iovcnt > VRDMA_FABRIC_IOV_MAX)
		return -EINVAL;

	entry_len = sizeof(entry) + data_len;
	batch_bytes = v2_wr_tx_batch_effective_bytes();
	if (batch_bytes < sizeof(struct vrdma_v2_wr_batch_msg) + entry_len)
		return -EOPNOTSUPP;
	batch_max = v2_wr_tx_batch_max();

	if (batch->count && batch->dst_backend != dst_backend) {
		ret = v2_flush_wr_tx_batch();
		if (ret != 0)
			return ret;
	}
	if (batch->count &&
	    (batch->count >= batch_max || batch->len + entry_len > batch_bytes)) {
		ret = v2_flush_wr_tx_batch();
		if (ret != 0)
			return ret;
	}
	if (batch->count == 0) {
		memset(&msg, 0, sizeof(msg));
		memcpy(batch->buf, &msg, sizeof(msg));
		batch->len = sizeof(msg);
		batch->dst_backend = dst_backend;
		batch->first_tsc = rte_get_tsc_cycles();
	}

	if (batch->count >= batch_max || batch->len + entry_len > batch_bytes)
		return -EOPNOTSUPP;

	memset(&entry, 0, sizeof(entry));
	entry.req_id = req_id;
	entry.data_len = data_len;
	entry.wr = *wr;
	dst = batch->buf + batch->len;
	memcpy(dst, &entry, sizeof(entry));
	ret = v2_wr_tx_batch_copy_iov(dst + sizeof(entry), payload_iov,
				      payload_iovcnt, data_len);
	if (ret != 0)
		return ret;

	batch->len += entry_len;
	batch->count++;
	((struct vrdma_v2_wr_batch_msg *)(uintptr_t)batch->buf)->count =
		batch->count;
	return v2_flush_wr_tx_batch_if_due(false);
}

static int
v2_flush_small_tx_batch_if_due(bool force)
{
	struct vrdma_v2_tx_batch *batch = &g_v2.small_tx;
	uint64_t delay;
	uint64_t now;
	uint16_t flush_min;

	if (batch->count == 0)
		return 0;
	if (force)
		return v2_flush_small_tx_batch();
	if (!v2_small_tx_defer_flush_enabled())
		return v2_flush_small_tx_batch();

	flush_min = v2_small_tx_flush_min();
	if (batch->count >= flush_min)
		return v2_flush_small_tx_batch();

	delay = v2_small_tx_flush_delay_tsc();
	if (delay == 0)
		return v2_flush_small_tx_batch();

	now = rte_get_tsc_cycles();
	if (!batch->first_tsc) {
		batch->first_tsc = now;
		return 0;
	}
	if (now - batch->first_tsc >= delay)
		return v2_flush_small_tx_batch();
	return 0;
}

static bool
v2_can_batch_packet(uint8_t msg_type, uint32_t frame_len, uint16_t extra_flags)
{
	if (!v2_small_tx_batch_enabled())
		return false;
	if (extra_flags & VRDMA_V2_FRAG_F_PRESENT)
		return false;
	if (msg_type != VRDMA_V2_MSG_WR && msg_type != VRDMA_V2_MSG_WR_RESP)
		return false;
	return frame_len <= v2_small_tx_max_bytes();
}

static int
v2_queue_small_tx_packet(struct rte_mbuf *m)
{
	struct vrdma_v2_tx_batch *batch = &g_v2.small_tx;
	uint16_t batch_max = v2_small_tx_batch_max();
	int ret;

	if (batch_max <= 1)
		return v2_tx_burst_retry(&m, 1);

	if (batch->count >= batch_max) {
		ret = v2_flush_small_tx_batch();
		if (ret != 0)
			return ret;
	}

	if (batch->count == 0)
		batch->first_tsc = rte_get_tsc_cycles();
	batch->pkts[batch->count++] = m;
	if (batch->count >= batch_max)
		return v2_flush_small_tx_batch();
	return 0;
}

static uint32_t
v2_ib_mtu_from_bytes(uint32_t bytes)
{
	if (bytes >= 4096)
		return 5;
	if (bytes >= 2048)
		return 4;
	if (bytes >= 1024)
		return 3;
	if (bytes >= 512)
		return 2;
	return 1;
}

static uint32_t
v2_wr_max_data_len(void)
{
	uint32_t overhead = sizeof(struct vrdma_v2_hdr) +
			     sizeof(uint64_t) +
			     sizeof(struct vrdma_fabric_wr_msg);

	if (g_v2.mtu <= overhead)
		return 0;
	return g_v2.mtu - overhead;
}

static uint32_t
v2_msg_payload_limit(uint8_t msg_type)
{
	switch (msg_type) {
	case VRDMA_V2_MSG_WR:
		return sizeof(struct vrdma_fabric_wr_msg) + VRDMA_FABRIC_MAX_DATA;
	case VRDMA_V2_MSG_WR_RESP:
		return sizeof(struct vrdma_fabric_resp_msg) + VRDMA_FABRIC_MAX_DATA;
	default:
		return VRDMA_FABRIC_MAX_DATA;
	}
}

static uint32_t
v2_frag_payload_max_for_msg(uint8_t msg_type)
{
	uint16_t base_meta_len;
	uint32_t frag_payload_max;

	base_meta_len = sizeof(uint64_t) + sizeof(struct vrdma_v2_frag_hdr);
	if (g_v2.mtu <= sizeof(struct vrdma_v2_hdr) + base_meta_len)
		return 0;

	frag_payload_max = g_v2.mtu - sizeof(struct vrdma_v2_hdr) -
			   base_meta_len;
	/*
	 * Keep fragmented WR payloads 64B aligned so the per-fragment source
	 * offset does not drift through different relative-alignment buckets.
	 * This is especially important on aarch64, where mismatched memcpy
	 * alignment is noticeably slower.
	 */
	if (msg_type == VRDMA_V2_MSG_WR ||
	    msg_type == VRDMA_V2_MSG_WR_RESP)
		frag_payload_max &= ~63U;

	return frag_payload_max;
}

static uint32_t
v2_next_frag_id(void)
{
	g_v2.next_frag_id++;
	if (g_v2.next_frag_id == 0)
		g_v2.next_frag_id++;
	return g_v2.next_frag_id;
}

static uint32_t
v2_frag_count_for_payload(uint32_t payload_len, uint32_t frag_payload_max)
{
	if (!payload_len || !frag_payload_max)
		return 0;
	return (payload_len + frag_payload_max - 1) / frag_payload_max;
}

static struct vrdma_v2_frag_wr_track *
v2_frag_wr_track_find(uint64_t req_id)
{
	uint32_t i;

	if (!req_id)
		return NULL;

	for (i = 0; i < RTE_DIM(g_v2.frag_wr_track); i++) {
		if (g_v2.frag_wr_track[i].req_id == req_id)
			return &g_v2.frag_wr_track[i];
	}
	return NULL;
}

static struct vrdma_v2_frag_wr_track *
v2_frag_track_find(struct vrdma_v2_frag_wr_track *track, uint32_t track_max,
		   uint64_t req_id)
{
	uint32_t i;

	if (!track || !req_id)
		return NULL;

	for (i = 0; i < track_max; i++) {
		if (track[i].req_id == req_id)
			return &track[i];
	}
	return NULL;
}

static int
v2_frag_window_reserve(struct vrdma_v2_frag_wr_track *track,
		       uint32_t track_max, uint32_t *inflight,
		       uint32_t window, uint64_t req_id,
		       uint32_t frag_count)
{
	struct vrdma_v2_frag_wr_track *free_slot = NULL;
	uint32_t i;

	if (!window || !req_id || !frag_count)
		return 0;
	if (!track || !inflight || frag_count > window)
		return -EAGAIN;
	if (*inflight > window || frag_count > window - *inflight)
		return -EAGAIN;

	for (i = 0; i < track_max; i++) {
		if (track[i].req_id == req_id)
			return 0;
		if (!free_slot && track[i].req_id == 0)
			free_slot = &track[i];
	}
	if (!free_slot)
		return -EAGAIN;

	free_slot->req_id = req_id;
	free_slot->frag_count = frag_count;
	*inflight += frag_count;
	return 0;
}

static int
v2_frag_window_release(struct vrdma_v2_frag_wr_track *track,
		       uint32_t track_max, uint32_t *inflight,
		       uint64_t req_id)
{
	struct vrdma_v2_frag_wr_track *entry;

	if (!req_id)
		return -EINVAL;

	entry = v2_frag_track_find(track, track_max, req_id);
	if (!entry)
		return -ENOENT;

	if (inflight) {
		if (*inflight >= entry->frag_count)
			*inflight -= entry->frag_count;
		else
			*inflight = 0;
	}
	memset(entry, 0, sizeof(*entry));
	return 0;
}

static int
v2_frag_wr_window_reserve(uint64_t req_id, uint32_t frag_count)
{
	struct vrdma_v2_frag_wr_track *free_slot = NULL;
	uint32_t window = v2_frag_wr_window();
	uint32_t i;

	if (!window || !req_id || !frag_count)
		return 0;
	if (frag_count > window)
		return -EAGAIN;
	if (g_v2.frag_wr_inflight > window ||
	    frag_count > window - g_v2.frag_wr_inflight) {
		g_v2.stats.frag_wr_window_defer++;
		return -EAGAIN;
	}

	for (i = 0; i < RTE_DIM(g_v2.frag_wr_track); i++) {
		if (g_v2.frag_wr_track[i].req_id == req_id)
			return 0;
		if (!free_slot && g_v2.frag_wr_track[i].req_id == 0)
			free_slot = &g_v2.frag_wr_track[i];
	}
	if (!free_slot) {
		g_v2.stats.frag_wr_window_defer++;
		return -EAGAIN;
	}

	free_slot->req_id = req_id;
	free_slot->frag_count = frag_count;
	g_v2.frag_wr_inflight += frag_count;
	return 0;
}

static int
v2_frag_wr_window_can_reserve(uint32_t frag_count)
{
	struct vrdma_v2_frag_wr_track *free_slot = NULL;
	uint32_t window = v2_frag_wr_window();
	uint32_t i;

	if (!window || !frag_count)
		return 0;
	if (frag_count > window)
		return -EAGAIN;
	if (g_v2.frag_wr_inflight > window ||
	    frag_count > window - g_v2.frag_wr_inflight)
		return -EAGAIN;

	for (i = 0; i < RTE_DIM(g_v2.frag_wr_track); i++) {
		if (!free_slot && g_v2.frag_wr_track[i].req_id == 0) {
			free_slot = &g_v2.frag_wr_track[i];
			break;
		}
	}
	return free_slot ? 0 : -EAGAIN;
}

static int
v2_frag_resp_window_reserve(uint64_t req_id, uint32_t frag_count)
{
	int ret;

	ret = v2_frag_window_reserve(g_v2.frag_resp_track,
				     RTE_DIM(g_v2.frag_resp_track),
				     &g_v2.frag_resp_inflight,
				     v2_frag_resp_window(), req_id,
				     frag_count);
	if (ret != 0)
		g_v2.stats.frag_resp_window_defer++;
	return ret;
}

static int
v2_can_send_wr(uint32_t opcode, uint32_t data_len, bool needs_resp)
{
	uint32_t payload_len;
	uint32_t frag_payload_max;
	uint32_t frag_count;
	int ret;

	if (!g_v2.peer.ready)
		return -EAGAIN;
	if (!needs_resp ||
	    (opcode != VRDMA_WR_RDMA_WRITE &&
	     opcode != VRDMA_WR_RDMA_WRITE_WITH_IMM))
		return 0;
	if (data_len > VRDMA_FABRIC_MAX_DATA)
		return -EMSGSIZE;
	payload_len = sizeof(struct vrdma_fabric_wr_msg) + data_len;
	if (sizeof(struct vrdma_v2_hdr) + sizeof(uint64_t) + payload_len <=
	    g_v2.mtu)
		return 0;

	frag_payload_max = v2_frag_payload_max_for_msg(VRDMA_V2_MSG_WR);
	if (frag_payload_max == 0)
		return -EMSGSIZE;
	frag_count = v2_frag_count_for_payload(payload_len, frag_payload_max);
	ret = v2_frag_wr_window_can_reserve(frag_count);
	if (ret == -EAGAIN)
		g_v2.stats.frag_wr_precheck_defer++;
	return ret;
}

static void
v2_frag_wr_window_release(uint64_t req_id)
{
	struct vrdma_v2_frag_wr_track *entry;

	if (!req_id)
		return;

	entry = v2_frag_wr_track_find(req_id);
	if (!entry) {
		g_v2.stats.frag_wr_window_unknown_resp++;
		return;
	}

	if (g_v2.frag_wr_inflight >= entry->frag_count)
		g_v2.frag_wr_inflight -= entry->frag_count;
	else
		g_v2.frag_wr_inflight = 0;
	g_v2.stats.frag_wr_window_release++;
	memset(entry, 0, sizeof(*entry));
}

static void
v2_frag_resp_window_release(uint64_t req_id)
{
	int ret;

	ret = v2_frag_window_release(g_v2.frag_resp_track,
				     RTE_DIM(g_v2.frag_resp_track),
				     &g_v2.frag_resp_inflight, req_id);
	if (ret == 0)
		g_v2.stats.frag_resp_window_release++;
	else if (ret == -ENOENT)
		g_v2.stats.frag_resp_ack_unknown++;
}

static int
v2_send_frag_ack(int dst_backend, uint8_t msg_type, uint64_t req_id,
		 uint32_t frag_id, uint32_t frag_count)
{
	struct vrdma_v2_frag_ack ack;
	struct iovec iov;
	int ret;

	if (!g_v2.peer.ready || !req_id)
		return -EAGAIN;

	memset(&ack, 0, sizeof(ack));
	ack.req_id = req_id;
	ack.frag_id = frag_id;
	ack.frag_count = frag_count;
	ack.msg_type = msg_type;
	iov.iov_base = &ack;
	iov.iov_len = sizeof(ack);

	ret = v2_send_packet(VRDMA_V2_MSG_FRAG_ACK, dst_backend, NULL, 0,
			     &iov, 1, sizeof(ack), 0, 0);
	if (ret == 0)
		g_v2.stats.frag_resp_ack_tx++;
	return ret;
}

static void
v2_handle_frag_ack(const struct vrdma_v2_frag_ack *ack, int32_t src_backend)
{
	if (!ack)
		return;

	if (ack->msg_type == VRDMA_V2_MSG_WR_RESP) {
		v2_frag_resp_window_release(ack->req_id);
		g_v2.stats.frag_resp_ack_rx++;
	} else {
		RTE_LOG(WARNING, VRDMA_FABRIC_V2,
			"frag ack ignored: src_backend=%d msg_type=%u req_id=%llu frag_id=%u frag_count=%u\n",
			src_backend, ack->msg_type,
			(unsigned long long)ack->req_id, ack->frag_id,
			ack->frag_count);
	}
}

static void
v2_frag_wr_window_release_if_write(uint64_t req_id)
{
	uint32_t opcode;

	if (vrdma_data_pending_opcode(req_id, &opcode) != 0)
		return;
	if (opcode == VRDMA_WR_RDMA_WRITE ||
	    opcode == VRDMA_WR_RDMA_WRITE_WITH_IMM)
		v2_frag_wr_window_release(req_id);
}

static void
v2_reassembly_cache_clear(struct vrdma_v2_reassembly *entry);

static void
v2_reassembly_reset(struct vrdma_v2_reassembly *entry)
{
	if (!entry)
		return;
	if (entry->direct_resp && entry->direct_resp_ctx.req)
		(void)vrdma_data_complete_remote_resp_direct(
			&entry->direct_resp_ctx, entry->req_id, 1,
			entry->direct_resp_copied_len);
	if (entry->direct_wr)
		vrdma_data_complete_remote_write_direct(
			&entry->direct_wr_msg, entry->direct_wr_copied_len,
			entry->direct_wr_expected_len, entry->src_backend,
			entry->req_id);
	v2_reassembly_cache_clear(entry);
	rte_free(entry->buf);
	memset(entry, 0, sizeof(*entry));
}

static bool
v2_reassembly_expired(const struct vrdma_v2_reassembly *entry, uint64_t now)
{
	uint64_t timeout;

	if (!entry || !entry->in_use)
		return false;
	timeout = rte_get_tsc_hz() * VRDMA_V2_REASSEMBLY_TIMEOUT_SEC;
	return timeout > 0 && now > entry->last_tsc &&
	       now - entry->last_tsc > timeout;
}

static inline bool
v2_reassembly_cache_match(const struct vrdma_v2_reassembly *entry,
			  uint8_t msg_type, int32_t src_backend,
			  uint64_t req_id, uint32_t frag_id)
{
	return entry && entry->in_use &&
	       entry->msg_type == msg_type &&
	       entry->src_backend == src_backend &&
	       entry->req_id == req_id &&
	       entry->frag_id == frag_id;
}

static inline void
v2_reassembly_cache_set(struct vrdma_v2_reassembly *entry)
{
	g_v2.reassembly_last = entry;
}

static inline void
v2_reassembly_cache_clear(struct vrdma_v2_reassembly *entry)
{
	if (g_v2.reassembly_last == entry)
		g_v2.reassembly_last = NULL;
}

static void
v2_reassembly_handle_expired(struct vrdma_v2_reassembly *entry)
{
	int retry_ret = 0;

	if (!entry || !entry->in_use)
		return;

	if (entry->msg_type == VRDMA_V2_MSG_WR_RESP && entry->req_id &&
	    !entry->direct_resp) {
		(void)v2_send_frag_ack(entry->src_backend, entry->msg_type,
				       entry->req_id, entry->frag_id,
				       entry->range_cnt);
		retry_ret = vrdma_data_retry_remote_read(entry->req_id,
							 "frag-timeout");
	}
	if (v2_log_first_then_pow2(&v2_reassembly_timeout_warn_count)) {
		RTE_LOG(WARNING, VRDMA_FABRIC_V2,
			"frag reassembly timeout: count=%llu msg_type=%u src_backend=%d req_id=%llu frag_id=%u received_len=%u total_len=%u ranges=%u retry_ret=%d\n",
			(unsigned long long)v2_reassembly_timeout_warn_count,
			entry->msg_type, entry->src_backend,
			(unsigned long long)entry->req_id, entry->frag_id,
			entry->received_len, entry->total_len,
			entry->range_cnt, retry_ret);
	}
	g_v2.stats.frag_reassembly_drop++;
	v2_reassembly_reset(entry);
}

static struct vrdma_v2_reassembly *
v2_reassembly_get(uint8_t msg_type, int32_t src_backend, uint64_t req_id,
		  uint32_t frag_id, uint32_t total_len)
{
	struct vrdma_v2_reassembly *free_slot = NULL;
	struct vrdma_v2_reassembly *entry;
	uint64_t now = rte_get_tsc_cycles();
	int i;

	entry = g_v2.reassembly_last;
	if (v2_reassembly_cache_match(entry, msg_type, src_backend, req_id,
				      frag_id)) {
		if (v2_reassembly_expired(entry, now)) {
			v2_reassembly_handle_expired(entry);
		} else {
			return entry;
		}
	}

	for (i = 0; i < VRDMA_V2_REASSEMBLY_MAX; i++) {
		entry = &g_v2.reassembly[i];

		if (v2_reassembly_expired(entry, now))
			v2_reassembly_handle_expired(entry);
		if (!entry->in_use) {
			if (!free_slot)
				free_slot = entry;
			continue;
		}
		if (entry->msg_type == msg_type &&
		    entry->src_backend == src_backend &&
		    entry->req_id == req_id &&
		    entry->frag_id == frag_id) {
			v2_reassembly_cache_set(entry);
			return entry;
		}
	}

	if (!free_slot) {
		g_v2.stats.frag_reassembly_oom++;
		if (v2_log_first_then_pow2(&v2_reassembly_oom_warn_count)) {
			RTE_LOG(WARNING, VRDMA_FABRIC_V2,
				"frag reassembly table full: count=%llu msg_type=%u src_backend=%d req_id=%llu frag_id=%u total_len=%u max=%u\n",
				(unsigned long long)v2_reassembly_oom_warn_count,
				msg_type, src_backend, (unsigned long long)req_id,
				frag_id, total_len, VRDMA_V2_REASSEMBLY_MAX);
		}
		return NULL;
	}
	if (total_len == 0 || total_len > v2_msg_payload_limit(msg_type))
		return NULL;

	free_slot->in_use = true;
	free_slot->msg_type = msg_type;
	free_slot->src_backend = src_backend;
	free_slot->req_id = req_id;
	free_slot->frag_id = frag_id;
	free_slot->total_len = total_len;
	free_slot->received_len = 0;
	free_slot->last_tsc = now;
	v2_reassembly_cache_set(free_slot);
	return free_slot;
}

static int
v2_reassembly_ensure_buf(struct vrdma_v2_reassembly *entry)
{
	if (!entry)
		return -EINVAL;
	if (entry->buf)
		return 0;
	entry->buf = rte_malloc("vrdma_v2_reassembly", entry->total_len, 0);
	if (!entry->buf) {
		g_v2.stats.frag_reassembly_oom++;
		return -ENOMEM;
	}
	return 0;
}

static int
v2_reassembly_note_range(struct vrdma_v2_reassembly *entry,
			 uint32_t offset, uint32_t len)
{
	uint64_t end;
	uint32_t i;

	if (!entry)
		return -EINVAL;
	if (len == 0)
		return 0;

	end = (uint64_t)offset + len;
	if (offset > entry->total_len || end > entry->total_len)
		return -EINVAL;

	if (offset == entry->received_len) {
		if (entry->range_cnt >= VRDMA_V2_REASSEMBLY_RANGE_MAX)
			return -ENOSPC;
		entry->ranges[entry->range_cnt].offset = offset;
		entry->ranges[entry->range_cnt].len = len;
		entry->range_cnt++;
		entry->received_len += len;
		return 0;
	}

	for (i = 0; i < entry->range_cnt; i++) {
		const struct vrdma_v2_reassembly_range *r = &entry->ranges[i];
		uint64_t r_end = (uint64_t)r->offset + r->len;

		if (end <= r->offset || offset >= r_end)
			continue;
		return -EALREADY;
	}

	if (entry->range_cnt >= VRDMA_V2_REASSEMBLY_RANGE_MAX)
		return -ENOSPC;

	entry->ranges[entry->range_cnt].offset = offset;
	entry->ranges[entry->range_cnt].len = len;
	entry->range_cnt++;
	entry->received_len += len;
	return 0;
}

static uint32_t
v2_iov_copy_at_cursor(const struct iovec *iov, int iovcnt, uint32_t offset,
		      const uint8_t *src, uint32_t len,
		      struct vrdma_v2_iov_cursor *cursor)
{
	/* Fragment offsets usually move forward; keep a resume point to avoid rescanning from iov[0]. */
	uint32_t pos = 0;
	uint32_t copied = 0;
	int i;
	int last_i = -1;
	uint32_t last_pos = 0;

	if (!iov || iovcnt <= 0 || !src || !len)
		return 0;

	if (cursor && cursor->idx >= 0 && cursor->idx < iovcnt &&
	    cursor->pos <= offset) {
		i = cursor->idx;
		pos = cursor->pos;
	} else {
		if (cursor) {
			cursor->idx = 0;
			cursor->pos = 0;
		}
		i = 0;
		pos = 0;
	}

	if (iovcnt == 1) {
		uint32_t seg_len;
		uint32_t chunk;

		if (!iov[0].iov_base || iov[0].iov_len == 0 ||
		    iov[0].iov_len > UINT32_MAX)
			return 0;
		seg_len = (uint32_t)iov[0].iov_len;
		if (offset >= seg_len)
			return 0;
		chunk = seg_len - offset;
		if (chunk > len)
			chunk = len;
		v2_copy_bytes((uint8_t *)iov[0].iov_base + offset, src, chunk);
		if (cursor) {
			cursor->idx = 0;
			cursor->pos = 0;
		}
		return chunk;
	}

	for (; i < iovcnt && copied < len; i++) {
		uint32_t seg_len;
		uint32_t seg_off = 0;
		uint32_t chunk;

		if (!iov[i].iov_base || iov[i].iov_len == 0)
			continue;
		if (iov[i].iov_len > UINT32_MAX)
			return copied;
		seg_len = (uint32_t)iov[i].iov_len;
		if (offset >= pos + seg_len) {
			pos += seg_len;
			continue;
		}
		if (offset > pos)
			seg_off = offset - pos;
		chunk = seg_len - seg_off;
		if (chunk > len - copied)
			chunk = len - copied;
		last_i = i;
		last_pos = pos;
		v2_copy_bytes((uint8_t *)iov[i].iov_base + seg_off,
			      src + copied, chunk);
		copied += chunk;
		pos += seg_len;
	}

	if (cursor && last_i >= 0) {
		cursor->idx = last_i;
		cursor->pos = last_pos;
	}

	return copied;
}

static uint32_t
v2_iov_copy_at(const struct iovec *iov, int iovcnt, uint32_t offset,
	       const uint8_t *src, uint32_t len)
{
	return v2_iov_copy_at_cursor(iov, iovcnt, offset, src, len, NULL);
}

static bool
v2_reassembly_try_start_direct_resp(struct vrdma_v2_reassembly *entry,
				    uint64_t req_id,
				    const struct vrdma_v2_frag_hdr *frag,
				    const uint8_t *payload,
				    uint32_t payload_len)
{
	struct vrdma_fabric_resp_msg resp;
	uint64_t prof_start;
	int iovcnt;

	if (!entry || !frag || !payload || entry->direct_resp)
		return entry && entry->direct_resp;
	if (!v2_direct_resp_rx_enabled() ||
	    entry->msg_type != VRDMA_V2_MSG_WR_RESP || !req_id)
		return false;
	if (frag->offset != 0 || entry->range_cnt != 1 ||
	    entry->received_len != payload_len ||
	    payload_len < sizeof(resp))
		return false;

	memcpy(&resp, payload, sizeof(resp));
	if (resp.status != 0 || resp.data_len == 0 ||
	    resp.data_len > VRDMA_FABRIC_MAX_DATA ||
	    entry->total_len != sizeof(resp) + resp.data_len)
		return false;

	prof_start = vrdma_profile_tsc();
	iovcnt = vrdma_data_prepare_remote_resp_iov(
		req_id, resp.status, entry->direct_resp_iov,
		RTE_DIM(entry->direct_resp_iov), resp.data_len,
		&entry->direct_resp_ctx);
	v2_profile_add_detail(VRDMA_V2_PROF_DIRECT_RESP_PREP, prof_start,
			      resp.data_len, iovcnt > 0 ? (uint64_t)iovcnt : 0,
			      iovcnt < 0 ? (uint64_t)(-iovcnt) : 0);
	if (iovcnt <= 0)
		return false;

	rte_free(entry->buf);
	entry->buf = NULL;
	entry->direct_resp = true;
	entry->direct_resp_iovcnt = iovcnt;
	entry->direct_resp_iov_cursor.idx = 0;
	entry->direct_resp_iov_cursor.pos = 0;
	entry->direct_resp_status = resp.status;
	entry->direct_resp_data_len = resp.data_len;
	entry->direct_resp_copied_len = 0;
	return true;
}

static int
v2_reassembly_copy_direct_resp(struct vrdma_v2_reassembly *entry,
			       const struct vrdma_v2_frag_hdr *frag,
			       const uint8_t *payload, uint32_t payload_len)
{
	uint64_t prof_start;
	uint64_t start;
	uint64_t end;
	uint64_t data_start = sizeof(struct vrdma_fabric_resp_msg);
	uint64_t data_end;
	uint64_t copy_start;
	uint64_t copy_end;
	uint32_t src_off;
	uint32_t dst_off;
	uint32_t copy_len;
	uint32_t copied;

	if (!entry || !entry->direct_resp || !frag)
		return 0;

	start = frag->offset;
	end = start + payload_len;
	data_end = data_start + entry->direct_resp_data_len;
	if (end <= data_start || start >= data_end)
		return 0;

	copy_start = start > data_start ? start : data_start;
	copy_end = end < data_end ? end : data_end;
	if (copy_end <= copy_start)
		return 0;

	src_off = (uint32_t)(copy_start - start);
	dst_off = (uint32_t)(copy_start - data_start);
	copy_len = (uint32_t)(copy_end - copy_start);
	prof_start = vrdma_profile_tsc();
	copied = v2_iov_copy_at_cursor(entry->direct_resp_iov,
				       entry->direct_resp_iovcnt, dst_off,
				       payload + src_off, copy_len,
				       &entry->direct_resp_iov_cursor);
	v2_profile_add_detail(VRDMA_V2_PROF_DIRECT_RESP_COPY, prof_start,
			      copied, dst_off, copy_len);
	entry->direct_resp_copied_len += copied;
	return copied == copy_len ? 0 : -EFAULT;
}

static int
v2_reassembly_complete_direct_resp(struct vrdma_v2_reassembly *entry,
				   uint64_t req_id)
{
	uint64_t prof_start;
	uint32_t copied_len;
	uint32_t status;
	int ret;

	if (!entry || !entry->direct_resp)
		return -EINVAL;

	status = entry->direct_resp_status;
	copied_len = entry->direct_resp_copied_len;
	prof_start = vrdma_profile_tsc();
	ret = vrdma_data_complete_remote_resp_direct(
		&entry->direct_resp_ctx, req_id, status, copied_len);
	v2_profile_add_detail(VRDMA_V2_PROF_DIRECT_RESP_COMPLETE, prof_start,
			      copied_len, status, ret ? (uint64_t)(-ret) : 0);
	if (ret != 0)
		g_v2.stats.direct_resp_complete_fail++;
	return ret;
}

static bool
v2_try_complete_direct_resp(uint64_t req_id, uint32_t status,
			    const uint8_t *payload, uint32_t data_len)
{
	struct vrdma_remote_resp_direct_ctx ctx;
	struct iovec iov[VRDMA_FABRIC_IOV_MAX];
	uint64_t prof_start;
	uint32_t copied = 0;
	int iovcnt;
	int ret;

	if (!v2_direct_resp_rx_enabled() || !req_id || status != 0)
		return false;
	if (data_len == 0 || !payload)
		return false;

	prof_start = vrdma_profile_tsc();
	iovcnt = vrdma_data_prepare_remote_resp_iov(
		req_id, status, iov, RTE_DIM(iov), data_len, &ctx);
	v2_profile_add_detail(VRDMA_V2_PROF_DIRECT_RESP_PREP, prof_start,
			      data_len, iovcnt > 0 ? (uint64_t)iovcnt : 0,
			      iovcnt < 0 ? (uint64_t)(-iovcnt) : 0);
	if (iovcnt <= 0)
		return false;

	prof_start = vrdma_profile_tsc();
	copied = v2_iov_copy_at(iov, iovcnt, 0, payload, data_len);
	v2_profile_add_detail(VRDMA_V2_PROF_DIRECT_RESP_COPY, prof_start,
			      copied, 0, data_len);
	if (copied != data_len) {
		(void)vrdma_data_complete_remote_resp_direct(&ctx, req_id, 1,
							     copied);
		return true;
	}

	prof_start = vrdma_profile_tsc();
	ret = vrdma_data_complete_remote_resp_direct(&ctx, req_id, status,
						     copied);
	v2_profile_add_detail(VRDMA_V2_PROF_DIRECT_RESP_COMPLETE, prof_start,
			      copied, status, ret ? (uint64_t)(-ret) : 0);
	if (ret != 0)
		g_v2.stats.direct_resp_complete_fail++;
	return true;
}

static bool
v2_reassembly_try_start_direct_wr(struct vrdma_v2_reassembly *entry,
				  const struct vrdma_v2_frag_hdr *frag,
				  const uint8_t *payload, uint32_t payload_len)
{
	struct vrdma_fabric_wr_msg wr;
	uint64_t prof_start;
	uint32_t expected_len = 0;
	int iovcnt;

	if (!entry || !frag || !payload || entry->direct_wr)
		return entry && entry->direct_wr;
	if (!v2_direct_wr_rx_enabled())
		return false;
	if (entry->msg_type != VRDMA_V2_MSG_WR)
		return false;
	if (frag->offset != 0 || entry->range_cnt != 1 ||
	    entry->received_len != payload_len ||
	    payload_len < sizeof(wr))
		return false;

	memcpy(&wr, payload, sizeof(wr));
	if (wr.opcode != VRDMA_WR_RDMA_WRITE || wr.data_len == 0 ||
	    wr.data_len > VRDMA_FABRIC_MAX_DATA ||
	    entry->total_len != sizeof(wr) + wr.data_len)
		return false;
	if (wr.data_len < v2_direct_wr_rx_min_bytes())
		return false;

	prof_start = vrdma_profile_tsc();
	iovcnt = vrdma_data_prepare_remote_write_iov(
		&wr, entry->direct_wr_iov, RTE_DIM(entry->direct_wr_iov),
		wr.data_len, &expected_len, entry->src_backend, entry->req_id);
	v2_profile_add_detail(VRDMA_V2_PROF_DIRECT_WR_PREP, prof_start,
			      wr.data_len, iovcnt > 0 ? (uint64_t)iovcnt : 0,
			      iovcnt < 0 ? (uint64_t)(-iovcnt) : 0);
	if (iovcnt <= 0)
		return false;

	rte_free(entry->buf);
	entry->buf = NULL;
	entry->direct_wr = true;
	entry->direct_wr_msg = wr;
	entry->direct_wr_iovcnt = iovcnt;
	entry->direct_wr_iov_cursor.idx = 0;
	entry->direct_wr_iov_cursor.pos = 0;
	entry->direct_wr_expected_len = expected_len;
	entry->direct_wr_copied_len = 0;
	return true;
}

static int
v2_reassembly_copy_direct_wr(struct vrdma_v2_reassembly *entry,
			     const struct vrdma_v2_frag_hdr *frag,
			     const uint8_t *payload, uint32_t payload_len)
{
	uint64_t prof_start;
	uint64_t start;
	uint64_t end;
	uint64_t data_start = sizeof(struct vrdma_fabric_wr_msg);
	uint64_t data_end;
	uint64_t copy_start;
	uint64_t copy_end;
	uint32_t src_off;
	uint32_t dst_off;
	uint32_t copy_len;
	uint32_t copied;

	if (!entry || !entry->direct_wr || !frag)
		return 0;

	start = frag->offset;
	end = start + payload_len;
	data_end = data_start + entry->direct_wr_expected_len;
	if (end <= data_start || start >= data_end)
		return 0;

	copy_start = start > data_start ? start : data_start;
	copy_end = end < data_end ? end : data_end;
	if (copy_end <= copy_start)
		return 0;

	src_off = (uint32_t)(copy_start - start);
	dst_off = (uint32_t)(copy_start - data_start);
	copy_len = (uint32_t)(copy_end - copy_start);
	prof_start = vrdma_profile_tsc();
	copied = v2_iov_copy_at_cursor(entry->direct_wr_iov,
				       entry->direct_wr_iovcnt, dst_off,
				       payload + src_off, copy_len,
				       &entry->direct_wr_iov_cursor);
	v2_profile_add_detail(VRDMA_V2_PROF_DIRECT_WR_COPY, prof_start,
			      copied, dst_off, copy_len);
	entry->direct_wr_copied_len += copied;
	return copied == copy_len ? 0 : -EFAULT;
}

static int
v2_reassembly_complete_direct_wr(struct vrdma_v2_reassembly *entry)
{
	uint64_t prof_start;

	if (!entry || !entry->direct_wr)
		return -EINVAL;

	prof_start = vrdma_profile_tsc();
	vrdma_data_complete_remote_write_direct(
		&entry->direct_wr_msg, entry->direct_wr_copied_len,
		entry->direct_wr_expected_len, entry->src_backend, entry->req_id);
	v2_profile_add_detail(VRDMA_V2_PROF_DIRECT_WR_COMPLETE, prof_start,
			      entry->direct_wr_copied_len,
			      entry->direct_wr_expected_len, 0);
	return 0;
}

static int
v2_reassembly_feed(uint8_t msg_type, int32_t src_backend, uint64_t req_id,
		   const struct vrdma_v2_frag_hdr *frag,
		   const uint8_t *payload, uint32_t payload_len,
		   uint8_t **complete_payload, uint32_t *complete_len)
{
	struct vrdma_v2_reassembly *entry;
	uint64_t prof_start;
	uint64_t end;
	int ret;

	prof_start = vrdma_profile_tsc();
	if (!frag || !complete_payload || !complete_len)
		return -EINVAL;
	*complete_payload = NULL;
	*complete_len = 0;

	entry = v2_reassembly_get(msg_type, src_backend, req_id,
				      frag->frag_id, frag->total_len);
	if (!entry)
		return -ENOMEM;

	end = (uint64_t)frag->offset + payload_len;
	if (entry->total_len != frag->total_len ||
	    frag->offset > frag->total_len ||
	    payload_len > frag->total_len ||
	    end > frag->total_len) {
		g_v2.stats.frag_reassembly_invalid++;
		if (v2_log_first_then_pow2(&v2_reassembly_invalid_warn_count)) {
			RTE_LOG(WARNING, VRDMA_FABRIC_V2,
				"frag reassembly invalid: count=%llu msg_type=%u src_backend=%d req_id=%llu frag_id=%u offset=%u payload_len=%u total_len=%u entry_total_len=%u received_len=%u\n",
				(unsigned long long)v2_reassembly_invalid_warn_count,
				msg_type, src_backend, (unsigned long long)req_id,
				frag->frag_id, frag->offset, payload_len,
				frag->total_len, entry->total_len,
				entry->received_len);
		}
		v2_reassembly_reset(entry);
		return -EINVAL;
	}

	ret = v2_reassembly_note_range(entry, frag->offset, payload_len);
	if (ret < 0) {
		g_v2.stats.frag_reassembly_invalid++;
		if (v2_log_first_then_pow2(&v2_reassembly_invalid_warn_count)) {
			RTE_LOG(WARNING, VRDMA_FABRIC_V2,
				"frag reassembly invalid: count=%llu msg_type=%u src_backend=%d req_id=%llu frag_id=%u offset=%u payload_len=%u total_len=%u received_len=%u ret=%d\n",
				(unsigned long long)v2_reassembly_invalid_warn_count,
				msg_type, src_backend, (unsigned long long)req_id,
				frag->frag_id, frag->offset, payload_len,
				frag->total_len, entry->received_len, ret);
		}
		v2_reassembly_reset(entry);
		return ret;
	}

	if (v2_reassembly_try_start_direct_resp(entry, req_id, frag, payload,
						payload_len)) {
		ret = v2_reassembly_copy_direct_resp(entry, frag, payload,
						     payload_len);
		if (ret != 0) {
			g_v2.stats.frag_reassembly_invalid++;
			v2_reassembly_reset(entry);
			return ret;
		}
	} else if (v2_reassembly_try_start_direct_wr(entry, frag, payload,
						     payload_len)) {
		ret = v2_reassembly_copy_direct_wr(entry, frag, payload,
						   payload_len);
		if (ret != 0) {
			g_v2.stats.frag_reassembly_invalid++;
			v2_reassembly_reset(entry);
			return ret;
		}
	} else if (payload_len && payload) {
		ret = v2_reassembly_ensure_buf(entry);
		if (ret != 0) {
			v2_reassembly_reset(entry);
			return ret;
		}
		memcpy(entry->buf + frag->offset, payload, payload_len);
	}
	entry->last_tsc = rte_get_tsc_cycles();
	g_v2.stats.frag_rx++;

	if (entry->received_len < entry->total_len) {
		v2_profile_add_detail(VRDMA_V2_PROF_REASSEMBLY_FEED, prof_start,
				      payload_len, entry->received_len,
				      entry->range_cnt);
		return 1;
	}

	if (entry->direct_resp) {
		(void)v2_send_frag_ack(entry->src_backend, entry->msg_type,
				       entry->req_id, entry->frag_id,
				       entry->range_cnt);
		ret = v2_reassembly_complete_direct_resp(entry, req_id);
		memset(entry, 0, sizeof(*entry));
		v2_profile_add_detail(VRDMA_V2_PROF_REASSEMBLY_FEED,
				      prof_start, payload_len,
				      frag->total_len, 1);
		return ret == 0 ? 2 : ret;
	}

	if (entry->direct_wr) {
		ret = v2_reassembly_complete_direct_wr(entry);
		memset(entry, 0, sizeof(*entry));
		v2_profile_add_detail(VRDMA_V2_PROF_REASSEMBLY_FEED,
				      prof_start, payload_len,
				      frag->total_len, 2);
		return ret == 0 ? 2 : ret;
	}

	*complete_payload = entry->buf;
	*complete_len = entry->total_len;
	entry->buf = NULL;
	if (entry->msg_type == VRDMA_V2_MSG_WR_RESP)
		(void)v2_send_frag_ack(entry->src_backend, entry->msg_type,
				       entry->req_id, entry->frag_id,
				       entry->range_cnt);
	memset(entry, 0, sizeof(*entry));
	v2_profile_add_detail(VRDMA_V2_PROF_REASSEMBLY_FEED, prof_start,
			      payload_len, *complete_len, 0);
	return 0;
}

static void
v2_reassembly_expire_scan(void)
{
	uint64_t now = rte_get_tsc_cycles();
	uint64_t interval;
	int i;

	if (!now)
		return;
	if (g_v2.next_reassembly_scan_tsc &&
	    now < g_v2.next_reassembly_scan_tsc)
		return;

	interval = (rte_get_timer_hz() * VRDMA_V2_REASSEMBLY_SCAN_INTERVAL_MS) / 1000;
	if (interval == 0)
		interval = 1;
	g_v2.next_reassembly_scan_tsc = now + interval;

	for (i = 0; i < VRDMA_V2_REASSEMBLY_MAX; i++) {
		struct vrdma_v2_reassembly *entry = &g_v2.reassembly[i];

		if (v2_reassembly_expired(entry, now))
			v2_reassembly_handle_expired(entry);
	}
}

static void
v2_stats_log_if_due(void)
{
	struct rte_eth_stats eth = {0};
	uint64_t now = rte_get_tsc_cycles();
	uint64_t hz = rte_get_tsc_hz();
	uint32_t interval_ms = v2_stats_log_interval_ms();
	uint32_t reasm_in_use = 0;
	uint32_t reasm_partial = 0;
	uint32_t reasm_max_missing = 0;
	uint32_t reasm_max_ranges = 0;
	uint32_t mbuf_avail = 0;
	uint32_t mbuf_in_use = 0;
	uint64_t interval;
	uint32_t i;

	if (!interval_ms || !g_v2.initialized || !now || !hz)
		return;

	interval = (hz * interval_ms) / 1000;
	if (interval == 0)
		interval = 1;
	if (g_v2.next_stats_log_tsc && now < g_v2.next_stats_log_tsc)
		return;
	g_v2.next_stats_log_tsc = now + interval;

	for (i = 0; i < VRDMA_V2_REASSEMBLY_MAX; i++) {
		struct vrdma_v2_reassembly *entry = &g_v2.reassembly[i];
		uint32_t missing;

		if (!entry->in_use)
			continue;
		reasm_in_use++;
		if (entry->received_len < entry->total_len)
			reasm_partial++;
		missing = entry->total_len - entry->received_len;
		if (missing > reasm_max_missing)
			reasm_max_missing = missing;
		if (entry->range_cnt > reasm_max_ranges)
			reasm_max_ranges = entry->range_cnt;
	}

	if (g_v2.mbuf_pool) {
		mbuf_avail = rte_mempool_avail_count(g_v2.mbuf_pool);
		mbuf_in_use = rte_mempool_in_use_count(g_v2.mbuf_pool);
	}
	(void)rte_eth_stats_get(g_v2.port_id, &eth);

	RTE_LOG(WARNING, VRDMA_FABRIC_V2,
		"stats backend=%d port=%u rx_pkts=%llu tx_pkts=%llu rx_bytes=%llu tx_bytes=%llu imissed=%llu ierrors=%llu oerrors=%llu rx_nombuf=%llu rx_drop=%llu wr_tx=%llu wr_rx=%llu wr_resp_tx=%llu wr_resp_rx=%llu wr_ack_batch_tx=%llu wr_ack_batch_rx=%llu wr_ack_items_tx=%llu wr_ack_items_rx=%llu wr_batch_tx=%llu wr_batch_rx=%llu wr_batch_items_tx=%llu wr_batch_items_rx=%llu frag_tx=%llu frag_rx=%llu frag_drop=%llu frag_oom=%llu frag_invalid=%llu frag_wr_inflight=%u frag_wr_window=%u frag_wr_defer=%llu frag_wr_precheck_defer=%llu frag_wr_release=%llu frag_wr_unknown_resp=%llu frag_resp_inflight=%u frag_resp_window=%u frag_resp_defer=%llu frag_resp_release=%llu frag_resp_ack_tx=%llu frag_resp_ack_rx=%llu frag_resp_ack_unknown=%llu reasm_in_use=%u reasm_partial=%u reasm_max_missing=%u reasm_max_ranges=%u mbuf_avail=%u mbuf_in_use=%u tx_retry=%llu tx_retry_fail=%llu direct_resp_fail=%llu\n",
		g_v2.backend_id, g_v2.port_id,
		(unsigned long long)eth.ipackets,
		(unsigned long long)eth.opackets,
		(unsigned long long)eth.ibytes,
		(unsigned long long)eth.obytes,
		(unsigned long long)eth.imissed,
		(unsigned long long)eth.ierrors,
		(unsigned long long)eth.oerrors,
		(unsigned long long)eth.rx_nombuf,
		(unsigned long long)g_v2.stats.rx_drop,
		(unsigned long long)g_v2.stats.wr_tx,
		(unsigned long long)g_v2.stats.wr_rx,
		(unsigned long long)g_v2.stats.wr_resp_tx,
		(unsigned long long)g_v2.stats.wr_resp_rx,
		(unsigned long long)g_v2.stats.wr_ack_batch_tx,
		(unsigned long long)g_v2.stats.wr_ack_batch_rx,
		(unsigned long long)g_v2.stats.wr_ack_batch_items_tx,
		(unsigned long long)g_v2.stats.wr_ack_batch_items_rx,
		(unsigned long long)g_v2.stats.wr_batch_tx,
		(unsigned long long)g_v2.stats.wr_batch_rx,
		(unsigned long long)g_v2.stats.wr_batch_items_tx,
		(unsigned long long)g_v2.stats.wr_batch_items_rx,
		(unsigned long long)g_v2.stats.frag_tx,
		(unsigned long long)g_v2.stats.frag_rx,
		(unsigned long long)g_v2.stats.frag_reassembly_drop,
		(unsigned long long)g_v2.stats.frag_reassembly_oom,
		(unsigned long long)g_v2.stats.frag_reassembly_invalid,
		g_v2.frag_wr_inflight, v2_frag_wr_window(),
		(unsigned long long)g_v2.stats.frag_wr_window_defer,
		(unsigned long long)g_v2.stats.frag_wr_precheck_defer,
		(unsigned long long)g_v2.stats.frag_wr_window_release,
		(unsigned long long)g_v2.stats.frag_wr_window_unknown_resp,
		g_v2.frag_resp_inflight, v2_frag_resp_window(),
		(unsigned long long)g_v2.stats.frag_resp_window_defer,
		(unsigned long long)g_v2.stats.frag_resp_window_release,
		(unsigned long long)g_v2.stats.frag_resp_ack_tx,
		(unsigned long long)g_v2.stats.frag_resp_ack_rx,
		(unsigned long long)g_v2.stats.frag_resp_ack_unknown,
		reasm_in_use, reasm_partial, reasm_max_missing,
		reasm_max_ranges, mbuf_avail, mbuf_in_use,
		(unsigned long long)g_v2.stats.tx_retry,
		(unsigned long long)g_v2.stats.tx_retry_fail,
		(unsigned long long)g_v2.stats.direct_resp_complete_fail);
}

static int
v2_slice_iov(const struct iovec *src, int src_cnt, uint32_t offset,
	     uint32_t len, struct iovec *dst, int dst_cap,
	     uint32_t *out_len)
{
	uint32_t pos = 0;
	uint32_t copied = 0;
	int out = 0;
	int i;

	if (!out_len)
		return -EINVAL;
	*out_len = 0;
	if (len == 0)
		return 0;
	if (!src || src_cnt < 0 || !dst || dst_cap <= 0)
		return -EINVAL;

	for (i = 0; i < src_cnt && copied < len; i++) {
		uint32_t seg_len;
		uint32_t seg_off = 0;
		uint32_t chunk;

		if (!src[i].iov_base || src[i].iov_len == 0)
			continue;
		if (src[i].iov_len > UINT32_MAX)
			return -EINVAL;
		seg_len = (uint32_t)src[i].iov_len;
		if (offset > pos) {
			if (offset - pos >= seg_len) {
				pos += seg_len;
				continue;
			}
			seg_off = offset - pos;
		}
		chunk = seg_len - seg_off;
		if (chunk > len - copied)
			chunk = len - copied;
		if (out >= dst_cap)
			return -ENOSPC;
		dst[out].iov_base = (uint8_t *)src[i].iov_base + seg_off;
		dst[out].iov_len = chunk;
		out++;
		copied += chunk;
		pos += seg_len;
	}

	if (copied != len)
		return -EINVAL;
	*out_len = copied;
	return out;
}

static int v2_publish_mem(int backend_id, const struct vrdma_mem_table *mem);
static void v2_register_qp(struct vrdma_dev *dev, uint32_t qpn);
static int v2_register_gid(int backend_id, const uint8_t *gid, int gid_len);
static int v2_register_mr(int backend_id, const struct vrdma_mr *mr);
static uint16_t v2_mbuf_data_room_size(uint16_t mtu);
static void v2_set_paired_net_mac(const uint8_t *mac, bool valid);
static int v2_register_paired_net_gid(const char *reason);
static int v2_backend_gid_count(int backend_id);
static void v2_update_paired_net_bridge_bypass(void);

static void
v2_paired_net_retry_now(void)
{
	g_v2.paired_net.next_retry_tsc = 0;
}

static void
v2_paired_net_schedule_retry(void)
{
	uint64_t hz = rte_get_timer_hz();

	if (hz == 0)
		hz = 1;
	g_v2.paired_net.next_retry_tsc = rte_get_timer_cycles() + hz;
}

static void
v2_paired_net_close(void)
{
	if (g_v2.paired_net.fd >= 0) {
		close(g_v2.paired_net.fd);
		g_v2.paired_net.fd = -1;
	}
	g_v2.paired_net.ifindex = 0;
	v2_paired_net_schedule_retry();
}

static int
v2_read_sysfs_line(const char *path, char *buf, size_t len)
{
	FILE *fp;
	size_t used;

	if (!path || !buf || len == 0)
		return -EINVAL;

	fp = fopen(path, "r");
	if (!fp)
		return -errno;
	if (!fgets(buf, (int)len, fp)) {
		int err = ferror(fp) ? errno : EIO;

		fclose(fp);
		return -err;
	}
	fclose(fp);

	used = strcspn(buf, "\r\n");
	buf[used] = '\0';
	return 0;
}

static bool
v2_get_bridge_master_name(const char *ifname, char *bridge_name, size_t len)
{
	char master_link[PATH_MAX];
	char master_target[PATH_MAX];
	char bridge_path[PATH_MAX];
	const char *base;
	ssize_t n;

	if (!ifname || !ifname[0] || !bridge_name || len == 0)
		return false;

	snprintf(master_link, sizeof(master_link), "/sys/class/net/%s/master",
		 ifname);
	n = readlink(master_link, master_target, sizeof(master_target) - 1);
	if (n < 0)
		return false;
	master_target[n] = '\0';

	base = strrchr(master_target, '/');
	base = base ? base + 1 : master_target;
	if (!base[0] || strlen(base) >= len)
		return false;

	snprintf(bridge_path, sizeof(bridge_path), "/sys/class/net/%s/bridge",
		 base);
	if (access(bridge_path, F_OK) != 0)
		return false;

	snprintf(bridge_name, len, "%s", base);
	return true;
}

static void
v2_update_paired_net_bridge_bypass(void)
{
	char bridge_name[IFNAMSIZ] = {0};
	char brif_path[PATH_MAX];
	DIR *dir;
	struct dirent *ent;
	bool disabled = v2_disable_bridge_bypass();
	bool bypass = false;
	bool changed;

	if (!g_v2.initialized || !g_v2.paired_net.enabled ||
	    !g_v2.paired_net.ifname[0])
		return;

	if (!v2_get_bridge_master_name(g_v2.paired_net.ifname, bridge_name,
				       sizeof(bridge_name)))
		goto done;
	if (disabled)
		goto done;

	snprintf(brif_path, sizeof(brif_path), "/sys/class/net/%s/brif",
		 bridge_name);
	dir = opendir(brif_path);
	if (!dir)
		goto done;

	while ((ent = readdir(dir)) != NULL) {
		char addr_path[PATH_MAX];
		char addr_buf[32];
		struct rte_ether_addr addr;

		if (ent->d_name[0] == '.')
			continue;
		if (strcmp(ent->d_name, g_v2.paired_net.ifname) == 0)
			continue;

		snprintf(addr_path, sizeof(addr_path),
			 "/sys/class/net/%s/address", ent->d_name);
		if (v2_read_sysfs_line(addr_path, addr_buf, sizeof(addr_buf)) != 0)
			continue;
		if (rte_ether_unformat_addr(addr_buf, &addr) != 0)
			continue;
		if (rte_is_same_ether_addr(&addr, &g_v2.local_mac)) {
			bypass = true;
			break;
		}
	}
	closedir(dir);

done:
	changed = g_v2.paired_net.bridge_bypass != bypass ||
		  strcmp(g_v2.paired_net.bridge_name, bridge_name) != 0;
	g_v2.paired_net.bridge_bypass = bypass;
	snprintf(g_v2.paired_net.bridge_name,
		 sizeof(g_v2.paired_net.bridge_name), "%s", bridge_name);

	if (!changed)
		return;

	if (g_v2.paired_net.bridge_bypass) {
		RTE_LOG(INFO, VRDMA_FABRIC_V2,
			"paired net bridge bypass enabled: tap=%s bridge=%s port_mac=%02x:%02x:%02x:%02x:%02x:%02x, suppressing raw tap->pf forwarding for ordinary traffic while keeping pf->tap forwarding active\n",
			g_v2.paired_net.ifname, g_v2.paired_net.bridge_name,
			g_v2.local_mac.addr_bytes[0], g_v2.local_mac.addr_bytes[1],
			g_v2.local_mac.addr_bytes[2], g_v2.local_mac.addr_bytes[3],
			g_v2.local_mac.addr_bytes[4], g_v2.local_mac.addr_bytes[5]);
	} else if (g_v2.paired_net.bridge_name[0] && disabled) {
		RTE_LOG(INFO, VRDMA_FABRIC_V2,
			"paired net bridge bypass disabled by VRDMA_V2_DISABLE_BRIDGE_BYPASS: tap=%s bridge=%s, using raw tap<->pf forwarding\n",
			g_v2.paired_net.ifname, g_v2.paired_net.bridge_name);
	} else if (g_v2.paired_net.bridge_name[0]) {
		RTE_LOG(INFO, VRDMA_FABRIC_V2,
			"paired net bridge bypass disabled: tap=%s bridge=%s does not contain port mac %02x:%02x:%02x:%02x:%02x:%02x\n",
			g_v2.paired_net.ifname, g_v2.paired_net.bridge_name,
			g_v2.local_mac.addr_bytes[0], g_v2.local_mac.addr_bytes[1],
			g_v2.local_mac.addr_bytes[2], g_v2.local_mac.addr_bytes[3],
			g_v2.local_mac.addr_bytes[4], g_v2.local_mac.addr_bytes[5]);
	}
}

static void
v2_reset_state(void)
{
	int i;

	for (i = 0; i < g_v2.small_tx.count; i++) {
		if (g_v2.small_tx.pkts[i])
			rte_pktmbuf_free(g_v2.small_tx.pkts[i]);
	}
	memset(&g_v2.small_tx, 0, sizeof(g_v2.small_tx));
	memset(&g_v2.wr_ack_batch, 0, sizeof(g_v2.wr_ack_batch));
	memset(&g_v2.wr_tx_batch, 0, sizeof(g_v2.wr_tx_batch));
	g_v2.wr_tx_batch.dst_backend = -1;

	if (g_v2.paired_net.ifname[0] != '\0')
		v2_paired_net_close();

	for (i = 0; i < VRDMA_MAX_QP; i++) {
		if (g_v2.peer_table[i]) {
			rte_free(g_v2.peer_table[i]);
			g_v2.peer_table[i] = NULL;
		}
		if (g_v2.peer_remote_table[i]) {
			rte_free(g_v2.peer_remote_table[i]);
			g_v2.peer_remote_table[i] = NULL;
		}
	}
	for (i = 0; i < VRDMA_V2_MAX_BACKENDS; i++) {
		int j;

		for (j = 0; j < VRDMA_MAX_MR; j++) {
			if (g_v2.remotes[i].mrs[j]) {
				rte_free(g_v2.remotes[i].mrs[j]->pages);
				rte_free(g_v2.remotes[i].mrs[j]);
				g_v2.remotes[i].mrs[j] = NULL;
			}
		}
	}
	for (i = 0; i < VRDMA_V2_REASSEMBLY_MAX; i++)
		v2_reassembly_reset(&g_v2.reassembly[i]);
	memset(&g_v2, 0, sizeof(g_v2));
	g_v2.backend_id = -1;
	g_v2.peer.backend_id = -1;
	g_v2.paired_net.fd = -1;
	for (i = 0; i < VRDMA_MAX_QP; i++)
		g_v2.remote_qpn_backend_hint[i] = -1;
	for (i = 0; i < VRDMA_V2_MAX_BACKENDS; i++)
		g_v2.remotes[i].backend_id = -1;
}

static const char *
v2_pool_name(void)
{
	static char name[64];

	snprintf(name, sizeof(name), "vrdma_v2_mp_%u_%u_%u",
		 g_v2.port_id, v2_mbuf_data_room_size(g_v2.mtu),
		 VRDMA_V2_NB_MBUF);
	return name;
}

static uint16_t
v2_mbuf_data_room_size(uint16_t mtu)
{
	uint32_t size = RTE_PKTMBUF_HEADROOM + sizeof(struct rte_ether_hdr) + mtu;

	if (size < RTE_MBUF_DEFAULT_BUF_SIZE)
		size = RTE_MBUF_DEFAULT_BUF_SIZE;
	size = RTE_ALIGN_CEIL(size, RTE_CACHE_LINE_SIZE);
	if (size > UINT16_MAX)
		size = UINT16_MAX;
	return (uint16_t)size;
}

static void
v2_log_flow_error(const char *op, const struct rte_flow_error *error)
{
	if (!error) {
		RTE_LOG(WARNING, VRDMA_FABRIC_V2,
			"%s rte_flow failed with unknown error\n", op);
		return;
	}
	RTE_LOG(WARNING, VRDMA_FABRIC_V2,
		"%s rte_flow failed: type=%d message=%s\n",
		op, error->type, error->message ? error->message : "(null)");
}

static void
v2_remove_paired_mac_from_port(void)
{
	int ret;

	if (!g_v2.initialized || !g_v2.paired_mac_port_installed)
		return;

	ret = rte_eth_dev_mac_addr_remove(g_v2.port_id,
					  &g_v2.paired_mac_port_addr);
	if (ret < 0) {
		RTE_LOG(WARNING, VRDMA_FABRIC_V2,
			"remove paired net mac from port %u failed: mac=%02x:%02x:%02x:%02x:%02x:%02x ret=%d\n",
			g_v2.port_id,
			g_v2.paired_mac_port_addr.addr_bytes[0],
			g_v2.paired_mac_port_addr.addr_bytes[1],
			g_v2.paired_mac_port_addr.addr_bytes[2],
			g_v2.paired_mac_port_addr.addr_bytes[3],
			g_v2.paired_mac_port_addr.addr_bytes[4],
			g_v2.paired_mac_port_addr.addr_bytes[5], ret);
		return;
	}

	RTE_LOG(INFO, VRDMA_FABRIC_V2,
		"removed paired net mac from port %u: %02x:%02x:%02x:%02x:%02x:%02x\n",
		g_v2.port_id,
		g_v2.paired_mac_port_addr.addr_bytes[0],
		g_v2.paired_mac_port_addr.addr_bytes[1],
		g_v2.paired_mac_port_addr.addr_bytes[2],
		g_v2.paired_mac_port_addr.addr_bytes[3],
		g_v2.paired_mac_port_addr.addr_bytes[4],
		g_v2.paired_mac_port_addr.addr_bytes[5]);
	g_v2.paired_mac_port_installed = false;
	memset(&g_v2.paired_mac_port_addr, 0, sizeof(g_v2.paired_mac_port_addr));
}

static void
v2_install_paired_mac_to_port(void)
{
	int ret;

	if (!g_v2.initialized || !g_v2.paired_net.enabled ||
	    !g_v2.paired_net.paired_mac_valid)
		return;
	if (g_v2.paired_mac_port_installed &&
	    rte_is_same_ether_addr(&g_v2.paired_mac_port_addr,
				   &g_v2.paired_net.paired_mac))
		return;

	if (g_v2.paired_mac_port_installed)
		v2_remove_paired_mac_from_port();

	ret = rte_eth_dev_mac_addr_add(g_v2.port_id,
				       &g_v2.paired_net.paired_mac, 0);
	if (ret < 0) {
		RTE_LOG(WARNING, VRDMA_FABRIC_V2,
			"add paired net mac to port %u failed: mac=%02x:%02x:%02x:%02x:%02x:%02x ret=%d\n",
			g_v2.port_id,
			g_v2.paired_net.paired_mac.addr_bytes[0],
			g_v2.paired_net.paired_mac.addr_bytes[1],
			g_v2.paired_net.paired_mac.addr_bytes[2],
			g_v2.paired_net.paired_mac.addr_bytes[3],
			g_v2.paired_net.paired_mac.addr_bytes[4],
			g_v2.paired_net.paired_mac.addr_bytes[5], ret);
		return;
	}

	g_v2.paired_mac_port_installed = true;
	rte_ether_addr_copy(&g_v2.paired_net.paired_mac,
			    &g_v2.paired_mac_port_addr);
	RTE_LOG(INFO, VRDMA_FABRIC_V2,
		"added paired net mac to port %u: %02x:%02x:%02x:%02x:%02x:%02x\n",
		g_v2.port_id,
		g_v2.paired_mac_port_addr.addr_bytes[0],
		g_v2.paired_mac_port_addr.addr_bytes[1],
		g_v2.paired_mac_port_addr.addr_bytes[2],
		g_v2.paired_mac_port_addr.addr_bytes[3],
		g_v2.paired_mac_port_addr.addr_bytes[4],
		g_v2.paired_mac_port_addr.addr_bytes[5]);
}

static void
v2_set_paired_net_mac(const uint8_t *mac, bool valid)
{
	char gid_buf[40];
	uint8_t gid[16];

	if (valid && mac) {
		bool changed = !g_v2.paired_net.paired_mac_valid ||
			memcmp(g_v2.paired_net.paired_mac.addr_bytes, mac,
			       RTE_ETHER_ADDR_LEN) != 0;

		if (changed && g_v2.paired_mac_port_installed)
			v2_remove_paired_mac_from_port();
		memcpy(g_v2.paired_net.paired_mac.addr_bytes, mac,
		       RTE_ETHER_ADDR_LEN);
		g_v2.paired_net.paired_mac_valid = true;
		memset(gid, 0, sizeof(gid));
		gid[0] = 0xfe;
		gid[1] = 0x80;
		gid[8] = mac[0] ^ 0x02;
		gid[9] = mac[1];
		gid[10] = mac[2];
		gid[11] = 0xff;
		gid[12] = 0xfe;
		gid[13] = mac[3];
		gid[14] = mac[4];
		gid[15] = mac[5];
		vrdma_format_gid(gid, gid_buf, sizeof(gid_buf));
		RTE_LOG(INFO, VRDMA_FABRIC_V2,
			"paired net mac filter set to %02x:%02x:%02x:%02x:%02x:%02x gid=%s\n",
			mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], gid_buf);
		if (g_v2.paired_net.enabled)
			v2_install_paired_mac_to_port();
		if (g_v2.initialized && g_v2.backend_id >= 0)
			(void)v2_register_paired_net_gid("paired-mac-update");
		return;
	}

	if (g_v2.paired_mac_port_installed)
		v2_remove_paired_mac_from_port();
	memset(&g_v2.paired_net.paired_mac, 0, sizeof(g_v2.paired_net.paired_mac));
	g_v2.paired_net.paired_mac_valid = false;
	RTE_LOG(INFO, VRDMA_FABRIC_V2, "paired net mac filter cleared\n");
}

static bool
v2_paired_net_should_forward_to_tap(const struct rte_ether_hdr *eth)
{
	if (!eth)
		return false;
	if (rte_is_broadcast_ether_addr(&eth->dst_addr) ||
	    rte_is_multicast_ether_addr(&eth->dst_addr))
		return true;
	if (!g_v2.paired_net.paired_mac_valid)
		return false;
	return rte_is_same_ether_addr(&eth->dst_addr, &g_v2.paired_net.paired_mac);
}

static bool
v2_paired_net_is_local_guest_src(const struct rte_ether_hdr *eth)
{
	if (!eth || !g_v2.paired_net.paired_mac_valid)
		return false;
	return rte_is_same_ether_addr(&eth->src_addr, &g_v2.paired_net.paired_mac);
}

static void
v2_paired_net_try_open(void)
{
	struct sockaddr_ll sll;
	uint64_t now;
	int fd;

	if (!g_v2.paired_net.enabled)
		return;

	v2_update_paired_net_bridge_bypass();
	if (g_v2.paired_net.fd >= 0)
		return;

	now = rte_get_timer_cycles();
	if (g_v2.paired_net.next_retry_tsc != 0 &&
	    now < g_v2.paired_net.next_retry_tsc)
		return;

	g_v2.paired_net.ifindex = if_nametoindex(g_v2.paired_net.ifname);
	if (g_v2.paired_net.ifindex == 0) {
		RTE_LOG(DEBUG, VRDMA_FABRIC_V2,
			"paired net ifindex lookup failed for %s: %s\n",
			g_v2.paired_net.ifname, strerror(errno));
		v2_paired_net_schedule_retry();
		return;
	}

	fd = socket(AF_PACKET, SOCK_RAW | SOCK_NONBLOCK, htons(ETH_P_ALL));
	if (fd < 0) {
		RTE_LOG(WARNING, VRDMA_FABRIC_V2,
			"open paired net raw socket on %s failed: %s\n",
			g_v2.paired_net.ifname, strerror(errno));
		v2_paired_net_schedule_retry();
		return;
	}

	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_ALL);
	sll.sll_ifindex = (int)g_v2.paired_net.ifindex;
	if (bind(fd, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
		RTE_LOG(WARNING, VRDMA_FABRIC_V2,
			"bind paired net raw socket on %s failed: %s\n",
			g_v2.paired_net.ifname, strerror(errno));
		close(fd);
		v2_paired_net_schedule_retry();
		return;
	}

	g_v2.paired_net.fd = fd;
	v2_paired_net_retry_now();
	RTE_LOG(INFO, VRDMA_FABRIC_V2,
		"paired net coexist socket ready on %s (ifindex=%u)\n",
		g_v2.paired_net.ifname, g_v2.paired_net.ifindex);
}

static int
v2_paired_net_forward_to_tap(struct rte_mbuf *m)
{
	uint8_t copy_buf[VRDMA_V2_PAIRED_NET_BUF_SIZE];
	const void *frame;
	uint32_t pkt_len;
	ssize_t ret;

	if (!g_v2.paired_net.enabled)
		return -ENODEV;

	/* bridge_bypass only suppresses local tap->PF polling. PF->tap still
	 * needs this path when the DPDK port receives the paired guest MAC.
	 */
	v2_paired_net_try_open();
	if (g_v2.paired_net.fd < 0)
		return -ENODEV;

	pkt_len = rte_pktmbuf_pkt_len(m);
	if (pkt_len > sizeof(copy_buf))
		return -E2BIG;

	frame = rte_pktmbuf_read(m, 0, pkt_len, copy_buf);
	if (!frame)
		return -EINVAL;

	ret = send(g_v2.paired_net.fd, frame, pkt_len, 0);
	if (ret == (ssize_t)pkt_len) {
		g_v2.stats.pf_to_tap_tx++;
		return 0;
	}

	if (ret < 0 &&
	    (errno == ENODEV || errno == ENXIO || errno == ENETDOWN)) {
		RTE_LOG(WARNING, VRDMA_FABRIC_V2,
			"paired net send on %s failed, reopening: %s\n",
			g_v2.paired_net.ifname, strerror(errno));
		v2_paired_net_close();
		return -errno;
	}

	return ret < 0 ? -errno : -EIO;
}

static int
v2_paired_net_poll_tap(void)
{
	uint8_t buf[VRDMA_V2_PAIRED_NET_BUF_SIZE];
	int total = 0;

	if (!g_v2.paired_net.enabled)
		return 0;
	if (g_v2.paired_net.bridge_bypass)
		return 0;

	v2_paired_net_try_open();
	if (g_v2.paired_net.fd < 0)
		return 0;

	for (;;) {
		struct rte_mbuf *m;
		struct rte_ether_hdr *eth;
		struct sockaddr_ll sll;
		uint16_t ether_type;
		socklen_t sll_len;
		ssize_t len;
		int nb_tx;
		void *data;

		memset(&sll, 0, sizeof(sll));
		sll_len = sizeof(sll);
		len = recvfrom(g_v2.paired_net.fd, buf, sizeof(buf), 0,
			      (struct sockaddr *)&sll, &sll_len);
		if (len < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == ENODEV || errno == ENXIO || errno == ENETDOWN) {
				RTE_LOG(WARNING, VRDMA_FABRIC_V2,
					"paired net recv on %s failed, reopening: %s\n",
					g_v2.paired_net.ifname, strerror(errno));
				v2_paired_net_close();
			}
			break;
		}
		if ((size_t)len < sizeof(*eth)) {
			g_v2.stats.tap_to_pf_drop++;
			continue;
		}
		if (sll.sll_pkttype == PACKET_OUTGOING)
			continue;

		eth = (struct rte_ether_hdr *)(uintptr_t)buf;
		ether_type = rte_be_to_cpu_16(eth->ether_type);
		if (ether_type == VRDMA_V2_ETHERTYPE) {
			g_v2.stats.tap_to_pf_drop++;
			continue;
		}
		if (!v2_paired_net_is_local_guest_src(eth)) {
			g_v2.stats.tap_to_pf_drop++;
			continue;
		}

		m = rte_pktmbuf_alloc(g_v2.mbuf_pool);
		if (!m) {
			g_v2.stats.tap_to_pf_drop++;
			continue;
		}
		data = rte_pktmbuf_append(m, (uint16_t)len);
		if (!data) {
			rte_pktmbuf_free(m);
			g_v2.stats.tap_to_pf_drop++;
			continue;
		}
		memcpy(data, buf, (size_t)len);

		nb_tx = rte_eth_tx_burst(g_v2.port_id, 0, &m, 1);
		if (nb_tx != 1) {
			rte_pktmbuf_free(m);
			g_v2.stats.tap_to_pf_drop++;
			continue;
		}

		g_v2.stats.tap_to_pf_tx++;
		total++;
		if (total >= VRDMA_V2_BURST)
			break;
	}

	return total;
}

static bool
v2_is_fabric_tcp_control(const struct rte_mbuf *m, uint16_t ether_type)
{
	const struct rte_ipv4_hdr *ip;
	const struct rte_tcp_hdr *tcp;
	uint16_t ip_hdr_len;
	uint32_t pkt_len;

	if (ether_type != RTE_ETHER_TYPE_IPV4)
		return false;

	pkt_len = rte_pktmbuf_pkt_len(m);
	if (pkt_len < sizeof(struct rte_ether_hdr) + sizeof(*ip))
		return false;

	ip = rte_pktmbuf_mtod_offset(m, const struct rte_ipv4_hdr *,
				    sizeof(struct rte_ether_hdr));
	if (ip->next_proto_id != IPPROTO_TCP)
		return false;

	ip_hdr_len = (uint16_t)((ip->version_ihl & RTE_IPV4_HDR_IHL_MASK) *
				RTE_IPV4_IHL_MULTIPLIER);
	if (ip_hdr_len < sizeof(*ip))
		return false;
	if (pkt_len < sizeof(struct rte_ether_hdr) + ip_hdr_len + sizeof(*tcp))
		return false;

	tcp = (const struct rte_tcp_hdr *)((const uint8_t *)ip + ip_hdr_len);
	return rte_be_to_cpu_16(tcp->dst_port) == VRDMA_FABRIC_TCP_PORT ||
	       rte_be_to_cpu_16(tcp->src_port) == VRDMA_FABRIC_TCP_PORT;
}

static int
v2_enable_rx_isolate(uint16_t port_id)
{
	struct rte_flow_error error;
	int ret;

	memset(&error, 0, sizeof(error));
	ret = rte_flow_isolate(port_id, 1, &error);
	if (ret != 0) {
		v2_log_flow_error("isolate", &error);
		return ret;
	}

	g_v2.hybrid_rx_isolate = true;
	RTE_LOG(INFO, VRDMA_FABRIC_V2,
		"hybrid rx isolate enabled on port %u (kernel keeps non-0x%04x)\n",
		port_id, VRDMA_V2_ETHERTYPE);
	return 0;
}

static int
v2_install_rx_flow(uint16_t port_id)
{
	struct rte_flow_attr attr = {0};
	struct rte_flow_item pattern[3];
	struct rte_flow_item_eth eth_spec;
	struct rte_flow_item_eth eth_mask;
	struct rte_flow_action actions[2];
	struct rte_flow_action_queue queue = { .index = 0 };
	struct rte_flow_error error;
	int ret;

	memset(&pattern, 0, sizeof(pattern));
	memset(&eth_spec, 0, sizeof(eth_spec));
	memset(&eth_mask, 0, sizeof(eth_mask));
	memset(&actions, 0, sizeof(actions));
	memset(&error, 0, sizeof(error));

	attr.ingress = 1;

	eth_spec.type = rte_cpu_to_be_16(VRDMA_V2_ETHERTYPE);
	eth_mask.type = RTE_BE16(0xffff);

	pattern[0].type = RTE_FLOW_ITEM_TYPE_ETH;
	pattern[0].spec = &eth_spec;
	pattern[0].mask = &eth_mask;
	pattern[1].type = RTE_FLOW_ITEM_TYPE_END;

	actions[0].type = RTE_FLOW_ACTION_TYPE_QUEUE;
	actions[0].conf = &queue;
	actions[1].type = RTE_FLOW_ACTION_TYPE_END;

	ret = rte_flow_validate(port_id, &attr, pattern, actions, &error);
	if (ret != 0) {
		v2_log_flow_error("validate", &error);
		return ret;
	}

	g_v2.rx_flow = rte_flow_create(port_id, &attr, pattern, actions, &error);
	if (!g_v2.rx_flow) {
		v2_log_flow_error("create", &error);
		return -EINVAL;
	}

	RTE_LOG(INFO, VRDMA_FABRIC_V2,
		"installed rx flow for ethertype 0x%04x on port %u queue 0\n",
		VRDMA_V2_ETHERTYPE, port_id);
	return 0;
}

static int
v2_send_packet_with_dst(uint8_t msg_type, int dst_backend,
			const struct rte_ether_addr *dst_override,
			const void *meta, uint16_t meta_len,
			const struct iovec *payload_iov, int payload_iovcnt,
			uint32_t payload_len, uint64_t req_id,
			uint16_t extra_flags)
{
	struct rte_mbuf *m;
	struct rte_ether_hdr *eth;
	struct vrdma_v2_hdr *hdr;
	uint64_t prof_start;
	uint64_t step_start;
	uint64_t copy_start;
	uint32_t copied_len = 0;
	uint32_t frame_len;
	uint32_t max_frame_len;
	uint16_t hdr_len = sizeof(*hdr);
	uint16_t hdr_flags;
	bool can_batch;
	int ret;
	uint8_t *cursor;
	int i;

	if (msg_type != VRDMA_V2_MSG_WR_ACK_BATCH &&
	    v2_wr_ack_flush_on_tx_enabled()) {
		ret = v2_flush_wr_ack_batch_if_due(false);
		if (ret != 0)
			return ret;
	}

	prof_start = vrdma_profile_tsc();
	if (unlikely(!g_v2.initialized))
		return -EINVAL;
	if (payload_iovcnt < 0)
		return -EINVAL;
	if (msg_type != VRDMA_V2_MSG_WR_BATCH) {
		ret = v2_flush_wr_tx_batch_if_due(true);
		if (ret != 0)
			return ret;
	}

	frame_len = sizeof(*eth) + hdr_len + meta_len + payload_len;
	max_frame_len = sizeof(*eth) + g_v2.mtu;
	if (frame_len > UINT16_MAX) {
		RTE_LOG(WARNING, VRDMA_FABRIC_V2,
			"tx drop oversize frame: msg_type=%u meta_len=%u payload_len=%u frame_len=%u exceeds_u16=1\n",
			msg_type, meta_len, payload_len, frame_len);
		return -EMSGSIZE;
	}
	if (max_frame_len && frame_len > max_frame_len) {
		RTE_LOG(WARNING, VRDMA_FABRIC_V2,
			"tx drop oversize frame: msg_type=%u meta_len=%u payload_len=%u frame_len=%u max_frame_len=%u mtu=%u\n",
			msg_type, meta_len, payload_len, frame_len,
			max_frame_len, g_v2.mtu);
		return -EMSGSIZE;
	}

	step_start = vrdma_profile_tsc();
	m = rte_pktmbuf_alloc(g_v2.mbuf_pool);
	v2_profile_add(VRDMA_V2_PROF_TX_ALLOC, step_start, frame_len);
	if (!m) {
		g_v2.stats.tx_alloc_fail++;
		if (v2_log_first_then_pow2(&v2_tx_alloc_fail_warn_count)) {
			RTE_LOG(WARNING, VRDMA_FABRIC_V2,
				"tx mbuf alloc failed: count=%llu msg_type=%u dst_backend=%d req_id=%llu frame_len=%u pool_mbufs=%u\n",
				(unsigned long long)v2_tx_alloc_fail_warn_count,
				msg_type, dst_backend, (unsigned long long)req_id,
				frame_len, VRDMA_V2_NB_MBUF);
		}
		return -ENOMEM;
	}
	if (frame_len > rte_pktmbuf_tailroom(m)) {
		RTE_LOG(WARNING, VRDMA_FABRIC_V2,
			"tx drop frame exceeds mbuf tailroom: msg_type=%u meta_len=%u payload_len=%u frame_len=%u tailroom=%u mtu=%u\n",
			msg_type, meta_len, payload_len, frame_len,
			(unsigned)rte_pktmbuf_tailroom(m), g_v2.mtu);
		rte_pktmbuf_free(m);
		return -EMSGSIZE;
	}

	eth = rte_pktmbuf_mtod(m, struct rte_ether_hdr *);
	hdr = (struct vrdma_v2_hdr *)(eth + 1);
	cursor = (uint8_t *)(hdr + 1);

	rte_ether_addr_copy(&g_v2.local_mac, &eth->src_addr);
	if (dst_override)
		rte_ether_addr_copy(dst_override, &eth->dst_addr);
	else if (g_v2.peer.seen &&
		    (msg_type == VRDMA_V2_MSG_HELLO_ACK ||
		     msg_type == VRDMA_V2_MSG_WR ||
		     msg_type == VRDMA_V2_MSG_WR_BATCH ||
		     msg_type == VRDMA_V2_MSG_WR_RESP ||
		     msg_type == VRDMA_V2_MSG_WR_ACK_BATCH ||
		     msg_type == VRDMA_V2_MSG_FRAG_ACK ||
		     msg_type == VRDMA_V2_MSG_QP_REG ||
	     msg_type == VRDMA_V2_MSG_QP_UNREG ||
	     msg_type == VRDMA_V2_MSG_GID_REG ||
	     msg_type == VRDMA_V2_MSG_GID_UNREG ||
	     msg_type == VRDMA_V2_MSG_MR_REG ||
	     msg_type == VRDMA_V2_MSG_MR_UNREG))
		rte_ether_addr_copy(&g_v2.peer.mac, &eth->dst_addr);
	else if (msg_type == VRDMA_V2_MSG_HELLO && g_v2.peer_mac_configured)
		rte_ether_addr_copy(&g_v2.configured_peer_mac, &eth->dst_addr);
	else
		rte_ether_addr_copy(&v2_broadcast_mac, &eth->dst_addr);
	eth->ether_type = rte_cpu_to_be_16(VRDMA_V2_ETHERTYPE);

	hdr->version = 1;
	hdr->msg_type = msg_type;
	hdr->hdr_len = rte_cpu_to_be_16(hdr_len);
	hdr->payload_len = rte_cpu_to_be_16(meta_len + payload_len);
	hdr_flags = extra_flags;
	if (req_id)
		hdr_flags |= VRDMA_V2_REQID_F_PRESENT;
	hdr->flags = rte_cpu_to_be_16(hdr_flags);
	hdr->src_backend = rte_cpu_to_be_32((uint32_t)g_v2.backend_id);
	hdr->dst_backend = rte_cpu_to_be_32((uint32_t)dst_backend);

	copy_start = vrdma_profile_tsc();
	if (meta_len && meta) {
		memcpy(cursor, meta, meta_len);
		cursor += meta_len;
		copied_len += meta_len;
	}

	for (i = 0; i < payload_iovcnt; i++) {
		if (!payload_iov[i].iov_base || payload_iov[i].iov_len == 0)
			continue;
		memcpy(cursor, payload_iov[i].iov_base, payload_iov[i].iov_len);
		cursor += payload_iov[i].iov_len;
		copied_len += payload_iov[i].iov_len;
	}
	v2_profile_add_detail(VRDMA_V2_PROF_TX_COPY, copy_start, copied_len,
			      payload_iovcnt, meta_len);

	m->data_len = (uint16_t)frame_len;
	m->pkt_len = frame_len;

	can_batch = v2_can_batch_packet(msg_type, frame_len, extra_flags);
	step_start = vrdma_profile_tsc();
	if (can_batch) {
		ret = v2_queue_small_tx_packet(m);
	} else {
		ret = v2_flush_small_tx_batch();
		if (ret == 0)
			ret = v2_tx_burst_retry(&m, 1);
	}
	v2_profile_add_detail(VRDMA_V2_PROF_TX_BURST, step_start, frame_len,
			      ret == 0 ? 1 : 0, can_batch ? 1 : 0);
	if (ret != 0) {
		RTE_LOG(WARNING, VRDMA_FABRIC_V2,
			"tx drop after retry: msg_type=%u dst_backend=%d req_id=%llu frame_len=%u retries=%u tx_retry=%llu tx_retry_fail=%llu batch=%u ret=%d\n",
			msg_type, dst_backend, (unsigned long long)req_id,
			frame_len, VRDMA_V2_TX_RETRY_MAX,
			(unsigned long long)g_v2.stats.tx_retry,
			(unsigned long long)g_v2.stats.tx_retry_fail,
			can_batch ? 1 : 0, ret);
		return ret;
	}

	if (msg_type == VRDMA_V2_MSG_HELLO)
		g_v2.stats.hello_tx++;
	else if (msg_type == VRDMA_V2_MSG_HELLO_ACK)
		g_v2.stats.hello_ack_tx++;
	else if (msg_type == VRDMA_V2_MSG_WR)
		g_v2.stats.wr_tx++;
	else if (msg_type == VRDMA_V2_MSG_WR_RESP)
		g_v2.stats.wr_resp_tx++;

	v2_profile_add_detail(VRDMA_V2_PROF_SEND_PACKET, prof_start, frame_len,
			      msg_type, payload_iovcnt);
	return 0;
}

static int
v2_send_packet(uint8_t msg_type, int dst_backend,
	       const void *meta, uint16_t meta_len,
	       const struct iovec *payload_iov, int payload_iovcnt,
	       uint32_t payload_len, uint64_t req_id,
	       uint16_t extra_flags)
{
	return v2_send_packet_with_dst(msg_type, dst_backend, NULL,
				       meta, meta_len, payload_iov,
				       payload_iovcnt, payload_len, req_id,
				       extra_flags);
}

static int
v2_send_hello_with_dst(const uint8_t *gid, uint16_t gid_len,
		       const struct rte_ether_addr *dst_override)
{
	struct vrdma_v2_hello hello;

	memset(&hello, 0, sizeof(hello));
	if (gid && gid_len > 0) {
		if (gid_len > VRDMA_V2_HELLO_GID_MAX)
			gid_len = VRDMA_V2_HELLO_GID_MAX;
		memcpy(hello.gid, gid, gid_len);
	}
	hello.gid_len = rte_cpu_to_be_16(gid_len);

	return v2_send_packet_with_dst(VRDMA_V2_MSG_HELLO, -1, dst_override,
				       &hello, sizeof(hello), NULL, 0, 0, 0, 0);
}

static int
v2_send_hello(const uint8_t *gid, uint16_t gid_len)
{
	return v2_send_hello_with_dst(gid, gid_len, NULL);
}

static int
v2_send_hello_ack(int dst_backend, const uint8_t *gid, uint16_t gid_len)
{
	struct vrdma_v2_hello hello;

	memset(&hello, 0, sizeof(hello));
	if (gid && gid_len > 0) {
		if (gid_len > VRDMA_V2_HELLO_GID_MAX)
			gid_len = VRDMA_V2_HELLO_GID_MAX;
		memcpy(hello.gid, gid, gid_len);
	}
	hello.gid_len = rte_cpu_to_be_16(gid_len);

	return v2_send_packet(VRDMA_V2_MSG_HELLO_ACK, dst_backend,
			      &hello, sizeof(hello), NULL, 0, 0, 0, 0);
}

static struct vrdma_v2_remote *
v2_remote_get(int backend_id, bool create)
{
	int i;

	for (i = 0; i < VRDMA_V2_MAX_BACKENDS; i++) {
		if (g_v2.remotes[i].backend_id == backend_id)
			return &g_v2.remotes[i];
	}
	if (!create)
		return NULL;
	for (i = 0; i < VRDMA_V2_MAX_BACKENDS; i++) {
		if (g_v2.remotes[i].backend_id < 0) {
			g_v2.remotes[i].backend_id = backend_id;
			return &g_v2.remotes[i];
		}
	}
	return NULL;
}

static bool
v2_gid_is_zero(const uint8_t *gid)
{
	int i;

	for (i = 0; i < 16; i++) {
		if (gid[i] != 0)
			return false;
	}
	return true;
}

static void
v2_link_local_gid_from_mac(const struct rte_ether_addr *mac, uint8_t gid[16])
{
	if (!gid)
		return;

	memset(gid, 0, 16);
	if (!mac)
		return;

	gid[0] = 0xfe;
	gid[1] = 0x80;
	gid[8] = mac->addr_bytes[0] ^ 0x02;
	gid[9] = mac->addr_bytes[1];
	gid[10] = mac->addr_bytes[2];
	gid[11] = 0xff;
	gid[12] = 0xfe;
	gid[13] = mac->addr_bytes[3];
	gid[14] = mac->addr_bytes[4];
	gid[15] = mac->addr_bytes[5];
}

static int
v2_gid_add(int backend_id, const uint8_t *gid)
{
	int i;
	char gid_buf[40];

	if (!gid || v2_gid_is_zero(gid))
		return 0;
	vrdma_format_gid(gid, gid_buf, sizeof(gid_buf));
	for (i = 0; i < (int)RTE_DIM(g_v2.gid_routes); i++) {
		if (g_v2.gid_routes[i].valid &&
		    g_v2.gid_routes[i].backend_id != backend_id &&
		    memcmp(g_v2.gid_routes[i].gid, gid, sizeof(g_v2.gid_routes[i].gid)) == 0) {
			RTE_LOG(WARNING, VRDMA_FABRIC_V2,
				"gid route conflict: gid=%s existing_backend=%d new_backend=%d\n",
				gid_buf, g_v2.gid_routes[i].backend_id, backend_id);
			return -EEXIST;
		}
	}
	for (i = 0; i < (int)RTE_DIM(g_v2.gid_routes); i++) {
		if (g_v2.gid_routes[i].valid &&
		    g_v2.gid_routes[i].backend_id == backend_id &&
		    memcmp(g_v2.gid_routes[i].gid, gid, sizeof(g_v2.gid_routes[i].gid)) == 0)
			return 0;
	}
	for (i = 0; i < (int)RTE_DIM(g_v2.gid_routes); i++) {
		if (!g_v2.gid_routes[i].valid) {
			g_v2.gid_routes[i].valid = true;
			g_v2.gid_routes[i].backend_id = backend_id;
			memcpy(g_v2.gid_routes[i].gid, gid, sizeof(g_v2.gid_routes[i].gid));
			RTE_LOG(INFO, VRDMA_FABRIC_V2,
				"gid route add: backend=%d gid=%s backend_gid_count=%d\n",
				backend_id, gid_buf, v2_backend_gid_count(backend_id));
			return 0;
		}
	}
	RTE_LOG(WARNING, VRDMA_FABRIC_V2,
		"gid route table full: backend=%d gid=%s\n",
		backend_id, gid_buf);
	return -ENOSPC;
}

static void
v2_gid_del(int backend_id, const uint8_t *gid)
{
	int i;

	if (!gid)
		return;
	for (i = 0; i < (int)RTE_DIM(g_v2.gid_routes); i++) {
		if (g_v2.gid_routes[i].valid &&
		    g_v2.gid_routes[i].backend_id == backend_id &&
		    memcmp(g_v2.gid_routes[i].gid, gid, sizeof(g_v2.gid_routes[i].gid)) == 0) {
			g_v2.gid_routes[i].valid = false;
			memset(g_v2.gid_routes[i].gid, 0, sizeof(g_v2.gid_routes[i].gid));
			g_v2.gid_routes[i].backend_id = -1;
			return;
		}
	}
}

static int
v2_rkey_to_idx(uint32_t rkey)
{
	if (rkey < 0x2000)
		return -1;
	rkey -= 0x2000;
	if (rkey >= VRDMA_MAX_MR)
		return -1;
	return (int)rkey;
}

static struct vrdma_fabric_peer **
v2_qp_reg_pick_slot(uint32_t qpn)
{
	if (g_v2.peer_table[qpn] && !g_v2.peer_table[qpn]->is_remote)
		return &g_v2.peer_remote_table[qpn];
	if (g_v2.peer_remote_table[qpn]) {
		rte_free(g_v2.peer_remote_table[qpn]);
		g_v2.peer_remote_table[qpn] = NULL;
	}
	return &g_v2.peer_table[qpn];
}

static void
v2_handle_qp_reg(uint32_t qpn, uint64_t gen, uint64_t epoch, int backend_id)
{
	struct vrdma_fabric_peer **slot;
	struct vrdma_fabric_peer *peer;
	const char *slot_name;

	if (qpn >= VRDMA_MAX_QP)
		return;
	g_v2.remote_qpn_backend_hint[qpn] = backend_id;
	slot = v2_qp_reg_pick_slot(qpn);
	slot_name = (slot == &g_v2.peer_remote_table[qpn]) ? "remote" : "primary";
	if (*slot && (*slot)->is_remote && (*slot)->backend_id == backend_id) {
		(*slot)->qp_gen = gen;
		(*slot)->qp_epoch = epoch;
		RTE_LOG(INFO, VRDMA_FABRIC_V2,
			"rx qp reg update: backend=%d qpn=%u gen=%llu epoch=%llu slot=%s\n",
			backend_id, qpn, (unsigned long long)gen,
			(unsigned long long)epoch, slot_name);
		return;
	}
	if (*slot) {
		rte_free(*slot);
		*slot = NULL;
	}
	peer = rte_zmalloc("vrdma_v2_peer", sizeof(*peer), 0);
	if (!peer)
		return;
	peer->backend_id = backend_id;
	peer->qpn = qpn;
	peer->qp_gen = gen;
	peer->qp_epoch = epoch;
	peer->is_remote = true;
	*slot = peer;
	RTE_LOG(INFO, VRDMA_FABRIC_V2,
		"rx qp reg add: backend=%d qpn=%u gen=%llu epoch=%llu slot=%s hint=%d\n",
		backend_id, qpn, (unsigned long long)gen,
		(unsigned long long)epoch, slot_name,
		g_v2.remote_qpn_backend_hint[qpn]);
}

static void
v2_handle_qp_unreg(uint32_t qpn, uint64_t gen, uint64_t epoch, int backend_id)
{
	struct vrdma_fabric_peer *peer;

	if (qpn >= VRDMA_MAX_QP)
		return;
	peer = g_v2.peer_remote_table[qpn];
	if (peer && peer->is_remote && peer->backend_id == backend_id &&
	    (!gen || peer->qp_gen == gen) &&
	    (!epoch || !peer->qp_epoch || peer->qp_epoch == epoch)) {
		RTE_LOG(INFO, VRDMA_FABRIC_V2,
			"rx qp unreg remote: backend=%d qpn=%u gen=%llu epoch=%llu\n",
			backend_id, qpn, (unsigned long long)gen,
			(unsigned long long)epoch);
		rte_free(peer);
		g_v2.peer_remote_table[qpn] = NULL;
		g_v2.remote_qpn_backend_hint[qpn] = -1;
		return;
	}
	peer = g_v2.peer_table[qpn];
	if (peer && peer->is_remote && peer->backend_id == backend_id &&
	    (!gen || peer->qp_gen == gen) &&
	    (!epoch || !peer->qp_epoch || peer->qp_epoch == epoch)) {
		RTE_LOG(INFO, VRDMA_FABRIC_V2,
			"rx qp unreg primary: backend=%d qpn=%u gen=%llu epoch=%llu\n",
			backend_id, qpn, (unsigned long long)gen,
			(unsigned long long)epoch);
		rte_free(peer);
		g_v2.peer_table[qpn] = NULL;
		g_v2.remote_qpn_backend_hint[qpn] = -1;
	}
}

static int
v2_send_qp_msg(uint8_t msg_type, uint32_t qpn, uint64_t gen, uint64_t epoch)
{
	struct vrdma_fabric_qp_msg msg;
	uint8_t meta_buf[sizeof(epoch) + sizeof(int)];
	struct iovec payload_iov;
	uint16_t meta_len = 0;
	int backend_meta = g_v2.backend_id;

	memset(&msg, 0, sizeof(msg));
	msg.qpn = qpn;
	msg.gen = gen;
	payload_iov.iov_base = &msg;
	payload_iov.iov_len = sizeof(msg);

	/*
	 * RX side parses control payload as:
	 *   [req_id/epoch if flags&REQID][backend_meta][qp_msg]
	 * WR/RESP callers already prepend req_id in meta; QP control messages
	 * need the same layout or the peer will consume backend_meta+qpn as the
	 * epoch and then drop the truncated qp_msg.
	 */
	if (epoch) {
		memcpy(meta_buf + meta_len, &epoch, sizeof(epoch));
		meta_len += sizeof(epoch);
	}
	memcpy(meta_buf + meta_len, &backend_meta, sizeof(backend_meta));
	meta_len += sizeof(backend_meta);
	RTE_LOG(INFO, VRDMA_FABRIC_V2,
		"tx qp msg: type=%s qpn=%u gen=%llu epoch=%llu backend_meta=%d peer_ready=%u\n",
		msg_type == VRDMA_V2_MSG_QP_REG ? "reg" : "unreg", qpn,
		(unsigned long long)gen, (unsigned long long)epoch,
		backend_meta, g_v2.peer.ready ? 1 : 0);

	return v2_send_packet(msg_type, -1, meta_buf, meta_len,
			      &payload_iov, 1, sizeof(msg), epoch, 0);
}

static int
v2_send_gid_msg(uint8_t msg_type, int backend_id, const uint8_t *gid)
{
	struct vrdma_fabric_gid_msg msg;

	memset(&msg, 0, sizeof(msg));
	memcpy(msg.gid, gid, sizeof(msg.gid));
	return v2_send_packet(msg_type, -1, &backend_id, sizeof(backend_id),
			      (const struct iovec[]){{ .iov_base = &msg, .iov_len = sizeof(msg) }},
			      1, sizeof(msg), 0, 0);
}

static int
v2_send_mr_reg(int backend_id, const struct vrdma_mr *mr)
{
	struct vrdma_fabric_mr_msg msg;
	struct iovec payload_iov[2];
	int payload_iovcnt = 1;
	uint32_t payload_len = sizeof(msg);
	uint32_t pages_len = 0;

	memset(&msg, 0, sizeof(msg));
	msg.rkey = mr->rkey;
	msg.lkey = mr->lkey;
	msg.access_flags = mr->access_flags;
	msg.npages = mr->npages;
	msg.is_dma = mr->is_dma ? 1 : 0;
	msg.iova = mr->iova;
	msg.length = mr->length;

	payload_iov[0].iov_base = &msg;
	payload_iov[0].iov_len = sizeof(msg);
	if (!mr->is_dma && mr->npages && mr->pages) {
		pages_len = mr->npages * sizeof(uint64_t);
		if (payload_len + pages_len <= VRDMA_FABRIC_MAX_DATA) {
			payload_iov[1].iov_base = mr->pages;
			payload_iov[1].iov_len = pages_len;
			payload_iovcnt = 2;
			payload_len += pages_len;
		} else {
			msg.npages = 0;
		}
	}

	return v2_send_packet(VRDMA_V2_MSG_MR_REG, -1, &backend_id,
			      sizeof(backend_id), payload_iov, payload_iovcnt,
			      payload_len, 0, 0);
}

static int
v2_send_mr_unreg(int backend_id, uint32_t rkey)
{
	struct vrdma_fabric_mr_msg msg;

	memset(&msg, 0, sizeof(msg));
	msg.rkey = rkey;
	return v2_send_packet(VRDMA_V2_MSG_MR_UNREG, -1, &backend_id,
			      sizeof(backend_id),
			      (const struct iovec[]){{ .iov_base = &msg, .iov_len = sizeof(msg) }},
			      1, sizeof(msg), 0, 0);
}

static void
v2_replay_local_state(void)
{
	int vid;
	int local_gid_count = 0;
	int local_mr_count = 0;
	int local_qp_count = 0;
	bool paired_gid_replayed = false;

	if (!g_v2.initialized || g_v2.backend_id < 0 || !g_v2.peer.ready)
		return;

	if (g_v2.paired_net.paired_mac_valid) {
		(void)v2_register_paired_net_gid("replay");
		paired_gid_replayed = true;
	}

	RTE_LOG(INFO, VRDMA_FABRIC_V2,
		"replay local state backend=%d transport=%d paired_gid=%u local_gid_routes=%d\n",
		g_v2.backend_id, (int)VRDMA_FABRIC_TRANSPORT_DPDK,
		paired_gid_replayed ? 1 : 0,
		v2_backend_gid_count(g_v2.backend_id));

	for (vid = 0; vid < RTE_MAX_VHOST_DEVICE; vid++) {
		struct vrdma_dev *dev = vrdma_dev_get(vid);
		int i;

		if (!dev)
			continue;

		v2_publish_mem(g_v2.backend_id, &dev->local_mem);

		for (i = 0; i < VRDMA_MAX_GID; i++) {
			if (!dev->gids[i].valid)
				continue;
			local_gid_count++;
			v2_register_gid(g_v2.backend_id, dev->gids[i].gid,
					sizeof(dev->gids[i].gid));
		}

		for (i = 0; i < VRDMA_MAX_MR; i++) {
			if (!dev->mrs[i])
				continue;
			local_mr_count++;
			v2_register_mr(g_v2.backend_id, dev->mrs[i]);
		}
	}

	for (vid = 0; vid < VRDMA_MAX_QP; vid++) {
		if (!g_v2.peer_table[vid] || g_v2.peer_table[vid]->is_remote)
			continue;
		local_qp_count++;
		v2_register_qp(g_v2.peer_table[vid]->dev, vid);
	}

	RTE_LOG(INFO, VRDMA_FABRIC_V2,
		"replay local state done: backend=%d paired_gid=%u dev_gids=%d mrs=%d qps=%d local_gid_routes=%d\n",
		g_v2.backend_id, paired_gid_replayed ? 1 : 0,
		local_gid_count, local_mr_count, local_qp_count,
		v2_backend_gid_count(g_v2.backend_id));
}

static int
v2_ethdev_start(uint16_t port_id, uint16_t queue_num, uint16_t mtu)
{
	struct rte_eth_conf port_conf;
	struct rte_eth_dev_info dev_info;
	uint16_t rx_desc = VRDMA_V2_RX_DESC;
	uint16_t tx_desc = VRDMA_V2_TX_DESC;
	uint16_t q;
	int ret;
	int socket_id;

	memset(&port_conf, 0, sizeof(port_conf));
	memset(&dev_info, 0, sizeof(dev_info));
	port_conf.rxmode.mtu = mtu;

	ret = rte_eth_dev_info_get(port_id, &dev_info);
	if (ret < 0)
		return ret;

	ret = rte_eth_dev_configure(port_id, queue_num, queue_num, &port_conf);
	if (ret < 0)
		return ret;

	ret = rte_eth_dev_adjust_nb_rx_tx_desc(port_id, &rx_desc, &tx_desc);
	if (ret < 0)
		return ret;
	RTE_LOG(INFO, VRDMA_FABRIC_V2,
		"port %u queue desc: rx=%u tx=%u requested_rx=%u requested_tx=%u\n",
		port_id, rx_desc, tx_desc, VRDMA_V2_RX_DESC, VRDMA_V2_TX_DESC);

	socket_id = rte_eth_dev_socket_id(port_id);
	if (socket_id < 0)
		socket_id = rte_socket_id();

	for (q = 0; q < queue_num; q++) {
		ret = rte_eth_rx_queue_setup(port_id, q, rx_desc,
					     socket_id, NULL, g_v2.mbuf_pool);
		if (ret < 0)
			return ret;

		ret = rte_eth_tx_queue_setup(port_id, q, tx_desc,
					     socket_id, NULL);
		if (ret < 0)
			return ret;
	}

	if (vrdma_runtime_is_hybrid()) {
		ret = v2_enable_rx_isolate(port_id);
		if (ret < 0) {
			RTE_LOG(WARNING, VRDMA_FABRIC_V2,
				"hybrid rx isolate failed on port %u: %d (will reinject fabric TCP via tap)\n",
				port_id, ret);
		}
	}

	ret = rte_eth_dev_start(port_id);
	if (ret < 0)
		return ret;

	if (mtu > 0) {
		ret = rte_eth_dev_set_mtu(port_id, mtu);
		if (ret < 0) {
			RTE_LOG(WARNING, VRDMA_FABRIC_V2,
				"port %u set mtu %u failed: %d\n",
				port_id, mtu, ret);
		}
	}

	if (g_v2.paired_net.enabled && !vrdma_runtime_is_hybrid()) {
		ret = rte_eth_promiscuous_enable(port_id);
		if (ret < 0) {
			RTE_LOG(WARNING, VRDMA_FABRIC_V2,
				"port %u promiscuous enable failed: %d\n",
				port_id, ret);
		} else {
			RTE_LOG(INFO, VRDMA_FABRIC_V2,
				"port %u promiscuous enabled\n", port_id);
		}
	} else if (g_v2.paired_net.enabled && vrdma_runtime_is_hybrid()) {
		RTE_LOG(INFO, VRDMA_FABRIC_V2,
			"port %u promiscuous skipped (hybrid; kernel fabric TCP)\n",
			port_id);
	} else {
		RTE_LOG(INFO, VRDMA_FABRIC_V2,
			"port %u promiscuous skipped (paired net coexist disabled)\n",
			port_id);
	}
	ret = rte_eth_macaddr_get(port_id, &g_v2.local_mac);
	if (ret < 0)
		return ret;

	ret = v2_install_rx_flow(port_id);
	if (ret < 0)
		RTE_LOG(WARNING, VRDMA_FABRIC_V2,
			"rx flow install skipped/failed on port %u: %d\n",
			port_id, ret);

	return 0;
}

static int
v2_init(const struct vrdma_fabric_cfg *cfg)
{
	uint16_t port_id = cfg ? cfg->port_id : 0;
	uint16_t queue_num = cfg && cfg->queue_num ? cfg->queue_num : 1;
	uint16_t mtu = cfg && cfg->mtu ? cfg->mtu : 1500;
	uint16_t mbuf_data_room = v2_mbuf_data_room_size(mtu);
	int ret;

	if (!cfg || cfg->mode != VRDMA_RUNTIME_MODE_V2) {
		RTE_LOG(ERR, VRDMA_FABRIC_V2,
			"refusing to start V2 DPDK fabric without --vrdma-mode v2\n");
		return -EINVAL;
	}

	if (queue_num == 0 || queue_num > VRDMA_V2_MAX_QUEUES)
		return -EINVAL;

	v2_reset_state();
	g_v2.port_id = port_id;
	g_v2.queue_num = queue_num;
	g_v2.mtu = mtu;
	g_v2.backend_id = cfg ? cfg->backend_id : -1;
	g_v2.peer_mac_configured = cfg ? cfg->peer_mac_valid : false;
	if (g_v2.peer_mac_configured)
		rte_ether_addr_copy((const struct rte_ether_addr *)cfg->peer_mac,
				    &g_v2.configured_peer_mac);
	if (cfg && cfg->paired_net_ifname && cfg->paired_net_ifname[0] != '\0') {
		g_v2.paired_net.enabled = true;
		snprintf(g_v2.paired_net.ifname, sizeof(g_v2.paired_net.ifname),
			 "%s", cfg->paired_net_ifname);
		v2_paired_net_retry_now();
	}
	if (cfg && cfg->paired_net_mac_valid)
		v2_set_paired_net_mac(cfg->paired_net_mac, true);

	g_v2.mbuf_pool = rte_pktmbuf_pool_create(v2_pool_name(), VRDMA_V2_NB_MBUF,
						 VRDMA_V2_MBUF_CACHE, 0,
						 mbuf_data_room,
						 rte_socket_id());
	if (!g_v2.mbuf_pool && rte_errno != EEXIST) {
		RTE_LOG(ERR, VRDMA_FABRIC_V2,
			"create mempool failed: %s\n", rte_strerror(rte_errno));
		return -rte_errno;
	}

	if (!g_v2.mbuf_pool)
		g_v2.mbuf_pool = rte_mempool_lookup(v2_pool_name());
	if (!g_v2.mbuf_pool)
		return -ENOENT;

	ret = v2_ethdev_start(port_id, queue_num, mtu);
	if (ret < 0) {
		RTE_LOG(ERR, VRDMA_FABRIC_V2,
			"port %u start failed: %d\n", port_id, ret);
		return ret;
	}

	g_v2.initialized = true;
	v2_update_paired_net_bridge_bypass();
	if (g_v2.paired_net.enabled && g_v2.paired_net.paired_mac_valid)
		v2_install_paired_mac_to_port();
	(void)v2_register_paired_net_gid("init");
	RTE_LOG(INFO, VRDMA_FABRIC_V2,
		"fabric v2 dpdk init ok: backend_id=%d port=%u queues=%u mtu=%u mbuf_data_room=%u rx_drain_budget=%u stats_log_ms=%u small_tx_batch=%u small_tx_batch_max=%u small_tx_max_bytes=%u small_tx_defer=%u wr_tx_batch=%u wr_tx_batch_max=%u wr_tx_item_max=%u wr_tx_bytes=%u wr_tx_flush_min=%u frag_pace_every=%u frag_pace_pause=%u frag_wr_window=%u frag_resp_window=%u direct_resp_rx=%u direct_wr_rx=%u mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
		g_v2.backend_id, g_v2.port_id, g_v2.queue_num, g_v2.mtu,
		mbuf_data_room, v2_rx_drain_budget(),
		v2_stats_log_interval_ms(),
		v2_small_tx_batch_enabled() ? 1U : 0U,
		v2_small_tx_batch_max(), v2_small_tx_max_bytes(),
		v2_small_tx_defer_flush_enabled() ? 1U : 0U,
		v2_wr_tx_batch_enabled() ? 1U : 0U,
		v2_wr_tx_batch_max(), v2_wr_tx_batch_item_max(),
		v2_wr_tx_batch_effective_bytes(), v2_wr_tx_batch_flush_min(),
		v2_frag_tx_pace_every(), v2_frag_tx_pace_pause(),
		v2_frag_wr_window(), v2_frag_resp_window(),
		v2_direct_resp_rx_enabled() ? 1U : 0U,
		v2_direct_wr_rx_enabled() ? 1U : 0U,
		g_v2.local_mac.addr_bytes[0], g_v2.local_mac.addr_bytes[1],
		g_v2.local_mac.addr_bytes[2], g_v2.local_mac.addr_bytes[3],
		g_v2.local_mac.addr_bytes[4], g_v2.local_mac.addr_bytes[5]);
	if (g_v2.peer_mac_configured) {
		RTE_LOG(INFO, VRDMA_FABRIC_V2,
			"fabric v2 using configured peer mac %02x:%02x:%02x:%02x:%02x:%02x for directed HELLO/control traffic\n",
			g_v2.configured_peer_mac.addr_bytes[0],
			g_v2.configured_peer_mac.addr_bytes[1],
			g_v2.configured_peer_mac.addr_bytes[2],
			g_v2.configured_peer_mac.addr_bytes[3],
			g_v2.configured_peer_mac.addr_bytes[4],
			g_v2.configured_peer_mac.addr_bytes[5]);
	}
	if (g_v2.paired_net.enabled) {
		RTE_LOG(INFO, VRDMA_FABRIC_V2,
			"paired net coexist enabled on host ifname %s\n",
			g_v2.paired_net.ifname);
		if (!g_v2.paired_net.paired_mac_valid) {
			RTE_LOG(INFO, VRDMA_FABRIC_V2,
				"paired net coexist awaiting paired virtio-net mac before unicast PF->tap forwarding\n");
		}
	}
	return 0;
}

static void
v2_fini(void)
{
	struct rte_flow_error error;

	if (g_v2.initialized) {
		(void)v2_flush_wr_tx_batch_if_due(true);
		(void)v2_flush_wr_ack_batch_if_due(true);
	}
	if (g_v2.rx_flow) {
		memset(&error, 0, sizeof(error));
		if (rte_flow_destroy(g_v2.port_id, g_v2.rx_flow, &error) != 0)
			v2_log_flow_error("destroy", &error);
		g_v2.rx_flow = NULL;
	}
	if (g_v2.initialized)
		rte_eth_dev_stop(g_v2.port_id);
	v2_reset_state();
}

static int
v2_publish_mem(int backend_id, const struct vrdma_mem_table *mem)
{
	RTE_SET_USED(backend_id);
	RTE_SET_USED(mem);
	RTE_LOG(INFO, VRDMA_FABRIC_V2,
		"fabric v2 dpdk: publish_mem skipped, raw fabric does not sync host fds\n");
	return 0;
}

static int
v2_register_backend(int backend_id, const uint8_t *gid, int gid_len)
{
	int ret;
	bool fallback_sent = false;

	g_v2.backend_id = backend_id;
	if (!g_v2.initialized)
		return -EINVAL;

	ret = v2_send_hello(gid, gid_len > 0 ? (uint16_t)gid_len : 0);
	if (ret == 0 && !g_v2.peer.ready && g_v2.peer_mac_configured) {
		int br_ret;

		br_ret = v2_send_hello_with_dst(gid, gid_len > 0 ? (uint16_t)gid_len : 0,
						&v2_broadcast_mac);
		if (br_ret == 0)
			fallback_sent = true;
		else if (ret == 0)
			ret = br_ret;
	}
	if (ret < 0) {
		RTE_LOG(WARNING, VRDMA_FABRIC_V2,
			"send HELLO failed for backend %d: %d\n",
			backend_id, ret);
		return ret;
	}

	RTE_LOG(INFO, VRDMA_FABRIC_V2,
		"HELLO sent: backend_id=%d gid_len=%d mode=%s%s\n",
		backend_id, gid_len,
		g_v2.peer_mac_configured ? "directed" : "broadcast",
		fallback_sent ? "+broadcast-fallback" : "");
	return 0;
}

static void
v2_register_qp(struct vrdma_dev *dev, uint32_t qpn)
{
	struct vrdma_fabric_peer *peer;

	if (qpn >= VRDMA_MAX_QP)
		return;
	if (g_v2.peer_table[qpn] && g_v2.peer_table[qpn]->is_remote) {
		if (g_v2.peer_remote_table[qpn])
			rte_free(g_v2.peer_remote_table[qpn]);
		g_v2.peer_remote_table[qpn] = g_v2.peer_table[qpn];
		g_v2.peer_table[qpn] = NULL;
	}
	if (!g_v2.peer_table[qpn]) {
		g_v2.peer_table[qpn] = rte_zmalloc("vrdma_v2_local_peer",
						    sizeof(*g_v2.peer_table[qpn]), 0);
		if (!g_v2.peer_table[qpn])
			return;
	}
	peer = g_v2.peer_table[qpn];
	g_v2.local_qp_gen[qpn]++;
	if (g_v2.local_qp_gen[qpn] == 0)
		g_v2.local_qp_gen[qpn] = 1;
	peer->backend_id = g_v2.backend_id;
	peer->dev = dev;
	peer->qpn = qpn;
	peer->qp_gen = g_v2.local_qp_gen[qpn];
	peer->qp_epoch = 1;
	peer->is_remote = false;
	if (g_v2.peer.ready)
		(void)v2_send_qp_msg(VRDMA_V2_MSG_QP_REG, qpn, peer->qp_gen, peer->qp_epoch);
}

static void
v2_unregister_qp(uint32_t qpn)
{
	struct vrdma_fabric_peer *peer;
	uint64_t gen = 0;
	uint64_t epoch = 0;

	if (qpn >= VRDMA_MAX_QP)
		return;
	peer = g_v2.peer_table[qpn];
	if (peer) {
		gen = peer->qp_gen;
		epoch = peer->qp_epoch;
		rte_free(peer);
		g_v2.peer_table[qpn] = NULL;
	}
	if (g_v2.peer.ready)
		(void)v2_send_qp_msg(VRDMA_V2_MSG_QP_UNREG, qpn, gen, epoch);
}

static void
v2_handle_hello(const struct rte_ether_hdr *eth, const struct vrdma_v2_hdr *hdr,
		const struct vrdma_v2_hello *hello)
{
	uint16_t gid_len = rte_be_to_cpu_16(hello->gid_len);
	int src_backend = (int)rte_be_to_cpu_32(hdr->src_backend);
	char gid_buf[40];

	if (gid_len > VRDMA_V2_HELLO_GID_MAX)
		gid_len = VRDMA_V2_HELLO_GID_MAX;
	if (gid_len > 0)
		vrdma_format_gid(hello->gid, gid_buf, sizeof(gid_buf));
	else
		snprintf(gid_buf, sizeof(gid_buf), "(none)");

	g_v2.peer.seen = true;
	g_v2.peer.backend_id = src_backend;
	g_v2.peer.gid_len = gid_len;
	memcpy(g_v2.peer.gid, hello->gid, gid_len);
	rte_ether_addr_copy(&eth->src_addr, &g_v2.peer.mac);

	if (hdr->msg_type == VRDMA_V2_MSG_HELLO) {
		g_v2.stats.hello_rx++;
		g_v2.peer.ready = true;
		(void)v2_send_hello_ack(src_backend, hello->gid, gid_len);
		v2_replay_local_state();
	} else {
		g_v2.stats.hello_ack_rx++;
		g_v2.peer.ready = true;
		v2_replay_local_state();
	}

	RTE_LOG(INFO, VRDMA_FABRIC_V2,
		"peer discovered: backend=%d ready=%u mac=%02x:%02x:%02x:%02x:%02x:%02x hello_gid=%s gid_len=%u type=%s\n",
		g_v2.peer.backend_id, g_v2.peer.ready ? 1 : 0,
		g_v2.peer.mac.addr_bytes[0], g_v2.peer.mac.addr_bytes[1],
		g_v2.peer.mac.addr_bytes[2], g_v2.peer.mac.addr_bytes[3],
		g_v2.peer.mac.addr_bytes[4], g_v2.peer.mac.addr_bytes[5],
		gid_buf, gid_len,
		hdr->msg_type == VRDMA_V2_MSG_HELLO ? "hello" : "hello-ack");
}

static int
v2_handle_wr_batch(const uint8_t *payload, uint32_t payload_len,
		   int src_backend, bool owned_payload)
{
	const struct vrdma_v2_wr_batch_msg *msg;
	const uint8_t *cursor;
	uint32_t remain;
	uint16_t count;
	uint16_t i;
	uint64_t handle_start;

	if (!payload || payload_len < sizeof(*msg))
		return -EINVAL;

	msg = (const struct vrdma_v2_wr_batch_msg *)(uintptr_t)payload;
	count = msg->count;
	if (count == 0 || count > VRDMA_V2_WR_TX_BATCH_MAX)
		return -EINVAL;

	cursor = payload + sizeof(*msg);
	remain = payload_len - sizeof(*msg);
	for (i = 0; i < count; i++) {
		const struct vrdma_v2_wr_batch_entry *entry;
		uint32_t data_len;

		if (remain < sizeof(*entry))
			return -EINVAL;
		entry = (const struct vrdma_v2_wr_batch_entry *)(uintptr_t)cursor;
		data_len = entry->data_len;
		cursor += sizeof(*entry);
		remain -= sizeof(*entry);

		if (data_len > remain || data_len > VRDMA_FABRIC_MAX_DATA)
			return -EINVAL;
		if (entry->wr.opcode != VRDMA_WR_RDMA_WRITE &&
		    entry->wr.opcode != VRDMA_WR_RDMA_WRITE_WITH_IMM)
			return -EINVAL;
		if (entry->wr.data_len != data_len)
			return -EINVAL;
		cursor += data_len;
		remain -= data_len;
	}
	if (remain != 0)
		return -EINVAL;

	g_v2.stats.wr_batch_rx++;
	g_v2.stats.wr_batch_items_rx += count;
	handle_start = vrdma_profile_tsc();
	cursor = payload + sizeof(*msg);
	uint64_t ack_ids[VRDMA_V2_WR_TX_BATCH_MAX];
	uint16_t ack_count = 0;
	for (i = 0; i < count; i++) {
		const struct vrdma_v2_wr_batch_entry *entry;
		const uint8_t *data;
		uint32_t data_len;
		uint32_t status = 1;

		entry = (const struct vrdma_v2_wr_batch_entry *)(uintptr_t)cursor;
		data_len = entry->data_len;
		data = cursor + sizeof(*entry);
		g_v2.stats.wr_rx++;
		if (vrdma_data_handle_remote_write_noack(&entry->wr, data,
							 data_len,
							 src_backend,
							 entry->req_id,
							 &status) != 0)
			status = 1;
		if (status == 0) {
			if (entry->req_id)
				ack_ids[ack_count++] = entry->req_id;
		} else if (entry->req_id) {
			(void)v2_send_resp(src_backend, entry->req_id,
					   status, NULL, 0);
		}
		cursor = data + data_len;
	}
	if (ack_count) {
		int ack_ret;

		ack_ret = v2_queue_wr_ack_many(src_backend, ack_ids, ack_count);
		if (ack_ret == -EOPNOTSUPP) {
			for (i = 0; i < ack_count; i++)
				(void)v2_send_resp(src_backend, ack_ids[i],
						   0, NULL, 0);
		} else if (ack_ret != 0) {
			return ack_ret;
		}
	}
	v2_profile_add_detail(VRDMA_V2_PROF_HANDLE_WR, handle_start,
			      payload_len, count, owned_payload ? 1 : 0);
	return 0;
}

static int
v2_poll(void)
{
	struct rte_mbuf *pkts[VRDMA_V2_BURST];
	uint64_t prof_start;
	uint16_t q;
	int total = 0;

	prof_start = vrdma_profile_tsc();
	if (!g_v2.initialized)
		return 0;

	(void)v2_flush_small_tx_batch_if_due(false);
	(void)v2_flush_wr_tx_batch_if_due(false);
	v2_reassembly_expire_scan();
	v2_stats_log_if_due();
	total += v2_paired_net_poll_tap();

	for (q = 0; q < g_v2.queue_num; q++) {
		uint32_t drained = 0;
		uint32_t drain_budget = v2_rx_drain_budget();

		while (drained < drain_budget) {
			uint16_t nb_rx;
			uint16_t i;

			nb_rx = rte_eth_rx_burst(g_v2.port_id, q, pkts,
						 VRDMA_V2_BURST);
			if (nb_rx == 0)
				break;

			drained += nb_rx;
			total += nb_rx;
			for (i = 0; i < nb_rx; i++) {
				struct rte_mbuf *m = pkts[i];
				struct rte_ether_hdr *eth;
				struct vrdma_v2_hdr *hdr;
			struct vrdma_v2_hello *hello;
			struct vrdma_v2_frag_hdr frag_hdr;
			struct vrdma_fabric_wr_msg *wr;
			struct vrdma_fabric_resp_msg *resp;
			struct vrdma_v2_frag_ack *ack;
			struct vrdma_fabric_qp_msg *qp_msg;
			struct vrdma_fabric_gid_msg *gid_msg;
			struct vrdma_fabric_mr_msg *mr_msg;
			struct vrdma_v2_wr_ack_batch_msg *ack_batch;
			struct vrdma_v2_remote *remote;
			const uint8_t *payload;
			uint8_t *owned_payload = NULL;
			uint16_t ether_type;
			uint16_t hdr_len;
			uint32_t payload_len;
			int32_t dst_backend;
			int32_t src_backend;
			uint16_t flags;
			uint64_t req_id = 0;
			int backend_meta = -1;

			if (i + 1 < nb_rx)
				rte_prefetch0(rte_pktmbuf_mtod(pkts[i + 1], void *));
			if (unlikely(rte_pktmbuf_pkt_len(m) <
				     sizeof(*eth) + sizeof(*hdr))) {
				g_v2.stats.rx_drop++;
				rte_pktmbuf_free(m);
				continue;
			}

			eth = rte_pktmbuf_mtod(m, struct rte_ether_hdr *);
			if (rte_is_same_ether_addr(&eth->src_addr, &g_v2.local_mac)) {
				rte_pktmbuf_free(m);
				continue;
			}

			ether_type = rte_be_to_cpu_16(eth->ether_type);
			if (ether_type != VRDMA_V2_ETHERTYPE) {
				bool forward_tap = v2_paired_net_should_forward_to_tap(eth);

				if (v2_paired_net_is_local_guest_src(eth)) {
					g_v2.stats.pf_to_tap_drop++;
					rte_pktmbuf_free(m);
					continue;
				}
				if (!forward_tap && vrdma_runtime_is_hybrid()) {
					if (!g_v2.hybrid_rx_isolate)
						forward_tap = true;
					else if (v2_is_fabric_tcp_control(m, ether_type))
						forward_tap = true;
				}
				if (forward_tap) {
					if (v2_paired_net_forward_to_tap(m) < 0)
						g_v2.stats.pf_to_tap_drop++;
					else
						total++;
				} else if (vrdma_runtime_is_hybrid()) {
					g_v2.stats.rx_drop++;
				}
				rte_pktmbuf_free(m);
				continue;
			}

			hdr = (struct vrdma_v2_hdr *)(eth + 1);
			hdr_len = rte_be_to_cpu_16(hdr->hdr_len);
			payload_len = rte_be_to_cpu_16(hdr->payload_len);
			dst_backend = (int32_t)rte_be_to_cpu_32(hdr->dst_backend);
			src_backend = (int32_t)rte_be_to_cpu_32(hdr->src_backend);
			flags = rte_be_to_cpu_16(hdr->flags);
			if (hdr->version != 1 ||
			    hdr_len < sizeof(*hdr) ||
			    rte_pktmbuf_pkt_len(m) < sizeof(*eth) + hdr_len + payload_len) {
				g_v2.stats.rx_drop++;
				rte_pktmbuf_free(m);
				continue;
			}

			if (dst_backend != -1 && dst_backend != g_v2.backend_id) {
				rte_pktmbuf_free(m);
				continue;
			}

				payload = (const uint8_t *)hdr + hdr_len;
				if (flags & VRDMA_V2_REQID_F_PRESENT) {
					if (payload_len < sizeof(uint64_t)) {
						g_v2.stats.rx_drop++;
					rte_pktmbuf_free(m);
					continue;
				}
				memcpy(&req_id, payload, sizeof(req_id));
				payload += sizeof(req_id);
				payload_len -= sizeof(req_id);
			}
			if (flags & VRDMA_V2_FRAG_F_PRESENT) {
				int reasm_rc;

				if (hdr->msg_type != VRDMA_V2_MSG_WR &&
				    hdr->msg_type != VRDMA_V2_MSG_WR_RESP) {
					g_v2.stats.frag_reassembly_drop++;
					g_v2.stats.rx_drop++;
					rte_pktmbuf_free(m);
					continue;
				}
				if (payload_len < sizeof(frag_hdr)) {
					g_v2.stats.frag_reassembly_drop++;
					g_v2.stats.rx_drop++;
					rte_pktmbuf_free(m);
					continue;
				}
				memcpy(&frag_hdr, payload, sizeof(frag_hdr));
				payload += sizeof(frag_hdr);
				payload_len -= sizeof(frag_hdr);
				reasm_rc = v2_reassembly_feed(hdr->msg_type, src_backend,
							      req_id, &frag_hdr,
							      payload, payload_len,
							      &owned_payload,
							      &payload_len);
				if (reasm_rc < 0) {
					g_v2.stats.frag_reassembly_drop++;
					g_v2.stats.rx_drop++;
					rte_pktmbuf_free(m);
					continue;
				}
				if (reasm_rc == 2) {
					rte_pktmbuf_free(m);
					continue;
				}
				if (reasm_rc > 0) {
					rte_pktmbuf_free(m);
					continue;
				}
				payload = owned_payload;
			}
			if ((hdr->msg_type == VRDMA_V2_MSG_QP_REG ||
			     hdr->msg_type == VRDMA_V2_MSG_QP_UNREG ||
			     hdr->msg_type == VRDMA_V2_MSG_GID_REG ||
			     hdr->msg_type == VRDMA_V2_MSG_GID_UNREG ||
			     hdr->msg_type == VRDMA_V2_MSG_MR_REG ||
			     hdr->msg_type == VRDMA_V2_MSG_MR_UNREG) &&
			    payload_len >= sizeof(backend_meta)) {
				memcpy(&backend_meta, payload, sizeof(backend_meta));
				payload += sizeof(backend_meta);
				payload_len -= sizeof(backend_meta);
			}

				if (hdr->msg_type == VRDMA_V2_MSG_HELLO ||
				    hdr->msg_type == VRDMA_V2_MSG_HELLO_ACK) {
					if (payload_len < sizeof(*hello)) {
						g_v2.stats.rx_drop++;
						rte_pktmbuf_free(m);
						continue;
					}
					hello = (struct vrdma_v2_hello *)(uintptr_t)payload;
					v2_handle_hello(eth, hdr, hello);
				} else if (hdr->msg_type == VRDMA_V2_MSG_WR) {
					uint64_t handle_start;

					if (payload_len < sizeof(*wr)) {
						g_v2.stats.rx_drop++;
						rte_free(owned_payload);
						rte_pktmbuf_free(m);
						continue;
					}
					wr = (struct vrdma_fabric_wr_msg *)(uintptr_t)payload;
					payload += sizeof(*wr);
					payload_len -= sizeof(*wr);
					g_v2.stats.wr_rx++;
					handle_start = vrdma_profile_tsc();
					(void)vrdma_data_handle_remote_wr(
						wr, payload, payload_len, src_backend, req_id);
					v2_profile_add_detail(VRDMA_V2_PROF_HANDLE_WR,
							      handle_start,
							      payload_len, wr->opcode,
							      owned_payload ? 1 : 0);
				} else if (hdr->msg_type == VRDMA_V2_MSG_WR_BATCH) {
					if (v2_handle_wr_batch(payload, payload_len,
							       src_backend,
							       owned_payload != NULL) != 0) {
						g_v2.stats.rx_drop++;
						rte_free(owned_payload);
						rte_pktmbuf_free(m);
						continue;
					}
				} else if (hdr->msg_type == VRDMA_V2_MSG_WR_RESP) {
					uint32_t data_len;
					uint32_t raw_payload_len;
					uint64_t handle_start;

					if (payload_len < sizeof(*resp)) {
						g_v2.stats.rx_drop++;
						rte_free(owned_payload);
						rte_pktmbuf_free(m);
						continue;
					}
					resp = (struct vrdma_fabric_resp_msg *)(uintptr_t)payload;
					payload += sizeof(*resp);
					payload_len -= sizeof(*resp);
					raw_payload_len = payload_len;
					data_len = resp->data_len;
					if (data_len > payload_len)
						data_len = payload_len;
					if ((resp->data_len >= 8192 || resp->status != 0 ||
					     data_len != resp->data_len) &&
					    v2_log_first_then_pow2(&v2_wr_resp_rx_diag_count)) {
						RTE_LOG(WARNING, VRDMA_FABRIC_V2,
							"V2 WR_RESP rx diag: count=%llu req_id=%llu src_backend=%d status=%u resp_data_len=%u payload_data_len=%u used_data_len=%u flags=0x%x owned=%u\n",
							(unsigned long long)v2_wr_resp_rx_diag_count,
							(unsigned long long)req_id, src_backend,
							resp->status, resp->data_len,
							raw_payload_len, data_len, flags,
							owned_payload ? 1 : 0);
					}
					g_v2.stats.wr_resp_rx++;
					v2_frag_wr_window_release_if_write(req_id);
					handle_start = vrdma_profile_tsc();
					if (!v2_try_complete_direct_resp(req_id, resp->status,
									 payload, data_len)) {
						(void)vrdma_data_handle_remote_resp(
							req_id, resp->status, payload,
							data_len);
					}
					v2_profile_add_detail(VRDMA_V2_PROF_HANDLE_RESP,
							      handle_start,
							      data_len, resp->status,
							      owned_payload ? 1 : 0);
				} else if (hdr->msg_type == VRDMA_V2_MSG_WR_ACK_BATCH) {
					uint16_t ack_count;
					uint16_t ai;
					uint64_t ack_req_ids[VRDMA_V2_WR_ACK_BATCH_MAX];
					uint64_t handle_start;

					if (payload_len < sizeof(*ack_batch)) {
						g_v2.stats.rx_drop++;
						rte_free(owned_payload);
						rte_pktmbuf_free(m);
						continue;
					}
					ack_batch = (struct vrdma_v2_wr_ack_batch_msg *)(uintptr_t)payload;
					payload += sizeof(*ack_batch);
					payload_len -= sizeof(*ack_batch);
					ack_count = ack_batch->count;
					if (ack_count == 0 ||
					    ack_count > VRDMA_V2_WR_ACK_BATCH_MAX ||
					    payload_len < ack_count * sizeof(uint64_t)) {
						g_v2.stats.rx_drop++;
						rte_free(owned_payload);
						rte_pktmbuf_free(m);
						continue;
					}
					g_v2.stats.wr_ack_batch_rx++;
					g_v2.stats.wr_ack_batch_items_rx += ack_count;
					handle_start = vrdma_profile_tsc();
					memcpy(ack_req_ids, payload,
					       ack_count * sizeof(ack_req_ids[0]));
					for (ai = 0; ai < ack_count; ai++)
						v2_frag_wr_window_release_if_write(ack_req_ids[ai]);
					if (vrdma_data_handle_write_ack_batch(
						    ack_req_ids,
						    ack_count) != 0) {
						for (ai = 0; ai < ack_count; ai++) {
							(void)vrdma_data_handle_remote_resp(
								ack_req_ids[ai],
								0, NULL, 0);
						}
					}
					v2_profile_add_detail(VRDMA_V2_PROF_HANDLE_RESP,
							      handle_start, 0,
							      ack_count,
							      owned_payload ? 1 : 0);
				} else if (hdr->msg_type == VRDMA_V2_MSG_FRAG_ACK) {
					if (payload_len < sizeof(*ack)) {
						g_v2.stats.rx_drop++;
						rte_free(owned_payload);
						rte_pktmbuf_free(m);
						continue;
					}
					ack = (struct vrdma_v2_frag_ack *)(uintptr_t)payload;
					v2_handle_frag_ack(ack, src_backend);
				} else if (hdr->msg_type == VRDMA_V2_MSG_QP_REG) {
					uint64_t epoch = 0;

					if (payload_len < sizeof(*qp_msg)) {
						g_v2.stats.rx_drop++;
						rte_pktmbuf_free(m);
						continue;
					}
					if (backend_meta < 0)
						backend_meta = src_backend;
					if (flags & VRDMA_V2_REQID_F_PRESENT)
						epoch = req_id;
					qp_msg = (struct vrdma_fabric_qp_msg *)(uintptr_t)payload;
					v2_handle_qp_reg(qp_msg->qpn, qp_msg->gen, epoch, backend_meta);
			} else if (hdr->msg_type == VRDMA_V2_MSG_QP_UNREG) {
				uint64_t epoch = 0;

				if (payload_len < sizeof(*qp_msg)) {
					g_v2.stats.rx_drop++;
					rte_pktmbuf_free(m);
					continue;
				}
				if (backend_meta < 0)
					backend_meta = src_backend;
				if (flags & VRDMA_V2_REQID_F_PRESENT)
					epoch = req_id;
				qp_msg = (struct vrdma_fabric_qp_msg *)(uintptr_t)payload;
				v2_handle_qp_unreg(qp_msg->qpn, qp_msg->gen, epoch, backend_meta);
			} else if (hdr->msg_type == VRDMA_V2_MSG_GID_REG) {
				int add_ret;
				char gid_buf[40];

				if (payload_len < sizeof(*gid_msg)) {
					g_v2.stats.rx_drop++;
					rte_pktmbuf_free(m);
					continue;
				}
				if (backend_meta < 0)
					backend_meta = src_backend;
				gid_msg = (struct vrdma_fabric_gid_msg *)(uintptr_t)payload;
				vrdma_format_gid(gid_msg->gid, gid_buf, sizeof(gid_buf));
				add_ret = v2_gid_add(backend_meta, gid_msg->gid);
				RTE_LOG(INFO, VRDMA_FABRIC_V2,
					"rx gid reg: src_backend=%d backend_meta=%d gid=%s add_ret=%d remote_gid_count=%d\n",
					src_backend, backend_meta, gid_buf, add_ret,
					v2_backend_gid_count(backend_meta));
			} else if (hdr->msg_type == VRDMA_V2_MSG_GID_UNREG) {
				char gid_buf[40];

				if (payload_len < sizeof(*gid_msg)) {
					g_v2.stats.rx_drop++;
					rte_pktmbuf_free(m);
					continue;
				}
				if (backend_meta < 0)
					backend_meta = src_backend;
				gid_msg = (struct vrdma_fabric_gid_msg *)(uintptr_t)payload;
				vrdma_format_gid(gid_msg->gid, gid_buf, sizeof(gid_buf));
				v2_gid_del(backend_meta, gid_msg->gid);
				RTE_LOG(INFO, VRDMA_FABRIC_V2,
					"rx gid unreg: src_backend=%d backend_meta=%d gid=%s remote_gid_count=%d\n",
					src_backend, backend_meta, gid_buf,
					v2_backend_gid_count(backend_meta));
			} else if (hdr->msg_type == VRDMA_V2_MSG_MR_REG) {
				int idx;
				uint32_t pages_len;

				if (payload_len < sizeof(*mr_msg)) {
					g_v2.stats.rx_drop++;
					rte_pktmbuf_free(m);
					continue;
				}
				if (backend_meta < 0)
					backend_meta = src_backend;
				remote = v2_remote_get(backend_meta, true);
				if (!remote) {
					rte_pktmbuf_free(m);
					continue;
				}
				mr_msg = (struct vrdma_fabric_mr_msg *)(uintptr_t)payload;
				idx = v2_rkey_to_idx(mr_msg->rkey);
				if (idx >= 0) {
					struct vrdma_remote_mr *rmr;

					if (remote->mrs[idx]) {
						rte_free(remote->mrs[idx]->pages);
						rte_free(remote->mrs[idx]);
						remote->mrs[idx] = NULL;
					}
					rmr = rte_zmalloc("vrdma_v2_remote_mr", sizeof(*rmr), 0);
					if (rmr) {
						rmr->rkey = mr_msg->rkey;
						rmr->lkey = mr_msg->lkey;
						rmr->access_flags = mr_msg->access_flags;
						rmr->npages = mr_msg->npages;
						rmr->is_dma = mr_msg->is_dma;
						rmr->iova = mr_msg->iova;
						rmr->length = mr_msg->length;
						pages_len = payload_len - sizeof(*mr_msg);
						if (rmr->npages &&
						    pages_len >= rmr->npages * sizeof(uint64_t)) {
							rmr->pages = rte_malloc("vrdma_v2_pages",
									 rmr->npages * sizeof(uint64_t), 0);
							if (rmr->pages)
								memcpy(rmr->pages, payload + sizeof(*mr_msg),
								       rmr->npages * sizeof(uint64_t));
							else
								rmr->npages = 0;
						}
						remote->mrs[idx] = rmr;
					}
				}
			} else if (hdr->msg_type == VRDMA_V2_MSG_MR_UNREG) {
				int idx;

				if (payload_len < sizeof(*mr_msg)) {
					g_v2.stats.rx_drop++;
					rte_pktmbuf_free(m);
					continue;
				}
				if (backend_meta < 0)
					backend_meta = src_backend;
				remote = v2_remote_get(backend_meta, false);
				if (!remote) {
					rte_pktmbuf_free(m);
					continue;
				}
				mr_msg = (struct vrdma_fabric_mr_msg *)(uintptr_t)payload;
				idx = v2_rkey_to_idx(mr_msg->rkey);
				if (idx >= 0 && remote->mrs[idx]) {
					rte_free(remote->mrs[idx]->pages);
					rte_free(remote->mrs[idx]);
					remote->mrs[idx] = NULL;
				}
			}

				rte_free(owned_payload);
				rte_pktmbuf_free(m);
			}
		}
	}

	if (total)
		v2_profile_add(VRDMA_V2_PROF_POLL, prof_start, total);
	return total;
}

static int
v2_send_msg_with_optional_frag(uint8_t msg_type, int dst_backend,
			       uint64_t req_id,
			       const struct iovec *payload_iov,
			       int payload_iovcnt, uint32_t payload_len)
{
	struct vrdma_v2_frag_hdr frag;
	struct iovec frag_iov[VRDMA_FABRIC_IOV_MAX + 1];
	uint8_t meta_buf[sizeof(req_id) + sizeof(frag)];
	uint64_t prof_start;
	uint64_t step_start;
	uint32_t frag_payload_max;
	uint32_t frag_id;
	uint32_t offset;
	uint32_t frag_count = 0;
	uint32_t expected_frag_count;
	uint32_t pace_every;
	uint32_t pace_pause;
	bool wr_window_reserved = false;
	bool resp_window_reserved = false;
	int ret;

	prof_start = vrdma_profile_tsc();
	if (sizeof(struct vrdma_v2_hdr) +
	    (req_id ? sizeof(req_id) : 0) + payload_len <= g_v2.mtu) {
		ret = v2_send_packet(msg_type, dst_backend, &req_id,
				     req_id ? sizeof(req_id) : 0,
				     payload_iov, payload_iovcnt, payload_len,
				     req_id, 0);
		v2_profile_add_detail(VRDMA_V2_PROF_SEND_MSG, prof_start,
				      payload_len, msg_type, ret == 0 ? 1 : 0);
		return ret;
	}

	frag_payload_max = v2_frag_payload_max_for_msg(msg_type);
	if (frag_payload_max == 0)
		return -EMSGSIZE;
	expected_frag_count = v2_frag_count_for_payload(payload_len,
							frag_payload_max);
	if (msg_type == VRDMA_V2_MSG_WR && req_id && expected_frag_count) {
		ret = v2_frag_wr_window_reserve(req_id, expected_frag_count);
		if (ret != 0)
			return ret;
		wr_window_reserved = true;
	} else if (msg_type == VRDMA_V2_MSG_WR_RESP && req_id &&
		   expected_frag_count) {
		ret = v2_frag_resp_window_reserve(req_id, expected_frag_count);
		if (ret != 0)
			return ret;
		resp_window_reserved = true;
	}
	ret = v2_flush_small_tx_batch();
	if (ret != 0) {
		if (wr_window_reserved)
			v2_frag_wr_window_release(req_id);
		if (resp_window_reserved)
			v2_frag_resp_window_release(req_id);
		return ret;
	}

	pace_every = v2_frag_tx_pace_every();
	pace_pause = v2_frag_tx_pace_pause();
	frag_id = v2_next_frag_id();
	for (offset = 0; offset < payload_len; offset += frag_payload_max) {
		uint32_t chunk_len = payload_len - offset;
		uint32_t sliced_len = 0;
		uint16_t meta_len = 0;
		int frag_iovcnt;

		if (chunk_len > frag_payload_max)
			chunk_len = frag_payload_max;
		step_start = vrdma_profile_tsc();
		frag_iovcnt = v2_slice_iov(payload_iov, payload_iovcnt,
					   offset, chunk_len, frag_iov,
					   RTE_DIM(frag_iov), &sliced_len);
		v2_profile_add_detail(VRDMA_V2_PROF_SLICE_IOV, step_start,
				      chunk_len, offset,
				      frag_iovcnt > 0 ? frag_iovcnt : 0);
		if (frag_iovcnt < 0) {
			ret = frag_iovcnt;
			break;
		}
		if (sliced_len != chunk_len) {
			ret = -EINVAL;
			break;
		}
		if (req_id) {
			memcpy(meta_buf, &req_id, sizeof(req_id));
			meta_len += sizeof(req_id);
		}
		memset(&frag, 0, sizeof(frag));
		frag.frag_id = frag_id;
		frag.total_len = payload_len;
		frag.offset = offset;
		memcpy(meta_buf + meta_len, &frag, sizeof(frag));
		meta_len += sizeof(frag);
		ret = v2_send_packet(msg_type, dst_backend, meta_buf, meta_len,
				     frag_iov, frag_iovcnt, chunk_len, req_id,
				     VRDMA_V2_FRAG_F_PRESENT);
		if (ret != 0)
			break;
		frag_count++;
		if (pace_every && pace_pause && (frag_count % pace_every) == 0) {
			uint32_t n;

			for (n = 0; n < pace_pause; n++)
				rte_pause();
		}
	}

	if (ret == 0) {
		g_v2.stats.frag_tx += frag_count;
		RTE_LOG(INFO, VRDMA_FABRIC_V2,
			"tx fragmented msg: type=%u dst_backend=%d req_id=%llu frag_id=%u total_len=%u fragments=%u max_payload=%u pace_every=%u pace_pause=%u\n",
			msg_type, dst_backend, (unsigned long long)req_id,
			frag_id, payload_len, frag_count, frag_payload_max,
			pace_every, pace_pause);
	} else if (v2_log_first_then_pow2(&v2_frag_tx_fail_warn_count)) {
		RTE_LOG(WARNING, VRDMA_FABRIC_V2,
			"tx fragmented msg failed: count=%llu type=%u dst_backend=%d req_id=%llu frag_id=%u total_len=%u sent_fragments=%u next_offset=%u max_payload=%u ret=%d\n",
			(unsigned long long)v2_frag_tx_fail_warn_count,
			msg_type, dst_backend, (unsigned long long)req_id,
			frag_id, payload_len, frag_count, offset,
			frag_payload_max, ret);
	}
	if (ret != 0 && wr_window_reserved)
		v2_frag_wr_window_release(req_id);
	if (ret != 0 && resp_window_reserved)
		v2_frag_resp_window_release(req_id);
	v2_profile_add_detail(VRDMA_V2_PROF_SEND_MSG, prof_start,
			      payload_len, msg_type, frag_count);
	return ret;
}

static int
v2_send_wr(int dst_backend, const struct vrdma_fabric_wr_msg *wr,
	   const void *data, uint32_t data_len, uint64_t req_id)
{
	struct iovec payload_iov[2];
	struct iovec batch_iov;
	int payload_iovcnt = 1;
	int batch_iovcnt = 0;
	uint32_t payload_len = sizeof(*wr);
	int ret;

	RTE_SET_USED(dst_backend);
	if (!g_v2.peer.ready || !wr)
		return -EAGAIN;

	memset(payload_iov, 0, sizeof(payload_iov));
	memset(&batch_iov, 0, sizeof(batch_iov));
	payload_iov[0].iov_base = (void *)(uintptr_t)wr;
	payload_iov[0].iov_len = sizeof(*wr);
	if (data_len && data) {
		payload_iov[1].iov_base = (void *)(uintptr_t)data;
		payload_iov[1].iov_len = data_len;
		payload_iovcnt = 2;
		payload_len += data_len;
		batch_iov.iov_base = (void *)(uintptr_t)data;
		batch_iov.iov_len = data_len;
		batch_iovcnt = 1;
	}

	ret = data_len && !data ? -EOPNOTSUPP :
	      v2_wr_tx_batch_enqueue(dst_backend, wr, &batch_iov,
				     batch_iovcnt, data_len, req_id);
	if (ret != -EOPNOTSUPP)
		return ret;
	ret = v2_flush_wr_tx_batch_if_due(true);
	if (ret != 0)
		return ret;

	return v2_send_msg_with_optional_frag(VRDMA_V2_MSG_WR, dst_backend,
					      req_id ? req_id : 0,
					      payload_iov, payload_iovcnt,
					      payload_len);
}

static int
v2_send_wr_direct(int dst_backend, const struct vrdma_fabric_wr_msg *wr,
		  const struct iovec *payload_iov, int payload_iovcnt,
		  uint32_t data_len, uint64_t req_id)
{
	struct iovec all_iov[VRDMA_FABRIC_IOV_MAX + 1];
	int i;
	int ret;

	if (!g_v2.peer.ready || !wr)
		return -EAGAIN;
	if (payload_iovcnt < 0 || payload_iovcnt > VRDMA_FABRIC_IOV_MAX)
		return -EINVAL;

	ret = v2_wr_tx_batch_enqueue(dst_backend, wr, payload_iov,
				     payload_iovcnt, data_len, req_id);
	if (ret != -EOPNOTSUPP)
		return ret;
	ret = v2_flush_wr_tx_batch_if_due(true);
	if (ret != 0)
		return ret;

	memset(all_iov, 0, sizeof(all_iov));
	all_iov[0].iov_base = (void *)(uintptr_t)wr;
	all_iov[0].iov_len = sizeof(*wr);
	for (i = 0; i < payload_iovcnt; i++)
		all_iov[i + 1] = payload_iov[i];

	return v2_send_msg_with_optional_frag(VRDMA_V2_MSG_WR, dst_backend,
					      req_id ? req_id : 0,
					      all_iov, payload_iovcnt + 1,
					      sizeof(*wr) + data_len);
}

static int
v2_flush_tx(void)
{
	int ret;

	ret = v2_flush_wr_tx_batch_if_due(true);
	if (ret != 0)
		return ret;
	ret = v2_flush_wr_ack_batch_if_due(true);
	if (ret != 0)
		return ret;
	return v2_flush_small_tx_batch_if_due(false);
}

static int
v2_send_resp(int dst_backend, uint64_t req_id, uint32_t status,
	     const void *data, uint32_t data_len)
{
	struct vrdma_fabric_resp_msg resp;
	struct iovec payload_iov[2];
	int payload_iovcnt = 1;
	uint32_t payload_len = sizeof(resp);

	if (!g_v2.peer.ready)
		return -EAGAIN;

	memset(&resp, 0, sizeof(resp));
	resp.status = status;
	resp.data_len = data_len;
	memset(payload_iov, 0, sizeof(payload_iov));
	payload_iov[0].iov_base = &resp;
	payload_iov[0].iov_len = sizeof(resp);
	if (data && data_len) {
		payload_iov[1].iov_base = (void *)(uintptr_t)data;
		payload_iov[1].iov_len = data_len;
		payload_iovcnt = 2;
		payload_len += data_len;
	}

	return v2_send_msg_with_optional_frag(VRDMA_V2_MSG_WR_RESP,
					      dst_backend, req_id,
					      payload_iov, payload_iovcnt,
					      payload_len);
}

static int
v2_send_write_ack(int dst_backend, uint64_t req_id)
{
	int ret;

	ret = v2_queue_wr_ack(dst_backend, req_id);
	if (ret != -EOPNOTSUPP)
		return ret;
	return v2_send_resp(dst_backend, req_id, 0, NULL, 0);
}

static int
v2_send_resp_direct(int dst_backend, uint64_t req_id, uint32_t status,
		    const struct iovec *payload_iov, int payload_iovcnt,
		    uint32_t data_len)
{
	struct vrdma_fabric_resp_msg resp;
	struct iovec all_iov[VRDMA_FABRIC_IOV_MAX + 1];
	uint32_t payload_len = sizeof(resp);
	int i;

	if (!g_v2.peer.ready)
		return -EAGAIN;
	if (payload_iovcnt < 0 || payload_iovcnt > VRDMA_FABRIC_IOV_MAX)
		return -EINVAL;
	if ((data_len && !payload_iov) || (!data_len && payload_iovcnt != 0))
		return -EINVAL;

	memset(&resp, 0, sizeof(resp));
	resp.status = status;
	resp.data_len = data_len;
	memset(all_iov, 0, sizeof(all_iov));
	all_iov[0].iov_base = &resp;
	all_iov[0].iov_len = sizeof(resp);
	for (i = 0; i < payload_iovcnt; i++) {
		all_iov[i + 1] = payload_iov[i];
		payload_len += payload_iov[i].iov_len;
	}

	return v2_send_msg_with_optional_frag(VRDMA_V2_MSG_WR_RESP,
					      dst_backend, req_id, all_iov,
					      payload_iovcnt + 1,
					      payload_len);
}

static int
v2_request_sync(const char *reason, uint32_t qpn, uint32_t remote_qpn,
		const uint8_t *gid)
{
	char gid_buf[40];
	int ret;
	bool fallback_sent = false;

	vrdma_format_gid(gid, gid_buf, sizeof(gid_buf));
	RTE_LOG(WARNING, VRDMA_FABRIC_V2,
		"sync request: backend=%d reason=%s qpn=%u remote_qpn=%u gid=%s ready=%u peer_backend=%d\n",
		g_v2.backend_id, reason ? reason : "(unspecified)", qpn,
		remote_qpn, gid ? gid_buf : "(null)",
		g_v2.peer.ready ? 1 : 0, g_v2.peer.backend_id);

	ret = v2_send_hello(gid, gid ? 16 : 0);
	if (ret == 0 && !g_v2.peer.ready && g_v2.peer_mac_configured) {
		int br_ret;

		br_ret = v2_send_hello_with_dst(gid, gid ? 16 : 0,
						&v2_broadcast_mac);
		if (br_ret == 0)
			fallback_sent = true;
		else if (ret == 0)
			ret = br_ret;
	}
	if (fallback_sent) {
		RTE_LOG(INFO, VRDMA_FABRIC_V2,
			"sync request fallback: backend=%d reason=%s qpn=%u remote_qpn=%u mode=broadcast\n",
			g_v2.backend_id, reason ? reason : "(unspecified)",
			qpn, remote_qpn);
	}
	if (ret == 0 && g_v2.peer.ready)
		v2_replay_local_state();
	return ret;
}

static int
v2_lookup_remote_backend_hint(uint32_t qpn)
{
	if (qpn >= VRDMA_MAX_QP)
		return -1;
	return g_v2.remote_qpn_backend_hint[qpn];
}

static int
v2_get_backend_id(void)
{
	return g_v2.backend_id;
}

static int
v2_register_gid(int backend_id, const uint8_t *gid, int gid_len)
{
	int ret;
	char gid_buf[40];

	if (!gid || gid_len != 16)
		return -EINVAL;

	vrdma_format_gid(gid, gid_buf, sizeof(gid_buf));
	ret = v2_gid_add(backend_id, gid);
	if (ret != 0) {
		RTE_LOG(WARNING, VRDMA_FABRIC_V2,
			"register gid skipped: backend=%d gid=%s add_ret=%d peer_ready=%u\n",
			backend_id, gid_buf, ret, g_v2.peer.ready ? 1 : 0);
		return ret;
	}
	if (g_v2.peer.ready) {
		ret = v2_send_gid_msg(VRDMA_V2_MSG_GID_REG, backend_id, gid);
		RTE_LOG(INFO, VRDMA_FABRIC_V2,
			"register gid sent: backend=%d gid=%s send_ret=%d peer_backend=%d peer_ready=%u\n",
			backend_id, gid_buf, ret, g_v2.peer.backend_id,
			g_v2.peer.ready ? 1 : 0);
		return ret;
	}
	RTE_LOG(INFO, VRDMA_FABRIC_V2,
		"register gid local-only: backend=%d gid=%s peer_ready=%u\n",
		backend_id, gid_buf, g_v2.peer.ready ? 1 : 0);
	return 0;
}

static int
v2_register_paired_net_gid(const char *reason)
{
	uint8_t gid[16];
	char gid_buf[40];
	int ret;

	if (g_v2.backend_id < 0 || !g_v2.paired_net.paired_mac_valid)
		return 0;

	v2_link_local_gid_from_mac(&g_v2.paired_net.paired_mac, gid);
	vrdma_format_gid(gid, gid_buf, sizeof(gid_buf));
	ret = v2_register_gid(g_v2.backend_id, gid, sizeof(gid));
	RTE_LOG(INFO, VRDMA_FABRIC_V2,
		"paired net gid replay: reason=%s backend=%d gid=%s ret=%d peer_ready=%u\n",
		reason ? reason : "(unspecified)", g_v2.backend_id, gid_buf, ret,
		g_v2.peer.ready ? 1 : 0);
	return ret;
}

static int
v2_unregister_gid(int backend_id, const uint8_t *gid, int gid_len)
{
	if (!gid || gid_len != 16)
		return -1;
	v2_gid_del(backend_id, gid);
	if (g_v2.peer.ready)
		return v2_send_gid_msg(VRDMA_V2_MSG_GID_UNREG, backend_id, gid);
	return 0;
}

static struct vrdma_fabric_peer *
v2_lookup_qp(uint32_t qpn)
{
	if (qpn >= VRDMA_MAX_QP)
		return NULL;
	return g_v2.peer_table[qpn];
}

static const struct vrdma_fabric_peer *
v2_lookup_remote_qp(uint32_t qpn)
{
	if (qpn >= VRDMA_MAX_QP)
		return NULL;
	if (g_v2.peer_remote_table[qpn] && g_v2.peer_remote_table[qpn]->is_remote)
		return g_v2.peer_remote_table[qpn];
	if (g_v2.peer_table[qpn] && g_v2.peer_table[qpn]->is_remote)
		return g_v2.peer_table[qpn];
	return NULL;
}

static int
v2_route_gid(const uint8_t *gid, int gid_len)
{
	int i;

	if (!gid || gid_len != 16)
		return -1;
	if (v2_gid_is_zero(gid))
		return g_v2.backend_id;
	for (i = 0; i < (int)RTE_DIM(g_v2.gid_routes); i++) {
		if (!g_v2.gid_routes[i].valid)
			continue;
		if (memcmp(g_v2.gid_routes[i].gid, gid, 16) == 0)
			return g_v2.gid_routes[i].backend_id;
	}
	return -1;
}

static int
v2_backend_gid_count(int backend_id)
{
	int i;
	int count = 0;

	for (i = 0; i < (int)RTE_DIM(g_v2.gid_routes); i++) {
		if (!g_v2.gid_routes[i].valid)
			continue;
		if (g_v2.gid_routes[i].backend_id == backend_id)
			count++;
	}
	return count;
}

static enum vrdma_fabric_transport
v2_get_transport(void)
{
	return VRDMA_FABRIC_TRANSPORT_DPDK;
}

static uint32_t
v2_get_path_mtu(void)
{
	return v2_ib_mtu_from_bytes(v2_wr_max_data_len());
}

static bool
v2_remote_mem_fast_path_capable(void)
{
	return false;
}

static int
v2_register_mr(int backend_id, const struct vrdma_mr *mr)
{
	if (!mr || backend_id < 0)
		return -1;
	if (g_v2.peer.ready)
		return v2_send_mr_reg(backend_id, mr);
	return 0;
}

static int
v2_unregister_mr(int backend_id, uint32_t rkey)
{
	if (backend_id < 0)
		return -1;
	if (g_v2.peer.ready)
		return v2_send_mr_unreg(backend_id, rkey);
	return 0;
}

static const struct vrdma_remote_mr *
v2_get_remote_mr(int backend_id, uint32_t rkey)
{
	struct vrdma_v2_remote *remote;
	int idx;

	remote = v2_remote_get(backend_id, false);
	if (!remote)
		return NULL;
	idx = v2_rkey_to_idx(rkey);
	if (idx < 0)
		return NULL;
	return remote->mrs[idx];
}

const struct vrdma_fabric_ops *
vrdma_fabric_v2_dpdk_ops(void)
{
	static const struct vrdma_fabric_ops ops = {
		.init = v2_init,
		.fini = v2_fini,
		.publish_mem = v2_publish_mem,
		.register_backend = v2_register_backend,
		.register_qp = v2_register_qp,
		.unregister_qp = v2_unregister_qp,
		.poll = v2_poll,
		.send_wr = v2_send_wr,
		.send_wr_direct = v2_send_wr_direct,
		.can_send_wr = v2_can_send_wr,
		.flush_tx = v2_flush_tx,
		.send_resp = v2_send_resp,
		.send_write_ack = v2_send_write_ack,
		.send_resp_direct = v2_send_resp_direct,
		.request_sync = v2_request_sync,
		.lookup_qp = v2_lookup_qp,
		.lookup_remote_qp = v2_lookup_remote_qp,
		.lookup_remote_backend_hint = v2_lookup_remote_backend_hint,
		.get_backend_id = v2_get_backend_id,
		.register_gid = v2_register_gid,
		.unregister_gid = v2_unregister_gid,
		.route_gid = v2_route_gid,
		.backend_gid_count = v2_backend_gid_count,
		.get_transport = v2_get_transport,
		.get_path_mtu = v2_get_path_mtu,
		.remote_mem_fast_path_capable = v2_remote_mem_fast_path_capable,
		.register_mr = v2_register_mr,
		.unregister_mr = v2_unregister_mr,
		.get_remote_mem = NULL,
		.get_remote_mr = v2_get_remote_mr,
		.set_paired_net_mac = v2_set_paired_net_mac,
	};

	return &ops;
}
