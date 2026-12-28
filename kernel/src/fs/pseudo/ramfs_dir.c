#include "ramfs_internal.h"

typedef struct {
  char target[512];
} ramfs_symlink_t;

static int ramfs_symlink(vfs_node_t *node, char *name, char *target);
static int ramfs_readlink(vfs_node_t *node, char *buf, uint32_t size);

static int ramfs_unlink(vfs_node_t *node, char *name);
static int ramfs_rmdir(vfs_node_t *node, char *name);
static int ramfs_rename(vfs_node_t *node, char *old_name, char *new_name);

static uint32_t next_inode = 1;

static struct dirent *ramfs_readdir(vfs_node_t *node, uint64_t index) {
  if (!node || !node->device)
    return 0;
  ramfs_dir_t *dir = (ramfs_dir_t *)node->device;

  struct dirent *d = vfs_readdir_buffer();
  memset(d, 0, sizeof(struct dirent));

  if (index == 0) {
    strcpy(d->name, ".");
    d->ino = node->inode;
    d->d_type = DT_DIR;
    d->d_off = 1;
    return d;
  }
  if (index == 1) {
    strcpy(d->name, "..");
    d->ino = node->inode;
    d->d_type = DT_DIR;
    d->d_off = 2;
    return d;
  }

  /* Cookies descend in the newest-first order list. Deleting an entry does
   * not change the cookies of later entries, so an open stream can resume
   * safely during recursive unlink/rmdir. */
  vfs_dirindex_lock(dir);
  child_node_t *cursor = dir->cursor;
  child_node_t *curr;
  if (index == 2) {
    curr = dir->children;
  } else if (cursor && index == dir->cursor_cookie) {
    curr = cursor->next;
  } else {
    curr = dir->children;
    while (curr && curr->cookie >= index)
      curr = curr->next;
  }
  dir->cursor = curr;
  dir->cursor_cookie = curr ? curr->cookie : 0;

  if (curr) {
    strcpy(d->name, curr->node->name);
    d->ino = curr->node->inode;
    d->d_type = vfs_dtype(curr->node->flags);
    d->d_off = curr->cookie;
  }
  vfs_dirindex_unlock(dir);

  if (curr)
    return d;

  return 0; // End of directory
}

/* Name lookup is the shared dirindex implementation (dirindex.h); "." and
 * ".." resolve to the node itself and a found child is returned bare, both
 * exactly as the old list-walk did. */

// /dev/kmsg fallback: userspace mknod after boot (or a wiped /dev) must get
// the same handlers as the devfs pre-registered node, otherwise writes
// return 0 -> "[WRITEV] zero write ... node=kmsg" + ENOSPC.
static uint32_t ramfs_kmsg_write(struct vfs_node *node, uint32_t offset,
                                 uint32_t size, uint8_t *buffer) {
  (void)node;
  (void)offset;
  if (!buffer || !size)
    return 0;
  for (uint32_t i = 0; i < size; i++)
    kprintf("%c", ((char)buffer[i]));
  return size;
}

static uint32_t ramfs_kmsg_read(struct vfs_node *node, uint32_t offset,
                                uint32_t size, uint8_t *buffer) {
  (void)node;
  if (!buffer || !size)
    return 0;
  extern uint32_t klog_ring_read(uint32_t offset, uint32_t size,
                                 uint8_t *buffer);
  return klog_ring_read(offset, size, buffer);
}

