// SPDX-License-Identifier: GPL-2.0 or BSD-3-Clause

/* Authors: Xiong Weimin <xiongweimin@kylinos.cn> */
/* Copyright 2020.kylinos.cn.All Rights Reserved.*/

#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/virtio.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>
#include <rdma/ib_cache.h>
#include <rdma/ib_mad.h>
#include <rdma/ib_umem.h>
#include <rdma/uverbs_ioctl.h>

#include "vrdma.h"
#include "vrdma_dev.h"
#include "vrdma_dev_api.h"
#include "vrdma_ib.h"
#include "vrdma_abi.h"
#include "vrdma_mmap.h"
#include "vrdma_queue.h"

#include "../../../virtio/virtio_pci_common.h"

static bool vrdma_get_vq_notify_page(struct vrdma_dev *vdev,
				     struct virtqueue *vq,
				     resource_size_t *doorbell_pa,
				     u32 *doorbell_offset)
{
	struct virtio_pci_device *vpdev = to_vp_device(vdev->vdev);
	struct virtio_pci_modern_device *mdev = &vpdev->mdev;
	resource_size_t notify_pa;
	void __iomem *notify_addr;

	if (vpdev->is_legacy)
		return false;

	mutex_lock(&vdev->ctrl_lock);
	notify_addr = vp_modern_map_vq_notify(mdev, vq->index, &notify_pa);
	mutex_unlock(&vdev->ctrl_lock);
	if (!notify_addr)
		return false;

	if (!mdev->notify_base)
		pci_iounmap(mdev->pci_dev, notify_addr);

	*doorbell_pa = notify_pa & ~(resource_size_t)(PAGE_SIZE - 1);
	*doorbell_offset = (u32)(notify_pa & (PAGE_SIZE - 1));

	return true;
}

static void *vrdma_init_mmap_entry(struct vrdma_dev *vdev,
				   struct virtqueue *vq,
				   struct vrdma_user_mmap_entry **entry_,
				   int buf_size,
				   struct vrdma_ucontext *vctx,
				   __u64 *size,
				   __u64 *used_off,
				   __u32 *vq_size,
				   dma_addr_t *dma_addr,
				   __u32 *notifier_offset)
{
	void *buf;
	size_t buf_alloc_size;
	size_t total_size;
	struct vrdma_user_mmap_entry *entry;
	resource_size_t doorbell_pa;
	u32 doorbell_offset;
	int rc;

	buf_alloc_size = PAGE_ALIGN(buf_size);
	total_size = buf_alloc_size;
	buf = dma_alloc_coherent(vdev->vdev->dev.parent, buf_alloc_size,
				 dma_addr, GFP_KERNEL);
	if (!buf)
		return NULL;

	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry) {
		dma_free_coherent(vdev->vdev->dev.parent, total_size,
				  buf, *dma_addr);
		return NULL;
	}

	entry->mmap_type = VRDMA_MMAP_QP;
	entry->vq = vq;
	entry->user_buf = buf;
	entry->ubuf_size = buf_alloc_size;
	entry->dma_dev = vdev->vdev->dev.parent;
	entry->dma_addr = *dma_addr;
	entry->release_user_buf = true;

	*used_off = virtqueue_get_used_addr(vq) - virtqueue_get_desc_addr(vq);

	*vq_size = vring_size(virtqueue_get_vring_size(vq), SMP_CACHE_BYTES);
	*vq_size = PAGE_ALIGN(*vq_size);
	total_size += *vq_size;

	if (notifier_offset)
		*notifier_offset = 0;

	if (vdev->fast_doorbell) {
		if (!vrdma_get_vq_notify_page(vdev, vq, &doorbell_pa,
					      &doorbell_offset)) {
			dev_warn(&vdev->vdev->dev,
				 "failed to get notify page for vq %u\n",
				 vq->index);
			dma_free_coherent(vdev->vdev->dev.parent,
					  buf_alloc_size, buf, *dma_addr);
			kfree(entry);
			return NULL;
		}

		entry->doorbell_pa = doorbell_pa;
		entry->doorbell_offset = doorbell_offset;
		entry->has_doorbell = true;
		if (notifier_offset)
			*notifier_offset = doorbell_offset;
		total_size += PAGE_SIZE;
	}

	rc = rdma_user_mmap_entry_insert(&vctx->ibucontext, &entry->rdma_entry,
					 total_size);
	if (rc) {
		dma_free_coherent(vdev->vdev->dev.parent, buf_alloc_size,
				  buf, *dma_addr);
		kfree(entry);
		return NULL;
	}

	*size = total_size;
	*entry_ = entry;
	return buf;
}

int vrdma_create_qp(struct ib_qp *ibqp, struct ib_qp_init_attr *attr,
		    struct ib_udata *udata)
{
	struct scatterlist in_sgs, out_sgs;
	struct vrdma_dev *vdev = to_vdev(ibqp->device);
	struct vrdma_cmd_create_qp *cmd;
	struct vrdma_rsp_create_qp *rsp;
	struct vrdma_qp *vqp = to_vqp(ibqp);
	int rc, vqn;
	int ret = 0;
	bool bind_srq = !!attr->srq;
	struct vrdma_srq *vsrq = bind_srq ? to_vsrq(attr->srq) : NULL;

