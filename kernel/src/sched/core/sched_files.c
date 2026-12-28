#include <ascension/sched/capability.h>
#include <ascension/sched/pid_namespace.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/sched_internal.h>
#include "../../console/klog.h"
#include <ascension/fs/vfs.h>
#include "../../lib/string.h"
#include "lock/spinlock.h"
#include <ascension/mm/heap.h>

/* Keep fd_table/thread/VFS layouts unchanged: identity storage is allocated
 * lazily per 64-fd chunk under files->lock and freed on table destroy. */
static uint64_t next_description_id;

struct vfs_node *fd_reserved_get_locked(const struct fd_table *files, int fd) {
  if (!files || fd < 0 || fd >= MAX_FDS)
    return NULL;
  struct vfs_node **chunk = files->reserved_chunks[(uint32_t)fd >> FD_META_CHUNK_SHIFT];
  return chunk ? chunk[(uint32_t)fd & FD_META_CHUNK_MASK] : NULL;
}

bool fd_reserved_set_locked(struct fd_table *files, int fd, struct vfs_node *node) {
  if (!files || fd < 0 || fd >= MAX_FDS)
    return false;
  uint32_t ci = (uint32_t)fd >> FD_META_CHUNK_SHIFT;
  uint32_t idx = (uint32_t)fd & FD_META_CHUNK_MASK;
  struct vfs_node **chunk = files->reserved_chunks[ci];
  if (!chunk) {
    if (!node)
      return true;
    chunk = kcalloc(FD_META_CHUNK_SIZE, sizeof(*chunk));
    if (!chunk)
      return false;
    files->reserved_chunks[ci] = chunk;
  }
  chunk[idx] = node;
  return true;
}

struct vfs_node *fd_reserved_take_locked(struct fd_table *files, int fd) {
  if (!files || fd < 0 || fd >= MAX_FDS)
    return NULL;
  struct vfs_node **chunk = files->reserved_chunks[(uint32_t)fd >> FD_META_CHUNK_SHIFT];
  if (!chunk)
    return NULL;
  uint32_t idx = (uint32_t)fd & FD_META_CHUNK_MASK;
  struct vfs_node *node = chunk[idx];
  chunk[idx] = NULL;
  return node;
}

static uint64_t *fd_desc_id_slot_locked(struct fd_table *files, int fd, bool alloc) {
  if (!files || fd < 0 || fd >= MAX_FDS)
    return NULL;
  uint32_t ci = (uint32_t)fd >> FD_META_CHUNK_SHIFT;
  uint32_t idx = (uint32_t)fd & FD_META_CHUNK_MASK;
  uint64_t *chunk = files->desc_id_chunks[ci];
  if (!chunk) {
    if (!alloc)
      return NULL;
    chunk = kcalloc(FD_META_CHUNK_SIZE, sizeof(*chunk));
    if (!chunk)
      return NULL;
    files->desc_id_chunks[ci] = chunk;
  }
  return &chunk[idx];
}

/* Caller holds files->lock. Zero means a new, as-yet-unobserved description.
 * IDs survive dup/fork/SCM_RIGHTS without pointers or extra lifetime references. */
static uint64_t fd_table_description_id_locked(struct fd_table *files, int fd) {
  if (!files || fd < 0 || (uint32_t)fd >= files->capacity)
    return 0;
  uint64_t *id = fd_desc_id_slot_locked(files, fd, true);
  if (!id)
    return 0;
  if (!*id) {
    do {
      *id = __atomic_add_fetch(&next_description_id, 1, __ATOMIC_RELAXED);
    } while (!*id);
  }
  return *id;
}

uint64_t fd_description_id_locked(struct thread *t, int fd) {
  if (!t)
    return 0;
  return fd_table_description_id_locked(t->files, fd);
}

void fd_description_set_locked(struct thread *t, int fd, uint64_t id) {
  if (t && t->files && fd >= 0 && (uint32_t)fd < t->files->capacity) {
    uint64_t *slot = fd_desc_id_slot_locked(t->files, fd, id != 0);
    if (slot)
      *slot = id;
  }
}

