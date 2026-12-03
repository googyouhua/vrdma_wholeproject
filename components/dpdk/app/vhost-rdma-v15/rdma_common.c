/* SPDX-License-Identifier: BSD-3-Clause */

#include "rdma_common.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>

#include <rte_log.h>
#include <rte_malloc.h>
#include <rte_vhost.h>
#include <rte_cycles.h>
#include <rte_spinlock.h>

RTE_LOG_REGISTER_SUFFIX(vrdma_logtype, vrdma, INFO);
#define RTE_LOGTYPE_VRDMA vrdma_logtype

static enum vrdma_runtime_mode g_vrdma_runtime_mode =
	VRDMA_RUNTIME_MODE_V15;

const char *
vrdma_runtime_mode_name(enum vrdma_runtime_mode mode)
{
	switch (mode) {
	case VRDMA_RUNTIME_MODE_HYBRID:
		return "hybrid";
	case VRDMA_RUNTIME_MODE_V2:
		return "v2";
	case VRDMA_RUNTIME_MODE_V15:
	default:
		return "v15";
	}
}

int
vrdma_runtime_parse_mode(const char *name, enum vrdma_runtime_mode *mode)
{
	if (!name || !mode)
		return -EINVAL;

	if (strcasecmp(name, "v15") == 0 ||
	    strcasecmp(name, "v1.5") == 0 ||
	    strcasecmp(name, "v1") == 0 ||
	    strcasecmp(name, "stable") == 0) {
		*mode = VRDMA_RUNTIME_MODE_V15;
		return 0;
	}

	if (strcasecmp(name, "hybrid") == 0) {
		*mode = VRDMA_RUNTIME_MODE_HYBRID;
		return 0;
	}

	if (strcasecmp(name, "v2") == 0 ||
	    strcasecmp(name, "experimental") == 0) {
		*mode = VRDMA_RUNTIME_MODE_V2;
		return 0;
	}

	return -EINVAL;
}

void
vrdma_runtime_set_mode(enum vrdma_runtime_mode mode)
{
	g_vrdma_runtime_mode = mode;
}

enum vrdma_runtime_mode
vrdma_runtime_get_mode(void)
{
	return g_vrdma_runtime_mode;
}

bool
vrdma_runtime_is_hybrid(void)
{
	return vrdma_runtime_get_mode() == VRDMA_RUNTIME_MODE_HYBRID;
}

bool
vrdma_runtime_is_v2(void)
{
	enum vrdma_runtime_mode mode = vrdma_runtime_get_mode();

	return mode == VRDMA_RUNTIME_MODE_V2 ||
	       mode == VRDMA_RUNTIME_MODE_HYBRID;
}

void vrdma_mr_refresh_local_hint(struct vrdma_dev *dev, struct vrdma_mr *mr)
{
	uint64_t first_gpa;
	uint64_t len;
	void *hva;
	uint32_t i;

	if (!mr)
		return;

	mr->flat_hva = NULL;
	mr->flat_gpa = 0;
	mr->flat_len = 0;
	mr->flat_contig = false;
	mr->dma_cache_hva = NULL;
	mr->dma_cache_gpa = 0;
	mr->dma_cache_len = 0;
	mr->dma_cache_valid = false;

	if (!dev || mr->is_dma || !mr->pages || mr->npages == 0 || mr->length == 0)
		return;

	first_gpa = mr->pages[0];
	for (i = 1; i < mr->npages; i++) {
		if (mr->pages[i] != first_gpa + ((uint64_t)i * VRDMA_PAGE_SIZE))
			return;
	}

	len = mr->length;
	hva = vrdma_mem_to_hva(&dev->local_mem, first_gpa, &len);
	if (!hva || len < mr->length)
		return;

	mr->flat_hva = hva;
	mr->flat_gpa = first_gpa;
	mr->flat_len = mr->length;
	mr->flat_contig = true;
}

