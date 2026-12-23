#include "ext2_internal.h"
#include "fs/ext4/ext4_dir_index.h"
#include <ascension/fs/ext4/ext4_extent.h>
#include <ascension/sched/sched.h>

/* Linear directory walks visit blocks in logical order. Read forward along
 * the directory's contiguous extent so a cold scan of a multi-block
 * directory costs one device request per window instead of one per block
 * (Linux ext4 reads linear directories in batches for the same reason).
 * Only read-only walks use this; entry add/remove keep single-block reads. */
static int ext2_dir_read_block(ext2_mount_t *mnt, ext2_inode_t *dir,
                               uint32_t logical, uint64_t disk_block,
                               void *buf) {
  uint32_t dir_blocks = (dir->i_size + mnt->block_size - 1) / mnt->block_size;
  if (logical + 1 >= dir_blocks)
    return ext2_read_block(mnt, disk_block, buf);
  if (ext2_block_is_cached(mnt, disk_block))
    return ext2_read_block(mnt, disk_block, buf);
  if (ext4_inode_has_extents(dir)) {
    uint32_t run = 1;
    if (ext4_get_extent_run(mnt, dir, logical, &run) == disk_block && run >= 2) {
      if (run > dir_blocks - logical)
        run = dir_blocks - logical;
      return ext2_read_block_clustered(mnt, disk_block, buf, disk_block,
                                       disk_block + run);
    }
  }
  uint32_t lookahead = dir_blocks - logical;
  if (lookahead > 8)
    lookahead = 8;
  if (lookahead >= 2) {
    uint64_t blks[32];
    uint32_t nblks = 0;
    blks[nblks++] = disk_block;
    for (uint32_t i = 1; i < lookahead;) {
      if (ext4_inode_has_extents(dir)) {
        uint32_t erun = 1;
        uint64_t b = ext4_get_extent_run(mnt, dir, logical + i, &erun);
        if (b && erun > 0) {
          uint32_t take = erun < lookahead - i ? erun : lookahead - i;
          for (uint32_t k = 0; k < take && nblks < 32; k++)
            blks[nblks++] = b + k;
          i += take;
          continue;
        }
      } else {
        uint64_t b = ext2_get_block_num(mnt, dir, logical + i);
        if (b)
          blks[nblks++] = b;
      }
      i++;
    }
    if (nblks >= 2)
      ext2_prefetch_blocks(mnt, blks, nblks);
  }
  return ext2_read_block(mnt, disk_block, buf);
}

static uint8_t ext2_dirent_dtype(uint8_t file_type) {
  switch (file_type) {
  case 1: return DT_REG;  /* EXT2_FT_REG_FILE */
  case 2: return DT_DIR;
  case 3: return DT_CHR;
  case 4: return DT_BLK;
  case 5: return DT_FIFO;
  case 6: return DT_SOCK;
  case 7: return DT_LNK;
  default: return DT_UNKNOWN;
  }
}

struct dirent *ext2_readdir_impl(vfs_node_t *node, uint64_t cookie) {
  if (!node || cookie > UINT32_MAX)
    return NULL;
  ext2_mount_t *mnt = (ext2_mount_t *)node->device;
  if (!mnt)
    return NULL;

  ext2_inode_t inode;
  if (ext2_read_inode(mnt, node->inode, &inode))
    return NULL;

  uint8_t *block_buf = kmalloc(mnt->block_size);
  if (!block_buf)
    return NULL;

  uint32_t dir_size   = inode.i_size;
  uint32_t byte_pos   = 0;
  uint32_t loaded_logical_block = UINT32_MAX;
  uint32_t generation = __atomic_load_n(&node->readdir_generation,
                                        __ATOMIC_ACQUIRE);

  /* d_off is the byte position after the returned ext4 record. Keep the
   * sequential fast path while the directory is unchanged; after a mutation,
   * rescan to the cookie boundary because unlink may have lengthened the
   * preceding record across the old position. */
  spinlock_acquire(&node->readdir_cursor_lock);
  if (cookie && cookie == node->readdir_cursor_cookie &&
      generation == node->readdir_cursor_generation &&
      node->readdir_cursor_offset <= dir_size) {
    byte_pos = node->readdir_cursor_offset;
  }
  spinlock_release(&node->readdir_cursor_lock);