static struct fd_table *fd_table_create(void) {
  size_t initial_bytes = sizeof(struct fd_table) + (size_t)FD_INITIAL_CAPACITY * 32;
  struct fd_table *files = kmalloc(initial_bytes);
  if (!files)
    return NULL;
  memset(files, 0, initial_bytes);

  uint8_t *buf = (uint8_t *)(files + 1);
  files->array_buf = NULL; // inline
  files->fds = (vfs_node_t **)buf;
  files->fd_offsets = (uint64_t *)(files->fds + FD_INITIAL_CAPACITY);
  files->fd_flags = (uint64_t *)(files->fd_offsets + FD_INITIAL_CAPACITY);
  files->fd_paths = (struct fd_path **)(files->fd_flags + FD_INITIAL_CAPACITY);
  files->capacity = FD_INITIAL_CAPACITY;
  files->ref_count = 1;
  spinlock_init(&files->lock);
  return files;
}

struct fd_retired_buf {
  void *buf;
  struct fd_retired_buf *next;
};

static void fd_retire_buf_locked(struct fd_table *files, void *old_buf) {
  if (!old_buf)
    return;
  if (files->ref_count <= 1) {
    kfree(old_buf);
    return;
  }
  struct fd_retired_buf *node = kmalloc(sizeof(*node));
  if (!node)
    return; /* safe fallback: leak rather than UAF sibling threads */
  node->buf = old_buf;
  node->next = (struct fd_retired_buf *)files->retired_bufs;
  files->retired_bufs = node;
}

bool fd_table_expand_locked(struct fd_table *files, uint32_t needed_fd) {
  if (!files || needed_fd >= MAX_FDS)
    return false;

  uint32_t new_cap = files->capacity ? files->capacity * 2 : FD_INITIAL_CAPACITY;
  while (new_cap <= needed_fd && new_cap < MAX_FDS)
    new_cap *= 2;
  if (new_cap > MAX_FDS)
    new_cap = MAX_FDS;
  if (needed_fd >= new_cap || new_cap <= files->capacity)
    return false;

  size_t total_bytes = (size_t)new_cap * 32;
  /* 128 KiB at MAX_FDS (reserved_nodes and description_ids are lazy chunks).
   * Needing it physically contiguous made clone() return ENOMEM on a
   * fragmented machine that still had plenty of free memory. */
  void *new_buf = kmalloc_fallback(total_bytes);
  if (!new_buf)
    return false;
  memset(new_buf, 0, total_bytes);

  vfs_node_t **new_fds = (vfs_node_t **)new_buf;
  uint64_t *new_offsets = (uint64_t *)(new_fds + new_cap);
  uint64_t *new_flags = (uint64_t *)(new_offsets + new_cap);
  struct fd_path **new_paths = (struct fd_path **)(new_flags + new_cap);

  uint32_t old_cap = files->capacity;
  if (old_cap > 0) {
    memcpy(new_fds, files->fds, old_cap * sizeof(vfs_node_t *));
    memcpy(new_offsets, files->fd_offsets, old_cap * sizeof(uint64_t));
    memcpy(new_flags, files->fd_flags, old_cap * sizeof(uint64_t));
    memcpy(new_paths, files->fd_paths, old_cap * sizeof(struct fd_path *));
  }

  void *old_buf = files->array_buf;

  files->fds = new_fds;
  files->fd_offsets = new_offsets;
  files->fd_flags = new_flags;
  files->fd_paths = new_paths;
  files->array_buf = new_buf;
  __atomic_store_n(&files->capacity, new_cap, __ATOMIC_RELEASE);

  fd_retire_buf_locked(files, old_buf);

  return true;
}

static void fd_path_put(struct fd_path *path) {
  if (path && __atomic_sub_fetch(&path->ref_count, 1, __ATOMIC_ACQ_REL) == 0)
    kfree(path);
}

