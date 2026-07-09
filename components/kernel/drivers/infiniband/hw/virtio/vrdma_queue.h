// SPDX-License-Identifier: GPL-2.0 or BSD-3-Clause

/* Authors: Xiong Weimin <xiongweimin@kylinos.cn> */
/* Copyright 2020.kylinos.cn.All Rights Reserved.*/

#ifndef __VRDMA_QUEUE_H__
#define __VRDMA_QUEUE_H__

#include "vrdma_ib.h"
#include "vrdma_dev_api.h"

void vrdma_cq_ack(struct virtqueue *vq);
int vrdma_qp_check_init(struct vrdma_dev *vdev,
			            const struct ib_qp_init_attr *init);
#endif