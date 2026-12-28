#include "ext2_block_internal.h"

/* Scattered variant of ext2_write_blocks(): every member is an independent
 * full block, staged through one device batch when the driver supports it.
 * The same cache publication/versioning contract applies, per block.  Members
 * must name distinct blocks: batching does not order completions. */
#define EXT2_BLOCK_BATCH_MAX 32u

static int ext2_write_blocks_batch_impl(ext2_mount_t *mnt,
                                        ext2_block_write_t *entries,
                                        uint32_t count, bool cache_new) {
  if (!mnt || mnt->read_only || !entries || !count ||
      count > EXT2_BLOCK_BATCH_MAX ||
      !mnt->dev || !mnt->dev->write_sectors || !mnt->block_size ||
      mnt->block_size % 512)
    return -1;
  uint32_t sectors_per_block = mnt->block_size / 512;

  struct block_io_req reqs[EXT2_BLOCK_BATCH_MAX];
  for (uint32_t i = 0; i < count; i++) {
    entries[i].result = -1;
    if (!entries[i].buffer ||
      entries[i].block_num >= mnt->blocks_count ||
      entries[i].block_num >
          (UINT64_MAX - (sectors_per_block - 1)) / sectors_per_block)
      return -1;
    reqs[i].lba = entries[i].block_num * sectors_per_block;
    reqs[i].count = sectors_per_block;
    reqs[i].buf = (void *)entries[i].buffer;
    reqs[i].result = -1;
  }

  /* Batch members are independent full-block writes. Sort an index, not
   * the caller's entries, and merge adjacent disk blocks even in a mixed
   * batch (including the superblock at block zero). No journal phase is
   * reordered: this only groups writes already submitted as one batch. */
  uint8_t order[EXT2_BLOCK_BATCH_MAX];
  for (uint32_t i = 0; i < count; i++) {
    order[i] = (uint8_t)i;
    uint32_t j = i;
    while (j && entries[order[j - 1]].block_num >
                    entries[order[j]].block_num) {
      uint8_t temp = order[j];
      order[j] = order[j - 1];
      order[j - 1] = temp;
      j--;
    }
  }
  bool mergeable = false;
  for (uint32_t i = 1; i < count; i++)
    if (entries[order[i]].block_num == entries[order[i - 1]].block_num + 1)
      mergeable = true;
  uint8_t *gathered = mergeable && mnt->block_size <= (128u * 1024u) / count
                          ? kmalloc_try((size_t)count * mnt->block_size) : NULL;
  uint8_t first_member[EXT2_BLOCK_BATCH_MAX], members[EXT2_BLOCK_BATCH_MAX];
  uint32_t request_count = count;
  if (gathered) {
    request_count = 0;
    for (uint32_t i = 0; i < count;) {
      uint32_t end = i + 1;
      while (end < count && entries[order[end]].block_num ==
                               entries[order[end - 1]].block_num + 1)
        end++;
      first_member[request_count] = (uint8_t)i;
      members[request_count] = (uint8_t)(end - i);
      struct block_io_req *req = &reqs[request_count++];
      req->lba = entries[order[i]].block_num * sectors_per_block;
      req->count = (end - i) * sectors_per_block;
      req->buf = (void *)entries[order[i]].buffer;
      req->result = -1;
      if (end - i > 1) {
        for (uint32_t j = i; j < end; j++)
          memcpy(gathered + (size_t)j * mnt->block_size,
                 entries[order[j]].buffer, mnt->block_size);
        req->buf = gathered + (size_t)i * mnt->block_size;
      }
      i = end;
    }
  }
  ext2_bc_entry_t *spares[EXT2_BLOCK_BATCH_MAX];
  ext2_bc_entry_t *to_free = NULL;
  for (uint32_t i = 0; i < count; i++)
    spares[i] = cache_new ? ext2_bc_spare_for(mnt, entries[i].block_num) : NULL;

  ext2_inflight_write_t iw = {
      .owner_tid = ext2_current_tid(),
      .count = count,
  };
  for (uint32_t i = 0; i < count; i++)
    iw.blocks[i] = entries[i].block_num;

  sched_hold_enter(); /* iw is on this stack and other threads see it */
  spinlock_acquire(&mnt->cache_lock);
  for (uint32_t i = 0; i < count; i++) {
    EXT2_SEQ(mnt, entries[i].block_num)->write_seq++;
    EXT2_SEQ(mnt, entries[i].block_num)->writes_inflight++;
    ext2_bc_store_locked(mnt, entries[i].block_num, entries[i].buffer,
                         &spares[i], &to_free);
  }
  ext2_inflight_link_locked(mnt, &iw);
  spinlock_release(&mnt->cache_lock);
  for (uint32_t i = 0; i < count; i++)
    if (spares[i])
      spares[i]->hnext = to_free, to_free = spares[i];
  ext2_bc_free_chain(to_free);
  to_free = NULL;

  block_write_batch(mnt->dev, reqs, request_count);
  if (gathered) {
    for (uint32_t i = 0; i < request_count; i++)
      for (uint32_t j = first_member[i]; j < first_member[i] + members[i]; j++)
        entries[order[j]].result = reqs[i].result ? -1 : 0;
  } else {
    for (uint32_t i = 0; i < count; i++)
      entries[i].result = reqs[i].result ? -1 : 0;
  }
  kfree(gathered);

  spinlock_acquire(&mnt->cache_lock);
  ext2_inflight_unlink_locked(mnt, &iw);
  for (uint32_t i = 0; i < count; i++) {
    EXT2_SEQ(mnt, entries[i].block_num)->write_seq++;
    EXT2_SEQ(mnt, entries[i].block_num)->writes_inflight--;
    if (entries[i].result != 0)
      ext2_bc_invalidate_locked(mnt, entries[i].block_num, &to_free);
  }
  spinlock_release(&mnt->cache_lock);
  sched_hold_exit();
  ext2_bc_free_chain(to_free);

  for (uint32_t i = 0; i < count; i++)
    if (entries[i].result != 0)
      return -1;
  return 0;
}

