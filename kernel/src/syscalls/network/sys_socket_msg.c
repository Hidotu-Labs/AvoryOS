#include "sys_socket_internal.h"

static uint64_t sys_sendmsg(uint64_t sockfd, uint64_t msg_ptr, uint64_t flags,
                           uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  return socket_send_user_msg(sockfd, msg_ptr, flags, NULL);
}

// Syscall: recvmsg(int sockfd, struct msghdr *msg, int flags)
static uint64_t sys_recvmsg(uint64_t sockfd, uint64_t msg_ptr, uint64_t flags,
                            uint64_t _arg3, uint64_t _arg4, uint64_t _arg5) {
  (void)_arg3;
  (void)_arg4;
  (void)_arg5;

  struct thread *caller = sched_get_current();
  if (caller && caller->seccomp_compat_dispatch)
    return compat_socket_msg((int)sockfd, msg_ptr, (int)flags, true, NULL);

  int fd = (int)sockfd;

  // Get socket from FD
  socket_t *sock __attribute__((cleanup(socket_release_fd))) =
      socket_from_fd(fd);
  if (!sock) {
    return socket_eno_notsock(fd);
  }

  if (sock->closing) {
    return (uint64_t)-9;
  }

  struct socket_msg_bounce b;
  int berr = socket_msg_bounce_init(sock, &b, msg_ptr, false);
  if (berr < 0)
    return (uint64_t)(int64_t)berr;

  ssize_t total_received = 0;

  // Use family-specific recvmsg if available
  if (sock->ops && sock->ops->recvmsg) {
    total_received = sock->ops->recvmsg(sock, &b.kmsg, (int)flags);
  } else {
    /* Fill msg_name with the source address when requested.
     * Pull the first iovec as the data buffer and use recvfrom. */
    struct sockaddr *src_addr = (struct sockaddr *)b.kname;
    int src_addrlen = b.kname ? (int)b.orig_namelen : 0;

    for (size_t i = 0; i < b.iovlen; i++) {
      if (b.kiov[i].iov_len == 0) {
        continue;
      }

      ssize_t ret;
      if (i == 0 && src_addr) {
        /* First buffer: use recvfrom to capture source address */
        ret = socket_recvfrom(
            sock, b.kiov[i].iov_base, b.kiov[i].iov_len,
            (int)flags | (sock->flags & SOCK_NONBLOCK ? MSG_DONTWAIT : 0),
            src_addr, &src_addrlen);
        if (ret >= 0)
          b.kmsg.msg_namelen = (uint32_t)src_addrlen;
      } else {
        ret = socket_recv(sock, b.kiov[i].iov_base, b.kiov[i].iov_len, (int)flags);
      }

      if (ret < 0) {
        if (total_received == 0)
          total_received = ret;
        break;
      }

      total_received += ret;

      // If we received less than requested, we're done
      if ((size_t)ret < b.kiov[i].iov_len) {
        break;
      }
    }
    if (total_received >= 0) {
      b.kmsg.msg_controllen = 0;
      b.kmsg.msg_flags = 0;
    }
  }

  if (total_received >= 0) {
    size_t remaining = (size_t)total_received;
    for (size_t i = 0; i < b.iovlen && remaining > 0; i++) {
      size_t chunk = b.kiov[i].iov_len;
      if (chunk > remaining)
        chunk = remaining;
      if (chunk > 0 &&
          copy_to_user(b.uiov[i].iov_base, b.kiov[i].iov_base, chunk) != 0) {
        socket_msg_bounce_free(&b);
        return (uint64_t)-14;
      }
      remaining -= chunk;
    }
    if (b.kname && b.user_name && b.kmsg.msg_namelen > 0) {
      uint32_t copy_len = b.kmsg.msg_namelen;
      if (copy_len > b.orig_namelen)
        copy_len = b.orig_namelen;
      if (copy_to_user(b.user_name, b.kname, copy_len) != 0) {
        socket_msg_bounce_free(&b);
        return (uint64_t)-14;
      }
    }
    if (b.kcontrol && b.user_control && b.kmsg.msg_controllen > 0) {
      size_t copy_len = b.kmsg.msg_controllen;
      if (copy_len > b.orig_controllen)
        copy_len = b.orig_controllen;
      if (copy_to_user(b.user_control, b.kcontrol, copy_len) != 0) {
        socket_msg_bounce_free(&b);
        return (uint64_t)-14;
      }
    }
    struct msghdr *umsg = (struct msghdr *)msg_ptr;
    if (copy_to_user(&umsg->msg_namelen, &b.kmsg.msg_namelen, sizeof(umsg->msg_namelen)) != 0 ||
        copy_to_user(&umsg->msg_controllen, &b.kmsg.msg_controllen, sizeof(umsg->msg_controllen)) != 0 ||
        copy_to_user(&umsg->msg_flags, &b.kmsg.msg_flags, sizeof(umsg->msg_flags)) != 0) {
      socket_msg_bounce_free(&b);
      return (uint64_t)-14;
    }
  }

  socket_msg_bounce_free(&b);
  return (uint64_t)total_received;
}

