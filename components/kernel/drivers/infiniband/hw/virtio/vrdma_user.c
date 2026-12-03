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

#define VRTIO_RDMA_PAGE_PER_TBL 512
#define VRDMA_MAX_PAGES         512 * 512

/**
 * vrdma_add_gid - Add a GID (Global Identifier) entry to the hardware
 * @attr:	GID attribute containing port, index, GID value, and GID type
 * @context:	Pointer to store driver-specific context (unused in vRDMA)
 *
 * This callback is invoked by the RDMA core when a GID table entry is added,
 * either manually via sysfs or automatically during IPv6 address assignment.
 *
 * The function sends VIRTIO_RDMA_CMD_ADD_GID to the backend device to register
 * the GID at the specified index and port. This allows the device to use this
 * GID for RoCE traffic (e.g., as source in GRH).
 *
 * Note: The @context parameter is unused in vRDMA drivers since no additional
 * per-GID software state is maintained.
 *
 * Context: Can sleep (called in process context).
 * Return:
 * * 0 on success
 * * -ENOMEM if kmalloc fails
 * * -EIO if device command fails
 */
int vrdma_add_gid(const struct ib_gid_attr *attr, void **context)
{
	struct vrdma_dev *vdev = to_vdev(attr->device);
	struct vrdma_cmd_add_gid *cmd;
	struct scatterlist in;
	int rc;

	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (!cmd)
		return -ENOMEM;

	/* Fill command parameters */
	memcpy(cmd->gid, attr->gid.raw, sizeof(cmd->gid));
	cmd->index = attr->index;
	cmd->port_num = attr->port_num;
	cmd->gid_type = attr->gid_type; /* e.g., IB_GID_TYPE_ROCE or IB_GID_TYPE_ROCE_UDP_ENCAP */

	sg_init_one(&in, cmd, sizeof(*cmd));

	/* Send command to backend */
	rc = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_ADD_GID, &in, NULL);
	if (rc)
		dev_err(&vdev->vdev->dev,
			"ADD_GID failed: port=%u index=%u type=%d, err=%d\n",
			attr->port_num, attr->index, attr->gid_type, rc);

	kfree(cmd);
	return rc ? -EIO : 0;
}

/**
 * vrdma_del_gid - Remove a GID entry from the hardware
 * @attr:	GID attribute specifying which GID to delete (by index/port)
 * @context:	Driver-specific context (passed from add_gid; unused here)
 *
 * This callback is called when a GID is removed from the GID table.
 * It notifies the backend device to invalidate the GID mapping at the given index.
 *
 * The @context pointer is ignored because vRDMA does not maintain per-GID software state.
 *
 * Context: Can sleep (process context).
 * Return:
 * * 0 on success
 * * -ENOMEM if allocation fails
 * * -EIO if device command fails
 */
int vrdma_del_gid(const struct ib_gid_attr *attr, void **context)
{
	struct vrdma_dev *vdev = to_vdev(attr->device);
	struct vrdma_cmd_del_gid *cmd;
	struct scatterlist in;
	int rc;

	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (!cmd)
		return -ENOMEM;

	/* Only index and port are needed to identify the GID */
	cmd->index = attr->index;
	cmd->port_num = attr->port_num;

	sg_init_one(&in, cmd, sizeof(*cmd));

	/* Send command to backend */
	rc = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_DEL_GID, &in, NULL);
	if (rc)
		dev_err(&vdev->vdev->dev,
			"DEL_GID failed: port=%u index=%u, err=%d\n",
			attr->port_num, attr->index, rc);

	kfree(cmd);
	return rc ? -EIO : 0;
}

int vrdma_alloc_ucontext(struct ib_ucontext *uctx, struct ib_udata *udata)
{
	struct vrdma_ucontext *vuc = to_vucontext(uctx);
	struct vrdma_dev *vdev = to_vdev(uctx->device);
	u32 port = rdma_start_port(&vdev->ib_dev);

	vuc->dev = vdev;

	/*
	 * The GID cache/add_gid work has run while the port advertised RoCE
	 * capabilities (see vrdma_port_immutable).  Userspace cannot issue
	 * modify_qp/create_ah before open_device allocates the ucontext, so
	 * switch the protocol to native IB here: rdma_ah_find_type() then
	 * returns IB and _ib_modify_qp() skips ib_resolve_eth_dmac(), which
	 * would otherwise block in ARP for a cross-VM GRH.
	 */
	if (port < vdev->ib_dev.phys_port_cnt + rdma_start_port(&vdev->ib_dev))
		vdev->ib_dev.port_data[port].immutable.core_cap_flags =
			RDMA_CORE_CAP_PROT_IB |
			RDMA_CORE_CAP_IB_MAD |
			RDMA_CORE_CAP_IB_CM |
			RDMA_CORE_CAP_AF_IB;

	return 0;
}

