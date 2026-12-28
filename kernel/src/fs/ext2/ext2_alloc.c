#include "ext2_block_internal.h"

/* Scan one group's bitmap for a free block, journal it as used and return its
 * block number (0 when the group is full).  The bitmap buffer is provided by
 * the caller and reused across groups.  start_bit is only meaningful for the
 * group containing the allocation goal: it makes the scan wrap within that
 * group so the search still starts near the goal. */
static uint64_t ext2_alloc_in_group(ext2_mount_t *mnt, uint32_t g,
                                    uint32_t start_bit, uint8_t *bitmap,
                                    uint32_t max_blocks, uint32_t *run_count,
                                    bool allow_large_blocks) {
  if (ext2_read_block(mnt, ext2_bgd_block_bitmap(&mnt->bgdt[g]), bitmap) != 0)
    return 0;

  uint32_t blocks_in_group = mnt->sb.s_blocks_per_group;
  if (blocks_in_group > mnt->block_size * 8u)
    return 0;
  uint64_t alloc_limit = mnt->blocks_count;
  if (allow_large_blocks &&
      (mnt->sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_EXTENTS)) {
    if (alloc_limit > (1ULL << 48))
      alloc_limit = 1ULL << 48;
  } else if (alloc_limit > (1ULL << 32)) {
    /* Legacy inode block maps store each physical block in 32 bits. */
    alloc_limit = 1ULL << 32;
  }
  uint64_t group_start = (uint64_t)mnt->sb.s_first_data_block +
                         (uint64_t)g * mnt->sb.s_blocks_per_group;
  if (group_start >= alloc_limit)
    return 0;
  uint64_t remaining = alloc_limit - group_start;
  if (remaining < blocks_in_group)
    blocks_in_group = (uint32_t)remaining;

  /* Two windows: [start_bit, end) then [0, start_bit).  With start_bit == 0
   * the second pass is empty. */
  for (int pass = 0; pass < 2; pass++) {
    uint32_t b0 = (pass == 0) ? start_bit : 0;
    uint32_t b1 = (pass == 0) ? blocks_in_group : start_bit;
    if (b1 > blocks_in_group)
      b1 = blocks_in_group;

    for (uint32_t b = b0; b < b1; b++) {
      uint32_t byte_idx = b / 8;
      uint8_t bit_mask = (uint8_t)(1u << (b % 8));
      if (bitmap[byte_idx] & bit_mask)
        continue;

      /* Reserve a contiguous run in one bitmap image. Never join across
       * the group boundary, wrap window, or an already allocated bit. */
      uint32_t count = 1;
      while (count < max_blocks && b + count < b1 &&
             !(bitmap[(b + count) / 8] & (1u << ((b + count) % 8))))
        count++;
      for (uint32_t n = 0; n < count; n++)
        bitmap[(b + n) / 8] |= (uint8_t)(1u << ((b + n) % 8));
      uint64_t bitmap_block = ext2_bgd_block_bitmap(&mnt->bgdt[g]);
      if (ext3_journal_block(mnt, bitmap_block, bitmap) != 0)
        return 0;

      uint32_t group_free = ext2_bgd_free_blocks(&mnt->bgdt[g]);
      ext2_bgd_set_free_blocks(&mnt->bgdt[g],
          group_free > count ? group_free - count : 0);
      mnt->free_blocks_count = mnt->free_blocks_count > count
                                   ? mnt->free_blocks_count - count : 0;
      ext2_mark_group_dirty(mnt, g);

      uint64_t allocated_block = (uint64_t)mnt->sb.s_first_data_block +
                                 (uint64_t)g * mnt->sb.s_blocks_per_group + b;
      ext2_bc_entry_t *stale = NULL;
      spinlock_acquire(&mnt->cache_lock);
      for (uint32_t n = 0; n < count; n++) {
        EXT2_SEQ(mnt, allocated_block + n)->write_seq++;
        ext2_bc_invalidate_locked(mnt, allocated_block + n, &stale);
      }
      spinlock_release(&mnt->cache_lock);
      ext2_bc_free_chain(stale);
      *run_count = count;
      return allocated_block;
    }
  }

  return 0;
}

