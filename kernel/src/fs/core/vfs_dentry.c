#include "vfs_internal.h"

/* Lockless validation of entry against invalidation log records.
 * Returns true if the entry is proven valid up to cur_gen without acquiring locks. */
static inline bool vfs_path_entry_validate_fast(const char *path, uint64_t entry_gen,
                                                uint64_t cur_gen) {
  if (entry_gen == cur_gen)
    return true;
  if (entry_gen > cur_gen || cur_gen - entry_gen > VFS_PATH_INVAL_LOG_SIZE)
    return false;

  for (uint64_t g = entry_gen + 1; g <= cur_gen; g++) {
    vfs_path_inval_record_t *record =
        &vfs_path_inval_log[g % VFS_PATH_INVAL_LOG_SIZE];
    uint64_t r_gen = __atomic_load_n(&record->gen, __ATOMIC_ACQUIRE);
    if (r_gen != g)
      return false;
    size_t name_len = strlen(record->name);
    if (__atomic_load_n(&record->gen, __ATOMIC_ACQUIRE) != g)
      return false;
    if (name_len && vfs_path_component_match(path, record->name, name_len))
      return false;
  }
  return true;
}

vfs_node_t *vfs_path_cache_lookup_fast(vfs_node_t *dir, const char *path,
                                              uint16_t len, uint32_t hash) {
  if (!dir || !path || len >= 256)
    return NULL;

  if (vfs_path_lookup_force_locked || !vfs_rcu_ready())
    return vfs_path_cache_lookup_locked(dir, path);

  vfs_path_cache_bucket_t *bucket =
      &vfs_path_cache[hash & VFS_PATH_CACHE_BUCKET_MASK];

  /* Same seqlock read as the dentry cache, plus the invalidation-generation
   * test: only entries already validated against every recorded invalidation
   * are served locklessly (see vfs_path_entry_validate_locked for the replay
   * rules).  A stale entry falls back to the locked path, which replays the
   * log and re-stamps the generation, so an invalidation costs one locked
   * lookup per cache entry, not a permanent loss of the fast path. */
  vfs_node_t *result = NULL;
  int action = 0; /* 0 = locked fallback, 1 = miss, 3 = node */
  for (uint32_t attempt = 0; attempt < 2 && action == 0; attempt++) {
    uint32_t s1 = __atomic_load_n(&bucket->seq, __ATOMIC_ACQUIRE);
    if (s1 & 1) {
      asm volatile("pause");
      continue;
    }

    bool found = false;
    uint64_t entry_gen = 0;
    vfs_path_cache_entry_t *hit_entry = NULL;
    for (uint32_t i = 0; i < VFS_PATH_CACHE_WAYS; i++) {
      vfs_path_cache_entry_t *entry = &bucket->entries[i];
      if (!__atomic_load_n(&entry->valid, __ATOMIC_RELAXED))
        continue;
      if (__atomic_load_n(&entry->hash, __ATOMIC_RELAXED) != hash)
        continue;
      if (__atomic_load_n(&entry->dir, __ATOMIC_RELAXED) != dir)
        continue;
      uint16_t entry_len = __atomic_load_n(&entry->path_len, __ATOMIC_RELAXED);
      if (entry_len != len)
        continue;
      if (memcmp(entry->path, path, len) != 0)
        continue;
      result = __atomic_load_n(&entry->node, __ATOMIC_RELAXED);
      entry_gen = __atomic_load_n(&entry->gen, __ATOMIC_RELAXED);
      hit_entry = entry;
      found = true;
      break;
    }
    if (__atomic_load_n(&bucket->seq, __ATOMIC_ACQUIRE) != s1)
      continue;
    if (!found) {
      action = 1;
      break;
    }
    uint64_t cur_gen = __atomic_load_n(&vfs_path_inval_gen, __ATOMIC_ACQUIRE);
    if (entry_gen != cur_gen) {
      if (!vfs_path_entry_validate_fast(path, entry_gen, cur_gen))
        break;
      if (hit_entry)
        __atomic_store_n(&hit_entry->gen, cur_gen, __ATOMIC_RELAXED);
    }
    if (result && vfs_node_tryref(result))
      action = 3;
    break; /* entry dropped while scanning: the locked path re-checks */
  }

  if (action == 3)
    return result;
  if (action == 1)
    return NULL;
  return vfs_path_cache_lookup_locked(dir, path);
}

