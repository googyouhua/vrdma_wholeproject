/* SPDX-License-Identifier: BSD-3-Clause */

#include "rdma_common.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include <rte_cycles.h>
#include <rte_malloc.h>
#include <rte_log.h>

RTE_LOG_REGISTER_SUFFIX(vrdma_ctrl_logtype, vrdma_ctrl, INFO);
#define RTE_LOGTYPE_VRDMA_CTRL vrdma_ctrl_logtype

#define VRDMA_CTRL_REFRESH_INTERVAL_DEFAULT 64U
#define VRDMA_ORPHAN_GC_PERIOD_MS 100
#define VRDMA_CREATE_CQ_CORE_OUTLEN 8
#define VRDMA_CREATE_QP_CORE_OUTLEN 32
#define VRDMA_QP_REL_PRE_DRAIN  (1U << 0)
#define VRDMA_QP_REL_FLUSH_VQS  (1U << 1)
static uint64_t vrdma_qp_instance_next = 1;
static uint32_t ctrl_refresh_idle_count[RTE_MAX_VHOST_DEVICE];

static void vrdma_gc_qp(struct vrdma_dev *dev, uint32_t qpn, const char *reason);
static void vrdma_qp_release(struct vrdma_dev *dev, uint32_t qpn,
			     const char *reason, unsigned flags);

static const char *
vrdma_ctrl_cmd_name(uint8_t cmd)
{
	switch (cmd) {
	case VRDMA_CMD_QUERY_PORT:
		return "QUERY_PORT";
	case VRDMA_CMD_CREATE_CQ:
		return "CREATE_CQ";
	case VRDMA_CMD_DESTROY_CQ:
		return "DESTROY_CQ";
	case VRDMA_CMD_CREATE_PD:
		return "CREATE_PD";
	case VRDMA_CMD_DESTROY_PD:
		return "DESTROY_PD";
	case VRDMA_CMD_GET_DMA_MR:
		return "GET_DMA_MR";
	case VRDMA_CMD_CREATE_MR:
		return "CREATE_MR";
	case VRDMA_CMD_MAP_MR_SG:
		return "MAP_MR_SG";
	case VRDMA_CMD_REG_USER_MR:
		return "REG_USER_MR";
	case VRDMA_CMD_DEREG_MR:
		return "DEREG_MR";
	case VRDMA_CMD_CREATE_QP:
		return "CREATE_QP";
	case VRDMA_CMD_MODIFY_QP:
		return "MODIFY_QP";
	case VRDMA_CMD_QUERY_QP:
		return "QUERY_QP";
	case VRDMA_CMD_DESTROY_QP:
		return "DESTROY_QP";
	case VRDMA_CMD_QUERY_PKEY:
		return "QUERY_PKEY";
	case VRDMA_CMD_ADD_GID:
		return "ADD_GID";
	case VRDMA_CMD_DEL_GID:
		return "DEL_GID";
	case VRDMA_CMD_REQ_NOTIFY_CQ:
		return "REQ_NOTIFY_CQ";
	case VRDMA_CMD_CREATE_SRQ:
		return "CREATE_SRQ";
	case VRDMA_CMD_MODIFY_SRQ:
		return "MODIFY_SRQ";
	case VRDMA_CMD_QUERY_SRQ:
		return "QUERY_SRQ";
	case VRDMA_CMD_DESTROY_SRQ:
		return "DESTROY_SRQ";
	case VRDMA_CMD_POST_SRQ_RECV:
		return "POST_SRQ_RECV";
	default:
		return "UNKNOWN";
	}
}

static uint32_t
vrdma_ctrl_refresh_interval(void)
{
	static uint32_t cached;
	const char *env;
	char *end = NULL;
	unsigned long val;

	if (cached)
		return cached;

	env = getenv("VRDMA_CTRL_REFRESH_INTERVAL");
	if (!env || env[0] == '\0') {
		cached = VRDMA_CTRL_REFRESH_INTERVAL_DEFAULT;
		return cached;
	}

	val = strtoul(env, &end, 0);
	if (end == env || val == 0)
		val = VRDMA_CTRL_REFRESH_INTERVAL_DEFAULT;
	if (val > 1024)
		val = 1024;
	cached = (uint32_t)val;
	return cached;
}

static bool
vrdma_ctrl_should_refresh(struct vrdma_dev *dev, struct vrdma_vq *vq)
{
	uint32_t interval;
	uint32_t vid;

	if (!dev || !vq)
		return true;
	interval = vrdma_ctrl_refresh_interval();
	if (interval <= 1 || !vq->vring.avail || !vq->vring.used)
		return true;
	if (vrdma_vq_has_avail(vq))
		return true;
	if (dev->vid < 0 || dev->vid >= RTE_MAX_VHOST_DEVICE)
		return true;

	vid = (uint32_t)dev->vid;
	ctrl_refresh_idle_count[vid]++;
	if (ctrl_refresh_idle_count[vid] >= interval) {
		ctrl_refresh_idle_count[vid] = 0;
		return true;
	}
	return false;
}

static int
vrdma_alloc_id(void *array[], int max)
{
	int i;
	for (i = 0; i < max; i++) {
		if (!array[i])
			return i;
	}
	return -1;
}

static int
vrdma_ctrl_parse(struct vrdma_dev *dev, struct vrdma_vq *vq,
		 uint16_t *desc_id, struct vrdma_ctrl_desc *out)
{
	struct vring_desc *chain[8];
	int chain_len;
	int i;
	bool got_cmd = false;

	memset(out, 0, sizeof(*out));

	*desc_id = vrdma_vq_next_avail(vq);
	chain_len = vrdma_desc_chain(dev, vq, *desc_id, chain, RTE_DIM(chain));
	if (chain_len <= 0)
		return -1;

	for (i = 0; i < chain_len; i++) {
		struct vring_desc *d = chain[i];
		uint32_t len = 0;
		uint8_t *buf = vrdma_map_desc(dev, d, &len);
		bool is_write = (d->flags & rte_cpu_to_le_16(VRING_DESC_F_WRITE)) != 0;

		if (!buf || len == 0)
			continue;

		if (!is_write) {
			if (!got_cmd) {
				out->cmd = buf[0];
				got_cmd = true;
				if (len > 1 && !out->in_buf) {
					out->in_buf = buf + 1;
					out->in_len = len - 1;
				}
			} else if (!out->in_buf) {
				out->in_buf = buf;
				out->in_len = len;
			}
		} else {
			if (!out->status) {
				out->status = (uint8_t *)buf;
				if (len > 1 && !out->out_buf) {
					out->out_buf = (uint8_t *)buf + 1;
					out->out_len = len - 1;
				}
			} else if (!out->out_buf) {
				out->out_buf = buf;
				out->out_len = len;
			}
		}
	}

	return got_cmd ? 0 : -1;
}

static void
vrdma_reset_vq_cursors(struct vrdma_vq *vq, uint16_t shared_used)
{
	if (!vq)
		return;

	vq->last_avail = shared_used;
	vq->last_used = shared_used;
}

static bool
vrdma_vq_shared_rollback(struct vrdma_vq *vq, uint16_t shared_avail,
			       uint16_t shared_used)
{
	uint16_t avail_back;
	uint16_t used_back;
	uint16_t depth;

	if (!vq)
		return true;

	depth = vq->vring.size;
	if (!depth)
		return false;

	/*
	 * Shared avail/used are 16-bit counters. A raw shared < local check
	 * misclassifies the normal 0xffff -> 0x0000 wrap as a queue rollback.
	 * Treat it as a real rollback only when the shared cursor moved
	 * backwards by a bounded amount within one queue depth.
	 */
	avail_back = (uint16_t)(vq->last_avail - shared_avail);
	used_back = (uint16_t)(vq->last_used - shared_used);
	return (avail_back > 0 && avail_back <= depth) ||
	       (used_back > 0 && used_back <= depth);
}

static bool
vrdma_vq_cursor_invalid(struct vrdma_vq *vq, uint16_t shared_avail,
			       uint16_t shared_used, uint16_t *shared_out,
			       uint16_t *local_out, uint16_t *guest_gap,
			       uint16_t *local_from_used)
{
	uint16_t shared_window;
	uint16_t local_window;
	uint16_t guest_window;
	uint16_t local_window_from_used;
	uint16_t depth;

	if (!vq)
		return true;

	depth = vq->vring.size;
	if (!depth)
		return false;

	shared_window = (uint16_t)(shared_avail - shared_used);
	local_window = (uint16_t)(vq->last_avail - vq->last_used);
	guest_window = (uint16_t)(shared_avail - vq->last_avail);
	local_window_from_used = (uint16_t)(vq->last_avail - shared_used);

	if (shared_out)
		*shared_out = shared_window;
	if (local_out)
		*local_out = local_window;
	if (guest_gap)
		*guest_gap = guest_window;
	if (local_from_used)
		*local_from_used = local_window_from_used;

	/*
	 * The backend never intentionally "reserves" queue entries by advancing
	 * last_avail without also publishing the matching used entry. If we have
	 * caught up to guest avail while the guest still shows outstanding
	 * descriptors (shared_avail != shared_used), the local cursors were
	 * reconstructed from the wrong base and the queue must be rebuilt from
	 * shared_used.
	 */
	return shared_window > depth ||
	       local_window > depth ||
	       guest_window > depth ||
	       local_window_from_used > depth ||
	       (shared_window != 0 && guest_window == 0);
}

