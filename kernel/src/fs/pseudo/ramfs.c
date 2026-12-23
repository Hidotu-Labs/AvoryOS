#include <ascension/fs/ramfs.h>
#include "console/klog.h"
#include "lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/sched/sched.h>
#include "arch/uaccess.h"

static uint32_t next_inode = 1;
static uint32_t ramfs_bad_free_reports;

#define RAMFS_MAGIC 0x858458f6

static int ramfs_statfs(vfs_node_t *node, struct statfs_buf *buf) {
  (void)node;
  if (!buf)
    return -1;
  uint64_t total_bytes = pmm_get_usable_memory();
  uint64_t free_pages = (uint64_t)pmm_get_free_pages();
  uint64_t total_pages = total_bytes / 4096;
  uint64_t free_p = free_pages > total_pages ? total_pages : free_pages;
  buf->f_type = RAMFS_MAGIC;
  buf->f_bsize = 4096;
  buf->f_blocks = (int64_t)total_pages;
  buf->f_bfree = (int64_t)free_p;
  buf->f_bavail = (int64_t)free_p;
  buf->f_files = 65536;
  buf->f_ffree = 32768;
  buf->f_fsid[0] = 0;
  buf->f_fsid[1] = 0;
  buf->f_namelen = 255;
  buf->f_frsize = 4096;
  buf->f_flags = 0;
  return 0;
}

void ramfs_free_file_data(ramfs_file_t *file) {
  if (!file || !file->data)
    return;

  if (file->data_is_pmm) {
    uint64_t hhdm = pmm_get_hhdm_offset();
    size_t pages = ((uint64_t)file->capacity + 4095) / 4096;
    uint64_t phys = (uint64_t)file->data - hhdm;

    /* Pages whose reference already reached zero were returned to the PMM by
     * another owner (concurrent resize, stale device pointer, double close).
     * Releasing the whole rounded block anyway decremented pages that no
     * longer belong to this file - and once such a frame was recycled,
     * pmm_free_pages() walked its new owner's reference down to zero and
     * handed a live page back to the buddy allocator.  Report the ownership
     * loss, then release only the pages this file still owns. */
    bool ownership_lost = false;
    for (size_t i = 0; i < pages; i++) {
      if (pmm_get_ref((void *)(phys + i * 4096)) != 0)
        continue;
      ownership_lost = true;
      if (__atomic_add_fetch(&ramfs_bad_free_reports, 1,
                             __ATOMIC_RELAXED) <= 8) {
        struct thread *t = sched_get_current();
        kprintf("%s", ("[RAMFS] backing ownership lost before free phys="));
        kprintf("0x%016llX", (unsigned long long)(phys));
        kprintf("%s", (" capacity=")); kprintf("%llu", (unsigned long long)(file->capacity));
        kprintf("%s", (" zero_ref_page=")); kprintf("%llu", (unsigned long long)(i));
        kprintf("%s", (" caller="));
        kprintf("0x%016llX", (unsigned long long)((uint64_t)__builtin_return_address(0)));
        kprintf("%s", (" tid=")); kprintf("%llu", (unsigned long long)(t ? t->tid : 0));
        kprintf("%s", (" comm=")); kprintf("%s", (t ? t->comm : "?"));
        kprintf("%s", ("\n"));
      }
    }

    klog_ramfs_free(file->data, file->capacity, true, pages);

    if (!ownership_lost) {
      pmm_free_pages((void *)phys, pages);
    } else {
      for (size_t i = 0; i < pages; i++) {
        void *page = (void *)(phys + i * 4096);
        /* Re-check: the reference may have dropped between the scan and the
         * release.  pmm_decref() refuses a zero reference and skips frames
         * already on the buddy free list. */
        if (pmm_get_ref(page) != 0)
          pmm_decref(page);
      }
    }
  } else {
    klog_ramfs_free(file->data, file->capacity, false, 0);
    kfree(file->data);
  }

  file->data = NULL;
  file->capacity = 0;
  file->data_is_pmm = 0;
}

typedef struct {
  char target[512];
} ramfs_symlink_t;

static void ramfs_destroy_node(vfs_node_t *node);
static int ramfs_symlink(vfs_node_t *node, char *name, char *target);
static int ramfs_readlink(vfs_node_t *node, char *buf, uint32_t size);

/* Release the filesystem-private payload of a node whose name is gone.
 * Called once, either directly from vfs_node_retire() when no reference is
 * left, or from vfs_close() when the last descriptor closes. */
static void ramfs_destroy_node(vfs_node_t *node) {
  if (!node || !node->device)
    return;

  uint32_t type = node->flags & FS_TYPE_MASK;
  if (type == FS_FILE) {
    ramfs_file_t *file = (ramfs_file_t *)node->device;
    ramfs_free_file_data(file);
    kfree(file);
  } else if (type == FS_DIRECTORY) {
    ramfs_dir_t *dir = (ramfs_dir_t *)node->device;
    child_node_t *c = dir->children;
    while (c) {
      child_node_t *next = c->next;
      kfree(c);
      c = next;
    }
    vfs_dirindex_destroy(dir); /* bucket array; wrappers freed above */
    kfree(dir);
  } else if (type == FS_SYMLINK) {
    kfree(node->device);
  }
  node->device = NULL;
}