int ext2_write_blocks_batch(ext2_mount_t *mnt, ext2_block_write_t *entries,
                            uint32_t count) {
  return ext2_write_blocks_batch_impl(mnt, entries, count, true);
}

/* Journal payloads: written once per transaction slot and read back only by
 * replay, so they must not displace metadata in the cache. */
int ext2_write_blocks_batch_nocache(ext2_mount_t *mnt,
                                    ext2_block_write_t *entries,
                                    uint32_t count) {
  return ext2_write_blocks_batch_impl(mnt, entries, count, false);
}

int ext2_write_superblock(ext2_mount_t *mnt) {
  if (!mnt || mnt->read_only)
    return -30;
  if (!mnt->dev || !mnt->dev->read_sectors || mnt->block_size < 1024 ||
      mnt->block_size % 512)
    return -1;
  uint8_t *buf = kmalloc(mnt->block_size);
  if (!buf)
    return -1;
  uint64_t superblock_block = 1024 / mnt->block_size;
  uint32_t superblock_offset = 1024 % mnt->block_size;
  uint32_t sectors_per_block = mnt->block_size / 512;
  int err;
  if (superblock_block == 0) {
    if (ext3_journal_read_staged(mnt, superblock_block, buf)) {
      err = 0;
    } else {
      err = mnt->dev->read_sectors(mnt->dev, 0, sectors_per_block, buf);
    }
  } else {
    err = ext2_read_block(mnt, superblock_block, buf);
  }
  if (err) {
    kfree(buf);
    return -1;
  }
  ext2_sb_set_blocks_count(&mnt->sb, mnt->blocks_count);
  ext2_sb_set_free_blocks_count(&mnt->sb, mnt->free_blocks_count);
  ext2_sb_set_reserved_blocks_count(&mnt->sb, mnt->reserved_blocks_count);
  memcpy(buf + superblock_offset, &mnt->sb, sizeof(ext2_superblock_t));
  err = ext3_journal_block(mnt, superblock_block, buf);
  kfree(buf);
  return err;
}

static int ext2_sync_bgdt_raw(ext2_mount_t *mnt) {
  if (!mnt || !mnt->bgdt || !mnt->bgdt_raw || !mnt->bgdt_desc_size)
    return -1;
  size_t copy_size = mnt->bgdt_desc_size;
  if (copy_size > sizeof(ext2_bgd_t))
    copy_size = sizeof(ext2_bgd_t);
  for (uint32_t i = 0; i < mnt->groups_count; i++)
    memcpy(mnt->bgdt_raw + (size_t)i * mnt->bgdt_desc_size,
           &mnt->bgdt[i], copy_size);
  return 0;
}