static uint64_t ext2_alloc_run_hint_limit(ext2_mount_t *mnt, uint64_t goal,
                                           uint32_t max_blocks,
                                           uint32_t *run_count,
                                           bool allow_large_blocks) {
  if (!mnt || !run_count || !max_blocks || !mnt->groups_count)
    return 0;
  *run_count = 0;
  if (ext3_journal_start(mnt) != 0)
    return 0;
  uint8_t *bitmap = kmalloc(mnt->block_size);
  if (!bitmap) {
    ext3_journal_stop(mnt);
    return 0;
  }

  uint32_t start_group = 0;
  uint32_t start_bit = 0;

  if (goal >= mnt->sb.s_first_data_block && goal < mnt->blocks_count) {
    uint64_t rel = goal - mnt->sb.s_first_data_block;
    uint64_t goal_group = rel / mnt->sb.s_blocks_per_group;
    start_bit = (uint32_t)(rel % mnt->sb.s_blocks_per_group);
    if (goal_group >= mnt->groups_count) {
      start_group = 0;
      start_bit = 0;
    } else {
      start_group = (uint32_t)goal_group;
    }
  }

  uint64_t allocated = 0;

  /* Fast path: trust the in-memory group counters and start at the goal's
   * group. */
  for (uint32_t i = 0; i < mnt->groups_count && !allocated; i++) {
    uint32_t g = (start_group + i) % mnt->groups_count;
    if (ext2_bgd_free_blocks(&mnt->bgdt[g]) == 0)
      continue;
    allocated = ext2_alloc_in_group(mnt, g, i == 0 ? start_bit : 0, bitmap,
                                     max_blocks, run_count,
                                     allow_large_blocks);
  }

  /* Slow path: an interrupted write or journal replay can leave a group's
   * free counter stale at 0 while its bitmap still has free blocks.  Ignore
   * the counters for those groups and make one full pass so a filesystem with
   * free space can still allocate. */
  for (uint32_t g = 0; g < mnt->groups_count && !allocated; g++) {
    if (ext2_bgd_free_blocks(&mnt->bgdt[g]) != 0)
      continue; /* already covered by the fast path */
    allocated = ext2_alloc_in_group(mnt, g, 0, bitmap, max_blocks, run_count,
                                     allow_large_blocks);
  }

  if (ext3_journal_stop(mnt) != 0) {
    allocated = 0;
    *run_count = 0;
  }
  kfree(bitmap);
  return allocated;
}

uint64_t ext2_alloc_run_hint(ext2_mount_t *mnt, uint64_t goal,
                              uint32_t max_blocks, uint32_t *run_count) {
  return ext2_alloc_run_hint_limit(mnt, goal, max_blocks, run_count, true);
}

uint64_t ext2_alloc_run_hint_low(ext2_mount_t *mnt, uint64_t goal,
                                  uint32_t max_blocks, uint32_t *run_count) {
  return ext2_alloc_run_hint_limit(mnt, goal, max_blocks, run_count, false);
}

uint64_t ext2_alloc_block_hint(ext2_mount_t *mnt, uint64_t goal) {
  uint32_t count;
  return ext2_alloc_run_hint_low(mnt, goal, 1, &count);
}

uint64_t ext2_alloc_block(ext2_mount_t *mnt) {
  return ext2_alloc_block_hint(mnt, 0);
}

uint64_t ext2_alloc_block_extent_hint(ext2_mount_t *mnt, uint64_t goal) {
  uint32_t count;
  return ext2_alloc_run_hint(mnt, goal, 1, &count);
}

uint64_t ext2_alloc_block_extent(ext2_mount_t *mnt) {
  return ext2_alloc_block_extent_hint(mnt, 0);
}

uint32_t ext2_alloc_inode(ext2_mount_t *mnt) {
  if (!mnt || mnt->read_only)
    return 0;
  if (ext3_journal_start(mnt) != 0)
    return 0;
  uint8_t *bitmap = kmalloc(mnt->block_size);
  if (!bitmap) {
    ext3_journal_stop(mnt);
    return 0;
  }

  for (uint32_t g = 0; g < mnt->groups_count; g++) {
    if (ext2_bgd_free_inodes(&mnt->bgdt[g]) == 0)
      continue;

    uint64_t inode_bitmap = ext2_bgd_inode_bitmap(&mnt->bgdt[g]);
    ext2_read_block(mnt, inode_bitmap, bitmap);

    for (uint32_t i = 0; i < mnt->inodes_per_group; i++) {
      uint32_t byte_idx = i / 8;
      uint8_t  bit_mask = 1 << (i % 8);
      if (!(bitmap[byte_idx] & bit_mask)) {
        bitmap[byte_idx] |= bit_mask;
        ext3_journal_block(mnt, inode_bitmap, bitmap);

        ext2_bgd_set_free_inodes(&mnt->bgdt[g],
            ext2_bgd_free_inodes(&mnt->bgdt[g]) - 1);
        mnt->sb.s_free_inodes_count--;
        ext2_mark_group_dirty(mnt, g);

        ext3_journal_stop(mnt);
        kfree(bitmap);
        return g * mnt->inodes_per_group + i + 1;
      }
    }
  }

  ext3_journal_stop(mnt);
  kfree(bitmap);
  return 0;
}