	if (bind_srq && !vsrq) {
		dev_err(&vdev->vdev->dev, "invalid SRQ binding\n");
		return -EINVAL;
	}

	if (!atomic_add_unless(&vdev->num_qp, 1, vdev->max_qp_slots)) {
		dev_dbg(&vdev->vdev->dev, "exceeded max_qp (%u slots)\n",
			vdev->max_qp_slots);
		return -ENOMEM;
	}

	if (vrdma_qp_check_init(vdev, attr)) {
		dev_dbg(&vdev->vdev->dev, "invalid QP init attributes\n");
		atomic_dec(&vdev->num_qp);
		return -EINVAL;
	}

	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (!cmd) {
		ret = -ENOMEM;
		goto err_alloc_cmd;
	}

	/* Userspace QPs need an extended response (> 32 bytes) so the
	 * backend classifies them with the userspace WQE ABI. */
	rsp = kzalloc(udata ? sizeof(struct vrdma_rsp_create_qp_user) :
			      sizeof(*rsp), GFP_KERNEL);
	if (!rsp) {
		ret = -ENOMEM;
		goto err_alloc_rsp;
	}

	cmd->pdn = to_vpd(ibqp->pd)->pd_handle;
	cmd->qp_type = attr->qp_type;
	cmd->sq_sig_type = attr->sq_sig_type;
	cmd->max_send_wr = attr->cap.max_send_wr;
	cmd->max_send_sge = attr->cap.max_send_sge;
	cmd->send_cqn = to_vcq(attr->send_cq)->cq_handle;
	cmd->max_recv_wr = attr->cap.max_recv_wr;
	cmd->max_recv_sge = attr->cap.max_recv_sge;
	cmd->recv_cqn = to_vcq(attr->recv_cq)->cq_handle;
	cmd->max_inline_data = attr->cap.max_inline_data;
	if (bind_srq) {
		cmd->is_srq = 1;
		cmd->srq_handle = vsrq->srq_handle;
		dev_dbg(&vdev->vdev->dev,
			"QP binds SRQ srqn=%u (shared recv queue)\n",
			vsrq->srq_handle);
	}

	sg_init_one(&in_sgs, cmd, sizeof(*cmd));
	sg_init_one(&out_sgs, rsp, udata ? sizeof(struct vrdma_rsp_create_qp_user) :
					       sizeof(*rsp));

