#include "ext2_dir_internal.h"

static int ext2_add_dir_entry_raw(ext2_mount_t *mnt, uint32_t dir_inode_num,
                       uint32_t child_inode_num, const char *name,
                       uint8_t file_type) {
  ext2_inode_t dir_inode;
  if (ext2_read_inode(mnt, dir_inode_num, &dir_inode))
    return -1;
  if (dir_inode.i_flags & EXT2_INDEX_FL) {
    /* The apparent slack in the root's '..' record contains the HTree
     * index. A failed indexed insertion must not fall through and overwrite
     * it with a dirent. This also applies to unsupported tree depths and
     * failed splits, which may already have staged journal updates. */
    return ext4_dx_add_entry(mnt, dir_inode_num, &dir_inode,
                             child_inode_num, name, file_type);
  }

  uint32_t name_len = strlen(name);
  uint32_t needed   = ((8 + name_len) + 3) & ~3u;

  uint8_t *block_buf = kmalloc(mnt->block_size);
  if (!block_buf)
    return -1;

  uint32_t dir_size = dir_inode.i_size;
  uint32_t byte_pos = 0;

  while (byte_pos < dir_size) {
    uint32_t logical_block   = byte_pos / mnt->block_size;
    uint32_t offset_in_block = byte_pos % mnt->block_size;

    if (offset_in_block == 0) {
      uint64_t disk_block =
          ext2_get_block_num(mnt, &dir_inode, logical_block);
      if (disk_block == 0)
        break;
      if (ext2_read_block(mnt, disk_block, block_buf) != 0) {
        kfree(block_buf);
        return -5;
      }
    }

    /* Without this, a record shorter than its name makes `slack` wrap and
     * the new entry lands past the end of block_buf. */
    if (!ext2_dirent_valid(mnt, block_buf, offset_in_block)) {
      kfree(block_buf);
      return -5;
    }
    ext2_dirent_t *entry = (ext2_dirent_t *)(block_buf + offset_in_block);

    uint32_t real_size = ((8 + entry->name_len) + 3) & ~3u;
    uint32_t slack     = entry->rec_len - real_size;

    if (slack >= needed) {
      uint32_t old_rec_len = entry->rec_len;
      entry->rec_len       = (uint16_t)real_size;

      ext2_dirent_t *new_entry =
          (ext2_dirent_t *)(block_buf + offset_in_block + real_size);
      new_entry->inode     = child_inode_num;
      new_entry->rec_len   = (uint16_t)(old_rec_len - real_size);
      new_entry->name_len  = (uint8_t)name_len;
      new_entry->file_type = file_type;
      memcpy(new_entry->name, name, name_len);

      uint64_t disk_block =
          ext2_get_block_num(mnt, &dir_inode, byte_pos / mnt->block_size);
      int result = ext3_journal_block(mnt, disk_block, block_buf);
      kfree(block_buf);
      return result;
    }

    byte_pos += entry->rec_len;
  }

  uint32_t logical_block = dir_size / mnt->block_size;
  uint64_t new_block = 0;
  if (dir_inode.i_flags & EXT4_EXTENTS_FL) {
    uint64_t allocated = 0;
    uint32_t count;
    if (ext4_alloc_extent(mnt, &dir_inode, dir_inode_num, logical_block, 1,
                          &allocated, &count) != 0) {
      kfree(block_buf);
      return -1;
    }
    new_block = allocated; // ext4_alloc_extent() already charged i_blocks
  } else {
    new_block = ext2_alloc_block(mnt);
    if (!new_block ||
        ext2_set_block_num(mnt, &dir_inode, logical_block, new_block) != 0) {
      if (new_block)
        ext2_free_block(mnt, new_block);
      kfree(block_buf);
      return -1;
    }
    dir_inode.i_blocks += mnt->block_size / 512;
  }
  dir_inode.i_size   += mnt->block_size;

  memset(block_buf, 0, mnt->block_size);
  ext2_dirent_t *new_entry = (ext2_dirent_t *)block_buf;
  new_entry->inode     = child_inode_num;
  new_entry->rec_len   = (uint16_t)mnt->block_size;
  new_entry->name_len  = (uint8_t)name_len;
  new_entry->file_type = file_type;
  memcpy(new_entry->name, name, name_len);

  int result = ext3_journal_block(mnt, new_block, block_buf);
  if (!result)
    result = ext2_write_inode(mnt, dir_inode_num, &dir_inode);

  kfree(block_buf);
  return result;
}