// Helper to construct a new node linked to ramfs standard APIs
static vfs_node_t *ramfs_make_node(char *name, uint16_t perm, uint32_t type) {
  vfs_node_t *n = kmalloc(sizeof(vfs_node_t));
  if (!n)
    return 0;
  vfs_node_init(n);

  strncpy(n->name, name, VFS_NAME_MAX);
  n->mask = perm;
  n->uid = 0;
  n->gid = 0;
  n->flags = type | FS_PERSISTENT;
  n->inode = __atomic_fetch_add(&next_inode, 1, __ATOMIC_RELAXED);
  n->length = 0;
  n->impl = 0;
  n->ptr = 0;

  if (type == FS_DIRECTORY) {
    ramfs_dir_t *d = kmalloc(sizeof(ramfs_dir_t));
    if (!d) {
      kfree(n);
      return 0;
    }
    vfs_dirindex_init(d);
    n->device = d;
    n->readdir = ramfs_readdir;
    n->finddir = vfs_dirindex_finddir_ref;
  } else if (type == FS_FILE) {
    ramfs_file_t *f = kmalloc(sizeof(ramfs_file_t));
    f->data = 0;
    f->capacity = 0;
    f->data_is_pmm = 0;
    n->device = f;
    n->read = ramfs_read;
    n->write = ramfs_write;
    static const struct vfs_node_ops ramfs_file_ops = {
        .truncate = ramfs_truncate,
        .fallocate = ramfs_fallocate,
        .chmod = ramfs_chmod,
        .chown = ramfs_chown,
        .statfs = ramfs_statfs,
    };
    n->ops = &ramfs_file_ops;
  } else {
    static const struct vfs_node_ops ramfs_other_ops = {
        .chmod = ramfs_chmod,
        .chown = ramfs_chown,
        .statfs = ramfs_statfs,
    };
    n->ops = &ramfs_other_ops;
  }
  n->destroy = ramfs_destroy_node;

  return n;
}

/* Link `child` into the parent's directory index.  The wrapper is allocated
 * before the index sees the child, so an allocation failure anywhere leaves
 * the directory unchanged and reports -1 to the caller instead of the old
 * behavior of "success" plus an unreachable node. */
static bool ramfs_add_child(vfs_node_t *parent, vfs_node_t *child) {
  child_node_t *cn = kmalloc(sizeof(child_node_t));
  if (!cn)
    return false;
  cn->node = child;
  if (!vfs_dirindex_insert((ramfs_dir_t *)parent->device, cn)) {
    kfree(cn);
    return false;
  }
  return true;
}

/* Creation failed after the node existed: run the payload teardown once and
 * free the node, so a failed create does not leak inode/memory. */
static void ramfs_discard_node(vfs_node_t *n) {
  if (n->destroy)
    n->destroy(n);
  kfree(n);
}

static int ramfs_create(vfs_node_t *node, char *name, uint16_t permission) {
  if (!node || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY)
    return -1;
  if (vfs_dirindex_finddir(node, name) != 0)
    return -1; // File exists

  vfs_node_t *new_node = ramfs_make_node(name, permission, FS_FILE);
  if (!new_node)
    return -1;

  if (!ramfs_add_child(node, new_node)) {
    ramfs_discard_node(new_node);
    return -1;
  }
  return 0;
}

static int ramfs_mknod(vfs_node_t *node, char *name, uint16_t permission,
                       uint32_t flags, void *device) {
  if (!node || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY)
    return -1;
  if (vfs_dirindex_finddir(node, name) != 0)
    return -1; // Node exists

  vfs_node_t *new_node = ramfs_make_node(name, permission, flags);
  if (!new_node)
    return -1;

  new_node->device = device;
  if ((flags & 0x0F) == 0x03 && strcmp(name, "kmsg") == 0) {
    // Attach kmsg handlers to userspace-created /dev/kmsg (see devfs_init).
    new_node->read = ramfs_kmsg_read;
    new_node->write = ramfs_kmsg_write;
  }
  if (!ramfs_add_child(node, new_node)) {
    /* Deliberately not destroy(): an mknod node's device payload belongs to
     * the caller/driver, and ramfs_destroy_node() would interpret it as a
     * ramfs file when the node type is FS_FILE. */
    kfree(new_node);
    return -1;
  }
  return 0;
}

static int ramfs_mkdir(vfs_node_t *node, char *name, uint16_t permission) {
  if (!node || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY)
    return -1;
  if (vfs_dirindex_finddir(node, name) != 0)
    return -1; // Directory exists

  vfs_node_t *new_node = ramfs_make_node(name, permission, FS_DIRECTORY);
  if (!new_node)
    return -1;

  // Assign directory pointers
  static const struct vfs_node_ops ramfs_dir_ops = {
      .create = ramfs_create,
      .mkdir = ramfs_mkdir,
      .unlink = ramfs_unlink,
      .rmdir = ramfs_rmdir,
      .rename = ramfs_rename,
      .mknod = ramfs_mknod,
      .chmod = ramfs_chmod,
      .chown = ramfs_chown,
      .symlink = ramfs_symlink,
      .statfs = ramfs_statfs,
  };
  new_node->ops = &ramfs_dir_ops;

  if (!ramfs_add_child(node, new_node)) {
    ramfs_discard_node(new_node);
    return -1;
  }
  return 0;
}

