#include "vfs_internal.h"

/* Pins that keep an in-place block mount busy:
 *  - live filesystem nodes (fs_busy, fat): every node the filesystem made
 *    and has not released, including open files and directories;
 *  - the adopted root's own references (open directory fd, dentry parent);
 *  - a thread whose cwd or root node is the mount root or inside the mount.
 * MNT_FORCE/MNT_DETACH skip these checks.  A counted filesystem (fs_busy) gets
 * fs_free either way and frees its state once its last live node is released;
 * one without a count keeps its state on a forced detach, because stale
 * descriptors may still point into it. */
#define VFS_INPLACE_BASE_REFS 2u

static inline vfs_node_t *vfs_lookup_cached_path(vfs_node_t *base_dir,
                                                 const char *path,
                                                 struct vfs_walk_resume *resume) {
  return vfs_lookup_cached_path_fast(base_dir, path, vfs_path_has_dotdot(path),
                                     resume);
}

/* A cwd/root pins the mount if it is the adopted root, a node of the mounted
 * fs, or the covered directory itself: chdir stores the node path lookup
 * returns, which for the mountpoint is a fresh node of the parent fs with the
 * snapshot's inode. */
static bool vfs_inplace_node_in_mount(const vfs_node_t *n, const vfs_node_t *root,
                                      uint64_t mount_id, const vfs_node_t *saved) {
  return n && (n == root || (mount_id && n->mount_id == mount_id) ||
               (saved && n->inode == saved->inode && n->device == saved->device &&
                n->mount_id == saved->mount_id));
}

/* Caller must hold no VFS lock; tid_lock is taken here. */
static bool vfs_inplace_thread_pins(const vfs_node_t *root, uint64_t mount_id,
                                    const vfs_node_t *saved) {
  extern spinlock_t tid_lock;
  bool pinned = false;
  spinlock_acquire(&tid_lock);
  for (struct thread *t = sched_get_thread_list_head(); t && !pinned;
       t = t->global_next)
    pinned = vfs_inplace_node_in_mount(t->cwd_node, root, mount_id, saved) ||
             vfs_inplace_node_in_mount(t->fs_root_node, root, mount_id, saved);
  spinlock_release(&tid_lock);
  return pinned;
}

/* Caller holds vfs_mount_lock. */
static vfs_mount_entry_t *vfs_inplace_find_locked(vfs_node_t *point,
                                                  bool point_is_root) {
  /* Path lookup may hand back a different node object for the same mount
   * root (dentry cache, ephemeral ext nodes), so also match the mount id of
   * a node that is that mount's root.  Callers use the recorded
   * target, the node the filesystem actually adopted. */
  for (vfs_mount_entry_t *c = vfs_mount_list; c; c = c->next)
    if (c->saved && (c->target == point ||
                     (point_is_root && c->mount_id == point->mount_id) ||
                     /* ext2/ext4 build a fresh node per lookup, so the
                      * resolved path is the covered directory: match the
                      * pre-mount snapshot by inode on the same fs. */
                     (c->saved->inode == point->inode &&
                      c->saved->device == point->device &&
                      c->saved->mount_id == point->mount_id))) {
      return c;
    }
  return NULL;
}

/* Changing a live ext mount is not supported. Say so instead of claiming a
 * success that leaves it writable; other mounts keep accepting the call. */
int vfs_inplace_remount(vfs_node_t *point, bool read_only) {
  if (!point || point == fs_root)
    return 0;
  bool point_is_root = point->mount_id && vfs_is_mount_root(point);
  int result = 0;
  spinlock_acquire(&vfs_mount_lock);
  vfs_mount_entry_t *m = vfs_inplace_find_locked(point, point_is_root);
  if (m && !strncmp(m->fs_type, "ext", 3)) {
    bool now = (m->target->flags & FS_READONLY) != 0;
    if (now != read_only)
      result = read_only ? -16 : -30; /* EBUSY : EROFS */
  }
  spinlock_release(&vfs_mount_lock);
  return result;
}

