#include "sys_fd_internal.h"

// ---------------------------------------------------------------------------
// copy_file_range / splice
// ---------------------------------------------------------------------------
//
// Both move bytes between two descriptors under Linux's offset rules: a
// non-NULL offset is used and updated in place, a NULL one means "use the
// descriptor's own position and advance it". Pipes have no position, so their
// offset argument is ignored.
//
// The bytes travel through a kernel bounce buffer. A real splice(2) hands
// page-cache frames to the pipe without copying, but neither the page cache nor
// the ramfs-backed pipe here has such a hand-off, so copying is what is
// actually correct. Callers depend on the bytes arriving and the offsets being
// updated, not on the transfer being zero-copy.

#define RANGE_CHUNK (64 * 1024)

#define SPLICE_F_MOVE     0x01
#define SPLICE_F_NONBLOCK 0x02
#define SPLICE_F_MORE     0x04
#define SPLICE_F_GIFT     0x08

static bool fd_is_pipe(vfs_node_t *node) {
  return node && (node->flags & FS_TYPE_MASK) == FS_PIPE;
}

static int64_t move_range(struct thread *t, uint64_t fd_in, uint64_t off_in_ptr,
                          uint64_t fd_out, uint64_t off_out_ptr, uint64_t len) {
  vfs_node_t *in_node = t->files->fds[fd_in];
  vfs_node_t *out_node = t->files->fds[fd_out];
  bool in_pipe = fd_is_pipe(in_node);
  bool out_pipe = fd_is_pipe(out_node);

  if (!in_node->read || !out_node->write)
    return -22; /* EINVAL: cannot read from, or write to, this descriptor */

  if (len == 0)
    return 0;

  bool in_tracked = !in_pipe && off_in_ptr != 0;
  bool out_tracked = !out_pipe && off_out_ptr != 0;

  uint64_t in_off = 0, out_off = 0;
  if (in_tracked) {
    if (!is_user_range((const void *)off_in_ptr, sizeof(uint64_t)) ||
        copy_from_user(&in_off, (const void *)off_in_ptr, sizeof(in_off)) != 0)
      return -14;
  } else if (!in_pipe) {
    in_off = fd_offset_get(t, fd_in);
  }

  if (out_tracked) {
    if (!is_user_range((const void *)off_out_ptr, sizeof(uint64_t)) ||
        copy_from_user(&out_off, (const void *)off_out_ptr,
                       sizeof(out_off)) != 0)
      return -14;
  } else if (!out_pipe) {
    out_off = fd_offset_get(t, fd_out);
  }

  if ((in_off > UINT32_MAX && !vfs_backing_node(in_node)->io64) ||
      (out_off > UINT32_MAX && !vfs_backing_node(out_node)->io64))
    return -27;

  uint8_t stack_buf[FD_BOUNCE_STACK_MAX];
  size_t buf_cap = len > RANGE_CHUNK ? RANGE_CHUNK : (size_t)len;
  uint8_t *buf = buf_cap <= sizeof(stack_buf) ? stack_buf : kmalloc_fallback(buf_cap);
  if (!buf)
    return -12;

  int64_t moved = 0;

  while ((uint64_t)moved < len) {
    uint64_t remaining = len - (uint64_t)moved;
    uint32_t want =
        (uint32_t)(remaining > buf_cap ? buf_cap : remaining);

    int32_t got = (int32_t)vfs_read(in_node, in_off, want, buf);
    if (got <= 0) {
      /* Zero is end of file, or an empty pipe with no writers left. A negative
       * value is already an errno from the read implementation (EAGAIN for a
       * non-blocking pipe, for instance). */
      if (got < 0 && moved == 0)
        moved = got;
      break;
    }

    int32_t put =
        (int32_t)vfs_write(out_node, out_off, (uint32_t)got, buf);
    if (put < 0) {
      if (moved == 0)
        moved = put; /* EPIPE for a pipe nobody is reading, etc. */
      break;
    }
    if (put == 0) {
      if (moved == 0)
        moved = -28; /* ENOSPC: the sink took nothing at all */
      break;
    }

    in_off += (uint64_t)got;
    out_off += (uint64_t)put;
    moved += put;

    /* Linux splice returns as soon as data moved through a pipe end rather
     * than blocking to fill len. Looping here deadlocks coreutils cat, which
     * splices FIFO -> its own pipe -> stdout with len = 512 KiB: the second
     * read of its own pipe waits for a writer that is cat itself (Steam's
     * srt-logger handshake hung forever on this). */
    if (in_pipe || out_pipe)
      break;

    if (put < got)
      break; /* short write: full pipe, non-blocking sink, or device limit */
    if (in_off > 0xFFFFFFFFULL || out_off > 0xFFFFFFFFULL)
      break;
  }

  if (buf != stack_buf)
    kfree(buf);

  if (moved < 0)
    return moved;

  /* Publish positions for what was actually transferred. An explicit offset
   * goes back to the caller's variable; a NULL one means the descriptor's own
   * position moves. */
  if (!in_pipe) {
    if (in_tracked) {
      if (copy_to_user((void *)off_in_ptr, &in_off, sizeof(in_off)) != 0 &&
          moved == 0)
        return -14;
    } else {
      fd_set_offset(t, fd_in, in_node, in_off);
    }
  }
  if (!out_pipe) {
    if (out_tracked) {
      if (copy_to_user((void *)off_out_ptr, &out_off, sizeof(out_off)) != 0 &&
          moved == 0)
        return -14;
    } else {
      fd_set_offset(t, fd_out, out_node, out_off);
    }
  }

  return moved;
}

