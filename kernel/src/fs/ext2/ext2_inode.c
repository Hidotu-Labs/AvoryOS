#include "ext2_internal.h"
#include <ascension/fs/ext4/ext4.h>
#include <ascension/syscalls/syscall.h>

extern uint32_t      ext2_read_impl(vfs_node_t *, uint32_t, uint32_t, uint8_t *);
extern uint32_t      ext2_write_impl(vfs_node_t *, uint32_t, uint32_t, uint8_t *);
extern int           ext2_truncate_impl(vfs_node_t *, uint32_t);
extern struct dirent *ext2_readdir_impl(vfs_node_t *, uint64_t);
extern vfs_node_t   *ext2_finddir_impl(vfs_node_t *, char *);
extern int           ext2_create_impl(vfs_node_t *, char *, uint16_t);
extern int           ext2_mkdir_impl(vfs_node_t *, char *, uint16_t);
extern int           ext2_unlink_impl(vfs_node_t *, char *);
extern int           ext2_rmdir_impl(vfs_node_t *, char *);
extern int           ext2_readlink_impl(vfs_node_t *, char *, uint32_t);
extern int           ext2_symlink_impl(vfs_node_t *, char *, char *);
extern int           ext2_link_impl(vfs_node_t *, char *, vfs_node_t *);
extern int           ext2_rename_impl(vfs_node_t *, char *, char *);
extern int           ext2_chmod_impl(vfs_node_t *, uint16_t);
extern int           ext2_chown_impl(vfs_node_t *, uint32_t, uint32_t);
extern int           ext2_mknod_impl(vfs_node_t *, char *, uint16_t, uint32_t,
                                     void *);

/*
 * Live VFS nodes per inode.
 *
 * ext2 builds a fresh vfs_node on every lookup that misses the dentry cache,
 * so one inode can have several nodes at once: the one an open descriptor or
 * mapping holds, and the one vfs_unlink() resolved to retire.  Freeing an
 * unlinked inode when *a* node went away released its inode and blocks while
 * another node was still writing them; the inode was then reused (a Firefox
 * "lock" symlink received file data) and the blocks were later freed twice,
 * inflating the group free counters.  Only the last registered node may
 * release an unlinked inode.  Nodes are registered when handed to the VFS by
 * ext2_finddir_vfs(); ext2's own internal lookups are not counted.
 */
typedef struct ext2_live_ref {
  vfs_node_t *node;
  struct ext2_live_ref *next;
} ext2_live_ref_t;

typedef struct ext2_live_inode {
  ext2_mount_t *mnt;
  uint32_t ino;
  ext2_live_ref_t *refs; /* every registered node, never empty */
  struct ext2_live_inode *next;
} ext2_live_inode_t;

#define EXT2_LIVE_BUCKETS 1024
static ext2_live_inode_t *ext2_live[EXT2_LIVE_BUCKETS];
static spinlock_t ext2_live_lock = SPINLOCK_INIT;
static uint64_t ext2_live_changes; /* calls to ext2_live_changed() */

static inline uint32_t ext2_live_hash(ext2_mount_t *mnt, uint32_t ino) {
  return (uint32_t)(((uintptr_t)mnt >> 6) ^ (ino * 2654435761u)) &
         (EXT2_LIVE_BUCKETS - 1);
}

static bool ext2_live_get(ext2_mount_t *mnt, vfs_node_t *node) {
  uint32_t ino = node->inode;
  ext2_live_inode_t *fresh = kmalloc(sizeof(*fresh)); // outside the lock
  ext2_live_ref_t *ref = kmalloc(sizeof(*ref));
  if (!ref) {
    kfree(fresh);
    return false;
  }
  ref->node = node;
  uint32_t h = ext2_live_hash(mnt, ino);
  spinlock_acquire(&ext2_live_lock);
  ext2_live_inode_t *e = ext2_live[h];
  while (e && !(e->mnt == mnt && e->ino == ino))
    e = e->next;
  if (!e && fresh) {
    fresh->mnt = mnt;
    fresh->ino = ino;
    fresh->refs = NULL;
    fresh->next = ext2_live[h];
    ext2_live[h] = fresh;
    e = fresh;
    fresh = NULL;
  }
  if (e) {
    ref->next = e->refs;
    e->refs = ref;
    ref = NULL;
  }
  spinlock_release(&ext2_live_lock);
  kfree(fresh);
  kfree(ref);
  return e != NULL;
}

