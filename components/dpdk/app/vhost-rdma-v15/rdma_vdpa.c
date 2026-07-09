/* SPDX-License-Identifier: BSD-3-Clause */

#include "rdma_common.h"

#include <string.h>

#include <rte_malloc.h>
#include <rte_log.h>
#include <rte_vhost.h>
#include <vhost_user.h>

#include <dev_driver.h>
#include "vdpa_driver.h"

RTE_LOG_REGISTER_SUFFIX(vrdma_vdpa_logtype, vrdma_vdpa, INFO);
#define RTE_LOGTYPE_VRDMA_VDPA vrdma_vdpa_logtype

static struct virtio_rdma_config vrdma_default_cfg;
static bool vrdma_default_cfg_ready;

void vrdma_vdpa_set_default_config(const struct virtio_rdma_config *cfg)
{
	if (!cfg) {
		memset(&vrdma_default_cfg, 0, sizeof(vrdma_default_cfg));
		vrdma_default_cfg_ready = false;
		return;
	}

	memcpy(&vrdma_default_cfg, cfg, sizeof(vrdma_default_cfg));
	vrdma_default_cfg_ready = true;
}

const struct virtio_rdma_config *vrdma_vdpa_get_default_config(void)
{
	if (!vrdma_default_cfg_ready)
		return NULL;
	return &vrdma_default_cfg;
}

static int
vrdma_vdpa_get_queue_num(struct rte_vdpa_device *dev __rte_unused,
			 uint32_t *queue_num)
{
	const struct virtio_rdma_config *cfg = vrdma_vdpa_get_default_config();

	if (cfg)
		*queue_num = vrdma_cfg_total_vqs(cfg);
	else
		*queue_num = VRDMA_USED_VQS;
	return 0;
}

static int
vrdma_vdpa_get_features(struct rte_vdpa_device *dev __rte_unused,
			uint64_t *features)
{
	*features = vrdma_get_host_features();
	return 0;
}

static int
vrdma_vdpa_get_protocol_features(struct rte_vdpa_device *dev __rte_unused,
				 uint64_t *features)
{
	*features = vrdma_get_protocol_features();
	return 0;
}

static int
vrdma_vdpa_dev_conf(int vid __rte_unused)
{
	return 0;
}

static int
vrdma_vdpa_dev_close(int vid __rte_unused)
{
	return 0;
}

static int
vrdma_vdpa_dev_cleanup(int vid __rte_unused)
{
	return 0;
}

static int
vrdma_vdpa_set_vring_state(int vid __rte_unused, int vring __rte_unused,
			   int state __rte_unused)
{
	return 0;
}

static int
vrdma_vdpa_set_features(int vid __rte_unused)
{
	return 0;
}

static int
vrdma_vdpa_set_config(int vid, uint8_t *config, uint32_t offset,
		      uint32_t size, uint32_t flags __rte_unused)
{
	struct vrdma_dev *dev = vrdma_dev_get(vid);
	struct virtio_rdma_config *target;
	uint32_t cfg_size = sizeof(struct virtio_rdma_config);

	if (!config)
		return -1;
	if (offset >= cfg_size || size > cfg_size - offset)
		return -1;

	if (dev) {
		target = &dev->cfg;
	} else {
		if (!vrdma_default_cfg_ready) {
			vrdma_fill_default_config(&vrdma_default_cfg);
			vrdma_default_cfg_ready = true;
		}
		target = &vrdma_default_cfg;
	}

	memcpy((uint8_t *)target + offset, config, size);

	if (offset <= offsetof(struct virtio_rdma_config, reserved) +
		      VRDMA_CFG_RESERVED_PAIRED_FLAGS_OFF &&
	    offset + size > offsetof(struct virtio_rdma_config, reserved) +
			     VRDMA_CFG_RESERVED_PAIRED_MAC_OFF) {
		const uint8_t *reserved = target->reserved;
		bool paired_valid = (reserved[VRDMA_CFG_RESERVED_PAIRED_FLAGS_OFF] &
				     VRDMA_CFG_F_PAIRED_NETDEV_MAC_VALID) != 0;

		if (paired_valid) {
			RTE_LOG(INFO, VRDMA_VDPA,
				"vrdma vid=%d paired virtio-net mac updated via set_config: %02x:%02x:%02x:%02x:%02x:%02x\n",
				vid,
				reserved[VRDMA_CFG_RESERVED_PAIRED_MAC_OFF + 0],
				reserved[VRDMA_CFG_RESERVED_PAIRED_MAC_OFF + 1],
				reserved[VRDMA_CFG_RESERVED_PAIRED_MAC_OFF + 2],
				reserved[VRDMA_CFG_RESERVED_PAIRED_MAC_OFF + 3],
				reserved[VRDMA_CFG_RESERVED_PAIRED_MAC_OFF + 4],
				reserved[VRDMA_CFG_RESERVED_PAIRED_MAC_OFF + 5]);
			vrdma_fabric_set_paired_net_mac(
				&reserved[VRDMA_CFG_RESERVED_PAIRED_MAC_OFF], true);
		} else {
			RTE_LOG(INFO, VRDMA_VDPA,
				"vrdma vid=%d paired virtio-net mac cleared via set_config\n",
				vid);
			vrdma_fabric_set_paired_net_mac(NULL, false);
		}
	}

	return 0;
}