static int ramfs_readlink(vfs_node_t *node, char *buf, uint32_t size) {
  if (!node || !node->device || !buf || size == 0)
    return -1;
  ramfs_symlink_t *sl = (ramfs_symlink_t *)node->device;
  uint32_t len = (uint32_t)strlen(sl->target);
  if (len > size)
    len = size;
  memcpy(buf, sl->target, len);
  return (int)len;
}

static int ramfs_symlink(vfs_node_t *node, char *name, char *target) {
  if (!node || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY)
    return -1;
  if (vfs_dirindex_finddir(node, name) != 0)
    return -1;

  vfs_node_t *child = ramfs_make_node(name, 0777, FS_SYMLINK);
  if (!child)
    return -1;

  ramfs_symlink_t *sl = kmalloc(sizeof(ramfs_symlink_t));
  if (!sl) {
    ramfs_discard_node(child);
    return -1;
  }
  strncpy(sl->target, target, 511);
  sl->target[511] = '\0';
  child->device = sl;
  child->length = (uint32_t)strlen(sl->target);
  static const struct vfs_node_ops ramfs_symlink_ops = {
      .chmod = ramfs_chmod,
      .chown = ramfs_chown,
      .statfs = ramfs_statfs,
      .readlink = ramfs_readlink,
  };
  child->ops = &ramfs_symlink_ops;

  if (!ramfs_add_child(node, child)) {
    ramfs_discard_node(child);
    return -1;
  }
  return 0;
}

int ramfs_chmod(vfs_node_t *node, uint16_t permission) {
  if (!node)
    return -1;
  node->mask = permission & 0x0FFF;
  return 0;
}

int ramfs_chown(vfs_node_t *node, uint32_t uid, uint32_t gid) {
  if (!node)
    return -1;
  node->uid = uid;
  node->gid = gid;
  return 0;
}

// ramfs_unlink: Remove a file from a directory
static int ramfs_unlink(vfs_node_t *node, char *name) {
  if (!node || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY || !node->device)
    return -1;

  ramfs_dir_t *dir = (ramfs_dir_t *)node->device;

  vfs_dirindex_lock(dir);
  child_node_t *curr = vfs_dirindex_find_locked(dir, name);
  if (!curr) {
    vfs_dirindex_unlock(dir);
    return -1;
  }
  // Don't allow unlinking directories via unlink
  if ((curr->node->flags & FS_TYPE_MASK) == FS_DIRECTORY) {
    vfs_dirindex_unlock(dir);
    return -1; // EISDIR
  }
  vfs_dirindex_detach_locked(dir, curr);
  vfs_dirindex_unlock(dir);

  /* Descriptors and mappings may still reference the node: mark deleted and
   * drop the directory's ownership reference; the last close releases the
   * file data and the node itself. Both run outside the index lock. */
  curr->node->flags |= FS_DELETED;
  vfs_close(curr->node);
  kfree(curr);
  return 0;
}

static int ramfs_rmdir(vfs_node_t *node, char *name) {
  if (!node || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY || !node->device)
    return -1;
  ramfs_dir_t *dir = (ramfs_dir_t *)node->device;

  vfs_dirindex_lock(dir);
  child_node_t *curr = vfs_dirindex_find_locked(dir, name);
  if (!curr || (curr->node->flags & FS_TYPE_MASK) != FS_DIRECTORY ||
      !curr->node->device) {
    vfs_dirindex_unlock(dir);
    return -1;
  }
  /* Emptiness is the child index's count.  Nesting the child's lock under
   * the parent's (depth order, the only nesting in this backend) makes the
   * check atomic against a concurrent create inside the child. */
  vfs_dirindex_t *child_di = vfs_dirindex_of(curr->node);
  vfs_dirindex_lock(child_di);
  bool empty = child_di->count == 0;
  if (empty)
    vfs_dirindex_detach_locked(dir, curr);
  vfs_dirindex_unlock(child_di);
  vfs_dirindex_unlock(dir);
  if (!empty)
    return -1;

  curr->node->flags |= FS_DELETED;
  vfs_close(curr->node);
  kfree(curr);
  return 0;
}

