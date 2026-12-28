#include "sys_socket_internal.h"

#define SOCKET_FD_FLAGS_CLOEXEC_BIT (1u << 24)

/* Release the descriptor lookup reference on every syscall return path. */
void socket_release_fd(socket_t **sock) {
  if (*sock)
    socket_fd_put(*sock);
}

/* Linux distinguishes a closed/invalid descriptor (EBADF) from a valid
 * descriptor whose underlying object is not a socket (ENOTSOCK).  Libraries
 * depend on the difference: PulseAudio's pa_write() tries send() first and
 * only falls back to write() when errno is ENOTSOCK, so answering EBADF for
 * its wakeup pipe makes every libpulse mainloop wakeup fail.  GLib probes
 * stderr with getpeername() for the same reason. */
uint64_t socket_eno_notsock(int fd) {
  struct thread *current = sched_get_current();
  bool fd_exists = false;
  if (current && current->files && fd >= 0 && fd < MAX_FDS) {
    spinlock_acquire(&current->files->lock);
    if ((uint32_t)fd < current->files->capacity)
      fd_exists = fd_is_valid_node(current->files->fds[fd]);
    spinlock_release(&current->files->lock);
  }
  return fd_exists ? (uint64_t)-88 : (uint64_t)-9;
}

int copy_sockaddr_out(uint64_t addr_ptr, uint64_t addrlen_ptr,
                             const struct sockaddr *kaddr, int kaddrlen) {
  /* accept() skips this helper when the caller omits its peer address.
   * Name queries must still publish the full length for a zero-byte buffer. */
  if (!addrlen_ptr)
    return -14;

  if (!is_user_ptr(addr_ptr) || !is_user_ptr(addrlen_ptr))
    return -14; // EFAULT

  if (!is_user_range((void *)addrlen_ptr, sizeof(int)))
    return -14;

  int user_len = 0;
  if (copy_from_user(&user_len, (void *)addrlen_ptr, sizeof(int)) != 0)
    return -14;
  if (user_len < 0)
    return -22; // EINVAL

  int copy = kaddrlen < user_len ? kaddrlen : user_len;
  if (copy > 0) {
    if (!is_user_range((void *)addr_ptr, (size_t)copy))
      return -14;
    if (copy_to_user((void *)addr_ptr, kaddr, (unsigned long)copy) != 0)
      return -14;
  }

  if (copy_to_user((void *)addrlen_ptr, &kaddrlen, sizeof(int)) != 0)
    return -14;

  return 0;
}

// Syscall: socket(int domain, int type, int protocol)
// ─────────────────────── Returns: file descriptor or negative error
uint64_t sys_socket(uint64_t domain, uint64_t type, uint64_t protocol,
                           uint64_t _arg3, uint64_t _arg4, uint64_t _arg5) {
  KTRACK(KSUBSYS_SOCKET);
  (void)_arg3;
  (void)_arg4;
  (void)_arg5;

  int dom = (int)domain;
  int typ = (int)type;
  int proto = (int)protocol;
  if (sched_get_current() && sched_get_current()->net_ns && dom == AF_QIPCRTR)
    return (uint64_t)-EAFNOSUPPORT;
  if ((dom == AF_INET || dom == AF_INET6) &&
      ((typ & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) == SOCK_RAW) &&
      !capability_has(sched_get_current(), CAP_NET_RAW)) return (uint64_t)-1;

  /* There is no audit subsystem yet. Linux-PAM treats EPROTONOSUPPORT
   * from audit_open() as auditing unavailable and preserves the PAM result.
   * Accepting this socket instead makes libaudit wait for an ACK that the
   * netlink stub never produces, stalling SDDM before its greeter starts. */
  if (dom == AF_NETLINK && proto == NETLINK_AUDIT)
    return (uint64_t)-EPROTONOSUPPORT;

  /* Runtimes probe for Multipath TCP and use this errno to fall back to TCP. */
  if ((dom == AF_INET || dom == AF_INET6) && proto == IPPROTO_MPTCP)
    return (uint64_t)-EPROTONOSUPPORT;

  // Create socket
  socket_t *sock = socket_create(dom, typ, proto);
  if (!sock) {
    // Determine error - extract base type for comparison
    int base = typ & ~SOCK_NONBLOCK & ~SOCK_CLOEXEC;
    if (dom != AF_UNIX && dom != AF_INET && dom != AF_INET6 &&
        dom != AF_NETLINK && dom != AF_QIPCRTR) {
      char buf[32];
      snprintf(buf, sizeof(buf), "af_domain=%d", dom);
      sysdiag_record_unimplemented_feature("socket", buf, sched_get_current(), -EAFNOSUPPORT);
      return (uint64_t)-EAFNOSUPPORT;
    }
    if (base != SOCK_STREAM && base != SOCK_DGRAM && base != SOCK_RAW &&
        base != SOCK_SEQPACKET) {
      char buf[32];
      snprintf(buf, sizeof(buf), "sock_type=%d", base);
      sysdiag_record_unimplemented_feature("socket", buf, sched_get_current(), -EPROTONOSUPPORT);
      return (uint64_t)-EPROTONOSUPPORT;
    }
    return (uint64_t)-12; // ENOMEM
  }

  // Allocate FD
  int fd = socket_alloc_fd(sock);
  if (fd < 0) {
    socket_put(sock);
    return (uint64_t)fd;
  }

  return (uint64_t)fd;
}