vfs_node_t *vfs_path_cache_lookup(vfs_node_t *dir, const char *path) {
  if (!dir || !path)
    return NULL;

  size_t len_sz = strlen(path);
  if (len_sz >= 256)
    return NULL;

  uint16_t len = (uint16_t)len_sz;
  uint32_t hash = vfs_path_hash(dir, path);
  return vfs_path_cache_lookup_fast(dir, path, len, hash);
}

void vfs_path_cache_insert_fast(vfs_node_t *dir, const char *path,
                                       uint16_t len, uint32_t hash,
                                       vfs_node_t *node) {
  if (!dir || !node || !path || len >= 256 ||
      (dir->flags & FS_DENTRY_NOCACHE) || (node->flags & FS_DENTRY_NOCACHE))
    return;

  uint32_t slot = hash & VFS_PATH_CACHE_BUCKET_MASK;
  vfs_path_cache_bucket_t *bucket = &vfs_path_cache[slot];
  vfs_node_t *evicted_node = NULL;
  vfs_node_t *evicted_dir = NULL;

  spinlock_acquire(&bucket->lock);
  vfs_path_cache_entry_t *entry = NULL;
  for (uint32_t i = 0; i < VFS_PATH_CACHE_WAYS; i++) {
    vfs_path_cache_entry_t *candidate = &bucket->entries[i];
    if (candidate->valid && candidate->hash == hash && candidate->path_len == len &&
        candidate->dir == dir && memcmp(candidate->path, path, len) == 0) {
      spinlock_release(&bucket->lock);
      return;
    }
    if (!candidate->valid && !entry)
      entry = candidate;
  }
  if (!entry) {
    entry = &bucket->entries[bucket->next_victim];
    bucket->next_victim = (bucket->next_victim + 1) % VFS_PATH_CACHE_WAYS;
  }
  if (entry->valid) {
    evicted_node = entry->node;
    evicted_dir = entry->dir;
  }

  vfs_node_ref(dir);
  vfs_node_ref(node);
  __atomic_add_fetch(&bucket->seq, 1, __ATOMIC_RELEASE);
  entry->dir = dir;
  entry->node = node;
  entry->hash = hash;
  entry->path_len = len;
  memcpy(entry->path, path, len);
  entry->path[len] = '\0';
  entry->gen = __atomic_load_n(&vfs_path_inval_gen, __ATOMIC_ACQUIRE);
  entry->valid = true;
  __atomic_add_fetch(&bucket->seq, 1, __ATOMIC_RELEASE);
  spinlock_release(&bucket->lock);

  if (evicted_node)
    vfs_close(evicted_node);
  if (evicted_dir)
    vfs_close(evicted_dir);
}

void vfs_path_cache_insert(vfs_node_t *dir, const char *path, vfs_node_t *node) {
  if (!dir || !node || !path || (node->flags & FS_DENTRY_NOCACHE))
    return;

  size_t len_sz = strlen(path);
  if (len_sz >= 256)
    return;

  uint16_t len = (uint16_t)len_sz;
  uint32_t hash = vfs_path_hash(dir, path);
  vfs_path_cache_insert_fast(dir, path, len, hash, node);
}

/*
 * Invalidate the single dentry bucket that can hold (parent, name).
 *
 * vfs_dentry_insert() hashes on (parent, name) and only ever replaces entries
 * inside that one bucket, so an entry for a given pair can never live anywhere
 * else.  Scanning all VFS_DENTRY_BUCKETS for it is therefore pure waste, and it
 * is waste paid on every create/unlink/rename - thousands of strcmp() calls
 * against whole name buffers with IRQs masked per bucket.
 */
