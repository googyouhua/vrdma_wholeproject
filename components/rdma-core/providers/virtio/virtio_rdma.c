/*
 * Copyright (c) 2021 Bytedance Inc. All rights reserved.
 *
 * Authors: Junji Wei <weijunji@bytedance.com>
 *
 * This software is available to you under a choice of one of two
 * licenses.  You may choose to be licensed under the terms of the GNU
 * General Public License (GPL) Version 2, available from the file
 * COPYING in the main directory of this source tree, or the
 * OpenIB.org BSD license below:
 *
 *     Redistribution and use in source and binary forms, with or
 *     without modification, are permitted provided that the following
 *     conditions are met:
 *
 *	- Redistributions of source code must retain the above
 *	  copyright notice, this list of conditions and the following
 *	  disclaimer.
 *
 *	- Redistributions in binary form must reproduce the above
 *	  copyright notice, this list of conditions and the following
 *	  disclaimer in the documentation and/or other materials
 *	  provided with the distribution.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
 * BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 * ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include <config.h>

#include <endian.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <strings.h>
#include <pthread.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <errno.h>
#include <stddef.h>
#include <sched.h>
#include <stdint.h>
#include <time.h>

#include <linux/virtio_ring.h>

#include <infiniband/driver.h>
#include <infiniband/verbs.h>

#include "virtio_rdma.h"
#include "virtio_rdma_abi.h"
#include "virtio.h"

#ifndef CLOCK_MONOTONIC_RAW
#define CLOCK_MONOTONIC_RAW CLOCK_MONOTONIC
#endif

static void virtio_rdma_free_context(struct ibv_context *ibctx);

/* Maximum inline payload supported by the v15 userspace/post-send ABI. */
#define VRDMA_PROVIDER_MAX_INLINE 1024

static uint32_t virtio_rdma_cap_depth(uint32_t requested, uint32_t ring_depth)
{
	return requested < ring_depth ? requested : ring_depth;
}

static bool virtio_rdma_env_enabled(const char *name)
{
	const char *env = getenv(name);

	return env && !strcmp(env, "1");
}

static bool virtio_rdma_env_disabled(const char *name)
{
	const char *env = getenv(name);

	return env && (!strcmp(env, "0") || !strcmp(env, "false") ||
		       !strcmp(env, "off") || !strcmp(env, "no"));
}

enum virtio_rdma_provider_mode {
	VRDMA_PROVIDER_MODE_V15 = 0,
	VRDMA_PROVIDER_MODE_V2 = 1,
};

static const char *
virtio_rdma_provider_mode_name(enum virtio_rdma_provider_mode mode)
{
	return mode == VRDMA_PROVIDER_MODE_V2 ? "v2" : "v15";
}

static enum virtio_rdma_provider_mode virtio_rdma_provider_mode(void)
{
	static int cached = -1;
	const char *env;

	if (cached != -1)
		return cached == VRDMA_PROVIDER_MODE_V2 ?
			VRDMA_PROVIDER_MODE_V2 : VRDMA_PROVIDER_MODE_V15;

	env = getenv("VRDMA_PROVIDER_MODE");
	if (!env || env[0] == '\0')
		env = getenv("VRDMA_MODE");

	if (!env || env[0] == '\0' ||
	    strcasecmp(env, "v15") == 0 ||
	    strcasecmp(env, "v1.5") == 0 ||
	    strcasecmp(env, "v1") == 0 ||
	    strcasecmp(env, "stable") == 0) {
		cached = VRDMA_PROVIDER_MODE_V15;
		return VRDMA_PROVIDER_MODE_V15;
	}

	if (strcasecmp(env, "v2") == 0 ||
	    strcasecmp(env, "experimental") == 0) {
		cached = VRDMA_PROVIDER_MODE_V2;
		return VRDMA_PROVIDER_MODE_V2;
	}

	fprintf(stderr,
		"virtio_rdma: unknown VRDMA_PROVIDER_MODE=%s, falling back to v15\n",
		env);
	cached = VRDMA_PROVIDER_MODE_V15;
	return VRDMA_PROVIDER_MODE_V15;
}

static bool virtio_rdma_provider_mode_v2(void)
{
	return virtio_rdma_provider_mode() == VRDMA_PROVIDER_MODE_V2;
}

static int virtio_rdma_v2_cq_request_depth(int requested)
{
	static int cached;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (!virtio_rdma_provider_mode_v2())
		return requested;
	if (requested <= 0)
		return requested;

	if (cached)
		return requested > cached ? requested : cached;

	env = getenv("VRDMA_PROVIDER_V2_CQ_DEPTH");
	if (!env || env[0] == '\0') {
		cached = 512;
		return requested > cached ? requested : cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env || val == 0)
		val = 512;
	if (val > 1024)
		val = 1024;
	cached = (int)val;
	return requested > cached ? requested : cached;
}

static uint32_t virtio_rdma_v2_cq_shadow_depth(uint32_t requested)
{
	static uint32_t cached;
	static bool cached_valid;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (!virtio_rdma_provider_mode_v2())
		return 0;
	if (cached_valid)
		return requested > cached ? requested : cached;

	env = getenv("VRDMA_PROVIDER_V2_CQ_SHADOW");
	if (virtio_rdma_env_disabled("VRDMA_PROVIDER_V2_CQ_SHADOW")) {
		cached = 0;
		cached_valid = true;
		return 0;
	}
	if (!env || env[0] == '\0') {
		cached = 1024;
		cached_valid = true;
		return requested > cached ? requested : cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env)
		val = 1024;
	if (val > 8192)
		val = 8192;
	cached = (uint32_t)val;
	cached_valid = true;
	return requested > cached ? requested : cached;
}

static bool virtio_rdma_provider_debug(void)
{
	static int cached = -1;

	if (cached != -1)
		return cached;

	cached = virtio_rdma_env_enabled("VRDMA_PROVIDER_DEBUG") ? 1 : 0;
	return cached;
}

static bool virtio_rdma_provider_profile(void)
{
	static int cached = -1;

	if (cached != -1)
		return cached;

	cached = virtio_rdma_env_enabled("VRDMA_PROVIDER_PROFILE") ? 1 : 0;
	return cached;
}

static bool virtio_rdma_cq_empty_fast(void)
{
	static int cached = -1;

	if (cached != -1)
		return cached;

	cached = virtio_rdma_env_disabled("VRDMA_PROVIDER_CQ_EMPTY_FAST") ? 0 : 1;
	return cached;
}

static bool virtio_rdma_single_wr_fast(void)
{
	static int cached = -1;

	if (cached != -1)
		return cached;

	cached = virtio_rdma_provider_mode_v2() &&
		virtio_rdma_env_enabled("VRDMA_PROVIDER_SINGLE_WR_FAST") ? 1 : 0;
	return cached;
}

static uint64_t virtio_rdma_profile_period(void)
{
	static uint64_t cached;
	const char *env;
	char *end;

	if (cached)
		return cached;

	env = getenv("VRDMA_PROVIDER_PROFILE_PERIOD");
	if (env) {
		cached = strtoull(env, &end, 0);
		if (!cached || (end && *end))
			cached = 0;
	}
	if (!cached)
		cached = 1048576;

	return cached;
}

enum virtio_rdma_profile_id {
	VRDMA_PROFILE_POST_SEND,
	VRDMA_PROFILE_POST_SEND_PUBLISH,
	VRDMA_PROFILE_POST_SEND_KICK,
	VRDMA_PROFILE_POLL_CQ,
	VRDMA_PROFILE_POLL_CQ_EMPTY,
	VRDMA_PROFILE_CQ_PUBLISH,
	VRDMA_PROFILE_WAIT_FREE_WQE,
	VRDMA_PROFILE_SLOW_DOORBELL,
	VRDMA_PROFILE_CQ_SHADOW_DRAIN,
	VRDMA_PROFILE_MAX,
};

struct virtio_rdma_profile_counter {
	const char *name;
	uint64_t count;
	uint64_t total_ns;
	uint64_t total_items;
	uint64_t max_ns;
};

static struct virtio_rdma_profile_counter
virtio_rdma_profile_counters[VRDMA_PROFILE_MAX] = {
	[VRDMA_PROFILE_POST_SEND] = { .name = "post_send" },
	[VRDMA_PROFILE_POST_SEND_PUBLISH] = { .name = "post_send_publish" },
	[VRDMA_PROFILE_POST_SEND_KICK] = { .name = "post_send_kick" },
	[VRDMA_PROFILE_POLL_CQ] = { .name = "poll_cq" },
	[VRDMA_PROFILE_POLL_CQ_EMPTY] = { .name = "poll_cq_empty" },
	[VRDMA_PROFILE_CQ_PUBLISH] = { .name = "cq_publish" },
	[VRDMA_PROFILE_WAIT_FREE_WQE] = { .name = "wait_free_wqe" },
	[VRDMA_PROFILE_SLOW_DOORBELL] = { .name = "slow_doorbell" },
	[VRDMA_PROFILE_CQ_SHADOW_DRAIN] = { .name = "cq_shadow_drain" },
};

static uint64_t virtio_rdma_time_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static inline uint64_t virtio_rdma_profile_start(void)
{
	return virtio_rdma_provider_profile() ? virtio_rdma_time_ns() : 0;
}