	rc = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_CREATE_QP,
				  &in_sgs, &out_sgs);
	if (rc) {
		dev_err(&vdev->vdev->dev, "CREATE_QP cmd failed: %d\n", rc);
		ret = -EIO;
		goto err_exec_cmd;
	}

	if (rsp->qpn >= vdev->max_qp_slots) {
		dev_err(&vdev->vdev->dev,
			"CREATE_QP returned invalid qpn=%u (slots=%u)\n",
			rsp->qpn, vdev->max_qp_slots);
		ret = -EINVAL;
		goto err_exec_cmd;
	}

	vqp->type = udata ? VIRTIO_RDMA_TYPE_USER : VIRTIO_RDMA_TYPE_KERNEL;
	vqp->port = attr->port_num;
	vqp->qp_handle = rsp->qpn;
	ibqp->qp_num = rsp->qpn;

	vqn = rsp->qpn;
	{
		u32 qidx = vrdma_qp_data_queue_idx(vqn, vdev->num_data_queues);

		vqp->sq = &vdev->qp_vqs[qidx * 2];
		vqp->rq = &vdev->qp_vqs[qidx * 2 + 1];
		dev_dbg(&vdev->vdev->dev,
			"CREATE_QP qpn=%u -> data_queue=%u sq_vq=%u rq_vq=%u\n",
			vqn, qidx, vqp->sq->vq ? vqp->sq->vq->index : UINT_MAX,
			vqp->rq->vq ? vqp->rq->vq->index : UINT_MAX);
	}

	if (udata) {
		struct vrdma_create_qp_uresp uresp = {};
		struct uverbs_attr_bundle *bundle =
			rdma_udata_to_uverbs_attr_bundle(udata);
		struct vrdma_ucontext *uctx;
		__u32 sq_notifier_offset = 0;
		__u32 rq_notifier_offset = 0;
		uint32_t per_wqe_size;

		if (!bundle || !bundle->context) {
			dev_err(&vdev->vdev->dev,
				"CREATE_QP missing ucontext: bundle=%px udata=%px\n",
				bundle, udata);
			ret = -EINVAL;
			goto err_exec_cmd;
		}
		uctx = to_vucontext(bundle->context);

		per_wqe_size = sizeof(struct vrdma_cmd_post_send) +
			       (sizeof(struct vrdma_sge) * attr->cap.max_send_sge >
				attr->cap.max_inline_data ?
				sizeof(struct vrdma_sge) * attr->cap.max_send_sge :
				attr->cap.max_inline_data);
		vqp->usq_buf_size = PAGE_ALIGN(per_wqe_size * attr->cap.max_send_wr);

		vqp->usq_buf = vrdma_init_mmap_entry(vdev, vqp->sq->vq,
						     &vqp->sq_entry,
						     vqp->usq_buf_size,
						     uctx,
						     &uresp.sq_mmap_size,
						     &uresp.svq_used_idx_off,
						     &uresp.svq_ring_size,
						     &vqp->usq_dma_addr,
						     &sq_notifier_offset);
		if (!vqp->usq_buf) {
			dev_err(&vdev->vdev->dev, "failed to init SQ mmap entry\n");
			ret = -ENOMEM;
			goto err_mmap_sq;
		}

		per_wqe_size = sizeof(struct vrdma_cmd_post_send) +
			       sizeof(struct vrdma_sge) * attr->cap.max_recv_sge;
		if (attr->srq) {
			/* SRQ-bound QP: no private RQ ring. Skip the user
			 * RQ mmap (max_recv_wr is ignored per IB spec and is
			 * commonly 0, which must not fail with ENOMEM). */
			vqp->urq_buf_size = 0;
			vqp->urq_buf = NULL;
		} else {
			vqp->urq_buf_size = PAGE_ALIGN(per_wqe_size * attr->cap.max_recv_wr);

			vqp->urq_buf = vrdma_init_mmap_entry(vdev, vqp->rq->vq,
							     &vqp->rq_entry,
							     vqp->urq_buf_size,
							     uctx,
							     &uresp.rq_mmap_size,
							     &uresp.rvq_used_idx_off,
							     &uresp.rvq_ring_size,
							     &vqp->urq_dma_addr,
							     &rq_notifier_offset);
			if (!vqp->urq_buf) {
				dev_err(&vdev->vdev->dev, "failed to init RQ mmap entry\n");
				ret = -ENOMEM;
				goto err_mmap_rq;
			}
		}

		uresp.sq_mmap_offset = rdma_user_mmap_get_offset(&vqp->sq_entry->rdma_entry);
		uresp.sq_db_addr = vqp->usq_dma_addr;
		uresp.num_sq_wqes = attr->cap.max_send_wr;
		uresp.num_svqe = virtqueue_get_vring_size(vqp->sq->vq);
		uresp.sq_head_idx = vqp->sq->vq->index;

		if (attr->srq) {
			uresp.rq_mmap_offset = 0;
			uresp.rq_db_addr = 0;
			uresp.num_rq_wqes = 0;
			uresp.num_rvqe = 0;
			uresp.rq_head_idx = vqp->rq->vq ? vqp->rq->vq->index : UINT_MAX;
		} else {
			uresp.rq_mmap_offset = rdma_user_mmap_get_offset(&vqp->rq_entry->rdma_entry);
			uresp.rq_db_addr = vqp->urq_dma_addr;
			uresp.num_rq_wqes = attr->cap.max_recv_wr;
			uresp.num_rvqe = virtqueue_get_vring_size(vqp->rq->vq);
			uresp.rq_head_idx = vqp->rq->vq->index;
		}

		uresp.notifier_size = vdev->fast_doorbell ? PAGE_SIZE : 0;
		uresp.sq_notifier_offset = sq_notifier_offset;
		uresp.rq_notifier_offset = rq_notifier_offset;
		uresp.qp_handle = vqp->qp_handle;

		rc = uverbs_copy_to(bundle, UVERBS_ATTR_UHW_OUT,
				    &uresp, sizeof(uresp));
		if (rc == -ENOENT) {
			if (udata->outlen < sizeof(uresp)) {
				dev_dbg(&vdev->vdev->dev,
					"user outlen too small: %zu < %zu\n",
					udata->outlen, sizeof(uresp));
				ret = -EINVAL;
				goto err_copy_udata;
			}
			rc = ib_copy_to_udata(udata, &uresp, sizeof(uresp));
		}
		if (rc) {
			dev_err(&vdev->vdev->dev, "failed to copy udata to userspace\n");
			ret = rc;
			goto err_copy_udata;
		}
	}

	kfree(cmd);
	kfree(rsp);
	return 0;

err_copy_udata:
	if (vqp->rq_entry) {
		rdma_user_mmap_entry_remove(&vqp->rq_entry->rdma_entry);
		vqp->rq_entry = NULL;
		vqp->urq_buf = NULL;
	}

err_mmap_rq:
	if (vqp->sq_entry) {
		rdma_user_mmap_entry_remove(&vqp->sq_entry->rdma_entry);
		vqp->sq_entry = NULL;
		vqp->usq_buf = NULL;
	}

err_mmap_sq:
err_exec_cmd:
	kfree(rsp);

err_alloc_rsp:
	kfree(cmd);

err_alloc_cmd:
	atomic_dec(&vdev->num_qp);
	return ret;
}