static void vfs_dentry_bucket_invalidate(vfs_node_t *parent, const char *name) {
  if (!parent || !name)
    return;

  size_t len_sz = strlen(name);
  if (len_sz > VFS_NAME_MAX)
    return;

  uint16_t len = (uint16_t)len_sz;
  uint64_t name_prefix = 0;
  uint32_t comp_hash = vfs_component_hash(name, NULL, &name_prefix);
  uint32_t hash = vfs_dentry_hash_combine(parent, comp_hash);
  uint32_t slot = hash & VFS_DENTRY_BUCKET_MASK;
  vfs_dentry_cache_bucket_t *bucket = &vfs_dentry_cache[slot];
  vfs_node_t *released[VFS_DENTRY_WAYS];
  vfs_node_t *released_parents[VFS_DENTRY_WAYS];
  uint32_t released_count = 0;

  spinlock_acquire(&bucket->lock);
  __atomic_add_fetch(&bucket->seq, 1, __ATOMIC_RELEASE);
  for (uint32_t i = 0; i < VFS_DENTRY_WAYS; i++) {
    vfs_dentry_cache_entry_t *entry = &bucket->entries[i];
    if (entry->valid && entry->hash == hash && entry->comp_hash == comp_hash &&
        entry->name_len == len && entry->name_prefix == name_prefix) {
      bool parent_match = (entry->parent == parent);
      if (!parent_match && parent->inode) {
        parent_match = (entry->parent_inode == parent->inode &&
                        entry->parent_device == parent->device);
      }
      if (parent_match && (len <= 8 || memcmp(entry->name + 8, name + 8, len - 8) == 0)) {
        released[released_count] = entry->child;
        released_parents[released_count++] = entry->parent;
        entry->valid = false;
        entry->parent = NULL;
        entry->parent_inode = 0;
        entry->parent_device = NULL;
        entry->child = NULL;
        entry->hash = 0;
        entry->comp_hash = 0;
        entry->name_prefix = 0;
        entry->name_len = 0;
        entry->last_used = 0;
        entry->name[0] = '\0';
      }
    }
  }
  __atomic_add_fetch(&bucket->seq, 1, __ATOMIC_RELEASE);
  spinlock_release(&bucket->lock);

  for (uint32_t i = 0; i < released_count; i++) {
    if (released[i])
      vfs_close(released[i]);
    vfs_close(released_parents[i]);
  }
}

/* Drop the exact (dir, path) fast-path resolution, if present. */
void vfs_path_cache_drop(vfs_node_t *dir, const char *path) {
  size_t len_sz = strlen(path);
  if (len_sz >= 256)
    return;

  uint16_t len = (uint16_t)len_sz;
  uint32_t hash = vfs_path_hash(dir, path);
  uint32_t slot = hash & VFS_PATH_CACHE_BUCKET_MASK;
  vfs_path_cache_bucket_t *bucket = &vfs_path_cache[slot];
  vfs_node_t *rel_node[VFS_PATH_CACHE_WAYS];
  vfs_node_t *rel_dir[VFS_PATH_CACHE_WAYS];
  uint32_t count = 0;

  spinlock_acquire(&bucket->lock);
  __atomic_add_fetch(&bucket->seq, 1, __ATOMIC_RELEASE);
  for (uint32_t i = 0; i < VFS_PATH_CACHE_WAYS; i++) {
    vfs_path_cache_entry_t *entry = &bucket->entries[i];
    if (entry->valid && entry->hash == hash && entry->path_len == len &&
        entry->dir == dir && memcmp(entry->path, path, len) == 0) {
      rel_node[count] = entry->node;
      rel_dir[count++] = entry->dir;
      entry->valid = false;
      entry->dir = NULL;
      entry->node = NULL;
      entry->hash = 0;
      entry->path_len = 0;
      entry->path[0] = '\0';
    }
  }
  __atomic_add_fetch(&bucket->seq, 1, __ATOMIC_RELEASE);
  spinlock_release(&bucket->lock);

  for (uint32_t i = 0; i < count; i++) {
    vfs_close(rel_node[i]);
    vfs_close(rel_dir[i]);
  }
}

