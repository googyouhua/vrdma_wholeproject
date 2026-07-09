/*
 * RDMA device interface
 *
 * Copyright (C) 2025 Kylinsoft
 *
 * Authors:
 *      Xiong Weimin <xiongweimin@kylinos.cn>
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/cutils.h"
#include "hw/pci/pci.h"
#include "hw/qdev-core.h"
#include "hw/qdev-properties.h"
#include "hw/virtio/vhost.h"
#include "hw/virtio/vhost-user-rdma.h"
#include "hw/virtio/virtio.h"
#include "hw/virtio/virtio-bus.h"
#include "hw/virtio/virtio-access.h"
#include "net/util.h"
#include "sysemu/sysemu.h"
#include "sysemu/runstate.h"

#define VHOST_USER_RDMA_MAX_QUEUES 256
#define VHOST_USER_RDMA_DEFAULT_DATA_QUEUE_PAIRS 2
#define VHOST_USER_RDMA_QUEUE_SIZE 1024
#define VRDMA_MAX_CQ 32
#define VRDMA_MAX_QP 16
#define VRDMA_CFG_NUM_DATA_QUEUES_OFF 8
#define VRDMA_PAIRED_MAC_LEN 6
#define VRDMA_CFG_F_PAIRED_NETDEV_MAC_VALID 0x1
#define VRDMA_CFG_RESERVED_PAIRED_MAC_OFF   0
#define VRDMA_CFG_RESERVED_PAIRED_FLAGS_OFF 6
#define VRDMA_CFG_PAIRED_REGION_LEN         7

static const int user_feature_bits[] = {
    VIRTIO_F_VERSION_1,
    VIRTIO_RING_F_INDIRECT_DESC,
    VIRTIO_RING_F_EVENT_IDX,
    VIRTIO_F_NOTIFY_ON_EMPTY,
    VHOST_INVALID_FEATURE_BIT
};

static void vhost_user_rdma_event(void *opaque, QEMUChrEvent event);

static void vhost_user_rdma_apply_paired_netdev_config(VHostUserRdma *r,
                                                       bool *applied,
                                                       Error **errp)
{
    uint8_t *reserved = r->rdmacfg.reserved;
    uint8_t mac[VRDMA_PAIRED_MAC_LEN];
    bool has_source = false;

    if (applied) {
        *applied = false;
    }

    if (r->paired_net_mac && r->paired_net_mac[0]) {
        has_source = true;
        if (net_parse_macaddr(mac, r->paired_net_mac) < 0) {
            error_setg(errp,
                       "vhost-user-rdma: invalid paired-net-mac '%s'",
                       r->paired_net_mac);
            return;
        }
    } else if (r->paired_netdev_id && r->paired_netdev_id[0]) {
        PCIDevice *pdev = NULL;
        g_autofree char *mac_str = NULL;
        int ret;

        has_source = true;
        ret = pci_qdev_find_device(r->paired_netdev_id, &pdev);
        if (ret < 0 || !pdev) {
            error_setg(errp,
                       "vhost-user-rdma: paired-netdev '%s' not found",
                       r->paired_netdev_id);
            return;
        }

        mac_str = object_property_get_str(OBJECT(pdev), "mac", errp);
        if (!mac_str) {
            error_prepend(errp,
                          "vhost-user-rdma: paired-netdev '%s' has no usable mac property: ",
                          r->paired_netdev_id);
            return;
        }
        if (net_parse_macaddr(mac, mac_str) < 0) {
            error_setg(errp,
                       "vhost-user-rdma: paired-netdev '%s' has invalid mac '%s'",
                       r->paired_netdev_id, mac_str);
            return;
        }
    }

    if (!has_source) {
        return;
    }

    memset(&reserved[VRDMA_CFG_RESERVED_PAIRED_MAC_OFF], 0,
           VRDMA_PAIRED_MAC_LEN);
    reserved[VRDMA_CFG_RESERVED_PAIRED_FLAGS_OFF] &=
        ~VRDMA_CFG_F_PAIRED_NETDEV_MAC_VALID;
    memcpy(&reserved[VRDMA_CFG_RESERVED_PAIRED_MAC_OFF], mac,
           VRDMA_PAIRED_MAC_LEN);
    reserved[VRDMA_CFG_RESERVED_PAIRED_FLAGS_OFF] |=
        VRDMA_CFG_F_PAIRED_NETDEV_MAC_VALID;

    if (applied) {
        *applied = true;
    }

}

static int vhost_user_rdma_refresh_config(VHostUserRdma *r, bool sync_backend,
                                          Error **errp)
{
    bool paired_applied = false;
    uint32_t offset = offsetof(struct virtio_rdma_config, reserved) +
                      VRDMA_CFG_RESERVED_PAIRED_MAC_OFF;
    int ret;

    ret = vhost_dev_get_config(&r->dev, (uint8_t *)&r->rdmacfg,
                               sizeof(struct virtio_rdma_config), errp);
    if (ret < 0) {
        return ret;
    }

    /* Push data-queue-pairs into config for guest driver (backend may override). */
    stl_le_p(&r->rdmacfg.reserved[VRDMA_CFG_NUM_DATA_QUEUES_OFF],
             (uint32_t)r->data_queue_pairs);

    vhost_user_rdma_apply_paired_netdev_config(r, &paired_applied, errp);
    if (errp && *errp) {
        return -EINVAL;
    }

    if (!sync_backend || !paired_applied) {
        return 0;
    }

    ret = vhost_dev_set_config(&r->dev,
                               &r->rdmacfg.reserved[VRDMA_CFG_RESERVED_PAIRED_MAC_OFF],
                               offset, VRDMA_CFG_PAIRED_REGION_LEN,
                               VHOST_SET_CONFIG_TYPE_FRONTEND);
    if (ret < 0) {
        error_setg(errp,
                   "vhost-user-rdma: failed to push paired virtio-net config to backend: %s",
                   strerror(-ret));
        return ret;
    }

    return 0;
}

