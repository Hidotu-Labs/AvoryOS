#include "ext2_internal.h"
#include <ascension/fs/ext4/ext4.h>

ext2_mount_t *ext2_active_mounts = NULL;
spinlock_t ext2_mounts_lock = SPINLOCK_INIT;

typedef struct {
  uint64_t start, end;
} ext2_meta_range_t;

static void ext2_sift_range(ext2_meta_range_t *r, uint64_t root, uint64_t n) {
  for (uint64_t child; (child = root * 2 + 1) < n; root = child) {
    if (child + 1 < n && r[child + 1].start > r[child].start)
      child++;
    if (r[root].start >= r[child].start)
      return;
    ext2_meta_range_t tmp = r[root];
    r[root] = r[child];
    r[child] = tmp;
  }
}

/* Every group's bitmaps and inode table are rewritten in place, so a wrong
 * pointer destroys whatever it names. Refuse pointers outside the filesystem;
 * when two structures overlap, or one covers the superblock or the descriptor
 * table, only refuse to write, so that the data can still be copied off. */
static int ext2_check_bgdt(ext2_mount_t *mnt, uint32_t bgdt_blocks) {
  uint64_t table_blocks =
      ((uint64_t)mnt->inodes_per_group * mnt->inode_size + mnt->block_size - 1) /
      mnt->block_size;
  uint64_t count = (uint64_t)mnt->groups_count * 3;
  ext2_meta_range_t *r = kmalloc(count * sizeof(*r));
  if (!r)
    return -1;
  for (uint32_t g = 0; g < mnt->groups_count; g++) {
    ext2_meta_range_t *group = r + (uint64_t)g * 3;
    group[0].start = ext2_bgd_block_bitmap(&mnt->bgdt[g]);
    group[1].start = ext2_bgd_inode_bitmap(&mnt->bgdt[g]);
    group[2].start = ext2_bgd_inode_table(&mnt->bgdt[g]);
    for (int i = 0; i < 3; i++) {
      uint64_t len = i == 2 ? table_blocks : 1;
      if (group[i].start == 0 || len > mnt->blocks_count ||
          group[i].start > mnt->blocks_count - len) {
        kprintf("[EXT2] group %u: metadata pointer %llu is outside the "
                "filesystem\n", g, (unsigned long long)group[i].start);
        kfree(r);
        return -1;
      }
      group[i].end = group[i].start + len;
    }
  }

  for (uint64_t i = count / 2; i-- > 0;)
    ext2_sift_range(r, i, count);
  for (uint64_t n = count; n-- > 1;) {
    ext2_meta_range_t tmp = r[0];
    r[0] = r[n];
    r[n] = tmp;
    ext2_sift_range(r, 0, n);
  }
  uint64_t used_to = (uint64_t)mnt->sb.s_first_data_block + 1 + bgdt_blocks;
  for (uint64_t i = 0; i < count; i++) {
    if (r[i].start < used_to) {
      kprintf("[EXT2] group metadata overlaps at block %llu, mounting "
              "read-only; run e2fsck\n", (unsigned long long)r[i].start);
      mnt->read_only = true;
      break;
    }
    used_to = r[i].end;
  }
  kfree(r);
  return 0;
}

