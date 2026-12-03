// SPDX-License-Identifier: GPL-2.0 or BSD-3-Clause

/* Authors: Xiong Weimin <xiongweimin@kylinos.cn> */
/* Copyright 2020.kylinos.cn.All Rights Reserved.*/

#include <linux/etherdevice.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <rdma/ib_mad.h>

#include "vrdma.h"
#include "vrdma_dev_api.h"

static struct scatterlist *vrdma_init_sg(void *buf, unsigned long nbytes)
{
	struct scatterlist *need_sg;
	int num_page = 0;
	unsigned long offset;
	void *ptr;

	if (is_vmalloc_addr(buf)) {
		int i;
		unsigned long remaining = nbytes;

		ptr = buf;
		offset = offset_in_page(ptr);
		num_page = 1;
		if (offset + nbytes > PAGE_SIZE)
			num_page += (offset + nbytes - PAGE_SIZE + PAGE_SIZE - 1) /
				    PAGE_SIZE;

		need_sg = kmalloc_array(num_page, sizeof(*need_sg), GFP_ATOMIC);
		if (!need_sg)
			return NULL;

		sg_init_table(need_sg, num_page);

		for (i = 0; i < num_page; i++) {
			struct page *page;
			unsigned int len;
			unsigned int off_in_page;

			off_in_page = offset_in_page(ptr);
			len = min((unsigned long)(PAGE_SIZE - off_in_page), remaining);

			page = vmalloc_to_page(ptr);
			if (!page) {
				kfree(need_sg);
				return NULL;
			}

			sg_set_page(&need_sg[i], page, len, off_in_page);

			ptr += len;
			remaining -= len;
		}
	} else {
		need_sg = kmalloc(sizeof(*need_sg), GFP_ATOMIC);
		if (!need_sg)
			return NULL;

		sg_init_one(need_sg, buf, nbytes);
	}

	return need_sg;
}

int vrdma_port_immutable(struct ib_device *ibdev, u32 port_num,
			 struct ib_port_immutable *immutable)
{
	struct ib_port_attr attr;
	int ret;

	ret = ib_query_port(ibdev, port_num, &attr);
	if (ret)
		return ret;

	/*
	 * Keep the RoCE UDP-encap capability here so ib_core builds the GID
	 * cache and calls the driver's add_gid() for the netdev-derived GIDs.
	 * vrdma_alloc_ucontext() switches the port to RDMA_CORE_CAP_PROT_IB
	 * before userspace can issue modify_qp/create_ah, so the AH type is IB
	 * and ib_core does not try Ethernet ARP for a cross-VM GRH.  There is
	 * no real Ethernet underlay for this virtual device.
	 */
	immutable->core_cap_flags = RDMA_CORE_PORT_VIRTIO;
	immutable->pkey_tbl_len = attr.pkey_tbl_len;
	immutable->gid_tbl_len = attr.gid_tbl_len;
	immutable->max_mad_size = IB_MGMT_MAD_SIZE;

	return 0;
}

int vrdma_query_device(struct ib_device *ibdev,
		       struct ib_device_attr *ib_dev_attr,
		       struct ib_udata *udata)
{
	if (udata->inlen || udata->outlen)
		return -EINVAL;

	*ib_dev_attr = to_vdev(ibdev)->attr;
	return 0;
}

int vrdma_query_port(struct ib_device *ibdev, u32 port,
		     struct ib_port_attr *props)
{
	struct vrdma_dev *vdev = to_vdev(ibdev);
	struct vrdma_cmd_query_port *cmd;
	struct vrdma_port_attr port_attr;
	struct scatterlist in_sgl, *out_sgl;
	int ret;

	memset(&port_attr, 0, sizeof(port_attr));

	cmd = kmalloc(sizeof(*cmd), GFP_ATOMIC);
	if (!cmd)
		return -ENOMEM;

	out_sgl = vrdma_init_sg(&port_attr, sizeof(port_attr));
	if (!out_sgl) {
		kfree(cmd);
		return -ENOMEM;
	}

	cmd->port = port;
	sg_init_one(&in_sgl, cmd, sizeof(*cmd));

	ret = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_QUERY_PORT, &in_sgl,
				   out_sgl);
	if (!ret) {
		props->state = port_attr.state;
		props->max_mtu = port_attr.max_mtu;
		props->active_mtu = port_attr.active_mtu;
		props->phys_mtu = port_attr.phys_mtu;
		props->gid_tbl_len = port_attr.gid_tbl_len;
		props->port_cap_flags = port_attr.port_cap_flags;
		props->max_msg_sz = port_attr.max_msg_sz;
		props->bad_pkey_cntr = port_attr.bad_pkey_cntr;
		props->qkey_viol_cntr = port_attr.qkey_viol_cntr;
		props->pkey_tbl_len = port_attr.pkey_tbl_len;
		props->active_width = port_attr.active_width;
		props->active_speed = port_attr.active_speed;
		props->phys_state = port_attr.phys_state;

		props->ip_gids = 1;
		props->sm_lid = 0;
		/*
		 * Synthetic LID for the virtual IB port.  There is no SM, so
		 * sm_lid and lmc stay zero, but userspace (e.g.
		 * ibv_rc_pingpong) rejects an IB port whose lid is zero.
		 * Routing is by QP number / GID, never by this LID.
		 */
		props->lid = vrdma_port_link_layer(ibdev, port) ==
				     IB_LINK_LAYER_INFINIBAND ? 1 : 0;
		props->lmc = 0;
		props->max_vl_num = 1;
		props->sm_sl = 0;
		props->subnet_timeout = 0;
		props->init_type_reply = 0;
		props->port_cap_flags2 = 0;
	} else {
		dev_err(&vdev->vdev->dev,
			"QUERY_PORT rsp failed ret=%d port=%u sizeof(cmd)=%zu sizeof(port_attr)=%zu\n",
			ret, port, sizeof(*cmd), sizeof(port_attr));
	}

	kfree(out_sgl);
	kfree(cmd);

	return ret;
}

static void vrdma_link_local_gid_from_mac(union ib_gid *gid,
					  const unsigned char *mac)
{
	memset(gid, 0, sizeof(*gid));
	gid->global.subnet_prefix = cpu_to_be64(0xfe80000000000000ULL);
	gid->raw[8] = mac[0] ^ 0x02;
	gid->raw[9] = mac[1];
	gid->raw[10] = mac[2];
	gid->raw[11] = 0xff;
	gid->raw[12] = 0xfe;
	gid->raw[13] = mac[3];
	gid->raw[14] = mac[4];
	gid->raw[15] = mac[5];
}

int vrdma_query_gid(struct ib_device *ibdev, u32 port_num, int index,
		    union ib_gid *gid)
{
	struct vrdma_dev *vdev = to_vdev(ibdev);

	if (!gid || port_num != 1 || index < 0)
		return -EINVAL;

	memset(gid, 0, sizeof(*gid));

	/* Expose only one non-zero GID for kernel clients (index 0). */
	if (index != 0)
		return 0;

	if (!vdev->netdev || !is_valid_ether_addr(vdev->netdev->dev_addr))
		return -EADDRNOTAVAIL;

	vrdma_link_local_gid_from_mac(gid, vdev->netdev->dev_addr);
	return 0;
}

struct net_device *vrdma_get_netdev(struct ib_device *ibdev, u32 port_num)
{
	struct vrdma_dev *vrdev = to_vdev(ibdev);

	(void)port_num;
	return vrdev->netdev;
}