struct mmsghdr {
  struct msghdr msg_hdr;
  unsigned int msg_len;
};

/* i386 mmsghdr: 28-byte compat_msghdr + u32 msg_len, no padding. The per-
 * message sendmsg/recvmsg already translate the compat msghdr for 32-bit
 * callers, so the vector walk only needs the narrower stride. */
#define COMPAT_MMSGHDR_SIZE 32u
#define COMPAT_MMSGHDR_LEN_OFF 28u
#ifndef MSG_WAITFORONE
#define MSG_WAITFORONE 0x10000
#endif

static void mmsg_layout(size_t *stride, size_t *len_off) {
  struct thread *caller = sched_get_current();
  if (caller && caller->seccomp_compat_dispatch) {
    *stride = COMPAT_MMSGHDR_SIZE;
    *len_off = COMPAT_MMSGHDR_LEN_OFF;
  } else {
    *stride = sizeof(struct mmsghdr);
    *len_off = __builtin_offsetof(struct mmsghdr, msg_len);
  }
}

// Syscall: sendmmsg(int sockfd, struct mmsghdr *msgvec, unsigned int vlen, int flags)
static uint64_t sys_sendmmsg(uint64_t sockfd, uint64_t msgvec_ptr, uint64_t vlen,
                             uint64_t flags, uint64_t _arg4, uint64_t _arg5) {
  (void)_arg4;
  (void)_arg5;

  if (!msgvec_ptr)
    return (uint64_t)-14; // EFAULT

  unsigned int count = (unsigned int)vlen;
  if (count == 0)
    return 0;
  if (count > 1024)
    count = 1024;

  size_t stride, len_off;
  mmsg_layout(&stride, &len_off);
  if (!vmm_is_user_addr_range_writable(msgvec_ptr, count * stride))
    return (uint64_t)-14; // EFAULT

  unsigned int sent_msgs = 0;

  for (unsigned int i = 0; i < count; i++) {
    uint64_t entry = msgvec_ptr + (uint64_t)i * stride;
    bool partial = false;
    uint64_t ret = socket_send_user_msg(sockfd, entry, flags, &partial);
    if ((int64_t)ret < 0) {
      if (sent_msgs > 0)
        return (uint64_t)sent_msgs;
      return ret;
    }
    unsigned int mlen = (unsigned int)ret;
    if (copy_to_user((void *)(entry + len_off), &mlen, sizeof(mlen)) != 0)
      return (uint64_t)-14;
    sent_msgs++;
    /* A short stream write must be resumed before sending the next message. */
    if (partial)
      break;
  }

  return (uint64_t)sent_msgs;
}

