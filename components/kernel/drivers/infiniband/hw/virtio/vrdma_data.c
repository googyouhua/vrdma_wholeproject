// SPDX-License-Identifier: GPL-2.0 or BSD-3-Clause

/* Authors: Xiong Weimin <xiongweimin@kylinos.cn> */
/* Copyright 2020.kylinos.cn.All Rights Reserved.*/

#include <linux/scatterlist.h>
#include <linux/virtio.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>
#include <rdma/ib_mad.h>
#include <rdma/uverbs_ioctl.h>
#include <rdma/ib_umem.h>
#include <rdma/ib_cache.h>
#include <rdma/ib_verbs.h>
#include <rdma/ib_addr.h>
#include <linux/mm_types.h>
#include <linux/mm.h>
#include <linux/etherdevice.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/io.h>

#include "vrdma.h"
#include "vrdma_dev.h"
#include "vrdma_dev_api.h"
#include "vrdma_ib.h"
#include "vrdma_abi.h"
#include "vrdma_mmap.h"
#include "vrdma_queue.h"

/**
 * vrdma_poll_cq - Poll a completion queue for work completions
 * @ibcq:	Completion queue to poll
 * @num_entries:	Maximum number of entries to return
 * @wc:		User-provided array of work completions
 *
 * Retrieves completed CQEs from the virtqueue and fills ib_wc structures.
 * Each consumed CQE buffer is returned to the backend via inbuf.
 *
 * Context: Process context (may sleep during virtqueue refill).
 * Return:
 * * Number of completed WCs filled (>= 0)
 * * Does not return negative values (per IB spec)
 */
int vrdma_poll_cq(struct ib_cq *ibcq, int num_entries, struct ib_wc *wc)
{
	struct vrdma_cq *vcq = to_vcq(ibcq);
	struct vrdma_cqe *cqe;
	unsigned long flags;
	unsigned int len;
	int i = 0;
	struct scatterlist sg;
	bool kicked = false;

	spin_lock_irqsave(&vcq->lock, flags);

	while (i < num_entries) {
		cqe = virtqueue_get_buf(vcq->vq->vq, &len);
		if (!cqe)
			break;
		if (unlikely(cqe->wr_id == 0 &&
			     cqe->status == 0 &&
			     cqe->opcode == 0 &&
			     cqe->byte_len == 0 &&
			     cqe->src_qp == 0)) {
			dev_warn(&vcq->vq->vq->vdev->dev,
				 "Skipping zero CQE on cq=%u len=%u\n",
				 vcq->cq_handle, len);
			sg_init_one(&sg, cqe, sizeof(*cqe));
			if (virtqueue_add_inbuf(vcq->vq->vq, &sg, 1, cqe,
						GFP_ATOMIC) != 0)
				dev_warn(&vcq->vq->vq->vdev->dev,
					 "Failed to re-add skipped CQE buffer to vq %p\n",
					 vcq->vq->vq);
			else
				kicked = true;
			continue;
		}

		wc[i].wr_id = cqe->wr_id;
		wc[i].status = cqe->status;
		wc[i].opcode = cqe->opcode;
		wc[i].vendor_err = cqe->vendor_err;
		wc[i].byte_len = cqe->byte_len;
		wc[i].ex.imm_data = cqe->ex.imm_data;
		wc[i].src_qp = cqe->src_qp;
		wc[i].slid = cqe->slid;
		wc[i].wc_flags = cqe->wc_flags;
		wc[i].pkey_index = cqe->pkey_index;
		wc[i].sl = cqe->sl;
		wc[i].dlid_path_bits = cqe->dlid_path_bits;
		wc[i].port_num = cqe->port_num;

		sg_init_one(&sg, cqe, sizeof(*cqe));
		if (virtqueue_add_inbuf(vcq->vq->vq, &sg, 1, cqe, GFP_ATOMIC) != 0) {
			dev_warn(&vcq->vq->vq->vdev->dev,
				 "Failed to re-add CQE buffer to vq %p\n", vcq->vq->vq);
		} else
			kicked = true;

		i++;
	}

	if (kicked)
		virtqueue_kick(vcq->vq->vq);

	spin_unlock_irqrestore(&vcq->lock, flags);

	return i;
}

/**
 * copy_inline_data_to_wqe - Copy inline data from SGEs into WQE buffer
 * @wqe:	Pointer to the vrdma_cmd_post_send command structure
 * @ibwr:	IB send work request containing SGEs with inline data
 */
