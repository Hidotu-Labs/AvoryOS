#include "ext2_file_internal.h"

int ext2_chmod_impl(vfs_node_t *node, uint16_t permission) {
  ext2_mount_t *mnt = (ext2_mount_t *)node->device;
  if (!mnt)
    return -1;
  if (mnt->read_only)
    return -30;
  if (ext3_journal_start(mnt) != 0)
    return -1;

  ext2_inode_t inode;
  if (ext2_read_inode(mnt, node->inode, &inode)) {
    ext3_journal_stop(mnt);
    return -1;
  }

  inode.i_mode  = (inode.i_mode & 0xF000) | (permission & 0x0FFF);
  inode.i_ctime = ext2_current_time();

  if (ext2_write_inode(mnt, node->inode, &inode)) {
    ext3_journal_stop(mnt);
    return -1;
  }

  node->mask = permission & 0x0FFF;
  return ext3_journal_stop(mnt);
}

int ext2_chown_impl(vfs_node_t *node, uint32_t uid, uint32_t gid) {
  ext2_mount_t *mnt = (ext2_mount_t *)node->device;
  if (!mnt)
    return -1;
  if (mnt->read_only)
    return -30;
  if (ext3_journal_start(mnt) != 0)
    return -1;

  ext2_inode_t inode;
  if (ext2_read_inode(mnt, node->inode, &inode)) {
    ext3_journal_stop(mnt);
    return -1;
  }

  uint32_t now = ext2_current_time();
  if (inode.i_uid == uid && inode.i_gid == gid && inode.i_ctime == now) {
    node->uid = uid;
    node->gid = gid;
    return ext3_journal_stop(mnt);
  }

  inode.i_uid   = uid;
  inode.i_gid   = gid;
  inode.i_ctime = now;

  if (ext2_write_inode(mnt, node->inode, &inode)) {
    ext3_journal_stop(mnt);
    return -1;
  }

  node->uid = uid;
  node->gid = gid;
  return ext3_journal_stop(mnt);
}

int ext2_utime_impl(vfs_node_t *node, uint32_t atime, uint32_t mtime) {
  ext2_mount_t *mnt = (ext2_mount_t *)node->device;
  if (!mnt)
    return -1;
  if (mnt->read_only)
    return -30;

  ext2_inode_t inode;
  if (ext2_read_inode(mnt, node->inode, &inode))
    return -1;

  inode.i_atime = atime;
  inode.i_mtime = mtime;
  inode.i_ctime = ext2_current_time();

  /* Writing without ownership (EINTR while queued) would bypass the journal
   * and race another owner's checkpoint of the same inode block. */
  int jrc = ext3_journal_start(mnt);
  if (jrc)
    return jrc;
  if (ext2_write_inode(mnt, node->inode, &inode)) {
    ext3_journal_stop(mnt);
    return -1;
  }
  ext3_journal_stop(mnt);

  node->atime = atime;
  node->mtime = mtime;
  node->ctime = inode.i_ctime;
  return 0;
}

int ext2_unlink_impl(vfs_node_t *node, char *name) {
  ext2_mount_t *mnt = (ext2_mount_t *)node->device;
  if (!mnt)
    return -1;
  if (mnt->read_only)
    return -30;

  if (ext3_journal_start(mnt) != 0)
    return -1;

  /* A registered node frees the inode when it goes, unless the file is still
   * open. The caller's own node cannot be relied on for that: the name may
   * have been replaced since it looked, or not have existed then. */
  int result = -1;
  ext2_inode_t inode;
  vfs_node_t *target = ext2_finddir_vfs(node, name);
  if (target && (target->flags & FS_TYPE_MASK) != FS_DIRECTORY &&
      ext2_read_inode(mnt, target->inode, &inode) == 0 &&
      (inode.i_mode & 0xF000) != EXT2_S_IFDIR &&
      ext2_remove_dir_entry(mnt, node->inode, name) == 0) {
    if (inode.i_links_count > 0)
      inode.i_links_count--;
    if (inode.i_links_count == 0)
      inode.i_dtime = ext2_current_time();
    result = ext2_write_inode(mnt, target->inode, &inode) ? -5 : 0;
  }
  ext2_node_drop(target);
  int stop = ext3_journal_stop(mnt);
  return result ? result : (stop ? -5 : 0);
}

/* Real hard link: one more directory entry and i_links_count for an existing
 * regular inode.  The VFS used to emulate link() by creating a new file and
 * copying the data, so every hardlinked package file (git ships ~140 names
 * for one binary) cost a full copy and a failed copy left the name missing. */