uint64_t sys_copy_file_range(uint64_t fd_in, uint64_t off_in,
                                    uint64_t fd_out, uint64_t off_out,
                                    uint64_t len, uint64_t flags) {
  struct thread *t = sched_get_current();
  if (!t || !FD_IN_RANGE(t, fd_in) || !FD_IN_RANGE(t, fd_out) || !fd_is_valid_node(t->files->fds[fd_in]) ||
      !fd_is_valid_node(t->files->fds[fd_out]))
    return (uint64_t)-9;

  if (flags != 0)
    return (uint64_t)-22; /* copy_file_range(2) defines no flags yet */

  return (uint64_t)move_range(t, fd_in, off_in, fd_out, off_out, len);
}

uint64_t sys_splice(uint64_t fd_in, uint64_t off_in, uint64_t fd_out,
                           uint64_t off_out, uint64_t len, uint64_t flags) {
  struct thread *t = sched_get_current();
  if (!t || !FD_IN_RANGE(t, fd_in) || !FD_IN_RANGE(t, fd_out) || !fd_is_valid_node(t->files->fds[fd_in]) ||
      !fd_is_valid_node(t->files->fds[fd_out]))
    return (uint64_t)-9;

  /* splice(2) moves data through a pipe. A plain file-to-file request is
   * copy_file_range(2), and Linux rejects it here with EINVAL. */
  if (!fd_is_pipe(t->files->fds[fd_in]) && !fd_is_pipe(t->files->fds[fd_out]))
    return (uint64_t)-22;
  if (pipe_is_packet(t->files->fds[fd_in]) || pipe_is_packet(t->files->fds[fd_out]))
    return (uint64_t)-95; // The stream copy path would discard partial packets.

  if (flags & ~(uint64_t)(SPLICE_F_MOVE | SPLICE_F_NONBLOCK | SPLICE_F_MORE |
                          SPLICE_F_GIFT))
    return (uint64_t)-22;

  /* MOVE and GIFT describe how pages are handed to the pipe, which a copying
   * implementation may ignore. NONBLOCK is honoured through the descriptor's
   * own O_NONBLOCK flag, which is what the pipe read and write paths consult. */
  return (uint64_t)move_range(t, fd_in, off_in, fd_out, off_out, len);
}

// ---------------------------------------------------------------------------
// lseek
// ---------------------------------------------------------------------------