/* Detaches a block filesystem that was mounted in place (no mount namespace). */
int vfs_inplace_unmount(vfs_node_t *point, unsigned flags) {
  if (flags & ~(1u | 2u | 8u)) return -22;
  if (vfs_namespace_active()) return -95;
  if (!point || point == fs_root) return -22;
  bool override = (flags & (1u | 2u)) != 0;
  /* vfs_is_mount_root() takes vfs_mount_lock itself; ask before locking. */
  bool point_is_root = point->mount_id && vfs_is_mount_root(point);

  spinlock_acquire(&vfs_mount_lock);
  vfs_mount_entry_t *m = vfs_inplace_find_locked(point, point_is_root);
  if (!m) { spinlock_release(&vfs_mount_lock); return -22; }
  vfs_node_t *root = m->target;
  uint64_t mount_id = m->mount_id;
  const vfs_node_t *saved = m->saved;
  int (*fs_busy)(vfs_node_t *) = m->fs_busy;
  /* The mount entry holds one reference; the caller's lookup holds another
   * only when it resolved to the adopted node itself. */
  uint32_t base_refs = root == point ? VFS_INPLACE_BASE_REFS
                                     : VFS_INPLACE_BASE_REFS - 1;
  struct block_device *dev = m->dev;
  int (*fs_flush)(vfs_node_t *) = m->fs_flush;
  spinlock_release(&vfs_mount_lock);

  if (!override) {
    /* Cached dentries hold child and parent references that look like pins;
     * drop them before judging the mount. */
    vfs_dentry_invalidate_mount(root, NULL, root, mount_id, saved);
    if ((fs_busy && fs_busy(root) > 0) ||
        vfs_inplace_thread_pins(root, mount_id, saved) ||
        __atomic_load_n(&root->refcount, __ATOMIC_ACQUIRE) > base_refs)
      return -16;
  }

  /* Flush outside the lock: fs and block flushes may sleep.  Errors are
   * ignored once the device is gone so a yanked stick can still be detached. */
  if (fs_flush && fs_flush(root) != 0 && !(dev && block_device_gone(dev)))
    return -5;
  if (dev && block_flush(dev) != 0 && !block_device_gone(dev))
    return -5;

  /* The mounted root's cached pages and readdir state describe the FAT
   * directory; drop them so the restored node lists its own contents. */
  vfs_cache_invalidate_range(root, 0, 0xFFFFFFFFu);
  vfs_dentry_invalidate_mount(root, NULL, root, mount_id, saved);
  spinlock_acquire(&vfs_mount_lock);
  vfs_mount_entry_t **p = &vfs_mount_list;
  while (*p && *p != m) p = &(*p)->next;
  if (!*p) { spinlock_release(&vfs_mount_lock); return -22; }
  /* Re-check under the mount lock: a node created since the first check must
   * still block the detach. */
  bool fs_live = fs_busy && fs_busy(root) > 0;
  if (!override &&
      (fs_live || __atomic_load_n(&root->refcount, __ATOMIC_ACQUIRE) > base_refs)) {
    spinlock_release(&vfs_mount_lock); return -16;
  }
  *p = m->next;
  vfs_mount_mask_recompute();

  /* Release the fs state while root->device still names it, then copy back
   * the pre-mount image.  Runtime state (refcount, locks, page cache, parent
   * and view links, list heads, rcu link) is live, not part of the image, so
   * it is carried over from the current node.  A counted filesystem defers
   * the free to its last live node; an uncounted one is only freed when the
   * detach was not forced. */
  bool free_fs = m->fs_free && (fs_busy || !override);
  if (free_fs) m->fs_free(root);
  /* The image copy below overwrites the node's registry link, so unlink the
   * node first: a reclaim walk must never see the link half-written. */
  bool pc_linked = vfs_cache_registry_detach(root);
  vfs_node_t live;
  memcpy(&live, root, sizeof(live));
  memcpy(root, m->saved, sizeof(*root));
  root->refcount = live.refcount;
  root->magic = live.magic;
  root->reclaim_state = live.reclaim_state;
  root->view_backing = live.view_backing;
  root->view_parent = live.view_parent;
  root->parent_node = live.parent_node;
  root->parent_lock = live.parent_lock;
  root->filesystem_mount_flags = live.filesystem_mount_flags;
  root->pages = live.pages;
  root->pages_lock = live.pages_lock;
  /* The saved image carries no registry link, so the one the node had is put
   * back by hand. */
  root->pc_registered = false;
  INIT_LIST_HEAD(&root->pc_link);
  vfs_cache_registry_attach(root, pc_linked);
  root->pc_cache_chunk = live.pc_cache_chunk;
  root->pc_cache_leaf = live.pc_cache_leaf;
  root->pc_cache_seq = live.pc_cache_seq;
  root->ra_prev_offset = live.ra_prev_offset;
  root->ra_window = live.ra_window;
  root->ra_seq_hits = live.ra_seq_hits;
  root->dir_state = live.dir_state;
  if (root->dir_state)
    __atomic_add_fetch(&root->dir_state->readdir_generation, 1, __ATOMIC_RELEASE);
  root->wait_queue = live.wait_queue;
  root->xattrs = live.xattrs;
  root->ep_watchers = live.ep_watchers;
  root->ep_lock = live.ep_lock;
  root->rcu = live.rcu;
  spinlock_release(&vfs_mount_lock);

  vfs_dentry_invalidate_mount(root, NULL, root, mount_id, saved);
  vfs_close(root);  /* the reference the mount entry held */
  kprintf("[VFS] unmounted %s (mount %llu)\n", m->path, (unsigned long long)m->mount_id);
  block_put(m->dev);
  kfree(m->saved);
  kfree(m);
  vfs_mount_changed(VFS_INITIAL_NAMESPACE_ID);
  return 0;
}