// Syscall: recvmmsg(int sockfd, struct mmsghdr *msgvec, unsigned int vlen, int flags, struct timespec *timeout)
static uint64_t sys_recvmmsg(uint64_t sockfd, uint64_t msgvec_ptr, uint64_t vlen,
                             uint64_t flags, uint64_t timeout_ptr, uint64_t _arg5) {
  (void)timeout_ptr;
  (void)_arg5;

  if (!msgvec_ptr)
    return (uint64_t)-14; // EFAULT

  unsigned int count = (unsigned int)vlen;
  if (count == 0)
    return 0;
  if (count > 1024)
    count = 1024;

  size_t stride, len_off;
  mmsg_layout(&stride, &len_off);
  if (!vmm_is_user_addr_range_writable(msgvec_ptr, count * stride))
    return (uint64_t)-14; // EFAULT

  unsigned int recvd_msgs = 0;
  uint64_t msg_flags = flags & ~(uint64_t)MSG_WAITFORONE;

  for (unsigned int i = 0; i < count; i++) {
    uint64_t entry = msgvec_ptr + (uint64_t)i * stride;
    uint64_t ret = sys_recvmsg(sockfd, entry, msg_flags, 0, 0, 0);
    if ((int64_t)ret < 0) {
      if (recvd_msgs > 0)
        return (uint64_t)recvd_msgs;
      return ret;
    }
    unsigned int mlen = (unsigned int)ret;
    if (copy_to_user((void *)(entry + len_off), &mlen, sizeof(mlen)) != 0)
      return (uint64_t)-14;
    recvd_msgs++;
    if (flags & MSG_DONTWAIT)
      break;
    /* Linux: after the first datagram, MSG_WAITFORONE stops blocking. */
    if (flags & MSG_WAITFORONE)
      msg_flags |= MSG_DONTWAIT;
  }

  return (uint64_t)recvd_msgs;
}

// Syscall: shutdown(int sockfd, int how)
static uint64_t sys_shutdown(uint64_t sockfd, uint64_t how, uint64_t _arg2,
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
  if (sock->closing) {
    return (uint64_t)-9;
  }

  if (!sock->ops || !sock->ops->shutdown) {
    return (uint64_t)-95; // EOPNOTSUPP
  }

  int ret = sock->ops->shutdown(sock, (int)how);
  return (uint64_t)ret;
}

/* SO_RCVTIMEO_NEW and SO_SNDTIMEO_NEW: 32-bit programs with a 64-bit time_t. */
static uint64_t socket_timeo_optname(uint64_t level, uint64_t optname) {
  if ((int)level == SOL_SOCKET && ((int)optname == 66 || (int)optname == 67))
    return (int)optname == 66 ? SO_RCVTIMEO : SO_SNDTIMEO;
  return optname;
}