uint64_t sys_lseek(uint64_t fd, uint64_t offset, uint64_t whence,
                          uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  struct thread *t = sched_get_current();
  if (!t || !t->files)
    return (uint64_t)-9;

  /* Fast-path: single-threaded file table (ref_count == 1). */
  if (t->files->ref_count == 1) {
    if (!FD_IN_RANGE(t, fd) || !fd_is_valid_node(t->files->fds[fd]))
      return (uint64_t)-9;
    vfs_node_t *node = t->files->fds[fd];
    /* dd must read/discard skip bytes when its input is a pipe. */
    uint32_t type = node->flags & FS_TYPE_MASK;
    if (type == FS_PIPE || type == FS_SOCKET)
      return (uint64_t)-29; /* ESPIPE */
    uint64_t base = 0;
    if (whence == 1)
      base = fd_offset_get_locked(t, fd);
    else if (whence == 2)
      base = vfs_size(node);
    else if (whence != 0)
      return (uint64_t)-22;
    /* Unsigned addition avoids signed overflow for hostile offsets. */
    uint64_t position = base + offset;
    if ((int64_t)position < 0 ||
        ((int64_t)offset >= 0 && position < base))
      return (uint64_t)-22;
    fd_offset_set_locked(t, fd, position);
    return (uint64_t)(int64_t)position;
  }

  spinlock_acquire(&t->files->lock);
  int64_t result = -9;
  if (!FD_IN_RANGE(t, fd) || !fd_is_valid_node(t->files->fds[fd]))
    goto out;
  vfs_node_t *node = t->files->fds[fd];
  /* dd must read/discard skip bytes when its input is a pipe. */
  uint32_t type = node->flags & FS_TYPE_MASK;
  if (type == FS_PIPE || type == FS_SOCKET) {
    result = -29; /* ESPIPE */
    goto out;
  }
  uint64_t base = 0;
  if (whence == 1)
    base = fd_offset_get_locked(t, fd);
  else if (whence == 2)
    base = vfs_size(node);
  else if (whence != 0) {
    result = -22;
    goto out;
  }
  /* Unsigned addition avoids signed overflow for hostile offsets. */
  uint64_t position = base + offset;
  if ((int64_t)position < 0 ||
      ((int64_t)offset >= 0 && position < base)) {
    result = -22;
    goto out;
  }
  fd_offset_set_locked(t, fd, position);
  result = (int64_t)position;
out:
  spinlock_release(&t->files->lock);
  return (uint64_t)result;
}

// ---------------------------------------------------------------------------
// fcntl
// ---------------------------------------------------------------------------

/* Resolve both descriptors under one lock: CLONE_FILES close/reuse cannot
 * change either slot between validation and the identity comparison. */
static int64_t fd_query_description(struct thread *t, uint64_t fd, int other) {
  if (!t || !t->files || !FD_IN_RANGE(t, fd) || other < 0 || !FD_IN_RANGE(t, (uint64_t)other))
    return -9; // EBADF
  spinlock_acquire(&t->files->lock);
  int64_t result = -9;
  vfs_node_t *left = t->files->fds[fd], *right = t->files->fds[other];
  if (fd_is_valid_node(left) && fd_is_valid_node(right)) {
    /* fd_install() may export one Linux struct file through distinct native
     * wrappers. Its device pointer is the real description in that case. */
    bool left_linux = asc_vfs_node_is_linux_file(left);
    bool right_linux = asc_vfs_node_is_linux_file(right);
    if (left_linux || right_linux)
      result = left_linux && right_linux && left->device &&
               left->device == right->device;
    else
      result = fd_description_id_locked(t, (int)fd) ==
               fd_description_id_locked(t, other);
  }
  spinlock_release(&t->files->lock);
  return result;
}

