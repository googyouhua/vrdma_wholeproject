// SPDX-License-Identifier: GPL-2.0 or BSD-3-Clause

/* Authors: Xiong Weimin <xiongweimin@kylinos.cn> */
/* Copyright 2020.kylinos.cn.All Rights Reserved.*/

#include <linux/err.h>
#include <linux/scatterlist.h>
#include <linux/spinlock.h>
#include <linux/virtio.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <uapi/linux/virtio_ids.h>

#include "vrdma.h"
#include "vrdma_dev.h"
#include "vrdma_ib.h"
#include "vrdma_netdev.h"

#include "../../../virtio/virtio_pci_common.h"

/**
 * vrdma_probe - Probe a virtio RDMA device
 * @vdev: VirtIO device structure
 *
 * Called when a new virtio-rdma device is attached. Allocates the driver
 * private structure, initializes device queues, and registers with IB core.
 *
 * Returns 0 on success, or negative errno on failure.
 */
static int vrdma_probe(struct virtio_device *vdev)
{
    struct vrdma_dev *vrdev;
    int rc;

    /* Step 1: Allocate IB device structure using ib_core's allocator */
    vrdev = ib_alloc_device(vrdma_dev, ib_dev);
    if (!vrdev) {
        pr_err("Failed to allocate vRDMA device\n");
        return -ENOMEM;
    }

    /* Initialize basic fields */
    vrdev->vdev = vdev;
    vdev->priv = vrdev;

    mutex_init(&vrdev->ctrl_lock);
    spin_lock_init(&vrdev->pending_mmaps_lock);
    INIT_LIST_HEAD(&vrdev->pending_mmaps);

    /* Step 2: Fast doorbell can use a page mapping plus a page offset. */
    if (to_vp_device(vdev)->is_legacy) {
        pr_warn("legacy virtio-pci device, disabling fast doorbell\n");
        vrdev->fast_doorbell = false;
    } else {
        pr_info("enabling fast doorbell, notify_offset_multiplier=%u\n",
                to_vp_device(vdev)->mdev.notify_offset_multiplier);
        vrdev->fast_doorbell = true;
    }

    /* Step 3: Initialize hardware interface (virtqueues) */
    rc = vrdma_init_device(vrdev);
    if (rc) {
        pr_err("Failed to initialize vRDMA device queues\n");
        goto err_dealloc_device;
    }

	rc = vrdma_init_netdev(vrdev);
	if (rc) {
		pr_err("Fail to connect to NetDev layer\n");
		goto err_cleanup_device;
	}

     /*
      * ib_register_device() triggers query_port() during probe, which sends
      * control virtqueue commands. Mark the virtio device ready first so the
      * vhost backend can process control queue kicks.
      */
    virtio_device_ready(vdev);

    /* Step 4: Register with InfiniBand core layer */
    rc = vrdma_register_ib_device(vrdev);
    if (rc) {
        pr_err("Failed to register with IB subsystem\n");
        goto err_cleanup_netdev;
    }

    return 0;

err_cleanup_netdev:
	vrdma_finish_netdev(vrdev);

err_cleanup_device:
    vrdma_finish_device(vrdev);  /* Safe cleanup of queues and reset */

err_dealloc_device:
    ib_dealloc_device(&vrdev->ib_dev);  /* Frees vrdev itself */
	vdev->priv = NULL;

    return rc;
}

static void vrdma_remove(struct virtio_device *vdev)
{
	struct vrdma_dev *vrdev = vdev->priv;

	if (!vrdev) {
		dev_warn(&vdev->dev, "vrdma_remove: no private data!\n");
		return;
	}

	pr_info("[%s]: Removing VirtIO RDMA device %d (dev=%s)\n",
		__func__, vdev->index, dev_name(&vdev->dev));

	/* Step 1: Prevent further access by clearing private pointer */
	vdev->priv = NULL;

	/* Step 2: Stop all virtqueues and disable interrupts */
	vdev->config->reset(vdev);

	/* Step 3: Unregister IB device — waits for all user contexts to close */
	vrdma_unregister_ib_device(vrdev);

	/* Step 4: Release paired net_device reference (if any) */
	vrdma_finish_netdev(vrdev);

	/* Step 5: Clean up internal device state (vqs, doorbells, rings, etc.) */
	vrdma_finish_device(vrdev);

	/* Step 6: Finally, free the ib_device structure itself */
	ib_dealloc_device(&vrdev->ib_dev);

	pr_info("[%s]: Successfully removed VirtIO RDMA device %d\n",
		__func__, vdev->index);
}

static struct virtio_device_id id_table[] = {
	{ VIRTIO_ID_RDMA, VIRTIO_DEV_ANY_ID },
	{ 0 },
};

static struct virtio_driver vrdma_driver = {
	.driver.name	= KBUILD_MODNAME,
	.driver.owner	= THIS_MODULE,
	.id_table	= id_table,
	.probe		= vrdma_probe,
	.remove		= vrdma_remove,
};

static int __init vrdma_init(void)
{
	int rc;

	pr_info("Initializing VirtIO RDMA driver\n");

	pr_info("Registering VirtIO RDMA driver with %d device IDs\n",
		(int)vrdma_driver.id_table->device);

	rc = register_virtio_driver(&vrdma_driver);
	if (rc) {
		pr_err("Failed to register VirtIO RDMA driver: error %d\n", rc);
		return rc;
	}

	pr_info("VirtIO RDMA driver initialized successfully\n");
	return 0;
}

static void __exit vrdma_finish(void)
{
	unregister_virtio_driver(&vrdma_driver);
}

module_init(vrdma_init);
module_exit(vrdma_finish);

MODULE_DEVICE_TABLE(virtio, id_table);
MODULE_AUTHOR("Xiongweimin");
MODULE_DESCRIPTION("Virtio RDMA driver");
MODULE_LICENSE("Dual BSD/GPL");
