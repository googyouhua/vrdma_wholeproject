// SPDX-License-Identifier: GPL-2.0 or BSD-3-Clause

/* Authors: Xiong Weimin <xiongweimin@kylinos.cn> */
/* Copyright 2020.kylinos.cn.All Rights Reserved.*/
#ifndef __VRDMA_DEVICE_H__
#define __VRDMA_DEVICE_H__

#include "vrdma_dev_api.h"

#define VIRTIO_RDMA_BOARD_ID	1
#define VIRTIO_RDMA_HW_NAME	"virtio-rdma"
#define VIRTIO_RDMA_HW_REV	1
#define VIRTIO_RDMA_DRIVER_VER	"1.0"

#define VRDMA_CFG_NUM_DATA_QUEUES_OFF 8

static inline u32 vrdma_cfg_num_data_queues_le(const struct vrdma_config *cfg)
{
	u32 n;

	if (!cfg)
		return 0;
	n = le32_to_cpu(*(__le32 *)&cfg->reserved_tail[VRDMA_CFG_NUM_DATA_QUEUES_OFF]);
	if (n == 0)
		return 0;
	return n;
}

int  vrdma_init_device(struct vrdma_dev *dev);
void vrdma_finish_device(struct vrdma_dev *dev);

#endif