/* Records an in-place block mount made by a filesystem's *_mount(), which has
 * already adopted `node`.  Takes ownership of `saved` (the pre-mount image).
 * fs_busy returns the filesystem's live-node count (0 when idle); NULL means
 * the filesystem has no node count and the root refcount decides. */
int vfs_mount_inplace(vfs_node_t *node, vfs_node_t *saved,
                      struct block_device *dev, const char *dev_name,
                      const char *fs_type, const char *path,
                      int (*fs_flush)(vfs_node_t *),
                      void (*fs_free)(vfs_node_t *),
                      int (*fs_busy)(vfs_node_t *)) {
  int result = vfs_mount_ex(node, node, dev_name, fs_type, path);
  if (result == 0) {
    spinlock_acquire(&vfs_mount_lock);
    for (vfs_mount_entry_t *m = vfs_mount_list; m; m = m->next) {
      if (m->target == node && !m->saved) {
        m->saved = saved;
        m->dev = block_ref(dev);
        m->fs_flush = fs_flush;
        m->fs_free = fs_free;
        m->fs_busy = fs_busy;
        saved = NULL;
        vfs_mount_mask_recompute();
        break;
      }
    }
    spinlock_release(&vfs_mount_lock);
  }
  kfree(saved);
  return result;
}

int vfs_mount(vfs_node_t *mountpoint, vfs_node_t *target) {
  return vfs_mount_ex(mountpoint, target, "none", "unknown", NULL);
}

int vfs_statfs(vfs_node_t *node, void *buf) {
  if (node && VFS_OP(node, statfs)) {
    return node->ops->statfs(node, buf);
  }
  return -1;
}

/* Match on mount id as well as inode: ext2/ext4 hand out ephemeral nodes, so
 * a bind-mounted directory reached through its original path has the same
 * inode but inherits the parent's mount id and is not a mount root there. */
bool vfs_is_mount_root(vfs_node_t *node) {
  vfs_node_t *b = vfs_backing_node(node);
  if (!b)
    return false;
  if (b == vfs_backing_node(fs_root))
    return true;
  if (vfs_namespace_active())
    return vfs_namespace_is_mount_root(node);
  bool root = false;
  spinlock_acquire(&vfs_mount_lock);
  for (vfs_mount_entry_t *m = vfs_mount_list; m; m = m->next) {
    vfs_node_t *t = vfs_backing_node(m->target);
    if (t && m->mount_id == node->mount_id &&
        (t == b || (t->inode == b->inode && t->device == b->device))) {
      root = true;
      break;
    }
  }
  spinlock_release(&vfs_mount_lock);
  return root;
}

int vfs_get_mounts(vfs_mount_info_t *buffer, int max_count) {
  if (vfs_namespace_active()) return vfs_namespace_mounts(buffer, max_count);
  return vfs_initial_mounts_get(buffer, max_count);
}

