// SPDX-License-Identifier: GPL-2.0 or BSD-3-Clause

/* Authors: Xiong Weimin <xiongweimin@kylinos.cn> */
/* Copyright 2020.kylinos.cn.All Rights Reserved.*/

#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/virtio.h>
#include <linux/virtio_ring.h>

#include "vrdma.h"
#include "vrdma_dev_api.h"

static const char *const cmd_str[] = {
	[VIRTIO_RDMA_CMD_ILLEGAL]		= "ILLEGAL",
	[VIRTIO_RDMA_CMD_QUERY_PORT]		= "QUERY_PORT",
	[VIRTIO_RDMA_CMD_CREATE_CQ]		= "CREATE_CQ",
	[VIRTIO_RDMA_CMD_DESTROY_CQ]		= "DESTROY_CQ",
	[VIRTIO_RDMA_CMD_CREATE_PD]		= "CREATE_PD",
	[VIRTIO_RDMA_CMD_DESTROY_PD]		= "DESTROY_PD",
	[VIRTIO_RDMA_CMD_GET_DMA_MR]		= "GET_DMA_MR",
	[VIRTIO_RDMA_CMD_CREATE_MR]		= "CREATE_MR",
	[VIRTIO_RDMA_CMD_MAP_MR_SG]		= "MAP_MR_SG",
	[VIRTIO_RDMA_CMD_REG_USER_MR]		= "REG_USER_MR",
	[VIRTIO_RDMA_CMD_DEREG_MR]		= "DEREG_MR",
	[VIRTIO_RDMA_CMD_CREATE_QP]		= "CREATE_QP",
	[VIRTIO_RDMA_CMD_MODIFY_QP]		= "MODIFY_QP",
	[VIRTIO_RDMA_CMD_QUERY_QP]		= "QUERY_QP",
	[VIRTIO_RDMA_CMD_DESTROY_QP]		= "DESTROY_QP",
	[VIRTIO_RDMA_CMD_QUERY_PKEY]		= "QUERY_PKEY",
	[VIRTIO_RDMA_CMD_ADD_GID]		= "ADD_GID",
	[VIRTIO_RDMA_CMD_DEL_GID]		= "DEL_GID",
	[VIRTIO_RDMA_CMD_REQ_NOTIFY_CQ]		= "REQ_NOTIFY_CQ",
	[VIRTIO_RDMA_CMD_CREATE_SRQ]		= "CREATE_SRQ",
	[VIRTIO_RDMA_CMD_MODIFY_SRQ]		= "MODIFY_SRQ",
	[VIRTIO_RDMA_CMD_QUERY_SRQ]		= "QUERY_SRQ",
	[VIRTIO_RDMA_CMD_DESTROY_SRQ]		= "DESTROY_SRQ",
	[VIRTIO_RDMA_CMD_POST_SRQ_RECV]		= "POST_SRQ_RECV",
};

void ib_qp_cap_to_vrdma(struct vrdma_qp_cap *dst,
			const struct ib_qp_cap *src)
{
	dst->max_send_wr = src->max_send_wr;
	dst->max_recv_wr = src->max_recv_wr;
	dst->max_send_sge = src->max_send_sge;
	dst->max_recv_sge = src->max_recv_sge;
	dst->max_inline_data = src->max_inline_data;
}

void ib_global_route_to_vrdma(struct vrdma_global_route *dst,
			      const struct ib_global_route *src)
{
	dst->dgid = src->dgid;
	dst->flow_label = src->flow_label;
	dst->sgid_index = src->sgid_index;
	dst->hop_limit = src->hop_limit;
	dst->traffic_class = src->traffic_class;
}

void rdma_ah_attr_to_vrdma(struct vrdma_ah_attr *dst,
			   const struct rdma_ah_attr *src)
{
	ib_global_route_to_vrdma(&dst->grh, rdma_ah_read_grh(src));
	dst->sl = rdma_ah_get_sl(src);
	dst->static_rate = rdma_ah_get_static_rate(src);
	dst->port_num = rdma_ah_get_port_num(src);
	dst->ah_flags = rdma_ah_get_ah_flags(src);
	memcpy(&dst->roce, &src->roce, sizeof(struct roce_ah_attr));
}

void vrdma_to_ib_global_route(struct ib_global_route *dst,
			      const struct vrdma_global_route *src)
{
	dst->dgid = src->dgid;
	dst->flow_label = src->flow_label;
	dst->sgid_index = src->sgid_index;
	dst->hop_limit = src->hop_limit;
	dst->traffic_class = src->traffic_class;
}

void vrdma_to_ib_qp_cap(struct ib_qp_cap *dst,
			const struct vrdma_qp_cap *src)
{
	dst->max_send_wr = src->max_send_wr;
	dst->max_recv_wr = src->max_recv_wr;
	dst->max_send_sge = src->max_send_sge;
	dst->max_recv_sge = src->max_recv_sge;
	dst->max_inline_data = src->max_inline_data;
}

