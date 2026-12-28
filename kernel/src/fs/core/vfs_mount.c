#include "vfs_internal.h"

/* Conservative ".." test matching the old strstr(path, "..") call sites: any
 * two consecutive dots mean "skip the caches". Cheaper than strstr (single
 * forward scan, no substring table), computed once per resolve and reused. */
bool vfs_path_has_dotdot(const char *path) {
  if (!path) return false;
  char prev = '\0';
  for (const char *p = path; *p; p++) {
    if (*p == '.' && prev == '.') return true;
    prev = *p;
  }
  return false;
}

static uint64_t vfs_next_mount_id = 18;

static inline uint32_t vfs_path_scan_and_hash(vfs_node_t *dir, const char *path,
                                              uint16_t *out_len, bool *out_has_dotdot) {
  uint64_t hash = ((uint64_t)(uintptr_t)dir >> 4) ^ 0xcbf29ce484222325ULL;
  const uint8_t *p = (const uint8_t *)path;
  uint16_t len = 0;
  bool has_dotdot = false;
  uint8_t prev = 0;

  while (*p && len < 255) {
    uint8_t c = *p++;
    if (c == '.' && prev == '.')
      has_dotdot = true;
    prev = c;
    hash ^= c;
    hash *= 0x100000001b3ULL;
    len++;
  }
  if (*p)
    len = 256; /* >= 256: skip full-path cache */

  *out_len = len;
  *out_has_dotdot = has_dotdot;
  return (uint32_t)(hash ^ (hash >> 32));
}

int vfs_truncate(vfs_node_t *node, uint64_t size) {
  if (vfs_mount_readonly(node))
    return -30;
  vfs_node_t *backing = node && node->view_backing ? vfs_backing_node(node) : node;
  if (backing && backing->io64 && backing->io64->truncate)
    return backing->io64->truncate(backing, size);
  if (size > UINT32_MAX)
    return -27;
  if (node && VFS_OP(node, truncate)) {
    /* The cache is dropped below, along with pages a shared mapping dirtied
     * in the part of the file that stays. */
    if (size && (node->flags & FS_PAGE_CACHE))
      vfs_cache_sync(node);
    uint64_t token = vfs_cache_write_begin(node);
    int result = node->ops->truncate(node, size);
    if (!result && ((node->flags & FS_PAGE_CACHE) || node->mmap_shared_only))
      vfs_cache_clear(node);
    vfs_cache_write_end(node, token, 0, 0, NULL);
    return result;
  }
  return -1;
}

int vfs_fallocate(vfs_node_t *node, int mode, uint32_t offset, uint32_t len) {
  if (!node || (node->flags & FS_TYPE_MASK) != FS_FILE)
    return -22;
  if (vfs_mount_readonly(node))
    return -30;
  if (!len)
    return -22;
  if (len > UINT32_MAX - offset)
    return -27;
  if (VFS_OP(node, fallocate)) {
    uint64_t token = vfs_cache_write_begin(node);
    int result = node->ops->fallocate(node, mode, offset, len);
    vfs_cache_write_end(node, token, 0, 0, NULL);
    return result;
  }

  /* Resizing is not allocation: truncate may create only holes, and restoring
   * node->length after KEEP_SIZE leaves the on-disk inode enlarged. Let callers
   * use their unsupported-preallocation fallback until the backend can reserve
   * blocks without changing existing bytes or the persistent file size. */
  return -95; // EOPNOTSUPP
}

int vfs_poll(vfs_node_t *node, int events) {
  if (node && node->poll) {
    return node->poll(node, events);
  }
  uint32_t type = (node->flags & FS_TYPE_MASK);
  if (type == FS_FILE || type == FS_DIRECTORY) {
    return events & (POLLIN | POLLOUT);
  }
  return 0;
}

#define MAX_SYMLINK_DEPTH 8

/* Bench-only switch: drop the speculative walk's proved prefix so the
 * fallback re-walks it (the pre-handoff behavior).  Never set outside the
 * `vfs_bench=1` cold-leaf A/B. */