uint64_t sys_fcntl(uint64_t fd, uint64_t cmd, uint64_t arg, uint64_t a3,
                          uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  /* The Linux ABI declares fd and cmd as unsigned int. Callers need only
   * provide their low 32 bits. The third argument can hold a full pointer. */
  fd = (uint32_t)fd;
  cmd = (uint32_t)cmd;
  struct thread *t = sched_get_current();
  if (cmd == F_DUPFD_QUERY)
    return (uint64_t)fd_query_description(t, fd, (int)arg);
  if (cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC)
    return (uint64_t)fd_duplicate(t, fd, (uint64_t)(int64_t)(int)arg,
                                   false, cmd == F_DUPFD_CLOEXEC);
  if (!t || !FD_IN_RANGE(t, fd) || !fd_is_valid_node(t->files->fds[fd]))
    return (uint64_t)-9; // EBADF

  switch (cmd) {
  case F_GETFD: {
    uint64_t dflags = 0;
    if (t->files->fd_flags[fd] & FD_FLAGS_CLOEXEC_BIT)
      dflags |= 1;
    return dflags;
  }
  case F_SETFD: {
    if (arg & 1)
      t->files->fd_flags[fd] |= FD_FLAGS_CLOEXEC_BIT;
    else
      t->files->fd_flags[fd] &= ~(uint64_t)FD_FLAGS_CLOEXEC_BIT;
    return 0;
  }
  case F_GETFL: {
    uint64_t fl = t->files->fd_flags[fd] & (O_ACCMODE | O_APPEND | O_NONBLOCK);
    vfs_node_t *node = t->files->fds[fd];
    if (pipe_is_packet(node))
      fl |= t->files->fd_flags[fd] & O_DIRECT;
    if (node && (node->flags & FS_TYPE_MASK) == FS_SOCKET) {
      fl = (fl & ~O_ACCMODE) | O_RDWR;
      socket_t *sock = (socket_t *)node->device;
      if (sock && (sock->flags & SOCK_NONBLOCK))
        fl |= O_NONBLOCK;
    }
    if (node && (node->flags & FS_NONBLOCK))
      fl |= O_NONBLOCK;
    return fl;
  }
  case F_SETFL: {
    uint64_t status_flags = arg & (O_APPEND | O_NONBLOCK);
    t->files->fd_flags[fd] =
        (t->files->fd_flags[fd] & ~(O_APPEND | O_NONBLOCK)) | status_flags;
    vfs_node_t *node = t->files->fds[fd];
    if (node && (node->flags & FS_TYPE_MASK) == FS_SOCKET) {
      socket_t *sock = (socket_t *)node->device;
      if (sock) {
        if (arg & O_NONBLOCK)
          sock->flags |= SOCK_NONBLOCK;
        else
          sock->flags &= ~SOCK_NONBLOCK;
      }
    }
    if (node)
      vfs_node_set_nonblock(node, (arg & O_NONBLOCK) != 0);
    return 0;
  }
  case F_SETOWN:
    (void)arg;
    return 0;
  case F_GETLK:
  case 12: // F_GETLK64
  case 36: { // F_OFD_GETLK
    /* This kernel does not track byte-range locks yet, but a probe must still
     * answer honestly: callers pass their desired lock type in and treat the
     * value left in l_type as the answer, so returning 0 without touching it
     * makes every query look like a conflicting write lock is held (SQLite's
     * WAL setup performs exactly this check).  Report F_UNLCK. */
    int16_t unlocked = 2; // F_UNLCK
    return copy_to_user((void *)arg, &unlocked, sizeof(unlocked))
               ? (uint64_t)-14 : 0;
  }
  case F_SETLK:
  case F_SETLKW:
  case 13: // F_SETLK64
  case 14: // F_SETLKW64
  case 37: // F_OFD_SETLK
  case 38: // F_OFD_SETLKW
    return 0;
  case 1031: // F_SETPIPE_SZ
    return (uint64_t)(arg > 0 ? arg : 65536);
  case 1032: // F_GETPIPE_SZ
    return 65536;
  case 1033: { // F_ADD_SEALS
    vfs_node_t *node = t->files->fds[fd];
    if ((node->flags & FS_TYPE_MASK) != FS_FILE)
      return (uint64_t)-22;
    node->impl |= (uint32_t)arg;
    return 0;
  }
  case 1034: { // F_GET_SEALS
    vfs_node_t *node = t->files->fds[fd];
    if ((node->flags & FS_TYPE_MASK) != FS_FILE)
      return (uint64_t)-22;
    return (uint64_t)node->impl;
  }
  default: {
    char cmd_buf[32];
    snprintf(cmd_buf, sizeof(cmd_buf), "cmd=%lu", (unsigned long)cmd);
    sysdiag_record_unimplemented_feature("fcntl", cmd_buf, t, -22);
    kprintf("%s", ("[SYSCALL] sys_fcntl: unhandled cmd="));
    kprintf("%llu", (unsigned long long)(cmd));
    kprintf("%s", ("\n"));
    return (uint64_t)-22;
  }
  }
}