void vfs_path_cache_invalidate(void) {
  for (uint32_t b = 0; b < VFS_PATH_CACHE_BUCKETS; b++) {
    vfs_node_t *rel_node[VFS_PATH_CACHE_WAYS];
    vfs_node_t *rel_dir[VFS_PATH_CACHE_WAYS];
    uint32_t count = 0;
    vfs_path_cache_bucket_t *bucket = &vfs_path_cache[b];

    spinlock_acquire(&bucket->lock);
    __atomic_add_fetch(&bucket->seq, 1, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < VFS_PATH_CACHE_WAYS; i++) {
      vfs_path_cache_entry_t *entry = &bucket->entries[i];
      if (entry->valid) {
        rel_node[count] = entry->node;
        rel_dir[count++] = entry->dir;
        entry->valid = false;
        entry->dir = NULL;
        entry->node = NULL;
        entry->hash = 0;
        entry->path_len = 0;
        entry->path[0] = '\0';
      }
    }
    __atomic_add_fetch(&bucket->seq, 1, __ATOMIC_RELEASE);
    spinlock_release(&bucket->lock);

    for (uint32_t i = 0; i < count; i++) {
      vfs_close(rel_node[i]);
      vfs_close(rel_dir[i]);
    }
  }
}

/*
 * The invalidation scan this cache used before the generation log existed.
 * Unlink/rmdir/rename no longer use it: every removal now only appends to
 * vfs_path_inval_log.  It is kept so `vfs_bench=1` can measure the old and
 * new forms back to back on the same working set, the way serial_bench
 * contrasts the old tick policy with the new one.  Do not call it on the
 * live path: it walks all 1024 buckets and runs strstr() per entry.
 */
void vfs_path_cache_invalidate_name_scan(vfs_node_t *parent,
                                                const char *name) {
  if (!name || name[0] == '\0')
    return;

  size_t nlen = strlen(name);
  if (nlen >= 256)
    return;

  for (uint32_t b = 0; b < VFS_PATH_CACHE_BUCKETS; b++) {
    vfs_node_t *rel_node[VFS_PATH_CACHE_WAYS];
    vfs_node_t *rel_dir[VFS_PATH_CACHE_WAYS];
    uint32_t count = 0;
    vfs_path_cache_bucket_t *bucket = &vfs_path_cache[b];

    spinlock_acquire(&bucket->lock);
    for (uint32_t i = 0; i < VFS_PATH_CACHE_WAYS; i++) {
      vfs_path_cache_entry_t *entry = &bucket->entries[i];
      if (!entry->valid)
        continue;

      bool match = false;
      if (entry->dir == parent && entry->path_len == nlen &&
          memcmp(entry->path, name, nlen) == 0) {
        match = true;
      } else if (vfs_path_component_match(entry->path, name, nlen)) {
        match = true;
      }

      if (match) {
        rel_node[count] = entry->node;
        rel_dir[count++] = entry->dir;
        entry->valid = false;
        entry->dir = NULL;
        entry->node = NULL;
        entry->hash = 0;
        entry->path_len = 0;
        entry->path[0] = '\0';
      }
    }
    spinlock_release(&bucket->lock);

    for (uint32_t i = 0; i < count; i++) {
      vfs_close(rel_node[i]);
      vfs_close(rel_dir[i]);
    }
  }
}

