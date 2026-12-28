#include "vfs_internal.h"

#define PHYS_TO_VIRT(p) ((void *)((uint64_t)(p) + pmm_get_hhdm_offset()))

vfs_node_t *fs_root = 0;

bool vfs_in_group(uint32_t gid) {
  struct thread *t = sched_get_current();
  if (!t) return gid == 0;
  if (t->fsgid == gid || t->egid == gid || t->gid == gid) return true;
  for (uint32_t i = 0; i < t->supplementary_group_count; i++)
    if (t->supplementary_groups[i] == gid) return true;
  return false;
}

bool vfs_access(vfs_node_t *node, uint32_t requested) {
  if (!node) return false;
  if ((requested & 1) && (node->flags & FS_TYPE_MASK) != FS_DIRECTORY &&
      (vfs_mount_flags(node) & 8)) return false;
  /* Fast path: every class grants `requested` (common for 0755/0777 dirs on
   * a path walk). No thread lookup, no supplementary-group loop. Skip when
   * xattrs exist so an extended ACL can also restrict a named user. */
  vfs_node_t *backing = vfs_backing_node(node);
  uint32_t o = (node->mask >> 6) & 7;
  uint32_t g = (node->mask >> 3) & 7;
  uint32_t u = node->mask & 7;
  if ((!backing || !__atomic_load_n(&backing->xattrs, __ATOMIC_ACQUIRE)) &&
      ((o & requested) == requested) && ((g & requested) == requested) &&
      ((u & requested) == requested)) {
    if ((requested & 1) && !(node->mask & 0111) &&
        (node->flags & FS_TYPE_MASK) != FS_DIRECTORY) return false;
    return true;
  }
  struct thread *t = sched_get_current();
  if (!t || capability_has(t, CAP_DAC_OVERRIDE) ||
      (!(requested & 2) && capability_has(t, CAP_DAC_READ_SEARCH))) {
    if ((requested & 1) && !(node->mask & 0111) &&
        (node->flags & FS_TYPE_MASK) != FS_DIRECTORY) return false;
    return true;
  }
  int acl = vfs_posix_acl_check(node, t->fsuid, requested);
  if (acl >= 0)
    return acl != 0;
  uint32_t bits = node->mask & 7;
  if (t->fsuid == node->uid) bits = (node->mask >> 6) & 7;
  else if (vfs_in_group(node->gid)) bits = (node->mask >> 3) & 7;
  return (bits & requested) == requested;
}

bool vfs_may_remove(vfs_node_t *parent, vfs_node_t *target) {
  struct thread *t = sched_get_current();
  if (!t || capability_has(t, CAP_FOWNER)) return true;
  if (!vfs_access(parent, 3)) return false;
  if ((parent->mask & 01000) && t->fsuid != parent->uid &&
      (!target || t->fsuid != target->uid)) return false;
  return true;
}

vfs_mount_entry_t *vfs_mount_list = NULL;
spinlock_t vfs_mount_lock = SPINLOCK_INIT;
static uint64_t vfs_mount_ino_mask = 0;

static inline uint64_t vfs_mount_hash_bit(uint64_t inode, const void *device) {
  uint64_t h = (inode * 0x9e3779b97f4a7c15ULL) ^
               ((uint64_t)(uintptr_t)device * 0xbf58476d1ce4e5b9ULL);
  return 1ULL << ((h ^ (h >> 32)) & 63u);
}

/* Must be called with vfs_mount_lock held after mutating vfs_mount_list. */
void vfs_mount_mask_recompute(void) {
  uint64_t mask = 0;
  for (vfs_mount_entry_t *m = vfs_mount_list; m; m = m->next) {
    if (!m->mountpoint)
      continue;
    const vfs_node_t *id = m->saved ? m->saved : m->mountpoint;
    mask |= vfs_mount_hash_bit(id->inode, id->device);
  }
  __atomic_store_n(&vfs_mount_ino_mask, mask, __ATOMIC_RELEASE);
}