static uint32_t
vrdma_default_num_data_queues(void)
{
	const char *env = getenv("VRDMA_NUM_DATA_QUEUES");
	char *end = NULL;
	unsigned long val;

	if (!env || env[0] == '\0')
		return VRDMA_CFG_LEGACY_DATA_QUEUES;

	val = strtoul(env, &end, 0);
	if (end == env || (end && *end != '\0'))
		return VRDMA_CFG_LEGACY_DATA_QUEUES;
	if (val > VRDMA_MAX_QP)
		val = VRDMA_MAX_QP;
	return (uint32_t)val;
}

void vrdma_fill_default_config(struct virtio_rdma_config *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->phys_port_cnt = rte_cpu_to_le_32(1);
	cfg->sys_image_guid = rte_cpu_to_le_64(0x0102030405060708ULL);
	cfg->vendor_id = rte_cpu_to_le_32(0x1AF4);
	cfg->vendor_part_id = rte_cpu_to_le_32(0x0001);
	cfg->hw_ver = rte_cpu_to_le_32(1);
	cfg->max_mr_size = rte_cpu_to_le_64((uint64_t)1 << 40);
	cfg->page_size_cap = rte_cpu_to_le_64(VRDMA_PAGE_SIZE);
	/*
	 * max_qp/max_cq are backend slot counts, not the user-visible
	 * capacity.  Slot 0 is reserved for the ib_core MAD GSI QP and its
	 * CQ, which every IB verbs device creates at registration; the
	 * guest driver advertises (slots - 1) so all reported resources are
	 * creatable from userspace.
	 */
	cfg->max_qp = rte_cpu_to_le_32(VRDMA_MAX_QP);
	cfg->max_qp_wr = rte_cpu_to_le_32(512);
	cfg->device_cap_flags = rte_cpu_to_le_64(0);
	cfg->max_send_sge = rte_cpu_to_le_32(16);
	cfg->max_recv_sge = rte_cpu_to_le_32(16);
	cfg->max_sge_rd = rte_cpu_to_le_32(16);
	cfg->max_cq = rte_cpu_to_le_32(VRDMA_MAX_CQ);
	cfg->max_cqe = rte_cpu_to_le_32(512);
	cfg->max_mr = rte_cpu_to_le_32(VRDMA_MAX_MR);
	cfg->max_pd = rte_cpu_to_le_32(VRDMA_MAX_PD);
	cfg->max_qp_rd_atom = rte_cpu_to_le_32(16);
	cfg->max_res_rd_atom = rte_cpu_to_le_32(16);
	cfg->max_qp_init_rd_atom = rte_cpu_to_le_32(16);
	cfg->atomic_cap = rte_cpu_to_le_32(VRDMA_ATOMIC_GLOB);
	cfg->max_mw = rte_cpu_to_le_32(0);
	cfg->max_mcast_grp = rte_cpu_to_le_32(0);
	cfg->max_mcast_qp_attach = rte_cpu_to_le_32(0);
	cfg->max_total_mcast_qp_attach = rte_cpu_to_le_32(0);
	cfg->max_ah = rte_cpu_to_le_32(VRDMA_MAX_AH);
	cfg->max_fast_reg_page_list_len = rte_cpu_to_le_32(0);
	cfg->max_pi_fast_reg_page_list_len = rte_cpu_to_le_32(0);
	cfg->max_pkeys = rte_cpu_to_le_16(1);
	cfg->local_ca_ack_delay = 0;
	/* 0 keeps legacy per-QP VQ pairs; set VRDMA_NUM_DATA_QUEUES=2 for the multi-VQ experiment. */
	*(uint32_t *)&cfg->reserved[VRDMA_CFG_NUM_DATA_QUEUES_OFF] =
		rte_cpu_to_le_32(vrdma_default_num_data_queues());
	/* SRQ software-emulation caps (0 = unpublished -> guest defaults). */
	*(uint32_t *)&cfg->reserved[VRDMA_CFG_SRQ_MAX_SRQ_OFF] =
		rte_cpu_to_le_32(VRDMA_MAX_SRQ);
	*(uint32_t *)&cfg->reserved[VRDMA_CFG_SRQ_MAX_WR_OFF] =
		rte_cpu_to_le_32(512);
	*(uint32_t *)&cfg->reserved[VRDMA_CFG_SRQ_MAX_SGE_OFF] =
		rte_cpu_to_le_32(16);
}