int ext2_free_block(ext2_mount_t *mnt, uint64_t block_num) {
  if (!mnt || mnt->read_only)
    return -30;
  if (block_num == 0)
    return -1;

  if (block_num < mnt->sb.s_first_data_block || block_num >= mnt->blocks_count)
    return -1;
  uint64_t adjusted = block_num - mnt->sb.s_first_data_block;
  uint64_t group64  = adjusted / mnt->sb.s_blocks_per_group;
  if (group64 >= mnt->groups_count)
    return -1;
  uint32_t group    = (uint32_t)group64;
  uint32_t index    = (uint32_t)(adjusted % mnt->sb.s_blocks_per_group);

  if (group >= mnt->groups_count)
    return -1;

  uint8_t *bitmap = kmalloc(mnt->block_size);
  if (!bitmap)
    return -1;

  /* The bitmap read-modify-write and counter update must be serialized with
   * the allocator; journal ownership does that (it nests for callers that
   * already hold it). */
  if (ext3_journal_start(mnt) != 0) {
    kfree(bitmap);
    return -1;
  }
  uint64_t bitmap_block = ext2_bgd_block_bitmap(&mnt->bgdt[group]);
  if (ext2_read_block(mnt, bitmap_block, bitmap) != 0) {
    ext3_journal_stop(mnt);
    kfree(bitmap);
    return -5;
  }

  uint32_t byte_idx = index / 8;
  uint8_t  bit_mask = 1 << (index % 8);
  if (!(bitmap[byte_idx] & bit_mask)) {
    /* Double free.  Counting it anyway inflated the group's free counter
     * past the group size; 32-byte descriptors keep only its low 16 bits on
     * disk, so e2fsck then saw groups "with 65473 free" and full bitmaps. */
    static uint32_t double_frees;
    if (__atomic_add_fetch(&double_frees, 1, __ATOMIC_RELAXED) <= 16)
      kprintf("[EXT2] double free of block %llu (group %u) caller=%p\n",
            (unsigned long long)block_num, group,
            __builtin_return_address(0));
    ext3_journal_stop(mnt);
    kfree(bitmap);
    return -1;
  }
  bitmap[byte_idx] &= ~bit_mask;

  ext3_journal_block(mnt, bitmap_block, bitmap);
  kfree(bitmap);
  /* Its staged metadata image (extent/index/directory/indirect block) must
   * not outlive the free: the block may be file data from the next alloc. */
  ext3_journal_forget(mnt, block_num);

  ext2_bc_entry_t *stale = NULL;
  spinlock_acquire(&mnt->cache_lock);
  EXT2_SEQ(mnt, block_num)->write_seq++;
  ext2_bc_invalidate_locked(mnt, block_num, &stale);
  spinlock_release(&mnt->cache_lock);
  ext2_bc_free_chain(stale);

  ext2_bgd_set_free_blocks(&mnt->bgdt[group],
      ext2_bgd_free_blocks(&mnt->bgdt[group]) + 1);
  mnt->free_blocks_count++;
  ext2_mark_group_dirty(mnt, group);
  ext3_journal_stop(mnt);
  return 0;
}

/* Journal owner only. True as well when the bitmap cannot be read. */
bool ext2_inode_allocated(ext2_mount_t *mnt, uint32_t inode_num) {
  uint32_t group = (inode_num - 1) / mnt->inodes_per_group;
  uint32_t index = (inode_num - 1) % mnt->inodes_per_group;
  if (inode_num == 0 || group >= mnt->groups_count)
    return false;
  uint8_t *bitmap = kmalloc(mnt->block_size);
  if (!bitmap)
    return true;
  bool used = ext2_read_block(mnt, ext2_bgd_inode_bitmap(&mnt->bgdt[group]),
                              bitmap) != 0 ||
              (bitmap[index / 8] & (1 << (index % 8)));
  kfree(bitmap);
  return used;
}

