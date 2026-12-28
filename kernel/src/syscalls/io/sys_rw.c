#include "sys_fd_internal.h"

static void fd_release_iov(struct user_iovec *iov, struct user_iovec *stack) {
  if (iov && iov != stack)
    kfree(iov);
}

static void fd_release_kvec(struct iovec *vec, struct iovec *stack) {
  if (vec && vec != stack)
    kfree(vec);
}

uint64_t sys_read(uint64_t fd, uint64_t buf, uint64_t count, uint64_t a3,
                         uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  struct thread *t = sched_get_current();
  if (!is_user_range((const void *)buf, count))
    return (uint64_t)-14;
  if (!t || fd >= MAX_FDS)
    return (uint64_t)-9;

  uint64_t offset = 0;
  uint64_t flags = 0;
  struct fd_ref ref = fd_get_node(t, fd, &offset, &flags);
  vfs_node_t *node = ref.node;
  if (!node)
    return (uint64_t)-9;
  t->current_io_flags = (uint32_t)flags | IO_FLAGS_VALID;
  int64_t bytes_read = fd_read_to_user(node, offset, count, (uint8_t *)buf);
  t->current_io_flags = 0;
  if (bytes_read > 0)
    fd_advance_offset(t, fd, node, (uint32_t)bytes_read);
  fd_put_node(ref);

  return (uint64_t)bytes_read;
}

uint64_t sys_write(uint64_t fd, uint64_t buf, uint64_t count,
                          uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  if (!is_user_range((const void *)buf, count))
    return (uint64_t)-14;

  if (fd == 1 || fd == 2) {
    struct thread *t = sched_get_current();
    if (t) {
      if (fd == 2) {
        size_t copy_len = count < sizeof(t->last_stderr) - 1 ? count : sizeof(t->last_stderr) - 1;
        if (copy_len > 0) {
          if (copy_from_user(t->last_stderr, (const void *)buf, copy_len) != 0)
            t->last_stderr[0] = '\0';
          else
            t->last_stderr[copy_len] = '\0';
        } else {
          t->last_stderr[0] = '\0';
        }
      }
      if (count > 0 && uname_policy_watch_write(t)) {
        if (fd == 2 && count < sizeof(t->last_stderr)) {
          uname_policy_on_write(t, 2, t->last_stderr, (size_t)count);
        } else {
          /* Scan the first 4 KiB in overlapping 512-byte windows: a JVM
           * crash report flushes as one large write and the line naming
           * the platform is not always at the start. */
          char diag_buf[512];
          size_t limit = count < 4096 ? (size_t)count : 4096;
          for (size_t off = 0; off < limit && !t->uname_diag_match;
               off += sizeof(diag_buf) - 64) {
            size_t dlen = limit - off < sizeof(diag_buf) ? limit - off
                                                        : sizeof(diag_buf);
            if (copy_from_user(diag_buf, (const char *)buf + off, dlen) != 0)
              break;
            uname_policy_on_write(t, (int)fd, diag_buf, dlen);
            if (off + dlen >= limit)
              break;
          }
        }
      }
    }
  }

  return (uint64_t)fd_write((int)fd, (const void *)buf, (size_t)count);
}

uint64_t sys_pread64(uint64_t fd, uint64_t buf, uint64_t count,
                            uint64_t offset, uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  struct thread *t = sched_get_current();
  if (!is_user_range((const void *)buf, count))
    return (uint64_t)-14;
  if (!t || fd >= MAX_FDS)
    return (uint64_t)-9;

  uint64_t flags = 0;
  struct fd_ref ref = fd_get_node(t, fd, NULL, &flags);
  vfs_node_t *node = ref.node;
  if (!node)
    return (uint64_t)-9;
  t->current_io_flags = (uint32_t)flags | IO_FLAGS_VALID;
  int64_t bytes_read = fd_read_to_user(node, offset, count, (uint8_t *)buf);
  t->current_io_flags = 0;
  fd_put_node(ref);
  return (uint64_t)bytes_read;
}

