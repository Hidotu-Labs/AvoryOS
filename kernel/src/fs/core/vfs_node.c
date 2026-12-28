#include "vfs_internal.h"

/* A final close and explicit retire can both observe refcount zero.  Claiming
 * the node first prevents duplicate teardown and duplicate RCU queue entries. */
static bool vfs_node_claim_reclaim(vfs_node_t *node) {
  uint32_t expected = 0;
  return __atomic_compare_exchange_n(&node->reclaim_state, &expected, 1, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static void vfs_node_reclaim_done(vfs_node_t *node, bool released) {
  __atomic_store_n(&node->reclaim_state, released ? 2u : 0u,
                   __ATOMIC_RELEASE);
}

/* Ordinary VFS nodes keep their actual parent vnode instead of reconstructing
 * ancestry from a pathname that can disappear while a directory or file is
 * still in use. The lock lets rename, lookup, and final reclamation transfer
 * the owned reference without racing a concurrent openat(".."). */
void vfs_node_set_parent(vfs_node_t *node, vfs_node_t *parent) {
  if (!node || !parent || node == parent)
    return;
  uint32_t type = node->flags & FS_TYPE_MASK;
  if (type != FS_DIRECTORY && type != FS_FILE)
    return;
  if (__atomic_load_n(&node->parent_node, __ATOMIC_RELAXED) == parent)
    return;
  if (__atomic_load_n(&parent->flags, __ATOMIC_ACQUIRE) & FS_DELETED)
    return;

  vfs_node_ref(parent);
  spinlock_acquire(&node->parent_lock);
  if (__atomic_load_n(&parent->flags, __ATOMIC_ACQUIRE) & FS_DELETED) {
    spinlock_release(&node->parent_lock);
    vfs_close(parent);
    return;
  }
  vfs_node_t *old_parent = node->parent_node;
  if (old_parent == parent) {
    spinlock_release(&node->parent_lock);
    vfs_close(parent);
    return;
  }
  node->parent_node = parent;
  spinlock_release(&node->parent_lock);
  if (old_parent)
    vfs_close(old_parent);
}

vfs_node_t *vfs_node_parent_ref(vfs_node_t *node) {
  if (!node)
    return NULL;
  spinlock_acquire(&node->parent_lock);
  vfs_node_t *parent = node->parent_node;
  if (parent)
    vfs_node_ref(parent);
  spinlock_release(&node->parent_lock);
  return parent;
}

void vfs_node_release_parent(vfs_node_t *node) {
  spinlock_acquire(&node->parent_lock);
  vfs_node_t *parent = node->parent_node;
  node->parent_node = NULL;
  spinlock_release(&node->parent_lock);
  if (parent)
    vfs_close(parent);
}

static void vfs_dir_state_free(vfs_node_t *node) {
  struct vfs_dir_state *ds =
      __atomic_exchange_n(&node->dir_state, NULL, __ATOMIC_ACQ_REL);
  if (ds)
    kfree(ds);
}

void vfs_close(vfs_node_t *node) {
  if (!node || node == (vfs_node_t *)-1)
    return;

  if (vfs_node_unref(node)) {
    if (!vfs_node_claim_reclaim(node))
      return;

    /* A namespace view's close drops its backing inode and parent path. The
     * last parent can destroy an ephemeral filesystem, so flush the view's
     * mapping cache while those references still keep the backing alive. */
    if (node->view_backing) {
      vfs_cache_sync(node);
      vfs_cache_clear(node);
    }
    if (node->close) {
      node->close(node);
    }
    vfs_cache_sync(node);
    vfs_cache_clear(node);
    spinlock_acquire(&node->ep_lock);
    INIT_LIST_HEAD(&node->ep_watchers);
    spinlock_release(&node->ep_lock);
    /* A node whose name was removed while descriptors still referenced it:
     * the last close releases the filesystem-private payload exactly once. */
    if ((node->flags & (FS_DELETED | FS_AUTODESTROY)) && node->destroy) {
      node->destroy(node);
      node->destroy = NULL;
    }
    vfs_node_release_parent(node);
    bool release_node = !(node->flags & FS_PERSISTENT) ||
                        (node->flags & FS_DELETED);
    if (release_node) {
      node->magic = 0;
      vfs_xattr_clear(node);
      vfs_dir_state_free(node);
      vfs_node_reclaim_done(node, true);
      /* The last kfree is deferred: lockless cache readers may still hold this
       * pointer between an entry scan and their tryref (fs/vfs_rcu.h). */
      vfs_rcu_defer_free(node);
    } else {
      vfs_node_reclaim_done(node, false);
    }
    return;
  }
}

void vfs_node_retire(vfs_node_t *node) {
  if (!node)
    return;

  __atomic_or_fetch(&node->flags, FS_DELETED, __ATOMIC_RELEASE);
  vfs_exec_profile_drop_node(node);
  elf_meta_drop_node(node);
  if (__atomic_load_n(&node->refcount, __ATOMIC_ACQUIRE) != 0)
    return; /* the last vfs_close() finishes the teardown */

  if (!vfs_node_claim_reclaim(node))
    return; /* a concurrent final close/retire owns the teardown */

  vfs_cache_clear(node);
  if (node->destroy) {
    node->destroy(node);
    node->destroy = NULL;
  }
  vfs_node_release_parent(node);
  node->magic = 0;
  vfs_xattr_clear(node);
  vfs_dir_state_free(node);
  /* See vfs_close(): the final free waits for a grace period. */
  vfs_node_reclaim_done(node, true);
  vfs_rcu_defer_free(node);
}

struct dirent *vfs_readdir_buffer(void) {
  struct thread *t = sched_get_current();
  /* Before the scheduler starts, filesystem setup runs on the boot CPU. */
  static struct dirent boot_result;
  struct dirent *d = t ? &t->readdir_result : &boot_result;
  d->d_off = 0;
  return d;
}

struct dirent *vfs_readdir(vfs_node_t *node, uint64_t cookie) {
  if ((node->flags & FS_TYPE_MASK) == FS_DIRECTORY && node->readdir) {
    struct dirent *entry = node->readdir(node, cookie);
    /* Legacy backends use ordinal positions. Cookie-aware filesystems fill
     * this field themselves; keep the old enumeration ABI working for the
     * remaining synthetic/read-only directories. */
    if (entry && !entry->d_off)
      entry->d_off = cookie + 1;
    return entry;
  }
  return 0;
}

int vfs_readdir_batch(vfs_node_t *node, uint64_t cookie, readdir_emit_t emit,
                      void *ctx) {
  if ((node->flags & FS_TYPE_MASK) != FS_DIRECTORY)
    return 0;
  if (node->readdir_batch)
    return node->readdir_batch(node, cookie, emit, ctx);
  struct dirent *de;
  while ((de = vfs_readdir(node, cookie)) != NULL) {
    if (emit(ctx, de))
      break;
    cookie = de->d_off;
  }
  return 0;
}

/* Character devices registered by drivers (tty1, kmsg, dri/...) are attached
 * as children of the root filesystem's /dev directory node, but ext4 hands
 * out directory nodes per lookup, so a later /dev node does not carry them.
 * Fall back to the device registry for names in /dev, as open() and stat()
 * already do for absolute "/dev/..." strings; this also covers component-wise
 * walks such as openat(open("/dev"), "tty1") (systemd's TTYPath=). */
static vfs_node_t *vfs_dev_dir_fallback(vfs_node_t *dir, const char *name) {
  if (strcmp(dir->name, "dev") != 0)
    return NULL;
  vfs_node_t *parent = vfs_node_parent_ref(dir);
  bool in_root = parent && vfs_backing_node(parent) == vfs_backing_node(fs_root);
  if (parent)
    vfs_close(parent);
  if (!in_root)
    return NULL;
  vfs_node_t *dev = devfs_lookup(name);
  if (dev)
    vfs_node_ref(dev);
  return dev;
}

vfs_node_t *vfs_finddir_fast(vfs_node_t *node, const char *name, uint16_t len,
                             uint32_t comp_hash, uint64_t name_prefix) {
  if (__builtin_expect(!node || !name, 0))
    return NULL;
  if (__builtin_expect(node->view_backing != NULL || vfs_namespace_active(), 0)) {
    if (node == fs_root) node = vfs_task_root();
    return vfs_namespace_finddir(node, (char *)name);
  }
  if (__builtin_expect(len == 2 && name[0] == '.' && name[1] == '.', 0)) {
    vfs_node_t *parent = vfs_node_parent_ref(node);
    if (parent)
      return parent;
  }
  if (__builtin_expect((node->flags & FS_TYPE_MASK) == FS_DIRECTORY && node->finddir, 1)) {
    uint32_t hash = vfs_dentry_hash_combine(node, comp_hash);
    bool negative = false;
    vfs_node_t *cached = vfs_dentry_lookup_fast(node, name, len, hash, comp_hash, name_prefix, &negative);
    if (__builtin_expect(cached != NULL, 1)) {
      if (!cached->mount_id)
        cached->mount_id = node->mount_id ? node->mount_id : 1;
      if (__builtin_expect(!(len <= 2 && name[0] == '.'), 1))
        vfs_node_set_parent(cached, node);
      return cached;
    }
    if (negative)
      return vfs_dev_dir_fallback(node, name);

    uint32_t seen = vfs_dentry_bucket_seq(hash);
    vfs_node_t *res = node->finddir(node, (char *)name);
    if (!res) {
      vfs_node_t *dev = vfs_dev_dir_fallback(node, name);
      if (dev)
        return dev;
      vfs_dentry_insert_fast(node, name, len, hash, comp_hash, name_prefix, NULL,
                             false, seen);
      return 0;
    }
    if (!res->mount_id)
      res->mount_id = node->mount_id ? node->mount_id : 1;

    /* Follow mounts transitively.  Mounts can stack (the kernel mounts a
     * ramfs at /run, then localmount mounts a tmpfs over it), and the visible
     * node is the top of the stack; stopping at the first matching entry left
     * later mounts shadowed under their own mountpoint.  The `res != target`
     * guard also terminates a mount that points back at itself.
     *
     * NOTE: do not gate this walk on FS_MOUNTPOINT. Mounts match by
     * (inode, device) value, but disk backends (ext2/ext4) hand out a fresh
     * kmalloc'd node per lookup, so the flag lives on only one instance of
     * a mountpoint while matches happen on ephemeral ones. Skipping by flag
     * hung the boot at /dev/driverctl registration; the scan is ~5 entries
     * and not worth the fragility. */
    bool followed = false;
    for (int hops = 0; hops < 32; hops++) {
      vfs_node_t *next = vfs_follow_mount(res);
      if (!next)
        break;
      vfs_close(res);
      res = next;
      followed = true;
    }
    if (__builtin_expect(!(len <= 2 && name[0] == '.'), 1))
      vfs_node_set_parent(res, node);
    /* Concurrent first lookups of one name all miss and each get a fresh
     * backend node (ext2/ext4 build one per lookup). Hand every loser the
     * node that won the insert: a private duplicate has its own page cache,
     * so eight processes starting together read each library from disk
     * eight times over and never share the cached pages. */
    vfs_node_t *winner =
        vfs_dentry_insert_fast(node, name, len, hash, comp_hash, name_prefix, res,
                               followed, seen);
    if (winner) {
      vfs_close(res);
      res = winner;
      if (!res->mount_id)
        res->mount_id = node->mount_id ? node->mount_id : 1;
      if (__builtin_expect(!(len <= 2 && name[0] == '.'), 1))
        vfs_node_set_parent(res, node);
    }
    return res;
  }
  return 0;
}

/* The node @name has in the backing directory @dir itself, not what a mount
 * puts over it: a private mount namespace looks at its own mounts afterwards.
 *
 * ext2/ext4 build a node per lookup, each with its own page cache. Without the
 * dentry cache every process in a private namespace (all generators and
 * sandboxed services) read libc and libsystemd from the disk again and kept a
 * copy of its own.
 *
 * Entries are added for the root filesystem only: it is never unmounted, so
 * none can outlive a filesystem that only a private namespace had mounted. */
vfs_node_t *vfs_finddir_raw(vfs_node_t *dir, char *name) {
  if (!dir->fresh_lookups || !strcmp(name, ".") || !strcmp(name, ".."))
    return dir->finddir(dir, name);

  uint16_t len = 0;
  uint64_t name_prefix = 0;
  uint32_t comp_hash = vfs_component_hash(name, &len, &name_prefix);
  uint32_t hash = vfs_dentry_hash_combine(dir, comp_hash);
  bool negative = false;
  vfs_node_t *cached = vfs_dentry_lookup_fast_locked(
      dir, name, len, hash, comp_hash, name_prefix, true, &negative);
  if (cached || negative)
    return cached;

  uint32_t seen = vfs_dentry_bucket_seq(hash);
  vfs_node_t *res = dir->finddir(dir, name);
  if (!fs_root || dir->device != fs_root->device)
    return res;
  if (res) {
    vfs_node_t *covering = vfs_follow_mount(res);
    if (covering) {
      vfs_close(covering);
      return res;
    }
    uint64_t root_id = fs_root->mount_id ? fs_root->mount_id : 1;
    if (!res->mount_id)
      res->mount_id = dir->mount_id ? dir->mount_id : root_id;
    vfs_node_set_parent(res, dir);
  }
  vfs_node_t *winner = vfs_dentry_insert_fast(dir, name, len, hash, comp_hash,
                                              name_prefix, res, false, seen);
  if (winner && res && winner->inode == res->inode &&
      winner->device == res->device) {
    vfs_close(res);
    return winner;
  }
  if (winner)
    vfs_close(winner);
  return res;
}

vfs_node_t *vfs_finddir(vfs_node_t *node, char *name) {
  if (__builtin_expect(!node || !name, 0))
    return NULL;
  uint16_t len = 0;
  uint64_t name_prefix = 0;
  uint32_t comp_hash = vfs_component_hash(name, &len, &name_prefix);
  return vfs_finddir_fast(node, name, len, comp_hash, name_prefix);
}

static void vfs_readdir_generation_advance(vfs_node_t *node) {
  /* Namespace views delegate enumeration to their backing nodes. Advance both
   * generations so a cached ext4 cursor notices mutations through either view. */
  for (unsigned depth = 0; node && depth < 16; depth++, node = node->view_backing) {
    struct vfs_dir_state *ds = __atomic_load_n(&node->dir_state, __ATOMIC_ACQUIRE);
    if (ds)
      __atomic_add_fetch(&ds->readdir_generation, 1, __ATOMIC_RELEASE);
  }
}

/* A successful entry change in a directory also changes its mtime/ctime.
 * stat() answers from the cached node, so update it here as well as on disk
 * (ext2 persists it in ext2_touch_dir); otherwise caches keyed on directory
 * mtime, such as KDE's KSycoca menu database, miss newly installed files. */
static void vfs_dir_changed(vfs_node_t *node) {
  vfs_readdir_generation_advance(node);
  uint32_t now = (uint32_t)(rtc_get_boot_timestamp() + lapic_timer_get_ms() / 1000);
  for (unsigned depth = 0; node && depth < 16; depth++, node = node->view_backing) {
    node->mtime = now;
    node->ctime = now;
  }
}

int vfs_create(vfs_node_t *node, char *name, uint16_t permission) {
  if (vfs_mount_readonly(node))
    return -30;
  if (strlen(name) > VFS_NAME_MAX)
    return -36; // ENAMETOOLONG
  if ((node->flags & FS_TYPE_MASK) == FS_DIRECTORY && VFS_OP(node, create)) {
    vfs_readdir_generation_advance(node);
    int result = node->ops->create(node, name, permission);
    if (result == 0) {
      vfs_dir_changed(node);
      vfs_dentry_invalidate_created(node, name);
      inotify_notify(node, IN_CREATE, name, 0);
    }
    return result;
  }
  return -1;
}

int vfs_mkdir(vfs_node_t *node, char *name, uint16_t permission) {
  if (vfs_mount_readonly(node))
    return -30;
  if (strlen(name) > VFS_NAME_MAX)
    return -36; // ENAMETOOLONG
  if ((node->flags & FS_TYPE_MASK) == FS_DIRECTORY && VFS_OP(node, mkdir)) {
    vfs_readdir_generation_advance(node);
    int result = node->ops->mkdir(node, name, permission);
    if (result == 0) {
      vfs_dir_changed(node);
      vfs_dentry_invalidate_created(node, name);
      inotify_notify(node, IN_CREATE | IN_ISDIR, name, 0);
    } else {
      /* A concurrent mkdir can win after the caller's existence check but
       * before this filesystem's serialized insert. Refresh a negative
       * dentry and report the POSIX result for that race instead of leaking
       * a backend's generic -1 as EPERM to userspace. */
      vfs_dentry_invalidate_created(node, name);
      vfs_node_t *existing = vfs_finddir(node, name);
      if (existing) {
        vfs_close(existing);
        return -17; // EEXIST
      }
      kprintf("[VFS] mkdir '%s' in '%s' failed in the backend: %d\n", name,
            node->name, result);
    }
    return result;
  }
  /* No mkdir operation on this directory: Linux reports EPERM, but a bare -1
   * left callers (udev creating /dev/dri/by-path) guessing why. */
  kprintf("[VFS] mkdir '%s' refused: directory '%s' has no mkdir op (type=%u)\n",
        name, node->name, (unsigned)(node->flags & FS_TYPE_MASK));
  return -1;
}

int vfs_unlink(vfs_node_t *node, char *name) {
  if (vfs_mount_readonly(node))
    return -30;
  if ((node->flags & FS_TYPE_MASK) == FS_DIRECTORY && VFS_OP(node, unlink)) {
    /* Keep the resolved vnode alive across dentry invalidation and the
     * backend unlink.  Filesystems can then retire the actual object after
     * removing its name, while open descriptors and mappings drain normally. */
    vfs_node_t *target = vfs_finddir(node, name);
    vfs_dentry_invalidate(node, name);
    vfs_readdir_generation_advance(node);
    int result = node->ops->unlink(node, name);
    if (result == 0) {
      vfs_dir_changed(node);
      /* A lookup may have cached the name again before it went. */
      vfs_dentry_invalidate(node, name);
      inotify_notify(node, IN_DELETE, name, 0);
      if (target) {
        inotify_notify(target, IN_DELETE_SELF, NULL, 0);
        vfs_node_retire(target);
      }
    }
    if (target)
      vfs_close(target);
    return result;
  }
  return -1;
}

int vfs_rmdir(vfs_node_t *node, char *name) {
  if (vfs_mount_readonly(node))
    return -30;
  if ((node->flags & FS_TYPE_MASK) == FS_DIRECTORY && VFS_OP(node, rmdir)) {
    vfs_node_t *target = vfs_finddir(node, name);
    vfs_dentry_invalidate(node, name);
    vfs_readdir_generation_advance(node);
    int rc = node->ops->rmdir(node, name);
    if (!rc) {
      vfs_dir_changed(node);
      vfs_dentry_invalidate(node, name);
      inotify_notify(node, IN_DELETE | IN_ISDIR, name, 0);
      if (target) inotify_notify(target, IN_DELETE_SELF | IN_ISDIR, NULL, 0);
    }
    if (target) vfs_close(target);
    return rc;
  }
  return -1;
}

int vfs_readlink(vfs_node_t *node, char *buf, uint32_t size) {
  if (node && VFS_OP(node, readlink)) {
    return node->ops->readlink(node, buf, size);
  }
  return -1;
}

int vfs_symlink(vfs_node_t *node, char *name, char *target) {
  if (vfs_mount_readonly(node))
    return -30;
  if (strlen(name) > VFS_NAME_MAX)
    return -36; // ENAMETOOLONG
  if ((node->flags & FS_TYPE_MASK) == FS_DIRECTORY && VFS_OP(node, symlink)) {
    vfs_readdir_generation_advance(node);
    int result = node->ops->symlink(node, name, target);
    if (result == 0) {
      vfs_dir_changed(node);
      vfs_dentry_invalidate_created(node, name);
      inotify_notify(node, IN_CREATE, name, 0);
    }
    return result;
  }
  return -1;
}

static void vfs_notify_move(vfs_node_t *old_parent, const char *old_name,
                             vfs_node_t *new_parent, const char *new_name,
                             vfs_node_t *source, vfs_node_t *replaced) {
  if (!source || source == replaced || (source->inode && replaced &&
      source->inode == replaced->inode && source->device == replaced->device)) return;
  uint32_t cookie = inotify_move_cookie();
  uint32_t flags = (source->flags & FS_TYPE_MASK) == FS_DIRECTORY ? IN_ISDIR : 0;
  inotify_notify(old_parent, IN_MOVED_FROM | flags, old_name, cookie);
  inotify_notify(new_parent, IN_MOVED_TO | flags, new_name, cookie);
  inotify_notify(source, IN_MOVE_SELF | flags, NULL, 0);
  if (replaced) inotify_notify(replaced, IN_DELETE_SELF, NULL, 0);
}

int vfs_rename(vfs_node_t *node, char *old_name, char *new_name) {
  if (vfs_mount_readonly(node))
    return -30;
  if (strlen(new_name) > VFS_NAME_MAX)
    return -36; // ENAMETOOLONG
  if ((node->flags & FS_TYPE_MASK) == FS_DIRECTORY && VFS_OP(node, rename)) {
    vfs_node_t *source = vfs_finddir(node, old_name);
    vfs_node_t *replaced = vfs_finddir(node, new_name);
    vfs_dentry_invalidate(node, old_name);
    vfs_dentry_invalidate(node, new_name);
    vfs_readdir_generation_advance(node);
    int result = node->ops->rename(node, old_name, new_name);
    if (result == 0) {
      vfs_dir_changed(node);
      /* Readers can refill either entry while the backend rename waits or
       * performs I/O. Drop pre-mutation positive/negative entries again once
       * the new namespace state is installed. */
      vfs_dentry_invalidate(node, old_name);
      vfs_dentry_invalidate(node, new_name);
    }
    bool same_inode = source && replaced && source->device == replaced->device &&
                      source->inode == replaced->inode;
    if (result == 0) vfs_notify_move(node, old_name, node, new_name, source, replaced);
    if (result == 0 && replaced && !same_inode)
      vfs_node_retire(replaced);
    if (replaced)
      vfs_close(replaced);
    if (source)
      vfs_close(source);
    return result;
  }
  return -1;
}

int vfs_rename_cross(vfs_node_t *old_parent, char *old_name,
                     vfs_node_t *new_parent, char *new_name) {
  if (!old_parent || !new_parent || !old_name || !new_name)
    return -22; // EINVAL
  if (vfs_mount_readonly(old_parent) || vfs_mount_readonly(new_parent))
    return -30; // EROFS
  if (strlen(new_name) > VFS_NAME_MAX)
    return -36; // ENAMETOOLONG
  /* ext2/ext4 lookup can return separate VFS handles for the same directory.
   * Pointer inequality does not imply a cross-directory move. Compare the
   * backend, mount and inode before falling back to cross-directory support. */
  extern int ext2_rename_impl(vfs_node_t *, char *, char *);
  extern int exfat_rename_impl(vfs_node_t *, char *, char *);
  vfs_node_t *old_backing = vfs_backing_node(old_parent);
  vfs_node_t *new_backing = vfs_backing_node(new_parent);
  bool exfat = VFS_OP(old_backing, rename) == exfat_rename_impl &&
               VFS_OP(new_backing, rename) == exfat_rename_impl;
  if (exfat && old_parent->mount_id != new_parent->mount_id)
    return -18;
  if ((exfat || (VFS_OP(old_parent, rename) == ext2_rename_impl &&
                 VFS_OP(new_parent, rename) == ext2_rename_impl)) && old_parent->device &&
      old_parent->device == new_parent->device &&
      old_parent->inode == new_parent->inode) {
    vfs_readdir_generation_advance(new_parent);
    vfs_dentry_invalidate(new_parent, new_name);
    int rc = vfs_rename(old_parent, old_name, new_name);
    if (!rc)
      vfs_dir_changed(new_parent);
    vfs_dentry_invalidate(new_parent, new_name);
    return rc;
  }
  if ((exfat || (VFS_OP(old_parent, rename) == ext2_rename_impl &&
                 VFS_OP(new_parent, rename) == ext2_rename_impl)) && old_parent->device &&
      old_parent->device == new_parent->device) {
    extern int ext2_rename_cross(vfs_node_t *, char *, vfs_node_t *, char *);
    extern int exfat_rename_cross(vfs_node_t *, char *, vfs_node_t *, char *);
    /* Pin the cached objects before invalidation, just as vfs_rename does.
     * Looking them up afterwards creates fresh inode aliases and can reclaim
     * the replacement while the original object still has open descriptors. */
    vfs_node_t *source = vfs_finddir(old_parent, old_name);
    vfs_node_t *replaced = vfs_finddir(new_parent, new_name);
    vfs_dentry_invalidate(old_parent, old_name);
    vfs_dentry_invalidate(new_parent, new_name);
    vfs_readdir_generation_advance(old_parent);
    vfs_readdir_generation_advance(new_parent);
    int rc = exfat ? exfat_rename_cross(old_backing, old_name, new_backing, new_name)
                   : ext2_rename_cross(old_parent, old_name, new_parent, new_name);
    if (!rc) {
      vfs_dir_changed(old_parent);
      vfs_dir_changed(new_parent);
      if (source && (source->flags & FS_TYPE_MASK) == FS_DIRECTORY)
        vfs_node_set_parent(source, new_parent);
    }
    vfs_dentry_invalidate(old_parent, old_name);
    vfs_dentry_invalidate(new_parent, new_name);
    if (!rc) vfs_notify_move(old_parent, old_name, new_parent, new_name, source, replaced);
    if (!rc && replaced && (!source || source->inode != replaced->inode))
      vfs_node_retire(replaced);
    if (replaced) vfs_close(replaced);
    if (source) vfs_close(source);
    return rc;
  }
  /* Route on the parents' op table: tmpfs_rename_cross re-validates that
   * both parents really are tmpfs directories of one mount and answers
   * EXDEV for anything else, so other backends keep their old behaviour. */
  if (VFS_OP(old_parent, rename) && VFS_OP(old_parent, rename) == VFS_OP(new_parent, rename)) {
    extern int tmpfs_rename_cross(vfs_node_t *, char *, vfs_node_t *, char *);
    /* FUSE shares this bookkeeping; its backend re-checks one connection. */
    bool fuse = fuse_is_inode(old_parent) && fuse_is_inode(new_parent);
    /* overlayfs directories share the rename slot too; its backend
     * re-checks both parents belong to one overlay mount. */
    bool overlay = overlay_is_inode(old_parent) && overlay_is_inode(new_parent);
    vfs_node_t *source = vfs_finddir(old_parent, old_name);
    vfs_node_t *replaced = vfs_finddir(new_parent, new_name);
    /* Pin event targets before invalidating. In particular, looking up an
     * absent destination records a negative dentry; it must not survive a
     * successful move (Qt renames its login socket into place this way). */
    vfs_dentry_invalidate(old_parent, old_name);
    vfs_dentry_invalidate(new_parent, new_name);
    vfs_readdir_generation_advance(old_parent);
    vfs_readdir_generation_advance(new_parent);
    int rc = overlay ? overlay_rename_cross(old_parent, old_name, new_parent, new_name)
             : fuse ? fuse_rename_cross(old_parent, old_name, new_parent, new_name)
                    : tmpfs_rename_cross(old_parent, old_name, new_parent, new_name);
    if (!rc) {
      vfs_dir_changed(old_parent);
      vfs_dir_changed(new_parent);
      if (source && (source->flags & FS_TYPE_MASK) == FS_DIRECTORY)
        vfs_node_set_parent(source, new_parent);
    }
    vfs_dentry_invalidate(old_parent, old_name);
    vfs_dentry_invalidate(new_parent, new_name);
    if (!rc) vfs_notify_move(old_parent, old_name, new_parent, new_name, source, replaced);
    if (source) vfs_close(source);
    if (replaced) vfs_close(replaced);
    if (rc != -18)
      return rc;
  }
  return -18; // EXDEV
}

static bool vfs_is_devnode(const vfs_node_t *node) {
  if (!node) return false;
  uint32_t ftype = node->flags & FS_TYPE_MASK;
  return ftype == FS_CHARDEV || ftype == FS_BLOCKDEV;
}

int vfs_chmod(vfs_node_t *node, uint16_t permission) {
  if (vfs_attributes_readonly(node))
    return -30;
  int rc = -1;
  if (node && VFS_OP(node, chmod)) {
    rc = node->ops->chmod(node, permission);
  } else if (vfs_is_devnode(node)) {
    node->mask = permission & 07777;
    rc = 0;
  }
  if (rc == 0)
    vfs_posix_acl_chmod(node, permission);
  return rc;
}

int vfs_chown(vfs_node_t *node, uint32_t uid, uint32_t gid) {
  if (vfs_mount_readonly(node))
    return -30;
  if (node && VFS_OP(node, chown)) {
    return node->ops->chown(node, uid, gid);
  }
  if (vfs_is_devnode(node)) {
    if (uid != UINT32_MAX) node->uid = uid;
    if (gid != UINT32_MAX) node->gid = gid;
    return 0;
  }
  return -1;
}

int vfs_mknod(vfs_node_t *node, char *name, uint16_t permission, uint32_t flags,
              void *device) {
  if (vfs_mount_readonly(node))
    return -30;
  if (strlen(name) > VFS_NAME_MAX)
    return -36; // ENAMETOOLONG
  if ((node->flags & FS_TYPE_MASK) == FS_DIRECTORY && VFS_OP(node, mknod)) {
    vfs_readdir_generation_advance(node);
    int result = node->ops->mknod(node, name, permission, flags, device);
    if (result == 0) {
      vfs_dir_changed(node);
      vfs_dentry_invalidate_created(node, name);
      inotify_notify(node, IN_CREATE, name, 0);
    }
    return result;
  }
  return -1;
}
