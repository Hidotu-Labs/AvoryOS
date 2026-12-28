#include "mount_namespace_internal.h"
static uint64_t next_id = 0x10000;
static bool source_contains(struct mount_namespace *ns, struct mount_link *m,
                            vfs_node_t *source) {
  if (m->point && m->point->view_backing) {
    for (vfs_node_t *n = m->point; n; n = n->view_parent)
      if (n->mount_id == source->mount_id && same_inode(n, source))
        return true;
    return false;
  }
  /* Boot entries have no path-view parents. Compare their path relative to
   * the source mount; source itself may be below that mount's root. */
  const char *parts[128];
  size_t count = 0;
  vfs_node_t *n = source;
  while (n && n->view_parent && n->view_parent->mount_id == source->mount_id) {
    if (count == 128)
      return false;
    parts[count++] = n->name;
    n = n->view_parent;
  }
  char relative[256];
  size_t used = 0;
  relative[used++] = '/';
  while (count) {
    const char *x = parts[--count];
    size_t z = strlen(x);
    if (used + z + 1 >= sizeof(relative))
      return false;
    if (used > 1)
      relative[used++] = '/';
    memcpy(relative + used, x, z);
    used += z;
  }
  relative[used] = 0;
  const char *point = m->path;
  for (struct mount_link *q = ns->mounts; q; q = q->next)
    if (q->id == m->parent_id) {
      size_t z = strlen(q->path);
      if (z > 1 && !strncmp(point, q->path, z))
        point += z;
      break;
    }
  return used == 1 || (!strncmp(point, relative, used) &&
                       (point[used] == '/' || point[used] == 0));
}
static int namespace_mount_tree(vfs_node_t *p, vfs_node_t *t, const char *s,
                                const char *f, const char *path, uint64_t flags,
                                uint64_t excluded_mount) {
  struct mount_namespace *ns = current_ns();
  if (!ns)
    return -22;
  char canonical[256];
  if (vfs_namespace_node_path(p, canonical, sizeof(canonical)))
    path = canonical;
  struct mount_link *m = new_link(
      p, t, __atomic_fetch_add(&next_id, 1, __ATOMIC_RELAXED), s, f, path);
  if (!m)
    return -12;
  m->flags = flags | ((flags & 0x1000) ? (vfs_mount_flags(t) & 15) : 0);
  spinlock_acquire(&ns->lock);
  if (flags & 0x4000) {
    /* Copy the subtree with new IDs and mapped parent contexts. This includes
     * covered mounts; dropping those exposes hidden backing filesystem data. */
    size_t count = 1;
    for (struct mount_link *q = ns->mounts; q; q = q->next)
      count++;
    struct {
      uint64_t old_id, new_id;
    } *map = kmalloc(count * sizeof(*map));
    if (!map) {
      spinlock_release(&ns->lock);
      if (m->point)
        vfs_close(m->point);
      vfs_close(m->target);
      kfree(m);
      return -12;
    }
    map[0].old_id = t->mount_id;
    map[0].new_id = m->id;
    size_t mapped = 1;
    struct mount_link *copies = m;
    for (size_t index = 0; index < mapped; index++) {
      for (struct mount_link *q = ns->mounts; q; q = q->next) {
        if (q->detached || q->id == excluded_mount ||
            q->parent_id != map[index].old_id)
          continue;
        bool seen = false;
        for (size_t k = 0; k < mapped; k++)
          if (map[k].old_id == q->id) {
            seen = true;
            break;
          }
        if (seen)
          continue;
        if (index == 0 && !source_contains(ns, q, t))
          continue;
        struct mount_link *c =
            new_link(q->point, q->target,
                     __atomic_fetch_add(&next_id, 1, __ATOMIC_RELAXED),
                     q->source, q->type, q->path);
        if (!c) {
          kfree(map);
          spinlock_release(&ns->lock);
          while (copies) {
            struct mount_link *next = copies->next;
            if (copies->point)
              vfs_close(copies->point);
            vfs_close(copies->target);
            kfree(copies);
            copies = next;
          }
          return -12;
        }
        c->flags = q->flags;
        copy_covered(c, q);
        c->parent_id = map[index].new_id;
        char sourcepath[256];
        if (vfs_namespace_node_path(t, sourcepath, sizeof(sourcepath))) {
          size_t z = strlen(sourcepath);
          const char *suffix = q->path;
          if (z > 1 && !strncmp(suffix, sourcepath, z) &&
              (suffix[z] == '/' || !suffix[z]))
            suffix += z;
          size_t destlen = strlen(m->path), suflen = strlen(suffix);
          if (destlen + suflen < sizeof(c->path)) {
            strcpy(c->path, m->path);
            if (destlen == 1 && m->path[0] == '/' && suffix[0] == '/')
              destlen = 0;
            strcpy(c->path + destlen, suffix);
          }
        }
        map[mapped].old_id = q->id;
        map[mapped++].new_id = c->id;
        c->next = copies;
        copies = c;
      }
    }
    kfree(map);
    struct mount_link *last = copies;
    while (last->next)
      last = last->next;
    last->next = ns->mounts;
    ns->mounts = copies;
  } else {
    m->next = ns->mounts;
    ns->mounts = m;
  }
  spinlock_release(&ns->lock);
  return 0;
}