bool vfs_resolve_force_restart;

/* Hand the walk's position to the resume record and return NULL: the
 * reference the walk holds (current_ref) transfers to the record, or the
 * unreferenced base directory is pinned for it.  With no record the walk
 * closes what it held, exactly as before. */
static vfs_node_t *vfs_cached_walk_abort(struct vfs_walk_resume *resume,
                                         vfs_node_t *current,
                                         vfs_node_t *current_ref,
                                         const char *resume_path,
                                         bool synthetic) {
  if (resume) {
    if (current_ref) {
      resume->node = current_ref;
    } else {
      vfs_open(current);
      resume->node = current;
    }
    resume->path = resume_path;
    resume->synthetic = synthetic;
  } else if (current_ref) {
    vfs_close(current_ref);
  }
  return NULL;
}

/*
 * Speculative cached path walker.
 *
 * Walks multi-component paths through dentry-cache hits with a reference
 * acquired under each bucket lock. Avoids the general walk's parent stack;
 * intermediate nodes remain referenced until the next component is pinned.
 *
 * If any component is a symlink, relative '..', negative cache entry, or cache miss,
 * it returns NULL, cleanly falling back to the standard refcounted walk.
 * On such a stop the deepest proved prefix is left in `resume` (when
 * non-NULL) together with the first unresolved component, so the fallback
 * continues from there: "parent directories hot, leaf not cached" is the
 * common open() shape, and re-walking the prefix takes its bucket locks
 * twice.  `resume->path` points into the caller's `path` string.
 */
vfs_node_t *vfs_lookup_cached_path_fast(vfs_node_t *base_dir,
                                                const char *path,
                                                bool known_dotdot,
                                                struct vfs_walk_resume *resume) {
  if (resume) {
    resume->node = NULL;
    resume->path = NULL;
    resume->synthetic = false;
    resume->negative = false;
  }
  if (!base_dir || !path || !path[0])
    return NULL;

  /* If base has no-cache flag or path contains '..', skip cached walk. */
  if ((base_dir->flags & FS_DENTRY_NOCACHE) || known_dotdot)
    return NULL;

  const char *p = path;
  if (*p == '/') {
    while (*p == '/')
      p++;
  }
  if (*p == '\0') {
    /* Path was just "/" or empty after slashes */
    vfs_open(base_dir);
    return base_dir;
  }

  vfs_node_t *current = base_dir;
  vfs_node_t *current_ref = NULL; // Non-NULL if current holds a refcount we acquired
  bool synthetic = false;

  while (*p) {
    while (*p == '/')
      p++;
    if (*p == '\0')
      break;

    const char *comp_start = p;
    char comp[VFS_NAME_MAX + 1];
    uint32_t comp_hash = 2166136261u;
    uint64_t name_prefix = 0;
    int i = 0;
    while (*p && *p != '/' && i < VFS_NAME_MAX) {
      uint8_t c = (uint8_t)*p++;
      comp[i] = c;
      if (i < 8) {
        name_prefix |= ((uint64_t)c) << (i * 8);
      }
      comp_hash = (comp_hash ^ c) * 16777619u;
      i++;
    }
    comp[i] = '\0';
    uint16_t comp_len = (uint16_t)i;

    /* Only directories can contain another path component. An overlong one
     * is left to the full walk, which rejects it. */
    if ((*p && *p != '/') ||
        (current->flags & FS_TYPE_MASK) != FS_DIRECTORY ||
        !vfs_access(current, 1))
      return vfs_cached_walk_abort(resume, current, current_ref, comp_start,
                                   synthetic);

    if (comp_len == 1 && comp[0] == '.')
      continue;

    bool negative = false;
    uint32_t dhash = vfs_dentry_hash_combine(current, comp_hash);
    vfs_node_t *next = vfs_dentry_lookup_fast(current, comp, comp_len, dhash,
                                             comp_hash, name_prefix, &negative);
    if (!next || negative) {
      if (negative && *p == '\0' && resume &&
          strcmp(current->name, "dev") != 0) {
        if (current_ref)
          vfs_close(current_ref);
        resume->negative = true;
        return NULL;
      }
      /* Cache miss or negative hit: abort cached walk and fallback. */
      return vfs_cached_walk_abort(resume, current, current_ref, comp_start,
                                   synthetic);
    }

    /* If symlink or synthetic node (procfs etc), abort cached walk. */
    if (((next->flags & FS_TYPE_MASK) == FS_SYMLINK) ||
        (next->flags & FS_DENTRY_NOCACHE)) {
      vfs_close(next);
      return vfs_cached_walk_abort(resume, current, current_ref, comp_start,
                                   synthetic);
    }

    /* Pin mount roots while they are protected against detach. */
    if ((next->flags & FS_TYPE_MASK) == FS_DIRECTORY) {
      for (int hops = 0; hops < 32; hops++) {
        vfs_node_t *m_next = vfs_follow_mount(next);
        if (!m_next) break;
        vfs_close(next);
        next = m_next;
        /* A mount target may be a generated (procfs-style) container even
         * when the mountpoint itself was cacheable; a walk that travels
         * through one must keep suppressing the full-path cache insert. */
        if (next->flags & FS_DENTRY_NOCACHE)
          synthetic = true;
      }
    }

    /* Advance: release previous intermediate reference if held */
    if (current_ref)
      vfs_close(current_ref);
    current = next;
    current_ref = next;
  }

  return current_ref;
}