static struct vrdma_data_worker_cfg ml_workers[VRDMA_MAX_DATA_WORKERS];
static unsigned int ml_num_workers;
static rte_spinlock_t data_state_lock = RTE_SPINLOCK_INITIALIZER;

bool
vrdma_multi_lcore_enabled(void)
{
	return ml_num_workers > 0;
}

unsigned int
vrdma_multi_lcore_num_workers(void)
{
	return ml_num_workers;
}

const struct vrdma_data_worker_cfg *
vrdma_multi_lcore_worker(unsigned int worker_id)
{
	if (worker_id >= ml_num_workers)
		return NULL;
	return &ml_workers[worker_id];
}

void
vrdma_multi_lcore_configure(unsigned int num_workers,
			    const struct vrdma_data_worker_cfg *workers)
{
	unsigned int i;

	ml_num_workers = RTE_MIN(num_workers, (unsigned int)VRDMA_MAX_DATA_WORKERS);
	memset(ml_workers, 0, sizeof(ml_workers));
	if (!workers)
		return;
	for (i = 0; i < ml_num_workers; i++)
		ml_workers[i] = workers[i];
}

void
vrdma_multi_lcore_worker_add_work(unsigned int worker_id, uint64_t units)
{
	if (worker_id >= ml_num_workers)
		return;
	ml_workers[worker_id].work_units += units;
}

int
vrdma_fabric_dispatch_qpn(uint32_t qpn, unsigned int *worker_id)
{
	unsigned int i;

	if (!worker_id)
		return -EINVAL;

	if (ml_num_workers <= 1) {
		*worker_id = 0;
		return 0;
	}

	for (i = 0; i < ml_num_workers; i++) {
		if (qpn < 32 && (ml_workers[i].qp_mask & (1U << qpn))) {
			*worker_id = i;
			return 0;
		}
	}

	*worker_id = qpn % ml_num_workers;
	return 0;
}

void
vrdma_data_state_lock(void)
{
	rte_spinlock_lock(&data_state_lock);
}

void
vrdma_data_state_unlock(void)
{
	rte_spinlock_unlock(&data_state_lock);
}

void vrdma_log_config(struct vrdma_dev *dev)
{
	RTE_LOG(INFO, VRDMA,
		"vrdma vid=%d max_qp=%u max_cq=%u max_qp_wr=%u num_data_queues=%u total_vqs=%u\n",
		dev->vid,
		rte_le_to_cpu_32(dev->cfg.max_qp),
		rte_le_to_cpu_32(dev->cfg.max_cq),
		rte_le_to_cpu_32(dev->cfg.max_qp_wr),
		vrdma_cfg_num_data_queues(&dev->cfg),
		vrdma_cfg_total_vqs(&dev->cfg));
}

void *vrdma_gpa_to_hva(struct vrdma_dev *dev, uint64_t gpa, uint64_t *len)
{
	uint64_t local_len = len ? *len : 0;
	uint64_t raw_hva;
	uint64_t req_len = len ? *len : 0;

	if (!dev)
		return NULL;

	if (dev->local_mem.nregions > 0) {
		void *hva = vrdma_mem_to_hva(&dev->local_mem, gpa, &local_len);

		if (hva) {
			if (len)
				*len = local_len;
			return hva;
		}
	}

	if (!dev->mem)
		return NULL;
	raw_hva = rte_vhost_va_from_guest_pa(dev->mem, gpa, len);
	if (!raw_hva) {
		RTE_LOG(WARNING, VRDMA,
			"vid %d gpa_to_hva miss gpa=0x%llx len=0x%llx\n",
			dev->vid, (unsigned long long)gpa,
			(unsigned long long)req_len);
		return NULL;
	}
	return (void *)(uintptr_t)raw_hva;
}

void *vrdma_mem_to_hva(const struct vrdma_mem_table *mem, uint64_t gpa,
		       uint64_t *len)
{
	uint32_t i;

	if (!mem)
		return NULL;
	for (i = 0; i < (uint32_t)mem->nregions; i++) {
		const struct vrdma_mem_region *r = &mem->regions[i];
		if (gpa < r->gpa || gpa >= r->gpa + r->size)
			continue;
		if (!r->hva)
			return NULL;
		if (len && *len > r->gpa + r->size - gpa)
			*len = r->gpa + r->size - gpa;
		return (uint8_t *)r->hva + (gpa - r->gpa);
	}
	return NULL;
}