int vfs_initial_mounts_get(vfs_mount_info_t *buffer, int max_count) {
  int count = 0;
  spinlock_acquire(&vfs_mount_lock);

  // Add root if it exists
  if (fs_root && max_count > 0) {
    // Try to find if root is in the mount list first
    bool found = false;
    vfs_mount_entry_t *c = vfs_mount_list;
    while (c) {
      if (!c->mountpoint ||
          (c->mountpoint && strcmp(c->mountpoint->name, "/") == 0)) {
        found = true;
        break;
      }
      c = c->next;
    }

    if (!found) {
      buffer[count].mount_id = fs_root->mount_id ? fs_root->mount_id : 1;
      buffer[count].parent_id = buffer[count].mount_id;
      vfs_node_t *backing = vfs_backing_node(fs_root);
      buffer[count].anonymous_minor = fuse_device_minor(backing);
      fuse_mount_options(backing, buffer[count].fs_opts,
                         sizeof(buffer[count].fs_opts));
      buffer[count].flags =
          (backing ? backing->filesystem_mount_flags & 15 : 0) |
          ((backing && (backing->flags & FS_READONLY)) ? 1 : 0);
      strcpy(buffer[count].mountpoint, "/");
      strcpy(buffer[count].target, "/");
      strcpy(buffer[count].dev_name, "none");
      strcpy(buffer[count].fs_type, "ext4");
      count++;
    }
  }

  vfs_mount_entry_t *curr = vfs_mount_list;
  while (curr && count < max_count) {
    buffer[count].mount_id = curr->mount_id;
    buffer[count].parent_id = fs_root && fs_root->mount_id ? fs_root->mount_id : 1;
    vfs_node_t *backing = vfs_backing_node(curr->target);
    buffer[count].anonymous_minor = fuse_device_minor(backing);
    fuse_mount_options(backing, buffer[count].fs_opts,
                       sizeof(buffer[count].fs_opts));
    buffer[count].flags =
        (backing ? backing->filesystem_mount_flags & 15 : 0) |
          ((backing && (backing->flags & FS_READONLY)) ? 1 : 0);
    /* Use the recorded mountpoint path, not the node's name: userspace
     * (OpenRC's mountinfo, findmnt, ...) matches full paths. */
    strncpy(buffer[count].mountpoint,
            (curr->path[0] ? curr->path : "/"), 127);
    buffer[count].mountpoint[127] = '\0';

    strncpy(buffer[count].target, curr->target->name, 127);
    buffer[count].target[127] = '\0';

    strncpy(buffer[count].dev_name, curr->dev_name, 63);
    buffer[count].dev_name[63] = '\0';

    strncpy(buffer[count].fs_type, curr->fs_type, 31);
    buffer[count].fs_type[31] = '\0';

    count++;
    curr = curr->next;
  }
  spinlock_release(&vfs_mount_lock);
  return count;
}

uint32_t vfs_selftest_failures;

vfs_node_t *vfs_probe_node_create(const char *name) {
  vfs_node_t *node = kmalloc(sizeof(vfs_node_t));
  if (!node)
    return NULL;
  vfs_node_init(node);
  strncpy(node->name, name, VFS_NAME_MAX);
  node->name[VFS_NAME_MAX] = '\0';
  node->flags = FS_FILE;
  node->mask = 0644;
  return node;
}

/* Append `value` in decimal without pulling printf into the VFS. */
uint32_t vfs_probe_append_uint(char *buf, uint32_t pos, uint32_t value) {
  char digits[10];
  int n = 0;
  do {
    digits[n++] = (char)('0' + value % 10);
    value /= 10;
  } while (value);
  while (n > 0)
    buf[pos++] = digits[--n];
  return pos;
}

static void vfs_selftest_make_name(char *buf, uint32_t index) {
  uint32_t pos = 0;
  const char prefix[] = "z_inval_";
  for (uint32_t i = 0; i < sizeof(prefix) - 1; i++)
    buf[pos++] = prefix[i];
  buf[vfs_probe_append_uint(buf, pos, index)] = '\0';
}

struct vfs_mock_node vfs_mock_table[VFS_MOCK_MAX_NODES];
uint32_t vfs_mock_used;

static vfs_node_t *vfs_mock_finddir(vfs_node_t *dir, char *name) {
  struct vfs_mock_node *mock = dir->device;
  if (!mock)
    return NULL;
  for (uint32_t i = 0; i < mock->count; i++) {
    if (strcmp(mock->children[i].name, name) == 0) {
      vfs_open(mock->children[i].child);
      return mock->children[i].child;
    }
  }
  return NULL;
}