vfs_node_t *vfs_resolve_path_at(vfs_node_t *dir, const char *path) {
  if (vfs_namespace_active() || vfs_task_root() != fs_root)
    return vfs_namespace_resolve(dir == fs_root ? vfs_task_root() : dir, path);
  if (!path || !path[0] || !fs_root)
    return 0;

  vfs_node_t *effective_dir = (path[0] == '/') ? fs_root : (dir ? dir : fs_root);
  uint16_t path_len = 0;
  bool path_has_dotdot = false;
  uint32_t path_hash = vfs_path_scan_and_hash(effective_dir, path, &path_len, &path_has_dotdot);

  // 1. Fast Path Full-Path Dcache lookup:
  // Check if we already resolved this exact path string from this directory
  vfs_node_t *cached = vfs_path_cache_lookup_fast(effective_dir, path, path_len,
                                                  path_hash);
  if (cached) {
    return cached;
  }

  // 2. Speculative cached walk across path components, with owned references.
  struct vfs_walk_resume resume = {0};
  bool skip_cached_walk = path_has_dotdot || (path_len >= 256 && vfs_path_has_dotdot(path));
  vfs_node_t *cached_node = vfs_lookup_cached_path_fast(effective_dir, path,
                                                        skip_cached_walk, &resume);
  if (cached_node) {
    if ((effective_dir->flags & FS_DENTRY_NOCACHE) == 0 &&
        (cached_node->flags & FS_DENTRY_NOCACHE) == 0 &&
        !path_has_dotdot) {
      vfs_path_cache_insert_fast(effective_dir, path, path_len, path_hash,
                                 cached_node);
    }
    return cached_node;
  }
  if (resume.negative)
    return NULL;
  /* Bench-only switch: discard the proved prefix so the fallback re-walks
   * it, which is what every resolution used to do.  Never set outside the
   * cold-leaf A/B. */
  if (vfs_resolve_force_restart && resume.node) {
    vfs_close(resume.node);
    resume.node = NULL;
  }

  char path_buf[512];
  vfs_node_t *current;
  bool resumed = resume.node != NULL;
  bool synthetic_descent;
  char *p;
  int symlink_depth;
  int stack_top; // -1 is an empty stack

#define VFS_PARENT_STACK_DEPTH 32
  vfs_node_t *parent_stack[VFS_PARENT_STACK_DEPTH];

reset_walk: {
  const char *src_p = resumed ? resume.path : path;
  size_t copy_len = strlen(src_p);
  if (copy_len > 511)
    copy_len = 511;
  memcpy(path_buf, src_p, copy_len);
  path_buf[copy_len] = '\0';
}

  if (resumed) {
    /* Continue from the node the speculative walk proved instead of
     * re-walking the prefix: adopt the walk's reference as 'current'.  The
     * prefix's ancestors are not on the parent stack, so a later '..' must
     * restart the walk (see the '..' case below). */
    current = resume.node;
    synthetic_descent = resume.synthetic ||
                        (current->flags & FS_DENTRY_NOCACHE) != 0;
  } else {
    current = effective_dir;
    vfs_open(current); // Reference for 'current'
    /* Set when this walk descends through (or starts in) a node marked
     * FS_DENTRY_NOCACHE: a synthetic container whose children are generated
     * per lookup and disappear with their task (procfs' /proc root and its
     * per-task pid dirs, drm's dynamic nodes).  Such a result is not a pure
     * function of the path string, so it must never enter the full-path
     * cache — see the insert at the end of this function. */
    synthetic_descent = (effective_dir->flags & FS_DENTRY_NOCACHE) != 0;
  }
  p = path_buf;
  symlink_depth = 0;
  stack_top = -1;

  if (path_buf[0] == '/') {
    while (*p == '/')
      p++;
  }

  while (*p) {
    char comp[VFS_NAME_MAX + 1];
    uint32_t comp_hash = 2166136261u;
    uint64_t name_prefix = 0;
    int i = 0;

    while (*p == '/')
      p++;
    if (*p == '\0')
      break;

    while (*p && *p != '/' && i < VFS_NAME_MAX) {
      uint8_t c = (uint8_t)*p++;
      comp[i] = c;
      if (i < 8) {
        name_prefix |= ((uint64_t)c) << (i * 8);
      }
      comp_hash = (comp_hash ^ c) * 16777619u;
      i++;
    }
    comp[i] = '\0';
    uint16_t comp_len = (uint16_t)i;

    if ((*p && *p != '/') || /* longer than VFS_NAME_MAX */
        (current->flags & FS_TYPE_MASK) != FS_DIRECTORY)
      goto fail;

    if (__builtin_expect(comp_len == 2 && comp[0] == '.' && comp[1] == '.', 0)) {
      if (stack_top >= 0) {
        vfs_close(current);
        current = parent_stack[stack_top];
        stack_top--;
        // Ownership transferred from stack to 'current'
        continue;
      }
      if (resumed) {
        /* This '..' climbs past the resumed prefix, whose ancestors are not
         * on the stack.  Only a relative symlink target can put it here (a
         * path with a literal '..' never takes the speculative walk), so
         * redo this resolution from the top once: the restart builds the
         * full parent stack and is exactly the pre-handoff behavior. */
        vfs_close(current);
        resume.node = NULL;
        resumed = false;
        goto reset_walk;
      }
      vfs_node_t *parent = vfs_finddir(current, "..");
      if (parent) {
        vfs_close(current);
        current = parent;
      }
      continue;
    }

    if (__builtin_expect(comp_len == 1 && comp[0] == '.', 0))
      continue;

    if (!vfs_access(current, 1)) goto fail;

    vfs_node_t *next = vfs_finddir_fast(current, comp, comp_len, comp_hash, name_prefix);
    if (!next) {
      for (int j = 0; j <= stack_top; j++) {
        vfs_close(parent_stack[j]);
      }
      vfs_close(current);
      return 0;
    }

    if ((next->flags & FS_TYPE_MASK) == FS_SYMLINK) {
      if (++symlink_depth > MAX_SYMLINK_DEPTH) {
        vfs_close(next);
        goto fail;
      }

      if (VFS_OP(next, get_link)) {
        vfs_node_t *target = next->ops->get_link(next);
        vfs_close(next);
        if (!target)
          goto fail;
        if ((target->flags & FS_DENTRY_NOCACHE) != 0)
          synthetic_descent = true;
        /* A magic link names the target vnode itself, so subsequent `..`
         * components must follow that vnode's ancestry, not the ancestry of
         * the directory that contained the magic link. */
        if ((target->flags & FS_TYPE_MASK) == FS_DIRECTORY) {
          for (int j = 0; j <= stack_top; j++)
            vfs_close(parent_stack[j]);
          stack_top = -1;
        }
        while (*p == '/')
          p++;
        if (!*p) {
          for (int j = 0; j <= stack_top; j++)
            vfs_close(parent_stack[j]);
          vfs_close(current);
          return target;
        }
        vfs_close(current);
        current = target;
        continue;
      }

      char link_target[512];
      int len = vfs_readlink(next, link_target, 511);
      vfs_close(next);

      if (len < 0)
        goto fail;
      link_target[len] = '\0';

      char next_path[512];
      strcpy(next_path, link_target);

      if (*p) {
        int cur_len = (int)strlen(next_path);
        if (cur_len < 510) {
          bool target_ends_in_slash =
              (cur_len > 0 && next_path[cur_len - 1] == '/');
          if (!target_ends_in_slash && *p != '/')
            strcat(next_path, "/");
          else if (target_ends_in_slash && *p == '/')
            p++;
          strncat(next_path, p, 511 - strlen(next_path));
        }
      }
      next_path[511] = '\0';
      strcpy(path_buf, next_path);
      p = path_buf;

      if (path_buf[0] == '/') {
        vfs_close(current);
        for (int j = 0; j <= stack_top; j++)
          vfs_close(parent_stack[j]);
        stack_top = -1;
        current = fs_root;
        vfs_open(current);
        while (*p == '/')
          p++;
        /* Back at the root with an empty stack, the missing ancestors of a
         * resumed walk no longer matter: '..' from here is the root's own
         * parent, which the '..' case handles without a restart. */
        resumed = false;
      }
      continue;
    }

    // Descent
    if ((next->flags & FS_DENTRY_NOCACHE) != 0)
      synthetic_descent = true;
    if (stack_top < VFS_PARENT_STACK_DEPTH - 1) {
      stack_top++;
      parent_stack[stack_top] = current;
      current = next;
      // 'current' reference transferred to stack, 'next' becomes new 'current'
    } else {
      // Stack overflow - just swap current and lose history
      vfs_close(current);
      current = next;
    }
  }

  // Cleanup stack
  for (int j = 0; j <= stack_top; j++) {
    vfs_close(parent_stack[j]);
  }

  /* Cache successfully resolved path — but only for walks that never left an
   * ordinary (non-synthetic) tree.  A cached /proc entry would outlive the
   * task that produced it: the first process to open "/proc/self/statm"
   * pinned its own <tid>/statm node for every later opener, and once that
   * task was reaped the node read as EOF forever, so open()+pread() never
   * delivered three parseable fields again (Roblox logs
   * "[FLog::Output] Failed to scan size, resident, and shared" on every
   * memory poll).  /proc/self is caller-dependent on top of that: no single
   * cached node can ever be right for every caller.  Skipping the insert
   * makes each open walk the subtree again, which is also what Linux pays
   * for /proc lookups. */
  if (current && !synthetic_descent && !path_has_dotdot) {
    vfs_path_cache_insert_fast(effective_dir, path, path_len, path_hash,
                               current);
  }

  return current;

fail:
  for (int j = 0; j <= stack_top; j++)
    vfs_close(parent_stack[j]);
  vfs_close(current);
  /* This label handles invalid traversal, permissions and symlink failures,
   * not a missing node. Probing version/connector_id beneath a regular DRM
   * version file must not be reported as an unimplemented sysfs attribute. */
  return 0;
}