void vrdma_dealloc_ucontext(struct ib_ucontext *ibcontext)
{
}

/**
 * vrdma_create_ah - Create an Address Handle (AH) for RoCE communication
 * @ibah:	IB address handle to initialize
 * @init_attr:	AH initialization attributes
 * @udata:	User data (unused in vRDMA)
 *
 * This function creates a software-only Address Handle (AH), which represents
 * a remote destination for UD or RC QP sends. Since this is a virtualized driver,
 * no hardware command is sent; instead, the AH context is stored locally in
 * struct vrdma_ah for later use during packet construction.
 *
 * The AH must:
 *   - Be IB or RoCE type
 *   - Contain GRH (Global Routing Header)
 *   - Not be multicast (currently unsupported)
 *
 * Also enforces device limit on maximum number of active AHs via atomic counter.
 *
 * Context: Can sleep (called in process context).
 * Return:
 * * 0 on success
 * * -EINVAL if attributes are invalid
 * * -ENOMEM if AH limit exceeded
 */
int vrdma_create_ah(struct ib_ah *ibah,
		    struct rdma_ah_init_attr *init_attr,
		    struct ib_udata *udata)
{
	struct vrdma_dev *vdev = to_vdev(ibah->device);
	struct vrdma_ah *ah = to_vah(ibah);
	const struct ib_global_route *grh;
	u32 port_num = rdma_ah_get_port_num(init_attr->ah_attr);

	/* Must have GRH enabled */
	if (!(rdma_ah_get_ah_flags(init_attr->ah_attr) & IB_AH_GRH))
		return -EINVAL;

	grh = rdma_ah_read_grh(init_attr->ah_attr);

	/* The virtual fabric routes by GRH; accept both IB and RoCE AH types. */
	if (init_attr->ah_attr->type != RDMA_AH_ATTR_TYPE_ROCE &&
	    init_attr->ah_attr->type != RDMA_AH_ATTR_TYPE_IB)
		return -EINVAL;

	if (rdma_is_multicast_addr((struct in6_addr *)grh->dgid.raw)) {
		dev_dbg(&vdev->vdev->dev, "Multicast GID not supported in AH\n");
		return -EINVAL;
	}

	/* Enforce max_ah limit using atomic increment with barrier */
	if (!atomic_add_unless(&vdev->num_ah, 1, vdev->ib_dev.attrs.max_ah)) {
		dev_dbg(&vdev->vdev->dev, "Exceeded max number of AHs (%u)\n",
			vdev->ib_dev.attrs.max_ah);
		return -ENOMEM;
	}

	/* Initialize AV (Address Vector) with relevant fields */
	ah->av.port = port_num;
	ah->av.pdn = to_vpd(ibah->pd)->pd_handle;         /* Protection Domain Number */
	ah->av.gid_index = grh->sgid_index;               /* Source GID table index */
	ah->av.hop_limit = grh->hop_limit;
	ah->av.sl_tclass_flowlabel = (u32)(grh->traffic_class << 20) |
				      (grh->flow_label & 0xfffff); /* 8-bit SL + 20-bit flow label */

	memcpy(ah->av.dgid, grh->dgid.raw, sizeof(ah->av.dgid));        /* 128-bit Dest GID */
	memcpy(ah->av.dmac, init_attr->ah_attr->roce.dmac, ETH_ALEN);    /* Next-hop MAC */

	return 0;
}

/**
 * vrdma_destroy_ah - Destroy an Address Handle
 * @ibah:	The IB address handle to destroy
 * @flags:	Destroy flags (e.g., for deferred cleanup; unused here)
 *
 * This callback releases the software state associated with an AH.
 * It decrements the per-device AH counter to allow new AH creation.
 *
 * No hardware interaction is needed since AHs are purely software constructs
 * in this virtio-rdma implementation.
 *
 * Context: Can sleep (process context). May be called from RCU read-side critical section.
 * Return: Always returns 0 (success).
 */
int vrdma_destroy_ah(struct ib_ah *ibah, u32 flags)
{
	struct vrdma_dev *vdev = to_vdev(ibah->device);

	atomic_dec(&vdev->num_ah);

	return 0;
}

void vrdma_get_fw_ver_str(struct ib_device *device, char *str)
{
	snprintf(str, IB_FW_VERSION_NAME_MAX, "%d.%d.%d\n", 1, 0, 0);
}