bool fd_path_set(struct thread *t, int fd, const char *value) {
  if (!t || !t->files || fd < 0 || fd >= MAX_FDS)
    return false;
  if ((uint32_t)fd >= t->files->capacity) {
    if (!fd_table_expand_locked(t->files, (uint32_t)fd))
      return false;
  }
  struct fd_path *path = NULL;
  if (value && value[0]) {
    size_t len = 0;
    while (len < 255 && value[len])
      len++;
    path = kmalloc(sizeof(*path) + len + 1);
    if (!path)
      return false;
    path->offset = t->files->fd_offsets[fd];
    path->ref_count = 1;
    memcpy(path->value, value, len);
    path->value[len] = '\0';
  }
  struct fd_path *old = t->files->fd_paths[fd];
  t->files->fd_paths[fd] = path;
  fd_path_put(old);
  return true;
}

void fd_path_dup(struct thread *t, int dst, int src) {
  if (!t || !t->files || dst < 0 || src < 0 || dst >= MAX_FDS || src >= MAX_FDS)
    return;
  if ((uint32_t)src >= t->files->capacity)
    return;
  if ((uint32_t)dst >= t->files->capacity) {
    if (!fd_table_expand_locked(t->files, (uint32_t)dst))
      return;
  }
  struct fd_path *path = t->files->fd_paths[src];
  if (path)
    __atomic_add_fetch(&path->ref_count, 1, __ATOMIC_RELAXED);
  struct fd_path *old = t->files->fd_paths[dst];
  t->files->fd_paths[dst] = path;
  fd_path_put(old);
}

void fd_path_clear(struct thread *t, int fd) {
  if (!t || !t->files || fd < 0 || (uint32_t)fd >= t->files->capacity)
    return;
  struct fd_path *old = t->files->fd_paths[fd];
  t->files->fd_paths[fd] = NULL;
  fd_path_put(old);
}

const char *fd_path_value(struct thread *t, int fd) {
  if (!t || !t->files || fd < 0 ||
      (uint32_t)fd >= t->files->capacity || !t->files->fd_paths[fd])
    return NULL;
  return t->files->fd_paths[fd]->value;
}

bool sched_ensure_files(struct thread *t) {
  if (!t)
    return false;
  if (t->files)
    return true;

  struct fd_table *files = fd_table_create();
  if (!files)
    return false;
  t->files = files;
  return true;
}

static uint32_t fd_table_limit_locked(const struct fd_table *files) {
  uint32_t limit = files->max_fd;
  if (limit > files->capacity)
    limit = files->capacity;
  return limit;
}

static uint32_t fd_table_required_cap(uint32_t max_fd) {
  uint32_t cap = FD_INITIAL_CAPACITY;
  while (cap < max_fd && cap < MAX_FDS)
    cap <<= 1;
  if (cap > MAX_FDS)
    cap = MAX_FDS;
  return cap;
}

static void fd_table_destroy(struct fd_table *files, bool debug_forked) {
  uint32_t limit = fd_table_limit_locked(files);
  for (uint32_t i = 0; i < limit; i++) {
    if (files->fds[i] && files->fds[i] != (vfs_node_t *)-1) {
      vfs_node_t *node = files->fds[i];
      if (debug_forked) {
        klog_debug_puts("[FDDBG] closing fd ");
        klog_debug_uint64(i);
        klog_debug_puts(" node=");
        klog_debug_hex64((uint64_t)node);
        klog_debug_puts(" refs=");
        klog_debug_uint64(node->refcount);
        klog_debug_puts("\n");
      }
      files->fds[i] = NULL;
      fd_path_put(files->fd_paths[i]);
      files->fd_paths[i] = NULL;
      vfs_close(node);
      if (debug_forked)
        klog_debug_puts("[FDDBG] close returned\n");
    }
  }
  for (uint32_t ci = 0; ci < FD_META_CHUNK_COUNT; ci++) {
    struct vfs_node **rchunk = files->reserved_chunks[ci];
    if (rchunk) {
      for (uint32_t j = 0; j < FD_META_CHUNK_SIZE; j++) {
        if (rchunk[j]) {
          vfs_close(rchunk[j]);
          rchunk[j] = NULL;
        }
      }
      kfree(rchunk);
    }
    if (files->desc_id_chunks[ci])
      kfree(files->desc_id_chunks[ci]);
  }
  struct fd_retired_buf *rb = (struct fd_retired_buf *)files->retired_bufs;
  while (rb) {
    struct fd_retired_buf *next = rb->next;
    kfree(rb->buf);
    kfree(rb);
    rb = next;
  }
  if (files->array_buf)
    kfree(files->array_buf);
  kfree(files);
}

