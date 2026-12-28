#include "ext2_dir_internal.h"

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

static struct vfs_dir_state *ext2_dir_state_get(vfs_node_t *node) {
  struct vfs_dir_state *ds =
      __atomic_load_n(&node->dir_state, __ATOMIC_ACQUIRE);
  if (ds)
    return ds;
  ds = kcalloc(1, sizeof(*ds));
  if (!ds)
    return NULL;
  spinlock_init(&ds->readdir_cursor_lock);
  struct vfs_dir_state *expected = NULL;
  if (!__atomic_compare_exchange_n(&node->dir_state, &expected, ds, false,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    kfree(ds);
    return expected;
  }
  return ds;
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
  struct vfs_dir_state *ds = ext2_dir_state_get(node);
  uint32_t generation = ds ? __atomic_load_n(&ds->readdir_generation, __ATOMIC_ACQUIRE) : 0;
  if (ds) {
    spinlock_acquire(&ds->readdir_cursor_lock);
    if (cookie && cookie == ds->readdir_cursor_cookie &&
        generation == ds->readdir_cursor_generation &&
        ds->readdir_cursor_offset <= dir_size) {
      byte_pos = ds->readdir_cursor_offset;
    }
    spinlock_release(&ds->readdir_cursor_lock);
  }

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

      if (ds) {
        spinlock_acquire(&ds->readdir_cursor_lock);
        ds->readdir_cursor_cookie = d->d_off;
        ds->readdir_cursor_offset = next_pos;
        ds->readdir_cursor_generation = generation;
        spinlock_release(&ds->readdir_cursor_lock);
      }
      return d;
    }
    byte_pos = next_pos;
  }

  kfree(block_buf);
  if (ds) {
    spinlock_acquire(&ds->readdir_cursor_lock);
    ds->readdir_cursor_cookie = 0;
    ds->readdir_cursor_offset = 0;
    ds->readdir_cursor_generation = generation;
    spinlock_release(&ds->readdir_cursor_lock);
  }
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
  struct vfs_dir_state *ds = ext2_dir_state_get(node);
  uint32_t generation = ds ? __atomic_load_n(&ds->readdir_generation, __ATOMIC_ACQUIRE) : 0;
  if (ds) {
    spinlock_acquire(&ds->readdir_cursor_lock);
    if (cookie && cookie == ds->readdir_cursor_cookie &&
        generation == ds->readdir_cursor_generation &&
        ds->readdir_cursor_offset <= dir_size) {
      byte_pos = ds->readdir_cursor_offset;
    }
    spinlock_release(&ds->readdir_cursor_lock);
  }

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
  if (ds) {
    spinlock_acquire(&ds->readdir_cursor_lock);
    if (took_any) {
      ds->readdir_cursor_cookie = last_taken;
      ds->readdir_cursor_offset = last_taken;
    } else {
      ds->readdir_cursor_cookie = 0;
      ds->readdir_cursor_offset = 0;
    }
    ds->readdir_cursor_generation = generation;
    spinlock_release(&ds->readdir_cursor_lock);
  }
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
  uint32_t name_hash = ext2_dindex_hash(name, name_len);
  struct vfs_dir_state *ds = ext2_dir_state_get(node);
  uint32_t block = ds ? __atomic_load_n(&ds->finddir_hint_block, __ATOMIC_RELAXED) : 0;
  ext2_dindex_result_t indexed =
      ext2_dindex_lookup(mnt, node->inode, name_hash, &block);
  if (indexed == EXT2_DINDEX_ABSENT)
    return NULL;

  /* Fast HTree directory index lookup for ext4 directories */
  if (indexed == EXT2_DINDEX_NONE && (dir_inode.i_flags & EXT2_INDEX_FL)) {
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

  /* Names are mostly looked up in the order readdir returned them, so start at
   * the block that held the last one and wrap around. Starting at block 0 every
   * time made listing a large directory with stat() quadratic. */
  uint32_t dir_size = dir_inode.i_size;
  uint32_t dir_blocks = dir_size / mnt->block_size;
  if (block >= dir_blocks)
    block = 0;
  uint32_t found_ino = 0;
  uint32_t searched = 0;

  for (; searched < dir_blocks && !found_ino; searched++) {
    uint64_t disk_block = ext2_get_block_num(mnt, &dir_inode, block);
    if (disk_block == 0 ||
        ext2_dir_read_block(mnt, &dir_inode, block, disk_block, block_buf) != 0)
      break;

    uint32_t offset = 0;
    while (offset < mnt->block_size) {
      if (!ext2_dirent_valid(mnt, block_buf, offset))
        goto out; /* corrupt directory */
      const ext2_dirent_t *entry = (const ext2_dirent_t *)(block_buf + offset);
      if (entry->inode != 0 && entry->name_len == name_len &&
          memcmp(entry->name, name, name_len) == 0) {
        found_ino = entry->inode;
        if (ds)
          __atomic_store_n(&ds->finddir_hint_block, block, __ATOMIC_RELAXED);
        if (indexed == EXT2_DINDEX_MAYBE && searched)
          ext2_dindex_found(mnt, node->inode, name_hash, block);
        break;
      }
      offset += entry->rec_len;
    }
    if (++block == dir_blocks)
      block = 0;
  }

out:
  kfree(block_buf);
  /* A full search for an absent name is worth doing only once. One block is
   * as cheap to search as to look up. */
  if (!found_ino && indexed == EXT2_DINDEX_NONE && dir_blocks > 1 &&
      searched == dir_blocks)
    ext2_dindex_build(mnt, node->inode);
  ext2_inode_t target_inode;
  if (!found_ino || ext2_read_inode(mnt, found_ino, &target_inode))
    return NULL;

  vfs_node_t *result = ext2_make_vfs_node(mnt, found_ino, &target_inode);
  if (result) {
    uint32_t copy_len = name_len > 127 ? 127 : name_len;
    memcpy(result->name, name, copy_len);
    result->name[copy_len] = '\0';
  }
  return result;
}