uint64_t sys_pwrite64(uint64_t fd, uint64_t buf, uint64_t count,
                             uint64_t offset, uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  struct thread *t = sched_get_current();
  if (!is_user_range((const void *)buf, count))
    return (uint64_t)-14;
  if (!t || fd >= MAX_FDS)
    return (uint64_t)-9;

  uint64_t flags = 0;
  struct fd_ref ref = fd_get_node(t, fd, NULL, &flags);
  vfs_node_t *node = ref.node;
  if (!node)
    return (uint64_t)-9;
  /* Linux also honors O_APPEND for pwrite, without changing f_pos. */
  uint64_t end_offset;
  bool append = (flags & O_APPEND) && (node->flags & FS_TYPE_MASK) == FS_FILE;
  t->current_io_flags = (uint32_t)flags | IO_FLAGS_VALID;
  int64_t bytes_written = fd_write_from_user_node(
      node, offset, count, (const uint8_t *)buf, append, &end_offset);
  t->current_io_flags = 0;
  fd_put_node(ref);
  return (uint64_t)bytes_written;
}

static __attribute__((noinline)) int64_t
fd_readv_packet(vfs_node_t *node, const struct user_iovec *iov, uint64_t iovcnt,
                bool fuse_device) {
  uint64_t capacity = 0;
  int64_t result = 0;
  for (uint64_t i = 0; i < iovcnt; i++) {
    if (iov[i].iov_len && !is_user_range((void *)iov[i].iov_base, iov[i].iov_len)) {
      result = -14; break;
    }
    if (iov[i].iov_len > UINT64_MAX - capacity) { result = -22; break; }
    capacity += iov[i].iov_len;
  }
  /* Read exactly one FUSE request or pipe packet across all vectors. */
  uint64_t limit = fuse_device ? 65576 : PIPE_PACKET_SIZE;
  if (capacity > limit) capacity = limit;
  uint8_t stack_packet[FD_BOUNCE_STACK_MAX];
  uint8_t *packet = NULL;
  if (!result && capacity) {
    packet = capacity <= sizeof(stack_packet) ? stack_packet
                                              : kmalloc_fallback(capacity);
    if (!packet) result = -12;
  }
  if (!result && capacity) {
    result = (int32_t)vfs_read(node, 0, capacity, packet);
    if (result > 0) {
      uint64_t copied = 0;
      for (uint64_t i = 0; i < iovcnt && copied < (uint64_t)result; i++) {
        uint64_t count = iov[i].iov_len;
        if (count > (uint64_t)result - copied) count = result - copied;
        if (copy_to_user((void *)iov[i].iov_base, packet + copied, count)) {
          /* The message was consumed: abort rather than strand its caller
           * forever waiting for a daemon that received only a fragment. */
          if (fuse_device)
            fuse_abort_device(node);
          result = -14;
          break;
        }
        copied += count;
      }
    }
  }
  if (packet && packet != stack_packet) kfree(packet);
  return result;
}

