/*
 * Vhost-user filesystem virtio device
 *
 * Copyright 2018-2019 Red Hat, Inc.
 *
 * Authors:
 *  Stefan Hajnoczi <stefanha@redhat.com>
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * (at your option) any later version.  See the COPYING file in the
 * top-level directory.
 */

#include "qemu/osdep.h"
#include <sys/ioctl.h>
#include "hw/virtio/virtio-fs.h"
#include "qapi/error.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "hw/virtio/virtio-bus.h"
#include "hw/virtio/virtio-access.h"
#include "qemu/error-report.h"
#include "hw/virtio/vhost.h"
#include "hw/virtio/vhost-user-fs.h"
#include "migration/blocker.h"
#include "qemu/main-loop.h"
#include "monitor/monitor.h"
#include "system/system.h"

static const int user_feature_bits[] = {
    VIRTIO_FS_F_NOTIFICATION,
    VIRTIO_F_VERSION_1,
    VIRTIO_RING_F_INDIRECT_DESC,
    VIRTIO_RING_F_EVENT_IDX,
    VIRTIO_F_NOTIFY_ON_EMPTY,
    VIRTIO_F_RING_PACKED,
    VIRTIO_F_IOMMU_PLATFORM,
    VIRTIO_F_RING_RESET,
    VIRTIO_F_IN_ORDER,
    VIRTIO_F_NOTIFICATION_DATA,
    VHOST_INVALID_FEATURE_BIT
};

static void vuf_get_config(VirtIODevice *vdev, uint8_t *config)
{
    VHostUserFS *fs = VHOST_USER_FS(vdev);
    VirtIOFSConfig fscfg = {};

    memcpy(fscfg.fs.tag, fs->conf.tag, strlen(fs->conf.tag));
    virtio_stl_p(vdev, &fscfg.fs.num_request_queues,
                 fs->conf.num_request_queues);

    if (fs->conf.notification) {
        virtio_stl_p(vdev, &fscfg.notify_buf_size, 32);
    }
    memcpy(config, &fscfg, vdev->config_len);
}

static int vuf_start(VirtIODevice *vdev)
{
    VHostUserFS *fs = VHOST_USER_FS(vdev);
    BusState *qbus = BUS(qdev_get_parent_bus(DEVICE(vdev)));
    VirtioBusClass *k = VIRTIO_BUS_GET_CLASS(qbus);
    int ret;
    int i;

    if (!k->set_guest_notifiers) {
        error_report("binding does not support guest notifiers");
        return -ENOSYS;
    }

    ret = vhost_dev_enable_notifiers(&fs->vhost_dev, vdev);
    if (ret < 0) {
        error_report("Error enabling host notifiers: %d", -ret);
        return ret;
    }

    ret = k->set_guest_notifiers(qbus->parent, fs->vhost_dev.nvqs, true);
    if (ret < 0) {
        error_report("Error binding guest notifier: %d", -ret);
        goto err_host_notifiers;
    }

    fs->vhost_dev.acked_features = vdev->guest_features;
    ret = vhost_dev_start(&fs->vhost_dev, vdev, true);
    if (ret < 0) {
        error_report("Error starting vhost: %d", -ret);
        goto err_guest_notifiers;
    }

    /*
     * guest_notifier_mask/pending not used yet, so just unmask
     * everything here.  virtio-pci will do the right thing by
     * enabling/disabling irqfd.
     */
    for (i = 0; i < fs->vhost_dev.nvqs; i++) {
        vhost_virtqueue_mask(&fs->vhost_dev, vdev, i, false);
    }

    return 0;

err_guest_notifiers:
    k->set_guest_notifiers(qbus->parent, fs->vhost_dev.nvqs, false);
err_host_notifiers:
    vhost_dev_disable_notifiers(&fs->vhost_dev, vdev);
    return ret;
}