void sched_release_files(struct thread *t) {
  if (!t)
    return;

  /* Serialize detaching the per-thread table with users that take a stable
   * snapshot under tid_lock (signal notification, proc fd inspection). */
  spinlock_acquire(&tid_lock);
  struct fd_table *files = t->files;
  if (!files) {
    spinlock_release(&tid_lock);
    return;
  }
  bool last = false;
  if (t->is_forked_child) {
    klog_debug_puts("[FDDBG] lock table ");
    klog_debug_hex64((uint64_t)files);
    klog_debug_puts(" refs=");
    klog_debug_uint64(files->ref_count);
    klog_debug_puts(" locked=");
    klog_debug_uint64(files->lock.locked);
    klog_debug_puts("\n");
  }
  spinlock_acquire(&files->lock);
  if (t->is_forked_child)
    klog_debug_puts("[FDDBG] table locked\n");
  if (--files->ref_count == 0)
    last = true;
  spinlock_release(&files->lock);
  bool debug_forked = t->is_forked_child;
  t->files = NULL;
  spinlock_release(&tid_lock);

  if (!last)
    return;

  fd_table_destroy(files, debug_forked);
}

bool sched_share_files(struct thread *child, struct thread *parent) {
  if (!child || !parent || !parent->files)
    return false;

  struct fd_table *files = parent->files;
  spinlock_acquire(&files->lock);
  /* Keep the initial shared table modest (256 fds = 8 KiB) instead of
   * eagerly allocating MAX_FDS (4096 = 128 KiB). Further expansions keep old
   * buffers in retired_bufs until fd_table_destroy(), so a sibling reading
   * without the lock never hits a use-after-free. */
  if (files->capacity < 256 &&
      !fd_table_expand_locked(files, 255)) {
    spinlock_release(&files->lock);
    return false;
  }
  files->ref_count++;
  spinlock_release(&files->lock);

  sched_release_files(child);
  child->files = files;
  return true;
}

/* The destination is private and large enough for the locked source. */
static void fd_table_copy_locked(struct fd_table *dst, struct fd_table *src) {
  dst->next_fd = src->next_fd;
  uint32_t limit = fd_table_limit_locked(src);
  uint32_t new_max = 0;
  for (uint32_t fd = 0; fd < limit; fd++) {
    vfs_node_t *node = src->fds[fd];
    if (!node || node == (vfs_node_t *)-1)
      continue;

    vfs_node_ref(node);
    dst->fds[fd] = node;
    struct fd_path *desc = src->fd_paths[fd];
    dst->fd_offsets[fd] = desc
        ? __atomic_load_n(&desc->offset, __ATOMIC_RELAXED)
        : src->fd_offsets[fd];
    dst->fd_flags[fd] = src->fd_flags[fd];
    uint64_t *dst_id = fd_desc_id_slot_locked(dst, (int)fd, true);
    if (dst_id)
      *dst_id = fd_table_description_id_locked(src, (int)fd);
    if (desc)
      __atomic_add_fetch(&desc->ref_count, 1, __ATOMIC_RELAXED);
    dst->fd_paths[fd] = desc;
    new_max = fd + 1;
  }
  dst->max_fd = new_max;
}

/* The copied slots already hold pins, so finishing the copy needs no scratch
 * allocation and can invoke filesystem callbacks outside the source lock. */
static void fd_table_finish_copy(struct fd_table *dst) {
  uint32_t limit = fd_table_limit_locked(dst);
  for (uint32_t fd = 0; fd < limit; fd++) {
    vfs_node_t *node = dst->fds[fd];
    if (!node)
      continue;
    vfs_open(node);
    vfs_close(node);
  }
}