int ext2_load_bgdt(ext2_mount_t *mnt) {
  if (!mnt || !mnt->groups_count || !mnt->block_size)
    return -1;

  bool has_64bit =
      (mnt->sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) != 0;
  mnt->bgdt_desc_size = has_64bit ? mnt->sb.s_desc_size : 32;
  if (mnt->bgdt_desc_size < (has_64bit ? 64 : 32) ||
      mnt->bgdt_desc_size > mnt->block_size)
    return -1;

  uint64_t raw_size = (uint64_t)mnt->groups_count * mnt->bgdt_desc_size;
  uint64_t raw_alloc = (raw_size + mnt->block_size - 1) /
                       mnt->block_size * mnt->block_size;
  uint64_t decoded_size = (uint64_t)mnt->groups_count * sizeof(ext2_bgd_t);
  if (raw_alloc > SIZE_MAX || decoded_size > SIZE_MAX ||
      raw_alloc / mnt->block_size > UINT32_MAX)
    return -1;

  mnt->bgdt_raw = kmalloc((size_t)raw_alloc);
  mnt->bgdt = kmalloc((size_t)decoded_size);
  if (!mnt->bgdt_raw || !mnt->bgdt) {
    kfree(mnt->bgdt_raw);
    kfree(mnt->bgdt);
    mnt->bgdt_raw = NULL;
    mnt->bgdt = NULL;
    return -1;
  }
  memset(mnt->bgdt, 0, (size_t)decoded_size);

  uint64_t bgdt_block = (uint64_t)mnt->sb.s_first_data_block + 1;
  uint32_t bgdt_blocks = (uint32_t)(raw_alloc / mnt->block_size);
  for (uint32_t i = 0; i < bgdt_blocks; i++) {
    if (ext2_read_block(mnt, bgdt_block + i,
                        mnt->bgdt_raw + (size_t)i * mnt->block_size) != 0) {
      kfree(mnt->bgdt_raw);
      kfree(mnt->bgdt);
      mnt->bgdt_raw = NULL;
      mnt->bgdt = NULL;
      return -1;
    }
  }

  for (uint32_t i = 0; i < mnt->groups_count; i++) {
    size_t copy_size = mnt->bgdt_desc_size;
    if (copy_size > sizeof(ext2_bgd_t))
      copy_size = sizeof(ext2_bgd_t);
    memcpy(&mnt->bgdt[i], mnt->bgdt_raw +
               (size_t)i * mnt->bgdt_desc_size, copy_size);
  }
  if (ext2_check_bgdt(mnt, bgdt_blocks) != 0) {
    ext2_free_bgdt(mnt);
    return -1;
  }
  return 0;
}

void ext2_free_bgdt(ext2_mount_t *mnt) {
  if (!mnt)
    return;
  kfree(mnt->bgdt_raw);
  kfree(mnt->bgdt);
  mnt->bgdt_raw = NULL;
  mnt->bgdt = NULL;
}

void ext2_register_mount(ext2_mount_t *mnt) {
  if (!mnt)
    return;
  spinlock_acquire(&ext2_mounts_lock);
  mnt->next = ext2_active_mounts;
  __atomic_store_n(&ext2_active_mounts, mnt, __ATOMIC_RELEASE);
  spinlock_release(&ext2_mounts_lock);
}

/* The superblock and group table are read before the journal is replayed.
 * Replay may bring newer copies: without this the first commit would write the
 * old ones back over them. Free counts are summed from the groups, because
 * Linux does not keep the superblock's totals current either. */
int ext2_reload_metadata(ext2_mount_t *mnt) {
  uint8_t sb_buf[1024];
  if (mnt->dev->read_sectors(mnt->dev, 2, 2, sb_buf))
    return -1;
  const ext2_superblock_t *sb = (const ext2_superblock_t *)sb_buf;
  const ext2_superblock_t *old = &mnt->sb;
  /* Everything the mount derived from the old copy has to still hold. */
  if (sb->s_magic != EXT2_MAGIC ||
      ext2_sb_blocks_count(sb) != mnt->blocks_count ||
      sb->s_inodes_count != old->s_inodes_count ||
      sb->s_first_data_block != old->s_first_data_block ||
      sb->s_log_block_size != old->s_log_block_size ||
      sb->s_blocks_per_group != old->s_blocks_per_group ||
      sb->s_inodes_per_group != old->s_inodes_per_group ||
      sb->s_rev_level != old->s_rev_level ||
      sb->s_inode_size != old->s_inode_size ||
      sb->s_desc_size != old->s_desc_size ||
      sb->s_journal_inum != old->s_journal_inum ||
      sb->s_feature_compat != old->s_feature_compat ||
      ((sb->s_feature_incompat ^ old->s_feature_incompat) &
       ~EXT4_FEATURE_INCOMPAT_RECOVER) ||
      sb->s_feature_ro_compat != old->s_feature_ro_compat)
    return -1;
  memcpy(&mnt->sb, sb, sizeof(mnt->sb));
  mnt->reserved_blocks_count = ext2_sb_reserved_blocks_count(&mnt->sb);

  ext2_free_bgdt(mnt);
  if (ext2_load_bgdt(mnt) != 0)
    return -1;
  uint64_t blocks = 0, inodes = 0;
  for (uint32_t g = 0; g < mnt->groups_count; g++) {
    blocks += ext2_bgd_free_blocks(&mnt->bgdt[g]);
    inodes += ext2_bgd_free_inodes(&mnt->bgdt[g]);
  }
  mnt->free_blocks_count = blocks;
  mnt->sb.s_free_inodes_count = (uint32_t)inodes;
  return 0;
}