int ext2_free_inode(ext2_mount_t *mnt, uint32_t inode_num) {
  if (!mnt || mnt->read_only)
    return -30;
  if (inode_num == 0)
    return -1;

  uint32_t group = (inode_num - 1) / mnt->inodes_per_group;
  uint32_t index = (inode_num - 1) % mnt->inodes_per_group;

  if (group >= mnt->groups_count)
    return -1;

  uint8_t *bitmap = kmalloc(mnt->block_size);
  if (!bitmap)
    return -1;

  if (ext3_journal_start(mnt) != 0) {
    kfree(bitmap);
    return -1;
  }
  uint64_t inode_bitmap = ext2_bgd_inode_bitmap(&mnt->bgdt[group]);
  if (ext2_read_block(mnt, inode_bitmap, bitmap) != 0) {
    ext3_journal_stop(mnt);
    kfree(bitmap);
    return -5;
  }

  uint32_t byte_idx = index / 8;
  uint8_t  bit_mask = 1 << (index % 8);
  if (!(bitmap[byte_idx] & bit_mask)) {
    /* Same counter-inflation hazard as a double block free. */
    static uint32_t double_frees;
    if (__atomic_add_fetch(&double_frees, 1, __ATOMIC_RELAXED) <= 16)
      kprintf("[EXT2] double free of inode %u caller=%p\n", inode_num,
            __builtin_return_address(0));
    ext3_journal_stop(mnt);
    kfree(bitmap);
    return -1;
  }
  bitmap[byte_idx] &= ~bit_mask;
  ext2_dindex_drop(mnt, inode_num);

  ext3_journal_block(mnt, inode_bitmap, bitmap);
  kfree(bitmap);

  ext2_bgd_set_free_inodes(&mnt->bgdt[group],
      ext2_bgd_free_inodes(&mnt->bgdt[group]) + 1);
  mnt->sb.s_free_inodes_count++;
  ext2_mark_group_dirty(mnt, group);
  ext3_journal_stop(mnt);
  return 0;
}

/* Free a tree of `depth` pointer levels. Its pointers come from disk: when the
 * pointer block cannot be read nothing below it is known, so leak it rather
 * than free whatever the buffer held. The pointer block is freed before its
 * children, and a block that was already free is not walked, so a tree that
 * points back into itself ends after visiting each block once. Returns how
 * many blocks were freed. */
static uint32_t ext2_free_pointer_tree(ext2_mount_t *mnt, uint64_t block,
                                   unsigned depth) {
  if (block == 0 || block >= mnt->blocks_count)
    return 0;
  if (depth == 0)
    return ext2_free_block(mnt, block) == 0;
  uint32_t freed = 0;
  uint32_t *ptrs = kmalloc(mnt->block_size);
  if (!ptrs)
    return 0;
  if (ext2_read_block(mnt, block, ptrs) == 0 &&
      ext2_free_block(mnt, block) == 0) {
    freed = 1;
    uint32_t ptrs_per_block = mnt->block_size / 4;
    for (uint32_t i = 0; i < ptrs_per_block; i++)
      freed += ext2_free_pointer_tree(mnt, ptrs[i], depth - 1);
  }
  kfree(ptrs);
  return freed;
}

/* Drop everything at or after the @keep'th data block (at least 1) below the
 * pointer block @block. The shorter pointer block is written before what it
 * pointed to is freed. */
static int ext2_trim_pointer_tree(ext2_mount_t *mnt, uint64_t block,
                                  unsigned depth, uint64_t keep,
                                  uint32_t *freed) {
  if (block == 0)
    return 0;
  if (block >= mnt->blocks_count)
    return -1;
  uint32_t count = mnt->block_size / sizeof(uint32_t);
  uint64_t span = 1; /* data blocks behind one pointer */
  for (unsigned n = 1; n < depth; n++)
    span *= count;
  uint32_t *ptrs = kmalloc(mnt->block_size);
  uint32_t *kept = kmalloc(mnt->block_size);
  int result = -1;
  if (!ptrs || !kept || ext2_read_block(mnt, block, ptrs) != 0)
    goto done;

  uint32_t first = (uint32_t)(keep / span);
  if (keep % span) {
    if (ext2_trim_pointer_tree(mnt, ptrs[first], depth - 1, keep % span,
                               freed) != 0)
      goto done;
    first++;
  }
  bool changed = false;
  memcpy(kept, ptrs, mnt->block_size);
  for (uint32_t i = first; i < count; i++) {
    changed |= kept[i] != 0;
    kept[i] = 0;
  }
  if (changed && ext3_journal_block(mnt, block, kept) != 0)
    goto done;
  for (uint32_t i = first; changed && i < count; i++)
    *freed += ext2_free_pointer_tree(mnt, ptrs[i], depth - 1);
  result = 0;
done:
  kfree(ptrs);
  kfree(kept);
  return result;
}