void *vrdma_mr_dma_map_hva(struct vrdma_dev *dev, struct vrdma_mr *mr,
			   uint64_t addr, uint32_t max_len,
			   uint32_t *chunk_len)
{
	uint64_t len64 = max_len;
	void *hva;

	if (chunk_len)
		*chunk_len = 0;
	if (!dev || !mr || !mr->is_dma || max_len == 0)
		return NULL;

	if (mr->dma_cache_valid && mr->dma_cache_hva &&
	    addr >= mr->dma_cache_gpa &&
	    addr < mr->dma_cache_gpa + mr->dma_cache_len) {
		uint64_t off = addr - mr->dma_cache_gpa;
		uint64_t avail = mr->dma_cache_len - off;

		if (avail > max_len)
			avail = max_len;
		if (chunk_len)
			*chunk_len = (uint32_t)avail;
		return (uint8_t *)mr->dma_cache_hva + off;
	}

	hva = vrdma_gpa_to_hva(dev, addr, &len64);
	if (!hva || len64 == 0) {
		mr->dma_cache_valid = false;
		return NULL;
	}
	if (len64 > max_len)
		len64 = max_len;

	mr->dma_cache_hva = hva;
	mr->dma_cache_gpa = addr;
	mr->dma_cache_len = len64;
	mr->dma_cache_valid = true;
	if (chunk_len)
		*chunk_len = (uint32_t)len64;
	return hva;
}

void *vrdma_mr_to_hva(struct vrdma_dev *dev, struct vrdma_mr *mr,
		      uint64_t addr, uint32_t length)
{
	uint64_t offset;
	uint64_t page_idx;
	uint64_t page_off;
	uint64_t gpa;
	uint64_t len = length;
	void *hva;

	if (!mr)
		return NULL;

	if (mr->is_dma) {
		uint32_t chunk_len = 0;

		hva = vrdma_mr_dma_map_hva(dev, mr, addr, length, &chunk_len);
		return hva && chunk_len >= length ? hva : NULL;
	}

	if (addr < mr->iova || addr + length > mr->iova + mr->length)
		return NULL;

	if (mr->flat_contig && mr->flat_hva) {
		offset = addr - mr->iova;
		if (offset + length > mr->flat_len)
			return NULL;
		return (uint8_t *)mr->flat_hva + offset;
	}

	offset = addr - mr->iova;
	page_idx = offset >> VRDMA_PAGE_SHIFT;
	page_off = offset & (VRDMA_PAGE_SIZE - 1);
	if (page_idx >= mr->npages)
		return NULL;
	gpa = mr->pages[page_idx] + page_off;
	hva = vrdma_gpa_to_hva(dev, gpa, &len);
	return hva && len >= length ? hva : NULL;
}

void
vrdma_format_gid(const uint8_t *gid, char *buf, size_t buf_len)
{
	if (!gid) {
		snprintf(buf, buf_len, "none");
		return;
	}

	snprintf(buf, buf_len,
		 "%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x",
		 gid[0], gid[1], gid[2], gid[3], gid[4], gid[5], gid[6], gid[7],
		 gid[8], gid[9], gid[10], gid[11], gid[12], gid[13], gid[14],
		 gid[15]);
}

bool
vrdma_env_enabled(const char *name)
{
	const char *env = getenv(name);

	return env && !strcmp(env, "1");
}

bool
vrdma_env_flag_cached(const char *name, int *cache)
{
	if (*cache != -1)
		return *cache != 0;

	*cache = vrdma_env_enabled(name) ? 1 : 0;
	return *cache != 0;
}

bool
vrdma_profile_enabled(void)
{
	static int cached = -1;
	const char *env;
	bool enabled;

	if (cached != -1)
		return cached != 0;

	env = getenv("VRDMA_PROFILE");
	enabled = env && !strcmp(env, "1");
	cached = enabled ? 1 : 0;
	RTE_LOG(WARNING, VRDMA,
		"profile config VRDMA_PROFILE=%s enabled=%u interval=%llu\n",
		env ? env : "(null)",
		enabled ? 1U : 0U,
		(unsigned long long)vrdma_profile_interval());
	return enabled;
}