uint64_t sys_readv(uint64_t fd, uint64_t iov_u, uint64_t iovcnt,
                          uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;

  if (iovcnt == 0)
    return 0;
  if (iovcnt > 1024)
    return (uint64_t)-22;

  if (!is_user_range((const void *)iov_u, iovcnt * ((sched_get_current() && sched_get_current()->seccomp_compat_dispatch)
                               ? 8 : sizeof(struct user_iovec))))
    return (uint64_t)-14;
  struct user_iovec stack_iov[FD_IOV_STACK_MAX];
  struct user_iovec *iov = NULL;
  int snap_rc = fd_snap_iov(iov_u, iovcnt, stack_iov, &iov);
  if (snap_rc != 0)
    return (uint64_t)snap_rc;

  struct thread *ct = sched_get_current();
  if (!ct || fd >= MAX_FDS) {
    fd_release_iov(iov, stack_iov);
    return (uint64_t)-9;
  }
  uint64_t offset = 0;
  uint64_t flags = 0;
  struct fd_ref ref = fd_get_node(ct, fd, &offset, &flags);
  vfs_node_t *node = ref.node;
  if (!node) {
    fd_release_iov(iov, stack_iov);
    return (uint64_t)-9;
  }
  ct->current_io_flags = (uint32_t)flags | IO_FLAGS_VALID;

  bool fuse_device = fuse_is_device(node);
  if (fuse_device || pipe_is_packet(node)) {
    int64_t result = fd_readv_packet(node, iov, iovcnt, fuse_device);
    ct->current_io_flags = 0;
    fd_put_node(ref); fd_release_iov(iov, stack_iov);
    return (uint64_t)result;
  }

  size_t total = 0;

  for (uint64_t i = 0; i < iovcnt; i++) {
    uint64_t base = iov[i].iov_base;
    uint64_t len = iov[i].iov_len;
    if (len == 0)
      continue;
    if (!is_user_range((const void *)base, len)) {
      ct->current_io_flags = 0;
      fd_put_node(ref);
      fd_release_iov(iov, stack_iov);
      return (uint64_t)-14;
    }
    int32_t bytes_read =
        (int32_t)fd_read_to_user(node, offset + total, len,
                                 (uint8_t *)base);
    if (bytes_read < 0) {
      if (total > 0)
        break;
      ct->current_io_flags = 0;
      fd_put_node(ref);
      fd_release_iov(iov, stack_iov);
      return (uint64_t)(int64_t)bytes_read;
    }
    total += (size_t)bytes_read;
    if ((uint32_t)bytes_read < len)
      break;
  }
  if (total > 0)
    fd_advance_offset(ct, fd, node, total);
  ct->current_io_flags = 0;
  fd_put_node(ref);
  fd_release_iov(iov, stack_iov);
  return total;
}

/* 4 KiB writes, for when there is no memory for the whole payload. */
static __attribute__((noinline)) uint64_t
fd_writev_chunked(uint64_t fd, const struct user_iovec *iov, uint64_t iovcnt,
                  bool is_stream_sock) {
  uint8_t chunk[4096];
  size_t total = 0;
  for (uint64_t i = 0; i < iovcnt; i++) {
    uint64_t ubase = iov[i].iov_base;
    size_t rem = (size_t)iov[i].iov_len;
    while (rem > 0) {
      size_t step = rem < sizeof(chunk) ? rem : sizeof(chunk);
      if (copy_from_user(chunk, (const void *)ubase, step) != 0) {
        return total > 0 ? total : (uint64_t)-14;
      }
      int64_t w;
      if (is_stream_sock) {
        socket_t *s = socket_from_fd((int)fd);
        if (!s || s->closing || !s->ops || !s->ops->sendmsg) {
          if (s) socket_fd_put(s);
          return total > 0 ? total : (uint64_t)-32;
        }
        struct iovec ciov = {.iov_base = chunk, .iov_len = step};
        struct msghdr cmsg = {0};
        cmsg.msg_iov = &ciov;
        cmsg.msg_iovlen = 1;
        w = (int64_t)s->ops->sendmsg(s, &cmsg, 0);
        socket_fd_put(s);
      } else {
        w = fd_write((int)fd, chunk, step);
      }
      if (w < 0) {
        return total > 0 ? total : (uint64_t)w;
      }
      total += (size_t)w;
      if ((size_t)w < step) {
        return total;
      }
      ubase += step;
      rem -= step;
    }
  }
  return total;
}

