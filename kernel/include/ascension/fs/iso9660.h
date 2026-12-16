#ifndef FS_ISO9660_H
#define FS_ISO9660_H

#include "drivers/storage/block.h"
#include <ascension/fs/vfs.h>
#include <stdbool.h>
#include <stdint.h>

/* Read-only ISO 9660 driver with Joliet and Rock Ridge (SUSP) support. */
#define ISO9660_BLOCK_SIZE 2048

int iso9660_mount(struct block_device *dev, vfs_node_t *mountpoint);
int iso9660_mount_ex(struct block_device *dev, vfs_node_t *mountpoint,
                     const char *options);
void iso9660_unmount(vfs_node_t *root);
int iso9660_live_nodes(vfs_node_t *root);
int iso9660_statfs_impl(vfs_node_t *node, struct statfs_buf *buf);

#endif /* FS_ISO9660_H */