int ext2_link_impl(vfs_node_t *dir, char *name, vfs_node_t *target) {
  ext2_mount_t *mnt = (ext2_mount_t *)dir->device;
  if (!mnt || !target || target->device != dir->device)
    return -18; /* EXDEV */
  if (mnt->read_only)
    return -30;
  if (!name || !name[0] || strlen(name) > 255)
    return -36;
  if (ext3_journal_start(mnt) != 0)
    return -5;

  int rc = 0;
  ext2_inode_t inode;
  if (ext2_read_inode(mnt, target->inode, &inode)) {
    rc = -5;
  } else if ((inode.i_mode & 0xF000) != EXT2_S_IFREG) {
    rc = -1; /* EPERM: directories and special nodes are not linked here */
  } else if (inode.i_links_count == 0) {
    rc = -2; /* being deleted */
  } else if (inode.i_links_count >= 65000) {
    rc = -31; /* EMLINK */
  } else {
    vfs_node_t *existing = ext2_finddir_impl(dir, name);
    if (existing) {
      kfree(existing);
      rc = -17;
    } else if (ext2_add_dir_entry(mnt, dir->inode, target->inode, name,
                                  EXT2_FT_REG_FILE)) {
      rc = -28;
    } else {
      inode.i_links_count++;
      inode.i_ctime = ext2_current_time();
      if (ext2_write_inode(mnt, target->inode, &inode))
        rc = -5;
    }
  }
  if (ext3_journal_stop(mnt) != 0 && rc == 0)
    rc = -5;
  return rc;
}

static int ext2_rmdir_locked(vfs_node_t *node, char *name) {
  ext2_mount_t *mnt = (ext2_mount_t *)node->device;

  vfs_node_t *target = ext2_finddir_impl(node, name);
  if (!target)
    return -1;

  uint32_t target_ino = target->inode;
  kfree(target);

  ext2_inode_t inode;
  if (ext2_read_inode(mnt, target_ino, &inode))
    return -1;

  if ((inode.i_mode & 0xF000) != EXT2_S_IFDIR)
    return -1;

  if (!ext2_dir_is_empty(mnt, target_ino))
    return -1;

  if (ext2_remove_dir_entry(mnt, node->inode, name))
    return -1;

  ext2_free_all_blocks(mnt, &inode);
  inode.i_links_count = 0;
  inode.i_dtime       = ext2_current_time();
  ext2_write_inode(mnt, target_ino, &inode);
  ext2_free_inode(mnt, target_ino);

  ext2_inode_t parent_inode;
  if (ext2_read_inode(mnt, node->inode, &parent_inode) == 0) {
    if (parent_inode.i_links_count > 0)
      parent_inode.i_links_count--;
    ext2_write_inode(mnt, node->inode, &parent_inode);
  }

  uint32_t group = (target_ino - 1) / mnt->inodes_per_group;
  uint32_t used_dirs = ext2_bgd_used_dirs(&mnt->bgdt[group]);
  if (used_dirs > 0)
    ext2_bgd_set_used_dirs(&mnt->bgdt[group], used_dirs - 1);
  ext2_mark_group_dirty(mnt, group);
  return 0;
}

/* One transaction from the lookup on: a file created in the directory after
 * the emptiness check, or a second rmdir, would otherwise lose or free blocks
 * that are in use. */
int ext2_rmdir_impl(vfs_node_t *node, char *name) {
  ext2_mount_t *mnt = (ext2_mount_t *)node->device;
  if (!mnt)
    return -1;
  if (mnt->read_only)
    return -30;
  if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
    return -1;
  if (ext3_journal_start(mnt) != 0)
    return -1;
  int result = ext2_rmdir_locked(node, name);
  int stop = ext3_journal_stop(mnt);
  return result ? result : (stop ? -5 : 0);
}

static int ext2_mknod_locked(vfs_node_t *node, char *name, uint16_t permission,
                             uint32_t flags, void *device) {
  bool is_fifo = flags == FS_PIPE;

  if (ext2_create_impl(node, name, permission) < 0)
    return -1;

  vfs_node_t *new_node = ext2_finddir_impl(node, name);
  if (!new_node)
    return -1;

  ext2_mount_t *mnt = (ext2_mount_t *)node->device;
  ext2_inode_t inode;
  if (ext2_read_inode(mnt, new_node->inode, &inode) != 0) {
    kfree(new_node);
    return -1;
  }

  /* A socket owns no data: e2fsck rejects one that still carries the empty
   * extent root (EXTENTS_FL plus a header in i_block) that create gave it,
   * and its directory entry must say SOCK, not REG_FILE. */
  inode.i_mode = (inode.i_mode & 0x0FFF) | (is_fifo ? EXT2_S_IFIFO : EXT2_S_IFSOCK);
  inode.i_flags &= ~EXT4_EXTENTS_FL;
  memset(inode.i_block, 0, sizeof(inode.i_block));
  ext2_write_inode(mnt, new_node->inode, &inode);
  ext2_replace_dir_entry(mnt, node->inode, name, new_node->inode,
                         is_fifo ? EXT2_FT_FIFO : EXT2_FT_SOCK);
  if (is_fifo) {
    kfree(new_node);
    return 0;
  }

  new_node->flags  = FS_SOCKET;
  new_node->device = device;
  kfree(new_node);
  return 0;
}

/* Create and retype are one transaction: nobody sees the regular file. */
int ext2_mknod_impl(vfs_node_t *node, char *name, uint16_t permission,
                    uint32_t flags, void *device) {
  if (!node || !node->device)
    return -1;
  ext2_mount_t *mnt = (ext2_mount_t *)node->device;
  if (mnt->read_only)
    return -30;
  if (flags != FS_SOCKET && flags != FS_PIPE)
    return -1;
  int rc = ext3_journal_start(mnt);
  if (rc)
    return rc;
  rc = ext2_mknod_locked(node, name, permission, flags, device);
  int stop = ext3_journal_stop(mnt);
  return rc ? rc : (stop ? -5 : 0);
}
