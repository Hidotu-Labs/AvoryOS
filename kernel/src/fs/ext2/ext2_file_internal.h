/* Shared by ext2_file.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_EXT2_EXT2_FILE_INTERNAL_H
#define SRC_FS_EXT2_EXT2_FILE_INTERNAL_H

#include "ext2_internal.h"
#include <ascension/fs/ext4/ext4.h>
#include <ascension/fs/ext4/ext4_extent.h>
#include <ascension/mm/vmm.h>
#include <ascension/syscalls/syscall.h>
#include "arch/uaccess.h"
#include <ascension/sched/sched.h>

int ext2_unlink_impl(vfs_node_t *node, char *name);

#endif