static int
vrdma_vdpa_get_config(int vid, uint8_t *config, uint32_t size)
{
	struct vrdma_dev *dev = vrdma_dev_get(vid);
	const struct virtio_rdma_config *src_cfg;
	uint32_t clear;
	uint32_t copy;

	if (!config)
		return -1;

	if (dev) {
		src_cfg = &dev->cfg;
	} else {
		if (!vrdma_default_cfg_ready) {
			vrdma_fill_default_config(&vrdma_default_cfg);
			vrdma_default_cfg_ready = true;
		}
		src_cfg = &vrdma_default_cfg;
	}

	clear = RTE_MIN(size, (uint32_t)VHOST_USER_MAX_CONFIG_SIZE);
	copy = RTE_MIN(clear, (uint32_t)sizeof(*src_cfg));
	memset(config, 0, clear);
	memcpy(config, src_cfg, copy);

	return 0;
}

static int
vrdma_vdpa_get_dev_type(struct rte_vdpa_device *dev __rte_unused,
			uint32_t *type)
{
	*type = VIRTIO_ID_RDMA;
	return 0;
}

static struct rte_vdpa_dev_ops vrdma_vdpa_ops = {
	.get_queue_num = vrdma_vdpa_get_queue_num,
	.get_features = vrdma_vdpa_get_features,
	.get_protocol_features = vrdma_vdpa_get_protocol_features,
	.dev_conf = vrdma_vdpa_dev_conf,
	.dev_close = vrdma_vdpa_dev_close,
	.dev_cleanup = vrdma_vdpa_dev_cleanup,
	.set_vring_state = vrdma_vdpa_set_vring_state,
	.set_features = vrdma_vdpa_set_features,
	.get_config = vrdma_vdpa_get_config,
	.set_config = vrdma_vdpa_set_config,
	.get_dev_type = vrdma_vdpa_get_dev_type,
};

int vrdma_vdpa_register(struct vrdma_app *app)
{
	struct rte_device *rte_dev;

	rte_dev = rte_zmalloc("vrdma_rte_dev", sizeof(*rte_dev), 0);
	if (!rte_dev)
		return -1;
	rte_dev->name = "vrdma_vdpa";

	app->vdpa_dev = rte_vdpa_register_device(rte_dev, &vrdma_vdpa_ops);
	if (!app->vdpa_dev) {
		rte_free(rte_dev);
		return -1;
	}
	app->rte_dev = rte_dev;
	return 0;
}

void vrdma_vdpa_unregister(struct vrdma_app *app)
{
	if (app->vdpa_dev) {
		rte_vdpa_unregister_device(app->vdpa_dev);
		app->vdpa_dev = NULL;
	}
	if (app->rte_dev) {
		rte_free(app->rte_dev);
		app->rte_dev = NULL;
	}
}