/* Drop one registration; true when it was the inode's last live node. */
static bool ext2_live_put(ext2_mount_t *mnt, vfs_node_t *node) {
  uint32_t h = ext2_live_hash(mnt, node->inode);
  ext2_live_inode_t *gone = NULL;
  ext2_live_ref_t *ref = NULL;
  spinlock_acquire(&ext2_live_lock);
  for (ext2_live_inode_t **pp = &ext2_live[h]; *pp; pp = &(*pp)->next) {
    ext2_live_inode_t *e = *pp;
    if (e->mnt != mnt || e->ino != node->inode)
      continue;
    for (ext2_live_ref_t **rp = &e->refs; *rp; rp = &(*rp)->next) {
      if ((*rp)->node == node) {
        ref = *rp;
        *rp = ref->next;
        break;
      }
    }
    if (ref && !e->refs) {
      *pp = e->next;
      gone = e;
    }
    break;
  }
  spinlock_release(&ext2_live_lock);
  kfree(ref);
  bool last = gone != NULL;
  kfree(gone);
  return last;
}

static ext2_live_inode_t *ext2_live_find_locked(vfs_node_t *node) {
  ext2_mount_t *mnt = (ext2_mount_t *)node->device;
  ext2_live_inode_t *e = ext2_live[ext2_live_hash(mnt, node->inode)];
  while (e && !(e->mnt == mnt && e->ino == node->inode))
    e = e->next;
  return e;
}

/* Give every node of @node's inode the size on disk. Writers run at the same
 * time through different nodes, so a size one of them remembers may be old by
 * now: read it from the inode, again if anything changed meanwhile. Whoever
 * changes the inode later counts that in ext2_live_changes and comes here.
 * @known: the sizes were right when the count was @seen. */
static void ext2_live_sync_size(vfs_node_t *node, uint64_t seen, bool known) {
  ext2_inode_t inode;
  bool have = false;
  for (int tries = 0; tries < 1000; tries++) {
    spinlock_acquire(&ext2_live_lock);
    bool current = ext2_live_changes == seen;
    seen = ext2_live_changes;
    if (have) {
      ext2_live_inode_t *e = ext2_live_find_locked(node);
      for (ext2_live_ref_t *r = e ? e->refs : NULL; r; r = r->next)
        r->node->length = inode.i_size;
    }
    spinlock_release(&ext2_live_lock);
    if (current && (have || known))
      return;
    if (ext2_read_inode((ext2_mount_t *)node->device, node->inode, &inode) != 0)
      return;
    have = true;
  }
}

/* The inode changed on disk through @node. Its other nodes (hard links, or a
 * name looked up again) each have a size and a page cache of their own: bring
 * them in line. A registered node cannot be freed while the lock is held. */
static void ext2_live_changed(vfs_node_t *node, bool resized, uint32_t offset,
                              uint32_t length, const uint8_t *buffer) {
  bool shared = false;
  spinlock_acquire(&ext2_live_lock);
  uint64_t seen = ++ext2_live_changes;
  ext2_live_inode_t *e = ext2_live_find_locked(node);
  for (ext2_live_ref_t *r = e ? e->refs : NULL; r; r = r->next) {
    if (r->node == node)
      continue;
    shared = true;
    if (resized)
      vfs_cache_peer_truncate(r->node, offset);
    else if (length)
      vfs_cache_peer_write(r->node, offset, length, buffer);
  }
  spinlock_release(&ext2_live_lock);
  if (shared)
    ext2_live_sync_size(node, seen, false);
}

/* @buffer is kernel memory, NULL when the write failed: part of it may have
 * reached the disk. */
void ext2_node_written(vfs_node_t *node, uint32_t offset, uint32_t length,
                       const uint8_t *buffer) {
  ext2_live_changed(node, false, offset, length, buffer);
}

static int ext2_node_truncate(vfs_node_t *node, uint32_t new_len) {
  ext2_mount_t *mnt = (ext2_mount_t *)node->device;
  int result = (mnt->sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_EXTENTS)
                   ? ext4_truncate_impl(node, new_len)
                   : ext2_truncate_impl(node, new_len);
  if (result == 0)
    ext2_live_changed(node, true, new_len, 0, NULL);
  return result;
}

static int ext2_node_fallocate(vfs_node_t *node, int mode, uint32_t offset,
                               uint32_t len) {
  int result = ext2_fallocate_impl(node, mode, offset, len);
  ext2_live_changed(node, false, 0, 0, NULL); /* zeroed blocks: size only */
  return result;
}