// Syscall: socketpair(int domain, int type, int protocol, int sv[2])
// ──────── Returns: 0 on success, negative error on failure
uint64_t sys_socketpair(uint64_t domain, uint64_t type,
                               uint64_t protocol, uint64_t sv_ptr,
                               uint64_t _arg4, uint64_t _arg5) {
  (void)_arg4;
  (void)_arg5;

  int dom = (int)domain;
  int typ = (int)type;
  int proto = (int)protocol;
  if (sched_get_current() && sched_get_current()->net_ns && dom == AF_QIPCRTR)
    return (uint64_t)-EAFNOSUPPORT;
  if ((dom == AF_INET || dom == AF_INET6) &&
      ((typ & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) == SOCK_RAW) &&
      !capability_has(sched_get_current(), CAP_NET_RAW)) return (uint64_t)-1;

  // Validate sv pointer
  if (!sv_ptr || !is_user_range((const void *)sv_ptr, sizeof(int) * 2) || (sv_ptr & 3)) {
    return (uint64_t)-14; // EFAULT
  }

  // Create socket pair
  socket_t *socks[2] = {NULL, NULL};
  int ret = socket_create_pair(dom, typ, proto, socks);
  if (ret < 0) {
    return (uint64_t)ret;
  }

  // Allocate FDs
  int fd0 = socket_alloc_fd(socks[0]);
  if (fd0 < 0) {
    socket_put(socks[0]);
    socket_put(socks[1]);
    return (uint64_t)fd0;
  }

  int fd1 = socket_alloc_fd(socks[1]);
  if (fd1 < 0) {
    socket_close_fd(fd0);
    socket_put(socks[1]);
    return (uint64_t)fd1;
  }

  // Write FDs to user space
  int sv[2] = {fd0, fd1};
  if (copy_to_user((void *)sv_ptr, sv, sizeof(sv)) != 0) {
    socket_close_fd(fd0);
    socket_close_fd(fd1);
    return (uint64_t)-14;
  }

  return 0;
}

// Syscall: bind(int sockfd, const struct sockaddr *addr, socklen_t addrlen)
uint64_t sys_bind(uint64_t sockfd, uint64_t addr_ptr, uint64_t addrlen,
                         uint64_t _arg3, uint64_t _arg4, uint64_t _arg5) {
  (void)_arg3;
  (void)_arg4;
  (void)_arg5;

  int fd = (int)sockfd;
  struct sockaddr *addr = (struct sockaddr *)addr_ptr;

  // Validate address pointer
  if (!is_user_ptr(addr_ptr)) {
    return (uint64_t)-14; // EFAULT
  }

  socket_t *sock __attribute__((cleanup(socket_release_fd))) =
      socket_from_fd(fd);
  if (!sock) {
    return socket_eno_notsock(fd);
  }

  uint8_t kaddr_buf[128];
  if (addrlen > sizeof(kaddr_buf))
  return (uint64_t)-22; // EINVAL

  if (!is_user_range((const void *)addr_ptr, addrlen))
  return (uint64_t)-14; // EFAULT

  memset(kaddr_buf, 0, sizeof(kaddr_buf));
  if (copy_from_user(kaddr_buf, (const void *)addr_ptr, addrlen) != 0)
  return (uint64_t)-14; // EFAULT
  struct sockaddr *kaddr = (struct sockaddr *)kaddr_buf;
  if (kaddr->sa_family == AF_UNIX && addrlen >= (int)offsetof(struct sockaddr_un, sun_path)) {
    struct sockaddr_un *sun = (struct sockaddr_un *)kaddr;
    int path_end = (int)addrlen - (int)offsetof(struct sockaddr_un, sun_path);
    if (path_end >= 0 && path_end < (int)sizeof(sun->sun_path))
      sun->sun_path[path_end] = '\0';
  }

  int ret = socket_bind(sock, kaddr, (int)addrlen);
  return (uint64_t)ret;
}