int vrdma_destroy_qp(struct ib_qp *ibqp, struct ib_udata *udata)
{
	struct vrdma_dev *vdev = to_vdev(ibqp->device);
	struct vrdma_qp *vqp = to_vqp(ibqp);
	struct vrdma_cmd_destroy_qp *cmd;
	struct scatterlist in;
	int rc = 0;

	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (cmd) {
		cmd->qpn = vqp->qp_handle;
		sg_init_one(&in, cmd, sizeof(*cmd));

		rc = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_DESTROY_QP,
					  &in, NULL);
		if (rc)
			dev_warn(&vdev->vdev->dev,
				 "DESTROY_QP failed for qpn=%u: %d; freeing local QP anyway\n",
				 vqp->qp_handle, rc);
	} else {
		dev_warn(&vdev->vdev->dev,
			 "DESTROY_QP cmd alloc failed for qpn=%u; freeing local QP anyway\n",
			 vqp->qp_handle);
	}

	if (udata) {
		if (vqp->sq_entry) {
			rdma_user_mmap_entry_remove(&vqp->sq_entry->rdma_entry);
			vqp->sq_entry = NULL;
			vqp->usq_buf = NULL;
		} else if (vqp->usq_buf) {
			dma_free_coherent(vdev->vdev->dev.parent,
					  vqp->usq_buf_size,
					  vqp->usq_buf,
					  vqp->usq_dma_addr);
			vqp->usq_buf = NULL;
		}

		if (vqp->rq_entry) {
			rdma_user_mmap_entry_remove(&vqp->rq_entry->rdma_entry);
			vqp->rq_entry = NULL;
			vqp->urq_buf = NULL;
		} else if (vqp->urq_buf) {
			dma_free_coherent(vdev->vdev->dev.parent,
					  vqp->urq_buf_size,
					  vqp->urq_buf,
					  vqp->urq_dma_addr);
			vqp->urq_buf = NULL;
		}
	}

	atomic_dec(&vdev->num_qp);

	kfree(cmd);
	return 0;
}

int vrdma_modify_port(struct ib_device *ibdev, u32 port, int mask,
		      struct ib_port_modify *props)
{
	struct vrdma_dev *vdev = to_vdev(ibdev);
	struct ib_port_attr attr;
	int ret;

	if (mask & ~IB_PORT_SHUTDOWN) {
		pr_warn("vRDMA: unsupported port modify mask %#x\n", mask);
		return -EOPNOTSUPP;
	}

	mutex_lock(&vdev->port_mutex);

	ret = ib_query_port(ibdev, port, &attr);
	if (ret) {
		pr_err("vRDMA: failed to query port %u: %d\n", port, ret);
		goto out_unlock;
	}

	vdev->port_cap_mask |= props->set_port_cap_mask;
	vdev->port_cap_mask &= ~props->clr_port_cap_mask;

	if (mask & IB_PORT_SHUTDOWN)
		vdev->ib_active = false;

	ret = 0;

out_unlock:
	mutex_unlock(&vdev->port_mutex);
	return ret;
}

