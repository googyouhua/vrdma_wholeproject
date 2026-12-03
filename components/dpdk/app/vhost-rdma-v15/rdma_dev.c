/* SPDX-License-Identifier: BSD-3-Clause */

#include "rdma_common.h"

#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>

#include <rte_log.h>
#include <rte_malloc.h>

RTE_LOG_REGISTER_SUFFIX(vrdma_dev_logtype, vrdma_dev, INFO);
#define RTE_LOGTYPE_VRDMA_DEV vrdma_dev_logtype

static struct vrdma_dev *vrdma_devs[RTE_MAX_VHOST_DEVICE];
static struct vrdma_dev *vrdma_active_devs[RTE_MAX_VHOST_DEVICE];
static uint32_t vrdma_active_dev_count;

struct vrdma_dev *vrdma_dev_get(int vid)
{
	if (vid < 0 || vid >= RTE_MAX_VHOST_DEVICE)
		return NULL;
	return vrdma_devs[vid];
}

uint32_t vrdma_dev_active_count(void)
{
	return vrdma_active_dev_count;
}

struct vrdma_dev *vrdma_dev_active_get(uint32_t idx)
{
	if (idx >= vrdma_active_dev_count)
		return NULL;
	return vrdma_active_devs[idx];
}

int vrdma_dev_add(int vid, const char *ifname)
{
	struct vrdma_dev *dev;

	if (vid < 0 || vid >= RTE_MAX_VHOST_DEVICE)
		return -1;
	if (vrdma_devs[vid])
		return -1;

	dev = rte_zmalloc("vrdma_dev", sizeof(*dev), 0);
	if (!dev)
		return -1;
	dev->vid = vid;
	memset(dev->local_mem.fds, 0xff, sizeof(dev->local_mem.fds));
	snprintf(dev->ifname, sizeof(dev->ifname), "%s", ifname ? ifname : "vrdma");
	if (vrdma_vdpa_get_default_config())
		memcpy(&dev->cfg, vrdma_vdpa_get_default_config(),
		       sizeof(dev->cfg));
	else
		vrdma_fill_default_config(&dev->cfg);

	vrdma_devs[vid] = dev;
	vrdma_active_devs[vrdma_active_dev_count++] = dev;
	return 0;
}

void vrdma_dev_remove(int vid)
{
	struct vrdma_dev *dev = vrdma_dev_get(vid);
	int i;

	if (!dev)
		return;
	for (i = 0; i < VRDMA_MAX_QP; i++) {
		if (dev->qps[i]) {
			rte_free(dev->qps[i]->rq_ring.entries);
			rte_free(dev->qps[i]);
			dev->qps[i] = NULL;
		}
	}
	for (i = 0; i < VRDMA_MAX_CQ; i++) {
		if (dev->cqs[i]) {
			rte_free(dev->cqs[i]);
			dev->cqs[i] = NULL;
		}
	}
	for (i = 0; i < VRDMA_MAX_PD; i++) {
		if (dev->pds[i]) {
			rte_free(dev->pds[i]);
			dev->pds[i] = NULL;
		}
	}
	for (i = 0; i < VRDMA_MAX_SRQ; i++) {
		if (dev->srqs[i]) {
			rte_free(dev->srqs[i]->ring.entries);
			rte_free(dev->srqs[i]);
			dev->srqs[i] = NULL;
		}
	}
	for (i = 0; i < VRDMA_MAX_MR; i++) {
		if (dev->mrs[i]) {
			rte_free(dev->mrs[i]->pages);
			rte_free(dev->mrs[i]);
			dev->mrs[i] = NULL;
		}
	}
	for (i = 0; i < dev->local_mem.nregions; i++) {
		if (dev->local_mem.fds[i] >= 0) {
			close(dev->local_mem.fds[i]);
			dev->local_mem.fds[i] = -1;
		}
	}
	if (dev->mem)
		free(dev->mem);

	vrdma_devs[vid] = NULL;
	for (i = 0; i < (int)vrdma_active_dev_count; i++) {
		if (vrdma_active_devs[i] != dev)
			continue;
		vrdma_active_dev_count--;
		if ((uint32_t)i != vrdma_active_dev_count)
			vrdma_active_devs[i] =
				vrdma_active_devs[vrdma_active_dev_count];
		vrdma_active_devs[vrdma_active_dev_count] = NULL;
		break;
	}
	rte_free(dev);
}

int vrdma_dev_update_vring(struct vrdma_dev *dev, uint16_t qid)
{
	int ret;

	if (!dev || qid >= VRDMA_MAX_VQS)
		return -1;
	if (!dev->running || dev->shutting_down)
		return -1;
	ret = rte_vhost_get_vhost_vring(dev->vid, qid, &dev->vqs[qid].vring);
	return ret;
}

int vrdma_dev_sync_vring_base(struct vrdma_dev *dev, uint16_t qid, bool enable)
{
	struct vrdma_vq *vq;
	struct vring_desc *old_desc;
	struct vring_avail *old_avail;
	struct vring_used *old_used;
	uint16_t old_last_avail;
	uint16_t old_last_used;
	bool remapped;

	if (!dev || qid >= VRDMA_MAX_VQS)
		return -1;
	if (!dev->running || dev->shutting_down)
		return -1;
	vq = &dev->vqs[qid];
	old_desc = vq->vring.desc;
	old_avail = vq->vring.avail;
	old_used = vq->vring.used;
	old_last_avail = vq->last_avail;
	old_last_used = vq->last_used;
	if (vrdma_dev_update_vring(dev, qid) != 0)
		return -1;

	if (!vq->vring.desc || !vq->vring.avail || !vq->vring.used)
		return -1;
	remapped = old_desc != vq->vring.desc ||
		   old_avail != vq->vring.avail ||
		   old_used != vq->vring.used;
	/*
	 * The RDMA backend consumes vrings directly instead of using libvhost's
	 * enqueue/dequeue helpers, so libvhost's last_avail/last_used are not
	 * authoritative once the queue is live. However, when a queue is first
	 * enabled or re-mapped to a new backing vring, the local cursors must be
	 * re-synced to libvhost's base to avoid consuming stale descriptors from
	 * the previous queue incarnation. Do not reset cursors merely because the
	 * queue was temporarily disabled: QP/CQ teardown can reuse the same vring
	 * and the local cursors remain authoritative in that case.
	 */
	if (enable) {
		vrdma_vq_sync_cursors_on_remap(dev, qid, vq, remapped,
					       old_last_avail, old_last_used);
		vq->enabled = true;
	}
	return 0;
}