static void virtio_rdma_profile_add(enum virtio_rdma_profile_id id,
				    uint64_t ns, uint64_t items)
{
	struct virtio_rdma_profile_counter *counter;
	uint64_t count;
	uint64_t total_ns;
	uint64_t total_items;
	uint64_t avg_ns;
	uint64_t avg_items_x100;

	if (!virtio_rdma_provider_profile())
		return;

	counter = &virtio_rdma_profile_counters[id];
	count = __sync_add_and_fetch(&counter->count, 1);
	total_ns = __sync_add_and_fetch(&counter->total_ns, ns);
	total_items = __sync_add_and_fetch(&counter->total_items, items);

	if (ns > counter->max_ns)
		counter->max_ns = ns;

	if (count % virtio_rdma_profile_period())
		return;

	avg_ns = total_ns / count;
	avg_items_x100 = total_items * 100 / count;
	fprintf(stderr,
		"VRDMA_PROVIDER: profile %-18s count=%llu avg_ns=%llu max_ns=%llu avg_items=%llu.%02llu total_items=%llu\n",
		counter->name,
		(unsigned long long)count,
		(unsigned long long)avg_ns,
		(unsigned long long)counter->max_ns,
		(unsigned long long)(avg_items_x100 / 100),
		(unsigned long long)(avg_items_x100 % 100),
		(unsigned long long)total_items);
}

static inline void virtio_rdma_profile_end(enum virtio_rdma_profile_id id,
					   uint64_t start_ns,
					   uint64_t items)
{
	if (start_ns)
		virtio_rdma_profile_add(id, virtio_rdma_time_ns() - start_ns,
					items);
}

enum virtio_rdma_slow_doorbell_mode {
	VRDMA_SLOW_DOORBELL_AUTO,
	VRDMA_SLOW_DOORBELL_ALWAYS,
	VRDMA_SLOW_DOORBELL_NEVER,
};

static enum virtio_rdma_slow_doorbell_mode
virtio_rdma_slow_doorbell_mode(void)
{
	static int cached = -1;
	const char *env;

	if (cached != -1)
		return cached;

	env = getenv("VRDMA_SLOW_DOORBELL_MODE");
	if (env && (!strcmp(env, "always") || !strcmp(env, "per_wr")))
		cached = VRDMA_SLOW_DOORBELL_ALWAYS;
	else if (env && (!strcmp(env, "never") || !strcmp(env, "off") ||
			 !strcmp(env, "skip")))
		cached = VRDMA_SLOW_DOORBELL_NEVER;
	else
		cached = VRDMA_SLOW_DOORBELL_AUTO;
	return cached;
}

static bool virtio_rdma_use_fast_doorbell(void)
{
	static int cached = -1;

	if (cached != -1)
		return cached;

	cached = virtio_rdma_env_disabled("VRDMA_USE_FAST_DOORBELL") ? 0 : 1;
	if (!cached && virtio_rdma_provider_debug())
		fprintf(stderr,
			"virtio_rdma: fast doorbell disabled, using slow write() doorbell path\n");
	else if (cached && virtio_rdma_provider_debug())
		fprintf(stderr,
			"virtio_rdma: fast doorbell enabled, set VRDMA_USE_FAST_DOORBELL=0 to disable\n");
	return cached;
}

static bool virtio_rdma_slow_doorbell_always(void)
{
	return virtio_rdma_slow_doorbell_mode() ==
	       VRDMA_SLOW_DOORBELL_ALWAYS;
}

static bool virtio_rdma_slow_doorbell_never(void)
{
	return virtio_rdma_slow_doorbell_mode() == VRDMA_SLOW_DOORBELL_NEVER;
}

static uint32_t virtio_rdma_cq_shadow_space(struct virtio_rdma_cq *cq)
{
	if (!cq || !cq->shadow_wc || !cq->shadow_size)
		return 0;

	return cq->shadow_size - cq->shadow_count;
}

static int virtio_rdma_poll_cq_locked(struct virtio_rdma_cq *cq,
				      int num_entries, struct ibv_wc *wc)
{
	struct virtio_rdma_buf_pool_entry *buf_entry;
	struct virtio_rdma_cqe *cqe;
	int i = 0;
	static unsigned int debug_cqes;
	bool debug_enabled = virtio_rdma_provider_debug();

	while (i < num_entries && cq->shadow_count) {
		wc[i] = cq->shadow_wc[cq->shadow_head];
		cq->shadow_head++;
		if (cq->shadow_head == cq->shadow_size)
			cq->shadow_head = 0;
		cq->shadow_count--;
		i++;
	}

	while (i < num_entries) {
		buf_entry = vring_get_one(&cq->vring);
		if (!buf_entry)
			break;

		cqe = buf_entry->buf;
		wc[i].wr_id = cqe->wr_id;
		wc[i].status = cqe->status;
		wc[i].opcode = cqe->opcode;
		wc[i].vendor_err = cqe->vendor_err;
		wc[i].byte_len = cqe->byte_len;
		wc[i].qp_num = cqe->qp_num;
		wc[i].imm_data = cqe->ex.imm_data;
		wc[i].src_qp = cqe->src_qp;
		wc[i].slid = cqe->slid;
		wc[i].wc_flags = cqe->wc_flags;
		wc[i].pkey_index = cqe->pkey_index;
		wc[i].sl = cqe->sl;
		wc[i].dlid_path_bits = cqe->dlid_path_bits;
		if (debug_enabled && debug_cqes < 16) {
			fprintf(stderr,
				"virtio_rdma: poll_cq wr_id=0x%llx status=%u opcode=%u byte_len=%u\n",
				(unsigned long long)wc[i].wr_id, wc[i].status,
				wc[i].opcode, wc[i].byte_len);
			debug_cqes++;
		}
		memset(cqe, 0, sizeof(*cqe));
		vring_add_one_defer(&cq->vring, buf_entry, buf_entry->len);
		i++;
	}

	return i;
}

static int virtio_rdma_shadow_drain_cq(struct virtio_rdma_cq *cq, int budget)
{
	struct virtio_rdma_buf_pool_entry *buf_entry;
	struct virtio_rdma_cqe *cqe;
	uint64_t prof_start;
	int drained = 0;

	if (!cq || !cq->shadow_wc || budget <= 0)
		return 0;

	prof_start = virtio_rdma_profile_start();
	pthread_spin_lock(&cq->lock);
	while (drained < budget && virtio_rdma_cq_shadow_space(cq) > 0) {
		buf_entry = vring_get_one(&cq->vring);
		if (!buf_entry)
			break;

		cqe = buf_entry->buf;
		cq->shadow_wc[cq->shadow_tail].wr_id = cqe->wr_id;
		cq->shadow_wc[cq->shadow_tail].status = cqe->status;
		cq->shadow_wc[cq->shadow_tail].opcode = cqe->opcode;
		cq->shadow_wc[cq->shadow_tail].vendor_err = cqe->vendor_err;
		cq->shadow_wc[cq->shadow_tail].byte_len = cqe->byte_len;
		cq->shadow_wc[cq->shadow_tail].qp_num = cqe->qp_num;
		cq->shadow_wc[cq->shadow_tail].imm_data = cqe->ex.imm_data;
		cq->shadow_wc[cq->shadow_tail].src_qp = cqe->src_qp;
		cq->shadow_wc[cq->shadow_tail].slid = cqe->slid;
		cq->shadow_wc[cq->shadow_tail].wc_flags = cqe->wc_flags;
		cq->shadow_wc[cq->shadow_tail].pkey_index = cqe->pkey_index;
		cq->shadow_wc[cq->shadow_tail].sl = cqe->sl;
		cq->shadow_wc[cq->shadow_tail].dlid_path_bits = cqe->dlid_path_bits;

		cq->shadow_tail++;
		if (cq->shadow_tail == cq->shadow_size)
			cq->shadow_tail = 0;
		cq->shadow_count++;
		memset(cqe, 0, sizeof(*cqe));
		vring_add_one_defer(&cq->vring, buf_entry, buf_entry->len);
		drained++;
	}
	if (drained > 0)
		vring_publish_avail(&cq->vring);
	pthread_spin_unlock(&cq->lock);

	virtio_rdma_profile_end(VRDMA_PROFILE_CQ_SHADOW_DRAIN, prof_start,
				 drained);
	return drained;
}

static const struct verbs_match_ent hca_table[] = {
	VERBS_DRIVER_ID(RDMA_DRIVER_VIRTIO),
	VERBS_NAME_MATCH("vrdma", NULL),
	{},
};

static int virtio_rdma_query_device(struct ibv_context *context,
			    const struct ibv_query_device_ex_input *input,
			    struct ibv_device_attr_ex *attr, size_t attr_size)
{
	struct ib_uverbs_ex_query_device_resp resp;
	size_t resp_size = sizeof(resp);
	uint64_t raw_fw_ver;
	unsigned int major, minor, sub_minor;
	int ret;

	ret = ibv_cmd_query_device_any(context, input, attr, attr_size, &resp,
				       &resp_size);
	if (ret)
		return ret;

	raw_fw_ver = resp.base.fw_ver;
	major = (raw_fw_ver >> 32) & 0xffff;
	minor = (raw_fw_ver >> 16) & 0xffff;
	sub_minor = raw_fw_ver & 0xffff;

