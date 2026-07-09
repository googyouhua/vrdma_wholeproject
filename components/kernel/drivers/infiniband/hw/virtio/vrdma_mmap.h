// SPDX-License-Identifier: GPL-2.0 or BSD-3-Clause

/* Authors: Xiong Weimin <xiongweimin@kylinos.cn> */
/* Copyright 2020.kylinos.cn.All Rights Reserved.*/
#ifndef __VRDMA_MMAP_H__
#define __VRDMA_MMAP_H__

#include <linux/types.h>
#include <linux/kref.h>

/* Mmap type definitions for virtio-rdma */
#define VRDMA_MMAP_CQ	1  /* Mapping for Completion Queue (CQ) */
#define VRDMA_MMAP_QP	2  /* Mapping for Queue Pair (QP) */

/**
 * struct vrdma_user_mmap_entry - Private extension of RDMA user mmap entry
 *
 * This structure extends the generic 'struct rdma_user_mmap_entry' to carry
 * driver-specific data for virtio-rdma. It is used when registering mmap
 * regions that allow userspace to directly access hardware rings or buffers
 * via memory mapping (e.g., CQ or QP context rings).
 *
 * @rdma_entry: The base RDMA core mmap entry; must be the first member
 *              to ensure proper container_of() resolution and compatibility
 *              with RDMA subsystem APIs.
 * @type: Specifies the type of mapped resource (VRDMA_MMAP_CQ or
 *        VIRTIO_RDMA_MMAP_QP). Used in fault handling to determine behavior.
 * @vq: Pointer to the associated virtqueue. This allows the driver to link
 *      the mmap region with a specific virtual queue for event processing
 *      or doorbell handling.
 * @ubuf: Virtual address of the user-space buffer (optional). Can be used
 *        to map kernel-managed ring buffers into user space, allowing direct
 *        access without system calls.
 * @ubuf_size: Size of the user buffer in bytes. Used for bounds checking
 *             during mapping and fault operations.
 */
struct vrdma_user_mmap_entry {
	struct rdma_user_mmap_entry rdma_entry;
	u8 mmap_type;                    /* Type of mmap region (CQ/QP) */
	struct virtqueue *vq;       /* Associated virtqueue pointer */
	void *user_buf;                 /* User buffer virtual address */
	u64 ubuf_size;              /* Size of the mapped user buffer */
	struct device *dma_dev;
	dma_addr_t dma_addr;
	resource_size_t doorbell_pa;
	u32 doorbell_offset;
	bool release_user_buf;
	bool has_doorbell;
};

static inline struct vrdma_user_mmap_entry *
to_ventry(struct rdma_user_mmap_entry *rdma_entry)
{
	return container_of(rdma_entry, struct vrdma_user_mmap_entry,
			    rdma_entry);
}

/**
 * virtio_rdma_mmap - Handle userspace mmap request for virtio-rdma resources
 * @context: User context from IB layer
 * @vma: Virtual memory area to be mapped
 *
 * This callback is invoked when userspace calls mmap() on a special offset
 * returned by an ioctl (e.g., during CQ or QP creation). It maps device-specific
 * memory regions (like completion queues or queue pair rings) into user space
 * for zero-copy access.
 *
 * The VMA's pgoff field contains the mmap offset registered via
 * rdma_user_mmap_entry_insert(). This function looks up the corresponding
 * mmap entry and sets up the appropriate vm_ops for page fault handling.
 *
 * Return:
 * - 0 on success
 * - Negative error code (e.g., -EINVAL, -EAGAIN) on failure
 */
int vrdma_mmap(struct ib_ucontext *context, struct vm_area_struct *vma);

/**
 * virtio_rdma_mmap_free - Free mmap entry when userspace unmaps or closes
 * @rdma_entry: The mmap entry being released
 *
 * This callback is registered with the RDMA core to free private mmap entries
 * when the user process unmaps the region or exits. It is responsible for
 * releasing any resources associated with the mapping (e.g., freeing metadata).
 *
 * The function should use 'to_ventry()' to retrieve the private structure,
 * then kfree() it. Note: The actual mapped memory (e.g., ring buffer) may be
 * freed separately depending on lifecycle management.
 *
 * @rdma_entry: Pointer to the base RDMA mmap entry (container within our struct)
 */
void vrdma_mmap_free(struct rdma_user_mmap_entry *rdma_entry);

#endif
