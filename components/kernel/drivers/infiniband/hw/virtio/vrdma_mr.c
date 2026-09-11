// SPDX-License-Identifier: GPL-2.0 or BSD-3-Clause

/* Authors: Xiong Weimin <xiongweimin@kylinos.cn> */
/* Copyright 2020.kylinos.cn.All Rights Reserved.*/

#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <rdma/ib_umem.h>

#include "vrdma.h"
#include "vrdma_dev.h"
#include "vrdma_dev_api.h"
#include "vrdma_ib.h"
#include "vrdma_abi.h"

#define VRTIO_RDMA_PAGE_PER_TBL 512
/* L1 holds one DMA address per L2 table; size it dynamically so large
 * registrations (e.g. multi-GB buddy blocks) fit. 4096 L2 tables cover
 * up to 8 GiB at 4 KiB pages. */
#define VRDMA_MAX_L1_ENTRIES    4096
#define VRDMA_MAX_PAGES         (VRDMA_MAX_L1_ENTRIES * VRTIO_RDMA_PAGE_PER_TBL)

/**
 * vrdma_get_dma_mr - Get a DMA memory region (uncached, direct-access MR)
 * @pd:		Protection Domain to associate this MR with
 * @flags:	Access permissions (IB_ACCESS_LOCAL_WRITE, IB_ACCESS_REMOTE_READ, etc.)
 *
 * This function creates a special type of Memory Region (MR) that refers to
 * physically contiguous or scatter-gather DMA-capable memory, typically used
 * for zero-copy or kernel-space registrations without user buffer backing.
 *
 * It issues the VIRTIO_RDMA_CMD_GET_DMA_MR command to the backend device,
 * which returns:
 *   - An MR handle (mrn)
 *   - Local Key (lkey)
 *   - Remote Key (rkey)
 *
 * Unlike regular MRs created via ib_reg_mr(), this MR does not back any
 * user-space virtual memory (i.e., no ib_umem). It is typically used for
 * device-specific buffers, scratch memory, or control structures.
 *
 * Context: Called in process context. May sleep.
 * Return:
 * * &mr->ibmr on success
 * * ERR_PTR(-ENOMEM) if memory allocation fails
 * * ERR_PTR(-EIO) if device communication fails
 */
struct ib_mr *vrdma_get_dma_mr(struct ib_pd *pd, int flags)
{
	struct vrdma_dev *vdev = to_vdev(pd->device);
	struct vrdma_mr *mr;
	struct vrdma_cmd_get_dma_mr *cmd;
	struct vrdma_rsp_get_dma_mr *rsp;
	struct scatterlist in, out;
	int rc;

	/* Allocate software MR structure */
	mr = kzalloc(sizeof(*mr), GFP_KERNEL);
	if (!mr)
		return ERR_PTR(-ENOMEM);

	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (!cmd) {
		rc = -ENOMEM;
		goto err_free_mr;
	}

	rsp = kzalloc(sizeof(*rsp), GFP_KERNEL);
	if (!rsp) {
		rc = -ENOMEM;
		goto err_free_cmd;
	}

	/* Prepare command parameters */
	cmd->pdn = to_vpd(pd)->pd_handle;
	cmd->access_flags = flags;

	sg_init_one(&in, cmd, sizeof(*cmd));
	sg_init_one(&out, rsp, sizeof(*rsp));

	/* Send GET_DMA_MR command to device */
	rc = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_GET_DMA_MR, &in, &out);
	if (rc) {
		dev_err(&vdev->vdev->dev,
			"GET_DMA_MR command failed: %d\n", rc);
		goto err_free_rsp;
	}

	/* Initialize MR fields from response */
	mr->mr_handle = rsp->mrn;
	mr->ibmr.lkey = rsp->lkey;
	mr->ibmr.rkey = rsp->rkey;
	mr->ibmr.pd = pd;
	mr->ibmr.device = pd->device;
	mr->ibmr.type = IB_MR_TYPE_MEM_REG; /* Standard memory registration */

	/* No backing user memory */
	mr->umem = NULL;
	mr->iova = 0;
	mr->size = 0;
	mr->pages = NULL;
	mr->pages_k = NULL;
	mr->dma_pages = 0;
	mr->npages = 0;
	mr->max_pages = 0;

	/* Cleanup command/response buffers */
	kfree(cmd);
	kfree(rsp);

	return &mr->ibmr;