	snprintf(attr->orig_attr.fw_ver, sizeof(attr->orig_attr.fw_ver),
		 "%d.%d.%d", major, minor, sub_minor);

	return 0;
}

static int virtio_rdma_query_port(struct ibv_context *context, uint8_t port,
			  struct ibv_port_attr *attr)
{
	struct ibv_query_port cmd;

	return ibv_cmd_query_port(context, port, attr, &cmd, sizeof(cmd));
}

static struct ibv_pd *virtio_rdma_alloc_pd(struct ibv_context *context)
{
	struct ibv_alloc_pd cmd;
	struct uvirtio_rdma_alloc_pd_resp resp;
	struct virtio_rdma_pd *pd;

	pd = malloc(sizeof(*pd));
	if (!pd)
		return NULL;

	if (ibv_cmd_alloc_pd(context, &pd->ibv_pd, &cmd, sizeof(cmd),
					&resp.ibv_resp, sizeof(resp))) {
		free(pd);
		return NULL;
	}

	pd->pdn = resp.pdn;
	if (virtio_rdma_provider_debug())
		fprintf(stderr, "virtio_rdma: alloc_pd pdn=%u\n", pd->pdn);
	return &pd->ibv_pd;
}

static int virtio_rdma_dealloc_pd(struct ibv_pd *pd)
{
	int ret;

	ret = ibv_cmd_dealloc_pd(pd);
	if (!ret)
		free(pd);

	return ret;
}

static struct ibv_mr *virtio_rdma_reg_mr(struct ibv_pd *pd, void *addr,
                                         size_t length, uint64_t hca_va,
										 int access)
{
	struct verbs_mr *vmr;
	struct ibv_reg_mr cmd;
	struct ib_uverbs_reg_mr_resp resp;
	int ret;

	vmr = malloc(sizeof(*vmr));
	if (!vmr)
		return NULL;

	ret = ibv_cmd_reg_mr(pd, addr, length, hca_va, access, vmr, &cmd,
			     sizeof(cmd), &resp, sizeof(resp));
	if (ret) {
		free(vmr);
		return NULL;
	}

	return &vmr->ibv_mr;
}

static int virtio_rdma_dereg_mr(struct verbs_mr *vmr)
{
	int ret;

	ret = ibv_cmd_dereg_mr(vmr);
	if (ret)
		return ret;

	free(vmr);
	return 0;
}

static struct ibv_cq* virtio_rdma_create_cq (struct ibv_context *ctx,
											 int num_cqe,
					    			  		 struct ibv_comp_channel *channel,
					     			  		 int comp_vector)
{
	struct virtio_rdma_cq *cq;
	struct uvirtio_rdma_create_cq_resp resp;
	struct virtio_rdma_buf_pool_entry *buf_entry;
	uint32_t actual_cqes;
	uint32_t ring_cqes;
	uint16_t avail_idx;
	uint16_t used_idx;
	int cmd_cqe;
	int rc, i;

	cq = calloc(1, sizeof(*cq));
	if (!cq)
		return NULL;

	cmd_cqe = virtio_rdma_v2_cq_request_depth(num_cqe);
	{
		struct ibv_create_cq cmd = {};
		rc = ibv_cmd_create_cq(ctx, cmd_cqe, channel, comp_vector, &cq->ibv_cq.cq,
				       &cmd, sizeof(cmd), &resp.ibv_resp, sizeof(resp));
	}
	if (rc) {
		printf("cq creation failed: %d\n", rc);
		free(cq);
		return NULL;
	}

	pthread_spin_init(&cq->lock, PTHREAD_PROCESS_PRIVATE);
	ring_cqes = resp.num_cvqe;
	actual_cqes = virtio_rdma_cap_depth(resp.num_cqe, ring_cqes);
	cq->num_cqe = actual_cqes;
	cq->shadow_size = virtio_rdma_v2_cq_shadow_depth(actual_cqes);
	if (cq->shadow_size) {
		cq->shadow_wc = calloc(cq->shadow_size, sizeof(*cq->shadow_wc));
		if (!cq->shadow_wc)
			goto fail;
	}
	if (resp.num_cqe > (int)ring_cqes) {
		printf("CQ requested %d CQEs but vring exposes only %u descriptors\n",
		       resp.num_cqe, ring_cqes);
	}

	cq->vring.buf = mmap(NULL, resp.cq_size, PROT_READ | PROT_WRITE,
			 MAP_SHARED, ctx->cmd_fd, resp.offset);
	if (cq->vring.buf == MAP_FAILED) {
		printf("CQ mapping failed: %d", errno);
		goto fail;
	}

	cq->vring.buf_size = resp.cq_size;
	cq->vring.kbuf = cq->vring.buf + resp.vq_size;
	cq->vring.kbuf_addr = resp.cq_phys_addr;
	cq->vring.kbuf_len = resp.cq_size - resp.vq_size;

	vring_init_by_off(&cq->vring.ring, ring_cqes, cq->vring.buf, resp.used_off);
	/*
	 * A newly-created CQ must not inherit stale avail entries from a prior
	 * CQ lifetime.  With small CQ moderation values such as -Q 1, preserving
	 * an old outstanding window can leave more in-flight descriptors than the
	 * new managed pool and the first WR may complete with no CQE buffer.
	 */
	if (vring_init_pool(&cq->vring, actual_cqes,
			    sizeof(struct virtio_rdma_cqe), true, false)) {
		munmap(cq->vring.buf, cq->vring.buf_size);
		goto fail;
	}
	avail_idx = virtio16_to_cpu(cq->vring.ring.avail->idx);
	used_idx = virtio16_to_cpu(cq->vring.ring.used->idx);
	cq->vring.last_used_idx = used_idx;

	for (i = 0; i < (int)actual_cqes; i++) {
		buf_entry = vring_flist_pop(&cq->vring);
		if (!buf_entry) {
			if (virtio_rdma_provider_debug())
				fprintf(stderr,
					"virtio_rdma: CQ reuse started with only %d/%u free buffers; waiting for old descriptors to retire\n",
					i, actual_cqes);
			break;
		}
		vring_add_one_defer(&cq->vring, buf_entry,
				    sizeof(struct virtio_rdma_cqe));
	}
	if (i > 0)
		vring_publish_avail(&cq->vring);

	if (virtio_rdma_provider_debug())
		fprintf(stderr,
			"virtio_rdma: debug cq kbuf=%p app_requested=%d requested=%d actual=%u shadow=%u vring=%u avail_idx=%u used_idx=%u next_avail=%u\n",
			cq->vring.kbuf, num_cqe, resp.num_cqe, actual_cqes,
			cq->shadow_size, ring_cqes, avail_idx, used_idx,
			cq->vring.next_avail);

	return &cq->ibv_cq.cq;

fail:
	ibv_cmd_destroy_cq(&cq->ibv_cq.cq);
	free(cq->shadow_wc);
	free(cq);

	return NULL;
}

static int virtio_rdma_poll_cq (struct ibv_cq *ibcq, int num_entries,
								struct ibv_wc *wc)
{
	struct virtio_rdma_cq *cq = to_vcq(ibcq);
	uint64_t prof_start = virtio_rdma_profile_start();
	int i = 0;

	if (virtio_rdma_cq_empty_fast()) {
		__u16 used_idx = vring_load_used_idx(&cq->vring);
		__u16 last_used_idx =
			__atomic_load_n(&cq->vring.last_used_idx, __ATOMIC_RELAXED);

		if (!cq->shadow_count && last_used_idx == used_idx) {
			virtio_rdma_profile_end(VRDMA_PROFILE_POLL_CQ_EMPTY,
						prof_start, 0);
			return 0;
		}
	}

	pthread_spin_lock(&cq->lock);
	i = virtio_rdma_poll_cq_locked(cq, num_entries, wc);
	if (i > 0) {
		uint64_t publish_start = virtio_rdma_profile_start();

		vring_publish_avail(&cq->vring);
		virtio_rdma_profile_end(VRDMA_PROFILE_CQ_PUBLISH,
					 publish_start, i);
	}
	pthread_spin_unlock(&cq->lock);
	virtio_rdma_profile_end(i ? VRDMA_PROFILE_POLL_CQ :
				 VRDMA_PROFILE_POLL_CQ_EMPTY,
				 prof_start, i);
	return i;
}

static int virtio_rdma_destroy_cq (struct ibv_cq *ibcq)
{
	struct virtio_rdma_cq *cq = to_vcq(ibcq);
	int rc;

	rc = ibv_cmd_destroy_cq(ibcq);
	if (rc)
		return rc;

	if (cq->vring.buf)
		munmap(cq->vring.buf, cq->vring.buf_size);
	free(cq->shadow_wc);
	free(cq->vring.pool_table);
	free(cq);
	return 0;
}

static struct ibv_qp* virtio_rdma_create_qp (struct ibv_pd *pd,
									  		 struct ibv_qp_init_attr *attr)
{
	struct virtio_rdma_qp *qp;
	struct uvirtio_rdma_create_qp_resp resp;
	struct ibv_create_qp qp_cmd = {};
	int rc;
	__u32 notifier_size;
	__u32 sq_notifier_offset;
	__u32 rq_notifier_offset;
	uint32_t actual_sqes;
	uint32_t actual_rqes;
	uint32_t ring_sqes;
	uint32_t ring_rqes;
	uint16_t sq_avail_idx;
	uint16_t sq_used_idx;
	uint16_t rq_avail_idx = 0;
	uint16_t rq_used_idx = 0;