/* Pin the selected root under the mount lock before detach can drop it. */
vfs_node_t *vfs_follow_mount(vfs_node_t *node) {
  uint64_t mask = __atomic_load_n(&vfs_mount_ino_mask, __ATOMIC_ACQUIRE);
  if (!(mask & vfs_mount_hash_bit(node->inode, node->device)))
    return NULL;

  vfs_node_t *result = NULL;
  spinlock_acquire(&vfs_mount_lock);
  for (vfs_mount_entry_t *m = vfs_mount_list; m; m = m->next) {
    /* An in-place mount overwrites the mountpoint node's identity with the
     * mounted root's, so match fresh lookups of the covered directory
     * against the pre-mount snapshot. */
    const vfs_node_t *id = m->saved ? m->saved : m->mountpoint;
    if (m->mountpoint && id->inode == node->inode && id->device == node->device &&
        m->target != node) {
      if (vfs_node_tryref(m->target)) result = m->target;
      break;
    }
  }
  spinlock_release(&vfs_mount_lock);
  return result;
}

void vfs_mount_changed(uint32_t namespace_id) {
  if (procfs_notify_mountinfo)
    procfs_notify_mountinfo(namespace_id);
}
_Static_assert((VFS_DENTRY_BUCKETS & (VFS_DENTRY_BUCKETS - 1)) == 0,
               "VFS_DENTRY_BUCKETS must be a power of two");

vfs_dentry_cache_bucket_t vfs_dentry_cache[VFS_DENTRY_BUCKETS];

/* Pin each distinct file node a bucket's entries reference. The caller holds
 * bucket->lock; every returned node carries a reference the caller must drop
 * with vfs_close(). */
static uint32_t vfs_dentry_pin_bucket_files(vfs_dentry_cache_bucket_t *bucket,
                                            vfs_node_t *nodes[VFS_DENTRY_WAYS]) {
  uint32_t count = 0;
  for (uint32_t i = 0; i < VFS_DENTRY_WAYS; i++) {
    vfs_node_t *node = bucket->entries[i].child;
    if (!bucket->entries[i].valid || !node ||
        (node->flags & FS_TYPE_MASK) != FS_FILE)
      continue;
    bool duplicate = false;
    for (uint32_t j = 0; j < count; j++)
      if (nodes[j] == node) duplicate = true;
    if (!duplicate && vfs_node_tryref(node))
      nodes[count++] = node;
  }
  return count;
}

/* Find cold cache pages beyond the allocating process's mapped files. Cache
 * entries already own the child references; pin under their bucket lock and
 * reclaim outside it. Never wait for a bucket held by the OOM caller. */
size_t vfs_dentry_reclaim_pages(size_t target) {
  static uint32_t cursor, active;
  if (!target || __atomic_exchange_n(&active, 1, __ATOMIC_ACQUIRE))
    return 0;
  size_t reclaimed = 0;
  for (uint32_t scanned = 0;
       scanned < VFS_DENTRY_BUCKETS && reclaimed < target; scanned++) {
    uint32_t slot = __atomic_fetch_add(&cursor, 1, __ATOMIC_RELAXED) &
                    VFS_DENTRY_BUCKET_MASK;
    vfs_dentry_cache_bucket_t *bucket = &vfs_dentry_cache[slot];
    if (!spinlock_try_acquire(&bucket->lock))
      continue;
    vfs_node_t *nodes[VFS_DENTRY_WAYS];
    uint32_t count = vfs_dentry_pin_bucket_files(bucket, nodes);
    spinlock_release(&bucket->lock);
    for (uint32_t i = 0; i < count; i++) {
      if (reclaimed < target)
        reclaimed += vfs_cache_reclaim(nodes[i], target - reclaimed);
      vfs_close(nodes[i]);
    }
  }
  __atomic_store_n(&active, 0, __ATOMIC_RELEASE);
  return reclaimed;
}

