/* Shared by procfs.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_PSEUDO_PROCFS_PARTS_H
#define SRC_FS_PSEUDO_PROCFS_PARTS_H

#include "procfs_internal.h"

int procfs_statfs(vfs_node_t *node, struct statfs_buf *buf);
int procfs_truncate(vfs_node_t *node, uint32_t size);
void procfs_node_init(vfs_node_t *node);
int procfs_self_readlink(vfs_node_t *node, char *buf, uint32_t size);

#endif