// ---------------------------------------------------------------------------
// ftruncate / fallocate / flock / fsync / fadvise64
// ---------------------------------------------------------------------------

uint64_t sys_ftruncate(uint64_t fd, uint64_t length, uint64_t a2,
                              uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  struct thread *t = sched_get_current();
  vfs_node_t *node = fd_pin_node(t, fd, NULL, NULL);
  if (!node) {
    uintptr_t slot = 0;
    if (t && t->files && FD_IN_RANGE(t, fd)) {
      spinlock_acquire(&t->files->lock);
      slot = (uintptr_t)t->files->fds[fd];
      spinlock_release(&t->files->lock);
    }
    kprintf("[FTRUNCATE] EBADF fd=%llu slot=%p comm='%s' tid=%u\n",
          (unsigned long long)fd, (void *)slot,
          (t && t->comm[0]) ? t->comm : "?", t ? t->tid : 0);
    return (uint64_t)-9;
  }
  if ((node->flags & FS_TYPE_MASK) != FS_FILE) {
    vfs_close(node);
    return (uint64_t)-1;
  }
  if ((int64_t)length < 0) {
    vfs_close(node);
    return (uint64_t)-22;
  }
  int result = vfs_truncate(node, length);
  vfs_close(node);
  if (result == 0)
    return 0;
  /* Backends report negative errno values (e.g. -ENOMEM when the resize
   * cannot allocate under memory pressure); collapsing every failure to
   * -EPERM hid the real cause from applications. */
  return result < 0 ? (uint64_t)result : (uint64_t)-1;
}

uint64_t sys_fallocate(uint64_t fd, uint64_t mode, uint64_t offset,
                              uint64_t len, uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  struct thread *t = sched_get_current();
  vfs_node_t *node = fd_pin_node(t, fd, NULL, NULL);
  if (!node) {
    uintptr_t slot = 0;
    if (t && t->files && FD_IN_RANGE(t, fd)) {
      spinlock_acquire(&t->files->lock);
      slot = (uintptr_t)t->files->fds[fd];
      spinlock_release(&t->files->lock);
    }
    kprintf("[FALLOCATE] EBADF fd=%llu slot=%p comm='%s' tid=%u\n",
          (unsigned long long)fd, (void *)slot,
          (t && t->comm[0]) ? t->comm : "?", t ? t->tid : 0);
    return (uint64_t)-9;
  }
  if ((node->flags & FS_TYPE_MASK) != FS_FILE) {
    vfs_close(node);
    return (uint64_t)-22;
  }

  /* Validate before narrowing: large downloads must not wrap their reservation
   * or silently resize to the low 32 bits of the requested length. */
  if (!len || (int64_t)offset < 0 || (int64_t)len < 0) {
    vfs_close(node);
    return (uint64_t)-22;
  }
  /* Only tmpfs punches holes; the other file systems refuse the mode. */
  if ((mode & ~(uint64_t)FALLOC_FL_KEEP_SIZE) &&
      mode != (FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE)) {
    vfs_close(node);
    return (uint64_t)-95;
  }
  if (offset > UINT32_MAX || len > UINT32_MAX - offset) {
    vfs_close(node);
    return (uint64_t)-27;
  }
  int ret = vfs_fallocate(node, (int)mode, (uint32_t)offset, (uint32_t)len);
  vfs_close(node);
  if (ret != 0)
    return ret == -1 ? (uint64_t)-95 : (uint64_t)ret; // -95 = -EOPNOTSUPP
  return 0;
}

uint64_t sys_flock(uint64_t fd, uint64_t operation, uint64_t a2,
                          uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)fd;
  (void)operation;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  return 0;
}