static int vhost_user_rdma_start(VirtIODevice *vdev)
{
    VHostUserRdma *r = VHOST_USER_RDMA(vdev);
    BusState *qbus = BUS(qdev_get_parent_bus(DEVICE(vdev)));
    VirtioBusClass *k = VIRTIO_BUS_GET_CLASS(qbus);
    int i, ret;

    if (!k->set_guest_notifiers) {
        error_report("binding does not support guest notifiers");
        return -ENOSYS;
    }

    ret = vhost_dev_enable_notifiers(&r->dev, vdev);
    if (ret < 0) {
        error_report("Error enabling host notifiers: %d", -ret);
        return ret;
    }

    ret = k->set_guest_notifiers(qbus->parent, r->dev.nvqs, true);
    if (ret < 0) {
        error_report("Error binding guest notifier: %d", -ret);
        goto err_host_notifiers;
    }

    r->dev.acked_features = vdev->guest_features;

    ret = vhost_dev_start(&r->dev, vdev, true);
    if (ret < 0) {
        error_report("Error starting vhost: %d", -ret);
        goto err_guest_notifiers;
    }
    r->started_vu = true;

    for (i = 0; i < r->dev.nvqs; i++) {
        vhost_virtqueue_mask(&r->dev, vdev, i, false);
    }

    return ret;

err_guest_notifiers:
    k->set_guest_notifiers(qbus->parent, r->dev.nvqs, false);
err_host_notifiers:
    vhost_dev_disable_notifiers(&r->dev, vdev);
    return ret;
}

static void vhost_user_rdma_stop(VirtIODevice *vdev)
{
    VHostUserRdma *r = VHOST_USER_RDMA(vdev);
    BusState *qbus = BUS(qdev_get_parent_bus(DEVICE(vdev)));
    VirtioBusClass *k = VIRTIO_BUS_GET_CLASS(qbus);
    int ret;

    if (!r->started_vu) {
        return;
    }
    r->started_vu = false;

    if (!k->set_guest_notifiers) {
        return;
    }

    vhost_dev_stop(&r->dev, vdev, true);

    ret = k->set_guest_notifiers(qbus->parent, r->dev.nvqs, false);
    if (ret < 0) {
        error_report("vhost guest notifier cleanup failed: %d", ret);
        return;
    }

    vhost_dev_disable_notifiers(&r->dev, vdev);
}