void vfs_dentry_invalidate(vfs_node_t *parent, const char *name) {
  /* With a concrete parent and name, the dentry cache needs only the single
   * bucket holding (parent, name). The path cache gets a log record so all
   * aliases (absolute paths, subpaths) fail closed on next lookup, plus an
   * O(1) exact drop of (parent, name) so unlinked single-component temp
   * files (openat/fchmodat via dirfd) release their pinned node+pages
   * immediately instead of lingering until eviction. A NULL argument means
   * "everything", which genuinely does need the full table scan. */
  if (parent && name) {
    if (vfs_path_invalidation_force_scan)
      vfs_path_cache_invalidate_name_scan(parent, name);
    else {
      vfs_path_invalidate_record(name);
      vfs_path_cache_drop(parent, name);
    }
    vfs_dentry_bucket_invalidate(parent, name);
    return;
  }

  vfs_path_cache_invalidate();
  vfs_exec_profile_invalidate();
  elf_meta_invalidate();

  for (uint32_t b = 0; b < VFS_DENTRY_BUCKETS; b++) {
    vfs_node_t *released[VFS_DENTRY_WAYS];
    vfs_node_t *released_parents[VFS_DENTRY_WAYS];
    uint32_t released_count = 0;
    vfs_dentry_cache_bucket_t *bucket = &vfs_dentry_cache[b];

    spinlock_acquire(&bucket->lock);
    __atomic_add_fetch(&bucket->seq, 1, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < VFS_DENTRY_WAYS; i++) {
      vfs_dentry_cache_entry_t *entry = &bucket->entries[i];
      bool parent_match = (!parent || entry->parent == parent);
      if (!parent_match && parent && parent->inode) {
        parent_match = (entry->parent_inode == parent->inode &&
                        entry->parent_device == parent->device);
      }
      if (entry->valid && parent_match &&
          (!name || strcmp(entry->name, name) == 0)) {
        released[released_count] = entry->child;
        released_parents[released_count++] = entry->parent;
        entry->valid = false;
        entry->parent = NULL;
        entry->parent_inode = 0;
        entry->parent_device = NULL;
        entry->child = NULL;
        entry->hash = 0;
        entry->comp_hash = 0;
        entry->name_prefix = 0;
        entry->name_len = 0;
        entry->last_used = 0;
        entry->name[0] = '\0';
      }
    }
    __atomic_add_fetch(&bucket->seq, 1, __ATOMIC_RELEASE);
    spinlock_release(&bucket->lock);

    for (uint32_t i = 0; i < released_count; i++) {
      if (released[i])
        vfs_close(released[i]);
      vfs_close(released_parents[i]);
    }
  }
}

/*
 * Invalidate after a name was *created* (create/mkdir/mknod/symlink returned
 * success).
 *
 * Every filesystem in this kernel rejects these operations when the name is
 * already taken, so a successful create cannot turn an existing successful
 * resolution stale: the path cache stores only successful resolutions, and a
 * cached resolution of this very name would have made the create fail.  What
 * does have to go is the negative dentry recorded for (parent, name) by the
 * lookup that proved the name was free - otherwise the new file stays invisible
 * until that entry is evicted.
 *
 * This matters because creating a file used to throw away the entire path
 * cache and re-scan all 4096 dentry buckets, which erased the "fast open" win
 * for every binary and shared library in the session.  Removals (unlink/rmdir/
 * rename) keep the conservative full invalidation: a removed name really can
 * invalidate resolutions anchored at any of its ancestor directories.
 */
static bool vfs_dentry_node_matches(const vfs_node_t *n,
                                    const vfs_node_t *target) {
  return n && target &&
         (n == target ||
          (target->inode && n->inode == target->inode &&
           n->device == target->device && n->mount_id == target->mount_id));
}

/*
 * Mount/unmount-scoped dentry invalidation.
 *
 * Wiping the entire dentry cache on every mount/unmount drops the cache's
 * references to unrelated rootfs binaries and shared libraries, forcing
 * last-close page-cache drops when processes exit and hundreds of redundant
 * disk reads when the next process starts.  The path cache, exec profile, and
 * ELF metadata cache are still invalidated globally because multi-component
 * path strings can cross the affected mountpoint without naming it directly.
 */
