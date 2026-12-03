/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_VIRTIO_FS_H
#define HW_VIRTIO_FS_H

#include "standard-headers/linux/virtio_fs.h"

/* Notification fields not yet present in the imported Linux UAPI. */
#define VIRTIO_FS_F_NOTIFICATION 0

typedef struct QEMU_PACKED VirtIOFSConfig {
    struct virtio_fs_config fs;
    uint32_t notify_buf_size;
} VirtIOFSConfig;

#endif