// ramfs_rename: Rename a file within the same directory
static int ramfs_rename(vfs_node_t *node, char *old_name, char *new_name) {
  if (!node || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY || !node->device)
    return -1;

  // Check that new_name doesn't already exist
  if (vfs_dirindex_finddir(node, new_name) != 0) {
    // If target exists, unlink it first (overwrite semantics per POSIX)
    vfs_node_t *target = vfs_dirindex_finddir(node, new_name);
    if (target && (target->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
      ramfs_unlink(node, new_name);
    } else {
      return -1; // Can't overwrite a directory
    }
  }

  vfs_node_t *child = vfs_dirindex_finddir(node, old_name);
  if (!child)
    return -1; // Source not found

  /* Re-key the entry in the hash under the same lock as the lookup, so a
   * concurrent find cannot see the node under its old bucket and name at
   * once. */
  ramfs_dir_t *dir = (ramfs_dir_t *)node->device;
  vfs_dirindex_lock(dir);
  child_node_t *entry = vfs_dirindex_find_locked(dir, old_name);
  if (entry)
    vfs_dirindex_rename_locked(dir, entry, new_name);
  vfs_dirindex_unlock(dir);
  return entry ? 0 : -1;
}

// Public APIs

void ramfs_init(void) {
  next_inode = 1;
  // Create the root directory
  vfs_node_t *root = ramfs_make_node("/", 0755, FS_DIRECTORY);
  // Bind APIs
  static const struct vfs_node_ops ramfs_root_dir_ops = {
      .create = ramfs_create,
      .mkdir = ramfs_mkdir,
      .unlink = ramfs_unlink,
      .rmdir = ramfs_rmdir,
      .rename = ramfs_rename,
      .mknod = ramfs_mknod,
      .chmod = ramfs_chmod,
      .chown = ramfs_chown,
      .symlink = ramfs_symlink,
      .statfs = ramfs_statfs,
  };
  root->ops = &ramfs_root_dir_ops;

  fs_root = root;

  // Automatically create /dev and /tmp for early boot
  // (ext2 will provide the real /dev and /tmp after mounting)
  ramfs_mkdir(fs_root, "dev", 0755);
  ramfs_mkdir(fs_root, "tmp", 0777);
}

void ramfs_mount_node(vfs_node_t *root, vfs_node_t *node) {
  if (!root || !node)
    return;
  if ((root->flags & FS_TYPE_MASK) != FS_DIRECTORY)
    return;

  if (vfs_dirindex_finddir(root, node->name) != NULL)
    return;

  /* Hand-built pseudo-filesystem nodes need real inode identities too.
   * libudev's path walk compares inode/mount pairs to detect directory
   * boundaries; zero for every sysfs directory collapses that walk. */
  uint32_t type = node->flags & FS_TYPE_MASK;
  if (!node->inode && (type == FS_DIRECTORY || type == FS_FILE ||
                      type == FS_SYMLINK))
    node->inode = __atomic_fetch_add(&next_inode, 1, __ATOMIC_RELAXED);

  /* statfs is filesystem-level, but the VFS dispatches it per-node. Children
   * attached here are usually hand-built (procfs/sysfs leaves, /dev nodes)
   * with no handler of their own, so statfs() on e.g. /proc/meminfo fell
   * through to the fake 2 GiB fallback. Inherit the containing filesystem's
   * handler. The second clause covers dirs built via ramfs_mount_on()
   * (generic ramfs_statfs) being grafted under a pseudo root with its own
   * magic (proc/sysfs): they must report the parent's magic, not ramfs'. */
  if (VFS_OP(root, statfs) && (!VFS_OP(node, statfs) ||
                       (VFS_OP(node, statfs) == ramfs_statfs &&
                        VFS_OP(root, statfs) != ramfs_statfs))) {
    static struct vfs_node_ops ramfs_node_inherit_ops[16];
    static size_t ramfs_node_inherit_count;
    statfs_type_t sfs = root->ops->statfs;
    if (!node->ops) {
      node->ops = root->ops;
    } else {
      const struct vfs_node_ops *chosen = NULL;
      for (size_t i = 0; i < ramfs_node_inherit_count; i++) {
        if (ramfs_node_inherit_ops[i].statfs == sfs &&
            ramfs_node_inherit_ops[i].create == node->ops->create &&
            ramfs_node_inherit_ops[i].truncate == node->ops->truncate &&
            ramfs_node_inherit_ops[i].readlink == node->ops->readlink &&
            ramfs_node_inherit_ops[i].get_nlink == node->ops->get_nlink) {
          chosen = &ramfs_node_inherit_ops[i];
          break;
        }
      }
      if (!chosen && ramfs_node_inherit_count < 16) {
        struct vfs_node_ops *slot = &ramfs_node_inherit_ops[ramfs_node_inherit_count++];
        *slot = *node->ops;
        slot->statfs = sfs;
        chosen = slot;
      }
      if (chosen)
        node->ops = chosen;
    }
  }

  ramfs_add_child(root, node);
}
void ramfs_mount_on(vfs_node_t *node) {
  if (!node)
    return;
  if (!node->inode)
    node->inode = __atomic_fetch_add(&next_inode, 1, __ATOMIC_RELAXED);

  // Initialize a ramfs directory structure
  ramfs_dir_t *dir = kmalloc(sizeof(ramfs_dir_t));
  if (!dir)
    return;
  memset(dir, 0, sizeof(ramfs_dir_t));
  vfs_dirindex_init(dir);

  // Transform the existing node into a ramfs directory
  node->device = dir;
  node->destroy = ramfs_destroy_node;
  node->flags = (node->flags & ~0x07) | FS_DIRECTORY | FS_PERSISTENT;

  node->read = 0;
  node->write = 0;
  node->readdir = ramfs_readdir;
  node->finddir = vfs_dirindex_finddir_ref;
  static const struct vfs_node_ops ramfs_mount_dir_ops = {
      .create = ramfs_create,
      .mkdir = ramfs_mkdir,
      .unlink = ramfs_unlink,
      .rmdir = ramfs_rmdir,
      .rename = ramfs_rename,
      .mknod = ramfs_mknod,
      .chmod = ramfs_chmod,
      .chown = ramfs_chown,
      .symlink = ramfs_symlink,
      .statfs = ramfs_statfs,
  };
  if (node->ops && VFS_OP(node, statfs) && VFS_OP(node, statfs) != ramfs_statfs) {
    static struct vfs_node_ops ramfs_custom_ops[8];
    static size_t ramfs_custom_count;
    statfs_type_t sfs = node->ops->statfs;
    const struct vfs_node_ops *chosen = &ramfs_mount_dir_ops;
    for (size_t i = 0; i < ramfs_custom_count; i++) {
      if (ramfs_custom_ops[i].statfs == sfs) {
        chosen = &ramfs_custom_ops[i];
        break;
      }
    }
    if (chosen == &ramfs_mount_dir_ops && ramfs_custom_count < 8) {
      struct vfs_node_ops *slot = &ramfs_custom_ops[ramfs_custom_count++];
      *slot = ramfs_mount_dir_ops;
      slot->statfs = sfs;
      chosen = slot;
    }
    node->ops = chosen;
  } else {
    node->ops = &ramfs_mount_dir_ops;
  }
}

void ramfs_mount_at_type(const char *path, const char *dev_name, const char *fs_type) {
  vfs_node_t *mountpoint = vfs_resolve_path((char *)path);
  if (!mountpoint) {
    // If it doesn't exist, try to create it in the root (legacy fallback)
    if (fs_root && VFS_OP(fs_root, mkdir)) {
      fs_root->ops->mkdir(fs_root, (char *)(path + (path[0] == '/' ? 1 : 0)), 0755);
      mountpoint = vfs_resolve_path((char *)path);
    }
  }

  if (mountpoint) {
    vfs_node_t *ram_root = kmalloc(sizeof(vfs_node_t));
    vfs_node_init(ram_root);
    /* A mount hides the covered directory's permissions. New ramfs roots
     * must be searchable by unprivileged services (notably SDDM probing
     * /dev/dri); vfs_node_init leaves the mode at zero. */
    ram_root->mask = 0755;
    const char *name = path;
    const char *last_slash = 0;
    for (const char *p = path; *p; p++)
      if (*p == '/')
        last_slash = p;
    if (last_slash)
      name = last_slash + 1;
    strncpy(ram_root->name, name, VFS_NAME_MAX);

    ramfs_mount_on(ram_root);
    vfs_mount_ex(mountpoint, ram_root, dev_name, fs_type, path);
    vfs_close(mountpoint);
  }
}

void ramfs_mount_at(char *path) {
  ramfs_mount_at_type(path, "ramfs", "ramfs");
}