void vfs_dentry_invalidate_mount(vfs_node_t *mountpoint,
                                        vfs_node_t *old_target,
                                        vfs_node_t *root, uint64_t mount_id,
                                        const vfs_node_t *saved) {
  if ((!mountpoint && !root && !mount_id) || mountpoint == fs_root ||
      root == fs_root) {
    vfs_dentry_invalidate(NULL, NULL);
    return;
  }

  vfs_path_cache_invalidate();
  vfs_exec_profile_invalidate();
  elf_meta_invalidate();

  for (uint32_t b = 0; b < VFS_DENTRY_BUCKETS; b++) {
    vfs_node_t *released[VFS_DENTRY_WAYS];
    vfs_node_t *released_parents[VFS_DENTRY_WAYS];
    uint32_t released_count = 0;
    vfs_dentry_cache_bucket_t *bucket = &vfs_dentry_cache[b];

    spinlock_acquire(&bucket->lock);
    __atomic_add_fetch(&bucket->seq, 1, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < VFS_DENTRY_WAYS; i++) {
      vfs_dentry_cache_entry_t *entry = &bucket->entries[i];
      if (!entry->valid)
        continue;
      bool match = false;
      if (mountpoint) {
        if (vfs_dentry_node_matches(entry->parent, mountpoint) ||
            vfs_dentry_node_matches(entry->child, mountpoint) ||
            (mountpoint->inode && entry->parent_inode == mountpoint->inode &&
             entry->parent_device == mountpoint->device))
          match = true;
      }
      if (!match && old_target) {
        if (vfs_dentry_node_matches(entry->parent, old_target) ||
            vfs_dentry_node_matches(entry->child, old_target))
          match = true;
      }
      if (!match && root) {
        if (vfs_dentry_node_matches(entry->parent, root) ||
            vfs_dentry_node_matches(entry->child, root))
          match = true;
      }
      if (!match && mount_id) {
        if ((entry->parent && entry->parent->mount_id == mount_id) ||
            (entry->child && entry->child->mount_id == mount_id))
          match = true;
      }
      if (!match && saved) {
        if (vfs_dentry_node_matches(entry->parent, saved) ||
            vfs_dentry_node_matches(entry->child, saved))
          match = true;
      }
      if (match) {
        released[released_count] = entry->child;
        released_parents[released_count++] = entry->parent;
        entry->valid = false;
        entry->parent = NULL;
        entry->parent_inode = 0;
        entry->parent_device = NULL;
        entry->child = NULL;
        entry->hash = 0;
        entry->comp_hash = 0;
        entry->name_prefix = 0;
        entry->name_len = 0;
        entry->last_used = 0;
        entry->name[0] = '\0';
      }
    }
    __atomic_add_fetch(&bucket->seq, 1, __ATOMIC_RELEASE);
    spinlock_release(&bucket->lock);

    for (uint32_t i = 0; i < released_count; i++) {
      if (released[i])
        vfs_close(released[i]);
      vfs_close(released_parents[i]);
    }
  }
}

void vfs_dentry_invalidate_created(vfs_node_t *parent, const char *name) {
  if (!parent || !name) {
    vfs_dentry_invalidate(parent, name);
    return;
  }

  vfs_dentry_bucket_invalidate(parent, name);
  vfs_path_cache_drop(parent, name);
}

uint64_t vfs_size(vfs_node_t *node) {
  node = vfs_backing_node(node);
  return node ? (node->io64 ? node->io64->size(node) : node->length) : 0;
}

uint32_t vfs_read(vfs_node_t *node, uint64_t offset, uint32_t size,
                  uint8_t *buffer) {
  if (!node)
    return 0;

  vfs_node_t *backing = node->view_backing ? vfs_backing_node(node) : node;
  if (backing->io64 && backing->io64->read) {
    uint64_t pc_limit = backing->io64->size(backing) > UINT32_MAX
                            ? 0xFFFFF000ULL
                            : (uint64_t)UINT32_MAX + 1ULL;
    if ((backing->flags & FS_PAGE_CACHE) && offset < pc_limit) {
      if (size <= pc_limit - offset)
        return vfs_cache_read(backing, (uint32_t)offset, size, buffer);
      uint32_t head = (uint32_t)(pc_limit - offset);
      uint32_t got = vfs_cache_read(backing, (uint32_t)offset, head, buffer);
      if (got < head)
        return got;
      uint32_t tail = backing->io64->read(backing, pc_limit, size - head,
                                          buffer + head);
      if ((int32_t)tail < 0)
        return got;
      return got + tail;
    }
    return backing->io64->read(backing, offset, size, buffer);
  }

  /* Files without io64 are at most 4 GiB - 1 long, and everything below takes
   * a 32-bit offset: a larger one would wrap to the start of the file. */
  if ((backing->flags & FS_PAGE_CACHE) && offset > UINT32_MAX)
    return 0;

  if ((node->flags & (FS_TYPE_MASK | FS_PAGE_CACHE)) ==
      (FS_FILE | FS_PAGE_CACHE))
    return vfs_cache_read(node, offset, size, buffer);

  if (node->read) {
    return node->read(node, offset, size, buffer);
  }
  return 0;
}