static void
vrdma_vq_refresh_cursors(struct vrdma_vq *vq, bool *rollback_out,
			 bool *invalid_out,
			 uint16_t *shared_out, uint16_t *local_out,
			 uint16_t *guest_gap, uint16_t *local_from_used)
{
	uint16_t shared_avail;
	uint16_t shared_used;
	bool rollback;
	bool invalid;

	shared_avail = rte_le_to_cpu_16(vq->vring.avail->idx);
	shared_used = rte_le_to_cpu_16(vq->vring.used->idx);
	rollback = vrdma_vq_shared_rollback(vq, shared_avail, shared_used);
	invalid = vrdma_vq_cursor_invalid(vq, shared_avail, shared_used,
					  shared_out, local_out, guest_gap,
					  local_from_used);
	if (rollback || invalid)
		vrdma_reset_vq_cursors(vq, shared_used);
	if (rollback_out)
		*rollback_out = rollback;
	if (invalid_out)
		*invalid_out = invalid;
}

static void
vrdma_refresh_cq_vq(struct vrdma_dev *dev, uint32_t cqn, const char *reason)
{
	struct vrdma_cq *cq;
	struct vrdma_vq *vq;
	uint16_t shared_out = 0;
	uint16_t local_out = 0;
	uint16_t guest_gap = 0;
	uint16_t local_from_used = 0;
	bool rollback;
	bool invalid;

	if (!dev || cqn >= VRDMA_MAX_CQ)
		return;

	cq = dev->cqs[cqn];
	if (!cq || cq->vq_id >= VRDMA_MAX_VQS)
		return;
	vq = &dev->vqs[cq->vq_id];

	if (vrdma_dev_sync_vring_base(dev, cq->vq_id, true) != 0)
		return;
	if (!vq->vring.avail || !vq->vring.used)
		return;

	/*
	 * CQ vrings can be reused across multiple userspace CQ lifetimes inside
	 * the same VM boot. In that case the backend's local cursors remain the
	 * authoritative state, and resetting them from libvhost's vring base can
	 * replay old CQ descriptors. Only resync when the shared indices roll
	 * backwards within one queue depth, which signals a real queue
	 * reinitialization rather than a normal 16-bit wrap.
	 */
	vrdma_vq_refresh_cursors(vq, &rollback, &invalid, &shared_out, &local_out,
			       &guest_gap, &local_from_used);
	if (rollback || invalid) {
		RTE_LOG(INFO, VRDMA_CTRL,
			"CQ_VQ_RESET cqn=%u reason=%s shared_avail=%u shared_used=%u local_avail=%u local_used=%u shared_out=%u local_out=%u guest_gap=%u local_from_used=%u depth=%u rollback=%u invalid=%u\n",
			cqn, reason ? reason : "unknown",
			rte_le_to_cpu_16(vq->vring.avail->idx),
			rte_le_to_cpu_16(vq->vring.used->idx),
			vq->last_avail, vq->last_used,
			shared_out, local_out, guest_gap, local_from_used,
			vq->vring.size, rollback ? 1 : 0, invalid ? 1 : 0);
	}
}

static void
vrdma_refresh_ctrl_vq(struct vrdma_dev *dev, const char *reason)
{
	struct vrdma_vq *vq;
	uint16_t shared_out = 0;
	uint16_t local_out = 0;
	uint16_t guest_gap = 0;
	uint16_t local_from_used = 0;
	bool rollback;
	bool invalid;

	if (!dev)
		return;
	if (vrdma_dev_sync_vring_base(dev, VRDMA_CTRL_VQ_ID, true) != 0)
		return;

	vq = &dev->vqs[VRDMA_CTRL_VQ_ID];
	if (!vq->vring.avail || !vq->vring.used)
		return;

	/*
	 * The control vq is long-lived across repeated verbs commands and can
	 * also survive userspace test restarts inside the same VM boot. If the
	 * local cursors are reconstructed from a stale base, the backend may
	 * believe it has already consumed guest descriptors and stop making
	 * forward progress on new commands like CREATE_PD.
	 */
	vrdma_vq_refresh_cursors(vq, &rollback, &invalid, &shared_out, &local_out,
			       &guest_gap, &local_from_used);
	if (rollback || invalid) {
		RTE_LOG(INFO, VRDMA_CTRL,
			"CTRL_VQ_RESET reason=%s shared_avail=%u shared_used=%u local_avail=%u local_used=%u shared_out=%u local_out=%u guest_gap=%u local_from_used=%u depth=%u rollback=%u invalid=%u desc=%p\n",
			reason ? reason : "unknown",
			rte_le_to_cpu_16(vq->vring.avail->idx),
			rte_le_to_cpu_16(vq->vring.used->idx),
			vq->last_avail, vq->last_used,
			shared_out, local_out, guest_gap, local_from_used,
			vq->vring.size, rollback ? 1 : 0, invalid ? 1 : 0,
			(void *)vq->vring.desc);
	}
}

static void
vrdma_disable_qp_vqs(struct vrdma_dev *dev, const struct vrdma_qp *qp)
{
	if (!dev || !qp)
		return;

	if (qp->sq_vq < VRDMA_MAX_VQS)
		dev->vqs[qp->sq_vq].enabled = false;
	if (qp->rq_vq < VRDMA_MAX_VQS)
		dev->vqs[qp->rq_vq].enabled = false;
}

static bool
vrdma_cq_in_use(const struct vrdma_dev *dev, uint32_t cqn)
{
	uint32_t i;

	if (!dev)
		return false;

	for (i = 0; i < VRDMA_MAX_QP; i++) {
		const struct vrdma_qp *qp = dev->qps[i];

		if (!qp)
			continue;
		if (qp->send_cqn == cqn || qp->recv_cqn == cqn)
			return true;
	}
	return false;
}

static void
vrdma_gc_cq(struct vrdma_dev *dev, uint32_t cqn, const char *reason)
{
	struct vrdma_cq *cq;

	if (!dev || cqn >= VRDMA_MAX_CQ)
		return;
	cq = dev->cqs[cqn];
	if (!cq)
		return;

	RTE_LOG(INFO, VRDMA_CTRL,
		"GC_CQ reason=%s cqn=%u vq=%u\n",
		reason ? reason : "unknown", cqn, cq->vq_id);
	if (cq->vq_id < VRDMA_MAX_VQS)
		dev->vqs[cq->vq_id].enabled = false;
	rte_free(cq);
	dev->cqs[cqn] = NULL;
}

static void
vrdma_gc_orphan_resources(struct vrdma_dev *dev, const char *reason)
{
	uint32_t i;

	if (!dev)
		return;

	for (i = 0; i < VRDMA_MAX_QP; i++) {
		struct vrdma_qp *qp = dev->qps[i];
		bool sq_down;
		bool rq_down;

		if (!qp)
			continue;
		sq_down = qp->sq_vq >= VRDMA_MAX_VQS || !dev->vqs[qp->sq_vq].enabled;
		rq_down = qp->rq_vq >= VRDMA_MAX_VQS || !dev->vqs[qp->rq_vq].enabled;
		if (sq_down && rq_down)
			vrdma_gc_qp(dev, i, reason);
	}

	for (i = 0; i < VRDMA_MAX_CQ; i++) {
		struct vrdma_cq *cq = dev->cqs[i];
		bool cq_down;

		if (!cq)
			continue;
		cq_down = cq->vq_id >= VRDMA_MAX_VQS || !dev->vqs[cq->vq_id].enabled;
		if (cq_down && !vrdma_cq_in_use(dev, i))
			vrdma_gc_cq(dev, i, reason);
	}
}

static const char *
vrdma_orphan_gc_reason(struct vrdma_dev *dev)
{
	if (!dev)
		return NULL;
	if (dev->orphan_gc_pending)
		return "ctrl_event";
	if (!dev->orphan_gc_deadline_tsc)
		return "ctrl_init";
	if (rte_get_timer_cycles() >= dev->orphan_gc_deadline_tsc)
		return "ctrl_periodic";
	return NULL;
}

static void
vrdma_orphan_gc_reschedule(struct vrdma_dev *dev)
{
	uint64_t interval_tsc;

	if (!dev)
		return;

	interval_tsc = (rte_get_timer_hz() * VRDMA_ORPHAN_GC_PERIOD_MS) / 1000;
	if (!interval_tsc)
		interval_tsc = 1;
	dev->orphan_gc_pending = false;
	dev->orphan_gc_deadline_tsc = rte_get_timer_cycles() + interval_tsc;
}