static int vfs_mock_readlink(vfs_node_t *node, char *buf, uint32_t size) {
  struct vfs_mock_node *mock = node->device;
  if (!mock || !mock->link_target || !size)
    return -1;
  uint32_t len = (uint32_t)strlen(mock->link_target);
  if (len >= size)
    len = size - 1;
  memcpy(buf, mock->link_target, len);
  buf[len] = '\0';
  return (int)len;
}

vfs_node_t *vfs_mock_add(const char *name, uint32_t flags,
                                uint32_t mask) {
  if (vfs_mock_used >= VFS_MOCK_MAX_NODES)
    return NULL;
  vfs_node_t *node = vfs_probe_node_create(name);
  if (!node)
    return NULL;
  struct vfs_mock_node *mock = &vfs_mock_table[vfs_mock_used++];
  memset(mock, 0, sizeof(*mock));
  mock->node = node;
  node->flags = flags;
  node->mask = mask;
  node->device = mock;
  uint32_t type = flags & FS_TYPE_MASK;
  if (type == FS_DIRECTORY)
    node->finddir = vfs_mock_finddir;
  else if (type == FS_SYMLINK)
  {
    static const struct vfs_node_ops vfs_mock_symlink_ops = {
        .readlink = vfs_mock_readlink,
    };
    node->ops = &vfs_mock_symlink_ops;
  }
  return node;
}

void vfs_mock_link(vfs_node_t *parent, const char *name,
                          vfs_node_t *child) {
  struct vfs_mock_node *mock = parent->device;
  if (mock && mock->count < VFS_MOCK_MAX_CHILDREN) {
    mock->children[mock->count].name = name;
    mock->children[mock->count].child = child;
    mock->count++;
  }
}

/* Release the fixture: flush the path cache, invalidate every dentry entry a
 * walk may have installed, then drop the nodes' creation references. */
void vfs_mock_release(vfs_node_t *root) {
  if (!root)
    return;
  struct vfs_mock_node *mock = root->device;
  vfs_path_cache_invalidate();
  vfs_exec_profile_invalidate();
  elf_meta_invalidate();
  if (mock) {
    for (uint32_t i = 0; i < mock->count; i++) {
      vfs_dentry_invalidate(root, mock->children[i].name);
      vfs_mock_release(mock->children[i].child);
    }
  }
  vfs_close(root);
  vfs_mock_used = 0;
}