uint64_t
vrdma_profile_interval(void)
{
	static uint64_t cached;
	const char *env;
	char *end = NULL;
	unsigned long long val;

	if (cached)
		return cached;

	env = getenv("VRDMA_PROFILE_INTERVAL");
	if (!env || env[0] == '\0') {
		cached = 4096;
		return cached;
	}

	val = strtoull(env, &end, 0);
	if (end == env || val == 0)
		val = 4096;
	cached = (uint64_t)val;
	return cached;
}

uint64_t
vrdma_profile_tsc(void)
{
	return vrdma_profile_enabled() ? rte_get_timer_cycles() : 0;
}

bool
vrdma_env_default_on(const char *name, int *cache)
{
	const char *env;

	if (*cache != -1)
		return *cache != 0;

	env = getenv(name);
	*cache = (!env || strcmp(env, "0") != 0) ? 1 : 0;
	return *cache != 0;
}

void
vrdma_mr_init_keys(struct vrdma_mr *mr, uint32_t mrn)
{
	if (!mr)
		return;

	mr->mrn = mrn;
	mr->lkey = 0x1000 + mrn;
	mr->rkey = 0x2000 + mrn;
}

uint64_t
vrdma_get_host_features(void)
{
	return (1ULL << VIRTIO_F_VERSION_1) |
	       (1ULL << VIRTIO_RING_F_INDIRECT_DESC) |
	       (1ULL << VIRTIO_RING_F_EVENT_IDX) |
	       (1ULL << VIRTIO_F_NOTIFY_ON_EMPTY) |
	       (1ULL << VHOST_USER_F_PROTOCOL_FEATURES) |
	       /* VIRTIO_F_RING_RESET (bit 40): accepted for QEMU 8.2 +
	        * Linux 6.16 guests that negotiate it; undefined in
	        * DPDK 23.11 headers. */
	       (1ULL << 40);
}

uint64_t
vrdma_get_protocol_features(void)
{
	return (1ULL << VHOST_USER_PROTOCOL_F_CONFIG) |
	       (1ULL << VHOST_USER_PROTOCOL_F_MQ);
}

bool
vrdma_vq_has_avail(const struct vrdma_vq *vq)
{
	uint16_t avail_idx;

	if (!vq || !vq->vring.avail || !vq->vring.used || !vq->vring.desc)
		return false;

	avail_idx = rte_le_to_cpu_16(vq->vring.avail->idx);
	return vq->last_avail != avail_idx;
}

uint16_t
vrdma_vq_next_avail(struct vrdma_vq *vq)
{
	uint16_t idx;
	uint16_t desc_id;

	if (vq->vring.size == 0)
		return 0;

	idx = vq->last_avail % vq->vring.size;
	rte_smp_rmb();
	desc_id = rte_le_to_cpu_16(vq->vring.avail->ring[idx]);
	vq->last_avail++;
	return desc_id;
}

void
vrdma_vq_push_used_defer(struct vrdma_vq *vq, uint16_t desc_id, uint32_t len)
{
	uint16_t used_idx;

	if (!vq || vq->vring.size == 0)
		return;

	used_idx = vq->last_used % vq->vring.size;
	vq->vring.used->ring[used_idx].id = rte_cpu_to_le_32(desc_id);
	vq->vring.used->ring[used_idx].len = rte_cpu_to_le_32(len);
	vq->last_used++;
}

void
vrdma_vq_publish_used(struct vrdma_vq *vq)
{
	if (!vq || vq->vring.size == 0)
		return;

	rte_smp_wmb();
	vq->vring.used->idx = rte_cpu_to_le_16(vq->last_used);
}

void
vrdma_vq_push_used(struct vrdma_vq *vq, uint16_t desc_id, uint32_t len)
{
	vrdma_vq_push_used_defer(vq, desc_id, len);
	vrdma_vq_publish_used(vq);
}