static int vhost_user_rdma_handle_config_change(struct vhost_dev *dev)
{
    int ret;
    VHostUserRdma *r = VHOST_USER_RDMA(dev->vdev);
    Error *local_err = NULL;

    ret = vhost_user_rdma_refresh_config(r, false, &local_err);
    if (ret < 0) {
        if (local_err) {
            error_report_err(local_err);
        } else {
            error_report("vhost-user-rdma: get config space failed");
        }
        return -1;
    }

    virtio_notify_config(dev->vdev);
    return 0;
}

const VhostDevConfigOps rdma_ops = {
    .vhost_dev_config_notifier = vhost_user_rdma_handle_config_change,
};

static int vhost_user_rdma_connect(DeviceState *dev)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(dev);
    VHostUserRdma *r = VHOST_USER_RDMA(vdev);
    int ret = 0;
    Error *local_err = NULL;

    if (r->connected) {
        return 0;
    }
    r->connected = true;

    r->dev.nvqs = r->num_queues;
    r->dev.vqs = r->vhost_vqs;
    r->dev.vq_index = 0;
    r->dev.backend_features = 0;

    vhost_dev_set_config_notifier(&r->dev, &rdma_ops);

    ret = vhost_dev_init(&r->dev, &r->vhost_user,
                         VHOST_BACKEND_TYPE_USER, 0, &local_err);
    if (ret < 0) {
        error_report("vhost-user-rdma: vhost initialization failed: %s",
                     strerror(-ret));
        r->connected = false;
        return ret;
    }

    ret = vhost_user_rdma_refresh_config(r, true, &local_err);
    if (ret < 0) {
        if (local_err) {
            error_report_err(local_err);
        } else {
            error_report("vhost-user-rdma: get rdma config failed");
        }
        goto err_cleanup;
    }

    /* restore vhost state */
    if (virtio_device_started(vdev, vdev->status)) {
        ret = vhost_user_rdma_start(vdev);
        if (ret < 0) {
            error_report("vhost-user-rdma: vhost start failed: %s",
                         strerror(-ret));
            goto err_cleanup;
        }
    }
    return 0;

err_cleanup:
    vhost_dev_cleanup(&r->dev);
    r->connected = false;
    return ret;
}

static void vhost_user_rdma_disconnect(DeviceState *dev)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(dev);
    VHostUserRdma *s = VHOST_USER_RDMA(vdev);

    if (!s->connected) {
        return;
    }
    s->connected = false;

    vhost_user_rdma_stop(vdev);

    vhost_dev_cleanup(&s->dev);
}

static void vhost_user_rdma_chr_closed_bh(void *opaque)
{
    DeviceState *dev = opaque;
    VirtIODevice *vdev = VIRTIO_DEVICE(dev);
    VHostUserRdma *r = VHOST_USER_RDMA(vdev);

    vhost_user_rdma_disconnect(dev);
    qemu_chr_fe_set_handlers(&r->chardev, NULL, NULL, vhost_user_rdma_event,
            NULL, opaque, NULL, true);
}

static void vhost_user_rdma_event(void *opaque, QEMUChrEvent event)
{
    DeviceState *dev = opaque;
    VirtIODevice *vdev = VIRTIO_DEVICE(dev);
    VHostUserRdma *r = VHOST_USER_RDMA(vdev);

    switch (event) {
    case CHR_EVENT_OPENED:
        if (vhost_user_rdma_connect(dev) < 0) {
            qemu_chr_fe_disconnect(&r->chardev);
            return;
        }
        break;
    case CHR_EVENT_CLOSED:
        if (runstate_is_running()) {
            AioContext *ctx = qemu_get_current_aio_context();

            qemu_chr_fe_set_handlers(&r->chardev, NULL, NULL, NULL, NULL,
                    NULL, NULL, false);
            aio_bh_schedule_oneshot(ctx, vhost_user_rdma_chr_closed_bh, opaque);
        }

        r->dev.started = false;
        break;
    case CHR_EVENT_BREAK:
    case CHR_EVENT_MUX_IN:
    case CHR_EVENT_MUX_OUT:
        /* Ignore */
        break;
    }
}

