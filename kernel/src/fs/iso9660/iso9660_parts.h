/* Shared by iso9660.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_ISO9660_ISO9660_PARTS_H
#define SRC_FS_ISO9660_ISO9660_PARTS_H

#include <ascension/fs/iso9660.h>
#include "iso9660_internal.h"
#include "arch/uaccess.h"
#include "console/klog.h"
#include <ascension/mm/heap.h>
#include <ascension/fs/vfs.h>
#include <stddef.h>
#include <stdint.h>

void iso_entry_cleanup(iso_entry_t *entry);
int iso_dev_read_bytes(iso_mount_t *mnt, uint64_t offset, uint32_t size,
                       uint8_t *dst, bool user_dst);
int iso_read_logical_block(iso_mount_t *mnt, uint32_t lba, uint8_t *buf);
int iso_parse_dir_record(iso_mount_t *mnt, const uint8_t *rec,
                                uint32_t rec_len, uint32_t fallback_ino,
                                bool want_symlink, iso_entry_t *e);
vfs_node_t *iso_finddir_impl(vfs_node_t *node, char *name);
struct dirent *iso_readdir_impl(vfs_node_t *node, uint64_t cookie);
int iso_readdir_batch_impl(vfs_node_t *node, uint64_t cookie,
                                  readdir_emit_t emit, void *ctx);
int iso9660_statfs_impl(vfs_node_t *node, struct statfs_buf *buf);

#endif
