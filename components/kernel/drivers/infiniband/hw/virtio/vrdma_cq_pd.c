// SPDX-License-Identifier: GPL-2.0 or BSD-3-Clause

/* Authors: Xiong Weimin <xiongweimin@kylinos.cn> */
/* Copyright 2020.kylinos.cn.All Rights Reserved.*/

#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/io.h>
#include <linux/jiffies.h>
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

int vrdma_create_cq(struct ib_cq *ibcq,
		    const struct ib_cq_init_attr *attr,
		    struct uverbs_attr_bundle *attr_bundle)
{
	struct scatterlist in, out;
	struct vrdma_cq *vcq = to_vcq(ibcq);
	struct vrdma_dev *vdev = to_vdev(ibcq->device);
	struct vrdma_cmd_create_cq *cmd;
	struct vrdma_rsp_create_cq *rsp;
	struct scatterlist sg;
	struct ib_udata *udata = attr_bundle ? &attr_bundle->driver_udata : NULL;
	int entries = attr->cqe;
	size_t total_size;
	struct vrdma_user_mmap_entry *entry = NULL;
	int ret;

	if (!atomic_add_unless(&vdev->num_cq, 1, vdev->ib_dev.attrs.max_cq)) {
		dev_dbg(&vdev->vdev->dev, "max CQ limit reached: %u\n",
			vdev->ib_dev.attrs.max_cq);
		return -ENOMEM;
	}

	total_size = PAGE_ALIGN(entries * sizeof(struct vrdma_cqe));
	vcq->queue_size = total_size;
	vcq->queue = dma_alloc_coherent(vdev->vdev->dev.parent, vcq->queue_size,
					&vcq->dma_addr, GFP_KERNEL);
	if (!vcq->queue) {
		ret = -ENOMEM;
		goto err_out;
	}
	memset(vcq->queue, 0, vcq->queue_size);

	cmd = kmalloc(sizeof(*cmd), GFP_KERNEL);
	if (!cmd) {
		ret = -ENOMEM;
		goto err_free_queue;
	}

	rsp = kmalloc(udata ? sizeof(struct vrdma_rsp_create_cq_user) :
			      sizeof(*rsp), GFP_KERNEL);
	if (!rsp) {
		ret = -ENOMEM;
		goto err_free_cmd;
	}

	if (udata) {
		entry = kzalloc(sizeof(*entry), GFP_KERNEL);
		if (!entry) {
			ret = -ENOMEM;
			goto err_free_rsp;
		}
	}

	cmd->cqe = entries;
	sg_init_one(&in, cmd, sizeof(*cmd));
	sg_init_one(&out, rsp, udata ? sizeof(struct vrdma_rsp_create_cq_user) :
				       sizeof(*rsp));