/* Write back every file the dentry cache keeps alive. An entry holds a
 * reference on its child, so a file that was closed, or dirtied through a
 * shared mapping and then unmapped, never reaches the last-close sync while
 * its entry is resident. Those dirty pages then stayed resident, and reclaim
 * skips dirty pages, until the entry aged out. Runs in thread context only:
 * it does file I/O. */
void vfs_dentry_sync_all(void) {
  for (uint32_t slot = 0; slot < VFS_DENTRY_BUCKETS; slot++) {
    vfs_dentry_cache_bucket_t *bucket = &vfs_dentry_cache[slot];
    vfs_node_t *nodes[VFS_DENTRY_WAYS];
    spinlock_acquire(&bucket->lock);
    uint32_t count = vfs_dentry_pin_bucket_files(bucket, nodes);
    spinlock_release(&bucket->lock);
    for (uint32_t i = 0; i < count; i++) {
      vfs_cache_sync(nodes[i]);
      vfs_close(nodes[i]);
    }
  }
}

static uint32_t vfs_dentry_hash(vfs_node_t *parent, const char *name) {
  uint16_t len = 0;
  uint64_t prefix = 0;
  uint32_t comp_hash = vfs_component_hash(name, &len, &prefix);
  return vfs_dentry_hash_combine(parent, comp_hash);
}

/* Bench-only switch: when set, lookups take the pre-RCU locked path so
 * `vfs_bench=1` can run the old and new forms of the same lookup back to
 * back.  Never set outside the benchmark. */
bool vfs_dentry_lookup_force_locked;

vfs_node_t *vfs_dentry_lookup_fast_locked(vfs_node_t *parent, const char *name,
                                                 uint16_t len, uint32_t hash,
                                                 uint32_t comp_hash, uint64_t name_prefix,
                                                 bool raw, bool *negative) {
  *negative = false;
  if (!parent || !name || (parent->flags & FS_DENTRY_NOCACHE) || len > VFS_NAME_MAX)
    return NULL;

  uint32_t slot = hash & VFS_DENTRY_BUCKET_MASK;
  vfs_dentry_cache_bucket_t *bucket = &vfs_dentry_cache[slot];

  spinlock_acquire(&bucket->lock);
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
        if (raw && entry->followed)
          break;
        vfs_node_t *child = entry->child;
        entry->last_used = bucket->lru_seq;
        if (child)
          vfs_node_ref(child);
        else
          *negative = true;
        spinlock_release(&bucket->lock);
        return child;
      }
    }
  }
  spinlock_release(&bucket->lock);
  return NULL;
}