static void vrdma_copy_inline_data_to_wqe(struct vrdma_cmd_post_send *wqe,
					  const struct ib_send_wr *ibwr)
{
	const struct ib_sge *sge;
	char *dst = (char *)wqe + sizeof(*wqe);
	int i;

	for (i = 0; i < ibwr->num_sge; i++) {
		sge = &ibwr->sg_list[i];

		if (sge->length == 0)
			continue;

		memcpy(dst, (void *)(uintptr_t)sge->addr, sge->length);
		dst += sge->length;
	}
}

/**
 * vrdma_post_recv - Post a list of receive work requests
 * @ibqp:	Queue pair
 * @wr:		List of receive work requests
 * @bad_wr:	Out parameter pointing to first failed WR on error
 */
int vrdma_post_recv(struct ib_qp *ibqp, const struct ib_recv_wr *wr,
		    const struct ib_recv_wr **bad_wr)
{
	struct vrdma_qp *vqp = to_vqp(ibqp);
	struct vrdma_cmd_post_recv *cmd;
	unsigned int sgl_size;
	int rc = 0;
	struct scatterlist hdr;
	struct scatterlist *sgs[1];
	unsigned long flags;

	if (ibqp->qp_type == IB_QPT_SMI) {
		*bad_wr = wr;
		return -EOPNOTSUPP;
	}

	if (vqp->type == VIRTIO_RDMA_TYPE_USER)
		goto kick_and_return;

	spin_lock_irqsave(&vqp->rq->lock, flags);

	while (wr) {
		if (unlikely(!wr->num_sge)) {
			rc = -EINVAL;
			goto out_bad_wr;
		}

		sgl_size = sizeof(struct vrdma_sge) * wr->num_sge;
		cmd = kzalloc(sizeof(*cmd) + sgl_size, GFP_ATOMIC);
		if (!cmd) {
			rc = -ENOMEM;
			goto out_bad_wr;
		}

		cmd->sge_list = kzalloc(sgl_size, GFP_ATOMIC);
		if (!cmd->sge_list) {
			rc = -ENOMEM;
			goto out_bad_wr;
		}

		cmd->qpn = vqp->qp_handle;
		cmd->wr_id = (ibqp->qp_type == IB_QPT_GSI) ? 0 : wr->wr_id;
		cmd->num_sge = wr->num_sge;
		cmd->sge_list = NULL;
		memcpy((struct vrdma_sge *)(cmd + 1), wr->sg_list, sgl_size);

		sg_init_one(&hdr, cmd, sizeof(*cmd) + sgl_size);
		sgs[0] = &hdr;

		rc = virtqueue_add_sgs(vqp->rq->vq, sgs, 1, 0, cmd, GFP_ATOMIC);
		if (rc) {
			kfree(cmd);
			goto out_bad_wr;
		}

		wr = wr->next;
	}

	spin_unlock_irqrestore(&vqp->rq->lock, flags);

kick_and_return:
	virtqueue_kick(vqp->rq->vq);
	return 0;

out_bad_wr:
	*bad_wr = wr;
	spin_unlock_irqrestore(&vqp->rq->lock, flags);
	virtqueue_kick(vqp->rq->vq);
	return rc;
}

/**
 * vrdma_post_send - Post a list of send work requests to the SQ
 * @ibqp:	Queue pair
 * @wr:		List of work requests
 * @bad_wr:	Out parameter pointing to failing WR on error
 */
