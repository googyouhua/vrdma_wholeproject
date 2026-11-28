// SPDX-License-Identifier: GPL-2.0 or BSD-3-Clause

/* Authors: Xiong Weimin <xiongweimin@kylinos.cn> */
/* Copyright 2020.kylinos.cn.All Rights Reserved.*/

#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include "vrdma.h"
#include "vrdma_dev.h"
#include "vrdma_dev_api.h"
#include "vrdma_ib.h"
#include "vrdma_mmap.h"

static ssize_t hca_type_show(struct device *device,
			     struct device_attribute *attr, char *buf)
{
	return sprintf(buf, "VIRTIO-RDMA-%s\n", VIRTIO_RDMA_DRIVER_VER);
}
static DEVICE_ATTR_RO(hca_type);

static ssize_t hw_rev_show(struct device *device,
			   struct device_attribute *attr, char *buf)
{
	return sprintf(buf, "%d\n", VIRTIO_RDMA_HW_REV);
}
static DEVICE_ATTR_RO(hw_rev);

static ssize_t board_id_show(struct device *device,
			     struct device_attribute *attr, char *buf)
{
	return sprintf(buf, "%d\n", VIRTIO_RDMA_BOARD_ID);
}
static DEVICE_ATTR_RO(board_id);

static struct attribute *vrdma_class_attributes[] = {
	&dev_attr_hw_rev.attr,
	&dev_attr_hca_type.attr,
	&dev_attr_board_id.attr,
	NULL,
};

static const struct attribute_group vrdma_attr_group = {
	.attrs = vrdma_class_attributes,
};

static const struct ib_device_ops vrdma_dev_ops = {
	.owner = THIS_MODULE,
	.uverbs_abi_ver = VIRTIO_RDMA_ABI_VERSION,
	.driver_id = RDMA_DRIVER_VIRTIO,

	.get_port_immutable = vrdma_port_immutable,
	.query_device = vrdma_query_device,
	.query_port = vrdma_query_port,
	.query_gid = vrdma_query_gid,
	.get_netdev = vrdma_get_netdev,
	.create_cq = vrdma_create_cq,
	.destroy_cq = vrdma_destroy_cq,
	.alloc_pd = vrdma_alloc_pd,
	.dealloc_pd = vrdma_dealloc_pd,
	.create_qp = vrdma_create_qp,
	.destroy_qp = vrdma_destroy_qp,
	.create_srq = vrdma_create_srq,
	.modify_srq = vrdma_modify_srq,
	.query_srq = vrdma_query_srq,
	.destroy_srq = vrdma_destroy_srq,
	.post_srq_recv = vrdma_post_srq_recv,
	.get_dma_mr = vrdma_get_dma_mr,
	.alloc_mr = vrdma_alloc_mr,
	.dereg_mr = vrdma_dereg_mr,
	.add_gid = vrdma_add_gid,
	.del_gid = vrdma_del_gid,
	.alloc_ucontext = vrdma_alloc_ucontext,
	.dealloc_ucontext = vrdma_dealloc_ucontext,
	.create_ah = vrdma_create_ah,
	.destroy_ah = vrdma_destroy_ah,
	.get_dev_fw_str = vrdma_get_fw_ver_str,
	.get_link_layer = vrdma_port_link_layer,
	.map_mr_sg = vrdma_map_mr_sg,
	.mmap = vrdma_mmap,
	.mmap_free = vrdma_mmap_free,
	.modify_port = vrdma_modify_port,
	.modify_qp = vrdma_modify_qp,
	.poll_cq = vrdma_poll_cq,
	.post_recv = vrdma_post_recv,
	.post_send = vrdma_post_send,
	.query_pkey = vrdma_query_pkey,
	.query_qp = vrdma_query_qp,
	.reg_user_mr = vrdma_reg_user_mr,
	.req_notify_cq = vrdma_req_notify_cq,

	.device_group = &vrdma_attr_group,

	INIT_RDMA_OBJ_SIZE(ib_ah, vrdma_ah, ibah),
	INIT_RDMA_OBJ_SIZE(ib_cq, vrdma_cq, ibcq),
	INIT_RDMA_OBJ_SIZE(ib_pd, vrdma_pd, ibpd),
	INIT_RDMA_OBJ_SIZE(ib_qp, vrdma_qp, ibqp),
	INIT_RDMA_OBJ_SIZE(ib_srq, vrdma_srq, ibsrq),
	INIT_RDMA_OBJ_SIZE(ib_ucontext, vrdma_ucontext, ibucontext),		
};

/**
 * vrdma_register_ib_device - Register the vRDMA device with IB core
 * @vrdev: The vRDMA device to register
 *
 * Initializes the ib_device structure and registers it with the InfiniBand
 * core subsystem. Must be called after queues are initialized.
 *
 * Returns 0 on success, or negative errno.
 */