int vrdma_modify_qp(struct ib_qp *ibqp, struct ib_qp_attr *attr,
		    int attr_mask, struct ib_udata *udata)
{
	struct vrdma_dev *vdev = to_vdev(ibqp->device);
	struct vrdma_cmd_modify_qp *cmd;
	struct vrdma_rsp_modify_qp *rsp;
	struct scatterlist in, out;
	int rc;

	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (!cmd)
		return -ENOMEM;

	rsp = kzalloc(sizeof(*rsp), GFP_KERNEL);
	if (!rsp) {
		kfree(cmd);
		return -ENOMEM;
	}

	cmd->qpn = to_vqp(ibqp)->qp_handle;
	cmd->attr_mask = attr_mask & ((1U << 21) - 1);

	if (attr_mask & IB_QP_STATE)
		cmd->attrs.qp_state = attr->qp_state;
	if (attr_mask & IB_QP_CUR_STATE)
		cmd->attrs.cur_qp_state = attr->cur_qp_state;
	if (attr_mask & IB_QP_EN_SQD_ASYNC_NOTIFY)
		cmd->attrs.en_sqd_async_notify = attr->en_sqd_async_notify;
	if (attr_mask & IB_QP_ACCESS_FLAGS)
		cmd->attrs.qp_access_flags = attr->qp_access_flags;
	if (attr_mask & IB_QP_PKEY_INDEX)
		cmd->attrs.pkey_index = attr->pkey_index;
	if (attr_mask & IB_QP_PORT)
		cmd->attrs.port_num = attr->port_num;
	if (attr_mask & IB_QP_QKEY)
		cmd->attrs.qkey = attr->qkey;
	if (attr_mask & IB_QP_AV)
		rdma_ah_attr_to_vrdma(&cmd->attrs.ah_attr, &attr->ah_attr);
	if (attr_mask & IB_QP_ALT_PATH)
		rdma_ah_attr_to_vrdma(&cmd->attrs.alt_ah_attr,
				      &attr->alt_ah_attr);
	if (attr_mask & IB_QP_PATH_MTU)
		cmd->attrs.path_mtu = attr->path_mtu;
	if (attr_mask & IB_QP_TIMEOUT)
		cmd->attrs.timeout = attr->timeout;
	if (attr_mask & IB_QP_RETRY_CNT)
		cmd->attrs.retry_cnt = attr->retry_cnt;
	if (attr_mask & IB_QP_RNR_RETRY)
		cmd->attrs.rnr_retry = attr->rnr_retry;
	if (attr_mask & IB_QP_MIN_RNR_TIMER)
		cmd->attrs.min_rnr_timer = attr->min_rnr_timer;
	if (attr_mask & IB_QP_MAX_QP_RD_ATOMIC)
		cmd->attrs.max_rd_atomic = attr->max_rd_atomic;
	if (attr_mask & IB_QP_MAX_DEST_RD_ATOMIC)
		cmd->attrs.max_dest_rd_atomic = attr->max_dest_rd_atomic;
	if (attr_mask & IB_QP_PATH_MIG_STATE)
		cmd->attrs.path_mig_state = attr->path_mig_state;
	if (attr_mask & IB_QP_CAP)
		ib_qp_cap_to_vrdma(&cmd->attrs.cap, &attr->cap);
	if (attr_mask & IB_QP_DEST_QPN)
		cmd->attrs.dest_qp_num = attr->dest_qp_num;
	if (attr_mask & IB_QP_RQ_PSN)
		cmd->attrs.rq_psn = attr->rq_psn;
	if (attr_mask & IB_QP_SQ_PSN)
		cmd->attrs.sq_psn = attr->sq_psn;

	cmd->attrs.alt_pkey_index = attr->alt_pkey_index;
	cmd->attrs.alt_port_num = attr->alt_port_num;
	cmd->attrs.alt_timeout = attr->alt_timeout;

	if (attr_mask & IB_QP_RATE_LIMIT)
		cmd->attrs.rate_limit = attr->rate_limit;

	sg_init_one(&in, cmd, sizeof(*cmd));
	sg_init_one(&out, rsp, sizeof(*rsp));

	rc = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_MODIFY_QP, &in, &out);
	if (rc) {
		dev_err(&vdev->vdev->dev,
			"VIRTIO_RDMA_CMD_MODIFY_QP failed: qpn=0x%x, err=%d\n",
			cmd->qpn, rc);
		goto out_free;
	}

out_free:
	kfree(rsp);
	kfree(cmd);
	return rc;
}

int vrdma_query_pkey(struct ib_device *ibdev, u32 port, u16 index, u16 *pkey)
{
	struct vrdma_dev *vdev = to_vdev(ibdev);
	struct vrdma_cmd_query_pkey *cmd;
	struct vrdma_rsp_query_pkey *rsp;
	struct scatterlist in, out;
	int rc;

	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (!cmd)
		return -ENOMEM;

	rsp = kzalloc(sizeof(*rsp), GFP_KERNEL);
	if (!rsp) {
		kfree(cmd);
		return -ENOMEM;
	}

	cmd->port = cpu_to_le32(port);
	cmd->index = cpu_to_le16(index);

	sg_init_one(&in, cmd, sizeof(*cmd));
	sg_init_one(&out, rsp, sizeof(*rsp));

	rc = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_QUERY_PKEY, &in, &out);
	if (rc) {
		dev_err(&vdev->vdev->dev,
			"VIRTIO_RDMA_CMD_QUERY_PKEY failed: port=%u idx=%u err=%d\n",
			port, index, rc);
		goto out_free;
	}

	*pkey = le16_to_cpu(rsp->pkey);

out_free:
	kfree(rsp);
	kfree(cmd);
	return rc;
}