static int ext2_remove_dir_entry_raw(ext2_mount_t *mnt, uint32_t dir_inode_num,
                          const char *name) {
  ext2_inode_t dir_inode;
  if (ext2_read_inode(mnt, dir_inode_num, &dir_inode))
    return -1;

  uint32_t name_len = strlen(name);
  uint8_t *block_buf = kmalloc(mnt->block_size);
  if (!block_buf)
    return -1;

  uint32_t dir_size            = dir_inode.i_size;
  uint32_t byte_pos            = 0;
  uint32_t prev_offset         = 0;
  bool     prev_valid          = false;
  uint32_t current_block_start = 0;

  while (byte_pos < dir_size) {
    uint32_t logical_block   = byte_pos / mnt->block_size;
    uint32_t offset_in_block = byte_pos % mnt->block_size;

    if (offset_in_block == 0) {
      uint64_t disk_block =
          ext2_get_block_num(mnt, &dir_inode, logical_block);
      if (disk_block == 0)
        break;
      if (ext2_read_block(mnt, disk_block, block_buf) != 0)
        break;
      prev_valid           = false;
      current_block_start  = byte_pos;
    }

    if (!ext2_dirent_valid(mnt, block_buf, offset_in_block))
      break;
    ext2_dirent_t *entry = (ext2_dirent_t *)(block_buf + offset_in_block);

    if (entry->inode != 0 && entry->name_len == name_len) {
      bool match = true;
      for (uint32_t i = 0; i < name_len; i++) {
        if (entry->name[i] != name[i]) {
          match = false;
          break;
        }
      }
      if (match) {
        if (prev_valid) {
          ext2_dirent_t *prev =
              (ext2_dirent_t *)(block_buf + prev_offset);
          prev->rec_len += entry->rec_len;
        } else {
          entry->inode = 0;
        }
        uint64_t disk_block = ext2_get_block_num(
            mnt, &dir_inode, current_block_start / mnt->block_size);
        int result = ext3_journal_block(mnt, disk_block, block_buf);
        kfree(block_buf);
        return result;
      }
    }

    prev_offset = offset_in_block;
    prev_valid  = (entry->inode != 0);
    byte_pos   += entry->rec_len;
  }

  kfree(block_buf);
  return -1;
}

/* Replace an existing name without allocating or temporarily unlinking its
 * inode. Linear scanning also works for indexed directories: HTree index
 * blocks contain fake empty dirents and the real names live in leaf blocks. */
static int ext2_replace_dir_entry_raw(ext2_mount_t *mnt, uint32_t dir_inode_num,
                           const char *name, uint32_t child_inode_num,
                           uint8_t file_type) {
  ext2_inode_t inode;
  if (ext2_read_inode(mnt, dir_inode_num, &inode))
    return -5;
  uint8_t *buf = kmalloc(mnt->block_size);
  if (!buf)
    return -12;
  size_t name_len = strlen(name);
  int result = -2;
  for (uint32_t pos = 0; pos < inode.i_size; pos += mnt->block_size) {
    uint64_t block = 0;
    int mapping_error = 0;
    if (inode.i_flags & EXT4_EXTENTS_FL)
      block = ext4_get_block_num(mnt, &inode, pos / mnt->block_size);
    else
      mapping_error = ext2_get_block_num_checked(
          mnt, &inode, pos / mnt->block_size, &block);
    if (mapping_error || !block || ext2_read_block(mnt, block, buf)) {
      result = -5;
      break;
    }
    for (uint32_t offset = 0; offset < mnt->block_size;) {
      ext2_dirent_t *entry = (ext2_dirent_t *)(buf + offset);
      if (!ext2_dirent_valid(mnt, buf, offset)) {
        result = -5;
        goto out;
      }
      if (entry->inode && entry->name_len == name_len &&
          !memcmp(entry->name, name, name_len)) {
        entry->inode = child_inode_num;
        entry->file_type = file_type;
        result = ext3_journal_block(mnt, block, buf) ? -5 : 0;
        goto out;
      }
      offset += entry->rec_len;
    }
  }
out:
  kfree(buf);
  return result;
}