int
vrdma_desc_chain(struct vrdma_dev *dev, struct vrdma_vq *vq,
		 uint16_t desc_id, struct vring_desc **chain,
		 int max_chain)
{
	struct vring_desc *desc = vq->vring.desc;
	int count = 0;
	struct vring_desc *d;

	d = &desc[desc_id];
	if (d->flags & rte_cpu_to_le_16(VRING_DESC_F_INDIRECT)) {
		uint64_t addr = rte_le_to_cpu_64(d->addr);
		uint64_t len = rte_le_to_cpu_32(d->len);
		struct vring_desc *indirect = vrdma_gpa_to_hva(dev, addr, &len);

		if (!indirect)
			return 0;
		desc = indirect;
		desc_id = 0;
	}

	while (count < max_chain) {
		d = &desc[desc_id];
		chain[count++] = d;
		if (!(d->flags & rte_cpu_to_le_16(VRING_DESC_F_NEXT)))
			break;
		desc_id = rte_le_to_cpu_16(d->next);
	}

	return count;
}

void *
vrdma_map_desc(struct vrdma_dev *dev, struct vring_desc *d, uint32_t *len)
{
	uint64_t addr = rte_le_to_cpu_64(d->addr);
	uint64_t l = rte_le_to_cpu_32(d->len);

	if (len)
		*len = (uint32_t)l;
	return vrdma_gpa_to_hva(dev, addr, &l);
}

void
vrdma_vq_sync_cursors_on_remap(struct vrdma_dev *dev, uint16_t qid,
			       struct vrdma_vq *vq, bool remapped,
			       uint16_t old_last_avail, uint16_t old_last_used)
{
	uint16_t base_avail;
	uint16_t base_used;
	uint16_t shared_avail;
	uint16_t shared_used;
	uint16_t sync_avail;
	uint16_t sync_used;

	if (!dev || !vq || !remapped)
		return;
	if (!dev->running || dev->shutting_down)
		return;

	if (rte_vhost_get_vring_base(dev->vid, qid, &base_avail, &base_used) != 0)
		return;

	shared_avail = rte_le_to_cpu_16(vq->vring.avail->idx);
	shared_used = rte_le_to_cpu_16(vq->vring.used->idx);
	sync_avail = RTE_MAX(shared_avail, base_avail);
	sync_used = RTE_MAX(shared_used, base_used);
	vq->last_avail = sync_avail;
	vq->last_used = sync_used;
	RTE_LOG(INFO, VRDMA,
		"vring remap sync vid=%d qid=%u base_avail=%u base_used=%u "
		"shared_avail=%u shared_used=%u local_avail=%u->%u "
		"local_used=%u->%u desc=%p\n",
		dev->vid, qid, base_avail, base_used,
		shared_avail, shared_used,
		old_last_avail, vq->last_avail,
		old_last_used, vq->last_used,
		(void *)vq->vring.desc);
}

void vrdma_dev_update_mem(struct vrdma_dev *dev)
{
	struct rte_vhost_memory *mem = NULL;
	int ret;
	uint32_t i;

	ret = rte_vhost_get_mem_table(dev->vid, &mem);
	if (ret != 0) {
		RTE_LOG(ERR, VRDMA, "vid %d get_mem_table failed\n", dev->vid);
		return;
	}
	if (dev->mem)
		free(dev->mem);
	dev->mem = mem;

	dev->local_mem.nregions = mem->nregions;
	for (i = 0; i < mem->nregions; i++) {
		dev->local_mem.regions[i].gpa = mem->regions[i].guest_phys_addr;
		dev->local_mem.regions[i].size = mem->regions[i].size;
		dev->local_mem.regions[i].hva = (void *)(uintptr_t)mem->regions[i].host_user_addr;
	}
	for (i = mem->nregions; i < RTE_VHOST_MEMORY_MAX_NREGIONS; i++) {
		dev->local_mem.regions[i].gpa = 0;
		dev->local_mem.regions[i].size = 0;
		dev->local_mem.regions[i].hva = NULL;
	}
	for (i = 0; i < VRDMA_MAX_MR; i++) {
		if (dev->mrs[i])
			vrdma_mr_refresh_local_hint(dev, dev->mrs[i]);
	}
}