  struct dirent *d = vfs_readdir_buffer();
  memset(d, 0, sizeof(*d));

  while (byte_pos < dir_size) {
    uint32_t logical_block   = byte_pos / mnt->block_size;
    uint32_t offset_in_block = byte_pos % mnt->block_size;

    if (logical_block != loaded_logical_block) {
      uint64_t disk_block = ext2_get_block_num(mnt, &inode, logical_block);
      if (disk_block == 0)
        break;
      if (ext2_dir_read_block(mnt, &inode, logical_block, disk_block,
                              block_buf) != 0)
        break;
      loaded_logical_block = logical_block;
    }

    ext2_dirent_t *entry = (ext2_dirent_t *)(block_buf + offset_in_block);

    if (entry->rec_len < 8 ||
        entry->rec_len > mnt->block_size - offset_in_block ||
        entry->rec_len > dir_size - byte_pos)
      break;
    if (entry->name_len > entry->rec_len - 8)
      break;
    uint32_t next_pos = byte_pos + entry->rec_len;

    if (entry->inode != 0 && byte_pos >= (uint32_t)cookie) {
      uint32_t name_len = entry->name_len;
      if (name_len > 127)
        name_len = 127;
      memcpy(d->name, entry->name, name_len);
      d->name[name_len] = '\0';
      d->ino = entry->inode;
      d->d_type = ext2_dirent_dtype(entry->file_type);
      d->d_off = next_pos;
      kfree(block_buf);

      spinlock_acquire(&node->readdir_cursor_lock);
      node->readdir_cursor_cookie = d->d_off;
      node->readdir_cursor_offset = next_pos;
      node->readdir_cursor_generation = generation;
      spinlock_release(&node->readdir_cursor_lock);
      return d;
    }
    byte_pos = next_pos;
  }

  kfree(block_buf);
  spinlock_acquire(&node->readdir_cursor_lock);
  node->readdir_cursor_cookie = 0;
  node->readdir_cursor_offset = 0;
  node->readdir_cursor_generation = generation;
  spinlock_release(&node->readdir_cursor_lock);
  return NULL;
}

/* Same walk as ext2_readdir_impl, but one inode read and one block copy per
 * directory block instead of per entry: listing /usr/lib (thousands of
 * entries) through the single-entry path re-read the inode, re-mapped the
 * logical block and copied the whole block once for every name. */