int vrdma_query_qp(struct ib_qp *ibqp, struct ib_qp_attr *attr,
		   int attr_mask, struct ib_qp_init_attr *init_attr)
{
	struct vrdma_qp *vqp = to_vqp(ibqp);
	struct vrdma_dev *vdev = to_vdev(ibqp->device);
	struct vrdma_cmd_query_qp *cmd;
	struct vrdma_rsp_query_qp *rsp;
	struct scatterlist in, out;
	int rc;

	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (!cmd)
		return -ENOMEM;

	rsp = kzalloc(sizeof(*rsp), GFP_KERNEL);
	if (!rsp) {
		kfree(cmd);
		return -ENOMEM;
	}

	cmd->qpn = cpu_to_le32(vqp->qp_handle);
	cmd->attr_mask = cpu_to_le32(attr_mask);

	sg_init_one(&in, cmd, sizeof(*cmd));
	sg_init_one(&out, rsp, sizeof(*rsp));

	rc = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_QUERY_QP, &in, &out);
	if (rc) {
		dev_err(&vdev->vdev->dev,
			"VIRTIO_RDMA_CMD_QUERY_QP failed: qpn=0x%x err=%d\n",
			vqp->qp_handle, rc);
		goto out_free;
	}

	attr->qp_state = rsp->attr.qp_state;
	attr->cur_qp_state = rsp->attr.cur_qp_state;
	attr->path_mtu = rsp->attr.path_mtu;
	attr->path_mig_state = rsp->attr.path_mig_state;
	attr->qkey = le32_to_cpu(rsp->attr.qkey);
	attr->rq_psn = le32_to_cpu(rsp->attr.rq_psn);
	attr->sq_psn = le32_to_cpu(rsp->attr.sq_psn);
	attr->dest_qp_num = le32_to_cpu(rsp->attr.dest_qp_num);
	attr->qp_access_flags = le32_to_cpu(rsp->attr.qp_access_flags);
	attr->pkey_index = le16_to_cpu(rsp->attr.pkey_index);
	attr->alt_pkey_index = le16_to_cpu(rsp->attr.alt_pkey_index);
	attr->en_sqd_async_notify = rsp->attr.en_sqd_async_notify;
	attr->sq_draining = rsp->attr.sq_draining;
	attr->max_rd_atomic = rsp->attr.max_rd_atomic;
	attr->max_dest_rd_atomic = rsp->attr.max_dest_rd_atomic;
	attr->min_rnr_timer = rsp->attr.min_rnr_timer;
	attr->port_num = rsp->attr.port_num;
	attr->timeout = rsp->attr.timeout;
	attr->retry_cnt = rsp->attr.retry_cnt;
	attr->rnr_retry = rsp->attr.rnr_retry;
	attr->alt_port_num = rsp->attr.alt_port_num;
	attr->alt_timeout = rsp->attr.alt_timeout;
	attr->rate_limit = le32_to_cpu(rsp->attr.rate_limit);

	vrdma_to_ib_qp_cap(&attr->cap, &rsp->attr.cap);
	vrdma_to_rdma_ah_attr(&attr->ah_attr, &rsp->attr.ah_attr);
	vrdma_to_rdma_ah_attr(&attr->alt_ah_attr, &rsp->attr.alt_ah_attr);

	init_attr->event_handler = vqp->ibqp.event_handler;
	init_attr->qp_context = vqp->ibqp.qp_context;
	init_attr->send_cq = vqp->ibqp.send_cq;
	init_attr->recv_cq = vqp->ibqp.recv_cq;
	init_attr->srq = vqp->ibqp.srq;
	init_attr->xrcd = NULL;
	init_attr->cap = attr->cap;
	init_attr->sq_sig_type = IB_SIGNAL_REQ_WR;
	init_attr->qp_type = vqp->ibqp.qp_type;
	init_attr->create_flags = 0;
	init_attr->port_num = vqp->port;

out_free:
	kfree(rsp);
	kfree(cmd);
	return rc;
}

int vrdma_req_notify_cq(struct ib_cq *ibcq, enum ib_cq_notify_flags flags)
{
	struct vrdma_cq *vcq = to_vcq(ibcq);
	struct vrdma_dev *vdev = to_vdev(ibcq->device);
	struct vrdma_cmd_req_notify *cmd;
	struct vrdma_rsp_req_notify *rsp;
	struct scatterlist in, out;
	int rc = 0;

	if (flags & IB_CQ_SOLICITED_MASK) {
		cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
		if (!cmd)
			return -ENOMEM;

		rsp = kzalloc(sizeof(*rsp), GFP_KERNEL);
		if (!rsp) {
			kfree(cmd);
			return -ENOMEM;
		}

		cmd->cqn = cpu_to_le32(vcq->cq_handle);

		if ((flags & IB_CQ_SOLICITED_MASK) == IB_CQ_SOLICITED)
			cmd->flags = VIRTIO_RDMA_NOTIFY_SOLICITED;
		else
			cmd->flags = VIRTIO_RDMA_NOTIFY_NEXT_COMPLETION;

		sg_init_one(&in, cmd, sizeof(*cmd));
		sg_init_one(&out, rsp, sizeof(*rsp));

		rc = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_REQ_NOTIFY_CQ,
					  &in, &out);

		if (rc) {
			dev_err(&vdev->vdev->dev,
				"VIRTIO_RDMA_CMD_REQ_NOTIFY_CQ failed: cqn=%u, rc=%d\n",
				vcq->cq_handle, rc);
			rc = -EIO;
		}

		kfree(rsp);
		kfree(cmd);

		if (rc)
			return rc;
	}

	if (flags & IB_CQ_REPORT_MISSED_EVENTS)
		return -EOPNOTSUPP;

	return 0;
}

/*
 * Shared Receive Queue (SRQ) verbs.
 *
 * An SRQ is created once and may be shared by multiple QPs: each QP
 * created with ib_qp_init_attr.srq references the SRQ handle, and
 * buffers posted with vrdma_post_srq_recv() are consumed by any of
 * the bound QPs on incoming traffic. QPs without attr->srq keep the
 * legacy private-RQ flow unchanged.
 */