enum rdma_link_layer vrdma_port_link_layer(struct ib_device *ibdev,
					   u32 port)
{
	/*
	 * The vRDMA fabric is a software GID-routed overlay; it has no real
	 * Ethernet L2 underlay.  Advertising Ethernet makes ib_core treat
	 * user AH attributes as RoCE and run neighbour/ARP resolution for the
	 * destination GID on modify_qp.  A cross-VM peer GID is not on the
	 * local L2, so that resolution times out (-ETIMEDOUT) even though the
	 * backend routes the QP by GID.  Report IB so ib_core passes the GRH
	 * straight through to the driver.
	 */
	return IB_LINK_LAYER_INFINIBAND;
}

/**
 * vrdma_set_page - Callback to collect physical pages from scatterlist
 * @ibmr:	Memory region being mapped
 * @addr:	Physical address of the current page
 *
 * This function is called by ib_sg_to_pages() for each page in the SG list.
 * It stores the physical address into a two-level page table:
 *   - Level 1: Array of pointers to L2 tables (512 entries each)
 *   - Level 2: Each holds up to 512 page addresses
 *
 * The layout allows efficient DMA mapping of large MRs without allocating one huge array.
 *
 * Context: Called from ib_sg_to_pages(); may sleep if GFP_KERNEL used internally.
 * Return:
 * * 0 on success
 * * -ENOMEM if number of pages exceeds pre-allocated limit
 */
static int vrdma_set_page(struct ib_mr *ibmr, u64 addr)
{
	struct vrdma_mr *mr = to_vmr(ibmr);

	if (mr->npages >= mr->max_pages) {
		pr_debug("vRDMA: too many pages for MR (max=%u)\n", mr->max_pages);
		return -ENOMEM;
	}

	/* Two-level indexing: [L1 index][L2 offset] */
	mr->pages_k[mr->npages / VRTIO_RDMA_PAGE_PER_TBL][mr->npages % VRTIO_RDMA_PAGE_PER_TBL] = addr;
	mr->npages++;
	return 0;
}

/**
 * vrdma_map_mr_sg - Map scatter-gather list into MR's page table and notify device
 * @ibmr:	The memory region to map
 * @sg:		Scatterlist describing user/kernel memory chunks
 * @sg_nents:	Number of entries in sg
 * @sg_offset:	Optional offset within first sg element (ignored here)
 *
 * This function:
 *   1. Walks the SG list via ib_sg_to_pages()
 *   2. Populates software page table using vrdma_set_page()
 *   3. Sends VIRTIO_RDMA_CMD_MAP_MR_SG to inform backend about IOVA range and page list
 *
 * Note: The actual DMA mapping was already done during ib_umem_get() or get_dma_mr().
 *       This only sets up hardware-visible metadata.
 *
 * Context: Can sleep (called in process context).
 * Return:
 * * Number of successfully mapped sg entries (>0)
 * * Negative errno on failure
 */
int vrdma_map_mr_sg(struct ib_mr *ibmr, struct scatterlist *sg,
		    int sg_nents, unsigned int *sg_offset)
{
	struct vrdma_dev *vdev = to_vdev(ibmr->device);
	struct vrdma_mr *mr = to_vmr(ibmr);
	struct vrdma_cmd_map_mr_sg *cmd;
	struct vrdma_rsp_map_mr_sg *rsp;
	struct scatterlist in, out;
	int mapped;

	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (!cmd)
		return -ENOMEM;

	rsp = kzalloc(sizeof(*rsp), GFP_KERNEL);
	if (!rsp) {
		kfree(cmd);
		return -ENOMEM;
	}

	/* Reset page counter before traversal */
	mr->npages = 0;

	/* Use RDMA core helper to walk SG and call vrdma_set_page() per page */
	mapped = ib_sg_to_pages(ibmr, sg, sg_nents, sg_offset, vrdma_set_page);
	if (mapped < 0) {
		dev_err(&vdev->vdev->dev, "Failed to map SG to pages: %d\n", mapped);
		kfree(rsp);
		kfree(cmd);
		return mapped;
	}

	/* Prepare command for device notification */
	cmd->mrn = mr->mr_handle;
	cmd->start = ibmr->iova;
	cmd->length = ibmr->length;
	cmd->npages = mr->npages;
	cmd->pages = mr->dma_pages; /* Pre-DMA-mapped array of page addrs */

	sg_init_one(&in, cmd, sizeof(*cmd));
	sg_init_one(&out, rsp, sizeof(*rsp));

	/* Notify backend about new mapping (optional optimization) */
	int rc = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_MAP_MR_SG, &in, &out);
	if (rc) {
		dev_err(&vdev->vdev->dev,
			"VIRTIO_RDMA_CMD_MAP_MR_SG failed for mrn=0x%x, err=%d\n",
			mr->mr_handle, rc);
		rc = -EIO;
		goto out_free;
	}

	/* Success: return number of processed sg entries */
	kfree(rsp);
	kfree(cmd);
	return mapped;