int ext2_write_bgdt(ext2_mount_t *mnt) {
  if (!mnt || mnt->read_only)
    return -30;
  if (ext2_sync_bgdt_raw(mnt) != 0)
    return -1;
  uint64_t bgdt_block = (uint64_t)mnt->sb.s_first_data_block + 1;
  uint64_t bgdt_size = (uint64_t)mnt->groups_count * mnt->bgdt_desc_size;
  uint64_t alloc_size = (bgdt_size + mnt->block_size - 1) /
                        mnt->block_size * mnt->block_size;
  if (alloc_size > SIZE_MAX || alloc_size / mnt->block_size > UINT32_MAX)
    return -1;
  uint32_t blocks_needed = (uint32_t)(alloc_size / mnt->block_size);

  uint8_t *tmp = kmalloc((size_t)alloc_size);
  if (!tmp)
    return -1;

  memcpy(tmp, mnt->bgdt_raw, (size_t)alloc_size);

  for (uint32_t i = 0; i < blocks_needed; i++) {
    int err = ext3_journal_block(mnt, bgdt_block + i,
                                 tmp + i * mnt->block_size);
    if (err) {
      kfree(tmp);
      return -1;
    }
  }

  kfree(tmp);
  return 0;
}

/*
 * Lazy bgdt/superblock writeback.
 *
 * A single block allocation used to rewrite the complete group-descriptor
 * table *and* the superblock, each inside its own journal transaction, so
 * creating a 1 MiB file rewrote the same counters hundreds of times.  The
 * allocators now only adjust the in-memory copies and set a dirty flag;
 * ext3_journal_stop() calls ext2_flush_metadata() once per transaction, which
 * keeps the crash-recovery guarantees (the bgdt/superblock blocks are added
 * to the same descriptor as the bitmap change) while collapsing the writes.
 *
 * Snapshot dirty descriptor-block indexes under cache_lock. Marks made during
 * a flush remain pending; only affected blocks are written unless the bounded
 * list overflows or a previous flush failed, which triggers a full-table retry.
 */
void ext2_mark_metadata_dirty(ext2_mount_t *mnt) {
  if (!mnt)
    return;
  spinlock_acquire(&mnt->cache_lock);
  mnt->bgdt_all_dirty = true;
  mnt->metadata_dirty = true;
  spinlock_release(&mnt->cache_lock);
}

void ext2_mark_group_dirty(ext2_mount_t *mnt, uint32_t group) {
  if (!mnt || group >= mnt->groups_count)
    return;
  uint32_t block = (uint32_t)((uint64_t)group * mnt->bgdt_desc_size /
                              mnt->block_size);
  spinlock_acquire(&mnt->cache_lock);
  mnt->metadata_dirty = true;
  if (!mnt->bgdt_all_dirty) {
    uint32_t i;
    for (i = 0; i < mnt->dirty_bgd_count; i++)
      if (mnt->dirty_bgd_blocks[i] == block)
        break;
    if (i == mnt->dirty_bgd_count) {
      if (i < EXT2_DIRTY_BGD_MAX)
        mnt->dirty_bgd_blocks[mnt->dirty_bgd_count++] = block;
      else
        mnt->bgdt_all_dirty = true;
    }
  }
  spinlock_release(&mnt->cache_lock);
}

int ext2_flush_metadata(ext2_mount_t *mnt) {
  if (!mnt)
    return -1;
  if (mnt->read_only)
    return 0;
  uint32_t dirty[EXT2_DIRTY_BGD_MAX];
  spinlock_acquire(&mnt->cache_lock);
  if (!mnt->metadata_dirty) {
    spinlock_release(&mnt->cache_lock);
    return 0;
  }
  bool all = mnt->bgdt_all_dirty;
  uint32_t count = mnt->dirty_bgd_count;
  memcpy(dirty, mnt->dirty_bgd_blocks, count * sizeof(uint32_t));
  mnt->metadata_dirty = false;
  mnt->bgdt_all_dirty = false;
  mnt->dirty_bgd_count = 0;
  spinlock_release(&mnt->cache_lock);

  int result = 0;
  if (all) {
    result = ext2_write_bgdt(mnt);
  } else if (count) {
    uint8_t *buf = kmalloc(mnt->block_size);
    if (!buf) {
      result = -1;
    } else {
      if (ext2_sync_bgdt_raw(mnt) != 0) {
        result = -1;
      }
      uint64_t size = (uint64_t)mnt->groups_count * mnt->bgdt_desc_size;
      uint64_t first = (uint64_t)mnt->sb.s_first_data_block + 1;
      for (uint32_t i = 0; i < count && result == 0; i++) {
        uint64_t offset = (uint64_t)dirty[i] * mnt->block_size;
        uint64_t bytes = size - offset;
        if (bytes > mnt->block_size)
          bytes = mnt->block_size;
        memset(buf, 0, mnt->block_size);
        memcpy(buf, mnt->bgdt_raw + offset, (size_t)bytes);
        result = ext3_journal_block(mnt, first + dirty[i], buf);
      }
      kfree(buf);
    }
  }
  if (result == 0)
    result = ext2_write_superblock(mnt);
  if (result != 0)
    ext2_mark_metadata_dirty(mnt); /* Retain dirty state for retry after error. */
  return result;
}