static int vuf_stop(VirtIODevice *vdev)
{
    VHostUserFS *fs = VHOST_USER_FS(vdev);
    BusState *qbus = BUS(qdev_get_parent_bus(DEVICE(vdev)));
    VirtioBusClass *k = VIRTIO_BUS_GET_CLASS(qbus);
    int ret;

    if (!k->set_guest_notifiers) {
        return 0;
    }

    ret = fs->backend_lost ? vhost_dev_force_stop(&fs->vhost_dev, vdev, true) :
                             vhost_dev_stop(&fs->vhost_dev, vdev, true);

    if (k->set_guest_notifiers(qbus->parent, fs->vhost_dev.nvqs, false) < 0) {
        error_report("vhost guest notifier cleanup failed: %d", ret);
        return -1;
    }

    vhost_dev_disable_notifiers(&fs->vhost_dev, vdev);
    return ret;
}

static int vuf_set_status(VirtIODevice *vdev, uint8_t status)
{
    VHostUserFS *fs = VHOST_USER_FS(vdev);
    bool should_start = virtio_device_should_start(vdev, status);

    if (should_start && fs->backend_lost) {
        /* FEATURES_OK may already have succeeded when the socket closed. */
        qemu_bh_schedule(fs->backend_lost_bh);
        return -ENOTCONN;
    }

    if (fs->conf.notification && should_start &&
        !(status & VIRTIO_CONFIG_S_FEATURES_OK)) {
        /* Never renegotiate queue roles under a running backend. */
        if (vhost_dev_is_started(&fs->vhost_dev)) {
            vuf_stop(vdev);
        }
        error_report("virtio-fs x-notification requires FEATURES_OK "
                     "before DRIVER_OK");
        return -EINVAL;
    }

    if (vhost_dev_is_started(&fs->vhost_dev) == should_start) {
        return 0;
    }

    if (should_start) {
        return vuf_start(vdev);
    }
    return vuf_stop(vdev);
}

static uint64_t vuf_get_features(VirtIODevice *vdev,
                                 uint64_t features,
                                 Error **errp)
{
    VHostUserFS *fs = VHOST_USER_FS(vdev);

    if (fs->conf.notification) {
        virtio_add_feature(&features, VIRTIO_FS_F_NOTIFICATION);
    }
    return vhost_get_features(&fs->vhost_dev, user_feature_bits, features);
}

static void vuf_handle_output(VirtIODevice *vdev, VirtQueue *vq)
{
    /*
     * Not normally called; it's the daemon that handles the queue;
     * however virtio's cleanup path can call this.
     */
}

static void vuf_set_features(VirtIODevice *vdev, uint64_t features)
{
    VHostUserFS *fs = VHOST_USER_FS(vdev);
    unsigned int nvqs = 1 + fs->conf.num_request_queues +
                        virtio_has_feature(features, VIRTIO_FS_F_NOTIFICATION);

    if (!fs->conf.notification) {
        return;
    }

    /*
     * All rings are passed through at identical indices. Queue 1 changes
     * meaning at SET_FEATURES, not at realize: only the trailing ring needs
     * adding/removing. Both ends use bit 0 to interpret the active indices.
     */
    if (nvqs > fs->vhost_dev.nvqs) {
        virtio_add_queue(vdev, fs->conf.queue_size, vuf_handle_output);
    } else if (nvqs < fs->vhost_dev.nvqs) {
        virtio_del_queue(vdev, nvqs);
    }
    fs->vhost_dev.nvqs = nvqs;
    fs->vhost_dev.vq_index_end = nvqs;
}

static void vuf_guest_notifier_mask(VirtIODevice *vdev, int idx,
                                            bool mask)
{
    VHostUserFS *fs = VHOST_USER_FS(vdev);

    if (idx < 0 || idx >= fs->vhost_dev.nvqs) {
        return;
    }
    vhost_virtqueue_mask(&fs->vhost_dev, vdev, idx, mask);
}

static bool vuf_guest_notifier_pending(VirtIODevice *vdev, int idx)
{
    VHostUserFS *fs = VHOST_USER_FS(vdev);

    if (idx < 0 || idx >= fs->vhost_dev.nvqs) {
        return false;
    }
    return vhost_virtqueue_pending(&fs->vhost_dev, idx);
}