vfs_node_t *vfs_dentry_lookup_fast(vfs_node_t *parent, const char *name,
                                          uint16_t len, uint32_t hash,
                                          uint32_t comp_hash, uint64_t name_prefix,
                                          bool *negative) {
  *negative = false;
  if (!parent || !name || (parent->flags & FS_DENTRY_NOCACHE) || len > VFS_NAME_MAX)
    return NULL;

  if (vfs_dentry_lookup_force_locked || !vfs_rcu_ready())
    return vfs_dentry_lookup_fast_locked(parent, name, len, hash, comp_hash, name_prefix, false, negative);

  vfs_dentry_cache_bucket_t *bucket =
      &vfs_dentry_cache[hash & VFS_DENTRY_BUCKET_MASK];

  vfs_node_t *result = NULL;
  int action = 0; /* 0 = locked fallback, 1 = miss, 2 = negative, 3 = node */
  vfs_dentry_cache_entry_t *hit_entry = NULL;
  for (uint32_t attempt = 0; attempt < 2 && action == 0; attempt++) {
    uint32_t s1 = __atomic_load_n(&bucket->seq, __ATOMIC_ACQUIRE);
    if (s1 & 1) {
      asm volatile("pause");
      continue; /* writer in flight: retry once before locked fallback */
    }

    uint32_t state = 0; /* 0 miss, 1 positive, 2 negative */
    for (uint32_t i = 0; i < VFS_DENTRY_WAYS; i++) {
      vfs_dentry_cache_entry_t *entry = &bucket->entries[i];
      if (!__atomic_load_n(&entry->valid, __ATOMIC_RELAXED))
        continue;
      if (__atomic_load_n(&entry->hash, __ATOMIC_RELAXED) != hash)
        continue;
      if (__atomic_load_n(&entry->comp_hash, __ATOMIC_RELAXED) != comp_hash)
        continue;

      vfs_node_t *eparent = __atomic_load_n(&entry->parent, __ATOMIC_RELAXED);
      bool parent_match = (eparent == parent);
      if (!parent_match && parent->inode) {
        parent_match = (__atomic_load_n(&entry->parent_inode, __ATOMIC_RELAXED) == parent->inode &&
                        __atomic_load_n(&entry->parent_device, __ATOMIC_RELAXED) == parent->device);
      }
      if (!parent_match)
        continue;

      if (__atomic_load_n(&entry->name_len, __ATOMIC_RELAXED) != len)
        continue;
      if (__atomic_load_n(&entry->name_prefix, __ATOMIC_RELAXED) != name_prefix)
        continue;
      if (len > 8 && memcmp(entry->name + 8, name + 8, len - 8) != 0)
        continue;

      result = __atomic_load_n(&entry->child, __ATOMIC_RELAXED);
      hit_entry = entry;
      state = result ? 1u : 2u;
      break;
    }
    if (__atomic_load_n(&bucket->seq, __ATOMIC_ACQUIRE) != s1)
      continue; /* crossed a writer: retry once, then fall back under the lock */
    if (state == 0)
      action = 1;
    else if (state == 2) {
      if (hit_entry) {
        uint32_t cur_lru = __atomic_load_n(&bucket->lru_seq, __ATOMIC_RELAXED);
        uint32_t last = __atomic_load_n(&hit_entry->last_used, __ATOMIC_RELAXED);
        if ((uint32_t)(cur_lru - last) >= 64u)
          __atomic_store_n(&hit_entry->last_used, cur_lru, __ATOMIC_RELAXED);
      }
      action = 2;
    } else if (vfs_node_tryref(result)) {
      if (hit_entry) {
        uint32_t cur_lru = __atomic_load_n(&bucket->lru_seq, __ATOMIC_RELAXED);
        uint32_t last = __atomic_load_n(&hit_entry->last_used, __ATOMIC_RELAXED);
        if ((uint32_t)(cur_lru - last) >= 64u)
          __atomic_store_n(&hit_entry->last_used, cur_lru, __ATOMIC_RELAXED);
      }
      action = 3;
    }
  }

  if (action == 3)
    return result;
  if (action == 1)
    return NULL;
  if (action == 2) {
    *negative = true;
    return NULL;
  }
  return vfs_dentry_lookup_fast_locked(parent, name, len, hash, comp_hash, name_prefix, false, negative);
}

/* Returns the node already cached for (parent, name) with a reference, when
 * another lookup inserted a different positive node first; NULL otherwise. */