// Syscall: getsockopt(int sockfd, int level, int optname, ...)
static uint64_t sys_getsockopt(uint64_t sockfd, uint64_t level,
                               uint64_t optname, uint64_t optval_ptr,
                               uint64_t optlen_ptr, uint64_t _arg5) {
  (void)_arg5;

  optname = socket_timeo_optname(level, optname);
  int fd = (int)sockfd;
  socket_t *sock __attribute__((cleanup(socket_release_fd))) =
      socket_from_fd(fd);
  if (!sock)
    return socket_eno_notsock(fd);

  if (!is_user_range((const void *)optlen_ptr, sizeof(int)))
    return (uint64_t)-14;

  int koptlen = 0;
  if (copy_from_user(&koptlen, (const void *)optlen_ptr, sizeof(int)) != 0)
    return (uint64_t)-14;

  if (koptlen < 0 || koptlen > 65536)
    return (uint64_t)-22;

  if (!is_user_ptr(optval_ptr) && !(optval_ptr == 0 && koptlen == 0))
    return (uint64_t)-14;

  if (optval_ptr != 0 && koptlen > 0 &&
      !is_user_range((const void *)optval_ptr, (size_t)koptlen))
    return (uint64_t)-14;

  int orig_optlen = koptlen;
  uint8_t stack_opt[64];
  void *koptval = NULL;
  if (optval_ptr != 0 && koptlen > 0) {
    koptval = (size_t)koptlen <= sizeof(stack_opt) ? (void *)stack_opt
                                                   : kmalloc((size_t)koptlen);
    if (!koptval)
      return (uint64_t)-12;
    if (copy_from_user(koptval, (const void *)optval_ptr, (size_t)koptlen) != 0) {
      if (koptval != stack_opt) kfree(koptval);
      return (uint64_t)-14;
    }
  }

  /* Netlink membership enumeration first queries the required buffer size
   * with a NULL value and zero length. Let the family implement that ABI. */
  if (sock->domain == AF_NETLINK && (int)level == SOL_NETLINK &&
      (int)optname == NETLINK_LIST_MEMBERSHIPS && sock->ops && sock->ops->getsockopt) {
    if (koptval && koptval != stack_opt) kfree(koptval);
    return (uint64_t)sock->ops->getsockopt(sock, (int)level, (int)optname,
                                         (void *)optval_ptr, (int *)optlen_ptr);
  }

  // Validate optlen
  if (koptlen < (int)sizeof(int) || !koptval) {
    if (koptval && koptval != stack_opt) kfree(koptval);
    return (uint64_t)-22; // EINVAL
  }

  int *val = (int *)koptval;

  // Handle socket-level options
  if ((int)level == SOL_SOCKET) {
    int handled = 1;
    switch ((int)optname) {
    case 10: /* SO_OOBINLINE: no OOB data delivery; report off like a fresh Linux socket. */
      *val = 0;
      koptlen = sizeof(int);
      break;
    case SO_TYPE:
      *val = sock->type;
      koptlen = sizeof(int);
      break;
    case SO_DOMAIN:
      *val = sock->domain;
      koptlen = sizeof(int);
      break;
    case SO_PROTOCOL:
      *val = sock->protocol;
      koptlen = sizeof(int);
      break;
    case SO_ERROR:
      // Let the family report connection errors (e.g. failed non-blocking
      // connect); fall back to the generic socket error.
      if (sock->ops && sock->ops->getsockopt) {
        int ret = sock->ops->getsockopt(sock, (int)level, (int)optname,
                                        (void *)optval_ptr, (int *)optlen_ptr);
        if (ret == 0) {
          if (koptval != stack_opt) kfree(koptval);
          return 0;
        }
      }
      *val = socket_get_error(sock);
      koptlen = sizeof(int);
      break;
    case SO_RCVBUF:
      *val = sock->rcvbuf;
      koptlen = sizeof(int);
      break;
    case SO_SNDBUF:
      *val = sock->sndbuf;
      koptlen = sizeof(int);
      break;
    case SO_REUSEADDR:
      *val = sock->reuseaddr;
      koptlen = sizeof(int);
      break;
    default:
      handled = 0;
      break;
    }
    if (handled) {
      int copy_len = koptlen < orig_optlen ? koptlen : orig_optlen;
      int err = 0;
      if ((copy_len > 0 && copy_to_user((void *)optval_ptr, koptval, (size_t)copy_len) != 0) ||
          copy_to_user((void *)optlen_ptr, &koptlen, sizeof(int)) != 0)
        err = -14;
      if (koptval != stack_opt) kfree(koptval);
      return (uint64_t)(int64_t)err;
    }
  }

  // Try family-specific handler
  if (sock->ops && sock->ops->getsockopt) {
    if (koptval != stack_opt) kfree(koptval);
    int ret = sock->ops->getsockopt(sock, (int)level, (int)optname,
                                    (void *)optval_ptr, (int *)optlen_ptr);
    /* The family owns this option's result. In particular ERANGE must keep
     * the required SO_PEERGROUPS length, and ENOTCONN/EINVAL must not be
     * converted to ENOPROTOOPT by the generic fallback below. */
    return (uint64_t)ret;
  }

  // Generic SOL_SOCKET integer-option fallback. Linux accepts these on every
  // socket type with sensible defaults; failing them with ENOPROTOOPT breaks
  // pipewire/SPA, dbus and other runtimes that probe buffer sizes, timestamps
  // or credentials unconditionally. This mirrors what sys_setsockopt() already
  // does (stub success) so set-then-get stays coherent.
  if ((int)level == SOL_SOCKET && koptlen >= (int)sizeof(int)) {
    int handled = 1;
    switch ((int)optname) {
    case SO_DONTROUTE:
    case SO_BROADCAST:
    case SO_OOBINLINE:
    case SO_PRIORITY:
    case SO_BSDCOMPAT:
    case SO_REUSEPORT:
    case SO_RCVLOWAT:
    case SO_SNDLOWAT:
    case 29: // SO_TIMESTAMP
    case 35: // SO_TIMESTAMPNS
    case 37: // SO_TIMESTAMPING
    case 41: // SO_SELECT_ERR_QUEUE
    case 39: // SO_DOMAIN (non-generic sockets)
    case 38: // SO_PROTOCOL (non-generic sockets)
      *(int *)koptval = 0;
      koptlen = sizeof(int);
      break;
    case SO_LINGER: {
      // struct linger { int l_onoff, l_linger; } — report disabled.
      if (koptlen >= 8) {
        ((int *)koptval)[0] = 0;
        ((int *)koptval)[1] = 0;
        koptlen = 8;
      } else {
        handled = 0;
      }
      break;
    }
    case SO_RCVTIMEO:
    case SO_SNDTIMEO: {
      // struct timeval { long tv_sec, tv_usec; } — report zero timeout.
      // Some callers pass an int-sized buffer; honor that too.
      if (koptlen >= 16) {
        ((long *)koptval)[0] = 0;
        ((long *)koptval)[1] = 0;
        koptlen = 16;
      } else {
        *(int *)koptval = 0;
        koptlen = sizeof(int);
      }
      break;
    }
    default:
      handled = 0;
      break;
    }
    if (handled) {
      int copy_len = koptlen < orig_optlen ? koptlen : orig_optlen;
      int err = 0;
      if ((copy_len > 0 && copy_to_user((void *)optval_ptr, koptval, (size_t)copy_len) != 0) ||
          copy_to_user((void *)optlen_ptr, &koptlen, sizeof(int)) != 0)
        err = -14;
      if (koptval != stack_opt) kfree(koptval);
      return (uint64_t)(int64_t)err;
    }
  }

  if (koptval != stack_opt) kfree(koptval);
  char opt_buf[48];
  snprintf(opt_buf, sizeof(opt_buf), "getsockopt lvl=%d opt=%d", (int)level, (int)optname);
  sysdiag_record_unimplemented_feature("socket", opt_buf, sched_get_current(), -92);
  return (uint64_t)-92; // ENOPROTOOPT
}