static void
vrdma_flush_vq(struct vrdma_dev *dev, uint16_t vq_id,
		 const char *kind, uint32_t obj_id,
		 const char *reason)
{
	struct vrdma_vq *vq;
	uint32_t drained = 0;
	uint16_t shared_avail_before;
	uint16_t shared_used_before;
	uint16_t local_avail_before;
	uint16_t local_used_before;

	if (!dev || vq_id >= VRDMA_MAX_VQS)
		return;
	if (vrdma_dev_update_vring(dev, vq_id) != 0)
		return;

	vq = &dev->vqs[vq_id];
	if (!vq->vring.desc || !vq->vring.avail || !vq->vring.used)
		return;
	shared_avail_before = rte_le_to_cpu_16(vq->vring.avail->idx);
	shared_used_before = rte_le_to_cpu_16(vq->vring.used->idx);
	local_avail_before = vq->last_avail;
	local_used_before = vq->last_used;

	while (vrdma_vq_has_avail(vq)) {
		uint16_t desc_id = vrdma_vq_next_avail(vq);

		vrdma_vq_push_used(vq, desc_id, 0);
		drained++;
	}

	if (!drained)
		return;

	RTE_LOG(INFO, VRDMA_CTRL,
		"FLUSH_VQ kind=%s obj=%u reason=%s vq=%u drained=%u shared_avail=%u shared_used=%u local_avail=%u->%u local_used=%u->%u\n",
		kind ? kind : "unknown", obj_id, reason ? reason : "unknown",
		vq_id, drained, shared_avail_before, shared_used_before,
		local_avail_before, vq->last_avail,
		local_used_before, vq->last_used);
	rte_vhost_vring_call(dev->vid, vq_id);
}

static void
vrdma_flush_qp_vqs(struct vrdma_dev *dev, const struct vrdma_qp *qp,
		   const char *reason)
{
	if (!dev || !qp)
		return;

	if (qp->sq_vq < VRDMA_MAX_VQS)
		vrdma_flush_vq(dev, qp->sq_vq, "sq", qp->qpn, reason);
	if (qp->rq_vq < VRDMA_MAX_VQS)
		vrdma_flush_vq(dev, qp->rq_vq, "rq", qp->qpn, reason);
}

static void
vrdma_qp_release(struct vrdma_dev *dev, uint32_t qpn, const char *reason,
		 unsigned flags)
{
	struct vrdma_qp *qp;
	uint32_t aborted;
	int drained_fabric = 0;
	int drain_round;

	if (!dev || qpn >= VRDMA_MAX_QP)
		return;
	qp = dev->qps[qpn];
	if (!qp)
		return;

	if (flags & VRDMA_QP_REL_PRE_DRAIN) {
		for (drain_round = 0; drain_round < 8; drain_round++) {
			int n = vrdma_fabric_poll();

			if (n <= 0)
				break;
			drained_fabric += n;
		}
		if (drained_fabric > 0) {
			RTE_LOG(INFO, VRDMA_CTRL,
				"QP_RELEASE pre-drain qpn=%u reason=%s fabric_msgs=%d rounds=%d\n",
				qpn, reason ? reason : "unknown",
				drained_fabric, drain_round);
		}
	}

	RTE_LOG(INFO, VRDMA_CTRL,
		"QP_RELEASE reason=%s qpn=%u inst=%llu send_cqn=%u recv_cqn=%u sq_vq=%u rq_vq=%u state=%u pre_drain=%u flush=%u\n",
		reason ? reason : "unknown", qpn,
		(unsigned long long)qp->instance_id,
		qp->send_cqn, qp->recv_cqn, qp->sq_vq, qp->rq_vq,
		qp->attr.qp_state,
		(flags & VRDMA_QP_REL_PRE_DRAIN) ? 1U : 0U,
		(flags & VRDMA_QP_REL_FLUSH_VQS) ? 1U : 0U);

	aborted = vrdma_data_abort_qp_reqs(dev, qpn, qp->instance_id);
	if (aborted) {
		RTE_LOG(INFO, VRDMA_CTRL,
			"QP_RELEASE pending reqs removed: qpn=%u inst=%llu count=%u\n",
			qpn, (unsigned long long)qp->instance_id, aborted);
	}
	vrdma_data_abort_remote_send_pending(dev, qpn, 1);

	vrdma_disable_qp_vqs(dev, qp);
	if (flags & VRDMA_QP_REL_FLUSH_VQS)
		vrdma_flush_qp_vqs(dev, qp, reason);

	vrdma_fabric_unregister_qp(qpn);
	vrdma_data_invalidate_remote_target_cache(qpn);
	if (qp->is_srq && qp->srq_handle < VRDMA_MAX_SRQ &&
	    dev->srqs[qp->srq_handle] &&
	    dev->srqs[qp->srq_handle]->qp_refcnt > 0) {
		dev->srqs[qp->srq_handle]->qp_refcnt--;
		RTE_LOG(INFO, VRDMA_CTRL,
			"QP_RELEASE unbinds SRQ qpn=%u srqn=%u remaining_refcnt=%u\n",
			qpn, qp->srq_handle,
			dev->srqs[qp->srq_handle]->qp_refcnt);
	}
	rte_free(qp->rq_ring.entries);
	rte_free(qp);
	dev->qps[qpn] = NULL;
	dev->qp_active_mask &= ~(1U << qpn);
}

static void
vrdma_gc_qp(struct vrdma_dev *dev, uint32_t qpn, const char *reason)
{
	vrdma_qp_release(dev, qpn, reason, 0);
}

static void
vrdma_refresh_qp_vq_base(struct vrdma_dev *dev, struct vrdma_qp *qp,
			 uint16_t vq_id, const char *kind,
			 const char *reason)
{
	struct vrdma_vq *vq;
	uint16_t shared_avail;
	uint16_t shared_used;
	uint16_t old_last_avail;
	uint16_t old_last_used;
	uint16_t shared_out = 0;
	uint16_t local_out = 0;
	uint16_t guest_gap = 0;
	uint16_t local_from_used = 0;
	bool rollback;
	bool invalid;

	if (!dev || !qp || vq_id >= VRDMA_MAX_VQS)
		return;

	if (vrdma_dev_sync_vring_base(dev, vq_id, true) != 0)
		return;
	vq = &dev->vqs[vq_id];
	if (!vq->vring.avail || !vq->vring.used)
		return;
	old_last_avail = vq->last_avail;
	old_last_used = vq->last_used;
	shared_avail = rte_le_to_cpu_16(vq->vring.avail->idx);
	shared_used = rte_le_to_cpu_16(vq->vring.used->idx);

	/*
	 * SQ/RQ vrings are reused across repeated userspace QP lifetimes inside
	 * one VM boot. In that case the shared avail/used indices keep advancing,
	 * while libvhost's vring base can still report 0/0 for a newly created
	 * QP object. Resetting the backend cursors from that stale base loses the
	 * returned SQ/RQ descriptors and eventually exhausts the guest free list.
	 * Only resync when the shared indices roll backwards within one queue
	 * depth, which indicates a real queue reinitialization rather than a
	 * normal 16-bit wrap.
	 */
	vrdma_vq_refresh_cursors(vq, &rollback, &invalid, &shared_out, &local_out,
			       &guest_gap, &local_from_used);
	RTE_LOG(INFO, VRDMA_CTRL,
		"QP_VQ_REFRESH qpn=%u kind=%s reason=%s vq=%u shared_avail=%u shared_used=%u local_avail=%u->%u local_used=%u->%u shared_out=%u local_out=%u guest_gap=%u local_from_used=%u rollback=%u invalid=%u desc=%p\n",
		qp->qpn, kind ? kind : "unknown", reason ? reason : "unknown",
		vq_id, shared_avail, shared_used,
		old_last_avail, vq->last_avail,
		old_last_used, vq->last_used,
		shared_out, local_out, guest_gap, local_from_used,
		rollback ? 1 : 0, invalid ? 1 : 0, (void *)vq->vring.desc);
}

static void
vrdma_refresh_qp_vqs(struct vrdma_dev *dev, struct vrdma_qp *qp,
		     const char *reason)
{
	if (!dev || !qp)
		return;

	vrdma_refresh_qp_vq_base(dev, qp, qp->sq_vq, "sq", reason);
	vrdma_refresh_qp_vq_base(dev, qp, qp->rq_vq, "rq", reason);

	vrdma_refresh_cq_vq(dev, qp->send_cqn, reason);
	if (qp->recv_cqn != qp->send_cqn)
		vrdma_refresh_cq_vq(dev, qp->recv_cqn, reason);
}