bool vfs_prefix_resume_selftest(void) {
  if (!fs_root)
    return false;

  uint32_t failures_before = vfs_selftest_failures;

  /* 1. Cold leaf behind a hot prefix: the walk must stop at the leaf and
   *    hand the parent back, both resolution forms must agree, and the
   *    resumed walk must still cache the full path. */
  vfs_node_t *base = vfs_mock_add("presume_base", FS_DIRECTORY, 0755);
  vfs_node_t *d1 = vfs_mock_add("presume_d1", FS_DIRECTORY, 0755);
  vfs_node_t *d2 = vfs_mock_add("presume_d2", FS_DIRECTORY, 0755);
  vfs_node_t *leaf = vfs_mock_add("presume_leaf", FS_FILE, 0644);
  if (!base || !d1 || !d2 || !leaf) {
    vfs_mock_release_all();
    return false;
  }
  vfs_mock_link(base, "presume_d1", d1);
  vfs_mock_link(d1, "presume_d2", d2);
  vfs_mock_link(d2, "presume_leaf", leaf);

  const char cold_path[] = "presume_d1/presume_d2/presume_leaf";
  vfs_node_t *warm = vfs_resolve_path_at(base, cold_path);
  vfs_selftest_expect(warm == leaf, "resume fixture resolves before the test");
  if (warm)
    vfs_close(warm);

  /* Keep the prefix hot in the dentry cache, make the leaf cold. */
  vfs_path_cache_invalidate();
  vfs_exec_profile_invalidate();
  elf_meta_invalidate();
  vfs_dentry_invalidate(d2, "presume_leaf");

  struct vfs_walk_resume probe = {0};
  vfs_node_t *partial = vfs_lookup_cached_path(base, cold_path, &probe);
  vfs_selftest_expect(partial == NULL && probe.node == d2 &&
                          probe.path && strcmp(probe.path, "presume_leaf") == 0,
                      "cold leaf stops the walk and hands back the prefix");
  if (probe.node)
    vfs_close(probe.node);

  vfs_dentry_invalidate(d2, "presume_leaf");
  vfs_node_t *resumed_hit = vfs_resolve_path_at(base, cold_path);

  vfs_node_t *pc_hit =
      resumed_hit == leaf ? vfs_path_cache_lookup(base, cold_path) : NULL;
  vfs_selftest_expect(pc_hit == leaf,
                      "resumed walk still caches the full path");
  if (pc_hit)
    vfs_close(pc_hit);

  vfs_path_cache_invalidate();
  vfs_exec_profile_invalidate();
  elf_meta_invalidate();
  vfs_dentry_invalidate(d2, "presume_leaf");
  vfs_resolve_force_restart = true;
  vfs_node_t *restart_hit = vfs_resolve_path_at(base, cold_path);
  vfs_resolve_force_restart = false;

  vfs_selftest_expect(resumed_hit == leaf && restart_hit == leaf,
                      "resumed and restart walks agree on a cold leaf");
  if (resumed_hit)
    vfs_close(resumed_hit);
  if (restart_hit)
    vfs_close(restart_hit);

  vfs_mock_release(base);

  /* 2. A relative symlink target with '..' must climb past the resume point.
   *    Only the restart from the top can do that (the ancestors are not on
   *    the stack), and it must still produce the ordinary walk's result. */
  vfs_node_t *sbase = vfs_mock_add("presume_sbase", FS_DIRECTORY, 0755);
  vfs_node_t *s1 = vfs_mock_add("presume_s1", FS_DIRECTORY, 0755);
  vfs_node_t *s2 = vfs_mock_add("presume_s2", FS_DIRECTORY, 0755);
  vfs_node_t *link = vfs_mock_add("presume_link", FS_SYMLINK, 0777);
  vfs_node_t *target = vfs_mock_add("presume_target", FS_FILE, 0644);
  if (!sbase || !s1 || !s2 || !link || !target) {
    vfs_mock_release_all();
    return false;
  }
  vfs_mock_link(sbase, "presume_s1", s1);
  vfs_mock_link(sbase, "presume_s2", s2);
  vfs_mock_link(s1, "presume_link", link);
  vfs_mock_link(s2, "presume_target", target);
  ((struct vfs_mock_node *)link->device)->link_target =
      "../presume_s2/presume_target";

  const char link_path[] = "presume_s1/presume_link";
  vfs_node_t *warm_link = vfs_resolve_path_at(sbase, link_path);
  vfs_selftest_expect(warm_link == target,
                      "symlink fixture resolves through '..' before the test");
  if (warm_link)
    vfs_close(warm_link);

  vfs_path_cache_invalidate();
  vfs_exec_profile_invalidate();
  elf_meta_invalidate();
  struct vfs_walk_resume lprobe = {0};
  vfs_node_t *lpartial = vfs_lookup_cached_path(sbase, link_path, &lprobe);
  vfs_selftest_expect(lpartial == NULL && lprobe.node == s1 &&
                          lprobe.path && strcmp(lprobe.path, "presume_link") == 0,
                      "symlink stops the walk and hands back the prefix");
  if (lprobe.node)
    vfs_close(lprobe.node);

  vfs_node_t *resumed_link = vfs_resolve_path_at(sbase, link_path);
  vfs_selftest_expect(resumed_link == target,
                      "resumed walk climbs '..' past the prefix");
  if (resumed_link)
    vfs_close(resumed_link);

  vfs_path_cache_invalidate();
  vfs_exec_profile_invalidate();
  elf_meta_invalidate();
  vfs_resolve_force_restart = true;
  vfs_node_t *restart_link = vfs_resolve_path_at(sbase, link_path);
  vfs_resolve_force_restart = false;
  vfs_selftest_expect(restart_link == target,
                      "forced restart agrees on the symlink path");
  if (restart_link)
    vfs_close(restart_link);

  vfs_mock_release(sbase);

  return vfs_selftest_failures == failures_before;
}

