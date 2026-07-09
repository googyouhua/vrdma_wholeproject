// SPDX-License-Identifier: GPL-2.0 or BSD-3-Clause

/* Authors: Xiong Weimin <xiongweimin@kylinos.cn> */
/* Copyright 2020.kylinos.cn.All Rights Reserved.*/

#ifndef __VRDMA_NETDEV_H__
#define __VRDMA_NETDEV_H__

#include "vrdma.h"

struct net_device *vrdma_find_netdev_by_cfg(struct vrdma_dev *vrdev);
int  vrdma_init_netdev(struct vrdma_dev *vrdev);
void vrdma_finish_netdev(struct vrdma_dev *vrdev);

#endif