/* Resize a block-mapped file. Shrinking frees the blocks past the new end and
 * clears the rest of the last one, so growing the file again reads zeros. The
 * caller owns the mount's journal handle; the inode is written here, without
 * the dropped pointers before their blocks can be reused. */
int ext2_block_truncate(ext2_mount_t *mnt, uint32_t ino, ext2_inode_t *inode,
                        uint32_t new_len) {
  if (ext4_inode_has_extents(inode))
    return -1;
  bool shrink = new_len < inode->i_size;
  uint32_t dropped[EXT2_DIRECT_BLOCKS + 3] = {0};
  uint32_t freed = 0;
  if (shrink) {
    uint32_t tail = new_len % mnt->block_size;
    uint64_t keep = new_len / mnt->block_size + (tail != 0);
    if (tail) {
      uint64_t last;
      if (ext2_get_block_num_checked(mnt, inode, (uint32_t)keep - 1, &last))
        return -1;
      if (last) {
        uint8_t *buf = kmalloc(mnt->block_size);
        if (!buf)
          return -1;
        int rc = ext2_read_block_data(mnt, last, buf);
        if (rc == 0) {
          memset(buf + tail, 0, mnt->block_size - tail);
          rc = ext2_write_block_nocache(mnt, last, buf, NULL, NULL);
        }
        kfree(buf);
        if (rc != 0)
          return -1;
      }
    }
    for (uint32_t i = 0; i < EXT2_DIRECT_BLOCKS; i++) {
      if (i < keep)
        continue;
      dropped[i] = inode->i_block[i];
      inode->i_block[i] = 0;
    }
    uint64_t base = EXT2_DIRECT_BLOCKS, capacity = 1;
    for (unsigned depth = 1; depth <= 3; depth++) {
      uint32_t root = EXT2_DIRECT_BLOCKS - 1 + depth;
      capacity *= mnt->block_size / sizeof(uint32_t);
      if (keep <= base) {
        dropped[root] = inode->i_block[root];
        inode->i_block[root] = 0;
      } else if (keep - base < capacity &&
                 ext2_trim_pointer_tree(mnt, inode->i_block[root], depth,
                                        keep - base, &freed) != 0) {
        return -1;
      }
      base += capacity;
    }
  }
  inode->i_size = new_len;
  inode->i_mtime = inode->i_ctime = ext2_current_time();
  if (ext2_write_inode(mnt, ino, inode) != 0)
    return -1;
  for (uint32_t i = 0; i < EXT2_DIRECT_BLOCKS + 3; i++)
    freed += ext2_free_pointer_tree(
        mnt, dropped[i],
        i < EXT2_DIRECT_BLOCKS ? 0 : i - EXT2_DIRECT_BLOCKS + 1);
  if (!freed)
    return 0;
  /* Files written before indirect blocks were counted hold too small a sum. */
  uint32_t sectors = freed * (mnt->block_size / 512);
  inode->i_blocks -= sectors < inode->i_blocks ? sectors : inode->i_blocks;
  return ext2_write_inode(mnt, ino, inode);
}

void ext2_free_indirect(ext2_mount_t *mnt, uint64_t indirect_block) {
  ext2_free_pointer_tree(mnt, indirect_block, 1);
}

void ext2_free_dindirect(ext2_mount_t *mnt, uint64_t dindirect_block) {
  ext2_free_pointer_tree(mnt, dindirect_block, 2);
}

void ext2_free_tindirect(ext2_mount_t *mnt, uint64_t tindirect_block) {
  ext2_free_pointer_tree(mnt, tindirect_block, 3);
}