	ret = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_CREATE_CQ, &in, &out);
	if (ret) {
		dev_err(&vdev->vdev->dev, "CREATE_CQ cmd failed: %d\n", ret);
		goto err_free_entry;
	}

	if (rsp->cqn >= vdev->ib_dev.attrs.max_cq) {
		dev_err(&vdev->vdev->dev,
			"CREATE_CQ returned invalid cqn=%u (max_cq=%u)\n",
			rsp->cqn, vdev->ib_dev.attrs.max_cq);
		ret = -EINVAL;
		goto err_free_entry;
	}

	if (rsp->cqn >= vdev->ib_dev.attrs.max_cq) {
		dev_err(&vdev->vdev->dev,
			"CREATE_CQ returned invalid cqn=%u (max_cq=%u)\n",
			rsp->cqn, vdev->ib_dev.attrs.max_cq);
		ret = -EINVAL;
		goto err_free_entry;
	}

	vcq->cq_handle = rsp->cqn;
	vcq->ibcq.cqe = entries;
	vcq->num_cqe = entries;
	vcq->vq = &vdev->cq_vqs[rsp->cqn];
	vdev->cqs[rsp->cqn] = vcq;

	if (udata) {
		struct vrdma_create_cq_uresp uresp = {};
		struct vrdma_ucontext *uctx;

		if (!attr_bundle || !attr_bundle->context) {
			dev_err(&vdev->vdev->dev,
				"CREATE_CQ missing ucontext: attrs=%px udata=%px\n",
				attr_bundle, udata);
			ret = -EINVAL;
			goto err_free_entry;
		}
		uctx = to_vucontext(attr_bundle->context);

		entry->mmap_type = VRDMA_MMAP_CQ;
		entry->vq = vcq->vq->vq;
		entry->user_buf = vcq->queue;
		entry->ubuf_size = vcq->queue_size;
		entry->dma_dev = vdev->vdev->dev.parent;
		entry->dma_addr = vcq->dma_addr;
		entry->release_user_buf = true;

		uresp.used_off = virtqueue_get_used_addr(vcq->vq->vq) -
				 virtqueue_get_desc_addr(vcq->vq->vq);
		uresp.vq_size = PAGE_ALIGN(vring_size(virtqueue_get_vring_size(vcq->vq->vq),
						      SMP_CACHE_BYTES));
		total_size += uresp.vq_size;

		ret = rdma_user_mmap_entry_insert(&uctx->ibucontext,
						 &entry->rdma_entry,
						 total_size);
		if (ret) {
			dev_err(&vdev->vdev->dev,
				"Failed to insert mmap entry for CQ: %d\n", ret);
			goto err_free_entry;
		}

		uresp.offset = rdma_user_mmap_get_offset(&entry->rdma_entry);
		uresp.cq_phys_addr = virt_to_phys(vcq->queue);
		uresp.num_cqe = entries;
		uresp.num_cvqe = virtqueue_get_vring_size(vcq->vq->vq);
		uresp.cq_size = total_size;

		ret = uverbs_copy_to(attr_bundle, UVERBS_ATTR_UHW_OUT,
				     &uresp, sizeof(uresp));
		if (ret == -ENOENT) {
			if (udata->outlen < sizeof(uresp)) {
				dev_err(&vdev->vdev->dev,
					"CREATE_CQ uhw_out too small: outlen=%zu need=%zu\n",
					udata->outlen, sizeof(uresp));
				ret = -EINVAL;
				goto err_remove_mmap;
			}
			ret = ib_copy_to_udata(udata, &uresp, sizeof(uresp));
		}
		if (ret) {
			dev_err(&vdev->vdev->dev,
				"Failed to copy CQ response: ret=%d outbuf=%px outlen=%zu\n",
				ret, udata->outbuf, udata->outlen);
			goto err_remove_mmap;
		}

		vcq->entry = &entry->rdma_entry;
	} else {
		unsigned int vq_depth = virtqueue_get_vring_size(vcq->vq->vq);
		unsigned int post_n = min_t(unsigned int, entries, vq_depth);

		if (entries > post_n)
			dev_warn(&vdev->vdev->dev,
				 "CQ depth %d > vq depth %u, posting %u buffers\n",
				 entries, vq_depth, post_n);

		for (int i = 0; i < post_n; i++) {
			sg_init_one(&sg, vcq->queue + i, sizeof(struct vrdma_cqe));
			ret = virtqueue_add_inbuf(vcq->vq->vq, &sg, 1,
						  vcq->queue + i, GFP_KERNEL);
			if (ret) {
				dev_err(&vdev->vdev->dev,
					"Failed to add inbuf to CQ vq: %d\n", ret);
				if (ret == -ENOSPC)
					break;
			}
		}
		virtqueue_kick(vcq->vq->vq);
	}

	spin_lock_init(&vcq->lock);

	kfree(rsp);
	kfree(cmd);
	return 0;

err_remove_mmap:
	if (udata && entry) {
		rdma_user_mmap_entry_remove(&entry->rdma_entry);
		vcq->queue = NULL;
		entry = NULL;
	}
err_free_entry:
	if (entry)
		kfree(entry);
err_free_rsp:
	kfree(rsp);
err_free_cmd:
	kfree(cmd);