static int
vrdma_handle_query_port(struct vrdma_dev *dev __rte_unused, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_port_attr *attr = cd->out_buf;
	uint32_t path_mtu = vrdma_fabric_get_path_mtu();

	if (!attr || cd->out_len < sizeof(*attr))
		return VRDMA_CTRL_ERR;

	memset(attr, 0, sizeof(*attr));
	attr->state = 4;
	attr->max_mtu = path_mtu;
	attr->active_mtu = path_mtu;
	attr->phys_mtu = path_mtu;
	attr->gid_tbl_len = VRDMA_MAX_GID;
	attr->port_cap_flags = 0;
	attr->max_msg_sz = 0x100000;
	attr->pkey_tbl_len = 1;
	attr->active_width = 1;
	attr->active_speed = 1;
	attr->phys_state = 5;
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_create_cq(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_cmd_create_cq *cmd = cd->in_buf;
	struct vrdma_rsp_create_cq *rsp = cd->out_buf;
	struct vrdma_cq *cq;
	int cqn;

	if (!cmd || !rsp)
		return VRDMA_CTRL_ERR;

	cqn = vrdma_alloc_id((void **)dev->cqs, VRDMA_MAX_CQ);
	if (cqn < 0)
		return VRDMA_CTRL_ERR;

	cq = rte_zmalloc("vrdma_cq", sizeof(*cq), 0);
	if (!cq)
		return VRDMA_CTRL_ERR;

	cq->cqn = cqn;
	cq->num_cqe = cmd->cqe;
	cq->vq_id = VRDMA_CQ_VQ_BASE + cqn;
	cq->is_user = cd->out_len > VRDMA_CREATE_CQ_CORE_OUTLEN;
	cq->notify_armed = false;
	dev->cqs[cqn] = cq;
	vrdma_refresh_cq_vq(dev, cqn, "create_cq");

	rsp->cqn = cqn;
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_destroy_cq(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_cmd_destroy_cq *cmd = cd->in_buf;
	uint32_t cqn;

	if (!cmd)
		return VRDMA_CTRL_ERR;
	cqn = cmd->cqn;
	if (cqn >= VRDMA_MAX_CQ || !dev->cqs[cqn])
		return VRDMA_CTRL_ERR;
	/*
	 * Do NOT flush CQ vring on destroy. CQ buffers are completion slots;
	 * forcing them to used without a real CQE can surface bogus wr_id=0
	 * completions in the next userspace run.
	 */
	if (dev->cqs[cqn]->vq_id < VRDMA_MAX_VQS)
		dev->vqs[dev->cqs[cqn]->vq_id].enabled = false;
	RTE_LOG(INFO, VRDMA_CTRL,
		"DESTROY_CQ cqn=%u vq=%u\n", cqn, dev->cqs[cqn]->vq_id);
	rte_free(dev->cqs[cqn]);
	dev->cqs[cqn] = NULL;
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_create_pd(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_rsp_create_pd *rsp = cd->out_buf;
	struct vrdma_pd *pd;
	int pdn;

	if (!rsp)
		return VRDMA_CTRL_ERR;
	pdn = vrdma_alloc_id((void **)dev->pds, VRDMA_MAX_PD);
	if (pdn < 0)
		return VRDMA_CTRL_ERR;
	pd = rte_zmalloc("vrdma_pd", sizeof(*pd), 0);
	if (!pd)
		return VRDMA_CTRL_ERR;
	pd->pdn = pdn;
	dev->pds[pdn] = pd;
	rsp->pdn = pdn;
	RTE_LOG(INFO, VRDMA_CTRL, "CREATE_PD ok pdn=%d out_len=%u\n",
		pdn, cd->out_len);
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_destroy_pd(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_cmd_destroy_pd *cmd = cd->in_buf;
	uint32_t pdn;

	if (!cmd)
		return VRDMA_CTRL_ERR;
	pdn = cmd->pdn;
	if (pdn >= VRDMA_MAX_PD || !dev->pds[pdn])
		return VRDMA_CTRL_ERR;
	rte_free(dev->pds[pdn]);
	dev->pds[pdn] = NULL;
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_create_qp(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_cmd_create_qp *cmd = cd->in_buf;
	struct vrdma_rsp_create_qp *rsp = cd->out_buf;
	struct vrdma_qp *qp;
	int qpn;

	if (!cmd || !rsp)
		return VRDMA_CTRL_ERR;
	qpn = vrdma_alloc_id((void **)dev->qps, VRDMA_MAX_QP);
	if (qpn < 0)
		return VRDMA_CTRL_ERR;

	/*
	 * SRQ binding (appended fields). Older guests send a shorter
	 * CREATE_QP without is_srq/srq_handle; treat that as a private RQ.
	 */
	if (cd->in_len >= sizeof(*cmd) && cmd->is_srq) {
		struct vrdma_srq *srq;

		if (cmd->srq_handle >= VRDMA_MAX_SRQ ||
		    !dev->srqs[cmd->srq_handle]) {
			RTE_LOG(INFO, VRDMA_CTRL,
				"CREATE_QP rejects unknown srq_handle=%u\n",
				cmd->srq_handle);
			return VRDMA_CTRL_ERR;
		}
		srq = dev->srqs[cmd->srq_handle];
		(void)srq;
	}

	qp = rte_zmalloc("vrdma_qp", sizeof(*qp), 0);
	if (!qp)
		return VRDMA_CTRL_ERR;
	qp->qpn = qpn;
	qp->instance_id = vrdma_qp_instance_next++;
	if (vrdma_qp_instance_next == 0)
		vrdma_qp_instance_next = 1;
	qp->type = cmd->qp_type;
	qp->sq_sig_type = cmd->sq_sig_type;
	qp->send_cqn = cmd->send_cqn;
	qp->recv_cqn = cmd->recv_cqn;
	if (cd->in_len >= sizeof(*cmd) && cmd->is_srq) {
		qp->is_srq = 1;
		qp->srq_handle = cmd->srq_handle;
		dev->srqs[cmd->srq_handle]->qp_refcnt++;
	}
	qp->sq_vq = vrdma_qp_sq_vq_id((uint32_t)qpn, &dev->cfg);
	qp->rq_vq = vrdma_qp_rq_vq_id((uint32_t)qpn, &dev->cfg);
	qp->is_user = cd->out_len > VRDMA_CREATE_QP_CORE_OUTLEN;
	qp->abi = VRDMA_QP_ABI_UNKNOWN;
	qp->attr.cap.max_send_wr = cmd->max_send_wr;
	qp->attr.cap.max_recv_wr = cmd->max_recv_wr;
	qp->attr.cap.max_send_sge = cmd->max_send_sge;
	qp->attr.cap.max_recv_sge = cmd->max_recv_sge;
	qp->attr.cap.max_inline_data = cmd->max_inline_data;
	if (cmd->max_recv_wr == 0)
		qp->rq_ring.size = 1;
	else
		qp->rq_ring.size = cmd->max_recv_wr;
	qp->rq_ring.entries = rte_zmalloc("vrdma_rq_ring",
					  qp->rq_ring.size * sizeof(struct vrdma_rq_entry), 0);
	if (!qp->rq_ring.entries) {
		rte_free(qp);
		return VRDMA_CTRL_ERR;
	}
	qp->rq_ring.head = 0;
	qp->rq_ring.tail = 0;
	qp->rq_ring.count = 0;
	dev->qps[qpn] = qp;
	dev->qp_active_mask |= 1U << qpn;
	vrdma_refresh_qp_vqs(dev, qp, "create_qp");
	RTE_LOG(INFO, VRDMA_CTRL,
		"CREATE_QP qpn=%u inst=%llu type=%u send_cqn=%u recv_cqn=%u sq_vq=%u rq_vq=%u max_send_wr=%u max_recv_wr=%u max_send_sge=%u max_recv_sge=%u is_srq=%u srq_handle=%u\n",
		qp->qpn, (unsigned long long)qp->instance_id, qp->type,
		qp->send_cqn, qp->recv_cqn,
		qp->sq_vq, qp->rq_vq, qp->attr.cap.max_send_wr,
		qp->attr.cap.max_recv_wr, qp->attr.cap.max_send_sge,
		qp->attr.cap.max_recv_sge, qp->is_srq, qp->srq_handle);
	vrdma_fabric_register_qp(dev, qpn);

	rsp->qpn = qpn;
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_destroy_qp(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_cmd_destroy_qp *cmd = cd->in_buf;
	uint32_t qpn;

	if (!cmd)
		return VRDMA_CTRL_ERR;
	qpn = cmd->qpn;
	if (qpn >= VRDMA_MAX_QP || !dev->qps[qpn])
		return VRDMA_CTRL_ERR;

	vrdma_qp_release(dev, qpn, "destroy_qp",
			 VRDMA_QP_REL_PRE_DRAIN | VRDMA_QP_REL_FLUSH_VQS);
	return VRDMA_CTRL_OK;
}

static void
vrdma_qp_reset_rq_ring(struct vrdma_qp *qp)
{
	if (!qp || !qp->rq_ring.entries || qp->rq_ring.size == 0)
		return;

	memset(qp->rq_ring.entries, 0,
	       qp->rq_ring.size * sizeof(struct vrdma_rq_entry));
	qp->rq_ring.head = 0;
	qp->rq_ring.tail = 0;
	qp->rq_ring.count = 0;
}

static void
vrdma_fixup_shifted_grh_dgid(struct vrdma_global_route *grh)
{
	uint8_t fixed[16];

	if (!grh)
		return;
	/*
	 * Some guests/userspace stacks pass GRH with flow_label placed before
	 * dgid. If we decode with dgid-first layout, dgid appears as:
	 *   0000:0000:fe80:...:<first 12 bytes of true gid>
	 * Rebuild the true dgid using flow_label tail bytes.
	 */
	if (grh->dgid[0] || grh->dgid[1] || grh->dgid[2] || grh->dgid[3])
		return;
	if (grh->dgid[4] != 0xfe || grh->dgid[5] != 0x80)
		return;

	memcpy(fixed, &grh->dgid[4], 12);
	memcpy(&fixed[12], &grh->flow_label, 4);
	if (fixed[0] == 0xfe && fixed[1] == 0x80) {
		memcpy(grh->dgid, fixed, sizeof(grh->dgid));
		grh->flow_label = 0;
	}
}

static void
vrdma_normalize_gid_bytes(uint8_t gid[16])
{
	struct vrdma_global_route grh = {0};

	if (!gid)
		return;

	memcpy(grh.dgid, gid, sizeof(grh.dgid));
	memcpy(&grh.flow_label, &gid[12], sizeof(grh.flow_label));
	vrdma_fixup_shifted_grh_dgid(&grh);
	memcpy(gid, grh.dgid, sizeof(grh.dgid));
}

static void
vrdma_republish_local_gids(struct vrdma_dev *dev)
{
	int backend_id;
	uint32_t i;

	if (!dev)
		return;
	backend_id = vrdma_fabric_get_backend_id();
	if (backend_id < 0)
		return;

	for (i = 0; i < VRDMA_MAX_GID; i++) {
		if (!dev->gids[i].valid)
			continue;
		vrdma_fabric_register_gid(backend_id, dev->gids[i].gid,
					  sizeof(dev->gids[i].gid));
	}
}

/*
 * Validate a requested QP state transition against the state tracked in
 * qp->attr.qp_state.  Keep the table permissive for the states the v15
 * backend actually drives (RESET/INIT/RTR/RTS, plus ERR and the RC
 * SQD/SQE states), but reject the illegal shortcuts -- notably INIT->RTS
 * for RC/UC.
 */
static bool
vrdma_qp_state_transition_ok(const struct vrdma_qp *qp, uint32_t new_state)
{
	uint32_t cur_state;

	if (!qp || new_state > VRDMA_QPS_ERR)
		return false;
	cur_state = qp->attr.qp_state;
	if (new_state == cur_state)
		return true;
	if (new_state == VRDMA_QPS_ERR || new_state == VRDMA_QPS_RESET)
		return true;

	switch (cur_state) {
	case VRDMA_QPS_RESET:
		return new_state == VRDMA_QPS_INIT;
	case VRDMA_QPS_INIT:
		if (qp->type == VRDMA_QPT_UD)
			return new_state == VRDMA_QPS_RTS;
		return new_state == VRDMA_QPS_RTR;
	case VRDMA_QPS_RTR:
		return new_state == VRDMA_QPS_RTS;
	case VRDMA_QPS_RTS:
		return new_state == VRDMA_QPS_SQD ||
		       new_state == VRDMA_QPS_SQE;
	case VRDMA_QPS_SQD:
		return new_state == VRDMA_QPS_RTS ||
		       new_state == VRDMA_QPS_SQE;
	case VRDMA_QPS_SQE:
		return new_state == VRDMA_QPS_RTS;
	default:
		return false;
	}
}

static int
vrdma_handle_modify_qp(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	/* Keep in sync with enum ibv_qp_attr_mask in libibverbs/verbs.h. */
#define VRDMA_QP_ATTR_STATE              (1U << 0)
#define VRDMA_QP_ATTR_CUR_STATE          (1U << 1)
#define VRDMA_QP_ATTR_EN_SQD_ASYNC_NOTIFY (1U << 2)
#define VRDMA_QP_ATTR_ACCESS_FLAGS       (1U << 3)
#define VRDMA_QP_ATTR_PKEY_INDEX         (1U << 4)
#define VRDMA_QP_ATTR_PORT               (1U << 5)
#define VRDMA_QP_ATTR_QKEY               (1U << 6)
#define VRDMA_QP_ATTR_AV                 (1U << 7)
#define VRDMA_QP_ATTR_PATH_MTU           (1U << 8)
#define VRDMA_QP_ATTR_TIMEOUT            (1U << 9)
#define VRDMA_QP_ATTR_RETRY_CNT          (1U << 10)
#define VRDMA_QP_ATTR_RNR_RETRY          (1U << 11)
#define VRDMA_QP_ATTR_RQ_PSN             (1U << 12)
#define VRDMA_QP_ATTR_MAX_QP_RD_ATOMIC   (1U << 13)
#define VRDMA_QP_ATTR_ALT_PATH           (1U << 14)
#define VRDMA_QP_ATTR_MIN_RNR_TIMER      (1U << 15)
#define VRDMA_QP_ATTR_SQ_PSN             (1U << 16)
#define VRDMA_QP_ATTR_MAX_DEST_RD_ATOMIC (1U << 17)
#define VRDMA_QP_ATTR_PATH_MIG_STATE     (1U << 18)
#define VRDMA_QP_ATTR_CAP                (1U << 19)
#define VRDMA_QP_ATTR_DEST_QPN           (1U << 20)
#define VRDMA_QP_ATTR_RATE_LIMIT         (1U << 25)
#define VRDMA_QP_ATTR_MERGE(mask, field) \
	do { \
		if (!(cmd->attr_mask & (mask))) \
			new_attr.field = qp->attr.field; \
	} while (0)
	struct vrdma_cmd_modify_qp *cmd = cd->in_buf;
	struct vrdma_rsp_modify_qp *rsp = cd->out_buf;
	struct vrdma_qp *qp;
	struct vrdma_qp_attr new_attr;
	uint32_t new_state;

	if (!cmd || !rsp)
		return VRDMA_CTRL_ERR;
	if (cmd->qpn >= VRDMA_MAX_QP)
		return VRDMA_CTRL_ERR;
	qp = dev->qps[cmd->qpn];
	if (!qp)
		return VRDMA_CTRL_ERR;

	new_attr = cmd->attrs;

	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_STATE, qp_state);
	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_CUR_STATE, cur_qp_state);
	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_PATH_MTU, path_mtu);
	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_PATH_MIG_STATE, path_mig_state);
	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_QKEY, qkey);
	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_RQ_PSN, rq_psn);
	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_SQ_PSN, sq_psn);
	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_DEST_QPN, dest_qp_num);
	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_ACCESS_FLAGS, qp_access_flags);
	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_PKEY_INDEX, pkey_index);
	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_EN_SQD_ASYNC_NOTIFY, en_sqd_async_notify);
	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_MAX_QP_RD_ATOMIC, max_rd_atomic);
	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_MAX_DEST_RD_ATOMIC, max_dest_rd_atomic);
	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_MIN_RNR_TIMER, min_rnr_timer);
	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_PORT, port_num);
	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_TIMEOUT, timeout);
	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_RETRY_CNT, retry_cnt);
	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_RNR_RETRY, rnr_retry);
	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_RATE_LIMIT, rate_limit);
	VRDMA_QP_ATTR_MERGE(VRDMA_QP_ATTR_CAP, cap);
	if (!(cmd->attr_mask & VRDMA_QP_ATTR_ALT_PATH)) {
		new_attr.alt_pkey_index = qp->attr.alt_pkey_index;
		new_attr.alt_port_num = qp->attr.alt_port_num;
		new_attr.alt_timeout = qp->attr.alt_timeout;
		new_attr.alt_ah_attr = qp->attr.alt_ah_attr;
	}
	if (!(cmd->attr_mask & VRDMA_QP_ATTR_AV))
		new_attr.ah_attr = qp->attr.ah_attr;
	else
		vrdma_fixup_shifted_grh_dgid(&new_attr.ah_attr.grh);
	if (cmd->attr_mask & VRDMA_QP_ATTR_ALT_PATH)
		vrdma_fixup_shifted_grh_dgid(&new_attr.alt_ah_attr.grh);

	new_state = new_attr.qp_state;
	if ((cmd->attr_mask & VRDMA_QP_ATTR_STATE) &&
	    !vrdma_qp_state_transition_ok(qp, new_state)) {
		RTE_LOG(WARNING, VRDMA_CTRL,
			"MODIFY_QP reject qpn=%u type=%u state %u->%u\n",
			qp->qpn, qp->type, qp->attr.qp_state, new_state);
		return VRDMA_CTRL_ERR;
	}
	if ((cmd->attr_mask & VRDMA_QP_ATTR_STATE) &&
	    (new_state == VRDMA_QPS_RESET || new_state == VRDMA_QPS_INIT)) {
		if (new_state == VRDMA_QPS_RESET)
			vrdma_flush_qp_vqs(dev, qp, "modify_qp_reset");
		else
			RTE_LOG(INFO, VRDMA_CTRL,
				"MODIFY_QP INIT skip_vq_flush qpn=%u sq_vq=%u rq_vq=%u\n",
				qp->qpn, qp->sq_vq, qp->rq_vq);
		vrdma_qp_reset_rq_ring(qp);
		qp->abi = VRDMA_QP_ABI_UNKNOWN;
		vrdma_refresh_qp_vqs(dev, qp,
				     new_state == VRDMA_QPS_RESET ?
				     "modify_qp_reset" : "modify_qp_init");
	}

	memcpy(&qp->attr, &new_attr, sizeof(qp->attr));
	if ((cmd->attr_mask & VRDMA_QP_ATTR_STATE) &&
	    qp->attr.qp_state >= VRDMA_QPS_RTR) {
		vrdma_fabric_register_qp(dev, cmd->qpn);
		vrdma_republish_local_gids(dev);
	}
	rsp->qpn = cmd->qpn;