/* O_NONBLOCK lives in node->flags, where drivers test it. A mount-namespace
 * view forwards read/write to its backing node, so the flag must be set
 * there as well: a sandboxed systemd-logind opens /dev/input/event* with
 * O_NONBLOCK through such a view, and the evdev instance behind it blocked
 * libinput's drain read in the compositor it handed the fd to. */
void vfs_node_set_nonblock(vfs_node_t *node, bool nonblock) {
  if (!node)
    return;
  for (vfs_node_t *n = node; n; n = n->view_backing) {
    if (nonblock)
      __atomic_or_fetch(&n->flags, FS_NONBLOCK, __ATOMIC_RELAXED);
    else
      __atomic_and_fetch(&n->flags, ~(uint32_t)FS_NONBLOCK, __ATOMIC_RELAXED);
    if (n->view_backing == n)
      break;
  }
}

uint32_t vfs_write(vfs_node_t *node, uint64_t offset, uint32_t size,
                   uint8_t *buffer) {
  if (!node)
    return (uint32_t)-9; // EBADF

  if (size == 0)
    return 0;
  if (vfs_mount_readonly(node))
    return (uint32_t)-30; // EROFS

  struct thread *t = sched_get_current();
  if (t && t->euid != 0 && (node->mask & 06000))
    vfs_chmod(node, (uint16_t)(node->mask & ~06000));

  if ((node->flags & FS_TYPE_MASK) == FS_DIRECTORY)
    return (uint32_t)-21; // EISDIR

  vfs_node_t *backing = node->view_backing ? vfs_backing_node(node) : node;
  if (backing->io64 && backing->io64->write)
    return backing->io64->write(backing, offset, size, buffer);

  /* See vfs_read(): wrapping here would overwrite the start of the file. */
  if (backing->flags & FS_PAGE_CACHE) {
    if (offset >= UINT32_MAX)
      return (uint32_t)-27; // EFBIG
    if (size > UINT32_MAX - offset)
      size = (uint32_t)(UINT32_MAX - offset);
  }

  if (node->write) {
    bool cached = node->flags & FS_PAGE_CACHE;
    uint64_t token = cached ? vfs_cache_write_begin(node) : 0;
    uint32_t written = node->write(node, offset, size, buffer);
    bool ok = written && written <= size;
    if (ok && (cached || node->mmap_shared_only))
      vfs_cache_update_or_invalidate(node, offset, written, buffer);
    if (cached)
      vfs_cache_write_end(node, token, offset, ok ? written : 0, buffer);
    return written;
  }
  if (node->flags & FS_DENTRY_NOCACHE) {
    sysdiag_record_missing_fs_node(node->name, t, -30 /* -EROFS */, "write");
  }
  return (uint32_t)-9; // EBADF: node has no write operation
}

/* Keep namespace read-only policy and normal write/cache processing in effect.
 * An append callback must call vfs_write after choosing its protected EOF. */
uint32_t vfs_append(vfs_node_t *node, uint32_t size, uint8_t *buffer,
                    uint64_t *end_offset) {
  if (!node || !end_offset)
    return (uint32_t)-9;
  if (!size)
    return 0;
  if (vfs_mount_readonly(node))
    return (uint32_t)-30;
  if (node->view_backing) {
    uint32_t written = vfs_append(node->view_backing, size, buffer, end_offset);
    node->length = node->view_backing->length;
    return written;
  }
  if (node->io64 && node->io64->append)
    return node->io64->append(node, size, buffer, end_offset);
  if (VFS_OP(node, append)) {
    uint32_t end = 0;
    uint32_t written = node->ops->append(node, size, buffer, &end);
    if (written && written <= size)
      *end_offset = end;
    return written;
  }

  uint32_t offset = node->length;
  if (size > UINT32_MAX - offset)
    return (uint32_t)-27;
  uint32_t written = vfs_write(node, offset, size, buffer);
  if (written && written <= size)
    *end_offset = offset + written;
  return written;
}

void vfs_open(vfs_node_t *node) {
  if (!node || node == (vfs_node_t *)-1)
    return;
  vfs_node_ref(node);
  if (node->open) {
    node->open(node);
  }
}