err_free_queue:
	if (vcq->queue)
		dma_free_coherent(vdev->vdev->dev.parent, vcq->queue_size,
				  vcq->queue, vcq->dma_addr);
err_out:
	atomic_dec(&vdev->num_cq);
	return ret;
}

int vrdma_destroy_cq(struct ib_cq *cq, struct ib_udata *udata)
{
	struct vrdma_cq *vcq = to_vcq(cq);
	struct vrdma_dev *vdev = to_vdev(cq->device);
	struct scatterlist in_sgs;
	struct vrdma_cmd_destroy_cq *cmd;
	int rc;

	(void)udata;

	cmd = kmalloc(sizeof(*cmd), GFP_KERNEL);
	if (!cmd)
		return -ENOMEM;

	cmd->cqn = vcq->cq_handle;
	sg_init_one(&in_sgs, cmd, sizeof(*cmd));

	virtqueue_disable_cb(vcq->vq->vq);

	rc = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_DESTROY_CQ,
				  &in_sgs, NULL);
	if (rc) {
		dev_warn(&vdev->vdev->dev,
			 "Failed to destroy CQ %u: backend error %d\n",
			 vcq->cq_handle, rc);
	}

	while (virtqueue_detach_unused_buf(vcq->vq->vq) != NULL)
		;

	if (vcq->entry) {
		rdma_user_mmap_entry_remove(vcq->entry);
		vcq->entry = NULL;
		vcq->queue = NULL;
	}

	WRITE_ONCE(vdev->cqs[vcq->cq_handle], NULL);

	if (vcq->queue) {
		dma_free_coherent(vdev->vdev->dev.parent, vcq->queue_size,
				  vcq->queue, vcq->dma_addr);
		vcq->queue = NULL;
	}

	atomic_dec(&vdev->num_cq);
	virtqueue_enable_cb(vcq->vq->vq);

	kfree(cmd);
	return 0;
}

int vrdma_alloc_pd(struct ib_pd *ibpd, struct ib_udata *udata)
{
	struct vrdma_pd *pd = to_vpd(ibpd);
	struct ib_device *ibdev = ibpd->device;
	struct vrdma_dev *vdev = to_vdev(ibdev);
	struct vrdma_rsp_create_pd *rsp;
	struct scatterlist out_sgs;
	int ret;

	rsp = kzalloc(sizeof(*rsp), GFP_KERNEL);
	if (!rsp)
		return -ENOMEM;

	sg_init_one(&out_sgs, rsp, sizeof(*rsp));

	ret = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_CREATE_PD,
				   NULL, &out_sgs);
	if (ret) {
		dev_err(&vdev->vdev->dev,
			"Failed to create PD: cmd error %d\n", ret);
		goto err_free;
	}

	pd->pd_handle = rsp->pdn;

	if (udata) {
		struct vrdma_alloc_pd_uresp uresp = {};

		if (ib_copy_to_udata(udata, &uresp, sizeof(uresp))) {
			dev_warn(&vdev->vdev->dev,
				 "Failed to copy PD uresp to userspace\n");
			vrdma_dealloc_pd(ibpd, udata);
			ret = -EFAULT;
			goto err_free;
		}
	}

err_free:
	kfree(rsp);
	return ret;
}

int vrdma_dealloc_pd(struct ib_pd *ibpd, struct ib_udata *udata)
{
	struct vrdma_pd *pd = to_vpd(ibpd);
	struct ib_device *ibdev = ibpd->device;
	struct vrdma_dev *vdev = to_vdev(ibdev);
	struct vrdma_cmd_destroy_pd *cmd;
	struct scatterlist in_sgs;
	int ret;

	(void)udata;

	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (!cmd)
		return -ENOMEM;

	cmd->pdn = pd->pd_handle;
	sg_init_one(&in_sgs, cmd, sizeof(*cmd));

	ret = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_DESTROY_PD,
				   &in_sgs, NULL);
	if (ret) {
		dev_err(&vdev->vdev->dev,
			"Failed to destroy PD %u: backend error %d\n",
			pd->pd_handle, ret);
	}

	kfree(cmd);
	return 0;
}