	qp = calloc(1, sizeof(*qp));
	if (!qp)
		return NULL;
	if (virtio_rdma_provider_debug())
		fprintf(stderr, "virtio_rdma: qp size %d %d\n",
			attr->cap.max_send_wr, attr->cap.max_recv_wr);
	if (attr->srq && virtio_rdma_provider_debug())
		fprintf(stderr,
			"virtio_rdma: create_qp binds shared SRQ (srq=%p); backend carries the srq handle, private RQ mapping kept for compatibility\n",
			(void *)attr->srq);
	rc = ibv_cmd_create_qp(pd, &qp->ibv_qp.qp, attr,
			       &qp_cmd, sizeof(qp_cmd),
			       &resp.ibv_resp, sizeof(resp));
	if (rc) {
		printf("qp creation failed: %d\n", rc);
		free(qp);
		return NULL;
	}

	notifier_size = resp.notifier_size;
	sq_notifier_offset = resp.sq_notifier_offset;
	rq_notifier_offset = resp.rq_notifier_offset;
	if (notifier_size &&
	    (sq_notifier_offset + sizeof(uint16_t) > notifier_size ||
	     rq_notifier_offset + sizeof(uint16_t) > notifier_size)) {
		errno = EINVAL;
		ibv_cmd_destroy_qp(&qp->ibv_qp.qp);
		free(qp);
		return NULL;
	}

	pthread_spin_init(&qp->slock, PTHREAD_PROCESS_PRIVATE);
	pthread_spin_init(&qp->rlock, PTHREAD_PROCESS_PRIVATE);
	ring_sqes = resp.num_svqe;
	ring_rqes = resp.num_rvqe;
	actual_sqes = virtio_rdma_cap_depth(resp.num_sqe, ring_sqes);
	actual_rqes = virtio_rdma_cap_depth(resp.num_rqe, ring_rqes);
	qp->num_sqe = actual_sqes;
	qp->num_rqe = actual_rqes;
	if (resp.num_sqe > (int)ring_sqes || resp.num_rqe > (int)ring_rqes) {
		printf("QP requested SQ/RQ %d/%d WQEs but vring exposes only %u/%u descriptors\n",
		       resp.num_sqe, resp.num_rqe, ring_sqes, ring_rqes);
	}
	qp->num_sq_sge = attr->cap.max_send_sge;
	qp->num_rq_sge = attr->cap.max_recv_sge;
	qp->max_inline_data = attr->cap.max_inline_data;
	qp->qpn = resp.qpn;
	qp->send_cq = attr->send_cq ? to_vcq(attr->send_cq) : NULL;
	qp->recv_cq = attr->recv_cq ? to_vcq(attr->recv_cq) : NULL;

	qp->sq.buf = mmap(NULL, resp.sq_size, PROT_READ | PROT_WRITE,
			 MAP_SHARED, pd->context->cmd_fd, resp.sq_offset);
	if (qp->sq.buf == MAP_FAILED) {
		printf("QP mapping failed: %d\n", errno);
		goto fail;
	}

	if (notifier_size && virtio_rdma_use_fast_doorbell())
		qp->sq.doorbell = qp->sq.buf + resp.sq_size -
				   notifier_size + sq_notifier_offset;
	else
		qp->sq.doorbell = NULL;
	qp->sq.index = resp.sq_idx;
	qp->sq.buf_size = resp.sq_size;
	qp->sq.kbuf = qp->sq.buf + resp.svq_size;
	qp->sq.kbuf_addr = resp.sq_phys_addr;
	qp->sq.kbuf_len = resp.sq_size - notifier_size - resp.svq_size;
	vring_init_by_off(&qp->sq.ring, ring_sqes, qp->sq.buf, resp.svq_used_off);
	if (vring_init_pool(&qp->sq, actual_sqes,
		sizeof(struct virtio_rdma_cmd_post_send) +
		(qp->num_sq_sge * sizeof(struct virtio_rdma_sge) >
		 qp->max_inline_data ?
		 qp->num_sq_sge * sizeof(struct virtio_rdma_sge) :
		 qp->max_inline_data), false, false))
		goto fail_sq;
	sq_avail_idx = virtio16_to_cpu(qp->sq.ring.avail->idx);
	sq_used_idx = virtio16_to_cpu(qp->sq.ring.used->idx);
	qp->sq.last_used_idx = sq_used_idx;

	qp->rq.buf = NULL;
	qp->rq.buf_size = 0;
	qp->rq.doorbell = NULL;
	qp->rq.index = 0;
	qp->rq.kbuf = NULL;
	qp->rq.kbuf_addr = 0;
	qp->rq.kbuf_len = 0;
	if (attr->srq) {
		/* SRQ-bound QP: backend serves recvs from the shared
		 * queue; the kernel reports rq_size 0. Skip the private
		 * RQ mapping entirely (mmap of length 0 would EINVAL). */
		qp->rq.last_used_idx = 0;
		if (virtio_rdma_provider_debug())
			fprintf(stderr,
				"virtio_rdma: qp qpn=%u uses SRQ, private RQ mapping skipped\n",
				qp->qpn);
	} else {
	qp->rq.buf = mmap(NULL, resp.rq_size, PROT_READ | PROT_WRITE,
			 MAP_SHARED, pd->context->cmd_fd, resp.rq_offset);
	if (qp->rq.buf == MAP_FAILED) {
		printf("QP mapping failed: %d\n", errno);
		goto fail_sq;
	}

	if (notifier_size && virtio_rdma_use_fast_doorbell())
		qp->rq.doorbell = qp->rq.buf + resp.rq_size -
				   notifier_size + rq_notifier_offset;
	else
		qp->rq.doorbell = NULL;
	qp->rq.index = resp.rq_idx;
	qp->rq.buf_size = resp.rq_size;
	qp->rq.kbuf = qp->rq.buf + resp.rvq_size;
	qp->rq.kbuf_addr = resp.rq_phys_addr;
	qp->rq.kbuf_len = resp.rq_size - notifier_size - resp.rvq_size;
	vring_init_by_off(&qp->rq.ring, ring_rqes, qp->rq.buf, resp.rvq_used_off);
	if (vring_init_pool(&qp->rq, actual_rqes,
		sizeof(struct virtio_rdma_cmd_post_recv) + qp->num_rq_sge *
		sizeof(struct virtio_rdma_sge), false, false))
		goto fail_rq;
	rq_avail_idx = virtio16_to_cpu(qp->rq.ring.avail->idx);
	rq_used_idx = virtio16_to_cpu(qp->rq.ring.used->idx);
	qp->rq.last_used_idx = rq_used_idx;
	}

	// DEBUG
	//vring_notify(&qp->sq);
	//vring_notify(&qp->rq);
	if (virtio_rdma_provider_debug()) {
		fprintf(stderr,
			"virtio_rdma: debug sq kbuf=%p idx=%u qpn=%u requested=%d actual=%u vring=%u avail_idx=%u used_idx=%u next_avail=%u doorbell=%p notifier=%u notifier_off=%u\n",
			qp->sq.kbuf, qp->sq.index, qp->qpn,
			resp.num_sqe, actual_sqes, ring_sqes,
			sq_avail_idx, sq_used_idx, qp->sq.next_avail,
			qp->sq.doorbell, notifier_size, sq_notifier_offset);
		fprintf(stderr,
			"virtio_rdma: debug rq kbuf=%p idx=%u requested=%d actual=%u vring=%u avail_idx=%u used_idx=%u next_avail=%u doorbell=%p notifier=%u notifier_off=%u\n",
			qp->rq.kbuf, qp->rq.index,
			resp.num_rqe, actual_rqes, ring_rqes,
			rq_avail_idx, rq_used_idx, qp->rq.next_avail,
			qp->rq.doorbell, notifier_size, rq_notifier_offset);
	}

	return &qp->ibv_qp.qp;

fail_rq:
	if (qp->rq.buf && qp->rq.buf_size)
		munmap(qp->rq.buf, qp->rq.buf_size);
fail_sq:
	munmap(qp->sq.buf, qp->sq.buf_size);
fail:
	ibv_cmd_destroy_qp(&qp->ibv_qp.qp);
	free(qp);

	return NULL;
}

static int virtio_rdma_query_qp (struct ibv_qp *ibqp, struct ibv_qp_attr *attr,
			              		 int attr_mask,
								 struct ibv_qp_init_attr *init_attr)
{
	struct ibv_query_qp cmd = {};
	int ret;

	if (virtio_rdma_provider_debug())
		fprintf(stderr,
			"virtio_rdma: query_qp qpn=%u attr_mask=0x%x\n",
			ibqp->qp_num, attr_mask);

	ret = ibv_cmd_query_qp(ibqp, attr, attr_mask, init_attr,
			       &cmd, sizeof(cmd));
	if (virtio_rdma_provider_debug())
		fprintf(stderr,
			"virtio_rdma: query_qp done qpn=%u ret=%d max_send_wr=%u max_recv_wr=%u\n",
			ibqp->qp_num, ret,
			init_attr ? init_attr->cap.max_send_wr : 0,
			init_attr ? init_attr->cap.max_recv_wr : 0);
	return ret;
}