err_free_rsp:
	kfree(rsp);

err_free_cmd:
	kfree(cmd);

err_free_mr:
	kfree(mr);
	return ERR_PTR(rc);
}

/**
 * vrdma_init_page_tbl - Initialize a two-level page table for MR management
 * @dev:		vRDMA device pointer
 * @npages:		Maximum number of data pages this table can map
 * @pages_dma:		Output: L1 table with entries pointing to DMA addresses of L2 tables
 * @dma_pages_p:	Output: DMA address of the L1 table itself
 *
 * This function sets up a two-level page table structure used in Memory Region (MR)
 * registration to support scatter-gather I/O. The layout is:
 *
 *   L1 (Level 1): Single page, DMA-coherent, holds pointers to L2 tables.
 *                 Will be passed to hardware via WQE or command.
 *
 *   L2 (Level 2): Array of pages, each holding up to 512 x 8-byte DMA addresses
 *                 (for 4KB page size). Each L2 table maps part of the S/G list.
 *
 * Example:
 *   npages = 1024  => needs 1024 / 512 = 2 L2 tables
 *
 * Return:
 *   Pointer to kernel virtual address of L1 table (pages_k), which stores
 *   virtual addresses of L2 tables for cleanup.
 *   On failure, returns NULL and cleans up all allocated memory.
 */
static uint64_t **vrdma_init_page_tbl(struct vrdma_dev *dev,
				      unsigned int npages,
				      uint64_t ***pages_dma,
				      dma_addr_t *dma_pages_p)
{
	unsigned int nl2 = (npages == 0) ? 0 : (npages + 511) / 512; /* ceil(npages / 512) */
	uint64_t **l1_table;           /* L1: stores DMA addrs of L2s (device-readable) */
	uint64_t **l1_table_k;         /* L1: stores kernel vaddrs of L2s (for free) */
	dma_addr_t l1_dma_addr;
	dma_addr_t l2_dma_addr;
	size_t l1_size;
	int i;

	if (nl2 > VRDMA_MAX_L1_ENTRIES)
		return NULL;

	/* Allocate L1 table: must be DMA-coherent because device reads it.
	 * Sized for the actual L2 count, not a fixed single page. */
	l1_size = PAGE_ALIGN(nl2 * sizeof(uint64_t));
	l1_table = dma_alloc_coherent(dev->vdev->dev.parent, l1_size, &l1_dma_addr, GFP_KERNEL);
	if (!l1_table)
		return NULL;

	/* Allocate kernel-space array to track L2 virtual addresses */
	l1_table_k = kzalloc(l1_size, GFP_KERNEL);
	if (!l1_table_k)
		goto err_free_l1_table;

	/* Allocate each L2 table (DMA-coherent, one per 512 entries) */
	for (i = 0; i < nl2; i++) {
		l1_table_k[i] = dma_alloc_coherent(dev->vdev->dev.parent, PAGE_SIZE, &l2_dma_addr, GFP_KERNEL);
		if (!l1_table_k[i])
			goto err_free_l2_tables;

		l1_table[i] = (uint64_t *)l2_dma_addr; /* Device sees DMA address */
	}

	/* Output parameters */
	*pages_dma = l1_table;        /* Device-visible L1 (with DMA pointers) */
	*dma_pages_p = l1_dma_addr;   /* DMA address of L1 table */

	return l1_table_k; /* Return kernel view for later cleanup */

err_free_l2_tables:
	/* Roll back any successfully allocated L2 tables */
	while (--i >= 0) {
		dma_free_coherent(dev->vdev->dev.parent, PAGE_SIZE, l1_table_k[i], (dma_addr_t)l1_table[i]);
	}
	kfree(l1_table_k);

err_free_l1_table:
	dma_free_coherent(dev->vdev->dev.parent, l1_size, l1_table, l1_dma_addr);

	return NULL;
}