/* Every entry change is a directory content change: advance the directory's
 * mtime/ctime like Linux does. Userspace caches keyed on directory mtime
 * (KDE's KSycoca menu database, fontconfig, GTK icon caches) never notice
 * new or removed files otherwise. */
static void ext2_touch_dir(ext2_mount_t *mnt, uint32_t dir_inode_num) {
  ext2_inode_t dir;
  if (ext2_read_inode(mnt, dir_inode_num, &dir))
    return;
  uint32_t now = ext2_current_time();
  if (dir.i_mtime == now && dir.i_ctime == now)
    return;
  dir.i_mtime = dir.i_ctime = now;
  ext2_write_inode(mnt, dir_inode_num, &dir);
}

int ext2_add_dir_entry(ext2_mount_t *mnt, uint32_t dir_inode_num,
                       uint32_t child_inode_num, const char *name,
                       uint8_t file_type) {
  int result = ext2_add_dir_entry_raw(mnt, dir_inode_num, child_inode_num,
                                      name, file_type);
  ext2_dindex_add(mnt, dir_inode_num, name);
  if (result == 0)
    ext2_touch_dir(mnt, dir_inode_num);
  return result;
}

int ext2_remove_dir_entry(ext2_mount_t *mnt, uint32_t dir_inode_num,
                          const char *name) {
  int result = ext2_remove_dir_entry_raw(mnt, dir_inode_num, name);
  if (result == 0)
    ext2_touch_dir(mnt, dir_inode_num);
  return result;
}

int ext2_replace_dir_entry(ext2_mount_t *mnt, uint32_t dir_inode_num,
                           const char *name, uint32_t child_inode_num,
                           uint8_t file_type) {
  int result = ext2_replace_dir_entry_raw(mnt, dir_inode_num, name,
                                          child_inode_num, file_type);
  if (result == 0)
    ext2_touch_dir(mnt, dir_inode_num);
  return result;
}

/* The caller deletes the directory on true, so any part that cannot be read or
 * understood counts as not empty. */
bool ext2_dir_is_empty(ext2_mount_t *mnt, uint32_t inode_num) {
  ext2_inode_t inode;
  if (ext2_read_inode(mnt, inode_num, &inode))
    return false;

  uint8_t *block_buf = kmalloc(mnt->block_size);
  if (!block_buf)
    return false;

  uint32_t dir_size = inode.i_size;
  uint32_t byte_pos = 0;

  while (byte_pos < dir_size) {
    uint32_t logical_block   = byte_pos / mnt->block_size;
    uint32_t offset_in_block = byte_pos % mnt->block_size;

    if (offset_in_block == 0) {
      uint64_t disk_block = ext2_get_block_num(mnt, &inode, logical_block);
      if (disk_block == 0 ||
          ext2_read_block(mnt, disk_block, block_buf) != 0) {
        kfree(block_buf);
        return false;
      }
    }

    if (!ext2_dirent_valid(mnt, block_buf, offset_in_block)) {
      kfree(block_buf);
      return false;
    }
    ext2_dirent_t *entry = (ext2_dirent_t *)(block_buf + offset_in_block);

    if (entry->inode != 0) {
      bool is_dot    = (entry->name_len == 1 && entry->name[0] == '.');
      bool is_dotdot = (entry->name_len == 2 && entry->name[0] == '.' &&
                        entry->name[1] == '.');
      if (!is_dot && !is_dotdot) {
        kfree(block_buf);
        return false;
      }
    }

    byte_pos += entry->rec_len;
  }

  kfree(block_buf);
  return true;
}