static int virtio_rdma_modify_qp (struct ibv_qp *ibqp, struct ibv_qp_attr *attr,
			               		  int attr_mask)
{
	struct ibv_modify_qp cmd = {};
	int ret;

	if (virtio_rdma_provider_debug())
		fprintf(stderr,
			"virtio_rdma: modify_qp qpn=%u attr_mask=0x%x state=%d dest_qpn=%u rq_psn=%u sq_psn=%u\n",
			ibqp->qp_num, attr_mask, attr->qp_state, attr->dest_qp_num,
			attr->rq_psn, attr->sq_psn);

	ret = ibv_cmd_modify_qp(ibqp, attr, attr_mask, &cmd, sizeof(cmd));
	if (virtio_rdma_provider_debug())
		fprintf(stderr,
			"virtio_rdma: modify_qp done qpn=%u ret=%d new_state=%d\n",
			ibqp->qp_num, ret, attr->qp_state);
	return ret;
}

static int virtio_rdma_destroy_qp (struct ibv_qp *ibqp)
{
	struct virtio_rdma_qp *qp = to_vqp(ibqp);
	int rc;

	rc = ibv_cmd_destroy_qp(ibqp);
	if (rc)
		return rc;

	if (qp->sq.buf)
		munmap(qp->sq.buf, qp->sq.buf_size);
	if (qp->rq.buf)
		munmap(qp->rq.buf, qp->rq.buf_size);
	free(qp->sq.pool_table);
	free(qp->rq.pool_table);
	free(qp);
	return 0;
}

/* send a null WQE as a doorbell */
static int slow_doorbell(struct ibv_qp *ibqp, bool send)
{
	struct ibv_post_send cmd;
	struct ib_uverbs_post_send_resp resp;
	uint64_t prof_start = virtio_rdma_profile_start();
	static unsigned int send_db_cnt;
	static unsigned int recv_db_cnt;
	unsigned int *cnt = send ? &send_db_cnt : &recv_db_cnt;
	int ret = 0;

	(*cnt)++;
	if (virtio_rdma_provider_debug() &&
	    (*cnt <= 8 || (*cnt % 1024) == 0)) {
		fprintf(stderr,
			"virtio_rdma: slow_doorbell qpn=%u send=%d count=%u\n",
			ibqp->qp_num, send ? 1 : 0, *cnt);
	}

	cmd.hdr.command	= send ? IB_USER_VERBS_CMD_POST_SEND :
			  IB_USER_VERBS_CMD_POST_RECV;
	cmd.hdr.in_words = sizeof(cmd) / 4;
	cmd.hdr.out_words = sizeof(resp) / 4;
	cmd.response	= (uintptr_t)&resp;
	cmd.qp_handle	= ibqp->handle;
	cmd.wr_count	= 0;
	cmd.sge_count	= 0;
	cmd.wqe_size	= sizeof(struct ibv_send_wr);

	if (write(ibqp->context->cmd_fd, &cmd, sizeof(cmd)) != sizeof(cmd))
		ret = errno;

	virtio_rdma_profile_end(VRDMA_PROFILE_SLOW_DOORBELL, prof_start, 1);
	return ret;
}

static unsigned int virtio_rdma_vring_free_count(struct virtio_rdma_vring *vring)
{
	struct virtio_rdma_buf_pool_entry *entry;
	unsigned int free_count = 0;

	for (entry = vring->free_head.next; entry; entry = entry->next)
		free_count++;

	return free_count;
}

static uint16_t virtio_rdma_vring_outstanding(struct virtio_rdma_vring *vring)
{
	return (uint16_t)(vring->next_avail -
			 virtio16_to_cpu(vring->ring.used->idx));
}

static void virtio_rdma_reclaim_vring(struct virtio_rdma_vring *vring)
{
	struct virtio_rdma_buf_pool_entry *buf_entry;

	while ((buf_entry = vring_get_one(vring)) != NULL)
		vring_flist_push(vring, buf_entry);
}

#define VRDMA_POST_WAIT_RECLAIM_LOOPS 1000000U
#define VRDMA_CQ_SHADOW_DRAIN_BUDGET 64
#define VRDMA_CQ_PREPOST_DRAIN_BUDGET 8

static struct virtio_rdma_buf_pool_entry *
virtio_rdma_wait_for_free_wqe(struct ibv_qp *ibqp,
			      struct virtio_rdma_vring *vring, bool send)
{
	struct virtio_rdma_buf_pool_entry *buf_entry;
	uint64_t prof_start = virtio_rdma_profile_start();
	unsigned int i;

	for (i = 0; i < VRDMA_POST_WAIT_RECLAIM_LOOPS; i++) {
		virtio_rdma_reclaim_vring(vring);
		buf_entry = vring_flist_pop(vring);
		if (buf_entry) {
			virtio_rdma_profile_end(VRDMA_PROFILE_WAIT_FREE_WQE,
						 prof_start, i + 1);
			return buf_entry;
		}

		if (!vring->doorbell && i == 0 &&
		    !virtio_rdma_slow_doorbell_never())
			slow_doorbell(ibqp, send);
		if ((i & 0x3f) == 0)
			sched_yield();
	}

	virtio_rdma_profile_end(VRDMA_PROFILE_WAIT_FREE_WQE, prof_start,
				 VRDMA_POST_WAIT_RECLAIM_LOOPS);
	return NULL;
}

static struct virtio_rdma_buf_pool_entry *
virtio_rdma_wait_for_free_wqe_with_cq_drain(struct ibv_qp *ibqp,
					    struct virtio_rdma_qp *qp,
					    struct virtio_rdma_vring *vring,
					    bool send)
{
	struct virtio_rdma_buf_pool_entry *buf_entry;
	struct virtio_rdma_cq *cq;
	pthread_spinlock_t *lock;
	unsigned int i;

	if (!virtio_rdma_provider_mode_v2())
		return virtio_rdma_wait_for_free_wqe(ibqp, vring, send);

	cq = send ? qp->send_cq : qp->recv_cq;
	lock = send ? &qp->slock : &qp->rlock;

	for (i = 0; i < 4; i++) {
		pthread_spin_unlock(lock);
		virtio_rdma_shadow_drain_cq(cq, VRDMA_CQ_SHADOW_DRAIN_BUDGET);
		if ((i & 1U) == 0)
			sched_yield();
		pthread_spin_lock(lock);

		virtio_rdma_reclaim_vring(vring);
		buf_entry = vring_flist_pop(vring);
		if (buf_entry)
			return buf_entry;
	}

	return virtio_rdma_wait_for_free_wqe(ibqp, vring, send);
}

static void
virtio_rdma_prepost_cq_drain(struct virtio_rdma_qp *qp,
			     const struct ibv_send_wr *wr)
{
	if (!virtio_rdma_provider_mode_v2() || !qp || !wr ||
	    wr->opcode != IBV_WR_RDMA_READ)
		return;

	virtio_rdma_shadow_drain_cq(qp->send_cq,
				    VRDMA_CQ_PREPOST_DRAIN_BUDGET);
}

static int virtio_rdma_kick_vring(struct ibv_qp *ibqp,
				  struct virtio_rdma_vring *vring,
				  bool send, uint16_t old_outstanding)
{
	if (vring->doorbell) {
		if (old_outstanding == 0)
			vring_notify(vring);
		return 0;
	}

	if (virtio_rdma_slow_doorbell_never())
		return 0;

	if (virtio_rdma_slow_doorbell_always() || old_outstanding == 0)
		return slow_doorbell(ibqp, send);

	return 0;
}

static void virtio_rdma_log_no_wqe(const char *kind, struct ibv_qp *ibqp,
				   struct virtio_rdma_vring *vring)
{
	uint16_t avail_idx = virtio16_to_cpu(vring->ring.avail->idx);
	uint16_t used_idx = virtio16_to_cpu(vring->ring.used->idx);
	uint16_t outstanding = avail_idx - used_idx;

	fprintf(stderr,
		"virtio_rdma: %s qpn=%u no free descriptor: free=%u pool=%u depth=%u avail_idx=%u used_idx=%u next_avail=%u last_used=%u outstanding=%u\n",
		kind, ibqp->qp_num, virtio_rdma_vring_free_count(vring),
		vring->pool_size, vring->ring.num, avail_idx, used_idx,
		vring->next_avail, vring->last_used_idx, outstanding);
}

static inline bool
virtio_rdma_inline_opcode_supported(uint32_t opcode)
{
	switch (opcode) {
	case IBV_WR_SEND:
	case IBV_WR_SEND_WITH_IMM:
	case IBV_WR_SEND_WITH_INV:
	case IBV_WR_RDMA_WRITE:
	case IBV_WR_RDMA_WRITE_WITH_IMM:
		return true;
	default:
		return false;
	}
}