void ext2_free_all_blocks(ext2_mount_t *mnt, ext2_inode_t *inode) {
  if (ext4_inode_has_extents(inode)) {
    ext4_extent_free_all(mnt, inode);
    return;
  }
  if ((inode->i_mode & 0xF000) == EXT2_S_IFLNK && inode->i_blocks == 0) {
    memset(inode->i_block, 0, sizeof(inode->i_block));
    inode->i_size = 0;
    return;
  }
  for (int i = 0; i < EXT2_DIRECT_BLOCKS; i++) {
    if (inode->i_block[i]) {
      ext2_free_block(mnt, inode->i_block[i]);
      inode->i_block[i] = 0;
    }
  }
  if (inode->i_block[12]) {
    ext2_free_indirect(mnt, inode->i_block[12]);
    inode->i_block[12] = 0;
  }
  if (inode->i_block[13]) {
    ext2_free_dindirect(mnt, inode->i_block[13]);
    inode->i_block[13] = 0;
  }
  if (inode->i_block[14]) {
    ext2_free_tindirect(mnt, inode->i_block[14]);
    inode->i_block[14] = 0;
  }
  inode->i_blocks = 0;
  inode->i_size   = 0;
}

size_t ext2_buffer_cache_total_kb(void) {
  size_t total_kb = 0;
  spinlock_acquire(&ext2_mounts_lock);
  for (ext2_mount_t *m = ext2_active_mounts; m; m = m->next) {
    spinlock_acquire(&m->cache_lock);
    uint32_t count = m->bc_count;
    spinlock_release(&m->cache_lock);
    total_kb += (size_t)count * (m->block_size / 1024);
  }
  spinlock_release(&ext2_mounts_lock);
  return total_kb;
}

/* Cumulative metadata-cache statistics over every mounted ext2/3/4. */
void ext2_buffer_cache_stats(uint64_t *hits, uint64_t *misses,
                             uint64_t *evictions, uint64_t *entries) {
  *hits = *misses = *evictions = *entries = 0;
  spinlock_acquire(&ext2_mounts_lock);
  for (ext2_mount_t *m = ext2_active_mounts; m; m = m->next) {
    spinlock_acquire(&m->cache_lock);
    *hits += m->bc_hits;
    *misses += m->bc_misses;
    *evictions += m->bc_evictions;
    *entries += m->bc_count;
    spinlock_release(&m->cache_lock);
  }
  spinlock_release(&ext2_mounts_lock);
}

/* Release up to max_buffers least recently used images.  Write ordering is
 * tracked in bc_seq, so any entry may go, including one with a write in
 * flight: a later miss then simply waits for that write. */
size_t ext2_buffer_cache_shrink(size_t max_buffers) {
  if (max_buffers == 0)
    max_buffers = 64;

  size_t total_freed = 0;
  spinlock_acquire(&ext2_mounts_lock);
  for (ext2_mount_t *m = ext2_active_mounts; m && total_freed < max_buffers; m = m->next) {
    /* Lock-held batches of 32 keep IRQ-masked sections short. */
    for (;;) {
      ext2_bc_entry_t *to_free = NULL;
      uint32_t batch = 0;
      spinlock_acquire(&m->cache_lock);
      while (m->bc_lru_tail && batch < 32 && total_freed + batch < max_buffers) {
        ext2_bc_remove_locked(m, m->bc_lru_tail, &to_free);
        batch++;
      }
      spinlock_release(&m->cache_lock);
      ext2_bc_free_chain(to_free);
      total_freed += batch;
      if (batch < 32 || total_freed >= max_buffers)
        break;
    }
  }
  spinlock_release(&ext2_mounts_lock);

  return total_freed;
}

/* Release any in-flight write markers left behind by a thread killed mid-I/O
 * so readers hashing to the same bc_seq bucket do not spin forever. */
void ext2_release_inflight_writes(uint32_t tid) {
  if (!tid)
    return;
  spinlock_acquire(&ext2_mounts_lock);
  for (ext2_mount_t *m = ext2_active_mounts; m; m = m->next) {
    ext2_bc_entry_t *to_free = NULL;
    spinlock_acquire(&m->cache_lock);
    ext2_inflight_write_t **pp = &m->inflight_writes;
    while (*pp) {
      ext2_inflight_write_t *iw = *pp;
      if (iw->owner_tid != tid) {
        pp = &iw->next;
        continue;
      }
      *pp = iw->next;
      iw->next = NULL;
      for (uint32_t i = 0; i < iw->count; i++) {
        uint64_t b = iw->first ? iw->first + i : iw->blocks[i];
        EXT2_SEQ(m, b)->write_seq++;
        if (EXT2_SEQ(m, b)->writes_inflight > 0)
          EXT2_SEQ(m, b)->writes_inflight--;
        ext2_bc_invalidate_locked(m, b, &to_free);
      }
    }
    spinlock_release(&m->cache_lock);
    ext2_bc_free_chain(to_free);
  }
  spinlock_release(&ext2_mounts_lock);
}