int vfs_namespace_mount(vfs_node_t *p, vfs_node_t *t, const char *s,
                        const char *f, const char *path, uint64_t flags) {
  return namespace_mount_tree(p, t, s, f, path, flags, 0);
}

int vfs_namespace_setattr(vfs_node_t *p, uint64_t set, uint64_t clear,
                          bool recursive) {
  struct mount_namespace *ns = current_ns();
  if (!ns)
    return -22;
  if ((set | clear) & ~15ULL)
    return -95;
  spinlock_acquire(&ns->lock);
  struct mount_link *root = NULL;
  size_t count = 1;
  for (struct mount_link *m = ns->mounts; m; m = m->next) {
    count++;
    if (!m->detached && m->id == p->mount_id && same_inode(m->target, p))
      root = m;
  }
  if (!root) {
    spinlock_release(&ns->lock);
    return -22;
  }
  uint64_t *ids = recursive ? kmalloc(count * sizeof(*ids)) : NULL;
  if (recursive && !ids) {
    spinlock_release(&ns->lock);
    return -12;
  }
  root->flags = (root->flags & ~clear) | set;
  if (recursive) {
    size_t used = 1;
    ids[0] = root->id;
    for (size_t i = 0; i < used; i++)
      for (struct mount_link *m = ns->mounts; m; m = m->next) {
        if (m->detached || m == root || m->parent_id != ids[i])
          continue;
        bool seen = false;
        for (size_t j = 0; j < used; j++)
          if (ids[j] == m->id) {
            seen = true;
            break;
          }
        if (seen)
          continue;
        m->flags = (m->flags & ~clear) | set;
        ids[used++] = m->id;
      }
    kfree(ids);
  }
  spinlock_release(&ns->lock);
  return 0;
}
int vfs_namespace_move(vfs_node_t *source, vfs_node_t *target) {
  struct mount_namespace *ns = current_ns();
  if (!ns)
    return -22;
  for (vfs_node_t *n = target; n; n = n->view_parent)
    if (n->mount_id == source->mount_id && same_inode(n, source))
      return -22;
  char path[256];
  if (!vfs_namespace_node_path(target, path, sizeof(path)))
    return -36;
  vfs_open(target);
  spinlock_acquire(&ns->lock);
  vfs_node_t *old = NULL;
  for (struct mount_link *m = ns->mounts; m; m = m->next)
    if (!m->detached && m->id == source->mount_id &&
        same_inode(m->target, source)) {
      old = m->point;
      m->adopted = false;
      m->point = target;
      m->parent_id = target->mount_id;
      strcpy(m->path, path);
      break;
    }
  spinlock_release(&ns->lock);
  if (!old) {
    vfs_close(target);
    return -22;
  }
  vfs_close(old);
  return 0;
}
int vfs_namespace_remount(vfs_node_t *p, uint64_t flags) {
  struct mount_namespace *ns = current_ns();
  if (!ns)
    return -22;
  int r = -22;
  spinlock_acquire(&ns->lock);
  for (struct mount_link *m = ns->mounts; m; m = m->next)
    if (!m->detached && m->id == p->mount_id) {
      m->flags = flags;
      r = 0;
      break;
    }
  spinlock_release(&ns->lock);
  if (r == 0)
    vfs_mount_changed(ns->id);
  return r;
}
int vfs_namespace_umount(vfs_node_t *p, unsigned flags) {
  if (flags & ~(2u | 8u))
    return -22;
  struct mount_namespace *ns = current_ns();
  if (!ns)
    return -22;
  int r = -22;
  spinlock_acquire(&ns->lock);
  for (struct mount_link *m = ns->mounts; m; m = m->next)
    if (!m->detached && m->id == p->mount_id) {
      m->detached = true;
      r = 0;
      break;
    }
  spinlock_release(&ns->lock);
  if (r == 0)
    vfs_mount_changed(ns->id);
  return r;
}
int vfs_namespace_chroot(vfs_node_t *root) {
  struct thread *t = sched_get_current();
  if (!t)
    return -22;
  vfs_node_t *n = make_view(root, NULL, root->mount_id);
  if (!n)
    return -12;
  uint64_t share_id = __atomic_load_n(&t->fs_share_id, __ATOMIC_ACQUIRE);
  if (!share_id) {
    spinlock_acquire(&t->namespace_lock);
    vfs_node_t *old = t->fs_root_node;
    t->fs_root_node = n;
    spinlock_release(&t->namespace_lock);
    if (old)
      vfs_close(old);
    return 0;
  }

  vfs_node_t *olds[64];
  int old_count = 0;
  bool updated_self = false;
  spinlock_acquire(&tid_lock);
  for (struct thread *it = global_thread_list; it; it = it->global_next) {
    if (it->fs_share_id == share_id) {
      spinlock_acquire(&it->namespace_lock);
      vfs_node_t *old = it->fs_root_node;
      if (it != t)
        vfs_open(n);
      else
        updated_self = true;
      it->fs_root_node = n;
      spinlock_release(&it->namespace_lock);
      if (old && old_count < 64)
        olds[old_count++] = old;
    }
  }
  if (!updated_self) {
    spinlock_acquire(&t->namespace_lock);
    vfs_node_t *old = t->fs_root_node;
    t->fs_root_node = n;
    spinlock_release(&t->namespace_lock);
    if (old && old_count < 64)
      olds[old_count++] = old;
  }
  spinlock_release(&tid_lock);
  for (int i = 0; i < old_count; i++)
    vfs_close(olds[i]);
  return 0;
}
int vfs_namespace_pivot(vfs_node_t *newroot, vfs_node_t *oldpoint) {
  struct thread *t = sched_get_current();
  struct mount_namespace *ns = current_ns();
  if (!t || !ns)
    return -1;
  if (!newroot->view_backing || newroot->mount_id == vfs_task_root()->mount_id)
    return -22;
  /* put_old must be beneath new_root; the special same-node pivot is used by
   * bubblewrap. */
  bool below = false;
  for (vfs_node_t *n = oldpoint; n; n = n->view_parent) {
    if (n->mount_id == newroot->mount_id && same_inode(n, newroot)) {
      below = true;
      break;
    }
  }
  if (!below)
    return -22;
  vfs_node_t *old = vfs_task_root();
  /* Moving new_root out of the old tree exposes its covered mountpoint.
   * Do not copy it (or its descendants) back into put_old: bubblewrap stages
   * on /tmp, and retaining that staging mount hides the host runtime files
   * at /oldroot/tmp. Ordinary recursive bind mounts still copy every mount. */
  int r = namespace_mount_tree(oldpoint, old, "oldroot", "bind", "/oldroot",
                               0x1000 | 0x4000, newroot->mount_id);
  if (r)
    return r;
  return vfs_namespace_chroot(newroot);
}
static bool mount_below(struct mount_namespace *ns, struct mount_link *m,
                        uint64_t root) {
  for (size_t depth = 0; depth < 512; depth++) {
    if (m->id == root || m->parent_id == root)
      return true;
    if (m->id == m->parent_id)
      return false;
    struct mount_link *parent = NULL;
    for (struct mount_link *q = ns->mounts; q; q = q->next)
      if (!q->detached && q->id == m->parent_id) {
        parent = q;
        break;
      }
    if (!parent)
      return false;
    m = parent;
  }
  return false;
}
int vfs_get_mounts_task(struct thread *task, vfs_mount_info_t *b, int max) {
  if (!task)
    return vfs_initial_mounts_get(b, max);
  spinlock_acquire(&task->namespace_lock);
  struct mount_namespace *ns = task->mount_ns;
  vfs_node_t *root = task->fs_root_node;
  if (ns)
    __atomic_add_fetch(&ns->refs, 1, __ATOMIC_RELAXED);
  if (root)
    vfs_open(root);
  spinlock_release(&task->namespace_lock);
  if (!ns) {
    if (root)
      vfs_close(root);
    return vfs_initial_mounts_get(b, max);
  }
  int i = 0;
  spinlock_acquire(&ns->lock);
  uint64_t rootid = root ? root->mount_id : 1;
  const char *prefix = "/";
  for (struct mount_link *m = ns->mounts; m; m = m->next)
    if (!m->detached && m->id == rootid) {
      prefix = m->path;
      break;
    }
  size_t prefixlen = strlen(prefix);
  for (struct mount_link *m = ns->mounts; m && i < max; m = m->next) {
    if (m->detached || !mount_below(ns, m, rootid))
      continue;
    b[i].mount_id = m->id;
    b[i].parent_id = m->id == rootid ? rootid : m->parent_id;
    vfs_node_t *backing = vfs_backing_node(m->target);
    b[i].anonymous_minor = fuse_device_minor(backing);
    fuse_mount_options(backing, b[i].fs_opts, sizeof(b[i].fs_opts));
    b[i].flags = m->flags |
                 ((backing && (backing->flags & FS_READONLY)) ? 1ULL : 0ULL);
    const char *path = m->path;
    if (m->id == rootid)
      path = "/";
    else if (prefixlen > 1 && !strncmp(path, prefix, prefixlen) &&
             (path[prefixlen] == '/' || !path[prefixlen]))
      path += prefixlen;
    strncpy(b[i].mountpoint, *path ? path : "/", 127);
    b[i].mountpoint[127] = 0;
    strncpy(b[i].target, m->target->name, 127);
    b[i].target[127] = 0;
    strncpy(b[i].dev_name, m->source, 63);
    b[i].dev_name[63] = 0;
    strncpy(b[i].fs_type, m->type, 31);
    b[i].fs_type[31] = 0;
    i++;
  }
  spinlock_release(&ns->lock);
  if (root)
    vfs_close(root);
  ns_put(ns);
  return i;
}
int vfs_namespace_mounts(vfs_mount_info_t *b, int max) {
  return vfs_get_mounts_task(sched_get_current(), b, max);
}
/* A view is a mount root when it carries a live mount's id and inode. */
bool vfs_namespace_is_mount_root(vfs_node_t *n) {
  struct mount_namespace *ns = current_ns();
  bool root = false;
  if (!ns || !n)
    return false;
  spinlock_acquire(&ns->lock);
  for (struct mount_link *m = ns->mounts; m; m = m->next)
    if (!m->detached && m->id == n->mount_id && same_inode(m->target, n)) {
      root = true;
      break;
    }
  spinlock_release(&ns->lock);
  return root;
}