static int
virtio_rdma_inline_payload_len(struct virtio_rdma_qp *qp,
			       const struct ibv_send_wr *wr, uint32_t *total)
{
	uint32_t sum = 0;
	int i;

	if (!virtio_rdma_inline_opcode_supported(wr->opcode))
		return EINVAL;
	if (wr->num_sge < 0 || (uint32_t)wr->num_sge > qp->num_sq_sge ||
	    (wr->num_sge > 0 && !wr->sg_list))
		return EINVAL;
	for (i = 0; i < wr->num_sge; i++) {
		uint32_t len = wr->sg_list[i].length;

		if (len > UINT32_MAX - sum)
			return EINVAL;
		sum += len;
	}
	if (sum > qp->max_inline_data || sum > VRDMA_PROVIDER_MAX_INLINE)
		return EINVAL;
	*total = sum;
	return 0;
}

static inline bool
virtio_rdma_is_fast_rc_write(struct ibv_qp *ibqp, struct virtio_rdma_qp *qp,
			     const struct ibv_send_wr *wr)
{
	return ibqp->qp_type == IBV_QPT_RC &&
	       wr->opcode == IBV_WR_RDMA_WRITE &&
	       wr->num_sge == 1 &&
	       qp->num_sq_sge >= 1 &&
	       wr->sg_list &&
	       !(wr->send_flags & IBV_SEND_INLINE);
}

static inline bool
virtio_rdma_is_single_wr_fast_rc_rdma(struct ibv_qp *ibqp,
				      struct virtio_rdma_qp *qp,
				      const struct ibv_send_wr *wr)
{
	return ibqp->qp_type == IBV_QPT_RC &&
	       (wr->opcode == IBV_WR_RDMA_WRITE ||
		wr->opcode == IBV_WR_RDMA_READ) &&
	       wr->num_sge == 1 &&
	       qp->num_sq_sge >= 1 &&
	       wr->sg_list &&
	       !(wr->send_flags & IBV_SEND_INLINE);
}

static inline uint32_t
virtio_rdma_fill_fast_rc_rdma(struct virtio_rdma_cmd_post_send *cmd,
			      struct virtio_rdma_sge *sgl,
			      const struct ibv_send_wr *wr)
{
	const struct ibv_sge *src = &wr->sg_list[0];

	cmd->num_sge = 1;
	cmd->send_flags = wr->send_flags;
	cmd->opcode = wr->opcode;
	cmd->wr_id = wr->wr_id;
	cmd->ex.imm_data = 0;
	cmd->wr.rdma.remote_addr = wr->wr.rdma.remote_addr;
	cmd->wr.rdma.rkey = wr->wr.rdma.rkey;

	sgl->addr = src->addr;
	sgl->length = src->length;
	sgl->lkey = src->lkey;

	return sizeof(*sgl);
}

static int
virtio_rdma_post_send_fast_rc_rdma(struct ibv_qp *ibqp,
				   struct virtio_rdma_qp *qp,
				   struct ibv_send_wr *wr,
				   struct ibv_send_wr **bad_wr)
{
	struct virtio_rdma_buf_pool_entry *buf_entry;
	struct virtio_rdma_cmd_post_send *cmd;
	struct virtio_rdma_sge *sgl;
	uint16_t old_outstanding;
	uint64_t prof_start = virtio_rdma_profile_start();
	uint64_t publish_start;
	uint64_t kick_start;
	uint32_t sgl_len;
	int rc = 0;

	virtio_rdma_prepost_cq_drain(qp, wr);
	pthread_spin_lock(&qp->slock);
	virtio_rdma_reclaim_vring(&qp->sq);
	old_outstanding = virtio_rdma_vring_outstanding(&qp->sq);

	buf_entry = vring_flist_pop(&qp->sq);
	if (!buf_entry) {
		virtio_rdma_reclaim_vring(&qp->sq);
		buf_entry = vring_flist_pop(&qp->sq);
	}
	if (!buf_entry)
		buf_entry = virtio_rdma_wait_for_free_wqe_with_cq_drain(
			ibqp, qp, &qp->sq, true);
	if (!buf_entry) {
		rc = ENOMEM;
		virtio_rdma_log_no_wqe("post_send", ibqp, &qp->sq);
		if (bad_wr)
			*bad_wr = wr;
		goto out;
	}

	cmd = buf_entry->buf;
	memset(cmd, 0, sizeof(*cmd));
	sgl = buf_entry->buf + sizeof(*cmd);
	sgl_len = virtio_rdma_fill_fast_rc_rdma(cmd, sgl, wr);
	vring_add_one_defer(&qp->sq, buf_entry, sizeof(*cmd) + sgl_len);

	publish_start = virtio_rdma_profile_start();
	vring_publish_avail(&qp->sq);
	virtio_rdma_profile_end(VRDMA_PROFILE_POST_SEND_PUBLISH,
				 publish_start, 1);

	kick_start = virtio_rdma_profile_start();
	rc = virtio_rdma_kick_vring(ibqp, &qp->sq, true, old_outstanding);
	virtio_rdma_profile_end(VRDMA_PROFILE_POST_SEND_KICK, kick_start, 1);
	if (bad_wr)
		*bad_wr = NULL;

out:
	pthread_spin_unlock(&qp->slock);
	virtio_rdma_profile_end(VRDMA_PROFILE_POST_SEND, prof_start,
				 rc ? 0 : 1);
	return rc;
}

static int	virtio_rdma_post_send (struct ibv_qp *ibqp, struct ibv_send_wr *wr,
			               		   struct ibv_send_wr **bad_wr)
{
	struct virtio_rdma_qp* qp = to_vqp(ibqp);
	struct virtio_rdma_buf_pool_entry* buf_entry;
	struct virtio_rdma_cmd_post_send *cmd;
	struct virtio_rdma_sge *sgl;
	uint32_t sgl_len;
	uint16_t old_outstanding;
	uint64_t prof_start;
	unsigned int prof_wrs = 0;
	int rc = 0;
	static int debug_posts;
	bool debug_enabled = virtio_rdma_provider_debug();
	bool posted = false;
	bool published = false;
	//printf("post_send\n");

	if (wr && !wr->next && !debug_enabled &&
	    virtio_rdma_single_wr_fast() &&
	    virtio_rdma_is_single_wr_fast_rc_rdma(ibqp, qp, wr))
		return virtio_rdma_post_send_fast_rc_rdma(ibqp, qp, wr, bad_wr);