#define EXT2_INODE_STACK_BUF_MAX 4096

int ext2_read_inode(ext2_mount_t *mnt, uint32_t inode_num,
                    ext2_inode_t *out) {
  if (inode_num == 0)
    return -1;
  /* Mount-time validation should guarantee this; re-check so a bogus
   * superblock can never make the offset memcpy below overrun the
   * block buffer (or divide by zero). */
  if (!mnt || !mnt->block_size || !mnt->inodes_per_group ||
      mnt->inode_size < sizeof(ext2_inode_t) ||
      (mnt->inode_size & (mnt->inode_size - 1)) ||
      mnt->inode_size > mnt->block_size)
    return -1;

  uint32_t slot = inode_num & (EXT2_ICACHE_SLOTS - 1);
  spinlock_acquire(&mnt->icache_lock);
  if (mnt->icache[slot].valid && mnt->icache[slot].inode_num == inode_num) {
    memcpy(out, &mnt->icache[slot].inode, sizeof(ext2_inode_t));
    spinlock_release(&mnt->icache_lock);
    return 0;
  }
  spinlock_release(&mnt->icache_lock);

  uint32_t group  = (inode_num - 1) / mnt->inodes_per_group;
  uint32_t index  = (inode_num - 1) % mnt->inodes_per_group;

  if (group >= mnt->groups_count)
    return -1;

  uint64_t inode_table_block    = ext2_bgd_inode_table(&mnt->bgdt[group]);
  uint64_t byte_offset_in_table = (uint64_t)index * mnt->inode_size;
  uint64_t block_offset         = byte_offset_in_table / mnt->block_size;
  uint32_t offset_within_block  = (uint32_t)(byte_offset_in_table % mnt->block_size);

  uint8_t stack_buf[EXT2_INODE_STACK_BUF_MAX];
  bool heap_used = (mnt->block_size > EXT2_INODE_STACK_BUF_MAX);
  uint8_t *block_buf = heap_used ? kmalloc(mnt->block_size) : stack_buf;
  if (!block_buf)
    return -1;

  uint64_t table_blocks =
      ((uint64_t)mnt->inodes_per_group * mnt->inode_size + mnt->block_size - 1) /
      mnt->block_size;
  int err = ext2_read_block_clustered(mnt, inode_table_block + block_offset,
                                      block_buf, inode_table_block,
                                      inode_table_block + table_blocks);
  if (err) {
    if (heap_used) kfree(block_buf);
    return -1;
  }

  memcpy(out, block_buf + offset_within_block, sizeof(ext2_inode_t));
  if (heap_used) kfree(block_buf);

  spinlock_acquire(&mnt->icache_lock);
  mnt->icache[slot].inode_num = inode_num;
  mnt->icache[slot].valid = true;
  memcpy(&mnt->icache[slot].inode, out, sizeof(ext2_inode_t));
  spinlock_release(&mnt->icache_lock);
  return 0;
}