static bool vuf_validate_backend(struct vhost_dev *dev, uint64_t features,
                                 Error **errp)
{
    VHostUserFS *fs = container_of(dev, VHostUserFS, vhost_dev);
    bool mq = virtio_has_feature(dev->protocol_features,
                                 VHOST_USER_PROTOCOL_F_MQ);

    if (fs->conf.notification &&
        (!virtio_has_feature(features, VIRTIO_FS_F_NOTIFICATION) || !mq)) {
        error_setg(errp, "x-notification requires VIRTIO_FS_F_NOTIFICATION "
                   "and VHOST_USER_PROTOCOL_F_MQ from the backend");
        return false;
    }
    if (mq && dev->nvqs > dev->max_queues) {
        error_setg(errp, "virtio-fs needs %u queues but the backend supports "
                   "only %" PRIu64, dev->nvqs, dev->max_queues);
        return false;
    }
    return true;
}

static int vuf_validate_features(VirtIODevice *vdev)
{
    return VHOST_USER_FS(vdev)->backend_lost ? -ENOTCONN : 0;
}

static void vuf_backend_lost(void *opaque)
{
    VHostUserFS *fs = opaque;
    VirtIODevice *vdev = VIRTIO_DEVICE(fs);

    /* A replacement daemon has no knowledge of this mount's locks. */
    qemu_chr_fe_deinit(&fs->conf.chardev, false);
    if (vhost_dev_is_started(&fs->vhost_dev)) {
        vuf_stop(vdev);
    }
    if ((vdev->status & VIRTIO_CONFIG_S_DRIVER_OK) && !vdev->broken) {
        virtio_error(vdev, "virtio-fs: backend lost; device replacement required");
    }
}

static void vuf_chr_event(void *opaque, QEMUChrEvent event)
{
    VHostUserFS *fs = opaque;

    if (event == CHR_EVENT_CLOSED && !fs->backend_lost) {
        fs->backend_lost = true;
        /* Socket close can run inside a vhost-user control operation. */
        qemu_bh_schedule(fs->backend_lost_bh);
    }
}

static void vuf_device_realize(DeviceState *dev, Error **errp)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(dev);
    VHostUserFS *fs = VHOST_USER_FS(dev);
    unsigned int i;
    unsigned int base_nvqs = 1 + fs->conf.num_request_queues;
    unsigned int max_nvqs = base_nvqs + fs->conf.notification;
    size_t len;
    int ret;

    if (!fs->conf.chardev.chr) {
        error_setg(errp, "missing chardev");
        return;
    }

    if (!fs->conf.tag) {
        error_setg(errp, "missing tag property");
        return;
    }
    len = strlen(fs->conf.tag);
    if (len == 0) {
        error_setg(errp, "tag property cannot be empty");
        return;
    }
    if (len > sizeof_field(struct virtio_fs_config, tag)) {
        error_setg(errp, "tag property must be %zu bytes or less",
                   sizeof_field(struct virtio_fs_config, tag));
        return;
    }

    if (fs->conf.num_request_queues == 0) {
        error_setg(errp, "num-request-queues property must be larger than 0");
        return;
    }

    if (max_nvqs > VHOST_USER_MAX_VRINGS) {
        error_setg(errp, "virtio-fs cannot address more than %u vhost-user "
                   "queues", VHOST_USER_MAX_VRINGS);
        return;
    }

    if (!is_power_of_2(fs->conf.queue_size)) {
        error_setg(errp, "queue-size property must be a power of 2");
        return;
    }

    if (fs->conf.queue_size > VIRTQUEUE_MAX_SIZE) {
        error_setg(errp, "queue-size property must be %u or smaller",
                   VIRTQUEUE_MAX_SIZE);
        return;
    }

    if (!vhost_user_init(&fs->vhost_user, &fs->conf.chardev, errp)) {
        return;
    }

    fs->vhost_user.validate_backend = vuf_validate_backend;
    virtio_init(vdev, VIRTIO_ID_FS, fs->conf.notification ?
                sizeof(VirtIOFSConfig) : sizeof(struct virtio_fs_config));

    for (i = 0; i < base_nvqs; i++) {
        virtio_add_queue(vdev, fs->conf.queue_size, vuf_handle_output);
    }

    if (fs->conf.notification) {
        error_setg(&fs->migration_blocker,
                   "Migration is not supported with virtio-fs x-notification");
        if (migrate_add_blocker(&fs->migration_blocker, errp) < 0) {
            goto err_virtio;
        }
    }

    fs->vhost_dev.nvqs = max_nvqs;
    fs->vhost_vqs = g_new0(struct vhost_virtqueue, max_nvqs);
    fs->vhost_dev.vqs = fs->vhost_vqs;
    ret = vhost_dev_init(&fs->vhost_dev, &fs->vhost_user,
                         VHOST_BACKEND_TYPE_USER, 0, errp);
    if (ret < 0) {
        goto err_virtio;
    }

    fs->vhost_dev.nvqs = base_nvqs;
    if (fs->conf.notification) {
        fs->backend_lost = false;
        fs->backend_lost_bh = virtio_bh_new_guarded(dev, vuf_backend_lost, fs);
        qemu_chr_fe_set_handlers(&fs->conf.chardev, NULL, NULL, vuf_chr_event,
                                 NULL, fs, NULL, true);
        if (!qemu_chr_fe_backend_open(&fs->conf.chardev)) {
            vuf_chr_event(fs, CHR_EVENT_CLOSED);
        }
    }
    return;