vfs_node_t *vfs_resolve_path(const char *path) {
  return vfs_resolve_path_at(fs_root, path);
}

void vfs_node_init(vfs_node_t *node) {
  if (!node)
    return;
  memset(node, 0, sizeof(vfs_node_t));
  INIT_LIST_HEAD(&node->ep_watchers);
  INIT_LIST_HEAD(&node->pc_link);
  spinlock_init(&node->ep_lock);
  spinlock_init(&node->parent_lock);
  vfs_pc_tree_init_raw(&node->pages);
  vfs_page_cache_tree_init(&node->pages);
  spinlock_init(&node->pages_lock);
  node->dir_state = NULL;
  node->refcount = 1;
  node->magic = VFS_NODE_MAGIC;
  node->reclaim_state = 0;
}

bool vfs_node_is_alive(const vfs_node_t *node) {
  if (!node || !pmm_kernel_ptr_is_managed(node))
    return false;
  return node->magic == VFS_NODE_MAGIC;
}

int vfs_mount_ex(vfs_node_t *mountpoint, vfs_node_t *target,
                 const char *dev_name, const char *fs_type,
                 const char *path) {
  if (!target)
    return -1;
  if (vfs_namespace_active())
    return vfs_namespace_mount(mountpoint, target, dev_name, fs_type, path, 0);

  vfs_mount_entry_t *entry = kmalloc(sizeof(vfs_mount_entry_t));
  if (!entry)
    return -1;
  /* The caller transfers one target reference on success. Pin the covered
   * vnode independently: deleting its name can retire it even while
   * FS_PERSISTENT is set, and namespace copies still walk this entry.
   * In-place mounts use the same reference for both fields. */
  if (mountpoint && mountpoint != target)
    vfs_node_ref(mountpoint);
  entry->mountpoint = mountpoint;
  entry->target = target;
  entry->point_was_persistent = mountpoint && (mountpoint->flags & FS_PERSISTENT);
  entry->saved = NULL;
  entry->dev = NULL;
  entry->fs_flush = NULL;
  entry->fs_free = NULL;
  entry->fs_busy = NULL;
  entry->mount_id = __atomic_fetch_add(&vfs_next_mount_id, 1, __ATOMIC_RELAXED);
  target->mount_id = entry->mount_id;
  strncpy(entry->dev_name, dev_name ? dev_name : "none", 63);
  strncpy(entry->fs_type, fs_type ? fs_type : "unknown", 31);
  entry->dev_name[63] = '\0';
  entry->fs_type[31] = '\0';
  if (path && path[0]) {
    strncpy(entry->path, path, sizeof(entry->path) - 1);
    entry->path[sizeof(entry->path) - 1] = '\0';
  } else if (mountpoint) {
    strncpy(entry->path, mountpoint->name, sizeof(entry->path) - 1);
    entry->path[sizeof(entry->path) - 1] = '\0';
  } else {
    strcpy(entry->path, "/");
  }
  spinlock_acquire(&vfs_mount_lock);
  entry->next = __atomic_load_n(&vfs_mount_list, __ATOMIC_ACQUIRE);
  __atomic_store_n(&vfs_mount_list, entry, __ATOMIC_RELEASE);

  target->flags |= FS_PERSISTENT;

  vfs_node_t *old_target = mountpoint ? mountpoint->ptr : NULL;
  if (mountpoint) {
    mountpoint->flags |= FS_MOUNTPOINT | FS_PERSISTENT;
    mountpoint->ptr = target;
  }
  vfs_mount_mask_recompute();
  spinlock_release(&vfs_mount_lock);
  vfs_dentry_invalidate_mount(mountpoint, old_target, NULL, 0, NULL);
  vfs_mount_changed(VFS_INITIAL_NAMESPACE_ID);
  return 0;
}