int ext2_create_impl(vfs_node_t *node, char *name, uint16_t permission) {
  ext2_mount_t *mnt = (ext2_mount_t *)node->device;
  if (!mnt)
    return -1;
  if (mnt->read_only)
    return -30;

  /* Keep allocation, inode initialization, and directory insertion atomic.
   * Without the transaction (cancelled wait, read-only) nothing below is
   * serialized, so give up instead of mutating metadata unprotected. */
  int jret = ext3_journal_start(mnt);
  if (jret)
    return jret;

  /* Specific errnos: the syscall layer passes negatives through, and a bare -1
   * reaches userspace as EPERM, which sent callers (Mesa's shader cache)
   * chasing a permission problem that was really exhaustion or I/O. */
  vfs_node_t *existing = ext2_finddir_impl(node, name);
  if (existing) {
    kfree(existing);
    ext3_journal_stop(mnt);
    return -17; /* EEXIST */
  }

  uint32_t new_ino = ext2_alloc_inode(mnt);
  if (!new_ino) {
    kprintf("[EXT2] create '%s': no free inode (parent ino=%u)\n", name,
          node->inode);
    ext3_journal_stop(mnt);
    return -28; /* ENOSPC */
  }

  ext2_inode_t new_inode;
  memset(&new_inode, 0, sizeof(ext2_inode_t));
  new_inode.i_mode        = EXT2_S_IFREG | (permission & 0x0FFF);
  /* Publish the creator's ownership with the inode. IN_CREATE listeners and
   * other path walkers can run before the syscall's follow-up chown; exposing
   * uid 0 here lets them cache a root-owned copy of a user's new directory. */
  struct thread *creator = sched_get_current();
  new_inode.i_uid = creator ? creator->fsuid : 0;
  new_inode.i_gid = (node->mask & 02000) ? node->gid
                                      : (creator ? creator->fsgid : 0);
  new_inode.i_size        = 0;
  new_inode.i_links_count = 1;
  new_inode.i_blocks      = 0;

  uint32_t now        = ext2_current_time();
  new_inode.i_atime   = now;
  new_inode.i_ctime   = now;
  new_inode.i_mtime   = now;

  if (mnt->sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_EXTENTS)
    ext4_extent_init_inode(&new_inode);

  if (ext2_write_inode(mnt, new_ino, &new_inode)) {
    kprintf("[EXT2] create '%s': inode %u write failed\n", name, new_ino);
    ext3_journal_stop(mnt);
    return -5; /* EIO */
  }

  if (ext2_add_dir_entry(mnt, node->inode, new_ino, name, EXT2_FT_REG_FILE)) {
    kprintf("[EXT2] create '%s': directory entry insert failed (parent ino=%u)\n",
          name, node->inode);
    ext2_free_inode(mnt, new_ino);
    ext3_journal_stop(mnt);
    return -28; /* ENOSPC: directory could not grow, or the write failed */
  }

  ext3_journal_stop(mnt);
  return 0;
}