#undef VRDMA_QP_ATTR_MERGE
#undef VRDMA_QP_ATTR_STATE
#undef VRDMA_QP_ATTR_CUR_STATE
#undef VRDMA_QP_ATTR_EN_SQD_ASYNC_NOTIFY
#undef VRDMA_QP_ATTR_ACCESS_FLAGS
#undef VRDMA_QP_ATTR_PKEY_INDEX
#undef VRDMA_QP_ATTR_PORT
#undef VRDMA_QP_ATTR_QKEY
#undef VRDMA_QP_ATTR_AV
#undef VRDMA_QP_ATTR_PATH_MTU
#undef VRDMA_QP_ATTR_TIMEOUT
#undef VRDMA_QP_ATTR_RETRY_CNT
#undef VRDMA_QP_ATTR_RNR_RETRY
#undef VRDMA_QP_ATTR_RQ_PSN
#undef VRDMA_QP_ATTR_MAX_QP_RD_ATOMIC
#undef VRDMA_QP_ATTR_ALT_PATH
#undef VRDMA_QP_ATTR_MIN_RNR_TIMER
#undef VRDMA_QP_ATTR_SQ_PSN
#undef VRDMA_QP_ATTR_MAX_DEST_RD_ATOMIC
#undef VRDMA_QP_ATTR_PATH_MIG_STATE
#undef VRDMA_QP_ATTR_CAP
#undef VRDMA_QP_ATTR_DEST_QPN
#undef VRDMA_QP_ATTR_RATE_LIMIT
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_query_qp(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_cmd_query_qp *cmd = cd->in_buf;
	struct vrdma_rsp_query_qp *rsp = cd->out_buf;
	struct vrdma_qp *qp;

	if (!cmd || !rsp)
		return VRDMA_CTRL_ERR;
	if (cmd->qpn >= VRDMA_MAX_QP)
		return VRDMA_CTRL_ERR;
	qp = dev->qps[cmd->qpn];
	if (!qp)
		return VRDMA_CTRL_ERR;
	memcpy(&rsp->attr, &qp->attr, sizeof(rsp->attr));
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_get_dma_mr(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_cmd_get_dma_mr *cmd = cd->in_buf;
	struct vrdma_rsp_get_dma_mr *rsp = cd->out_buf;
	struct vrdma_mr *mr;
	int mrn;

	if (!rsp || !cmd)
		return VRDMA_CTRL_ERR;
	mrn = vrdma_alloc_id((void **)dev->mrs, VRDMA_MAX_MR);
	if (mrn < 0)
		return VRDMA_CTRL_ERR;
	mr = rte_zmalloc("vrdma_mr", sizeof(*mr), 0);
	if (!mr)
		return VRDMA_CTRL_ERR;
	vrdma_mr_init_keys(mr, (uint32_t)mrn);
	mr->access_flags = cmd->access_flags;
	mr->is_dma = true;
	dev->mrs[mrn] = mr;
	vrdma_fabric_register_mr(vrdma_fabric_get_backend_id(), mr);
	rsp->mrn = mrn;
	rsp->lkey = mr->lkey;
	rsp->rkey = mr->rkey;
	return VRDMA_CTRL_OK;
}

static int
vrdma_copy_pages(struct vrdma_dev *dev, uint64_t pages_gpa,
		 uint32_t npages, uint64_t **pages_out)
{
	uint64_t len = npages * sizeof(uint64_t);
	void *src = vrdma_gpa_to_hva(dev, pages_gpa, &len);

	if (!src || len < npages * sizeof(uint64_t))
		return -1;

	*pages_out = rte_malloc("vrdma_pages", npages * sizeof(uint64_t), 0);
	if (!*pages_out)
		return -1;
	memcpy(*pages_out, src, npages * sizeof(uint64_t));
	return 0;
}

static int
vrdma_handle_create_mr(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_cmd_create_mr *cmd = cd->in_buf;
	struct vrdma_rsp_create_mr *rsp = cd->out_buf;
	struct vrdma_mr *mr;
	int mrn;

	if (!cmd || !rsp)
		return VRDMA_CTRL_ERR;
	mrn = vrdma_alloc_id((void **)dev->mrs, VRDMA_MAX_MR);
	if (mrn < 0)
		return VRDMA_CTRL_ERR;
	mr = rte_zmalloc("vrdma_mr", sizeof(*mr), 0);
	if (!mr)
		return VRDMA_CTRL_ERR;
	vrdma_mr_init_keys(mr, (uint32_t)mrn);
	mr->access_flags = cmd->access_flags;
	dev->mrs[mrn] = mr;
	rsp->mrn = mrn;
	rsp->lkey = mr->lkey;
	rsp->rkey = mr->rkey;
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_map_mr_sg(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_cmd_map_mr_sg *cmd = cd->in_buf;
	struct vrdma_rsp_map_mr_sg *rsp = cd->out_buf;
	struct vrdma_mr *mr;

	if (!cmd || !rsp)
		return VRDMA_CTRL_ERR;
	if (cmd->mrn >= VRDMA_MAX_MR)
		return VRDMA_CTRL_ERR;
	mr = dev->mrs[cmd->mrn];
	if (!mr)
		return VRDMA_CTRL_ERR;

	if (mr->pages) {
		rte_free(mr->pages);
		mr->pages = NULL;
	}
	if (vrdma_copy_pages(dev, cmd->pages, cmd->npages, &mr->pages) != 0)
		return VRDMA_CTRL_ERR;
	mr->npages = cmd->npages;
	mr->iova = cmd->start;
	mr->length = cmd->length;
	vrdma_mr_refresh_local_hint(dev, mr);

	rsp->npages = cmd->npages;
	vrdma_fabric_register_mr(vrdma_fabric_get_backend_id(), mr);
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_reg_user_mr(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_cmd_reg_user_mr *cmd = cd->in_buf;
	struct vrdma_rsp_reg_user_mr *rsp = cd->out_buf;
	struct vrdma_mr *mr;
	int mrn;

	if (!cmd || !rsp)
		return VRDMA_CTRL_ERR;
	mrn = vrdma_alloc_id((void **)dev->mrs, VRDMA_MAX_MR);
	if (mrn < 0)
		return VRDMA_CTRL_ERR;
	mr = rte_zmalloc("vrdma_mr", sizeof(*mr), 0);
	if (!mr)
		return VRDMA_CTRL_ERR;
	vrdma_mr_init_keys(mr, (uint32_t)mrn);
	mr->access_flags = cmd->access_flags;
	mr->iova = cmd->virt_addr;
	mr->length = cmd->length;
	mr->npages = cmd->npages;
	if (vrdma_copy_pages(dev, cmd->pages, cmd->npages, &mr->pages) != 0) {
		rte_free(mr);
		return VRDMA_CTRL_ERR;
	}
	vrdma_mr_refresh_local_hint(dev, mr);
	dev->mrs[mrn] = mr;
	vrdma_fabric_register_mr(vrdma_fabric_get_backend_id(), mr);
	rsp->mrn = mrn;
	rsp->lkey = mr->lkey;
	rsp->rkey = mr->rkey;
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_dereg_mr(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_cmd_dereg_mr *cmd = cd->in_buf;
	struct vrdma_mr *mr;

	if (!cmd)
		return VRDMA_CTRL_ERR;
	if (cmd->mrn >= VRDMA_MAX_MR)
		return VRDMA_CTRL_ERR;
	mr = dev->mrs[cmd->mrn];
	if (!mr)
		return VRDMA_CTRL_ERR;
	vrdma_fabric_unregister_mr(vrdma_fabric_get_backend_id(), mr->rkey);
	rte_free(mr->pages);
	rte_free(mr);
	dev->mrs[cmd->mrn] = NULL;
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_add_gid(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_cmd_add_gid *cmd = cd->in_buf;
	int backend_id;
	uint8_t normalized_gid[16];
	char gid_buf[40];

	if (!cmd || !dev)
		return VRDMA_CTRL_ERR;
	if (cmd->index >= VRDMA_MAX_GID)
		return VRDMA_CTRL_ERR;

	memcpy(normalized_gid, cmd->gid, sizeof(normalized_gid));
	vrdma_normalize_gid_bytes(normalized_gid);
	memcpy(dev->gids[cmd->index].gid, normalized_gid, sizeof(normalized_gid));
	dev->gids[cmd->index].valid = true;
	vrdma_format_gid(normalized_gid, gid_buf, sizeof(gid_buf));
	RTE_LOG(INFO, VRDMA_CTRL,
		"ADD_GID: vid=%d if=%s index=%u gid_type=%u port=%u gid=%s\n",
		dev->vid, dev->ifname, cmd->index, cmd->gid_type,
		cmd->port_num, gid_buf);

	backend_id = vrdma_fabric_get_backend_id();
	if (backend_id >= 0)
		vrdma_fabric_register_gid(backend_id, normalized_gid,
					  sizeof(normalized_gid));
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_del_gid(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_cmd_del_gid *cmd = cd->in_buf;
	int backend_id;
	char gid_buf[40];

	if (!cmd || !dev)
		return VRDMA_CTRL_ERR;
	if (cmd->index >= VRDMA_MAX_GID)
		return VRDMA_CTRL_ERR;
	if (!dev->gids[cmd->index].valid)
		return VRDMA_CTRL_OK;
	vrdma_format_gid(dev->gids[cmd->index].gid, gid_buf, sizeof(gid_buf));
	RTE_LOG(INFO, VRDMA_CTRL,
		"DEL_GID: vid=%d if=%s index=%u port=%u gid=%s\n",
		dev->vid, dev->ifname, cmd->index, cmd->port_num, gid_buf);

	backend_id = vrdma_fabric_get_backend_id();
	if (backend_id >= 0)
		vrdma_fabric_unregister_gid(backend_id, dev->gids[cmd->index].gid,
					    sizeof(dev->gids[cmd->index].gid));
	memset(dev->gids[cmd->index].gid, 0, sizeof(dev->gids[cmd->index].gid));
	dev->gids[cmd->index].valid = false;
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_query_pkey(struct vrdma_dev *dev __rte_unused, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_rsp_query_pkey *rsp = cd->out_buf;

	if (!rsp)
		return VRDMA_CTRL_ERR;
	rsp->pkey = 0xffff;
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_req_notify_cq(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_cmd_req_notify *cmd = cd->in_buf;
	struct vrdma_rsp_req_notify *rsp = cd->out_buf;
	uint32_t cqn;

	if (!dev || !cmd || !rsp)
		return VRDMA_CTRL_ERR;
	cqn = cmd->cqn;
	if (cqn >= VRDMA_MAX_CQ || !dev->cqs[cqn])
		return VRDMA_CTRL_ERR;
	dev->cqs[cqn]->notify_armed = true;
	rsp->missed = 0;
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_create_srq(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_cmd_create_srq *cmd = cd->in_buf;
	struct vrdma_rsp_create_srq *rsp = cd->out_buf;
	struct vrdma_srq *srq;
	uint32_t ring_size;
	int srqn;

	if (!cmd || !rsp)
		return VRDMA_CTRL_ERR;
	if (cmd->pdn >= VRDMA_MAX_PD || !dev->pds[cmd->pdn])
		return VRDMA_CTRL_ERR;
	if (cmd->max_wr == 0 || cmd->max_sge == 0 ||
	    cmd->max_sge > VRDMA_MAX_SGE)
		return VRDMA_CTRL_ERR;

	srqn = vrdma_alloc_id((void **)dev->srqs, VRDMA_MAX_SRQ);
	if (srqn < 0)
		return VRDMA_CTRL_ERR;

	srq = rte_zmalloc("vrdma_srq", sizeof(*srq), 0);
	if (!srq)
		return VRDMA_CTRL_ERR;
	ring_size = cmd->max_wr;
	srq->ring.entries = rte_zmalloc("vrdma_srq_ring",
					ring_size *
					sizeof(struct vrdma_rq_entry), 0);
	if (!srq->ring.entries) {
		rte_free(srq);
		return VRDMA_CTRL_ERR;
	}
	srq->srqn = srqn;
	srq->pdn = cmd->pdn;
	srq->max_wr = cmd->max_wr;
	srq->max_sge = cmd->max_sge;
	srq->srq_limit = cmd->srq_limit;
	srq->ring.size = ring_size;
	dev->srqs[srqn] = srq;
	RTE_LOG(INFO, VRDMA_CTRL,
		"CREATE_SRQ ok srqn=%d pdn=%u max_wr=%u max_sge=%u srq_limit=%u\n",
		srqn, srq->pdn, srq->max_wr, srq->max_sge, srq->srq_limit);
	rsp->srqn = srqn;
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_modify_srq(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_cmd_modify_srq *cmd = cd->in_buf;
	struct vrdma_rsp_modify_srq *rsp = cd->out_buf;
	struct vrdma_srq *srq;

	if (!cmd || !rsp)
		return VRDMA_CTRL_ERR;
	if (cmd->attr_mask & ~(VRDMA_SRQ_ATTR_MAX_WR | VRDMA_SRQ_ATTR_LIMIT))
		return VRDMA_CTRL_ERR;
	if (cmd->srqn >= VRDMA_MAX_SRQ || !dev->srqs[cmd->srqn])
		return VRDMA_CTRL_ERR;
	srq = dev->srqs[cmd->srqn];

	if (cmd->attr_mask & VRDMA_SRQ_ATTR_MAX_WR) {
		if (cmd->max_wr == 0 || cmd->max_wr > 65536)
			return VRDMA_CTRL_ERR;
		if (cmd->max_wr != srq->max_wr) {
			struct vrdma_rq_entry *entries;

			/* Resizing with posted buffers would lose data. */
			if (srq->ring.count != 0)
				return VRDMA_CTRL_ERR;
			entries = rte_zmalloc("vrdma_srq_ring",
					      cmd->max_wr *
					      sizeof(struct vrdma_rq_entry), 0);
			if (!entries)
				return VRDMA_CTRL_ERR;
			rte_free(srq->ring.entries);
			srq->ring.entries = entries;
			srq->ring.size = cmd->max_wr;
			srq->ring.head = 0;
			srq->ring.tail = 0;
			srq->max_wr = cmd->max_wr;
		}
	}
	/* Arm the IBV_SRQ_LIMIT threshold. */
	if (cmd->attr_mask & VRDMA_SRQ_ATTR_LIMIT)
		srq->srq_limit = cmd->srq_limit;

	RTE_LOG(INFO, VRDMA_CTRL,
		"MODIFY_SRQ ok srqn=%u mask=0x%x max_wr=%u srq_limit=%u\n",
		srq->srqn, cmd->attr_mask, srq->max_wr, srq->srq_limit);
	rsp->srqn = srq->srqn;
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_query_srq(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_cmd_query_srq *cmd = cd->in_buf;
	struct vrdma_rsp_query_srq *rsp = cd->out_buf;
	struct vrdma_srq *srq;

	if (!cmd || !rsp)
		return VRDMA_CTRL_ERR;
	if (cmd->srqn >= VRDMA_MAX_SRQ || !dev->srqs[cmd->srqn])
		return VRDMA_CTRL_ERR;
	srq = dev->srqs[cmd->srqn];
	rsp->max_wr = srq->max_wr;
	rsp->max_sge = srq->max_sge;
	rsp->srq_limit = srq->srq_limit;
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_destroy_srq(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_cmd_destroy_srq *cmd = cd->in_buf;
	struct vrdma_srq *srq;

	if (!cmd)
		return VRDMA_CTRL_ERR;
	if (cmd->srqn >= VRDMA_MAX_SRQ || !dev->srqs[cmd->srqn])
		return VRDMA_CTRL_ERR;
	srq = dev->srqs[cmd->srqn];
	if (srq->qp_refcnt > 0) {
		RTE_LOG(INFO, VRDMA_CTRL,
			"DESTROY_SRQ busy srqn=%u qp_refcnt=%u\n",
			srq->srqn, srq->qp_refcnt);
		return VRDMA_CTRL_ERR;
	}
	RTE_LOG(INFO, VRDMA_CTRL,
		"DESTROY_SRQ srqn=%u limit_hits=%llu\n",
		srq->srqn, (unsigned long long)srq->limit_hits);
	rte_free(srq->ring.entries);
	rte_free(srq);
	dev->srqs[cmd->srqn] = NULL;
	return VRDMA_CTRL_OK;
}

static int
vrdma_handle_post_srq_recv(struct vrdma_dev *dev, struct vrdma_ctrl_desc *cd)
{
	struct vrdma_cmd_post_srq_recv *hdr = cd->in_buf;
	struct vrdma_srq *srq;
	struct vrdma_rq_entry ent;
	const struct vrdma_sge *sge;
	uint32_t i;
	uint64_t expect_len;

	if (!hdr)
		return VRDMA_CTRL_ERR;
	if (cd->in_len < sizeof(*hdr))
		return VRDMA_CTRL_ERR;
	if (hdr->srqn >= VRDMA_MAX_SRQ || !dev->srqs[hdr->srqn])
		return VRDMA_CTRL_ERR;
	srq = dev->srqs[hdr->srqn];
	if (hdr->num_sge == 0 || hdr->num_sge > srq->max_sge ||
	    hdr->num_sge > VRDMA_MAX_SGE)
		return VRDMA_CTRL_ERR;
	expect_len = sizeof(*hdr) +
		     (uint64_t)hdr->num_sge * sizeof(struct vrdma_sge);
	if (cd->in_len < expect_len)
		return VRDMA_CTRL_ERR;

	memset(&ent, 0, sizeof(ent));
	ent.wr_id = hdr->wr_id;
	ent.num_sge = hdr->num_sge;
	sge = (const struct vrdma_sge *)((const uint8_t *)hdr + sizeof(*hdr));
	for (i = 0; i < hdr->num_sge; i++) {
		if (sge[i].length == 0)
			return VRDMA_CTRL_ERR;
		ent.sge[i].addr = sge[i].addr;
		ent.sge[i].length = sge[i].length;
		ent.sge[i].lkey = sge[i].lkey;
		ent.total_len += sge[i].length;
	}
	ent.iovcnt = 0;

	if (vrdma_rq_ring_push(&srq->ring, &ent) != 0) {
		RTE_LOG(INFO, VRDMA_CTRL,
			"POST_SRQ_RECV ring full srqn=%u count=%u\n",
			srq->srqn, srq->ring.count);
		return VRDMA_CTRL_ERR;
	}
	return VRDMA_CTRL_OK;
}

static bool
vrdma_ctrl_vq_lazy_enable(struct vrdma_dev *dev)
{
	struct vrdma_vq *vq;

	if (!dev)
		return false;
	if (!dev->running || dev->shutting_down)
		return false;

	vq = &dev->vqs[VRDMA_CTRL_VQ_ID];
	if (vrdma_dev_update_vring(dev, VRDMA_CTRL_VQ_ID) != 0)
		return false;
	if (!vq->vring.desc || !vq->vring.avail || !vq->vring.used)
		return false;
	if (vrdma_dev_sync_vring_base(dev, VRDMA_CTRL_VQ_ID, true) != 0)
		return false;
	vq->enabled = true;
	rte_vhost_enable_guest_notification(dev->vid, VRDMA_CTRL_VQ_ID, 0);
	vrdma_refresh_ctrl_vq(dev, "lazy_enable");
	return true;
}

int vrdma_ctrl_process(struct vrdma_dev *dev)
{
	struct vrdma_vq *vq;
	const char *gc_reason;
	int processed = 0;

	if (!dev)
		return 0;
	if (!dev->running || dev->shutting_down)
		return 0;
	gc_reason = vrdma_orphan_gc_reason(dev);
	if (gc_reason) {
		vrdma_gc_orphan_resources(dev, gc_reason);
		vrdma_orphan_gc_reschedule(dev);
	}
	vq = &dev->vqs[VRDMA_CTRL_VQ_ID];
	if (!vq->enabled) {
		/*
		 * Some frontends may not trigger vring_state_changed early enough.
		 * Try a lazy sync for control queue so QUERY_PORT can progress.
		 */
		if (!vrdma_ctrl_vq_lazy_enable(dev)) {
			RTE_LOG(ERR, VRDMA_CTRL,
				"CTRL queue not ready: vid=%d desc=%p avail=%p used=%p size=%u\n",
				dev->vid, (void *)vq->vring.desc, (void *)vq->vring.avail,
				(void *)vq->vring.used, vq->vring.size);
			return 0;
		}
	}

	if (vrdma_ctrl_should_refresh(dev, vq))
		vrdma_refresh_ctrl_vq(dev, "process");

	while (vrdma_vq_has_avail(vq)) {
		struct vrdma_ctrl_desc cd;
		uint16_t desc_id = 0;
		int status = VRDMA_CTRL_ERR;

		if (vrdma_ctrl_parse(dev, vq, &desc_id, &cd) != 0) {
			RTE_LOG(ERR, VRDMA_CTRL,
				"CTRL RX parse failed desc_id=%u avail=%u used=%u status_ptr=%p\n",
				desc_id, vq->last_avail, vq->last_used, cd.status);
			if (cd.status)
				*cd.status = (uint8_t)status;
			vrdma_vq_push_used(vq, desc_id, 0);
			processed++;
			continue;
		}

		RTE_LOG(INFO, VRDMA_CTRL,
			"CTRL RX cmd=%s(%u) desc_id=%u in_len=%u out_len=%u status_ptr=%p out_buf=%p\n",
			vrdma_ctrl_cmd_name(cd.cmd), cd.cmd, desc_id,
			cd.in_len, cd.out_len, (void *)cd.status, cd.out_buf);

		switch (cd.cmd) {
		case VRDMA_CMD_QUERY_PORT:
			status = vrdma_handle_query_port(dev, &cd);
			break;
		case VRDMA_CMD_CREATE_CQ:
			status = vrdma_handle_create_cq(dev, &cd);
			break;
		case VRDMA_CMD_DESTROY_CQ:
			status = vrdma_handle_destroy_cq(dev, &cd);
			break;
		case VRDMA_CMD_CREATE_PD:
			status = vrdma_handle_create_pd(dev, &cd);
			break;
		case VRDMA_CMD_DESTROY_PD:
			status = vrdma_handle_destroy_pd(dev, &cd);
			break;
		case VRDMA_CMD_CREATE_QP:
			status = vrdma_handle_create_qp(dev, &cd);
			break;
		case VRDMA_CMD_DESTROY_QP:
			status = vrdma_handle_destroy_qp(dev, &cd);
			break;
		case VRDMA_CMD_MODIFY_QP:
			status = vrdma_handle_modify_qp(dev, &cd);
			break;
		case VRDMA_CMD_QUERY_QP:
			status = vrdma_handle_query_qp(dev, &cd);
			break;
		case VRDMA_CMD_GET_DMA_MR:
			status = vrdma_handle_get_dma_mr(dev, &cd);
			break;
		case VRDMA_CMD_CREATE_MR:
			status = vrdma_handle_create_mr(dev, &cd);
			break;
		case VRDMA_CMD_MAP_MR_SG:
			status = vrdma_handle_map_mr_sg(dev, &cd);
			break;
		case VRDMA_CMD_REG_USER_MR:
			status = vrdma_handle_reg_user_mr(dev, &cd);
			break;
		case VRDMA_CMD_DEREG_MR:
			status = vrdma_handle_dereg_mr(dev, &cd);
			break;
		case VRDMA_CMD_ADD_GID:
			status = vrdma_handle_add_gid(dev, &cd);
			break;
		case VRDMA_CMD_DEL_GID:
			status = vrdma_handle_del_gid(dev, &cd);
			break;
		case VRDMA_CMD_QUERY_PKEY:
			status = vrdma_handle_query_pkey(dev, &cd);
			break;
		case VRDMA_CMD_REQ_NOTIFY_CQ:
			status = vrdma_handle_req_notify_cq(dev, &cd);
			break;
		case VRDMA_CMD_CREATE_SRQ:
			status = vrdma_handle_create_srq(dev, &cd);
			break;
		case VRDMA_CMD_MODIFY_SRQ:
			status = vrdma_handle_modify_srq(dev, &cd);
			break;
		case VRDMA_CMD_QUERY_SRQ:
			status = vrdma_handle_query_srq(dev, &cd);
			break;
		case VRDMA_CMD_DESTROY_SRQ:
			status = vrdma_handle_destroy_srq(dev, &cd);
			break;
		case VRDMA_CMD_POST_SRQ_RECV:
			status = vrdma_handle_post_srq_recv(dev, &cd);
			break;
		default:
			status = VRDMA_CTRL_ERR;
			break;
		}

		if (cd.status)
			*cd.status = (uint8_t)status;
		/*
		 * Ensure command response/status writes reach guest memory before
		 * the used entry exposes completion of this control descriptor.
		 */
		rte_smp_wmb();
		RTE_LOG(INFO, VRDMA_CTRL,
			"CTRL TX cmd=%s(%u) desc_id=%u status=%d\n",
			vrdma_ctrl_cmd_name(cd.cmd), cd.cmd, desc_id, status);
		vrdma_vq_push_used(vq, desc_id, 0);
		processed++;
	}

	if (processed)
		rte_vhost_vring_call(dev->vid, VRDMA_CTRL_VQ_ID);
	if (processed && dev->vid >= 0 && dev->vid < RTE_MAX_VHOST_DEVICE)
		ctrl_refresh_idle_count[dev->vid] = 0;
	return processed;
}