uint64_t sys_writev(uint64_t fd, uint64_t iov_u, uint64_t iovcnt,
                           uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  if (iovcnt == 0)
    return 0;
  if (iovcnt > 1024)
    return (uint64_t)-22;

  if (!is_user_range((const void *)iov_u, iovcnt * ((sched_get_current() && sched_get_current()->seccomp_compat_dispatch)
                               ? 8 : sizeof(struct user_iovec))))
    return (uint64_t)-14;

  /* The syscall runs with SMAP enabled. Keep both the descriptors and their
   * payloads in kernel memory before any socket/filesystem path inspects them;
   * a range check alone does not make direct user loads safe. Small descriptor
   * counts stay on the stack; the payload itself always needs the heap. */
  struct user_iovec stack_iov[FD_IOV_STACK_MAX];
  struct user_iovec *iov = NULL;
  int snap_rc = fd_snap_iov(iov_u, iovcnt, stack_iov, &iov);
  if (snap_rc != 0)
    return (uint64_t)snap_rc;
  struct iovec stack_kvec[FD_IOV_STACK_MAX];
  struct iovec *kernel_iov = iovcnt <= FD_IOV_STACK_MAX
                                 ? stack_kvec
                                 : kmalloc(iovcnt * sizeof(*kernel_iov));
  if (!kernel_iov) {
    fd_release_iov(iov, stack_iov);
    return (uint64_t)-12;
  }
  size_t payload_size = 0;

  for (uint64_t i = 0; i < iovcnt; i++) {
    uint64_t len = iov[i].iov_len;
    if ((len && !is_user_range((const void *)iov[i].iov_base, len)) ||
        len > SIZE_MAX - payload_size) {
      fd_release_kvec(kernel_iov, stack_kvec);
      fd_release_iov(iov, stack_iov);
      return (uint64_t)-14;
    }
    kernel_iov[i].iov_len = (size_t)len;
    payload_size += (size_t)len;
  }
  uint8_t stack_payload[1024];
  uint8_t *payload = payload_size == 0 ? NULL
                   : (payload_size <= sizeof(stack_payload) ? stack_payload
                                                            : kmalloc_fallback(payload_size));
  if (payload_size && !payload) {
    extern size_t mm_file_cache_reclaim(size_t target_pages);
    extern size_t vfs_dentry_reclaim_pages(size_t target_pages);
    mm_file_cache_reclaim(payload_size / 4096 + 16);
    vfs_dentry_reclaim_pages(64);
    payload = kmalloc_fallback(payload_size);
  }
  if (payload_size && !payload) {
    socket_t *chk_sock = socket_from_fd((int)fd);
    bool is_stream_sock = chk_sock && chk_sock->type == 1 &&
                          chk_sock->ops && chk_sock->ops->sendmsg;
    if (chk_sock && !is_stream_sock) {
      socket_fd_put(chk_sock);
      fd_release_kvec(kernel_iov, stack_kvec);
      fd_release_iov(iov, stack_iov);
      return (uint64_t)-12;
    }
    if (chk_sock)
      socket_fd_put(chk_sock);

    struct thread *writer = sched_get_current();
    vfs_node_t *chk_node = !is_stream_sock ? fd_pin_node(writer, fd, NULL, NULL) : NULL;
    bool is_fuse = chk_node && fuse_is_device(chk_node);
    if (chk_node) vfs_close(chk_node);
    if (is_fuse) {
      fd_release_kvec(kernel_iov, stack_kvec);
      fd_release_iov(iov, stack_iov);
      return (uint64_t)-12;
    }

    uint64_t written = fd_writev_chunked(fd, iov, iovcnt, is_stream_sock);
    fd_release_kvec(kernel_iov, stack_kvec);
    fd_release_iov(iov, stack_iov);
    return written;
  }
  size_t payload_offset = 0;
  for (uint64_t i = 0; i < iovcnt; i++) {
    size_t len = (size_t)iov[i].iov_len;
    kernel_iov[i].iov_base = payload ? payload + payload_offset : NULL;
    if (len && copy_from_user(kernel_iov[i].iov_base,
                              (const void *)iov[i].iov_base, len) != 0) {
      if (payload && payload != stack_payload) kfree(payload);
      fd_release_kvec(kernel_iov, stack_kvec);
      fd_release_iov(iov, stack_iov);
      return (uint64_t)-14;
    }
    payload_offset += len;
  }

  /* Remember the last thing written to stderr, as sys_write() does: GLib and
   * most C++ runtimes report a fatal error with writev() just before abort(),
   * and that text is the only explanation a crash report can show. */
  if ((fd == 1 || fd == 2) && payload && payload_size) {
    struct thread *st = sched_get_current();
    if (st) {
      if (fd == 2) {
        size_t keep = payload_size < sizeof(st->last_stderr) - 1
                          ? payload_size : sizeof(st->last_stderr) - 1;
        memcpy(st->last_stderr, payload, keep);
        st->last_stderr[keep] = '\0';
      }
      if (uname_policy_watch_write(st))
        uname_policy_on_write(st, (int)fd, (const char *)payload, payload_size);
    }
  }

  /* A socket writev is one send operation.  Splitting it into write calls can
   * interleave vector fragments with another writer and corrupt protocols. */
  socket_t *sock = socket_from_fd((int)fd);
  if (sock) {
    if (sock->closing) {
      socket_fd_put(sock);
      if (payload && payload != stack_payload) kfree(payload);
      fd_release_kvec(kernel_iov, stack_kvec);
      fd_release_iov(iov, stack_iov);
      return (uint64_t)-32;
    }
    struct msghdr msg = {0};
    msg.msg_iov = kernel_iov;
    msg.msg_iovlen = (size_t)iovcnt;
    ssize_t ret = sock->ops && sock->ops->sendmsg
                      ? sock->ops->sendmsg(sock, &msg, 0)
                      : -95;
    socket_fd_put(sock);
    if (payload && payload != stack_payload) kfree(payload);
    fd_release_kvec(kernel_iov, stack_kvec);
    fd_release_iov(iov, stack_iov);
    return (uint64_t)ret;
  }

  /* /dev/fuse replies are one framed message. libfuse supplies its header
   * and body in separate vectors; neither fragment is a valid write alone. */
  struct thread *writer = sched_get_current();
  vfs_node_t *packet_node = fd_pin_node(writer, fd, NULL, NULL);
  if (fuse_is_device(packet_node)) {
    int32_t written = payload_size > UINT32_MAX ? -22 :
        (int32_t)vfs_write(packet_node, 0, (uint32_t)payload_size, payload);
    vfs_close(packet_node);
    if (payload && payload != stack_payload) kfree(payload);
    fd_release_kvec(kernel_iov, stack_kvec);
    fd_release_iov(iov, stack_iov);
    return (uint64_t)(int64_t)written;
  }
  if (packet_node) vfs_close(packet_node);

  /* The payload already sits contiguously in kernel memory, so issue one
   * write for the whole vector instead of one fd lookup/lock/offset update
   * per element.  This also keeps small vectors (e.g. header + body) atomic
   * on pipes. */
  size_t total = 0;
  for (uint64_t i = 0; i < 1 && payload_size; i++) {
    uint64_t base = (uint64_t)payload;
    uint64_t len = payload_size;

    int64_t w = fd_write((int)fd, (const void *)base, (size_t)len);
    if (w < 0) {
      if (payload && payload != stack_payload) kfree(payload);
      fd_release_kvec(kernel_iov, stack_kvec);
      fd_release_iov(iov, stack_iov);
      return total > 0 ? total : (uint64_t)w;
    }
    if (w == 0 && len != 0) {
      /* A non-empty write must never report zero-byte success: callers such
       * as curl retry/fail the download (apm saw this as stalled .apk
       * writes once /tmp filled). Filesystems now return -ENOSPC instead
       * of 0, so reaching here means a backend bug — report ENOSPC so
       * userspace sees "No space left" rather than generic EIO. */
      struct thread *t = sched_get_current();
      vfs_node_t *wnode = (t && FD_IN_RANGE(t, fd)) ? t->files->fds[fd] : NULL;
      uint64_t woff = (t && FD_IN_RANGE(t, fd)) ? fd_offset_get(t, fd) : 0;
      kprintf("%s", ("[WRITEV] zero write fd="));
      kprintf("%llu", (unsigned long long)(fd));
      kprintf("%s", (" len="));
      kprintf("%llu", (unsigned long long)(len));
      kprintf("%s", (" off="));
      kprintf("%llu", (unsigned long long)(woff));
      kprintf("%s", (" node="));
      if (wnode)
        kprintf("%s", (wnode->name));
      else
        kprintf("%s", ("(invalid)"));
      kprintf("%s", (" flags="));
      if (wnode)
        kprintf("%llu", (unsigned long long)(wnode->flags));
      else
        kprintf("%s", ("0"));
      kprintf("%s", (" file_len="));
      if (wnode)
        kprintf("%llu", (unsigned long long)(wnode->length));
      else
        kprintf("%s", ("0"));
      kprintf("%s", ("\n"));
      if (payload && payload != stack_payload) kfree(payload);
      fd_release_kvec(kernel_iov, stack_kvec);
      fd_release_iov(iov, stack_iov);
      return total > 0 ? total : (uint64_t)-28; /* ENOSPC */
    }
    total += (size_t)w;
    if ((size_t)w != len)
      break;
  }
  if (payload && payload != stack_payload) kfree(payload);
  fd_release_kvec(kernel_iov, stack_kvec);
  fd_release_iov(iov, stack_iov);
  return total;
}