static int ext2_write_inode_in_transaction(ext2_mount_t *mnt, uint32_t inode_num,
                                          const ext2_inode_t *inode) {
  if (inode_num == 0)
    return -1;
  if (!mnt || !mnt->block_size || !mnt->inodes_per_group ||
      mnt->inode_size < sizeof(ext2_inode_t) ||
      (mnt->inode_size & (mnt->inode_size - 1)) ||
      mnt->inode_size > mnt->block_size)
    return -1;

  uint32_t group  = (inode_num - 1) / mnt->inodes_per_group;
  uint32_t index  = (inode_num - 1) % mnt->inodes_per_group;

  if (group >= mnt->groups_count)
    return -1;

  uint64_t inode_table_block    = ext2_bgd_inode_table(&mnt->bgdt[group]);
  uint64_t byte_offset_in_table = (uint64_t)index * mnt->inode_size;
  uint64_t block_offset         = byte_offset_in_table / mnt->block_size;
  uint32_t offset_within_block  = (uint32_t)(byte_offset_in_table % mnt->block_size);

  uint8_t stack_buf[EXT2_INODE_STACK_BUF_MAX];
  bool heap_used = (mnt->block_size > EXT2_INODE_STACK_BUF_MAX);
  uint8_t *block_buf = heap_used ? kmalloc(mnt->block_size) : stack_buf;
  if (!block_buf)
    return -1;

  int err = ext2_read_block(mnt, inode_table_block + block_offset, block_buf);
  if (err) {
    if (heap_used) kfree(block_buf);
    return -1;
  }

  memcpy(block_buf + offset_within_block, inode, sizeof(ext2_inode_t));
  err = ext3_journal_block(mnt, inode_table_block + block_offset, block_buf);
  if (heap_used) kfree(block_buf);
  if (err == 0) {
    uint32_t slot = inode_num & (EXT2_ICACHE_SLOTS - 1);
    spinlock_acquire(&mnt->icache_lock);
    mnt->icache[slot].inode_num = inode_num;
    mnt->icache[slot].valid = true;
    memcpy(&mnt->icache[slot].inode, inode, sizeof(ext2_inode_t));
    spinlock_release(&mnt->icache_lock);

    uint32_t eslot = inode_num & (EXT4_ECACHE_SLOTS - 1);
    spinlock_acquire(&mnt->ecache_lock);
    if (mnt->ecache[eslot].valid && mnt->ecache[eslot].inode_num == inode_num)
      mnt->ecache[eslot].valid = false;
    spinlock_release(&mnt->ecache_lock);
  }
  return err;
}

int ext2_write_inode(ext2_mount_t *mnt, uint32_t inode_num,
                     const ext2_inode_t *inode) {
  if (!mnt || !inode || inode_num == 0)
    return -1;
  /* An inode-table block contains several independent files. Every caller,
   * including post-create chown/chmod, must own the transaction before reading
   * that block or it can overwrite a neighbor initialized by another CPU. */
  if (ext3_journal_start(mnt) != 0)
    return -1;
  int result = ext2_write_inode_in_transaction(mnt, inode_num, inode);
  int stop_result = ext3_journal_stop(mnt);
  return result != 0 ? result : stop_result;
}

uint64_t ext2_get_block_num(ext2_mount_t *mnt, ext2_inode_t *inode,
                            uint32_t logical_block) {
  if (inode->i_flags & EXT4_EXTENTS_FL)
    return ext4_get_block_num(mnt, inode, logical_block);
  if (logical_block < EXT2_DIRECT_BLOCKS) {
    uint32_t result = inode->i_block[logical_block];
    if (result != 0 && result >= mnt->blocks_count) {
      union { uint32_t u; char s[4]; } alias = { .u = result };
      struct thread *ct = sched_get_current();
      kprintf("[EXT2] bad direct block: logical=%u result=%u ascii='%c%c%c%c'"
            " i_block0=%u i_block1=%u nblocks=%llu comm='%s' tid=%u\n",
            logical_block, result,
            alias.s[0] >= 32 && alias.s[0] < 127 ? alias.s[0] : '.',
            alias.s[1] >= 32 && alias.s[1] < 127 ? alias.s[1] : '.',
            alias.s[2] >= 32 && alias.s[2] < 127 ? alias.s[2] : '.',
            alias.s[3] >= 32 && alias.s[3] < 127 ? alias.s[3] : '.',
            inode->i_block[0], inode->i_block[1],
            (unsigned long long)mnt->blocks_count,
            (ct && ct->comm[0]) ? ct->comm : "?",
            ct ? ct->tid : 0);
      return 0;
    }
    return result;
  }

  /* An unreadable or out-of-range pointer block yields 0, never the contents
   * of the buffer it should have been read into. */
  uint64_t block = 0;
  if (ext2_get_block_num_checked(mnt, inode, logical_block, &block) != 0)
    return 0;
  return block;
}