/**
 * vrdma_free_page_tbl - Free a two-level page table
 * @dev:		vRDMA device
 * @pages_k:		Return value from vrdma_init_page_tbl (kernel L2 pointers)
 * @pages:		L1 table with DMA addresses (output of pages_dma)
 * @dma_pages:		DMA address of L1 table
 * @npages:		Number of pages that were to be supported
 *
 * Frees both L1 and all L2 page tables allocated by vrdma_init_page_tbl.
 */
static void vrdma_free_page_tbl(struct vrdma_dev *dev,
				uint64_t **pages_k,
				uint64_t **pages,
				dma_addr_t dma_pages,
				unsigned int npages)
{
	unsigned int nl2 = (npages == 0) ? 0 : (npages + 511) / 512;
	size_t l1_size = PAGE_ALIGN(nl2 * sizeof(uint64_t));
	int i;

	if (!pages_k || !pages)
		return;

	/* Free all L2 tables */
	for (i = 0; i < nl2; i++) {
		if (pages_k[i])
			dma_free_coherent(dev->vdev->dev.parent, PAGE_SIZE, pages_k[i],
					  virt_to_phys((void *)pages[i]));
	}

	/* Free L1 tracking array */
	kfree(pages_k);

	/* Free L1 DMA table */
	dma_free_coherent(dev->vdev->dev.parent, l1_size, pages, dma_pages);
}

/**
 * vrdma_alloc_mr - Allocate a multi-segment Memory Region (MR) with page tables
 * @pd:		Protection Domain to associate the MR with
 * @mr_type:	Type of MR (must be IB_MR_TYPE_MEM_REG)
 * @max_num_sg:	Maximum number of scatter/gather entries supported by this MR
 *
 * This function allocates a software MR structure and reserves a hardware MR
 * context on the backend vRDMA device. It prepares a two-level page table
 * (L1/L2) to support up to @max_num_sg pages, which will later be filled during
 * memory registration (e.g., via ib_update_page()).
 *
 * The allocated MR is not yet backed by any actual memory — it serves as a
 * container for future page population (used primarily by ib_get_dma_mr() path
 * or special fast-register mechanisms).
 *
 * Command flow:
 *   - Sends VIRTIO_RDMA_CMD_CREATE_MR to device
 *   - Receives mr_handle, lkey, rkey from response
 *
 * Context: Called in process context. May sleep.
 * Return:
 * * &mr->ibmr on success
 * * ERR_PTR(-EINVAL) if unsupported MR type
 * * ERR_PTR(-ENOMEM) if memory allocation fails
 * * ERR_PTR(-EIO) if device command fails
 */
struct ib_mr *vrdma_alloc_mr(struct ib_pd *pd,
			     enum ib_mr_type mr_type,
			     u32 max_num_sg)
{
	struct vrdma_dev *vdev = to_vdev(pd->device);
	struct vrdma_mr *mr;
	struct vrdma_cmd_create_mr *cmd;
	struct vrdma_rsp_create_mr *rsp;
	struct scatterlist in, out;
	int rc;

	/* Only support standard memory registration */
	if (mr_type != IB_MR_TYPE_MEM_REG)
		return ERR_PTR(-EINVAL);

	/* Allocate software MR structure */
	mr = kzalloc(sizeof(*mr), GFP_KERNEL);
	if (!mr)
		return ERR_PTR(-ENOMEM);

	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (!cmd) {
		rc = -ENOMEM;
		goto err_free_mr;
	}

	rsp = kzalloc(sizeof(*rsp), GFP_KERNEL);
	if (!rsp) {
		rc = -ENOMEM;
		goto err_free_cmd;
	}

	/*
	 * Allocate two-level page table for S/G support.
	 * Each L2 table holds PAGE_SIZE / sizeof(u64) entries.
	 * L1 table points to multiple L2s.
	 */
	mr->pages_k = vrdma_init_page_tbl(vdev, max_num_sg,
						&mr->pages, &mr->dma_pages);
	if (!mr->pages_k) {
		dev_err(&vdev->vdev->dev,
			"Failed to allocate page table for %u S/G entries\n",
			max_num_sg);
		rc = -ENOMEM;
		goto err_free_rsp;
	}

	mr->max_pages = max_num_sg;
	mr->npages = 0;
	mr->umem = NULL; /* No user memory backing at this stage */
	mr->iova = 0;
	mr->size = 0;

	/* Prepare command */
	cmd->pdn = to_vpd(pd)->pd_handle;
	cmd->max_num_sg = max_num_sg;

	sg_init_one(&in, cmd, sizeof(*cmd));
	sg_init_one(&out, rsp, sizeof(*rsp));

	/* Send CREATE_MR command to backend device */
	rc = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_CREATE_MR, &in, &out);
	if (rc) {
		dev_err(&vdev->vdev->dev, "CREATE_MR failed: %d\n", rc);
		goto err_free_page_tbl;
	}

	/* Initialize MR metadata from response */
	mr->mr_handle = rsp->mrn;
	mr->ibmr.lkey = rsp->lkey;
	mr->ibmr.rkey = rsp->rkey;
	mr->ibmr.pd = pd;
	mr->ibmr.device = &vdev->ib_dev;
	mr->ibmr.type = IB_MR_TYPE_MEM_REG;

	/* Clean up command/response buffers */
	kfree(cmd);
	kfree(rsp);

	return &mr->ibmr;