ext2_mount_t *ext2_init_mount(struct block_device *dev, bool read_only) {
  uint32_t dev_ss = dev->sector_size ? dev->sector_size : 512;
  if (dev_ss != 512) {
    kprintf("%s", ("[EXT2] Unsupported device sector size.\n"));
    return NULL;
  }
  uint8_t sb_buf[1024];
  if (dev->read_sectors(dev, 2, 2, sb_buf)) {
    kprintf("%s", ("[EXT2] Failed to read superblock sectors.\n"));
    return NULL;
  }

  ext2_superblock_t *sb = (ext2_superblock_t *)sb_buf;
  if (sb->s_magic != EXT2_MAGIC) {
    kprintf("%s", ("[EXT2] Invalid magic number. Not an ext2 filesystem.\n"));
    return NULL;
  }

  bool features_ro = false;
  if (ext4_check_feature_flags(sb, false, &features_ro) != 0)
    return NULL;

  ext2_mount_t *mnt = kmalloc(sizeof(ext2_mount_t));
  if (!mnt)
    return NULL;
  memset(mnt, 0, sizeof(ext2_mount_t));
  spinlock_init(&mnt->cache_lock);
  spinlock_init(&mnt->dindex_lock);

  mnt->dev             = dev;
  memcpy(&mnt->sb, sb, sizeof(ext2_superblock_t));
  mnt->read_only       = read_only || features_ro;
  mnt->no_replay       = read_only;
  mnt->block_size      = 1024 << mnt->sb.s_log_block_size;
  mnt->inodes_per_group = mnt->sb.s_inodes_per_group;
  mnt->inode_size      = (mnt->sb.s_rev_level >= 1)
                             ? mnt->sb.s_inode_size
                             : EXT2_GOOD_OLD_INODE_SIZE;
  mnt->blocks_count = ext2_sb_blocks_count(&mnt->sb);
  mnt->free_blocks_count = ext2_sb_free_blocks_count(&mnt->sb);
  mnt->reserved_blocks_count = ext2_sb_reserved_blocks_count(&mnt->sb);
  /* s_inode_size is on-disk and untrusted: it must be a power of two
   * at least sizeof(ext2_inode_t) and no larger than the block size,
   * otherwise ext2_read_inode()'s offset-in-block memcpy of a full
   * inode overruns the block buffer. */
  if (mnt->inode_size < sizeof(ext2_inode_t) ||
      (mnt->inode_size & (mnt->inode_size - 1)) ||
      mnt->inode_size > mnt->block_size) {
    kprintf("%s", ("[EXT2] Invalid inode size in superblock.\n"));
    kfree(mnt);
    return NULL;
  }
  uint32_t sectors_per_block = mnt->block_size / 512;
  if (!mnt->sb.s_blocks_per_group ||
      mnt->blocks_count <= mnt->sb.s_first_data_block ||
      !sectors_per_block || mnt->block_size % 512 ||
      (dev->total_sectors &&
       mnt->blocks_count > dev->total_sectors / sectors_per_block)) {
    kfree(mnt);
    return NULL;
  }
  uint32_t bitmap_capacity = mnt->block_size * 8u;
  bool has_64bit =
      (mnt->sb.s_feature_incompat & EXT2_FEATURE_INCOMPAT_64BIT) != 0;
  if (mnt->sb.s_blocks_per_group > bitmap_capacity ||
      !mnt->inodes_per_group || mnt->inodes_per_group > bitmap_capacity ||
      (!has_64bit && (mnt->sb.s_blocks_per_group > UINT16_MAX ||
                      mnt->inodes_per_group > UINT16_MAX))) {
    kprintf("%s", ("[EXT2] Invalid group geometry for descriptor format.\n"));
    kfree(mnt);
    return NULL;
  }
  uint64_t data_blocks = mnt->blocks_count - mnt->sb.s_first_data_block;
  uint64_t groups_count =
      1 + (data_blocks - 1) / mnt->sb.s_blocks_per_group;
  if (!groups_count || groups_count > UINT32_MAX) {
    kfree(mnt);
    return NULL;
  }
  mnt->groups_count = (uint32_t)groups_count;

  kprintf("%s", ("[EXT2] Superblock validated:\n"));
  kprintf("%s", ("       Block size:   ")); kprintf("%llu", (unsigned long long)(mnt->block_size));  kprintf("%s", (" bytes\n"));
  kprintf("%s", ("       Total blocks: ")); kprintf("%llu", (unsigned long long)(mnt->blocks_count)); kprintf("%s", ("\n"));
  kprintf("%s", ("       Total inodes: ")); kprintf("%llu", (unsigned long long)(mnt->sb.s_inodes_count)); kprintf("%s", ("\n"));
  kprintf("%s", ("       Block groups: ")); kprintf("%llu", (unsigned long long)(mnt->groups_count)); kprintf("%s", ("\n"));
  kprintf("%s", ("       Inode size:   ")); kprintf("%llu", (unsigned long long)(mnt->inode_size));  kprintf("%s", (" bytes\n"));

  if (ext2_load_bgdt(mnt) != 0) {
    kprintf("%s", ("[EXT2] Failed to read BGDT.\n"));
    kfree(mnt);
    return NULL;
  }

  /* Replay a cleanly supported journal before exposing any inode or mount
   * callbacks. A read-only fallback never replays a dirty journal because
   * doing so would write to a filesystem mounted read-only. */
  if (ext3_init_journal(mnt) != 0) {
    kprintf("%s", ("[EXT2] Journal setup/recovery failed; refusing mount.\n"));
    ext2_free_bgdt(mnt);
    kfree(mnt);
    return NULL;
  }

  kprintf("%s", ("[EXT2] Block Group Descriptor Table loaded.\n"));
  return mnt;
}