vfs_node_t *vfs_dentry_insert_fast(vfs_node_t *parent, const char *name,
                                   uint16_t len, uint32_t hash, uint32_t comp_hash,
                                   uint64_t name_prefix, vfs_node_t *child,
                                   bool followed, uint32_t seen) {
  if (!parent || !name || len > VFS_NAME_MAX || (parent->flags & FS_DENTRY_NOCACHE))
    return NULL;

  uint32_t slot = hash & VFS_DENTRY_BUCKET_MASK;
  vfs_dentry_cache_bucket_t *bucket = &vfs_dentry_cache[slot];
  vfs_node_t *evicted = NULL;
  vfs_node_t *evicted_parent = NULL;

  spinlock_acquire(&bucket->lock);
  vfs_dentry_cache_entry_t *entry = NULL;
  uint32_t oldest_seq = UINT32_MAX;
  uint32_t victim_idx = 0;

  for (uint32_t i = 0; i < VFS_DENTRY_WAYS; i++) {
    vfs_dentry_cache_entry_t *candidate = &bucket->entries[i];
    if (candidate->valid) {
      if (candidate->hash == hash && candidate->comp_hash == comp_hash &&
          candidate->name_len == len && candidate->name_prefix == name_prefix) {
        bool parent_match = (candidate->parent == parent);
        if (!parent_match && parent->inode) {
          parent_match = (candidate->parent_inode == parent->inode &&
                          candidate->parent_device == parent->device);
        }
        if (parent_match && (len <= 8 || memcmp(candidate->name + 8, name + 8, len - 8) == 0)) {
          vfs_node_t *winner = NULL;
          if (child && candidate->child && candidate->child != child) {
            winner = candidate->child;
            vfs_node_ref(winner);
          }
          candidate->last_used = ++bucket->lru_seq;
          spinlock_release(&bucket->lock);
          return winner;
        }
      }
      if (candidate->last_used < oldest_seq) {
        oldest_seq = candidate->last_used;
        victim_idx = i;
      }
    } else if (!entry) {
      entry = candidate;
    }
  }

  if (bucket->seq != seen) {
    spinlock_release(&bucket->lock);
    return NULL;
  }

  /* True O(1) LRU eviction */
  if (!entry) {
    entry = &bucket->entries[victim_idx];
  }
  if (entry->valid) {
    evicted = entry->child;
    evicted_parent = entry->parent;
  }
  vfs_node_ref(parent);
  if (child)
    vfs_node_ref(child);

  __atomic_add_fetch(&bucket->seq, 1, __ATOMIC_RELEASE);
  entry->parent = parent;
  entry->parent_inode = parent->inode;
  entry->parent_device = parent->device;
  entry->child = child;
  entry->followed = followed;
  entry->hash = hash;
  entry->comp_hash = comp_hash;
  entry->name_len = len;
  entry->name_prefix = name_prefix;
  entry->last_used = ++bucket->lru_seq;
  memcpy(entry->name, name, len);
  entry->name[len] = '\0';
  entry->valid = true;
  __atomic_add_fetch(&bucket->seq, 1, __ATOMIC_RELEASE);

  spinlock_release(&bucket->lock);

  if (evicted)
    vfs_close(evicted);
  if (evicted_parent)
    vfs_close(evicted_parent);
  return NULL;
}
_Static_assert((VFS_PATH_CACHE_BUCKETS & (VFS_PATH_CACHE_BUCKETS - 1)) == 0,
               "VFS_PATH_CACHE_BUCKETS must be a power of two");

vfs_path_cache_bucket_t vfs_path_cache[VFS_PATH_CACHE_BUCKETS];

vfs_path_inval_record_t vfs_path_inval_log[VFS_PATH_INVAL_LOG_SIZE];
uint64_t vfs_path_inval_gen;
static spinlock_t vfs_path_inval_lock = SPINLOCK_INIT;

/* Bench-only switch: when set, removals take the pre-log full-table scan so
 * `vfs_bench=1` can run the old and new forms of the same syscall back to
 * back.  It is never set outside the benchmark. */
bool vfs_path_invalidation_force_scan;

/* True when `name` appears in `path` as a whole path component.  This mirrors
 * the boundary test the old full-table invalidation scan applied. */
bool vfs_path_component_match(const char *path, const char *name,
                                     size_t name_len) {
  const char *p = path;
  while ((p = strstr(p, name)) != NULL) {
    bool left_bound = (p == path || *(p - 1) == '/');
    bool right_bound = (p[name_len] == '\0' || p[name_len] == '/');
    if (left_bound && right_bound)
      return true;
    p++;
  }
  return false;
}

/* Append one invalidation for `name`.  O(1): no bucket is visited. */
void vfs_path_invalidate_record(const char *name) {
  size_t name_len = strlen(name);
  if (name_len == 0 || name_len >= VFS_PATH_INVAL_NAME_MAX)
    return;

  spinlock_acquire(&vfs_path_inval_lock);
  uint64_t gen = ++vfs_path_inval_gen;
  vfs_path_inval_record_t *record =
      &vfs_path_inval_log[gen % VFS_PATH_INVAL_LOG_SIZE];
  record->gen = 0;
  memcpy(record->name, name, name_len);
  record->name[name_len] = '\0';
  record->gen = gen;
  spinlock_release(&vfs_path_inval_lock);
}