err_free_page_tbl:
	vrdma_free_page_tbl(vdev, mr->pages_k, mr->pages, mr->dma_pages,
				  max_num_sg);
err_free_rsp:
	kfree(rsp);
err_free_cmd:
	kfree(cmd);
err_free_mr:
	kfree(mr);
	return ERR_PTR(rc);
}

/**
 * vrdma_dereg_mr - Deregister and destroy a Memory Region (MR)
 * @ibmr:	The IB memory region to deregister
 * @udata:	User data (optional, for user-space MRs)
 *
 * This function unregisters a previously allocated MR from the vRDMA device.
 * It performs the following steps:
 *   1. Sends VIRTIO_RDMA_CMD_DEREG_MR command to the backend device
 *   2. Frees software page tables (L1/L2) used for scatter-gather mapping
 *   3. Releases user memory (if any) via ib_umem_release()
 *   4. Frees local metadata (struct vrdma_mr)
 *
 * Context: Can be called in process context. May sleep.
 * Return:
 * * 0 on success
 * * -EIO if device communication fails
 * * Other negative errno codes on allocation failure (rare during dereg)
 */
int vrdma_dereg_mr(struct ib_mr *ibmr, struct ib_udata *udata)
{
	struct vrdma_dev *vdev = to_vdev(ibmr->device);
	struct vrdma_mr *mr = to_vmr(ibmr);
	struct vrdma_cmd_dereg_mr *cmd;
	struct scatterlist in;
	int rc = 0;

	/* Allocate command buffer */
	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (cmd) {
		/* Prepare command */
		cmd->mrn = mr->mr_handle;
		sg_init_one(&in, cmd, sizeof(*cmd));

		/* Notify hardware to release MR context */
		rc = vrdma_exec_verbs_cmd(vdev, VIRTIO_RDMA_CMD_DEREG_MR, &in, NULL);
		if (rc)
			dev_warn(&vdev->vdev->dev,
				 "VIRTIO_RDMA_CMD_DEREG_MR failed for mrn=0x%x, err=%d; freeing local MR anyway\n",
				 mr->mr_handle, rc);
	} else {
		dev_warn(&vdev->vdev->dev,
			 "DEREG_MR cmd alloc failed for mrn=0x%x; freeing local MR anyway\n",
			 mr->mr_handle);
	}

	if (mr->umem) {
		if (mr->pages)
			dma_free_coherent(vdev->vdev->dev.parent,
					  mr->max_pages * sizeof(dma_addr_t),
					  mr->pages, mr->dma_pages);
		ib_umem_release(mr->umem);
	} else {
		/* Free two-level page table used for S/G entries */
		vrdma_free_page_tbl(vdev, mr->pages_k, mr->pages,
				    mr->dma_pages, mr->max_pages);
	}

	kfree(cmd);
	kfree(mr);
	return 0;
}