int ext2_statfs_impl(vfs_node_t *node, struct statfs_buf *buf) {
  ext2_mount_t *mnt = (ext2_mount_t *)node->device;
  if (!mnt)
    return -1;

  /* Free counts are maintained in memory between flushes; re-reading the
   * on-disk superblock here would resurrect stale values. */
  uint64_t block_size = (uint64_t)(1024 << mnt->sb.s_log_block_size);

  buf->f_type    = 0xEF53;
  buf->f_bsize   = block_size;
  buf->f_blocks  = mnt->blocks_count;
  buf->f_bfree   = mnt->free_blocks_count;
  buf->f_bavail  = (uint64_t)(mnt->free_blocks_count > mnt->reserved_blocks_count
                      ? mnt->free_blocks_count - mnt->reserved_blocks_count
                      : 0);
  buf->f_files   = (uint64_t)mnt->sb.s_inodes_count;
  buf->f_ffree   = (uint64_t)mnt->sb.s_free_inodes_count;
  buf->f_fsid[0] = 0;
  buf->f_fsid[1] = 0;
  buf->f_namelen = 255;
  buf->f_frsize  = (int64_t)block_size;
  buf->f_flags   = mnt->read_only ? 1 : 0; /* ST_RDONLY */
  return 0;
}

int ext2_mount(struct block_device *dev, vfs_node_t *mountpoint, bool read_only) {
  if (!dev || !mountpoint)
    return -1;

  kprintf("%s", ("[EXT2] Probing block device '"));
  kprintf("%s", (dev->name));
  kprintf("%s", ("' for ext2 filesystem...\n"));

  ext2_mount_t *mnt = ext2_init_mount(dev, read_only);
  if (!mnt)
    return -1;

  ext2_inode_t root_inode;
  if (ext2_read_inode(mnt, EXT2_ROOT_INODE, &root_inode)) {
    kprintf("%s", ("[EXT2] Failed to read root inode.\n"));
    ext2_free_bgdt(mnt);
    kfree(mnt);
    return -1;
  }

  if ((root_inode.i_mode & 0xF000) != EXT2_S_IFDIR) {
    kprintf("%s", ("[EXT2] Root inode is not a directory!\n"));
    ext2_free_bgdt(mnt);
    kfree(mnt);
    return -1;
  }

  vfs_node_t *root_vfs =
      ext2_make_vfs_node(mnt, EXT2_ROOT_INODE, &root_inode);
  if (!root_vfs) {
    ext2_free_bgdt(mnt);
    kfree(mnt);
    return -1;
  }

  strcpy(root_vfs->name, "mnt");
  mnt->root_node = root_vfs;

  mountpoint->flags   = FS_DIRECTORY |
                        (mnt->read_only ? FS_READONLY : 0);
  mountpoint->inode   = EXT2_ROOT_INODE;
  mountpoint->length  = root_inode.i_size;
  mountpoint->device  = mnt;
  mountpoint->readdir = ext2_readdir_impl;
  mountpoint->readdir_batch = ext2_readdir_batch_impl;
  mountpoint->finddir = ext2_finddir_vfs;
  mountpoint->fresh_lookups = true;
  static const struct vfs_node_ops ext2_mount_dir_ops = {
      .create = ext2_create_impl,
      .mkdir = ext2_mkdir_impl,
      .unlink = ext2_unlink_impl,
      .rmdir = ext2_rmdir_impl,
      .symlink = ext2_symlink_impl,
      .link = ext2_link_impl,
      .rename = ext2_rename_impl,
      .chmod = ext2_chmod_impl,
      .chown = ext2_chown_impl,
      .statfs = ext2_statfs_impl,
  };
  mountpoint->ops = &ext2_mount_dir_ops;

  ext2_register_mount(mnt);
  return 0;
}