err_virtio:
    migrate_del_blocker(&fs->migration_blocker);
    vhost_user_cleanup(&fs->vhost_user);
    for (i = 0; i < base_nvqs; i++) {
        virtio_del_queue(vdev, i);
    }
    virtio_cleanup(vdev);
    g_clear_pointer(&fs->vhost_vqs, g_free);
}

static void vuf_device_unrealize(DeviceState *dev)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(dev);
    VHostUserFS *fs = VHOST_USER_FS(dev);
    unsigned int nvqs = fs->vhost_dev.nvqs;
    unsigned int i;

    if (fs->backend_lost_bh) {
        qemu_chr_fe_set_handlers(&fs->conf.chardev, NULL, NULL, NULL,
                                 NULL, NULL, NULL, false);
        qemu_bh_delete(fs->backend_lost_bh);
        fs->backend_lost_bh = NULL;
    }

    /* This will stop vhost backend if appropriate. */
    vuf_set_status(vdev, 0);

    /* Clean all initialized vhost notifiers, not just the active rings. */
    fs->vhost_dev.nvqs = 1 + fs->conf.num_request_queues +
                         fs->conf.notification;
    vhost_dev_cleanup(&fs->vhost_dev);
    migrate_del_blocker(&fs->migration_blocker);

    vhost_user_cleanup(&fs->vhost_user);

    for (i = 0; i < nvqs; i++) {
        virtio_del_queue(vdev, i);
    }
    virtio_cleanup(vdev);
    g_clear_pointer(&fs->vhost_vqs, g_free);
}

static struct vhost_dev *vuf_get_vhost(VirtIODevice *vdev)
{
    VHostUserFS *fs = VHOST_USER_FS(vdev);
    return &fs->vhost_dev;
}

/**
 * Fetch the internal state from virtiofsd and save it to `f`.
 */
static int vuf_save_state(QEMUFile *f, void *pv, size_t size,
                          const VMStateField *field, JSONWriter *vmdesc)
{
    VirtIODevice *vdev = pv;
    VHostUserFS *fs = VHOST_USER_FS(vdev);
    Error *local_error = NULL;
    int ret;

    ret = vhost_save_backend_state(&fs->vhost_dev, f, &local_error);
    if (ret < 0) {
        error_reportf_err(local_error,
                          "Error saving back-end state of %s device %s "
                          "(tag: \"%s\"): ",
                          vdev->name, vdev->parent_obj.canonical_path,
                          fs->conf.tag ?: "<none>");
        return ret;
    }

    return 0;
}

/**
 * Load virtiofsd's internal state from `f` and send it over to virtiofsd.
 */
static int vuf_load_state(QEMUFile *f, void *pv, size_t size,
                          const VMStateField *field)
{
    VirtIODevice *vdev = pv;
    VHostUserFS *fs = VHOST_USER_FS(vdev);
    Error *local_error = NULL;
    int ret;

    ret = vhost_load_backend_state(&fs->vhost_dev, f, &local_error);
    if (ret < 0) {
        error_reportf_err(local_error,
                          "Error loading back-end state of %s device %s "
                          "(tag: \"%s\"): ",
                          vdev->name, vdev->parent_obj.canonical_path,
                          fs->conf.tag ?: "<none>");
        return ret;
    }

    return 0;
}

