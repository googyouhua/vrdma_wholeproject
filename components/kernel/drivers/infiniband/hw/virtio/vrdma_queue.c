// SPDX-License-Identifier: GPL-2.0 or BSD-3-Clause

/* Authors: Xiong Weimin <xiongweimin@kylinos.cn> */
/* Copyright 2020.kylinos.cn.All Rights Reserved.*/
#include <linux/virtio.h>

#include "vrdma.h"
#include "vrdma_queue.h"

void vrdma_cq_ack(struct virtqueue *vq)
{
	struct vrdma_dev *rdev;
	struct vrdma_cq *vcq;

	rdev = vq->vdev->priv;
	// vcq->vq's index is start from 1, 0 is ctrl vq
	vcq = rdev->cqs[vq->index - 1];

	if (vcq && vcq->ibcq.comp_handler)
		vcq->ibcq.comp_handler(&vcq->ibcq, vcq->ibcq.cq_context);
}

/**
 * vrdma_qp_check_cap - Validate QP capacity limits against device attributes
 * @vdev: Pointer to the virtio-rdma device
 * @cap: User-requested QP capabilities
 * @has_srq: Whether this QP is associated with a Shared Receive Queue (SRQ)
 *
 * Checks that the requested QP capacities (WQEs, SGEs, inline data) do not
 * exceed device limits.
 *
 * Return:
 *   0 if all constraints are satisfied, -EINVAL otherwise.
 */
static int vrdma_qp_check_cap(struct vrdma_dev *vdev,
			      const struct ib_qp_cap *cap, bool has_srq)
{
	if (cap->max_send_wr > vdev->attr.max_qp_wr) {
		dev_warn(&vdev->vdev->dev,
			 "invalid max_send_wr = %u > %u\n",
			 cap->max_send_wr, vdev->attr.max_qp_wr);
		return -EINVAL;
	}

	if (cap->max_send_sge > vdev->attr.max_send_sge) {
		dev_warn(&vdev->vdev->dev,
			 "invalid max_send_sge = %u > %u\n",
			 cap->max_send_sge, vdev->attr.max_send_sge);
		return -EINVAL;
	}

	/* Only check receive queue parameters if no SRQ is used */
	if (!has_srq) {
		if (cap->max_recv_wr > vdev->attr.max_qp_wr) {
			dev_warn(&vdev->vdev->dev,
				 "invalid max_recv_wr = %u > %u\n",
				 cap->max_recv_wr, vdev->attr.max_qp_wr);
			return -EINVAL;
		}

		if (cap->max_recv_sge > vdev->attr.max_recv_sge) {
			dev_warn(&vdev->vdev->dev,
				 "invalid max_recv_sge = %u > %u\n",
				 cap->max_recv_sge, vdev->attr.max_recv_sge);
			return -EINVAL;
		}
	}

	/* Inline data is copied into the user SQ WQE, so cap it at the
	 * size the v15 backend understands and the mmap reserves. */
	if (cap->max_inline_data > VRDMA_MAX_INLINE) {
		dev_warn(&vdev->vdev->dev,
			 "invalid max_inline_data = %u > %u\n",
			 cap->max_inline_data, VRDMA_MAX_INLINE);
		return -EINVAL;
	}

	return 0;
}

/**
 * vrdma_qp_check_init_attr - Validate QP initialization attributes
 * @vdev: The virtual RDMA device
 * @init: QP initialization attributes from user/kernel space
 *
 * Performs semantic validation of QP creation parameters including:
 *   - Supported QP types
 *   - Valid CQ bindings
 *   - Port number validity for special QP types
 *   - Capacity limits via vrdma_qp_check_cap()
 *
 * Return:
 *   0 on success, negative errno code on failure.
 */
int vrdma_qp_check_init(struct vrdma_dev *vdev,
			const struct ib_qp_init_attr *init)
{
	const struct ib_qp_cap *cap = &init->cap;
	u8 port_num = init->port_num;
	int ret;

	/* Check supported QP types */
	switch (init->qp_type) {
	case IB_QPT_SMI:
	case IB_QPT_GSI:
	case IB_QPT_RC:
	case IB_QPT_UC:
	case IB_QPT_UD:
		break; /* Supported */
	default:
		dev_dbg(&vdev->vdev->dev,
			"QP type %d not supported\n", init->qp_type);
		return -EOPNOTSUPP;
	}

	/* Send and receive CQs are required unless using SRQ-only recv path */
	if (!init->send_cq || !init->recv_cq) {
		dev_warn(&vdev->vdev->dev,
			 "missing send or recv completion queue\n");
		return -EINVAL;
	}

	/* Validate QP capacity limits */
	ret = vrdma_qp_check_cap(vdev, cap, !!init->srq);
	if (ret)
		return ret;

	/* For SMI/GSI QPs, ensure port number is valid */
	if (init->qp_type == IB_QPT_SMI || init->qp_type == IB_QPT_GSI) {
		if (!rdma_is_port_valid(&vdev->ib_dev, port_num)) {
			dev_warn(&vdev->vdev->dev,
				 "invalid port number %u\n", port_num);
			return -EINVAL;
		}
	}

	return 0;
}