bool sched_copy_files(struct thread *child, struct thread *parent) {
  if (!child || !parent || !parent->files || !child->files)
    return false;

  struct fd_table *src = parent->files;
  struct fd_table *dst = child->files;
  for (;;) {
    spinlock_acquire(&src->lock);
    uint32_t required = fd_table_required_cap(fd_table_limit_locked(src));
    if (dst->capacity >= required) {
      fd_table_copy_locked(dst, src);
      spinlock_release(&src->lock);
      break;
    }
    spinlock_release(&src->lock);

    spinlock_acquire(&dst->lock);
    bool expanded = fd_table_expand_locked(dst, required - 1);
    spinlock_release(&dst->lock);
    if (!expanded)
      return false;
  }

  fd_table_finish_copy(dst);
  return true;
}

bool sched_unshare_files(struct thread *t) {
  if (!t || !t->files)
    return false;

  spinlock_acquire(&t->files->lock);
  if (t->files->ref_count <= 1) {
    spinlock_release(&t->files->lock);
    return true;
  }
  uint32_t needed_cap = fd_table_required_cap(fd_table_limit_locked(t->files));
  spinlock_release(&t->files->lock);

  struct fd_table *new_files = fd_table_create();
  if (!new_files)
    return false;

  struct fd_table *old_files = NULL;

  for (;;) {
    if (needed_cap > new_files->capacity &&
        !fd_table_expand_locked(new_files, needed_cap - 1)) {
      fd_table_destroy(new_files, false);
      return false;
    }

    old_files = t->files;
    spinlock_acquire(&old_files->lock);
    if (old_files->ref_count <= 1) {
      spinlock_release(&old_files->lock);
      fd_table_destroy(new_files, false);
      return true;
    }
    uint32_t old_req = fd_table_required_cap(fd_table_limit_locked(old_files));
    if (old_req > new_files->capacity) {
      needed_cap = old_req;
      spinlock_release(&old_files->lock);
      continue;
    }

    fd_table_copy_locked(new_files, old_files);
    spinlock_release(&old_files->lock);
    break;
  }

  fd_table_finish_copy(new_files);

  spinlock_acquire(&tid_lock);
  t->files = new_files;
  spinlock_release(&tid_lock);

  bool last = false;
  spinlock_acquire(&old_files->lock);
  if (--old_files->ref_count == 0)
    last = true;
  spinlock_release(&old_files->lock);
  if (last)
    fd_table_destroy(old_files, false);
  return true;
}

bool sched_get_nth_open_fd(uint32_t tid, uint32_t index, uint32_t *fd) {
  if (!fd)
    return false;
  spinlock_acquire(&tid_lock);
  struct thread *t = find_thread_by_tid_locked(tid);
  /* /proc/<pid> uses the TGID. For multithreaded processes (wireplumber,
   * pipewire) the TGID may differ from the thread holding the fd table
   * lookup, or the leader may share files with workers. Fall back to any
   * thread in the same group that has an fd table. */
  if ((!t || !t->files) && global_thread_list) {
    struct thread *curr = global_thread_list;
    while (curr) {
      if (curr->tgid == tid && curr->files) {
        t = curr;
        break;
      }
      curr = curr->global_next;
    }
  }
  if (!t || !t->files) {
    spinlock_release(&tid_lock);
    return false;
  }

  spinlock_acquire(&t->files->lock);
  bool found = false;
  for (uint32_t i = 0; i < t->files->capacity; i++) {
    if (!t->files->fds[i] || t->files->fds[i] == (vfs_node_t *)-1)
      continue;
    if (index-- == 0) {
      *fd = i;
      found = true;
      break;
    }
  }
  spinlock_release(&t->files->lock);
  spinlock_release(&tid_lock);
  return found;
}