/* Validate `entry` against the invalidations recorded since its last check.
 * Runs under the entry's bucket lock and may update entry->gen. */
static bool vfs_path_entry_validate_locked(vfs_path_cache_entry_t *entry) {
  uint64_t gen = __atomic_load_n(&vfs_path_inval_gen, __ATOMIC_ACQUIRE);
  if (entry->gen == gen)
    return true;
  /* Older than the ring (or somehow ahead of it): cannot be proven. */
  if (entry->gen > gen || gen - entry->gen > VFS_PATH_INVAL_LOG_SIZE)
    return false;

  bool valid = true;
  spinlock_acquire(&vfs_path_inval_lock);
  for (uint64_t g = entry->gen + 1; g <= gen; g++) {
    vfs_path_inval_record_t *record =
        &vfs_path_inval_log[g % VFS_PATH_INVAL_LOG_SIZE];
    if (record->gen != g) {
      /* The ring moved past this record without it ever being visible. */
      valid = false;
      break;
    }
    size_t name_len = strlen(record->name);
    if (name_len && vfs_path_component_match(entry->path, record->name,
                                             name_len)) {
      valid = false;
      break;
    }
  }
  spinlock_release(&vfs_path_inval_lock);

  if (valid)
    entry->gen = gen;
  return valid;
}

/* Bench-only switch: same purpose as vfs_dentry_lookup_force_locked, for the
 * full-path cache.  Never set outside the benchmark. */
bool vfs_path_lookup_force_locked;

vfs_node_t *vfs_path_cache_lookup_locked(vfs_node_t *dir,
                                                const char *path) {
  if (!dir || !path)
    return NULL;

  size_t len_sz = strlen(path);
  if (len_sz >= 256)
    return NULL;

  uint16_t len = (uint16_t)len_sz;
  uint32_t hash = vfs_path_hash(dir, path);
  uint32_t slot = hash & VFS_PATH_CACHE_BUCKET_MASK;
  vfs_path_cache_bucket_t *bucket = &vfs_path_cache[slot];

  /* Pin the cached node while eviction is excluded, as in dentry lookup.
   * The lockless fast path below relies on the invalidation generation; this
   * one may replay the log under the bucket lock, which also retires an entry
   * a removal has overtaken. */
  vfs_node_t *stale_node = NULL;
  vfs_node_t *stale_dir = NULL;

  spinlock_acquire(&bucket->lock);
  for (uint32_t i = 0; i < VFS_PATH_CACHE_WAYS; i++) {
    vfs_path_cache_entry_t *entry = &bucket->entries[i];
    if (entry->valid && entry->hash == hash && entry->path_len == len &&
        entry->dir == dir && memcmp(entry->path, path, len) == 0) {
      if (!vfs_path_entry_validate_locked(entry)) {
        /* A deletion since this entry was cached covers it: retire the
         * entry and let the caller resolve the path from scratch. */
        stale_node = entry->node;
        stale_dir = entry->dir;
        __atomic_add_fetch(&bucket->seq, 1, __ATOMIC_RELEASE);
        entry->valid = false;
        entry->dir = NULL;
        entry->node = NULL;
        entry->hash = 0;
        entry->path_len = 0;
        entry->path[0] = '\0';
        __atomic_add_fetch(&bucket->seq, 1, __ATOMIC_RELEASE);
        break;
      }
      vfs_node_t *node = entry->node;
      vfs_node_ref(node);
      spinlock_release(&bucket->lock);
      return node;
    }
  }
  spinlock_release(&bucket->lock);

  if (stale_node)
    vfs_close(stale_node);
  if (stale_dir)
    vfs_close(stale_dir);
  return NULL;
}