vfs_node_t *vfs_initial_filesystem(const char *type) {
  vfs_node_t *result = NULL;
  spinlock_acquire(&vfs_mount_lock);
  for (vfs_mount_entry_t *m = vfs_mount_list; m; m = m->next)
    if (!strcmp(m->fs_type, type)) { vfs_node_ref(m->target); result = m->target; break; }
  spinlock_release(&vfs_mount_lock);
  return result;
}

int vfs_initial_mounts_copy(struct mount_namespace *ns) {
  int result = 0;
  spinlock_acquire(&vfs_mount_lock);
  for (vfs_mount_entry_t *m = vfs_mount_list; m; m = m->next) {
    result = vfs_namespace_seed(ns, m->mountpoint, m->target, m->mount_id,
                                m->dev_name, m->fs_type, m->path, m->saved);
    if (result) break;
  }
  spinlock_release(&vfs_mount_lock);
  return result;
}

/* A mount-table tmpfs with no other mount of the same root: a bind of it
 * records the same target, and unmounting by root could take the wrong one. */
bool vfs_initial_is_tmpfs_root(vfs_node_t *node) {
  if (!tmpfs_owns_node(node) || tmpfs_cgroup_of(node))
    return false;
  int tmpfs = 0, other = 0;
  spinlock_acquire(&vfs_mount_lock);
  for (vfs_mount_entry_t *m = vfs_mount_list; m; m = m->next)
    if (m->target == node) {
      if (!m->saved && (!strcmp(m->fs_type, "tmpfs") || !strcmp(m->fs_type, "ramfs")))
        tmpfs++;
      else
        other++;
    }
  spinlock_release(&vfs_mount_lock);
  return tmpfs == 1 && !other;
}

