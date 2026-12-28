/* Shared by ramfs.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_PSEUDO_RAMFS_INTERNAL_H
#define SRC_FS_PSEUDO_RAMFS_INTERNAL_H

#include <ascension/fs/ramfs.h>
#include "console/klog.h"
#include "lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/sched/sched.h>
#include "arch/uaccess.h"

int ramfs_statfs(vfs_node_t *node, struct statfs_buf *buf);
void ramfs_destroy_node(vfs_node_t *node);
uint32_t ramfs_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                    uint8_t *buffer);
uint32_t ramfs_write(vfs_node_t *node, uint32_t offset, uint32_t size,
                     uint8_t *buffer);
int ramfs_truncate(vfs_node_t *node, uint32_t new_len);
int ramfs_fallocate(vfs_node_t *node, int mode, uint32_t offset, uint32_t len);

#endif