/* Free an inode whose last name is gone (links 0, dtime set). */
static void ext2_reclaim_unlinked_inode(ext2_mount_t *mnt, uint32_t ino) {
  if (mnt->read_only || ext3_journal_start(mnt) != 0)
    return;
  /* A lookup that began before the name went can register late: the last one
   * frees the inode, and nobody frees it twice. */
  vfs_node_t probe = {.device = mnt, .inode = ino};
  spinlock_acquire(&ext2_live_lock);
  bool live = ext2_live_find_locked(&probe) != NULL;
  spinlock_release(&ext2_live_lock);
  ext2_inode_t inode;
  if (!live && ext2_inode_allocated(mnt, ino) &&
      ext2_read_inode(mnt, ino, &inode) == 0 &&
      inode.i_links_count == 0 && inode.i_dtime != 0 && (inode.i_mode & 0xF000) != EXT2_S_IFDIR) {
    uint16_t type = inode.i_mode & 0xF000;
    /* A fast symlink keeps its target text where block pointers live, and a
     * socket owns no blocks: never walk those as a block map. */
    bool fast_symlink = type == EXT2_S_IFLNK && inode.i_blocks == 0;
    if (type != EXT2_S_IFSOCK && !fast_symlink)
      ext2_free_all_blocks(mnt, &inode);
    ext2_write_inode(mnt, ino, &inode);
    ext2_free_inode(mnt, ino);
  }
  ext3_journal_stop(mnt);
}

/* close/destroy hook of a registered node.  vfs_close() calls close() and
 * then, for retired nodes, destroy(); clearing both makes this run once. */
static void ext2_node_release(vfs_node_t *node) {
  node->close = NULL;
  node->destroy = NULL;
  ext2_mount_t *mnt = (ext2_mount_t *)node->device;
  if (!mnt)
    return;
  /* vfs_close() writes pages dirtied through a mapping only after this hook,
   * when the inode may already be free or belong to another file. Do it while
   * our registration still keeps the inode; an unlinked file needs no write. */
  ext2_inode_t inode;
  if ((node->flags & FS_TYPE_MASK) == FS_FILE) {
    if (!mnt->read_only && ext2_read_inode(mnt, node->inode, &inode) == 0 &&
        inode.i_links_count != 0)
      vfs_cache_sync(node);
    vfs_cache_clear(node);
  }
  if (ext2_live_put(mnt, node))
    ext2_reclaim_unlinked_inode(mnt, node->inode);
}

static void ext2_node_release_close(vfs_node_t *node) { ext2_node_release(node); }

/* Free a node from ext2_finddir_vfs() that was never handed to the VFS. */
void ext2_node_drop(vfs_node_t *node) {
  if (node && node->destroy == ext2_node_release)
    ext2_node_release(node);
  kfree(node);
}

vfs_node_t *ext2_finddir_vfs(vfs_node_t *parent, char *name) {
  uint64_t seen = __atomic_load_n(&ext2_live_changes, __ATOMIC_ACQUIRE);
  vfs_node_t *node = ext2_finddir_impl(parent, name);
  if (!node || (node->flags & FS_TYPE_MASK) == FS_DIRECTORY)
    return node;
  ext2_mount_t *mnt = (ext2_mount_t *)node->device;
  if (mnt && ext2_live_get(mnt, node)) {
    node->close = ext2_node_release_close;
    node->destroy = ext2_node_release;
    if ((node->flags & FS_TYPE_MASK) == FS_FILE)
      ext2_live_sync_size(node, seen, true); /* written since the lookup? */
  } else {
    node->cache_writes = false; /* its other nodes cannot reach it */
  }
  /* Without a registration the node never frees its inode: an allocation
   * failure leaks an unlinked inode rather than risking a live one. */
  return node;
}

uint32_t ext2_get_nlink_impl(vfs_node_t *node) {
  if (!node || !node->device || node->inode == 0)
    return 1;
  ext2_mount_t *mnt = (ext2_mount_t *)node->device;
  ext2_inode_t inode;
  if (ext2_read_inode(mnt, node->inode, &inode) != 0)
    return 1;
  return inode.i_links_count;
}