/* Decode a plain-inode pointer path. At most three pointer blocks are
 * needed; keep arithmetic wide for the triple-indirect capacity. */
static int ext2_pointer_path(ext2_mount_t *mnt, uint32_t logical,
                              uint32_t *root, uint32_t indices[3]) {
  uint64_t ptrs = mnt->block_size / sizeof(uint32_t);
  if (!ptrs)
    return -1;
  if (logical < EXT2_DIRECT_BLOCKS) {
    *root = logical;
    return 0;
  }
  uint64_t offset = logical - EXT2_DIRECT_BLOCKS;
  for (uint32_t depth = 1; depth <= 3; depth++) {
    uint64_t capacity = ptrs;
    for (uint32_t n = 1; n < depth; n++) capacity *= ptrs;
    if (offset < capacity) {
      *root = 11 + depth;
      for (uint32_t n = 0; n < depth; n++) {
        capacity /= ptrs;
        indices[n] = (uint32_t)(offset / capacity);
        offset %= capacity;
      }
      return (int)depth;
    }
    offset -= capacity;
  }
  return -1;
}

/* Unlike the legacy hole-or-error lookup, writes must not allocate a new
 * data block when an existing indirect block could not be read. */
int ext2_get_block_num_checked(ext2_mount_t *mnt, ext2_inode_t *inode,
                                uint32_t logical, uint64_t *out) {
  if (!mnt || !inode || !out || (inode->i_flags & EXT4_EXTENTS_FL))
    return -1;
  *out = 0;
  uint32_t root, indices[3];
  int depth = ext2_pointer_path(mnt, logical, &root, indices);
  if (depth < 0)
    return -1;
  uint32_t block = inode->i_block[root];
  uint32_t *buf = depth ? kmalloc(mnt->block_size) : NULL;
  if (depth && !buf)
    return -1;
  int result = 0;
  for (int level = 0; level < depth && block; level++) {
    if (block >= mnt->blocks_count || ext2_read_block(mnt, block, buf) != 0) {
      result = -1;
      break;
    }
    block = buf[indices[level]];
  }
  if (block >= mnt->blocks_count && block)
    result = -1;
  if (!result)
    *out = block;
  kfree(buf);
  return result;
}

int ext2_set_block_num(ext2_mount_t *mnt, ext2_inode_t *inode,
                       uint32_t logical, uint64_t disk_block) {
  if (!mnt || !inode || (inode->i_flags & EXT4_EXTENTS_FL) ||
      disk_block > UINT32_MAX ||
      (disk_block && disk_block >= mnt->blocks_count))
    return -1;
  uint32_t root, indices[3];
  int depth = ext2_pointer_path(mnt, logical, &root, indices);
  if (depth < 0)
    return -1;
  if (!depth) {
    inode->i_block[root] = disk_block;
    return 0;
  }
  uint32_t *buf = kmalloc(mnt->block_size);
  if (!buf)
    return -1;
  uint32_t block = inode->i_block[root];
  int result = -1;
  if (!block) {
    block = ext2_alloc_block(mnt);
    if (!block)
      goto done;
    memset(buf, 0, mnt->block_size);
    if (ext2_write_block(mnt, block, buf) != 0)
      goto done;
    inode->i_block[root] = block;
    inode->i_blocks += mnt->block_size / 512;
  }
  for (int level = 0; level < depth; level++) {
    if (block >= mnt->blocks_count || ext2_read_block(mnt, block, buf) != 0)
      goto done;
    uint32_t index = indices[level];
    if (level == depth - 1) {
      buf[index] = disk_block;
      result = ext3_journal_block(mnt, block, buf);
      goto done;
    }
    uint32_t child = buf[index];
    if (!child) {
      child = ext2_alloc_block(mnt);
      if (!child)
        goto done;
      /* Publish a pointer only after its new block has been initialized. */
      uint32_t *zero = kmalloc(mnt->block_size);
      if (!zero)
        goto done;
      memset(zero, 0, mnt->block_size);
      int error = ext2_write_block(mnt, child, zero);
      kfree(zero);
      if (error)
        goto done;
      buf[index] = child;
      if (ext3_journal_block(mnt, block, buf) != 0)
        goto done;
      inode->i_blocks += mnt->block_size / 512;
    }
    block = child;
  }
done:
  kfree(buf);
  return result;
}
