// SPDX-License-Identifier: GPL-2.0 or BSD-3-Clause

/* Authors: Xiong Weimin <xiongweimin@kylinos.cn> */
/* Copyright 2020.kylinos.cn.All Rights Reserved.*/

#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/pci_ids.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_config.h>
#include <linux/etherdevice.h>
#include <net/net_namespace.h>

#include "../../../virtio/virtio_pci_common.h"
#include "vrdma_netdev.h"
#include "vrdma.h"
#include "vrdma_dev_api.h"

#define VRDMA_CFG_F_PAIRED_NETDEV_MAC_VALID 0x1
#define VRDMA_CFG_RESERVED_PAIRED_MAC_OFF   0
#define VRDMA_CFG_RESERVED_PAIRED_FLAGS_OFF 6

static char vrdma_netdev_name[IFNAMSIZ];
module_param_string(vrdma_netdev_name, vrdma_netdev_name,
		    sizeof(vrdma_netdev_name), 0644);
MODULE_PARM_DESC(vrdma_netdev_name,
		 "Explicit paired netdev name for vRDMA, e.g. eth0");

static bool
vrdma_cfg_paired_mac_valid(struct vrdma_dev *vrdev, unsigned char *mac)
{
	u8 reserved[64];
	u8 flags;

	if (!vrdev || !vrdev->vdev || !mac)
		return false;

	memset(reserved, 0, sizeof(reserved));
	virtio_cread_bytes(vrdev->vdev,
			   offsetof(struct vrdma_config, reserved_tail),
			   reserved, sizeof(reserved));
	flags = reserved[VRDMA_CFG_RESERVED_PAIRED_FLAGS_OFF];
	if (!(flags & VRDMA_CFG_F_PAIRED_NETDEV_MAC_VALID))
		return false;

	memcpy(mac, &reserved[VRDMA_CFG_RESERVED_PAIRED_MAC_OFF], ETH_ALEN);
	return is_valid_ether_addr(mac);
}

static struct net_device *
vrdma_find_netdev_by_name_param(struct vrdma_dev *vrdev)
{
	struct net_device *netdev;

	if (!vrdma_netdev_name[0])
		return NULL;

	netdev = dev_get_by_name(&init_net, vrdma_netdev_name);
	if (!netdev) {
		pr_warn("%s: explicit netdev '%s' not found for vrdma idx=%u\n",
			__func__, vrdma_netdev_name,
			vrdev && vrdev->vdev ? vrdev->vdev->index : 0);
		return NULL;
	}

	pr_info("%s: using explicit netdev '%s' for vrdma idx=%u\n",
		__func__, netdev->name,
		vrdev && vrdev->vdev ? vrdev->vdev->index : 0);
	return netdev;
}

struct net_device *vrdma_find_netdev_by_cfg(struct vrdma_dev *vrdev)
{
	struct net_device *netdev;
	unsigned char mac[ETH_ALEN];

	if (!vrdma_cfg_paired_mac_valid(vrdev, mac))
		return NULL;

	rcu_read_lock();
	netdev = dev_getbyhwaddr_rcu(&init_net, ARPHRD_ETHER, mac);
	if (netdev)
		dev_hold(netdev);
	rcu_read_unlock();
	if (!netdev) {
		pr_warn("%s: paired netdev with mac=%pM not found for vrdma idx=%u\n",
			__func__, mac, vrdev->vdev->index);
		return NULL;
	}

	pr_info("%s: using config paired netdev '%s' mac=%pM for vrdma idx=%u\n",
		__func__, netdev->name, netdev->dev_addr, vrdev->vdev->index);
	return netdev;
}

static struct net_device *
vrdma_find_netdev_same_slot(struct vrdma_dev *vrdev)
{
	struct pci_dev *pdev_net;
	struct virtio_pci_device *vp_dev;
	struct virtio_pci_device *vnet_pdev;
	void *priv;
	struct net_device *netdev;

	if (!vrdev || !vrdev->vdev)
		return NULL;

	vp_dev = to_vp_device(vrdev->vdev);

	pdev_net = pci_get_slot(vp_dev->pci_dev->bus,
				PCI_DEVFN(PCI_SLOT(vp_dev->pci_dev->devfn), 0));
	if (!pdev_net) {
		pr_warn("%s: failed to find PCI fn0 for slot %x\n",
			__func__, PCI_SLOT(vp_dev->pci_dev->devfn));
		return NULL;
	}

	if (pdev_net->vendor != PCI_VENDOR_ID_REDHAT_QUMRANET ||
	    pdev_net->device != 0x1041) {
		pr_warn("%s: PCI device %04x:%04x is not expected virtio-net\n",
			__func__, pdev_net->vendor, pdev_net->device);
		pci_dev_put(pdev_net);
		return NULL;
	}

	vnet_pdev = pci_get_drvdata(pdev_net);
	if (!vnet_pdev || !vnet_pdev->vdev.priv) {
		pr_warn("%s: no drvdata/priv for same-slot virtio-net\n",
			__func__);
		pci_dev_put(pdev_net);
		return NULL;
	}

	priv = vnet_pdev->vdev.priv;
	netdev = priv - ALIGN(sizeof(struct net_device), NETDEV_ALIGN);
	if (!netdev || !netdev->netdev_ops) {
		pr_warn("%s: invalid same-slot netdev\n", __func__);
		pci_dev_put(pdev_net);
		return NULL;
	}

	dev_hold(netdev);
	pci_dev_put(pdev_net);

	pr_info("%s: fallback same-slot netdev '%s' mac=%pM for vrdma idx=%u\n",
		__func__, netdev->name, netdev->dev_addr, vrdev->vdev->index);
	return netdev;
}

int vrdma_init_netdev(struct vrdma_dev *vrdev)
{
	struct net_device *netdev;

	if (!vrdev || !vrdev->vdev) {
		pr_err("%s: invalid vrdev or vdev\n", __func__);
		return -EINVAL;
	}

	netdev = vrdma_find_netdev_by_name_param(vrdev);
	if (!netdev)
		netdev = vrdma_find_netdev_by_cfg(vrdev);
	if (!netdev)
		netdev = vrdma_find_netdev_same_slot(vrdev);
	if (!netdev)
		return -ENODEV;

	vrdev->netdev = netdev;
	pr_info("%s: vrdma idx=%u bound to netdev '%s' mac=%pM\n",
		__func__, vrdev->vdev->index,
		vrdev->netdev->name, vrdev->netdev->dev_addr);
	return 0;
}

void vrdma_finish_netdev(struct vrdma_dev *vrdev)
{
	if (!vrdev) {
		pr_err("%s: invalid vrdev pointer\n", __func__);
		return;
	}

	if (vrdev->netdev) {
		pr_info("%s: releasing netdev '%s'\n",
			__func__, vrdev->netdev->name);
		dev_put(vrdev->netdev);
		vrdev->netdev = NULL;
	}
}