out_free:
	kfree(rsp);
	kfree(cmd);
	return rc;
}

/**
 * vrdma_mmap - Map device memory (vring, ubuf, doorbell) into user space
 * @ctx:	User's RDMA context
 * @vma:	VMA describing the mapping request
 *
 * Maps memory regions associated with QP/CQ virtqueues into user space.
 * Supports three components:
 *   - vring descriptors (shared ring buffer)
 *   - user buffer (optional data exchange area)
 *   - fast doorbell page (if enabled)
 *
 * Uses PFN-based remapping for normal memory and I/O remapping for doorbells.
 *
 * Context: Called during mmap() in process context.
 * Return:
 * * 0 on success
 * * -EINVAL for invalid parameters or layout mismatch
 * * -EAGAIN/-EFAULT if remap fails
 */
int vrdma_mmap(struct ib_ucontext *ctx, struct vm_area_struct *vma)
{
	struct vrdma_ucontext *uctx = to_vucontext(ctx);
	size_t requested_size = vma->vm_end - vma->vm_start;
	struct rdma_user_mmap_entry *rdma_entry;
	struct vrdma_user_mmap_entry *entry;
	int rc;

	/* Must be page-aligned */
	if (vma->vm_start & (PAGE_SIZE - 1)) {
		pr_warn("vRDMA: mmap start not page aligned: %#lx\n", vma->vm_start);
		return -EINVAL;
	}

	/* Look up the registered mmap entry */
	rdma_entry = rdma_user_mmap_entry_get(&uctx->ibucontext, vma);
	if (!rdma_entry) {
		pr_err("vRDMA: mmap lookup failed: pgoff=%lu size=%zu\n",
		       vma->vm_pgoff, requested_size);
		return -EINVAL;
	}
	entry = to_ventry(rdma_entry);

	switch (entry->mmap_type) {
	case VRDMA_MMAP_CQ:
	case VRDMA_MMAP_QP:
	{
		unsigned long vq_size = PAGE_ALIGN(vring_size(virtqueue_get_vring_size(entry->vq),
							      SMP_CACHE_BYTES));
		unsigned long total_size = vq_size + entry->ubuf_size;

		if (entry->has_doorbell)
			total_size += PAGE_SIZE;

		if (requested_size != total_size) {
			WARN(1, "mmap size mismatch: got=%zu, expected=%lu\n",
			     requested_size, total_size);
			rc = -EINVAL;
			goto out_put;
		}

		/* Map vring descriptor table */
		rc = remap_pfn_range(vma, vma->vm_start,
				     page_to_pfn(virt_to_page(virtqueue_get_vring(entry->vq)->desc)),
				     vq_size, vma->vm_page_prot);
		if (rc) {
			pr_warn("vRDMA: remap vring failed: %d\n", rc);
			goto out_put;
		}

		/* Map user buffer (shared data region) */
		rc = remap_pfn_range(vma, vma->vm_start + vq_size,
				     page_to_pfn(virt_to_page(entry->user_buf)),
				     entry->ubuf_size, vma->vm_page_prot);
		if (rc) {
			pr_warn("vRDMA: remap ubuf failed: %d\n", rc);
			goto out_put;
		}

		/* Optionally map fast doorbell register (QP only) */
		if (entry->has_doorbell) {
			unsigned long db_addr = vma->vm_start + vq_size + entry->ubuf_size;
			pgprot_t db_prot = pgprot_noncached(vma->vm_page_prot);

			rc = io_remap_pfn_range(vma, db_addr,
						entry->doorbell_pa >> PAGE_SHIFT,
						PAGE_SIZE, db_prot);
			if (rc) {
				pr_warn("vRDMA: remap doorbell failed: %d\n", rc);
				goto out_put;
			}
		}

		break;
	}
	default:
		pr_err("vRDMA: invalid mmap type %d\n", entry->mmap_type);
		rc = -EINVAL;
		goto out_put;
	}

	/* Success */
	rdma_user_mmap_entry_put(rdma_entry);
	return 0;

out_put:
	rdma_user_mmap_entry_put(rdma_entry);
	return rc;
}

void vrdma_mmap_free(struct rdma_user_mmap_entry *rdma_entry)
{
	struct vrdma_user_mmap_entry *entry = to_ventry(rdma_entry);

	if (entry->release_user_buf && entry->user_buf)
		dma_free_coherent(entry->dma_dev, entry->ubuf_size,
				  entry->user_buf, entry->dma_addr);

	kfree(entry);
}