// ---------------------------------------------------------------------------
// preadv / pwritev: vectored I/O at an explicit offset, fd position untouched.
// Mirrors readv/writev validation; like pread64/pwrite64 the offset is passed
// straight to the VFS layer (pipes and sockets ignore it there).
// ---------------------------------------------------------------------------

uint64_t sys_preadv(uint64_t fd, uint64_t iov_u, uint64_t iovcnt,
                           uint64_t offset, uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;

  if (iovcnt == 0)
    return 0;
  if (iovcnt > 1024)
    return (uint64_t)-22;

  if (!is_user_range((const void *)iov_u, iovcnt * ((sched_get_current() && sched_get_current()->seccomp_compat_dispatch)
                               ? 8 : sizeof(struct user_iovec))))
    return (uint64_t)-14;
  struct user_iovec stack_iov[FD_IOV_STACK_MAX];
  struct user_iovec *iov = NULL;
  int snap_rc = fd_snap_iov(iov_u, iovcnt, stack_iov, &iov);
  if (snap_rc != 0)
    return (uint64_t)snap_rc;

  struct thread *ct = sched_get_current();
  if (!ct || fd >= MAX_FDS) {
    fd_release_iov(iov, stack_iov);
    return (uint64_t)-9;
  }
  uint64_t flags = 0;
  vfs_node_t *node = fd_pin_node(ct, fd, NULL, &flags);
  if (!node) {
    fd_release_iov(iov, stack_iov);
    return (uint64_t)-9;
  }
  ct->current_io_flags = (uint32_t)flags | IO_FLAGS_VALID;

  size_t total = 0;

  for (uint64_t i = 0; i < iovcnt; i++) {
    uint64_t base = iov[i].iov_base;
    uint64_t len = iov[i].iov_len;
    if (len == 0)
      continue;
    if (!is_user_range((const void *)base, len)) {
      ct->current_io_flags = 0;
      vfs_close(node);
      fd_release_iov(iov, stack_iov);
      return (uint64_t)-14;
    }
    int32_t bytes_read =
        (int32_t)fd_read_to_user(node, offset + total, len,
                                 (uint8_t *)base);
    if (bytes_read < 0) {
      if (total > 0)
        break;
      ct->current_io_flags = 0;
      vfs_close(node);
      fd_release_iov(iov, stack_iov);
      return (uint64_t)(int64_t)bytes_read;
    }
    total += (size_t)bytes_read;
    if ((uint32_t)bytes_read < len)
      break;
  }
  ct->current_io_flags = 0;
  vfs_close(node);
  fd_release_iov(iov, stack_iov);
  return total;
}