uint64_t sys_fsync(uint64_t fd, uint64_t a1, uint64_t a2, uint64_t a3,
                          uint64_t a4, uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  struct thread *t = sched_get_current();
  /* A tmpfs directory has no data, journal or device behind it. The table
   * lock keeps the node alive for this check. */
  if (t && t->files && fd < MAX_FDS) {
    spinlock_acquire(&t->files->lock);
    vfs_node_t *dir = fd < t->files->capacity ? t->files->fds[fd] : NULL;
    bool nothing = dir && dir != FD_RESERVED &&
                   (dir->flags & FS_TYPE_MASK) == FS_DIRECTORY &&
                   tmpfs_owns_node(vfs_backing_node(dir));
    spinlock_release(&t->files->lock);
    if (nothing)
      return 0;
  }
  /* Pinned: the flushes below sleep, and another thread may close the fd. */
  vfs_node_t *node = fd_pin_node(t, fd, NULL, NULL);
  if (!node)
    return (uint64_t)-9;
  vfs_node_t *backing = vfs_backing_node(node);
  vfs_cache_sync(backing);
  /* Metadata may sit in a deferred journal group commit. A tmpfs file has
   * none, and must not pay for another filesystem's disk I/O. Other nodes
   * (overlay, loop and block devices) may still sit on top of a journal. */
  if (!tmpfs_owns_node(backing))
    ext3_journal_commit_all();
  /* What was written so far may still be in the device's volatile cache. */
  int rc = ext3_sync_node(backing);
  if (rc == 0)
    rc = fat_sync_node(backing);
  vfs_close(node);
  return (uint64_t)(int64_t)rc;
}

uint64_t sys_fdatasync(uint64_t fd, uint64_t a1, uint64_t a2,
                              uint64_t a3, uint64_t a4, uint64_t a5) {
  return sys_fsync(fd, a1, a2, a3, a4, a5);
}

/* There is no global dirty-inode list. Snapshot references from every live
 * task's shared fd table under the scheduler locks, then do writeback unlocked. */
void sys_sync_all_open_files(void) {
  uint32_t max_tid = 0;
  spinlock_acquire(&tid_lock);
  for (struct thread *t = global_thread_list; t; t = t->global_next)
    if (t->tid > max_tid)
      max_tid = t->tid;
  spinlock_release(&tid_lock);

  uint32_t cursor = 0;
  vfs_node_t *stack_nodes[64];
  vfs_node_t **nodes = (vfs_node_t **)kmalloc(MAX_FDS * sizeof(vfs_node_t *));
  size_t nodes_cap = nodes ? MAX_FDS : 64;
  if (!nodes)
    nodes = stack_nodes;
  for (;;) {
    struct thread *next = NULL;
    bool found = false;
    uint32_t next_tid = 0;
    size_t node_count = 0;

    spinlock_acquire(&tid_lock);
    for (struct thread *t = global_thread_list; t; t = t->global_next) {
      if (!t->files || t->tid <= cursor || t->tid > max_tid ||
          (found && t->tid >= next_tid))
        continue;
      next = t;
      next_tid = t->tid;
      found = true;
    }
    if (!found) {
      spinlock_release(&tid_lock);
      break;
    }

    struct fd_table *files = next->files;
    spinlock_acquire(&files->lock);
    for (uint32_t fd = 0; fd < files->capacity && fd < MAX_FDS && node_count < nodes_cap; fd++) {
      vfs_node_t *node = files->fds[fd];
      if (!fd_is_valid_node(node))
        continue;
      vfs_node_ref(node);
      nodes[node_count++] = node;
    }
    spinlock_release(&files->lock);
    spinlock_release(&tid_lock);

    cursor = next_tid;
    for (size_t i = 0; i < node_count; i++) {
      vfs_cache_sync(vfs_backing_node(nodes[i]));
      vfs_close(nodes[i]);
    }
  }
  if (nodes != stack_nodes)
    kfree(nodes);
  /* Open descriptors are only part of the dirty set: files closed but still
   * held by the dentry cache keep their dirty pages until they are synced. */
  vfs_dentry_sync_all();
}