void vrdma_to_rdma_ah_attr(struct rdma_ah_attr *dst,
			   const struct vrdma_ah_attr *src)
{
	vrdma_to_ib_global_route(rdma_ah_retrieve_grh(dst), &src->grh);
	rdma_ah_set_sl(dst, src->sl);
	rdma_ah_set_static_rate(dst, src->static_rate);
	rdma_ah_set_port_num(dst, src->port_num);
	rdma_ah_set_ah_flags(dst, src->ah_flags);
	memcpy(&dst->roce, &src->roce, sizeof(struct roce_ah_attr));
}

int vrdma_exec_verbs_cmd(struct vrdma_dev *vrdev, int verbs_cmd,
			 struct scatterlist *verbs_in,
			 struct scatterlist *verbs_out)
{
	struct device *log_dev = vrdev->netdev ? &vrdev->netdev->dev
					      : &vrdev->vdev->dev;
	struct virtqueue *vq = vrdev->ctrl_vq;
	struct verbs_ctrl_buf *ctrl_buf;
	struct scatterlist hdr_sg, status_sg;
	struct scatterlist *sgs[4];
	const char *cmd_name = "UNKNOWN";
	unsigned int out_num = 1, in_num = 1;
	unsigned int len;
	unsigned long deadline;
	void *token;
	int ret;
	bool submitted = false;

	if (verbs_cmd >= 0 && verbs_cmd < ARRAY_SIZE(cmd_str) && cmd_str[verbs_cmd])
		cmd_name = cmd_str[verbs_cmd];

	if (unlikely(!vq)) {
		dev_err(log_dev, "Missing control virtqueue\n");
		return -EINVAL;
	}

	ctrl_buf = kzalloc(sizeof(*ctrl_buf), GFP_KERNEL);
	if (!ctrl_buf)
		return -ENOMEM;

	ctrl_buf->cmd = verbs_cmd;
	ctrl_buf->status = 0x01;

	sg_init_one(&hdr_sg, &ctrl_buf->cmd, sizeof(ctrl_buf->cmd));
	sgs[0] = &hdr_sg;

	if (verbs_in) {
		sgs[1] = verbs_in;
		in_num++;
	}

	sg_init_one(&status_sg, &ctrl_buf->status, sizeof(ctrl_buf->status));
	sgs[in_num] = &status_sg;

	if (verbs_out) {
		sgs[in_num + 1] = verbs_out;
		out_num++;
	}

	mutex_lock(&vrdev->ctrl_lock);

	while ((token = virtqueue_get_buf(vq, &len)) != NULL) {
		dev_warn(log_dev,
			 "CVQ drained stale completion before cmd=%s(%d): token=%px len=%u\n",
			 cmd_name, verbs_cmd, token, len);
		kfree(token);
	}

	ret = virtqueue_add_sgs(vq, sgs, in_num, out_num, ctrl_buf, GFP_KERNEL);
	if (ret) {
		dev_err(log_dev, "CVQ add cmd=%s(%d) failed: %d\n",
			cmd_name, verbs_cmd, ret);
		goto unlock;
	}
	submitted = true;

	virtqueue_kick(vq);

	deadline = jiffies + msecs_to_jiffies(VRDMA_COMM_TIMEOUT_MS);
	ret = -ETIMEDOUT;
	do {
		token = virtqueue_get_buf(vq, &len);
		if (token) {
			if (token != ctrl_buf) {
				dev_warn(log_dev,
					 "CVQ skipped stale completion while waiting cmd=%s(%d): token=%px len=%u\n",
					 cmd_name, verbs_cmd, token, len);
				kfree(token);
				continue;
			}
			ret = 0;
			break;
		}
		if (unlikely(virtqueue_is_broken(vq))) {
			dev_err(log_dev,
				"CVQ broken while waiting cmd=%s(%d) status=%u\n",
				cmd_name, verbs_cmd, ctrl_buf->status);
			ret = -EIO;
			break;
		}
		usleep_range(50, 100);
	} while (time_before(jiffies, deadline));

	if (ret == -ETIMEDOUT)
		dev_err(log_dev,
			"CVQ timeout cmd=%s(%d) status=%u broken=%d timeout_ms=%u\n",
			cmd_name, verbs_cmd, ctrl_buf->status,
			virtqueue_is_broken(vq), VRDMA_COMM_TIMEOUT_MS);

unlock:
	mutex_unlock(&vrdev->ctrl_lock);

	if (ret == 0 && ctrl_buf->status != VRDMA_CTRL_OK) {
		dev_err(log_dev, "EXEC cmd %s failed: status=%d\n",
			cmd_name, ctrl_buf->status);
		ret = -EIO;
	} else if (ret != 0) {
		dev_err(log_dev, "EXEC cmd %s failed: ret=%d\n",
			cmd_name, ret);
	}

	if (submitted && ret == -ETIMEDOUT) {
		dev_err(log_dev,
			"CVQ leaking timed-out buffer for cmd=%s(%d) to avoid backend DMA use-after-free\n",
			cmd_name, verbs_cmd);
		return ret;
	}

	kfree(ctrl_buf);
	return ret;
}
