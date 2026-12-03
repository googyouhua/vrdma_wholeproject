// SPDX-License-Identifier: GPL-2.0 or BSD-3-Clause

/* Authors: Xiong Weimin <xiongweimin@kylinos.cn> */
/* Copyright 2020.kylinos.cn.All Rights Reserved.*/

#ifndef __VIRTIO_RDMA_H__
#define __VIRTIO_RDMA_H__

#include <linux/virtio.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ids.h>
#include <linux/netdevice.h>
#include <rdma/ib_verbs.h>
#include <linux/spinlock.h>
#include <linux/average.h>
#include <linux/mutex.h>
#include <linux/list.h>
#include <linux/types.h>

/**
 * struct vrdma_dev - Virtual RDMA device structure
 * @ib_dev:		InfiniBand device (must be first for container_of)
 * @attr:		Cached device attributes
 * @netdev:		Associated network device (for offload, etc.)
 * @vdev:		Virtio device backing this RDMA device
 * @ctrl_vq:		Control virtqueue for configuration and management
 * @ctrl_lock:		Mutex protecting synchronous control operations
 * @cq_vqs:		Array of CQ (Completion Queue) virtual queues
 * @cqs:		Pointer array to active completion queues
 * @qp_vqs:		Array of QP (Queue Pair) virtual queues
 * @num_qp:		Counter for active queue pairs
 * @num_cq:		Counter for active completion queues
 * @num_ah:		Counter for active address handles
 * @pending_mmaps:	List of pending memory mappings for mmap handling
 * @pending_mmaps_lock: Lock protecting pending_mmaps list
 * @port_mutex:		Mutex for port state changes
 * @port_cap_mask:	Port capabilities bitmask
 * @ib_active:		Flag indicating whether IB port is active
 * @fast_doorbell:	Enable fast doorbell mechanism (if supported)
 */
struct vrdma_dev {
	/* Must come first for proper container_of usage in IB layer */
	struct ib_device ib_dev;

	/* Device attributes cache */
	struct ib_device_attr attr;

	/* Optional associated net device (e.g., for IPoIB or offload) */
	struct net_device *netdev;

	/* Backend virtio device and control vq */
	struct virtio_device *vdev;
	struct virtqueue *ctrl_vq;

	/* Lock for controlling access to ctrl_vq */
	struct mutex ctrl_lock;

	/* Completion Queue (CQ) related */
	struct vrdma_vq *cq_vqs;	/* Array of CQ VQs */
	struct vrdma_cq **cqs;		/* Array of pointers to CQs */
	u32 max_cq_slots;		/* Backend CQ slots incl. reserved */

	/* Queue Pair (QP) related */
	struct vrdma_vq *qp_vqs;	/* Array of QP VQs */
	u32 num_data_queues;		/* Shared SQ/RQ pairs (0 = legacy max_qp) */
	u32 max_qp_slots;		/* Backend QP slots incl. reserved */

	/* Resource counters */
	atomic_t num_qp;
	atomic_t num_cq;
	atomic_t num_ah;
	atomic_t num_srq;

	/* Pending mmaps from userspace */
	struct list_head pending_mmaps;
	spinlock_t pending_mmaps_lock;

	/* Port management */
	struct mutex port_mutex;
	u32 port_cap_mask;

	/* Runtime state flags */
	bool ib_active;
	bool fast_doorbell;
};

static inline u32 vrdma_qp_data_queue_idx(u32 qpn, u32 num_data_queues)
{
	if (!num_data_queues)
		return qpn;
	return qpn % num_data_queues;
}

static inline struct vrdma_dev *to_vdev(struct ib_device *ibdev)
{
	return container_of(ibdev, struct vrdma_dev, ib_dev);
}

#endif