// Syscall: connect(int sockfd, const struct sockaddr *addr, socklen_t
// addrlen)
uint64_t sys_connect(uint64_t sockfd, uint64_t addr_ptr,
                            uint64_t addrlen, uint64_t _arg3, uint64_t _arg4,
                            uint64_t _arg5) {
  (void)_arg3;
  (void)_arg4;
  (void)_arg5;

  int fd = (int)sockfd;

  // Validate address pointer and range
  if (!is_user_ptr(addr_ptr) || !vmm_is_user_addr_range_valid(addr_ptr, addrlen)) {
    return (uint64_t)-14; // EFAULT
  }

  // Get socket from FD
  socket_t *sock __attribute__((cleanup(socket_release_fd))) =
      socket_from_fd(fd);
  if (!sock) {
    return socket_eno_notsock(fd);
  }

  // Copy sockaddr safely into kernel stack buffer before reading fields
  uint8_t kaddr_buf[128];
  if (addrlen > sizeof(kaddr_buf))
  return (uint64_t)-22; // EINVAL

  memset(kaddr_buf, 0, sizeof(kaddr_buf));
  if (!is_user_range((const void *)addr_ptr, addrlen) ||
      copy_from_user(kaddr_buf, (const void *)addr_ptr, addrlen) != 0)
  return (uint64_t)-14; // EFAULT
  struct sockaddr *kaddr = (struct sockaddr *)kaddr_buf;
  if (kaddr->sa_family == AF_UNIX && addrlen >= (int)offsetof(struct sockaddr_un, sun_path)) {
    struct sockaddr_un *sun = (struct sockaddr_un *)kaddr;
    int path_end = (int)addrlen - (int)offsetof(struct sockaddr_un, sun_path);
    if (path_end >= 0 && path_end < (int)sizeof(sun->sun_path))
      sun->sun_path[path_end] = '\0';
  }

  int ret = socket_connect(sock, kaddr, (int)addrlen);
  return (uint64_t)ret;
}

// Syscall: listen(int sockfd, int backlog)
uint64_t sys_listen(uint64_t sockfd, uint64_t backlog, uint64_t _arg2,
                           uint64_t _arg3, uint64_t _arg4, uint64_t _arg5) {
  (void)_arg2;
  (void)_arg3;
  (void)_arg4;
  (void)_arg5;

  int fd = (int)sockfd;
  // Get socket from FD
  socket_t *sock __attribute__((cleanup(socket_release_fd))) =
      socket_from_fd(fd);
  if (!sock) {
    return socket_eno_notsock(fd);
  }

  int ret = socket_listen(sock, (int)backlog);
  return (uint64_t)ret;
}

uint64_t sys_accept_impl(uint64_t sockfd, uint64_t addr_ptr,
                                uint64_t addrlen_ptr, uint64_t flags) {
  int fd = (int)sockfd;
  struct thread *t = sched_get_current();

  if (flags & ~(uint64_t)(SOCK_NONBLOCK | SOCK_CLOEXEC)) {
    return (uint64_t)-22; // EINVAL
  }

  // Get socket from FD
  socket_t *sock __attribute__((cleanup(socket_release_fd))) =
      socket_from_fd(fd);
  if (!sock) {
    return socket_eno_notsock(fd);
  }

  // Accept connection
  socket_t *newsock = NULL;
  int ret = socket_accept(sock, &newsock);
  if (ret < 0) {
    return (uint64_t)ret;
  }

  if (flags & SOCK_NONBLOCK) {
    newsock->flags |= SOCK_NONBLOCK;
  }

  // Fill peer address if the caller provided a buffer
  if (addr_ptr && addrlen_ptr) {
    uint8_t kaddr_buf[128];
    struct sockaddr *kaddr = (struct sockaddr *)kaddr_buf;
    int kaddrlen = (int)sizeof(kaddr_buf);

    if (newsock->ops && newsock->ops->getpeername &&
        newsock->ops->getpeername(newsock, kaddr, &kaddrlen) == 0) {
      int err = copy_sockaddr_out(addr_ptr, addrlen_ptr, kaddr, kaddrlen);
      if (err < 0) {
        socket_put(newsock);
        return (uint64_t)err;
      }
    } else {
      // rustix panics on addrlen > 0 with AF_UNSPEC; return anonymous unix.
      struct sockaddr_un anon;
      memset(&anon, 0, sizeof(anon));
      anon.sun_family = AF_UNIX;
      int err = copy_sockaddr_out(addr_ptr, addrlen_ptr,
                                  (struct sockaddr *)&anon,
                                  (int)sizeof(sa_family_t));
      if (err < 0) {
        socket_put(newsock);
        return (uint64_t)err;
      }
    }
  }

  // Allocate FD for new socket
  int newfd = socket_alloc_fd(newsock);
  if (newfd < 0) {
    socket_put(newsock);
    return (uint64_t)newfd;
  }

  if (FD_IN_RANGE(t, newfd)) {
    if (flags & SOCK_CLOEXEC)
      t->files->fd_flags[newfd] |= SOCKET_FD_FLAGS_CLOEXEC_BIT;
    if (flags & SOCK_NONBLOCK)
      t->files->fd_flags[newfd] |= SOCK_NONBLOCK;
  }

  return (uint64_t)newfd;
}