// VFS Implementations

uint32_t ramfs_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                    uint8_t *buffer) {
  if (!node || !node->device)
    return 0;

  ramfs_file_t *file = (ramfs_file_t *)node->device;
  if (offset >= node->length)
    return 0;

  if (offset + size > node->length) {
    size = node->length - offset;
  }

  if (is_user_ptr((uint64_t)buffer)) {
    unsigned long uncopied = copy_to_user(buffer, file->data + offset, size);
    if (uncopied > 0) {
      uint32_t copied = size - (uint32_t)uncopied;
      return copied > 0 ? copied : (uint32_t)-14;
    }
  } else {
    memcpy(buffer, file->data + offset, size);
  }
  return size;
}

static uint8_t *ramfs_alloc_buffer(ramfs_file_t *file, uint32_t req_cap, uint32_t *out_cap, uint8_t *out_is_pmm) {
  if (file->data_is_pmm || req_cap >= 4096) {
    uint32_t aligned_cap = (req_cap + 4095) & ~4095U;
    if (aligned_cap < 4096)
      aligned_cap = 4096;
    size_t pages = aligned_cap / 4096;
    void *phys = pmm_alloc_pages(pages);
    if (phys) {
      uint64_t hhdm = pmm_get_hhdm_offset();
      *out_cap = aligned_cap;
      *out_is_pmm = 1;
      uint8_t *data = (uint8_t *)((uint64_t)phys + hhdm);
      /* RAM may return recycled frames. Files expose every byte below their
       * length, including sparse gaps created by writes at a nonzero offset,
       * and memfd mappings can expose the unused tail of this allocation. */
      memset(data, 0, aligned_cap);
      return data;
    }
  }

  *out_cap = req_cap;
  *out_is_pmm = 0;
  uint8_t *data = (uint8_t *)kmalloc(req_cap);
  if (data)
    memset(data, 0, req_cap);
  return data;
}

uint32_t ramfs_write(vfs_node_t *node, uint32_t offset, uint32_t size,
                     uint8_t *buffer) {
  if (!node || !node->device || !buffer)
    return (uint32_t)-14;
  if (size == 0)
    return 0;

  ramfs_file_t *file = (ramfs_file_t *)node->device;

  // Auto-resize buffer if needed
  if (offset + size > file->capacity) {
    uint32_t req_cap = (offset + size) * 2; // Double the required size
    if (req_cap < 512)
      req_cap = 512;
    if ((node->flags & FS_TYPE_MASK) == FS_PIPE) {
      if (req_cap > 65536)
        req_cap = 65536;
      if (offset + size > req_cap)
        req_cap = offset + size;
    }

    uint32_t new_cap = 0;
    uint8_t new_is_pmm = 0;
    uint8_t *new_data = ramfs_alloc_buffer(file, req_cap, &new_cap, &new_is_pmm);
    if (!new_data)
      return (uint32_t)-12; // ENOMEM: propagate instead of zero-write

    if (file->data) {
      uint32_t copy_len = node->length < file->capacity ? node->length : file->capacity;
      memcpy(new_data, file->data, copy_len);
      ramfs_free_file_data(file);
    }
    file->data = new_data;
    file->capacity = new_cap;
    file->data_is_pmm = new_is_pmm;
  }

  /* POSIX file writes leave a zero-filled hole when they start past EOF.
   * This also matters after a truncate shrinks a file without releasing its
   * capacity: bytes left behind by the old contents must not reappear. */
  if (offset > node->length)
    memset(file->data + node->length, 0, offset - node->length);

  if (is_user_ptr((uint64_t)buffer)) {
    unsigned long uncopied = copy_from_user(file->data + offset, buffer, size);
    if (uncopied > 0) {
      uint32_t copied = size - (uint32_t)uncopied;
      if (offset + copied > node->length) {
        node->length = offset + copied;
      }
      return copied > 0 ? copied : (uint32_t)-14;
    }
  } else {
    memcpy(file->data + offset, buffer, size);
  }
  if (offset + size > node->length) {
    node->length = offset + size;
  }

  return size;
}

int ramfs_truncate(vfs_node_t *node, uint32_t new_len) {
  if (!node || (node->flags & FS_TYPE_MASK) != FS_FILE || !node->device)
    return -1;

  ramfs_file_t *file = (ramfs_file_t *)node->device;
  if (new_len == 0) {
    if (file->data) {
      ramfs_free_file_data(file);
    }
    node->length = 0;
    return 0;
  }

  if (new_len > file->capacity) {
    uint32_t new_cap = 0;
    uint8_t new_is_pmm = 0;
    uint8_t *new_data = ramfs_alloc_buffer(file, new_len, &new_cap, &new_is_pmm);
    if (!new_data)
      return -12; // ENOMEM: -1 would surface as EPERM in userspace
    if (file->data) {
      uint32_t copy_len = node->length < file->capacity ? node->length : file->capacity;
      memcpy(new_data, file->data, copy_len);
      ramfs_free_file_data(file);
    }
    if (new_cap > node->length)
      memset(new_data + node->length, 0, new_cap - node->length);
    file->data = new_data;
    file->capacity = new_cap;
    file->data_is_pmm = new_is_pmm;
  } else if (new_len > node->length) {
    memset(file->data + node->length, 0, new_len - node->length);
  }

  node->length = new_len;
  return 0;
}

