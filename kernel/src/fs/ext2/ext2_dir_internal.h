/* Shared by ext2_dir.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_EXT2_EXT2_DIR_INTERNAL_H
#define SRC_FS_EXT2_EXT2_DIR_INTERNAL_H

#include "ext2_internal.h"
#include "fs/ext4/ext4_dir_index.h"
#include <ascension/fs/ext4/ext4_extent.h>
#include <ascension/sched/sched.h>

vfs_node_t *ext2_finddir_impl(vfs_node_t *node, char *name);

#endif