int vrdma_register_ib_device(struct vrdma_dev *vrdev)
{
    struct ib_device *ibdev;
    struct device *dma_dev;
    int ret;

    if (!vrdev) {
        pr_err("Invalid vrdev pointer\n");
        return -EINVAL;
    }

    ibdev = &vrdev->ib_dev;

    /* --- Step 1: Initialize static device properties --- */

    ibdev->dev.parent = &vrdev->vdev->dev;  /* Point to virtio device */

    ibdev->node_type = RDMA_NODE_IB_CA;
    strncpy(ibdev->node_desc, "VirtIO RDMA", sizeof(ibdev->node_desc));

    ibdev->phys_port_cnt = 1;         /* Assume single port */
    ibdev->num_comp_vectors = 1;      /* One completion vector */

    /* --- Step 2: Set user verbs command mask --- */

    ibdev->uverbs_cmd_mask =
        BIT_ULL(IB_USER_VERBS_CMD_GET_CONTEXT) |
        BIT_ULL(IB_USER_VERBS_CMD_CREATE_COMP_CHANNEL) |
        BIT_ULL(IB_USER_VERBS_CMD_QUERY_DEVICE) |
        BIT_ULL(IB_USER_VERBS_CMD_QUERY_PORT) |
        BIT_ULL(IB_USER_VERBS_CMD_ALLOC_PD) |
        BIT_ULL(IB_USER_VERBS_CMD_DEALLOC_PD) |
        BIT_ULL(IB_USER_VERBS_CMD_CREATE_QP) |
        BIT_ULL(IB_USER_VERBS_CMD_MODIFY_QP) |
        BIT_ULL(IB_USER_VERBS_CMD_QUERY_QP) |
        BIT_ULL(IB_USER_VERBS_CMD_DESTROY_QP) |
        BIT_ULL(IB_USER_VERBS_CMD_CREATE_SRQ) |
        BIT_ULL(IB_USER_VERBS_CMD_MODIFY_SRQ) |
        BIT_ULL(IB_USER_VERBS_CMD_QUERY_SRQ) |
        BIT_ULL(IB_USER_VERBS_CMD_DESTROY_SRQ) |
        BIT_ULL(IB_USER_VERBS_CMD_POST_SRQ_RECV) |
        BIT_ULL(IB_USER_VERBS_CMD_POST_SEND) |
        BIT_ULL(IB_USER_VERBS_CMD_POST_RECV) |
        BIT_ULL(IB_USER_VERBS_CMD_CREATE_CQ) |
        BIT_ULL(IB_USER_VERBS_CMD_DESTROY_CQ) |
        BIT_ULL(IB_USER_VERBS_CMD_POLL_CQ) |
        BIT_ULL(IB_USER_VERBS_CMD_REQ_NOTIFY_CQ) |
        BIT_ULL(IB_USER_VERBS_CMD_REG_MR) |
        BIT_ULL(IB_USER_VERBS_CMD_DEREG_MR) |
        BIT_ULL(IB_USER_VERBS_CMD_CREATE_AH) |
        BIT_ULL(IB_USER_VERBS_CMD_MODIFY_AH) |
        BIT_ULL(IB_USER_VERBS_CMD_QUERY_AH) |
        BIT_ULL(IB_USER_VERBS_CMD_DESTROY_AH);

    /* --- Step 3: Attach device operation vectors --- */
    ib_set_device_ops(ibdev, &vrdma_dev_ops);

    /* --- Step 4: Bind to netdev (optional, for RoCE) --- */
    if (vrdev->netdev) {
        ib_device_set_netdev(ibdev, vrdev->netdev, 1); /* Port 1 */
    }

    /* --- Step 5: Register with IB core --- */
    
    dma_dev = vrdev->vdev->dev.parent;
    if (dma_dev && !dma_dev->dma_parms)
        dma_dev = NULL;

    ret = ib_register_device(ibdev, "vrdma%d", dma_dev);
     
	if (ret) {
        pr_err("Failed to register vRDMA device with IB core: %d\n", ret);
        return ret;
    }

    /* Set GUID: Use MAC-like identifier derived from device info (example) */
    memcpy(&ibdev->node_guid, ibdev->name, 6);	

    pr_info("Successfully registered vRDMA device as '%s'\n", dev_name(&ibdev->dev));
    return 0;
}

/**
 * vrdma_unregister_ib_device - Safely unregister IB device
 * @vrdev: The vRDMA device to unregister
 *
 * This function unregisters the IB device from the core stack,
 * ensuring that all client references are dropped before returning.
 */
void vrdma_unregister_ib_device(struct vrdma_dev *vrdev)
{
    if (!vrdev) {
        pr_err("%s: invalid vrdev\n", __func__);
        return;
    }

    if (!vrdev->ib_dev.dev.parent) {
        pr_warn("%s: IB device not registered or already unregistered\n", __func__);
        return;
    }

    /*
     * Step 2: Unregister from IB core.
     * This will:
     *   - Send IB_EVENT_DEVICE_REMOVAL to all users
     *   - Block until all file descriptors (ucontext, etc.) are released
     *   - Wait for refcount to drop to zero
     */
    ib_unregister_device(&vrdev->ib_dev);
}