int ramfs_fallocate(vfs_node_t *node, int mode, uint32_t offset, uint32_t len) {
  if (!node || (node->flags & FS_TYPE_MASK) != FS_FILE || !node->device)
    return -1;

  ramfs_file_t *file = (ramfs_file_t *)node->device;
  uint64_t needed64 = (uint64_t)offset + (uint64_t)len;
  if (needed64 > 0xFFFFFFFFULL)
    return -1;
  uint32_t needed = (uint32_t)needed64;

  klog_debugf("[RAMFS] fallocate node=%s mode=%llu offset=%llu len=%llu old_len=%llu old_cap=%llu old_pmm=%llu needed=%llu\n",
              node->name, (unsigned long long)mode, (unsigned long long)offset,
              (unsigned long long)len, (unsigned long long)node->length,
              (unsigned long long)file->capacity, (unsigned long long)file->data_is_pmm,
              (unsigned long long)needed);

  if (needed > file->capacity) {
    uint32_t new_cap = 0;
    uint8_t new_is_pmm = 0;
    uint8_t *new_data = ramfs_alloc_buffer(file, needed, &new_cap, &new_is_pmm);
    if (!new_data)
      return -12; // ENOMEM: -1 would surface as EPERM in userspace
    if (file->data) {
      uint32_t copy_len = node->length < file->capacity ? node->length : file->capacity;
      memcpy(new_data, file->data, copy_len);
      ramfs_free_file_data(file);
    }
    // Zero initialize new capacity range
    if (new_cap > node->length)
      memset(new_data + node->length, 0, new_cap - node->length);
    file->data = new_data;
    file->capacity = new_cap;
    file->data_is_pmm = new_is_pmm;
  }

  // mode 1 is FALLOC_FL_KEEP_SIZE
  if (!(mode & 0x01)) {
    if (needed > node->length) {
      node->length = needed;
    }
  }

  return 0;
}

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
    n->truncate = ramfs_truncate;
    n->fallocate = ramfs_fallocate;
  }

  n->chmod = ramfs_chmod;
  n->chown = ramfs_chown;
  n->destroy = ramfs_destroy_node;
  n->statfs = ramfs_statfs;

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

static int ramfs_unlink(vfs_node_t *node, char *name);
static int ramfs_rmdir(vfs_node_t *node, char *name);
static int ramfs_rename(vfs_node_t *node, char *old_name, char *new_name);

static int ramfs_mkdir(vfs_node_t *node, char *name, uint16_t permission) {
  if (!node || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY)
    return -1;
  if (vfs_dirindex_finddir(node, name) != 0)
    return -1; // Directory exists

  vfs_node_t *new_node = ramfs_make_node(name, permission, FS_DIRECTORY);
  if (!new_node)
    return -1;

  // Assign directory pointers
  new_node->create = ramfs_create;
  new_node->mkdir = ramfs_mkdir;
  new_node->unlink = ramfs_unlink;
  new_node->rmdir = ramfs_rmdir;
  new_node->rename = ramfs_rename;
  new_node->mknod = ramfs_mknod;
  new_node->chmod = ramfs_chmod;
  new_node->chown = ramfs_chown;
  new_node->symlink = ramfs_symlink;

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
  child->readlink = ramfs_readlink;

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
  root->create = ramfs_create;
  root->mkdir = ramfs_mkdir;
  root->unlink = ramfs_unlink;
  root->rmdir = ramfs_rmdir;
  root->rename = ramfs_rename;
  root->mknod = ramfs_mknod;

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
  if (root->statfs && (!node->statfs ||
                       (node->statfs == ramfs_statfs &&
                        root->statfs != ramfs_statfs)))
    node->statfs = root->statfs;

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
  node->create = ramfs_create;
  node->mkdir = ramfs_mkdir;
  node->unlink = ramfs_unlink;
  node->rmdir = ramfs_rmdir;
  node->rename = ramfs_rename;
  node->mknod = ramfs_mknod;
  node->chmod = ramfs_chmod;
  node->chown = ramfs_chown;
  node->symlink = ramfs_symlink;
  if (!node->statfs)
    node->statfs = ramfs_statfs;
}

void ramfs_mount_at_type(const char *path, const char *dev_name, const char *fs_type) {
  vfs_node_t *mountpoint = vfs_resolve_path((char *)path);
  if (!mountpoint) {
    // If it doesn't exist, try to create it in the root (legacy fallback)
    if (fs_root && fs_root->mkdir) {
      fs_root->mkdir(fs_root, (char *)(path + (path[0] == '/' ? 1 : 0)), 0755);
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
