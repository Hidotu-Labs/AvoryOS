// sys_fd.c — Core file-descriptor syscalls:
//   open, openat, close, dup, dup2, read, write, readv, writev,
//   sendfile, lseek, fcntl, flock, ftruncate, fallocate, fsync, fadvise64

#include "sys_fd_internal.h"

// ---------------------------------------------------------------------------
// FD allocation helpers
// ---------------------------------------------------------------------------

/* lock held. The hint accelerates allocation, but is not proof of exhaustion:
 * a legacy release path may have left a reusable descriptor below it. */
int fd_find_free_locked(struct thread *t, int from) {
  if (from < 0)
    from = 0;
  if (from >= MAX_FDS)
    return -1;

  if ((uint32_t)from >= t->files->capacity) {
    if (!fd_table_expand_locked(t->files, (uint32_t)from))
      return -1;
  }

  uint32_t hint = t->files->next_fd;
  if (hint > t->files->capacity)
    hint = t->files->capacity;
  uint32_t start = from > (int)hint ? (uint32_t)from : hint;
  uint32_t cap = t->files->capacity;

  /* Fast-path: hint points directly to a free slot in the 99% common case! */
  if (start < cap && !t->files->fds[start]) {
    return (int)start;
  }

  for (uint32_t i = start + 1; i < cap; i++) {
    if (!t->files->fds[i])
      return (int)i;
  }
  for (uint32_t i = (uint32_t)from; i < start; i++) {
    if (!t->files->fds[i]) {
      t->files->next_fd = 0;
      return (int)i;
    }
  }

  /* Expand table on demand if capacity < MAX_FDS */
  if (t->files->capacity < MAX_FDS) {
    uint32_t old_cap = t->files->capacity;
    if (fd_table_expand_locked(t->files, old_cap)) {
      return (int)old_cap;
    }
  }

  return -1;
}

int alloc_fd_locked(struct thread *t) {
  int fd = fd_find_free_locked(t, 0);
  if (fd >= 0) {
    fd_description_set_locked(t, fd, 0);
    t->files->fds[fd] = FD_RESERVED;
    t->files->next_fd = (uint32_t)fd + 1;
    fd_table_note_fd_locked(t->files, (uint32_t)fd);
  }
  return fd;
}

int alloc_fd(struct thread *t) {
  if (!t || !t->files)
    return -1;
  spinlock_acquire(&t->files->lock);
  int fd = alloc_fd_locked(t);
  spinlock_release(&t->files->lock);
  return fd;
}

int alloc_fd_from(struct thread *t, int from) {
  if (!t || !t->files || from < 0 || from >= MAX_FDS)
    return -1;
  spinlock_acquire(&t->files->lock);
  int fd = fd_find_free_locked(t, from);
  if (fd >= 0) {
    fd_description_set_locked(t, fd, 0);
    t->files->fds[fd] = FD_RESERVED;
    /* A minimum-fd allocation must not hide free slots below it. */
    if ((uint32_t)fd == t->files->next_fd)
      t->files->next_fd = (uint32_t)fd + 1;
    fd_table_note_fd_locked(t->files, (uint32_t)fd);
  }
  spinlock_release(&t->files->lock);
  return fd;
}

/* Undo an open/socket/pipe reservation without leaving the free-slot hint
 * past the released descriptor. Failure paths must not manufacture EMFILE. */
void fd_release_reserved(struct thread *t, int fd) {
  if (!t || !t->files || fd < 0 || fd >= MAX_FDS)
    return;
  vfs_node_t *reserved = NULL;
  spinlock_acquire(&t->files->lock);
  if ((uint32_t)fd < t->files->capacity && t->files->fds[fd] == FD_RESERVED) {
    reserved = fd_reserved_take_locked(t->files, fd);
    t->files->fds[fd] = NULL;
    t->files->fd_offsets[fd] = 0;
    t->files->fd_flags[fd] = 0;
    fd_path_clear(t, fd);
    if ((uint32_t)fd < t->files->next_fd)
      t->files->next_fd = (uint32_t)fd;
  }
  spinlock_release(&t->files->lock);
  if (reserved)
    vfs_close(reserved);
}

/* Pin the node while an fd operation runs. CLONE_FILES threads can close and
 * reuse an fd concurrently; holding only the pointer lets the last close tear
 * down a tmpfs node while its read callback or page-cache fill is in flight. */
vfs_node_t *fd_pin_node(struct thread *t, uint64_t fd,
                               uint64_t *offset_out,
                               uint64_t *fd_flags_out) {
  if (!t || !t->files || fd >= MAX_FDS)
    return NULL;

  spinlock_acquire(&t->files->lock);
  if (fd >= t->files->capacity) {
    spinlock_release(&t->files->lock);
    return NULL;
  }
  vfs_node_t *node = t->files->fds[fd];
  if (!node || node == FD_RESERVED) {
    node = NULL;
  } else {
    vfs_node_ref(node);
    if (offset_out)
      *offset_out = fd_offset_get_locked(t, fd);
    if (fd_flags_out)
      *fd_flags_out = t->files->fd_flags[fd];
  }
  spinlock_release(&t->files->lock);
  return node;
}

void fd_advance_offset(struct thread *t, uint64_t fd,
                              vfs_node_t *node, uint64_t amount) {
  if (!t || !t->files || !node || fd >= MAX_FDS || !amount)
    return;
  /* Fast-path for single-threaded tables: skip files->lock */
  if (t->files->ref_count == 1) {
    if (fd < t->files->capacity && t->files->fds[fd] == node)
      fd_offset_add_locked(t, fd, amount);
    return;
  }
  spinlock_acquire(&t->files->lock);
  /* A concurrent close may have reused this slot for a different file. */
  if (fd < t->files->capacity && t->files->fds[fd] == node)
    fd_offset_add_locked(t, fd, amount);
  spinlock_release(&t->files->lock);
}

void fd_set_offset(struct thread *t, uint64_t fd,
                           vfs_node_t *node, uint64_t offset) {
  if (!t || !t->files || !node || fd >= MAX_FDS)
    return;
  /* Fast-path for single-threaded tables: skip files->lock */
  if (t->files->ref_count == 1) {
    if (fd < t->files->capacity && t->files->fds[fd] == node)
      fd_offset_set_locked(t, fd, offset);
    return;
  }
  spinlock_acquire(&t->files->lock);
  if (fd < t->files->capacity && t->files->fds[fd] == node)
    fd_offset_set_locked(t, fd, offset);
  spinlock_release(&t->files->lock);
}

int fd_snap_iov(uint64_t iov_u, uint64_t iovcnt,
                       struct user_iovec *stack, struct user_iovec **out) {
  struct user_iovec *iov =
      iovcnt <= FD_IOV_STACK_MAX ? stack : kmalloc(iovcnt * sizeof(*iov));
  if (!iov)
    return -12;
  struct thread *t = sched_get_current();
  if (t && t->seccomp_compat_dispatch) {
    struct { uint32_t base, length; } narrow;
    for (uint64_t i = 0; i < iovcnt; i++) {
      if (copy_from_user(&narrow, (void *)(iov_u + i * sizeof(narrow)), sizeof(narrow))) {
        if (iov != stack) kfree(iov);
        return -14;
      }
      iov[i].iov_base = narrow.base;
      iov[i].iov_len = narrow.length;
    }
  } else if (copy_from_user(iov, (const void *)iov_u,
                            iovcnt * sizeof(*iov))) {
    if (iov != stack) kfree(iov);
    return -14;
  }
  *out = iov;
  return 0;
}