	prof_start = virtio_rdma_profile_start();
	pthread_spin_lock(&qp->slock);
	virtio_rdma_reclaim_vring(&qp->sq);
	old_outstanding = virtio_rdma_vring_outstanding(&qp->sq);
	while (wr) {
		bool fast_rc_write = virtio_rdma_is_fast_rc_write(ibqp, qp, wr);
		bool inline_wr = !!(wr->send_flags & IBV_SEND_INLINE);
		uint32_t inline_total = 0;

		if (inline_wr) {
			rc = virtio_rdma_inline_payload_len(qp, wr,
							    &inline_total);
			if (rc)
				goto out_err;
		} else if (wr->num_sge > qp->num_sq_sge ||
			   (wr->num_sge > 0 && !wr->sg_list)) {
			rc = EINVAL;
			goto out_err;
		}
		if (debug_enabled && debug_posts < 8) {
			fprintf(stderr,
				"virtio_rdma: post_send qpn=%u wr_id=0x%llx opcode=%u num_sge=%d flags=0x%x inline_len=%u\n",
				ibqp->qp_num, (unsigned long long)wr->wr_id,
				wr->opcode, wr->num_sge, wr->send_flags,
				inline_total);
			debug_posts++;
		}

		pthread_spin_unlock(&qp->slock);
		virtio_rdma_prepost_cq_drain(qp, wr);
		pthread_spin_lock(&qp->slock);
		buf_entry = vring_flist_pop(&qp->sq);
		if (!buf_entry) {
			virtio_rdma_reclaim_vring(&qp->sq);
			buf_entry = vring_flist_pop(&qp->sq);
		}
		if (!buf_entry)
			buf_entry =
				virtio_rdma_wait_for_free_wqe_with_cq_drain(
					ibqp, qp, &qp->sq, true);
		if (!buf_entry) {
			rc = ENOMEM;
			virtio_rdma_log_no_wqe("post_send", ibqp, &qp->sq);
			goto out_err;
		}

		cmd = buf_entry->buf;
		sgl = buf_entry->buf + sizeof(*cmd);
		if (fast_rc_write) {
			memset(cmd, 0, sizeof(*cmd));
			sgl_len = virtio_rdma_fill_fast_rc_rdma(cmd, sgl, wr);
		} else {
			memset(cmd, 0, sizeof(*cmd));
			if (inline_wr) {
				/* Inline payload follows the fixed header
				 * contiguously; there is no SGE array. */
				cmd->num_sge = 0;
				sgl_len = inline_total;
			} else {
				cmd->num_sge = wr->num_sge;
				sgl_len = sizeof(*sgl) * wr->num_sge;
			}

			cmd->send_flags = wr->send_flags;
			cmd->opcode = wr->opcode;
			cmd->wr_id = wr->wr_id;
			cmd->ex.imm_data = wr->imm_data;

			switch (ibqp->qp_type) {
			case IBV_QPT_UD:
				if (!wr->wr.ud.ah) {
					rc = EINVAL;
					goto out_err;
				}
				cmd->wr.ud.remote_qpn = wr->wr.ud.remote_qpn;
				cmd->wr.ud.remote_qkey = wr->wr.ud.remote_qkey;
				cmd->wr.ud.av = to_vah(wr->wr.ud.ah)->av;
				break;
			case IBV_QPT_RC:
				switch (wr->opcode) {
				case IBV_WR_RDMA_READ:
				case IBV_WR_RDMA_WRITE:
				case IBV_WR_RDMA_WRITE_WITH_IMM:
					cmd->wr.rdma.remote_addr =
						wr->wr.rdma.remote_addr;
					cmd->wr.rdma.rkey = wr->wr.rdma.rkey;
					break;
				case IBV_WR_LOCAL_INV:
				case IBV_WR_SEND_WITH_INV:
					cmd->ex.invalidate_rkey =
						wr->invalidate_rkey;
					break;
				case IBV_WR_ATOMIC_CMP_AND_SWP:
				case IBV_WR_ATOMIC_FETCH_AND_ADD:
					cmd->wr.atomic.remote_addr =
						wr->wr.atomic.remote_addr;
					cmd->wr.atomic.rkey = wr->wr.atomic.rkey;
					cmd->wr.atomic.compare_add =
						wr->wr.atomic.compare_add;
					if (wr->opcode == IBV_WR_ATOMIC_CMP_AND_SWP)
						cmd->wr.atomic.swap =
							wr->wr.atomic.swap;
					break;
				default:
					break;
				}
				break;
			default:
				rc = EINVAL;
				goto out_err;
			}
			if (inline_wr) {
				uint8_t *dst = (uint8_t *)buf_entry->buf +
					       sizeof(*cmd);
				int i;

				for (i = 0; i < wr->num_sge; i++) {
					uint32_t len = wr->sg_list[i].length;

					if (len)
						memcpy(dst,
						       (void *)(uintptr_t)
							       wr->sg_list[i].addr,
						       len);
					dst += len;
				}
			} else if (sgl_len) {
				memcpy(sgl, wr->sg_list, sgl_len);
			}
		}

		vring_add_one_defer(&qp->sq, buf_entry, sizeof(*cmd) + sgl_len);
		posted = true;
		prof_wrs++;

		wr = wr->next;
	}
	if (posted) {
		uint64_t publish_start;
		uint64_t kick_start;
		int kick_rc;

		publish_start = virtio_rdma_profile_start();
		vring_publish_avail(&qp->sq);
		virtio_rdma_profile_end(VRDMA_PROFILE_POST_SEND_PUBLISH,
					 publish_start, prof_wrs);
		published = true;
		kick_start = virtio_rdma_profile_start();
		kick_rc = virtio_rdma_kick_vring(ibqp, &qp->sq, true,
						 old_outstanding);
		virtio_rdma_profile_end(VRDMA_PROFILE_POST_SEND_KICK,
					 kick_start, prof_wrs);

		if (!rc)
			rc = kick_rc;
	}

out_err:
	if (posted && !published) {
		uint64_t publish_start = virtio_rdma_profile_start();

		vring_publish_avail(&qp->sq);
		virtio_rdma_profile_end(VRDMA_PROFILE_POST_SEND_PUBLISH,
					 publish_start, prof_wrs);
	}
	if (bad_wr)
		*bad_wr = wr;
	pthread_spin_unlock(&qp->slock);
	virtio_rdma_profile_end(VRDMA_PROFILE_POST_SEND, prof_start,
				 prof_wrs);
	return rc;
}

static int	virtio_rdma_post_recv (struct ibv_qp *ibqp, struct ibv_recv_wr *wr,
			 			   		   struct ibv_recv_wr **bad_wr)
{
	struct virtio_rdma_qp* qp = to_vqp(ibqp);
	struct virtio_rdma_buf_pool_entry* buf_entry;
	struct virtio_rdma_cmd_post_recv *cmd;
	struct virtio_rdma_sge *sgl;
	uint32_t sgl_len;
	uint16_t old_outstanding;
	int rc = 0;
	static int debug_recvs;
	bool posted = false;
	bool published = false;
	// printf("post_recv\n");
	if (!qp->rq.buf) {
		/* SRQ-bound QP has no private RQ; use ibv_post_srq_recv. */
		if (bad_wr)
			*bad_wr = wr;
		return EINVAL;
	}
	pthread_spin_lock(&qp->rlock);
	virtio_rdma_reclaim_vring(&qp->rq);
	old_outstanding = virtio_rdma_vring_outstanding(&qp->rq);
	while (wr) {
		if (virtio_rdma_provider_debug() && debug_recvs < 8) {
			fprintf(stderr,
				"virtio_rdma: post_recv qpn=%u wr_id=0x%llx num_sge=%d\n",
				ibqp->qp_num, (unsigned long long)wr->wr_id,
				wr->num_sge);
			debug_recvs++;
		}
		if (wr->num_sge > qp->num_rq_sge ||
		    (wr->num_sge > 0 && !wr->sg_list)) {
			rc = EINVAL;
			goto out;
		}

		buf_entry = vring_flist_pop(&qp->rq);
		if (!buf_entry) {
			virtio_rdma_reclaim_vring(&qp->rq);
			buf_entry = vring_flist_pop(&qp->rq);
		}
			if (!buf_entry)
				buf_entry =
					virtio_rdma_wait_for_free_wqe_with_cq_drain(
						ibqp, qp, &qp->rq, false);
		if (!buf_entry) {
			rc = ENOMEM;
			virtio_rdma_log_no_wqe("post_recv", ibqp, &qp->rq);
			goto out;
		}

		cmd = buf_entry->buf;
		memset(cmd, 0, sizeof(*cmd));
		sgl = buf_entry->buf + sizeof(*cmd);
		sgl_len = sizeof(*sgl) * wr->num_sge;

		cmd->num_sge = wr->num_sge;
		cmd->wr_id = wr->wr_id;
		if (sgl_len)
			memcpy(sgl, wr->sg_list, sgl_len);

		vring_add_one_defer(&qp->rq, buf_entry, sizeof(*cmd) + sgl_len);
		posted = true;

		wr = wr->next;
	}
	if (posted) {
		int kick_rc;

		vring_publish_avail(&qp->rq);
		published = true;
		kick_rc = virtio_rdma_kick_vring(ibqp, &qp->rq, false,
						 old_outstanding);

		if (!rc)
			rc = kick_rc;
	}

out:
	if (posted && !published)
		vring_publish_avail(&qp->rq);
	if (rc && bad_wr)
		*bad_wr = wr;
	pthread_spin_unlock(&qp->rlock);
	return rc;
}

static int is_multicast_gid(const union ibv_gid *gid)
{
	return gid->raw[0] == 0xff;
}

static int is_link_local_gid(const union ibv_gid *gid)
{
	return gid->global.subnet_prefix == htobe64(0xfe80000000000000ULL);
}

static int is_ipv6_addr_v4mapped(const struct in6_addr *a)
{
	return IN6_IS_ADDR_V4MAPPED(&a->s6_addr32) ||
		/* IPv4 encoded multicast addresses */
		(a->s6_addr32[0] == htobe32(0xff0e0000) &&
		((a->s6_addr32[1] |
		 (a->s6_addr32[2] ^ htobe32(0x0000ffff))) == 0UL));
}

static int set_mac_from_gid(const union ibv_gid *gid,
			     __u8 mac[6])
{
	if (is_link_local_gid(gid)) {
		/*
		 * The MAC is embedded in GID[8-10,13-15] with the
		 * 7th most significant bit inverted.
		 */
		memcpy(mac, gid->raw + 8, 3);
		memcpy(mac + 3, gid->raw + 13, 3);
		mac[0] ^= 2;

		return 0;
	}

	return 1;
}

static struct ibv_ah* virtio_rdma_create_ah(struct ibv_pd *pd,
				struct ibv_ah_attr *attr)
{
	struct virtio_rdma_ah *ah;
	struct virtio_rdma_av *av;
	struct ibv_port_attr port_attr;

	if (!attr->is_global)
		return NULL;

	if (ibv_query_port(pd->context, attr->port_num, &port_attr))
		return NULL;

	if (port_attr.link_layer == IBV_LINK_LAYER_UNSPECIFIED)
		return NULL;

	if (port_attr.link_layer == IBV_LINK_LAYER_ETHERNET &&
	    (!is_link_local_gid(&attr->grh.dgid) &&
	     !is_multicast_gid(&attr->grh.dgid)  &&
	     !is_ipv6_addr_v4mapped((struct in6_addr *)attr->grh.dgid.raw)))
		return NULL;

	ah = calloc(1, sizeof(*ah));
	if (!ah)
		return NULL;

	av = &ah->av;
	av->port = attr->port_num;
	av->pdn = to_vpd(pd)->pdn;
	av->gid_index = attr->grh.sgid_index;
	av->hop_limit = attr->grh.hop_limit;
	av->sl_tclass_flowlabel = (attr->grh.traffic_class << 20) |
				   attr->grh.flow_label;
	memcpy(av->dgid, attr->grh.dgid.raw, 16);

	if (port_attr.link_layer == IBV_LINK_LAYER_ETHERNET) {
		if (port_attr.port_cap_flags & IBV_PORT_IP_BASED_GIDS) {
			if (!ibv_resolve_eth_l2_from_gid(pd->context, attr,
							 av->dmac, NULL))
				return &ah->ibv_ah;
		} else {
			if (!set_mac_from_gid(&attr->grh.dgid, av->dmac))
				return &ah->ibv_ah;
		}
		free(ah);
		return NULL;
	}