int ext2_mount_root(struct block_device *dev) {
  if (!dev)
    return -1;

  kprintf("%s", ("[EXT2] Probing block device '"));
  kprintf("%s", (dev->name));
  kprintf("%s", ("' for ext2 filesystem (as root)...\n"));

  ext2_mount_t *mnt = ext2_init_mount(dev, false);
  if (!mnt)
    return -1;

  ext2_inode_t root_inode;
  if (ext2_read_inode(mnt, EXT2_ROOT_INODE, &root_inode)) {
    kprintf("%s", ("[EXT2] Failed to read root inode.\n"));
    ext2_free_bgdt(mnt);
    kfree(mnt);
    return -1;
  }

  if ((root_inode.i_mode & 0xF000) != EXT2_S_IFDIR) {
    kprintf("%s", ("[EXT2] Root inode is not a directory!\n"));
    ext2_free_bgdt(mnt);
    kfree(mnt);
    return -1;
  }

  vfs_node_t *root_vfs =
      ext2_make_vfs_node(mnt, EXT2_ROOT_INODE, &root_inode);
  if (!root_vfs) {
    ext2_free_bgdt(mnt);
    kfree(mnt);
    return -1;
  }

  strcpy(root_vfs->name, "/");
  mnt->root_node = root_vfs;
  extern uint32_t ext2_get_nlink_impl(vfs_node_t *);
  static const struct vfs_node_ops ext2_root_ops = {
      .create = ext2_create_impl,
      .mkdir = ext2_mkdir_impl,
      .unlink = ext2_unlink_impl,
      .rmdir = ext2_rmdir_impl,
      .symlink = ext2_symlink_impl,
      .link = ext2_link_impl,
      .rename = ext2_rename_impl,
      .chmod = ext2_chmod_impl,
      .chown = ext2_chown_impl,
      .mknod = ext2_mknod_impl,
      .statfs = ext2_statfs_impl,
      .get_nlink = ext2_get_nlink_impl,
  };
  root_vfs->ops = &ext2_root_ops;

  fs_root = root_vfs;

  if (vfs_mount_ex(NULL, root_vfs, dev->name, "ext2", "/") != 0)
    kprintf("%s", ("[WARN] Failed to register ext2 root mount metadata.\n"));

  ext2_register_mount(mnt);

  kprintf("%s", ("[OK] Ext2/3 filesystem mounted as root (/)\n"));
  return 0;
}

int ext2_unmount(vfs_node_t *root) {
  ext2_mount_t *mnt = root ? (ext2_mount_t *)root->device : NULL;
  return mnt ? ext3_commit_mount(mnt) : 0;
}