static void vhost_user_rdma_handle_output(VirtIODevice *vdev, VirtQueue *vq)
{
    VHostUserRdma *r = VHOST_USER_RDMA(vdev);
    int i, ret;

    QEMU_UNUSED_VAR(vq);

    if (!vdev->start_on_kick) {
        return;
    }

    if (!r->connected) {
        return;
    }

    if (r->dev.started) {
        return;
    }

    ret = vhost_user_rdma_start(vdev);
    if (ret < 0) {
        qemu_chr_fe_disconnect(&r->chardev);
        return;
    }

    for (i = 0; i < r->dev.nvqs; i++) {
        VirtQueue *kick_vq = virtio_get_queue(vdev, i);

        if (!virtio_queue_get_desc_addr(vdev, i)) {
            continue;
        }
        event_notifier_set(virtio_queue_get_host_notifier(kick_vq));
    }
}

static void vhost_user_rdma_update_config(VirtIODevice *vdev, uint8_t *config)
{
    VHostUserRdma *r = VHOST_USER_RDMA(vdev);

    memcpy(config, &r->rdmacfg, sizeof(struct virtio_rdma_config));
}

static void vhost_user_rdma_set_config(VirtIODevice *vdev,
                                    const uint8_t *config)
{
    VHostUserRdma *r = VHOST_USER_RDMA(vdev);
    Error *local_err = NULL;
    int ret;

    memcpy(&r->rdmacfg, config, sizeof(r->rdmacfg));
    vhost_user_rdma_apply_paired_netdev_config(r, NULL, &local_err);
    if (local_err) {
        error_report_err(local_err);
        return;
    }

    if (!r->connected) {
        return;
    }

    ret = vhost_dev_set_config(&r->dev, (const uint8_t *)&r->rdmacfg,
                               0, sizeof(r->rdmacfg),
                               VHOST_SET_CONFIG_TYPE_FRONTEND);
    if (ret < 0) {
        error_report("vhost-user-rdma: set device config space failed: %s",
                     strerror(-ret));
    }
}

static uint64_t vhost_user_rdma_get_features(VirtIODevice *vdev,
                                            uint64_t features,
                                            Error **errp)
{
    VHostUserRdma *s = VHOST_USER_RDMA(vdev);

    QEMU_UNUSED_VAR(errp);

    return vhost_get_features(&s->dev, user_feature_bits, features);
}

static void vhost_user_rdma_set_status(VirtIODevice *vdev, uint8_t status)
{
    VHostUserRdma *r = VHOST_USER_RDMA(vdev);
    bool should_start = virtio_device_started(vdev, status);
    int ret;

    if (!vdev->vm_running) {
        should_start = false;
    }

    if (!r->connected) {
        return;
    }

    if (r->dev.started == should_start) {
        return;
    }

    if (should_start) {
        ret = vhost_user_rdma_start(vdev);
        if (ret < 0) {
            error_report("vhost-user-rdma: vhost start failed: %s",
                        strerror(-ret));
            qemu_chr_fe_disconnect(&r->chardev);
        }
    } else {
        vhost_user_rdma_stop(vdev);
    }
}

static void vhost_user_rdma_device_realize(DeviceState *dev, Error **errp)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(dev);
    VHostUserRdma *r = VHOST_USER_RDMA(vdev);
    Error *err = NULL;
    int i, ret;

    if (!r->chardev.chr) {
        error_setg(errp, "vhost-user-rdma: chardev is mandatory");
        return;
    }

    if (r->data_queue_pairs <= 0 ||
        r->data_queue_pairs > VRDMA_MAX_QP) {
        error_setg(errp, "vhost-user-rdma: invalid data-queue-pairs (%d)",
                   r->data_queue_pairs);
        return;
    }

    if (r->num_queues <= 0) {
        r->num_queues = 1 + VRDMA_MAX_CQ + 2 * r->data_queue_pairs;
    }

    if (r->num_queues <= 0 ||
        r->num_queues > VHOST_USER_RDMA_MAX_QUEUES ||
        r->num_queues > VIRTIO_QUEUE_MAX) {
        error_setg(errp, "vhost-user-rdma: invalid number of IO queues (%d)",
                   r->num_queues);
        return;
    }

    if (!vhost_user_init(&r->vhost_user, &r->chardev, errp)) {
        return;
    }

    virtio_init(vdev, VIRTIO_ID_RDMA, sizeof(struct virtio_rdma_config));

    r->virtqs = g_new(VirtQueue *, r->num_queues);

    for (i = 0; i < r->num_queues; i++) {
        r->virtqs[i] = virtio_add_queue(vdev, VHOST_USER_RDMA_QUEUE_SIZE,
                                        vhost_user_rdma_handle_output);
    }

    r->vhost_vqs = g_new0(struct vhost_virtqueue, r->num_queues);
    r->connected = false;

    qemu_chr_fe_set_handlers(&r->chardev,  NULL, NULL, vhost_user_rdma_event,
                            NULL, (void *)dev, NULL, true);