/* Initial namespace detach: FUSE and overlay roots, and tmpfs roots.
 * Metadata readers/lookup hold the same lock, so an entry may be freed here. */
int vfs_initial_unmount(vfs_node_t *root, unsigned flags) {
  if (flags & ~(2u | 8u)) return -22;
  if (vfs_namespace_active()) return -95;
  spinlock_acquire(&vfs_mount_lock);
  vfs_mount_entry_t *probe = vfs_mount_list;
  while (probe && probe->target != root) probe = probe->next;
  if (!probe) { spinlock_release(&vfs_mount_lock); return -22; }
  vfs_node_t *mountpoint = probe->mountpoint;
  uint64_t mount_id = probe->mount_id;
  bool is_tmpfs = tmpfs_owns_node(root);
  spinlock_release(&vfs_mount_lock);

  vfs_dentry_invalidate_mount(mountpoint, NULL, root, mount_id, NULL);
  /* The mount entry and the caller's lookup each hold the root. Cached names
   * below it look like users, so drop them all before believing "busy". */
  if (is_tmpfs && !(flags & 2) && tmpfs_tree_busy(root, 2)) {
    vfs_dentry_invalidate(NULL, NULL);
    if (tmpfs_tree_busy(root, 2))
      return -16;
  }
  spinlock_acquire(&vfs_mount_lock);
  vfs_mount_entry_t **p = &vfs_mount_list;
  while (*p && (*p)->target != root) p = &(*p)->next;
  vfs_mount_entry_t *m = *p;
  if (!m) { spinlock_release(&vfs_mount_lock); return -22; }
  if (!is_tmpfs && !(flags & 2) && __atomic_load_n(&root->refcount, __ATOMIC_ACQUIRE) > 2) {
    spinlock_release(&vfs_mount_lock); return -16;
  }
  *p = m->next;
  if (m->mountpoint && m->mountpoint->ptr == root) {
    m->mountpoint->ptr = NULL;
    m->mountpoint->flags &= ~FS_MOUNTPOINT;
    if (!m->point_was_persistent) m->mountpoint->flags &= ~FS_PERSISTENT;
  }
  root->flags &= ~FS_PERSISTENT;
  vfs_mount_mask_recompute();
  spinlock_release(&vfs_mount_lock);
  vfs_dentry_invalidate_mount(mountpoint, NULL, root, mount_id, NULL);
  if (is_tmpfs)
    tmpfs_tree_detach(root);
  if (m->mountpoint != root)
    vfs_close(m->mountpoint);
  vfs_close(root);
  kfree(m);
  vfs_mount_changed(VFS_INITIAL_NAMESPACE_ID);
  return 0;
}