	/* IB/native fabric: the vRDMA backend routes by GRH, no DMAC needed. */
	return &ah->ibv_ah;
}

static int virtio_rdma_destroy_ah(struct ibv_ah *ah)
{
	free(to_vah(ah));
	return 0;
}

static struct ibv_srq *virtio_rdma_create_srq(struct ibv_pd *pd,
					      struct ibv_srq_init_attr *attr)
{
	struct virtio_rdma_srq *srq;
	struct uvirtio_rdma_create_srq_resp resp;
	struct ibv_create_srq cmd = {};
	int rc;

	srq = calloc(1, sizeof(*srq));
	if (!srq)
		return NULL;

	rc = ibv_cmd_create_srq(pd, &srq->verbs_srq, attr, &cmd, sizeof(cmd),
				&resp.ibv_resp, sizeof(resp));
	if (rc) {
		if (virtio_rdma_provider_debug())
			fprintf(stderr,
				"virtio_rdma: create_srq failed: %d\n", rc);
		free(srq);
		return NULL;
	}

	srq->srqn = resp.srqn;
	srq->max_wr = resp.max_wr;
	srq->max_sge = resp.max_sge;
	if (virtio_rdma_provider_debug())
		fprintf(stderr,
			"virtio_rdma: create_srq ok srqn=%u max_wr=%u max_sge=%u\n",
			srq->srqn, srq->max_wr, srq->max_sge);
	return &srq->verbs_srq.srq;
}

static int virtio_rdma_modify_srq(struct ibv_srq *ibsrq,
				  struct ibv_srq_attr *attr, int attr_mask)
{
	int ret;
	struct ibv_modify_srq cmd = {};

	if (virtio_rdma_provider_debug())
		fprintf(stderr,
			"virtio_rdma: modify_srq srqn=%u attr_mask=0x%x max_wr=%u srq_limit=%u\n",
			to_vsrq(ibsrq)->srqn, attr_mask, attr->max_wr,
			attr->srq_limit);

	ret = ibv_cmd_modify_srq(ibsrq, attr, attr_mask, &cmd, sizeof(cmd));
	if (virtio_rdma_provider_debug())
		fprintf(stderr,
			"virtio_rdma: modify_srq done srqn=%u ret=%d\n",
			to_vsrq(ibsrq)->srqn, ret);
	return ret;
}

static int virtio_rdma_query_srq(struct ibv_srq *ibsrq,
				 struct ibv_srq_attr *attr)
{
	int ret;
	struct ibv_query_srq cmd = {};

	ret = ibv_cmd_query_srq(ibsrq, attr, &cmd, sizeof(cmd));
	if (virtio_rdma_provider_debug())
		fprintf(stderr,
			"virtio_rdma: query_srq srqn=%u ret=%d max_wr=%u max_sge=%u srq_limit=%u\n",
			to_vsrq(ibsrq)->srqn, ret, attr->max_wr,
			attr->max_sge, attr->srq_limit);
	return ret;
}

static int virtio_rdma_destroy_srq(struct ibv_srq *ibsrq)
{
	struct virtio_rdma_srq *srq = to_vsrq(ibsrq);
	int rc;

	rc = ibv_cmd_destroy_srq(ibsrq);
	if (rc)
		return rc;

	free(srq);
	return 0;
}

static int virtio_rdma_post_srq_recv(struct ibv_srq *ibsrq,
				     struct ibv_recv_wr *wr,
				     struct ibv_recv_wr **bad_wr)
{
	if (virtio_rdma_provider_debug())
		fprintf(stderr,
			"virtio_rdma: post_srq_recv srqn=%u wr_id=0x%llx num_sge=%d\n",
			to_vsrq(ibsrq)->srqn,
			wr ? (unsigned long long)wr->wr_id : 0ULL,
			wr ? wr->num_sge : 0);
	return ibv_cmd_post_srq_recv(ibsrq, wr, bad_wr);
}

static const struct verbs_context_ops virtio_rdma_ctx_ops = {
	.query_device_ex = virtio_rdma_query_device,
	.query_port = virtio_rdma_query_port,
	.alloc_pd = virtio_rdma_alloc_pd,
	.dealloc_pd = virtio_rdma_dealloc_pd,
	.reg_mr = virtio_rdma_reg_mr,
	.dereg_mr = virtio_rdma_dereg_mr,

	.create_cq = virtio_rdma_create_cq,
	.poll_cq = virtio_rdma_poll_cq,
	.req_notify_cq = ibv_cmd_req_notify_cq,
	.destroy_cq = virtio_rdma_destroy_cq,

	.create_srq = virtio_rdma_create_srq,
	.modify_srq = virtio_rdma_modify_srq,
	.query_srq = virtio_rdma_query_srq,
	.destroy_srq = virtio_rdma_destroy_srq,
	.post_srq_recv = virtio_rdma_post_srq_recv,

	.create_qp = virtio_rdma_create_qp,
	.query_qp = virtio_rdma_query_qp,
	.modify_qp = virtio_rdma_modify_qp,
	.destroy_qp = virtio_rdma_destroy_qp,

	.post_send = virtio_rdma_post_send,
	.post_recv = virtio_rdma_post_recv,
	.create_ah = virtio_rdma_create_ah,
	.destroy_ah = virtio_rdma_destroy_ah,
	// .attach_mcast = ibv_cmd_attach_mcast,
	// .detach_mcast = ibv_cmd_detach_mcast,
	.free_context = virtio_rdma_free_context,
};

static struct verbs_context *virtio_rdma_alloc_context(struct ibv_device *ibdev,
					       int cmd_fd,
					       void *private_data)
{
	struct virtio_rdma_context *context;
	struct ibv_get_context cmd;
	struct ib_uverbs_get_context_resp resp;
	struct verbs_device *vdev = verbs_get_device(ibdev);
	uint32_t driver_id = RDMA_DRIVER_VIRTIO;
	int ret;

	if (vdev && vdev->sysfs && vdev->sysfs->driver_id != RDMA_DRIVER_UNKNOWN)
		driver_id = vdev->sysfs->driver_id;

	if (virtio_rdma_provider_debug())
		fprintf(stderr,
			"virtio_rdma: opening %s provider-mode=%s with driver_id=%u sysfs_driver_id=%u\n",
			ibv_get_device_name(ibdev),
			virtio_rdma_provider_mode_name(virtio_rdma_provider_mode()),
			driver_id,
			(vdev && vdev->sysfs) ? vdev->sysfs->driver_id : RDMA_DRIVER_UNKNOWN);

	context = verbs_init_and_alloc_context(ibdev, cmd_fd, context, ibv_ctx,
					       driver_id);
	if (!context) {
		int saved_errno = errno;

		fprintf(stderr,
			"virtio_rdma: verbs_init_and_alloc_context failed for %s: errno=%d (%s)\n",
			ibv_get_device_name(ibdev), saved_errno,
			strerror(saved_errno));
		errno = saved_errno;
		return NULL;
	}

	ret = ibv_cmd_get_context(&context->ibv_ctx, &cmd, sizeof(cmd),
				  &resp, sizeof(resp));
	if (ret) {
		int saved_errno = errno ? errno : ret;

		errno = saved_errno;
		fprintf(stderr,
			"virtio_rdma: GET_CONTEXT failed for %s: ret=%d errno=%d (%s)\n",
			ibv_get_device_name(ibdev), ret, saved_errno,
			strerror(saved_errno));
		goto out;
	}

	verbs_set_ops(&context->ibv_ctx, &virtio_rdma_ctx_ops);

	return &context->ibv_ctx;

out:
	verbs_uninit_context(&context->ibv_ctx);
	free(context);
	return NULL;
}

static void virtio_rdma_free_context(struct ibv_context *ibctx)
{
	struct virtio_rdma_context *context = to_vctx(ibctx);

	verbs_uninit_context(&context->ibv_ctx);
	free(context);
}

static struct verbs_device *virtio_rdma_device_alloc(struct verbs_sysfs_dev *unused)
{
	struct virtio_rdma_device *dev;

	dev = calloc(1, sizeof(*dev));
	if (!dev)
		return NULL;

	return &dev->ibv_dev;
}

static void virtio_rdma_device_free(struct verbs_device *verbs_dev) {
	struct virtio_rdma_device *vdev = to_vdev(&verbs_dev->device);
	free(vdev);
}

static const struct verbs_device_ops virtio_rdma_dev_ops = {
	.name = "virtio_rdma",
	/*
	 * For 64 bit machines ABI version 1 and 2 are the same. Otherwise 32
	 * bit machines require ABI version 2 which guarentees the user and
	 * kernel use the same ABI.
	 */
	.match_min_abi_version = VIRTIO_RDMA_ABI_VERSION,
	.match_max_abi_version = VIRTIO_RDMA_ABI_VERSION,
	.match_table = hca_table,
	.alloc_device = virtio_rdma_device_alloc,
	.uninit_device = virtio_rdma_device_free,
	.alloc_context = virtio_rdma_alloc_context,
};
PROVIDER_DRIVER(virtio_rdma, virtio_rdma_dev_ops);