// Syscall: setsockopt(int sockfd, int level, int optname, ...)
static uint64_t sys_setsockopt(uint64_t sockfd, uint64_t level,
                               uint64_t optname, uint64_t optval_ptr,
                               uint64_t optlen, uint64_t _arg5) {
  (void)_arg5;

  optname = socket_timeo_optname(level, optname);
  int fd = (int)sockfd;

  // Get socket from FD
  socket_t *sock __attribute__((cleanup(socket_release_fd))) =
      socket_from_fd(fd);
  if (!sock) {
    return socket_eno_notsock(fd);
  }

  // Validate optlen — must be at least 1 byte (timeval, int, etc.)
  if (optlen < 1 || optlen > 65536) {
    return (uint64_t)-22; // EINVAL
  }

  // Validate pointer
  if (!is_user_range((const void *)optval_ptr, (size_t)optlen)) {
    return (uint64_t)-14; // EFAULT
  }

  uint8_t stack_opt[64];
  void *koptval = optlen <= sizeof(stack_opt) ? (void *)stack_opt
                                              : kmalloc((size_t)optlen);
  if (!koptval) {
    return (uint64_t)-12;
  }
  if (copy_from_user(koptval, (const void *)optval_ptr, (size_t)optlen) != 0) {
    if (koptval != stack_opt) kfree(koptval);
    return (uint64_t)-14;
  }

  // Handle socket-level options. These are remembered on the generic socket
  // and then forwarded to the family handler so TCP/UDP can apply them.
  bool sol_handled = false;
  if ((int)level == SOL_SOCKET && optlen >= sizeof(int)) {
    const int *val = (const int *)koptval;
    switch ((int)optname) {
    case SO_RCVBUF:
    case SO_RCVBUFFORCE: {
      int v = *val;
      if (v < 256)
        v = 256;
      if (v > 1024 * 1024)
        v = 1024 * 1024; // 1MB max
      sock->rcvbuf = v;
      sol_handled = true;
      break;
    }
    case SO_SNDBUF:
    case SO_SNDBUFFORCE: {
      int v = *val;
      if (v < 256)
        v = 256;
      if (v > 1024 * 1024)
        v = 1024 * 1024; // 1MB max
      sock->sndbuf = v;
      sol_handled = true;
      break;
    }
    case SO_REUSEADDR:
      sock->reuseaddr = *val;
      sol_handled = true;
      break;
    case SO_KEEPALIVE:
    case SO_BROADCAST:
    case SO_RCVTIMEO:
    case SO_SNDTIMEO:
    case SO_LINGER:
      sol_handled = true;
      break;
    default:
      break;
    }
  }

  // Try family-specific handler
  if (koptval != stack_opt) kfree(koptval);
  if (sock->ops && sock->ops->setsockopt) {
    int ret = sock->ops->setsockopt(sock, (int)level, (int)optname,
                                    (const void *)optval_ptr, (int)optlen);
    /* A generic option can fall back when the family does not implement it,
     * but recognized invalid lengths or copy faults must reach the caller. */
    if (sol_handled && ret == -92)
      return 0;
    return (uint64_t)ret;
  }

  if (sol_handled)
    return 0;

  // Default stub for common SOL_SOCKET options if not handled by family
  if ((int)level == SOL_SOCKET) {
    switch ((int)optname) {
    case SO_PASSCRED:
    case 26: // SO_ATTACH_FILTER
      return 0;
    }
  }

  // Unknown level/option — stub success to avoid breaking applications
  return 0;
}