uint64_t sys_pwritev(uint64_t fd, uint64_t iov_u, uint64_t iovcnt,
                            uint64_t offset, uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;

  if (iovcnt == 0)
    return 0;
  if (iovcnt > 1024)
    return (uint64_t)-22;

  if (!is_user_range((const void *)iov_u, iovcnt * ((sched_get_current() && sched_get_current()->seccomp_compat_dispatch)
                               ? 8 : sizeof(struct user_iovec))))
    return (uint64_t)-14;
  struct user_iovec stack_iov[FD_IOV_STACK_MAX];
  struct user_iovec *iov = NULL;
  int snap_rc = fd_snap_iov(iov_u, iovcnt, stack_iov, &iov);
  if (snap_rc != 0)
    return (uint64_t)snap_rc;

  struct thread *ct = sched_get_current();
  if (!ct || fd >= MAX_FDS) {
    fd_release_iov(iov, stack_iov);
    return (uint64_t)-9;
  }
  uint64_t flags = 0;
  vfs_node_t *node = fd_pin_node(ct, fd, NULL, &flags);
  if (!node) {
    fd_release_iov(iov, stack_iov);
    return (uint64_t)-9;
  }
  ct->current_io_flags = (uint32_t)flags | IO_FLAGS_VALID;

  size_t total = 0;

  for (uint64_t i = 0; i < iovcnt; i++) {
    uint64_t base = iov[i].iov_base;
    uint64_t len = iov[i].iov_len;
    if (len == 0)
      continue;
    if (!is_user_range((const void *)base, len)) {
      ct->current_io_flags = 0;
      vfs_close(node);
      fd_release_iov(iov, stack_iov);
      return (uint64_t)-14;
    }
    uint64_t end_offset;
    bool append = (flags & O_APPEND) && (node->flags & FS_TYPE_MASK) == FS_FILE;
    int32_t bytes_written = (int32_t)fd_write_from_user_node(
        node, offset + total, len, (const uint8_t *)base, append, &end_offset);
    if (bytes_written < 0) {
      if (total > 0)
        break;
      ct->current_io_flags = 0;
      vfs_close(node);
      fd_release_iov(iov, stack_iov);
      return (uint64_t)(int64_t)bytes_written;
    }
    total += (size_t)bytes_written;
    if ((uint32_t)bytes_written < len)
      break;
  }
  ct->current_io_flags = 0;
  vfs_close(node);
  fd_release_iov(iov, stack_iov);
  return total;
}