int vrdma_post_send(struct ib_qp *ibqp, const struct ib_send_wr *wr,
		    const struct ib_send_wr **bad_wr)
{
	struct vrdma_qp *vqp = to_vqp(ibqp);
	struct vrdma_cmd_post_send *cmd;
	unsigned int sgl_size;
	unsigned int inline_len;
	size_t wqe_size;
	int rc = 0;
	struct scatterlist hdr;
	struct scatterlist *sgs[1];

	if (vqp->type == VIRTIO_RDMA_TYPE_USER) {
		virtqueue_kick(vqp->sq->vq);
		return 0;
	}

	spin_lock(&vqp->sq->lock);

	while (wr) {
		*bad_wr = wr;

		switch (wr->opcode) {
		case IB_WR_SEND:
		case IB_WR_SEND_WITH_IMM:
		case IB_WR_SEND_WITH_INV:
		case IB_WR_RDMA_WRITE:
		case IB_WR_RDMA_WRITE_WITH_IMM:
		case IB_WR_RDMA_READ:
		case IB_WR_ATOMIC_CMP_AND_SWP:
		case IB_WR_ATOMIC_FETCH_AND_ADD:
		case IB_WR_LOCAL_INV:
		case IB_WR_REG_MR:
			break;
		default:
			pr_warn("vRDMA: unsupported opcode %d for kernel QP\n",
				wr->opcode);
			rc = -EINVAL;
			goto out_unlock;
		}

		sgl_size = wr->num_sge * sizeof(struct vrdma_sge);
		wqe_size = sizeof(*cmd) + sgl_size;
		inline_len = 0;
		if (wr->send_flags & IB_SEND_INLINE) {
			int i;

			for (i = 0; i < wr->num_sge; i++) {
				if (wr->sg_list[i].length > (0xFFFFu - inline_len)) {
					rc = -EINVAL;
					goto out_unlock;
				}
				inline_len += wr->sg_list[i].length;
			}
			wqe_size = sizeof(*cmd) + inline_len;
		}

		cmd = kzalloc(wqe_size, GFP_ATOMIC);

		if (!cmd) {
			rc = -ENOMEM;
			goto out_unlock;
		}

		cmd->wr_id = wr->wr_id;
		cmd->send_flags = wr->send_flags;
		cmd->opcode = wr->opcode;

		if (wr->send_flags & IB_SEND_INLINE) {
			cmd->inline_len = cpu_to_le16(inline_len);
			vrdma_copy_inline_data_to_wqe(cmd, wr);
		} else {
			cmd->num_sge = wr->num_sge;
			memcpy(cmd->sg_list, wr->sg_list, sgl_size);
		}

		if (wr->opcode == IB_WR_SEND_WITH_IMM ||
		    wr->opcode == IB_WR_RDMA_WRITE_WITH_IMM)
			cmd->ex.imm_data = wr->ex.imm_data;

		if (wr->opcode == IB_WR_SEND_WITH_INV ||
		    wr->opcode == IB_WR_LOCAL_INV)
			cmd->ex.invalidate_rkey = wr->ex.invalidate_rkey;

		switch (ibqp->qp_type) {
		case IB_QPT_RC:
			switch (wr->opcode) {
			case IB_WR_RDMA_READ:
			case IB_WR_RDMA_WRITE:
			case IB_WR_RDMA_WRITE_WITH_IMM:
				cmd->wr.rdma.remote_addr = rdma_wr(wr)->remote_addr;
				cmd->wr.rdma.rkey = rdma_wr(wr)->rkey;
				break;

			case IB_WR_ATOMIC_CMP_AND_SWP:
			case IB_WR_ATOMIC_FETCH_AND_ADD:
				cmd->wr.atomic.remote_addr = atomic_wr(wr)->remote_addr;
				cmd->wr.atomic.rkey = atomic_wr(wr)->rkey;
				cmd->wr.atomic.compare_add = atomic_wr(wr)->compare_add;
				if (wr->opcode == IB_WR_ATOMIC_CMP_AND_SWP)
					cmd->wr.atomic.swap = atomic_wr(wr)->swap;
				break;

			case IB_WR_REG_MR: {
				const struct ib_reg_wr *reg = reg_wr(wr);
				struct vrdma_mr *vmr = to_vmr(reg->mr);
				cmd->wr.reg.mrn = vmr->mr_handle;
				cmd->wr.reg.key = reg->key;
				cmd->wr.reg.access = reg->access;
				break;
			}
			default:
				break;
			}
			break;

		case IB_QPT_UD:
		case IB_QPT_GSI: {
			if (!ud_wr(wr)->ah) {
				pr_warn("vRDMA: invalid address handle in UD WR\n");
				kfree(cmd);
				rc = -EINVAL;
				goto out_unlock;
			}
			cmd->wr.ud.remote_qpn = ud_wr(wr)->remote_qpn;
			cmd->wr.ud.remote_qkey = ud_wr(wr)->remote_qkey;
			cmd->wr.ud.av = to_vah(ud_wr(wr)->ah)->av;
			break;
		}

		default:
			pr_err("vRDMA: unsupported QP type %d\n", ibqp->qp_type);
			kfree(cmd);
			rc = -EINVAL;
			goto out_unlock;
		}

		sg_init_one(&hdr, cmd, wqe_size);
		sgs[0] = &hdr;

		rc = virtqueue_add_sgs(vqp->sq->vq, sgs, 1, 0, cmd, GFP_ATOMIC);
		if (rc) {
			dev_err(&vqp->sq->vq->vdev->dev,
				"vRDMA: failed to add send WR to vq: %d\n", rc);
			kfree(cmd);
			goto out_unlock;
		}

		wr = wr->next;
	}

out_unlock:
	spin_unlock(&vqp->sq->lock);
	virtqueue_kick(vqp->sq->vq);
	return rc;
}