int ext2_mkdir_impl(vfs_node_t *node, char *name, uint16_t permission) {
  ext2_mount_t *mnt = (ext2_mount_t *)node->device;
  if (!mnt)
    return -1;
  if (mnt->read_only)
    return -30;

  /* Serialize shared inode-table and directory-block read/modify/writes. */
  if (ext3_journal_start(mnt) != 0)
    return -1;

  vfs_node_t *existing = ext2_finddir_impl(node, name);
  if (existing) {
    kfree(existing);
    ext3_journal_stop(mnt);
    return -1;
  }

  uint32_t new_ino = ext2_alloc_inode(mnt);
  if (!new_ino) {
    ext3_journal_stop(mnt);
    return -1;
  }

  bool extents = (mnt->sb.s_feature_incompat &
                  EXT4_FEATURE_INCOMPAT_EXTENTS) != 0;
  uint64_t data_block = extents ? ext2_alloc_block_extent(mnt)
                                : ext2_alloc_block(mnt);
  if (!data_block) {
    ext3_journal_stop(mnt);
    return -1;
  }

  ext2_inode_t new_inode;
  memset(&new_inode, 0, sizeof(ext2_inode_t));
  new_inode.i_mode        = EXT2_S_IFDIR | (permission & 0x0FFF);
  /* Publish the creator's ownership with the inode. IN_CREATE listeners and
   * other path walkers can run before the syscall's follow-up chown; exposing
   * uid 0 here lets them cache a root-owned copy of a user's new directory. */
  struct thread *creator = sched_get_current();
  new_inode.i_uid = creator ? creator->fsuid : 0;
  new_inode.i_gid = (node->mask & 02000) ? node->gid
                                      : (creator ? creator->fsgid : 0);
  new_inode.i_size        = mnt->block_size;
  new_inode.i_links_count = 2;
  new_inode.i_blocks      = mnt->block_size / 512;

  uint32_t now      = ext2_current_time();
  new_inode.i_atime = now;
  new_inode.i_ctime = now;
  new_inode.i_mtime = now;

  if (extents) {
    ext4_extent_init_inode(&new_inode);
    if (ext4_extent_insert(mnt, &new_inode, new_ino, 0, data_block, 1) != 0) {
      ext3_journal_stop(mnt);
      return -1;
    }
  } else {
    if (data_block > UINT32_MAX) {
      ext2_free_block(mnt, data_block);
      ext3_journal_stop(mnt);
      return -1;
    }
    new_inode.i_block[0] = (uint32_t)data_block;
  }

  uint8_t *block_buf = kcalloc(1, mnt->block_size);
  if (!block_buf) {
    ext3_journal_stop(mnt);
    return -1;
  }

  ext2_dirent_t *dot = (ext2_dirent_t *)block_buf;
  dot->inode     = new_ino;
  dot->rec_len   = 12;
  dot->name_len  = 1;
  dot->file_type = EXT2_FT_DIR;
  dot->name[0]   = '.';

  ext2_dirent_t *dotdot = (ext2_dirent_t *)(block_buf + 12);
  dotdot->inode     = node->inode;
  dotdot->rec_len   = (uint16_t)(mnt->block_size - 12);
  dotdot->name_len  = 2;
  dotdot->file_type = EXT2_FT_DIR;
  dotdot->name[0]   = '.';
  dotdot->name[1]   = '.';

  ext3_journal_block(mnt, data_block, block_buf);
  kfree(block_buf);

  if (ext2_write_inode(mnt, new_ino, &new_inode)) {
    ext3_journal_stop(mnt);
    return -1;
  }

  if (ext2_add_dir_entry(mnt, node->inode, new_ino, name, EXT2_FT_DIR)) {
    ext3_journal_stop(mnt);
    return -1;
  }

  ext2_inode_t parent_inode;
  if (ext2_read_inode(mnt, node->inode, &parent_inode) == 0) {
    parent_inode.i_links_count++;
    ext2_write_inode(mnt, node->inode, &parent_inode);
  }

  uint32_t group = (new_ino - 1) / mnt->inodes_per_group;
  ext2_bgd_set_used_dirs(&mnt->bgdt[group],
      ext2_bgd_used_dirs(&mnt->bgdt[group]) + 1);
  ext2_mark_group_dirty(mnt, group);

  ext3_journal_stop(mnt);
  return 0;
}