int vrdma_create_srq(struct ib_srq *ibsrq, struct ib_srq_init_attr *attr,
		     struct ib_udata *udata)
{
	struct vrdma_dev *vdev = to_vdev(ibsrq->device);
	struct vrdma_srq *vsrq = to_vsrq(ibsrq);
	struct vrdma_cmd_create_srq *cmd;
	struct vrdma_rsp_create_srq *rsp;
	struct scatterlist in_sgs, out_sgs;
	int rc;
	int ret = 0;

	if (attr->attr.max_wr > vdev->attr.max_srq_wr) {
		dev_dbg(&vdev->vdev->dev, "exceeded max_srq_wr (%u)\n",
			vdev->attr.max_srq_wr);
		return -EINVAL;
	}
	if (attr->attr.max_sge > vdev->attr.max_srq_sge) {
		dev_dbg(&vdev->vdev->dev, "exceeded max_srq_sge (%u)\n",
			vdev->attr.max_srq_sge);
		return -EINVAL;
	}

	if (!atomic_add_unless(&vdev->num_srq, 1, vdev->attr.max_srq)) {
		dev_dbg(&vdev->vdev->dev, "exceeded max_srq (%u)\n",
			vdev->attr.max_srq);
		return -ENOMEM;
	}

	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (!cmd) {
		ret = -ENOMEM;
		goto err_alloc_cmd;
	}

	rsp = kzalloc(sizeof(*rsp), GFP_KERNEL);
	if (!rsp) {
		ret = -ENOMEM;
		goto err_alloc_rsp;
	}

	cmd->pdn = to_vpd(ibsrq->pd)->pd_handle;
	cmd->max_wr = attr->attr.max_wr;
	cmd->max_sge = attr->attr.max_sge;
	cmd->srq_limit = attr->attr.srq_limit;

	sg_init_one(&in_sgs, cmd, sizeof(*cmd));
	sg_init_one(&out_sgs, rsp, sizeof(*rsp));

	rc = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_CREATE_SRQ,
				  &in_sgs, &out_sgs);
	if (rc) {
		dev_err(&vdev->vdev->dev, "CREATE_SRQ cmd failed: %d\n", rc);
		ret = -EIO;
		goto err_exec_cmd;
	}

	vsrq->srq_handle = rsp->srqn;
	vsrq->pdn = cmd->pdn;
	vsrq->max_wr = attr->attr.max_wr;
	vsrq->max_sge = attr->attr.max_sge;
	vsrq->srq_limit = attr->attr.srq_limit;

	if (udata) {
		struct vrdma_create_srq_uresp uresp = {
			.srq_handle = vsrq->srq_handle,
			.max_wr = vsrq->max_wr,
			.max_sge = vsrq->max_sge,
		};

		if (udata->outlen < sizeof(uresp)) {
			dev_dbg(&vdev->vdev->dev,
				"user outlen too small: %zu < %zu\n",
				udata->outlen, sizeof(uresp));
			ret = -EINVAL;
			goto err_copy_udata;
		}
		rc = ib_copy_to_udata(udata, &uresp, sizeof(uresp));
		if (rc) {
			dev_err(&vdev->vdev->dev,
				"failed to copy SRQ udata to userspace\n");
			ret = rc;
			goto err_copy_udata;
		}
	}

	kfree(cmd);
	kfree(rsp);
	return 0;

err_copy_udata:
err_exec_cmd:
	kfree(rsp);

err_alloc_rsp:
	kfree(cmd);

err_alloc_cmd:
	atomic_dec(&vdev->num_srq);
	return ret;
}

int vrdma_destroy_srq(struct ib_srq *ibsrq, struct ib_udata *udata)
{
	struct vrdma_dev *vdev = to_vdev(ibsrq->device);
	struct vrdma_srq *vsrq = to_vsrq(ibsrq);
	struct vrdma_cmd_destroy_srq *cmd;
	struct scatterlist in;
	int rc = 0;

	(void)udata;

	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (cmd) {
		cmd->srqn = vsrq->srq_handle;
		sg_init_one(&in, cmd, sizeof(*cmd));

		rc = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_DESTROY_SRQ,
					  &in, NULL);
		if (rc)
			dev_warn(&vdev->vdev->dev,
				 "DESTROY_SRQ failed for srqn=%u: %d; freeing local SRQ anyway\n",
				 vsrq->srq_handle, rc);
	} else {
		dev_warn(&vdev->vdev->dev,
			 "DESTROY_SRQ cmd alloc failed for srqn=%u; freeing local SRQ anyway\n",
			 vsrq->srq_handle);
	}

	atomic_dec(&vdev->num_srq);

	kfree(cmd);
	return 0;
}

int vrdma_modify_srq(struct ib_srq *ibsrq, struct ib_srq_attr *attr,
		     enum ib_srq_attr_mask attr_mask, struct ib_udata *udata)
{
	struct vrdma_dev *vdev = to_vdev(ibsrq->device);
	struct vrdma_srq *vsrq = to_vsrq(ibsrq);
	struct vrdma_cmd_modify_srq *cmd;
	struct vrdma_rsp_modify_srq *rsp;
	struct scatterlist in, out;
	int rc;