struct ib_mr *vrdma_reg_user_mr(struct ib_pd *pd, u64 start,
				u64 length, u64 virt_addr,
				int access_flags,
				struct ib_udata *udata)
{
	struct vrdma_dev *dev = to_vdev(pd->device);
	struct vrdma_cmd_reg_user_mr *cmd;
	struct vrdma_rsp_reg_user_mr *rsp;
	struct vrdma_mr *mr;
	struct ib_umem *umem;
	struct sg_dma_page_iter sg_iter;
	struct scatterlist in, out;
	int rc = 0;
	unsigned npages;
	dma_addr_t *pages_flat = NULL;

	umem = ib_umem_get(pd->device, start, length, access_flags);
	if (IS_ERR(umem)) {
		dev_err(&dev->vdev->dev, "Failed to pin user memory: va=0x%llx len=%llu\n",
			start, length);
		return ERR_CAST(umem);
	}

	npages = ib_umem_num_pages(umem);
	if (npages == 0 || npages > VRDMA_MAX_PAGES) {
		dev_err(&dev->vdev->dev, "Invalid number of pages: %u\n", npages);
		rc = -EINVAL;
		goto err_umem;
	}

	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	rsp = kzalloc(sizeof(*rsp), GFP_KERNEL);
	mr = kzalloc(sizeof(*mr), GFP_KERNEL);
	if (!cmd || !rsp || !mr) {
		rc = -ENOMEM;
		goto err_alloc;
	}

	mr->umem = umem;
	mr->size = length;
	mr->iova = virt_addr;
	mr->max_pages = npages;

	pages_flat = dma_alloc_coherent(dev->vdev->dev.parent,
					npages * sizeof(dma_addr_t),
					&mr->dma_pages, GFP_KERNEL);
	if (!pages_flat) {
		dev_err(&dev->vdev->dev, "Failed to allocate DMA memory for page table\n");
		rc = -ENOMEM;
		goto err_alloc;
	}
	mr->pages = (u64 **)pages_flat;
	mr->pages_k = NULL;

	mr->npages = 0;
	for_each_sg_dma_page(umem->sgt_append.sgt.sgl, &sg_iter,
			     umem->sgt_append.sgt.nents, 0) {
		dma_addr_t addr = sg_page_iter_dma_address(&sg_iter);
		pages_flat[mr->npages++] = addr;
	}

	WARN_ON(mr->npages != npages);

	cmd->pdn = cpu_to_le32(to_vpd(pd)->pd_handle);
	cmd->start = cpu_to_le64(start);
	cmd->length = cpu_to_le64(length);
	cmd->virt_addr = cpu_to_le64(virt_addr);
	cmd->access_flags = cpu_to_le32(access_flags);
	cmd->pages = cpu_to_le64(mr->dma_pages);
	cmd->npages = cpu_to_le32(npages);

	sg_init_one(&in, cmd, sizeof(*cmd));
	sg_init_one(&out, rsp, sizeof(*rsp));

	rc = vrdma_exec_verbs_cmd(dev, VIRTIO_RDMA_CMD_REG_USER_MR, &in, &out);
	if (rc) {
		dev_err(&dev->vdev->dev, "Backend failed to register MR: %d\n", rc);
		goto err_cmd;
	}

	mr->mr_handle = le32_to_cpu(rsp->mrn);
	mr->ibmr.lkey = le32_to_cpu(rsp->lkey);
	mr->ibmr.rkey = le32_to_cpu(rsp->rkey);

	kfree(cmd);
	kfree(rsp);

	mr->ibmr.pd = pd;
	mr->ibmr.device = pd->device;
	mr->ibmr.type = IB_MR_TYPE_MEM_REG;
	mr->ibmr.length = length;

	return &mr->ibmr;

err_cmd:
	dma_free_coherent(dev->vdev->dev.parent, npages * sizeof(dma_addr_t),
			  pages_flat, mr->dma_pages);
err_alloc:
	kfree(mr);
	kfree(rsp);
	kfree(cmd);
err_umem:
	ib_umem_release(umem);
	return ERR_PTR(rc);
}