uint64_t sys_sync(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                         uint64_t a4, uint64_t a5) {
  (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  sys_sync_all_open_files();
  ext3_journal_commit_all();
  ext3_sync_all();
  fat_sync_all();
  return 0;
}

uint64_t sys_syncfs(uint64_t fd, uint64_t a1, uint64_t a2, uint64_t a3,
                           uint64_t a4, uint64_t a5) {
  struct thread *t = sched_get_current();
  if (!t || !FD_IN_RANGE(t, fd) || !fd_is_valid_node(t->files->fds[fd]))
    return (uint64_t)-9;
  return sys_sync(0, a1, a2, a3, a4, a5);
}

/* Linux sync_file_range(2).  WAIT_BEFORE/WRITE/WAIT_AFTER stage writeback of
 * a byte range; this kernel has no dirty-page tracking to flush selectively,
 * so any valid request degrades to the same cache sync fsync performs. */
#define SYNC_FILE_RANGE_WAIT_BEFORE 1
#define SYNC_FILE_RANGE_WRITE 2
#define SYNC_FILE_RANGE_WAIT_AFTER 4
uint64_t sys_sync_file_range(uint64_t fd, uint64_t offset,
                                    uint64_t nbytes, uint64_t flags,
                                    uint64_t a4, uint64_t a5) {
  (void)offset;
  (void)nbytes;
  (void)a4;
  (void)a5;
  if (flags & ~(uint64_t)(SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE |
                          SYNC_FILE_RANGE_WAIT_AFTER))
    return (uint64_t)-22; // EINVAL: unknown flag bits
  struct thread *t = sched_get_current();
  if (!t || !FD_IN_RANGE(t, fd) || !fd_is_valid_node(t->files->fds[fd]))
    return (uint64_t)-9; // EBADF
  vfs_cache_sync(vfs_backing_node(t->files->fds[fd]));
  return 0;
}

uint64_t sys_fadvise64(uint64_t fd, uint64_t offset, uint64_t len,
                              uint64_t advice, uint64_t a4, uint64_t a5) {
  (void)fd;
  (void)offset;
  (void)len;
  (void)advice;
  (void)a4;
  (void)a5;
  return 0;
}

uint64_t sys_readahead(uint64_t fd, uint64_t offset, uint64_t count,
                              uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;

  struct thread *t = sched_get_current();
  uint64_t fd_flags = 0;
  struct fd_ref ref = fd_get_node(t, fd, NULL, &fd_flags);
  vfs_node_t *node = ref.node;
  if (!node)
    return (uint64_t)-9; // EBADF

  if ((fd_flags & O_PATH) || (fd_flags & O_ACCMODE) == O_WRONLY) {
    fd_put_node(ref);
    return (uint64_t)-9; // EBADF: descriptor is not open for reading
  }
  if ((int64_t)offset < 0) {
    fd_put_node(ref);
    return (uint64_t)-22; // EINVAL
  }
  if ((node->flags & FS_TYPE_MASK) != FS_FILE) {
    fd_put_node(ref);
    return (uint64_t)-29; // ESPIPE: no seekable file to prefetch
  }
  if (!node->read) {
    fd_put_node(ref);
    return (uint64_t)-22; // EINVAL: file does not support reads
  }

  /* Page cache keys are 32-bit offsets; for files exceeding 4 GiB, keep
   * readahead strictly below page 0xFFFFF000 so page_cache does not treat the
   * clamped length as EOF within that page. */
  uint64_t pc_limit = (node->io64 && node->io64->size(node) > UINT32_MAX)
                          ? 0xFFFFF000ULL
                          : (uint64_t)node->length;
  if (count && offset < pc_limit) {
    uint32_t byte_offset = (uint32_t)offset;
    uint64_t available = pc_limit - byte_offset;
    uint32_t bytes = count < available ? (uint32_t)count : (uint32_t)available;
    (void)vfs_cache_readahead(vfs_backing_node(node), byte_offset, bytes);
  }

  fd_put_node(ref);
  return 0;
}