	(void)udata;

	if (attr_mask & ~(IB_SRQ_MAX_WR | IB_SRQ_LIMIT))
		return -EOPNOTSUPP;

	if ((attr_mask & IB_SRQ_MAX_WR) && attr->max_wr > vdev->attr.max_srq_wr)
		return -EINVAL;

	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (!cmd)
		return -ENOMEM;

	rsp = kzalloc(sizeof(*rsp), GFP_KERNEL);
	if (!rsp) {
		kfree(cmd);
		return -ENOMEM;
	}

	cmd->srqn = vsrq->srq_handle;
	cmd->attr_mask = attr_mask;
	if (attr_mask & IB_SRQ_MAX_WR)
		cmd->max_wr = attr->max_wr;
	else
		cmd->max_wr = vsrq->max_wr;
	/* Arm the IBV_SRQ_LIMIT event threshold. */
	if (attr_mask & IB_SRQ_LIMIT)
		cmd->srq_limit = attr->srq_limit;
	else
		cmd->srq_limit = vsrq->srq_limit;

	sg_init_one(&in, cmd, sizeof(*cmd));
	sg_init_one(&out, rsp, sizeof(*rsp));

	rc = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_MODIFY_SRQ, &in, &out);
	if (rc) {
		dev_err(&vdev->vdev->dev,
			"VIRTIO_RDMA_CMD_MODIFY_SRQ failed: srqn=0x%x, err=%d\n",
			cmd->srqn, rc);
		goto out_free;
	}

	if (attr_mask & IB_SRQ_MAX_WR)
		vsrq->max_wr = attr->max_wr;
	if (attr_mask & IB_SRQ_LIMIT)
		vsrq->srq_limit = attr->srq_limit;

out_free:
	kfree(rsp);
	kfree(cmd);
	return rc;
}

int vrdma_query_srq(struct ib_srq *ibsrq, struct ib_srq_attr *attr)
{
	struct vrdma_srq *vsrq = to_vsrq(ibsrq);
	struct vrdma_dev *vdev = to_vdev(ibsrq->device);
	struct vrdma_cmd_query_srq *cmd;
	struct vrdma_rsp_query_srq *rsp;
	struct scatterlist in, out;
	int rc;

	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (!cmd)
		return -ENOMEM;

	rsp = kzalloc(sizeof(*rsp), GFP_KERNEL);
	if (!rsp) {
		kfree(cmd);
		return -ENOMEM;
	}

	cmd->srqn = vsrq->srq_handle;

	sg_init_one(&in, cmd, sizeof(*cmd));
	sg_init_one(&out, rsp, sizeof(*rsp));

	rc = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_QUERY_SRQ, &in, &out);
	if (rc) {
		dev_err(&vdev->vdev->dev,
			"VIRTIO_RDMA_CMD_QUERY_SRQ failed: srqn=0x%x err=%d\n",
			vsrq->srq_handle, rc);
		goto out_free;
	}

	attr->max_wr = rsp->max_wr;
	attr->max_sge = rsp->max_sge;
	attr->srq_limit = rsp->srq_limit;

out_free:
	kfree(rsp);
	kfree(cmd);
	return rc;
}

int vrdma_post_srq_recv(struct ib_srq *ibsrq, const struct ib_recv_wr *wr,
			const struct ib_recv_wr **bad_wr)
{
	struct vrdma_srq *vsrq = to_vsrq(ibsrq);
	struct vrdma_dev *vdev = to_vdev(ibsrq->device);
	struct vrdma_cmd_post_srq_recv *cmd;
	unsigned int sgl_size;
	int rc = 0;
	struct scatterlist hdr;

	while (wr) {
		if (unlikely(!wr->num_sge)) {
			rc = -EINVAL;
			goto out_bad_wr;
		}
		if (wr->num_sge > vsrq->max_sge) {
			rc = -EINVAL;
			goto out_bad_wr;
		}

		sgl_size = sizeof(struct vrdma_sge) * wr->num_sge;
		cmd = kzalloc(sizeof(*cmd) + sgl_size, GFP_ATOMIC);
		if (!cmd) {
			rc = -ENOMEM;
			goto out_bad_wr;
		}

		cmd->srqn = vsrq->srq_handle;
		cmd->num_sge = wr->num_sge;
		cmd->wr_id = wr->wr_id;
		memcpy(cmd->sge, wr->sg_list, sgl_size);

		sg_init_one(&hdr, cmd, sizeof(*cmd) + sgl_size);

		rc = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_POST_SRQ_RECV,
					  &hdr, NULL);
		kfree(cmd);
		if (rc) {
			dev_err(&vdev->vdev->dev,
				"POST_SRQ_RECV failed for srqn=%u: %d\n",
				vsrq->srq_handle, rc);
			goto out_bad_wr;
		}

		wr = wr->next;
	}

	return 0;

out_bad_wr:
	*bad_wr = wr;
	return rc;
}