bool vfs_path_cache_selftest(void) {
  if (!fs_root)
    return false;

  vfs_node_t *probe = vfs_probe_node_create("vfs_selftest_probe");
  if (!probe)
    return false;

  vfs_node_t *hit;

  /* 1. A cached resolution is served until its name is invalidated. */
  vfs_path_cache_insert(fs_root, "/vfs_selftest_probe", probe);
  hit = vfs_path_cache_lookup(fs_root, "/vfs_selftest_probe");
  vfs_selftest_expect(hit == probe, "cached path resolves before invalidation");
  if (hit)
    vfs_close(hit);

  /* 2. A removal retires it on the next lookup. */
  vfs_path_invalidate_record("vfs_selftest_probe");
  hit = vfs_path_cache_lookup(fs_root, "/vfs_selftest_probe");
  vfs_selftest_expect(!hit, "removed component invalidates the cached path");
  if (hit)
    vfs_close(hit);

  /* 3. Matching is whole-component: a name that is only a substring of the
   *    cached path's components must not invalidate it. */
  vfs_path_cache_insert(fs_root, "/vfs_selftest_probe_extra", probe);
  vfs_path_invalidate_record("vfs_selftest");
  hit = vfs_path_cache_lookup(fs_root, "/vfs_selftest_probe_extra");
  vfs_selftest_expect(hit == probe,
                      "substring (non-component) leaves the entry valid");
  if (hit)
    vfs_close(hit);
  vfs_path_invalidate_record("vfs_selftest_probe_extra");
  hit = vfs_path_cache_lookup(fs_root, "/vfs_selftest_probe_extra");
  vfs_selftest_expect(!hit, "whole component invalidates the cached path");
  if (hit)
    vfs_close(hit);

  /* 4. Removing an interior directory invalidates paths resolved through it. */
  vfs_path_cache_insert(fs_root, "/vfs_selftest_dir/child", probe);
  vfs_path_invalidate_record("vfs_selftest_dir");
  hit = vfs_path_cache_lookup(fs_root, "/vfs_selftest_dir/child");
  vfs_selftest_expect(!hit,
                      "interior directory component invalidates long path");
  if (hit)
    vfs_close(hit);

  /* 5. An entry older than the log window fails closed. */
  vfs_path_cache_insert(fs_root, "/vfs_selftest_ring", probe);
  for (uint32_t i = 0; i < VFS_PATH_INVAL_LOG_SIZE + 4; i++) {
    char name[32];
    vfs_selftest_make_name(name, i);
    vfs_path_invalidate_record(name);
  }
  hit = vfs_path_cache_lookup(fs_root, "/vfs_selftest_ring");
  vfs_selftest_expect(!hit, "entry older than the invalidation log fails closed");
  if (hit)
    vfs_close(hit);

  /* 6. Entries inserted after the wrap are usable again. */
  vfs_path_cache_insert(fs_root, "/vfs_selftest_fresh", probe);
  hit = vfs_path_cache_lookup(fs_root, "/vfs_selftest_fresh");
  vfs_selftest_expect(hit == probe, "entry inserted after the wrap resolves");
  if (hit)
    vfs_close(hit);

  /* 7. Repeated cached lookup acquires a caller reference. */
  vfs_path_cache_insert(fs_root, "/vfs_selftest_rcu", probe);
  hit = vfs_path_cache_lookup(fs_root, "/vfs_selftest_rcu");
  vfs_selftest_expect(hit == probe, "cached lookup resolves probe with reference");
  if (hit)
    vfs_close(hit);

  vfs_path_cache_drop(fs_root, "/vfs_selftest_probe");
  vfs_path_cache_drop(fs_root, "/vfs_selftest_probe_extra");
  vfs_path_cache_drop(fs_root, "/vfs_selftest_dir/child");
  vfs_path_cache_drop(fs_root, "/vfs_selftest_ring");
  vfs_path_cache_drop(fs_root, "/vfs_selftest_fresh");
  vfs_path_cache_drop(fs_root, "/vfs_selftest_rcu");
  vfs_close(probe);
  return vfs_selftest_failures == 0;
}

void vfs_rcu_race_reclaim(struct vfs_rcu_head *head) {
  struct vfs_rcu_race_item *item =
      (struct vfs_rcu_race_item *)((uint8_t *)head -
                                   __builtin_offsetof(struct vfs_rcu_race_item,
                                                      head));
  __atomic_add_fetch(&item->calls, 1, __ATOMIC_RELAXED);
  if (item->round_total)
    __atomic_add_fetch(item->round_total, 1, __ATOMIC_RELEASE);
}