vfs_node_t *ext2_make_vfs_node(ext2_mount_t *mnt, uint32_t inode_num,
                                ext2_inode_t *inode) {
  vfs_node_t *node = kmalloc(sizeof(vfs_node_t));
  if (!node)
    return NULL;
  vfs_node_init(node);

  node->inode  = inode_num;
  node->mask   = inode->i_mode & 0x0FFF;
  node->uid    = inode->i_uid;
  node->gid    = inode->i_gid;
  node->length = inode->i_size;
  node->device = mnt;
  node->atime  = inode->i_atime;
  node->mtime  = inode->i_mtime;
  node->ctime  = inode->i_ctime;

  uint16_t type = inode->i_mode & 0xF000;
  if (type == 0) {
    static uint32_t invalid_inode_logs;
    if (__atomic_add_fetch(&invalid_inode_logs, 1, __ATOMIC_RELAXED) <= 8)
      kprintf("[EXT2-INODE] invalid type inode=%u mode=%x links=%u size=%u "
            "table=%llu bs=%u\n", inode_num, inode->i_mode,
            inode->i_links_count, inode->i_size,
            (unsigned long long)ext2_bgd_inode_table(
                &mnt->bgdt[(inode_num - 1) / mnt->inodes_per_group]),
            mnt->block_size);
    kfree(node);
    return NULL;
  }

  static const struct vfs_node_ops ext2_dir_ops = {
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
      .statfs = ext4_statfs_impl,
      .get_nlink = ext2_get_nlink_impl,
  };
  static const struct vfs_node_ops ext4_dir_ops = {
      .create = ext4_create_impl,
      .mkdir = ext4_mkdir_impl,
      .unlink = ext2_unlink_impl,
      .rmdir = ext2_rmdir_impl,
      .symlink = ext2_symlink_impl,
      .link = ext2_link_impl,
      .rename = ext2_rename_impl,
      .chmod = ext2_chmod_impl,
      .chown = ext2_chown_impl,
      .mknod = ext2_mknod_impl,
      .statfs = ext4_statfs_impl,
      .get_nlink = ext2_get_nlink_impl,
  };
  static const struct vfs_node_ops ext2_reg_ops = {
      .truncate = ext2_node_truncate,
      .fallocate = ext2_node_fallocate,
      .append = ext2_append_impl,
      .chmod = ext2_chmod_impl,
      .chown = ext2_chown_impl,
      .statfs = ext4_statfs_impl,
      .get_nlink = ext2_get_nlink_impl,
  };
  static const struct vfs_node_ops ext2_symlink_ops = {
      .readlink = ext2_readlink_impl,
      .chmod = ext2_chmod_impl,
      .chown = ext2_chown_impl,
      .statfs = ext4_statfs_impl,
      .get_nlink = ext2_get_nlink_impl,
  };
  static const struct vfs_node_ops ext2_other_ops = {
      .chmod = ext2_chmod_impl,
      .chown = ext2_chown_impl,
      .statfs = ext4_statfs_impl,
      .get_nlink = ext2_get_nlink_impl,
  };
  bool is_ext4 = (mnt->sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_EXTENTS) != 0;

  if (type == EXT2_S_IFDIR) {
    node->flags   = FS_DIRECTORY;
    node->readdir = ext2_readdir_impl;
    node->readdir_batch = ext2_readdir_batch_impl;
    node->finddir = ext2_finddir_vfs;
    node->fresh_lookups = true;
    node->ops = is_ext4 ? &ext4_dir_ops : &ext2_dir_ops;
  } else if (type == EXT2_S_IFREG) {
    node->flags    = FS_FILE | FS_PAGE_CACHE;
    node->read = is_ext4 ? ext4_read_impl : ext2_read_impl;
    node->write = is_ext4 ? ext4_write_impl : ext2_write_impl;
    node->cache_writes = true;
    node->nonrotational = mnt->dev && mnt->dev->nonrotational;
    /* No mmap handler: sys_mmap() then maps files through the page cache, where
     * each PTE owns a frame reference and munmap/msync see dirty pages. */
    node->ops = &ext2_reg_ops;
  } else if (type == EXT2_S_IFLNK) {
    node->flags    = FS_SYMLINK;
    node->ops = &ext2_symlink_ops;
  } else if (type == EXT2_S_IFSOCK) {
    node->flags = FS_SOCKET;
    node->ops = &ext2_other_ops;
  } else if (type == EXT2_S_IFIFO) {
    /* node->device stays the mount; fifo_open() keys the pipe by inode. */
    node->flags = FS_PIPE | FS_FIFO_SHARED;
    node->ops = &ext2_other_ops;
  } else {
    node->ops = &ext2_other_ops;
  }

  if (mnt->read_only)
    node->flags |= FS_READONLY;

  return node;
}