// ---------------------------------------------------------------------------
// sendfile
// ---------------------------------------------------------------------------

uint64_t sys_sendfile(uint64_t out_fd, uint64_t in_fd,
                             uint64_t offset_ptr, uint64_t count, uint64_t a4,
                             uint64_t a5) {
  (void)a4;
  (void)a5;
  struct thread *t = sched_get_current();
  if (!t || !FD_IN_RANGE(t, out_fd) || !FD_IN_RANGE(t, in_fd) || !fd_is_valid_node(t->files->fds[out_fd]) ||
      !fd_is_valid_node(t->files->fds[in_fd]))
    return (uint64_t)-9;

  vfs_node_t *out_node = t->files->fds[out_fd];
  vfs_node_t *in_node = t->files->fds[in_fd];

  uint64_t offset;
  if (offset_ptr) {
    uint64_t user_offset;
    if (!vmm_is_user_addr_range_valid(offset_ptr, sizeof(user_offset)) ||
        copy_from_user(&user_offset, (const void *)offset_ptr,
                       sizeof(user_offset)))
      return (uint64_t)-14;
    offset = user_offset;
  } else {
    offset = fd_offset_get(t, in_fd);
  }

  uint8_t stack_buf[FD_BOUNCE_STACK_MAX];
  size_t buf_cap = count > 4096 ? 4096 : (size_t)count;
  uint8_t *buffer = buf_cap <= sizeof(stack_buf) ? stack_buf : kmalloc_fallback(buf_cap);
  if (!buffer)
    return (uint64_t)-12;

  uint64_t total_sent = 0;
  int32_t error = 0; /* 0 bytes would mean the end of the file */
  while (total_sent < count) {
    uint32_t to_read =
        (count - total_sent > buf_cap) ? (uint32_t)buf_cap : (uint32_t)(count - total_sent);
    int32_t bytes_read =
        (int32_t)vfs_read(in_node, offset + total_sent, to_read, buffer);
    if (bytes_read <= 0) {
      error = bytes_read;
      break;
    }
    int32_t bytes_written = (int32_t)vfs_write(out_node, fd_offset_get(t, out_fd),
                                               (uint32_t)bytes_read, buffer);
    if (bytes_written <= 0) {
      error = bytes_written;
      break;
    }
    fd_set_offset(t, out_fd, out_node, fd_offset_get(t, out_fd) + (uint32_t)bytes_written);
    total_sent += (uint32_t)bytes_written;
    if (bytes_written < bytes_read)
      break;
  }

  if (buffer != stack_buf)
    kfree(buffer);
  if (!total_sent && error)
    return (uint64_t)(int64_t)error;
  if (offset_ptr) {
    uint64_t user_offset = (uint64_t)(offset + total_sent);
    if (copy_to_user((void *)offset_ptr, &user_offset, sizeof(user_offset)))
      return (uint64_t)-14;
  } else {
    fd_set_offset(t, in_fd, in_node, offset + total_sent);
  }

  return (uint64_t)total_sent;
}