// Syscall: getsockname(int sockfd, struct sockaddr *addr, ...)
static uint64_t sys_getsockname(uint64_t sockfd, uint64_t addr_ptr,
                                uint64_t addrlen_ptr, uint64_t _arg3,
                                uint64_t _arg4, uint64_t _arg5) {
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
  if (sock->closing) {
    return (uint64_t)-9;
  }

  // Validate user pointers
  if (!is_user_ptr(addr_ptr)) {
    return (uint64_t)-14; // EFAULT
  }

  if (!is_user_ptr(addrlen_ptr)) {
    return (uint64_t)-14; // EFAULT
  }

  if (!is_user_range((void *)addrlen_ptr, sizeof(int))) {
    return (uint64_t)-14;
  }

  int user_addrlen = 0;
  if (copy_from_user(&user_addrlen, (void *)addrlen_ptr, sizeof(int)) != 0) {
    return (uint64_t)-14;
  }
  if (user_addrlen < 0) {
    return (uint64_t)-22;
  }

  uint8_t kaddr_buf[128];
  /* Families fill a kernel buffer independently of the user's capacity.
   * copy_sockaddr_out truncates the copy and returns the complete length. */
  int kaddrlen = sizeof(kaddr_buf);
  int ret = socket_getsockname(sock, (struct sockaddr *)kaddr_buf, &kaddrlen);
  if (ret < 0) {
    return (uint64_t)ret;
  }

  ret = copy_sockaddr_out(addr_ptr, addrlen_ptr, (struct sockaddr *)kaddr_buf,
                          kaddrlen);
  return (uint64_t)ret;
}