reconnect:
    if (qemu_chr_fe_wait_connected(&r->chardev, &err) < 0) {
        error_report_err(err);
        goto virtio_err;
    }

    /* check whether vhost_user_rdma_connect() failed or not */
    if (!r->connected) {
        goto reconnect;
    }

    ret = vhost_user_rdma_refresh_config(r, false, &err);
    if (ret < 0) {
        if (err) {
            error_report_err(err);
        } else {
            error_report("vhost-user-rdma: get rdma config failed");
        }
        goto reconnect;
    }

    return;

virtio_err:
    g_free(r->vhost_vqs);
    r->vhost_vqs = NULL;
    for (i = 0; i < r->num_queues; i++) {
        virtio_delete_queue(r->virtqs[i]);
    }
    g_free(r->virtqs);
    virtio_cleanup(vdev);
    vhost_user_cleanup(&r->vhost_user);
}

static void vhost_user_rdma_device_unrealize(DeviceState *dev)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(dev);
    VHostUserRdma *r = VHOST_USER_RDMA(dev);
    int i;

    virtio_set_status(vdev, 0);
    qemu_chr_fe_set_handlers(&r->chardev,  NULL, NULL, NULL,
                            NULL, NULL, NULL, false);
    vhost_dev_cleanup(&r->dev);
    g_free(r->vhost_vqs);
    r->vhost_vqs = NULL;
    for (i = 0; i < r->num_queues; i++) {
        virtio_delete_queue(r->virtqs[i]);
    }
    g_free(r->virtqs);
    virtio_cleanup(vdev);
    vhost_user_cleanup(&r->vhost_user);
}

static void vhost_user_rdma_instance_init(Object *obj)
{
    VHostUserRdma *r = VHOST_USER_RDMA(obj);

    device_add_bootindex_property(obj, &r->bootindex, "bootindex",
                                "bootindex", DEVICE(obj));
}

static const VMStateDescription vmstate_vhost_user_rdma = {
    .name = "vhost-user-rdma",
    .minimum_version_id = 1,
    .version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_VIRTIO_DEVICE,
        VMSTATE_END_OF_LIST()
    },
};

static Property vhost_user_rdma_properties[] = {
    DEFINE_PROP_CHR("chardev", VHostUserRdma, chardev),
    DEFINE_PROP_INT32("num-queues", VHostUserRdma, num_queues, 0),
    DEFINE_PROP_INT32("data-queue-pairs", VHostUserRdma, data_queue_pairs,
              VHOST_USER_RDMA_DEFAULT_DATA_QUEUE_PAIRS),
    DEFINE_PROP_STRING("paired-netdev", VHostUserRdma, paired_netdev_id),
    DEFINE_PROP_STRING("paired-net-mac", VHostUserRdma, paired_net_mac),
    DEFINE_PROP_END_OF_LIST(),
};

static void vhost_user_rdma_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    VirtioDeviceClass *vdc = VIRTIO_DEVICE_CLASS(klass);

    device_class_set_props(dc, vhost_user_rdma_properties);
    dc->vmsd = &vmstate_vhost_user_rdma;
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);

    vdc->realize = vhost_user_rdma_device_realize;
    vdc->unrealize = vhost_user_rdma_device_unrealize;
    vdc->get_config = vhost_user_rdma_update_config;
    vdc->set_config = vhost_user_rdma_set_config;
    vdc->get_features = vhost_user_rdma_get_features;
    vdc->set_status = vhost_user_rdma_set_status;
}

static const TypeInfo vhost_user_rdma_info = {
    .name = TYPE_VHOST_USER_RDMA,
    .parent = TYPE_VIRTIO_DEVICE,
    .instance_size = sizeof(VHostUserRdma),
    .instance_init = vhost_user_rdma_instance_init,
    .class_init = vhost_user_rdma_class_init,
};

static void virtio_register_types(void)
{
    type_register_static(&vhost_user_rdma_info);
}

type_init(virtio_register_types)