static bool vuf_is_internal_migration(void *opaque)
{
    /* TODO: Return false when an external migration is requested */
    return true;
}

static int vuf_check_migration_support(void *opaque)
{
    VirtIODevice *vdev = opaque;
    VHostUserFS *fs = VHOST_USER_FS(vdev);

    if (!vhost_supports_device_state(&fs->vhost_dev)) {
        error_report("Back-end of %s device %s (tag: \"%s\") does not support "
                     "migration through qemu",
                     vdev->name, vdev->parent_obj.canonical_path,
                     fs->conf.tag ?: "<none>");
        return -ENOTSUP;
    }

    return 0;
}

static const VMStateDescription vuf_backend_vmstate;

static int vuf_pre_load(void *opaque)
{
    VHostUserFS *fs = VHOST_USER_FS(opaque);

    if (fs->conf.notification) {
        error_report("Cannot load virtio-fs state with x-notification");
        return -ENOTSUP;
    }
    return 0;
}

static const VMStateDescription vuf_vmstate = {
    .name = "vhost-user-fs",
    .version_id = 0,
    .pre_load = vuf_pre_load,
    .fields = (const VMStateField[]) {
        VMSTATE_VIRTIO_DEVICE,
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vuf_backend_vmstate,
        NULL,
    }
};

static const VMStateDescription vuf_backend_vmstate = {
    .name = "vhost-user-fs-backend",
    .version_id = 0,
    .needed = vuf_is_internal_migration,
    .pre_load = vuf_check_migration_support,
    .pre_save = vuf_check_migration_support,
    .fields = (const VMStateField[]) {
        {
            .name = "back-end",
            .info = &(const VMStateInfo) {
                .name = "virtio-fs back-end state",
                .get = vuf_load_state,
                .put = vuf_save_state,
            },
        },
        VMSTATE_END_OF_LIST()
    },
};

static const Property vuf_properties[] = {
    DEFINE_PROP_CHR("chardev", VHostUserFS, conf.chardev),
    DEFINE_PROP_STRING("tag", VHostUserFS, conf.tag),
    DEFINE_PROP_UINT16("num-request-queues", VHostUserFS,
                       conf.num_request_queues, 1),
    DEFINE_PROP_UINT16("queue-size", VHostUserFS, conf.queue_size, 128),
    DEFINE_PROP_BOOL("x-notification", VHostUserFS, conf.notification, false),
};

static void vuf_instance_init(Object *obj)
{
    VHostUserFS *fs = VHOST_USER_FS(obj);

    device_add_bootindex_property(obj, &fs->bootindex, "bootindex",
                                  "/filesystem@0", DEVICE(obj));
}

static void vuf_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    VirtioDeviceClass *vdc = VIRTIO_DEVICE_CLASS(klass);

    device_class_set_props(dc, vuf_properties);
    dc->vmsd = &vuf_vmstate;
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
    vdc->realize = vuf_device_realize;
    vdc->unrealize = vuf_device_unrealize;
    vdc->get_features = vuf_get_features;
    vdc->validate_features = vuf_validate_features;
    vdc->set_features = vuf_set_features;
    vdc->get_config = vuf_get_config;
    vdc->set_status = vuf_set_status;
    vdc->guest_notifier_mask = vuf_guest_notifier_mask;
    vdc->guest_notifier_pending = vuf_guest_notifier_pending;
    vdc->get_vhost = vuf_get_vhost;
}

static const TypeInfo vuf_info = {
    .name = TYPE_VHOST_USER_FS,
    .parent = TYPE_VIRTIO_DEVICE,
    .instance_size = sizeof(VHostUserFS),
    .instance_init = vuf_instance_init,
    .class_init = vuf_class_init,
};

static void vuf_register_types(void)
{
    type_register_static(&vuf_info);
}

type_init(vuf_register_types)