bool sched_get_fd_path_snapshot(uint32_t tid, uint32_t fd, char *path,
                                size_t path_size) {
  if (!path || !path_size || fd >= MAX_FDS)
    return false;
  spinlock_acquire(&tid_lock);
  struct thread *t = find_thread_by_tid_locked(tid);
  if ((!t || !t->files) && global_thread_list) {
    struct thread *curr = global_thread_list;
    while (curr) {
      if (curr->tgid == tid && curr->files) {
        t = curr;
        break;
      }
      curr = curr->global_next;
    }
  }
  if (!t || !t->files) {
    spinlock_release(&tid_lock);
    return false;
  }

  spinlock_acquire(&t->files->lock);
  if (fd >= t->files->capacity) {
    spinlock_release(&t->files->lock);
    spinlock_release(&tid_lock);
    return false;
  }
  vfs_node_t *node = t->files->fds[fd];
  bool found = node && node != (vfs_node_t *)-1;
  if (found) {
    const char *value =
        t->files->fd_paths[fd] && t->files->fd_paths[fd]->value[0]
            ? t->files->fd_paths[fd]->value
            : node->name;
    strncpy(path, value, path_size - 1);
    path[path_size - 1] = 0;
  }
  spinlock_release(&t->files->lock);
  spinlock_release(&tid_lock);
  return found;
}

bool sched_get_fd_info_snapshot(uint32_t tid, uint32_t fd, uint64_t *out_pos,
                                uint32_t *out_flags, uint32_t *out_ino,
                                bool *out_is_pidfd, uint32_t *out_target_pid) {
  if (fd >= MAX_FDS)
    return false;
  spinlock_acquire(&tid_lock);
  struct thread *t = find_thread_by_tid_locked(tid);
  if ((!t || !t->files) && global_thread_list) {
    struct thread *curr = global_thread_list;
    while (curr) {
      if (curr->tgid == tid && curr->files) {
        t = curr;
        break;
      }
      curr = curr->global_next;
    }
  }
  if (!t || !t->files) {
    spinlock_release(&tid_lock);
    return false;
  }

  spinlock_acquire(&t->files->lock);
  if (fd >= t->files->capacity) {
    spinlock_release(&t->files->lock);
    spinlock_release(&tid_lock);
    return false;
  }
  vfs_node_t *node = t->files->fds[fd];
  bool found = node && node != (vfs_node_t *)-1;
  if (found) {
    if (out_pos)
      *out_pos = fd_offset_get_locked(t, fd);
    if (out_flags)
      *out_flags = t->files->fd_flags[fd];
    if (out_ino)
      *out_ino = node->inode ? node->inode : fd;
    bool is_pidfd = (strcmp(node->name, "pidfd") == 0 && node->device != NULL);
    if (out_is_pidfd)
      *out_is_pidfd = is_pidfd;
    if (out_target_pid)
      *out_target_pid = is_pidfd ? *(uint32_t *)node->device : 0;
  }
  spinlock_release(&t->files->lock);
  spinlock_release(&tid_lock);
  return found;
}


/* Proc magic links hold a vnode reference, independent of descriptor lifetime.
 * Resolve only visible tasks, and require ptrace authority for another process. */
vfs_node_t *sched_get_fd_node_snapshot(uint32_t tid, uint32_t fd,
                                      bool socket_metadata_only) {
  if (fd >= MAX_FDS) return NULL;
  struct thread *current = sched_get_current();
  spinlock_acquire(&tid_lock);
  struct thread *t = find_thread_by_tid_locked(tid);
  if (!t || !current || !pid_namespace_tid(current, t) || !t->files ||
      (!socket_metadata_only && t->tgid != current->tgid &&
       !capability_has(current, CAP_SYS_PTRACE))) {
    spinlock_release(&tid_lock); return NULL;
  }
  spinlock_acquire(&t->files->lock);
  if (fd >= t->files->capacity) {
    spinlock_release(&t->files->lock);
    spinlock_release(&tid_lock);
    return NULL;
  }
  vfs_node_t *node = t->files->fds[fd];
  if (node == (vfs_node_t *)-1) node = NULL;
  if (socket_metadata_only && node && (node->flags & FS_TYPE_MASK) != FS_SOCKET)
    node = NULL;
  if (node) vfs_node_ref(node);
  spinlock_release(&t->files->lock);
  spinlock_release(&tid_lock);
  if (node && node->open) node->open(node);
  return node;
}