// Syscall: getpeername(int sockfd, struct sockaddr *addr, ...)
static uint64_t sys_getpeername(uint64_t sockfd, uint64_t addr_ptr,
                                uint64_t addrlen_ptr, uint64_t _arg3,
                                uint64_t _arg4, uint64_t _arg5) {
  (void)_arg3;
  (void)_arg4;
  (void)_arg5;

  int fd = (int)sockfd;

  // Get socket from FD
  socket_t *sock __attribute__((cleanup(socket_release_fd))) =
      socket_from_fd(fd);
  if (!sock) {
    // GLib deliberately probes stderr with getpeername() and relies on
    // ENOTSOCK for a valid descriptor that is not a socket.
    return socket_eno_notsock(fd);
  }
  if (sock->closing) {
    return (uint64_t)-9;
  }

  // Validate user pointers
  if (!is_user_ptr(addr_ptr)) {
    return (uint64_t)-14; // EFAULT
  }

  if (!is_user_ptr(addrlen_ptr)) {
    return (uint64_t)-14; // EFAULT
  }

  if (!is_user_range((void *)addrlen_ptr, sizeof(int))) {
    return (uint64_t)-14;
  }

  int user_addrlen = 0;
  if (copy_from_user(&user_addrlen, (void *)addrlen_ptr, sizeof(int)) != 0) {
    return (uint64_t)-14;
  }
  if (user_addrlen < 0) {
    return (uint64_t)-22;
  }

  uint8_t kaddr_buf[128];
  /* Families fill a kernel buffer independently of the user's capacity.
   * copy_sockaddr_out truncates the copy and returns the complete length. */
  int kaddrlen = sizeof(kaddr_buf);
  int ret = socket_getpeername(sock, (struct sockaddr *)kaddr_buf, &kaddrlen);
  if (ret < 0) {
    return (uint64_t)ret;
  }

  ret = copy_sockaddr_out(addr_ptr, addrlen_ptr, (struct sockaddr *)kaddr_buf,
                          kaddrlen);
  return (uint64_t)ret;
}

// Socket Syscall Registration
void syscall_register_socket(void) {
  syscall_register(SYS_SOCKET, sys_socket);
  syscall_register(SYS_SOCKETPAIR, sys_socketpair);
  syscall_register(SYS_BIND, sys_bind);
  syscall_register(SYS_CONNECT, sys_connect);
  syscall_register(SYS_LISTEN, sys_listen);
  syscall_register(SYS_ACCEPT, sys_accept);
  syscall_register(SYS_ACCEPT4, sys_accept4);
  syscall_register(SYS_SENDTO, sys_sendto);
  syscall_register(SYS_RECVFROM, sys_recvfrom);
  syscall_register(SYS_RECVMSG, sys_recvmsg);
  syscall_register(SYS_SHUTDOWN, sys_shutdown);
  syscall_register(SYS_SETSOCKOPT, sys_setsockopt);
  syscall_register(SYS_GETSOCKOPT, sys_getsockopt);
  syscall_register(SYS_SENDMSG, sys_sendmsg);
  syscall_register(SYS_SENDMMSG, sys_sendmmsg);
  syscall_register(SYS_RECVMMSG, sys_recvmmsg);
  syscall_register(SYS_GETSOCKNAME, sys_getsockname);
  syscall_register(SYS_GETPEERNAME, sys_getpeername);

  kprintf("%s", ("[OK] Socket syscalls registered\n"));
}