int ext2_readdir_batch_impl(vfs_node_t *node, uint64_t cookie,
                            readdir_emit_t emit, void *ctx) {
  if (!node || cookie > UINT32_MAX)
    return 0;
  ext2_mount_t *mnt = (ext2_mount_t *)node->device;
  if (!mnt)
    return -1;

  ext2_inode_t inode;
  if (ext2_read_inode(mnt, node->inode, &inode))
    return -1;

  uint8_t *block_buf = kmalloc(mnt->block_size);
  if (!block_buf)
    return -1;

  uint32_t dir_size = inode.i_size;
  uint32_t byte_pos = 0;
  uint32_t generation = __atomic_load_n(&node->readdir_generation,
                                        __ATOMIC_ACQUIRE);

  spinlock_acquire(&node->readdir_cursor_lock);
  if (cookie && cookie == node->readdir_cursor_cookie &&
      generation == node->readdir_cursor_generation &&
      node->readdir_cursor_offset <= dir_size) {
    byte_pos = node->readdir_cursor_offset;
  }
  spinlock_release(&node->readdir_cursor_lock);

  struct dirent d;
  memset(&d, 0, sizeof(d));
  uint32_t last_taken = 0;
  bool took_any = false, stopped = false;

  while (byte_pos < dir_size && !stopped) {
    uint32_t logical_block   = byte_pos / mnt->block_size;
    uint32_t offset_in_block = byte_pos % mnt->block_size;
    uint64_t disk_block = ext2_get_block_num(mnt, &inode, logical_block);
    if (disk_block == 0 ||
        ext2_dir_read_block(mnt, &inode, logical_block, disk_block,
                            block_buf) != 0) {
      byte_pos = dir_size; /* same as single-entry path: end of listing */
      break;
    }

    bool bad = false;
    while (offset_in_block < mnt->block_size && byte_pos < dir_size) {
      ext2_dirent_t *entry = (ext2_dirent_t *)(block_buf + offset_in_block);
      if (offset_in_block + 8 > mnt->block_size ||
          entry->rec_len < 8 ||
          entry->rec_len > mnt->block_size - offset_in_block ||
          entry->rec_len > dir_size - byte_pos ||
          entry->name_len > entry->rec_len - 8) {
        bad = true;
        break;
      }
      uint32_t next_pos = byte_pos + entry->rec_len;
      if (entry->inode != 0 && byte_pos >= (uint32_t)cookie) {
        uint32_t name_len = entry->name_len;
        if (name_len > 127)
          name_len = 127;
        memcpy(d.name, entry->name, name_len);
        d.name[name_len] = '\0';
        d.ino = entry->inode;
        d.d_type = ext2_dirent_dtype(entry->file_type);
        d.d_off = next_pos;
        if (emit(ctx, &d)) {
          stopped = true;
          break;
        }
        last_taken = next_pos;
        took_any = true;
      }
      byte_pos = next_pos;
      offset_in_block += entry->rec_len;
    }
    if (bad)
      break;
  }

  kfree(block_buf);
  spinlock_acquire(&node->readdir_cursor_lock);
  if (took_any) {
    node->readdir_cursor_cookie = last_taken;
    node->readdir_cursor_offset = last_taken;
  } else {
    node->readdir_cursor_cookie = 0;
    node->readdir_cursor_offset = 0;
  }
  node->readdir_cursor_generation = generation;
  spinlock_release(&node->readdir_cursor_lock);
  return 0;
}

vfs_node_t *ext2_finddir_impl(vfs_node_t *node, char *name) {
  ext2_mount_t *mnt = (ext2_mount_t *)node->device;
  if (!mnt)
    return NULL;

  ext2_inode_t dir_inode;
  if (ext2_read_inode(mnt, node->inode, &dir_inode))
    return NULL;

  uint32_t name_len = strlen(name);

  /* Fast HTree directory index lookup for ext4 directories */
  if (dir_inode.i_flags & EXT2_INDEX_FL) {
    int found_ino = ext4_htree_find_entry(mnt, &dir_inode, name, name_len);
    if (found_ino > 0) {
      ext2_inode_t target_inode;
      if (ext2_read_inode(mnt, (uint32_t)found_ino, &target_inode))
        return NULL;

      vfs_node_t *result =
          ext2_make_vfs_node(mnt, (uint32_t)found_ino, &target_inode);
      if (result) {
        uint32_t copy_len = name_len > 127 ? 127 : name_len;
        memcpy(result->name, name, copy_len);
        result->name[copy_len] = '\0';
      }
      return result;
    }
    /* found_ino <= 0: fallback to linear scan */
  }

  uint8_t *block_buf = kmalloc(mnt->block_size);
  if (!block_buf)
    return NULL;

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
      if (ext2_dir_read_block(mnt, &dir_inode, logical_block, disk_block,
                              block_buf) != 0)
        break;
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
        uint32_t found_ino = entry->inode;
        kfree(block_buf);

        ext2_inode_t target_inode;
        if (ext2_read_inode(mnt, found_ino, &target_inode))
          return NULL;

        vfs_node_t *result =
            ext2_make_vfs_node(mnt, found_ino, &target_inode);
        if (result) {
          uint32_t copy_len = name_len > 127 ? 127 : name_len;
          memcpy(result->name, name, copy_len);
          result->name[copy_len] = '\0';
        }
        return result;
      }
    }

    byte_pos += entry->rec_len;
  }

  kfree(block_buf);
  return NULL;
}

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
    if (ext4_alloc_extent(mnt, &dir_inode, dir_inode_num, logical_block, 1,
                          &allocated) != 0) {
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
  if (ext2_finddir_impl(node, name) != NULL) {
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
  ext3_journal_start(mnt);

  if (ext2_finddir_impl(node, name) != NULL) {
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
