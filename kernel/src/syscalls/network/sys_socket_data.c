#include "sys_socket_internal.h"

// Syscall: accept(int sockfd, struct sockaddr *addr, socklen_t *addrlen)
uint64_t sys_accept(uint64_t sockfd, uint64_t addr_ptr,
                           uint64_t addrlen_ptr, uint64_t _arg3, uint64_t _arg4,
                           uint64_t _arg5) {
  (void)_arg3;
  (void)_arg4;
  (void)_arg5;
  return sys_accept_impl(sockfd, addr_ptr, addrlen_ptr, 0);
}

// Syscall: accept4(int sockfd, struct sockaddr *addr, socklen_t *addrlen, int flags)
uint64_t sys_accept4(uint64_t sockfd, uint64_t addr_ptr,
                            uint64_t addrlen_ptr, uint64_t flags, uint64_t _arg4,
                            uint64_t _arg5) {
  (void)_arg4;
  (void)_arg5;
  return sys_accept_impl(sockfd, addr_ptr, addrlen_ptr, flags);
}

/* Allocate a socket bounce buffer, capping/stepping down on SOCK_STREAM
 * to avoid large contiguous allocations and reclaim storms. */
static uint8_t *socket_alloc_bounce_buf(socket_t *sock, size_t *cap,
                                        uint8_t *stack_buf, size_t stack_cap,
                                        bool allow_stepdown) {
  bool stream_stepdown = allow_stepdown && sock && sock->type == SOCK_STREAM;
  if (stream_stepdown && *cap > 16384)
    *cap = 16384;
  if (*cap <= stack_cap)
    return stack_buf;

  uint8_t *kbuf = (uint8_t *)kmalloc_fallback(*cap);
  if (kbuf)
    return kbuf;

  if (stream_stepdown) {
    for (size_t try_cap = *cap >> 1; try_cap > stack_cap; try_cap >>= 1) {
      kbuf = (uint8_t *)kmalloc_fallback(try_cap);
      if (kbuf) {
        *cap = try_cap;
        return kbuf;
      }
    }
    *cap = stack_cap;
    return stack_buf;
  }

  extern size_t mm_file_cache_reclaim(size_t target_pages);
  extern size_t vfs_dentry_reclaim_pages(size_t target_pages);
  mm_file_cache_reclaim(*cap / 4096 + 16);
  vfs_dentry_reclaim_pages(64);
  return (uint8_t *)kmalloc_fallback(*cap);
}

/* The first part of a large stream send went out whole: send the rest as well, as
 * programs with a blocking socket expect. Returns the new total. */
static __attribute__((noinline)) ssize_t
socket_send_rest(socket_t *sock, const struct iovec *uiov, size_t iovlen,
                 size_t done, int flags) {
  enum { CHUNK = 16384, TOTAL_MAX = 0x7ffff000 };
  uint8_t *kbuf = kmalloc_fallback(CHUNK);
  if (!kbuf)
    return (ssize_t)done;
  size_t total = done;
  for (size_t i = 0; i < iovlen; i++) {
    size_t len = uiov[i].iov_len, off = done < len ? done : len;
    done -= off;
    while (off < len) {
      const uint8_t *from = (const uint8_t *)uiov[i].iov_base + off;
      size_t step = len - off < CHUNK ? len - off : CHUNK;
      if (step > TOTAL_MAX - total)
        step = TOTAL_MAX - total;
      if (!step || !is_user_range(from, step) || copy_from_user(kbuf, from, step))
        goto out;
      ssize_t ret = socket_send(sock, kbuf, step, flags);
      if (ret > 0)
        total += (size_t)ret;
      if (ret != (ssize_t)step)
        goto out; /* full, interrupted or closed: the next call reports it */
      off += step;
    }
  }
out:
  kfree(kbuf);
  return (ssize_t)total;
}

static bool socket_is_byte_stream(const socket_t *sock) {
  return sock->type == SOCK_STREAM &&
         (sock->domain == AF_INET || sock->domain == AF_INET6 ||
          sock->domain == AF_UNIX);
}

// Syscall: sendto(int sockfd, const void *buf, size_t len, int flags, ...)
uint64_t sys_sendto(uint64_t sockfd, uint64_t buf_ptr, uint64_t len,
                           uint64_t flags, uint64_t dest_addr_ptr,
                           uint64_t addrlen) {
  int fd = (int)sockfd;

  // Validate buffer pointer
  if (len > 0 && !is_user_range((const void *)buf_ptr, len)) {
    return (uint64_t)-14; // EFAULT
  }

  if (len == 0) {
    return 0;
  }

  // Get socket from FD
  socket_t *sock __attribute__((cleanup(socket_release_fd))) =
      socket_from_fd(fd);
  if (!sock) {
    return socket_eno_notsock(fd);
  }
  if (sock->closing) {
    return (uint64_t)-9;
  }

  uint8_t kaddr_buf[128];
  struct sockaddr *dest_addr = NULL;
  if (dest_addr_ptr) {
    if (addrlen > sizeof(kaddr_buf))
      return (uint64_t)-22;
    if (!is_user_range((const void *)dest_addr_ptr, addrlen) ||
        copy_from_user(kaddr_buf, (const void *)dest_addr_ptr, addrlen) != 0) {
      return (uint64_t)-14;
    }
    dest_addr = (struct sockaddr *)kaddr_buf;
  }

  uint8_t stack_buf[4096];
  size_t copy_len = (size_t)len;
  uint8_t *kbuf = socket_alloc_bounce_buf(sock, &copy_len, stack_buf,
                                          sizeof(stack_buf), true);
  if (!kbuf) {
    return (uint64_t)-12; // ENOMEM
  }
  if (copy_from_user(kbuf, (const void *)buf_ptr, copy_len) != 0) {
    if (kbuf != stack_buf)
      kfree(kbuf);
    return (uint64_t)-14;
  }

  ssize_t ret =
      socket_sendto(sock, kbuf, copy_len, (int)flags, dest_addr, (int)addrlen);
  if (kbuf != stack_buf)
    kfree(kbuf);
  if (copy_len < len && ret == (ssize_t)copy_len && socket_is_byte_stream(sock)) {
    struct iovec iov = {.iov_base = (void *)buf_ptr, .iov_len = (size_t)len};
    ret = socket_send_rest(sock, &iov, 1, copy_len, (int)flags);
  }
  return (uint64_t)ret;
}

// Syscall: recvfrom(int sockfd, void *buf, size_t len, int flags, ...)
uint64_t sys_recvfrom(uint64_t sockfd, uint64_t buf_ptr, uint64_t len,
                             uint64_t flags, uint64_t src_addr_ptr,
                             uint64_t addrlen_ptr) {
  int fd = (int)sockfd;

  // Validate buffer pointer
  if (len > 0 && !is_user_range((const void *)buf_ptr, len)) {
    return (uint64_t)-14; // EFAULT
  }

  // Get socket from FD
  socket_t *sock __attribute__((cleanup(socket_release_fd))) =
      socket_from_fd(fd);
  if (!sock) {
    return socket_eno_notsock(fd);
  }
  if (sock->closing) {
    return (uint64_t)-9;
  }

  uint8_t kaddr_buf[128];
  struct sockaddr *src_addr = NULL;
  int *addrlen = NULL;
  int k_addrlen = 0;

  if (addrlen_ptr) {
    if (!is_user_range((const void *)addrlen_ptr, sizeof(int)) ||
        copy_from_user(&k_addrlen, (const void *)addrlen_ptr, sizeof(int)) != 0) {
      return (uint64_t)-14;
    }
    if (k_addrlen < 0)
      return (uint64_t)-22;
    if ((size_t)k_addrlen > sizeof(kaddr_buf))
      k_addrlen = (int)sizeof(kaddr_buf);
    addrlen = &k_addrlen;
  }

  if (src_addr_ptr) {
    if (!addrlen_ptr || !is_user_range((const void *)src_addr_ptr, (size_t)k_addrlen)) {
      return (uint64_t)-14;
    }
    memset(kaddr_buf, 0, sizeof(kaddr_buf));
    src_addr = (struct sockaddr *)kaddr_buf;
  }

  uint8_t stack_buf[4096];
  size_t cap = (size_t)len;
  uint8_t *kbuf = socket_alloc_bounce_buf(sock, &cap, stack_buf,
                                          sizeof(stack_buf),
                                          (flags & 0x100) == 0);
  if (!kbuf) {
    return (uint64_t)-12; // ENOMEM
  }

  ssize_t ret = socket_recvfrom(sock, kbuf, cap, (int)flags, src_addr, addrlen);
  /* MSG_TRUNC can return the datagram length even for a zero-byte buffer. */
  size_t copied = ret > 0 ? ((size_t)ret < cap ? (size_t)ret : cap) : 0;
  if (copied && copy_to_user((void *)buf_ptr, kbuf, copied) != 0) {
    if (kbuf != stack_buf)
      kfree(kbuf);
    return (uint64_t)-14;
  }
  if (kbuf != stack_buf)
    kfree(kbuf);

  if (ret >= 0 && src_addr_ptr && k_addrlen > 0) {
    size_t copy_addr = (size_t)k_addrlen <= sizeof(kaddr_buf) ? (size_t)k_addrlen : sizeof(kaddr_buf);
    if (copy_to_user((void *)src_addr_ptr, kaddr_buf, copy_addr) != 0)
      return (uint64_t)-14;
  }
  if (ret >= 0 && addrlen_ptr) {
    if (copy_to_user((void *)addrlen_ptr, &k_addrlen, sizeof(int)) != 0)
      return (uint64_t)-14;
  }
  return (uint64_t)ret;
}

// Structures for recvmsg/sendmsg

struct compat_msghdr {
  uint32_t name, namelen, iov, iovlen, control, controllen, flags;
};
_Static_assert(sizeof(struct compat_msghdr) == 28, "i386 msghdr ABI");

/* i386 cmsghdr: {u32 len; i32 level; i32 type;} aligned to 4.
 * x86-64 cmsghdr: {u64 len; i32 level; i32 type;} aligned to 8. */
#define C32_ALIGN(x) (((x) + 3u) & ~(size_t)3u)
#define C64_ALIGN(x) (((x) + 7u) & ~(size_t)7u)

/* Convert a 32-bit control buffer (kernel copy) to native layout. */
static int compat_cmsg_to_native(const uint8_t *in, size_t in_len, uint8_t *out,
                                 size_t out_cap, size_t *out_len) {
  size_t ip = 0, op = 0;
  while (ip + 12 <= in_len) {
    uint32_t len;
    int32_t level, type;
    memcpy(&len, in + ip, 4);
    memcpy(&level, in + ip + 4, 4);
    memcpy(&type, in + ip + 8, 4);
    if (len < 12 || ip + len > in_len) return -22;
    size_t payload = len - 12;
    size_t need = C64_ALIGN(16 + payload);
    if (op + need > out_cap) return -90;
    uint64_t nlen = 16 + payload;
    memset(out + op, 0, need);
    memcpy(out + op, &nlen, 8);
    memcpy(out + op + 8, &level, 4);
    memcpy(out + op + 12, &type, 4);
    memcpy(out + op + 16, in + ip + 12, payload);
    op += need;
    ip += C32_ALIGN(len);
  }
  *out_len = op;
  return 0;
}

/* Convert native control output to 32-bit layout; sets *trunc on overflow. */
static size_t compat_cmsg_from_native(const uint8_t *in, size_t in_len,
                                      uint8_t *out, size_t out_cap, bool *trunc) {
  size_t ip = 0, op = 0;
  while (ip + 16 <= in_len) {
    uint64_t len;
    memcpy(&len, in + ip, 8);
    if (len < 16 || ip + len > in_len) break;
    size_t payload = (size_t)len - 16;
    size_t need = C32_ALIGN(12 + payload);
    if (op + 12 + payload > out_cap) { *trunc = true; break; }
    uint32_t nlen = (uint32_t)(12 + payload);
    memcpy(out + op, &nlen, 4);
    memcpy(out + op + 4, in + ip + 8, 8);
    memcpy(out + op + 12, in + ip + 16, payload);
    op = (op + need > out_cap) ? out_cap : op + need;
    ip += C64_ALIGN((size_t)len);
  }
  return op;
}

static bool socket_msg_is_partial(const struct iovec *iov, size_t iovlen,
                                  ssize_t sent) {
  if (sent < 0)
    return false;

  size_t remaining = (size_t)sent;
  for (size_t i = 0; i < iovlen; i++) {
    if (iov[i].iov_len > remaining)
      return true;
    remaining -= iov[i].iov_len;
  }
  return false;
}

uint64_t compat_socket_msg(int fd, uint64_t pointer, int flags,
                                  bool receive, bool *partial) {
  struct compat_msghdr narrow;
  if (copy_from_user(&narrow, (void *)pointer, sizeof(narrow))) return (uint64_t)-14;
  if (narrow.iovlen > 1024) return (uint64_t)-90;
  if (narrow.namelen > 4096) return (uint64_t)-22;
  if (narrow.controllen > 65536 && !receive) return (uint64_t)-90;
  socket_t *sock __attribute__((cleanup(socket_release_fd))) = socket_from_fd(fd);
  if (!sock) return socket_eno_notsock(fd);
  if (sock->closing) return (uint64_t)-9;
  if ((receive && (!sock->ops || !sock->ops->recvmsg)) ||
      (!receive && (!sock->ops || !sock->ops->sendmsg))) return (uint64_t)-95;

  /* Every buffer handed to sock->ops is a kernel bounce buffer: the family
   * implementations memcpy into msg_name/msg_control/iov directly. */
  struct iovec *uiov = NULL, *kiov = NULL;
  void *kname = NULL, *kcontrol = NULL, *ucontrol32 = NULL;
  /* AF_UNIX already reads and writes ancillary data in the caller's layout.
   * Keep that layout in its bounce buffer so SCM_RIGHTS is translated once
   * and the receiver's control capacity limits descriptor installation. */
  bool native_control = sock->domain != AF_UNIX;
  size_t control_len = narrow.controllen > 65536 ? 65536 : narrow.controllen;
  size_t kcontrol_cap = 0;
  int error = 0;
  ssize_t result = 0;

  if (narrow.iovlen) {
    uiov = kmalloc(narrow.iovlen * sizeof(*uiov));
    if (!uiov) { error = -12; goto out; }
    kiov = kmalloc(narrow.iovlen * sizeof(*kiov));
    if (!kiov) { error = -12; goto out; }
    memset(kiov, 0, narrow.iovlen * sizeof(*kiov));
  }
  for (size_t i = 0; i < narrow.iovlen; i++) {
    struct { uint32_t base, size; } v;
    uint64_t address = (uint64_t)narrow.iov + i * sizeof(v);
    if (address + sizeof(v) > 0x100000000ULL ||
        copy_from_user(&v, (void *)address, sizeof(v))) { error = -14; goto out; }
    uiov[i] = (struct iovec){ .iov_base=(void *)(uintptr_t)v.base, .iov_len=v.size };
    kiov[i].iov_len = v.size;
    if (!v.size) continue;
    if (v.size > 16u * 1024 * 1024) { error = -12; goto out; }
    if (!vmm_is_user_addr_range_valid(v.base, v.size)) { error = -14; goto out; }
    kiov[i].iov_base = kmalloc_fallback(v.size);
    if (!kiov[i].iov_base) { error = -12; goto out; }
    if (receive) memset(kiov[i].iov_base, 0, v.size);
    else if (copy_from_user(kiov[i].iov_base, uiov[i].iov_base, v.size)) { error = -14; goto out; }
  }

  if (narrow.name && narrow.namelen) {
    if (!vmm_is_user_addr_range_valid(narrow.name, narrow.namelen)) { error = -14; goto out; }
    kname = kmalloc(narrow.namelen);
    if (!kname) { error = -12; goto out; }
    if (receive) memset(kname, 0, narrow.namelen);
    else if (copy_from_user(kname, (void *)(uintptr_t)narrow.name, narrow.namelen)) { error = -14; goto out; }
  }

  if (control_len) {
    if (!narrow.control || !vmm_is_user_addr_range_valid(narrow.control, control_len)) { error = -14; goto out; }
    /* Native headers are 4 bytes larger and 8-aligned: double plus slack. */
    kcontrol_cap = native_control ? control_len * 2 + 64 : control_len;
    kcontrol = kmalloc_fallback(kcontrol_cap);
    if (!kcontrol) { error = -12; goto out; }
    memset(kcontrol, 0, kcontrol_cap);
    if (!receive && native_control) {
      ucontrol32 = kmalloc(control_len);
      if (!ucontrol32) { error = -12; goto out; }
    }
    if (!receive && copy_from_user(native_control ? ucontrol32 : kcontrol,
                                   (void *)(uintptr_t)narrow.control, control_len)) {
      error = -14;
      goto out;
    }
    if (ucontrol32) {
      error = compat_cmsg_to_native(ucontrol32, control_len, kcontrol,
                                    kcontrol_cap, &kcontrol_cap);
      if (error) goto out;
    }
  }

  struct msghdr msg = {
    .msg_name=kname, .msg_namelen=kname ? narrow.namelen : 0,
    .msg_iov=kiov, .msg_iovlen=narrow.iovlen,
    .msg_control=kcontrol_cap ? kcontrol : NULL, .msg_controllen=kcontrol_cap
  };
  result = receive ? sock->ops->recvmsg(sock, &msg, flags)
                   : sock->ops->sendmsg(sock, &msg, flags);
  if (partial)
    *partial = socket_msg_is_partial(uiov, narrow.iovlen, result);

  if (receive && result >= 0) {
    size_t remaining = (size_t)result;
    for (size_t i = 0; i < narrow.iovlen && remaining > 0; i++) {
      size_t chunk = kiov[i].iov_len < remaining ? kiov[i].iov_len : remaining;
      if (chunk && copy_to_user(uiov[i].iov_base, kiov[i].iov_base, chunk)) { error = -14; goto out; }
      remaining -= chunk;
    }
    uint32_t length = msg.msg_namelen;
    if (kname && length) {
      uint32_t c = length < narrow.namelen ? length : narrow.namelen;
      if (copy_to_user((void *)(uintptr_t)narrow.name, kname, c)) { error = -14; goto out; }
    }
    uint32_t control = 0, output_flags = (uint32_t)msg.msg_flags;
    if (kcontrol && msg.msg_controllen > 0) {
      const void *received_control = kcontrol;
      control = (uint32_t)msg.msg_controllen;
      if (native_control) {
        ucontrol32 = kmalloc(control_len);
        if (!ucontrol32) { error = -12; goto out; }
        bool trunc = false;
        control = (uint32_t)compat_cmsg_from_native(kcontrol, msg.msg_controllen,
                                                   ucontrol32, control_len, &trunc);
        if (trunc) output_flags |= 0x8; /* MSG_CTRUNC */
        received_control = ucontrol32;
      }
      if (control && copy_to_user((void *)(uintptr_t)narrow.control,
                                  received_control, control)) {
        error = -14;
        goto out;
      }
    }
    if (copy_to_user((void *)(pointer + 4), &length, 4) ||
        copy_to_user((void *)(pointer + 20), &control, 4) ||
        copy_to_user((void *)(pointer + 24), &output_flags, 4)) { error = -14; goto out; }
  }

out:
  if (kiov) {
    for (size_t i = 0; i < narrow.iovlen; i++)
      if (kiov[i].iov_base) kfree(kiov[i].iov_base);
    kfree(kiov);
  }
  if (uiov) kfree(uiov);
  if (kname) kfree(kname);
  if (kcontrol) kfree(kcontrol);
  if (ucontrol32) kfree(ucontrol32);
  if (error) return (uint64_t)(int64_t)error;
  return (uint64_t)result;
}

static inline bool socket_msg_is_inline_data(const struct socket_msg_bounce *b,
                                             const void *ptr) {
  const uint8_t *p = (const uint8_t *)ptr;
  return p >= b->inline_data && p < b->inline_data + sizeof(b->inline_data);
}

void socket_msg_bounce_free(struct socket_msg_bounce *b) {
  if (b->kiov) {
    for (size_t i = 0; i < b->iovlen; i++) {
      if (b->kiov[i].iov_base && !socket_msg_is_inline_data(b, b->kiov[i].iov_base))
        kfree(b->kiov[i].iov_base);
    }
    if (b->kiov != b->inline_kiov)
      kfree(b->kiov);
  }
  if (b->uiov && b->uiov != b->inline_uiov)
    kfree(b->uiov);
  if (b->kname && b->kname != b->inline_name)
    kfree(b->kname);
  if (b->kcontrol && b->kcontrol != b->inline_control)
    kfree(b->kcontrol);
}

int socket_msg_bounce_init(socket_t *sock, struct socket_msg_bounce *b,
                                  uint64_t msg_ptr, bool is_send) {
  memset(b, 0, __builtin_offsetof(struct socket_msg_bounce, inline_kiov));
  if (!is_user_range((const void *)msg_ptr, sizeof(struct msghdr)) ||
      copy_from_user(&b->kmsg, (const void *)msg_ptr, sizeof(struct msghdr)) != 0)
    return -14;

  if (b->kmsg.msg_iovlen > 1024)
    return -90; // EMSGSIZE

  b->iovlen = b->kmsg.msg_iovlen;
  b->user_name = b->kmsg.msg_name;
  b->orig_namelen = b->kmsg.msg_namelen;
  b->user_control = b->kmsg.msg_control;
  b->orig_controllen = b->kmsg.msg_controllen;

  if (b->user_name && b->orig_namelen > 0) {
    if (b->orig_namelen > 4096)
      return -22;
    if (!is_user_range(b->user_name, b->orig_namelen))
      return -14;
    b->kname = b->orig_namelen <= sizeof(b->inline_name)
                   ? (void *)b->inline_name
                   : kmalloc(b->orig_namelen);
    if (!b->kname)
      return -12;
    if (is_send) {
      if (copy_from_user(b->kname, b->user_name, b->orig_namelen) != 0) {
        socket_msg_bounce_free(b);
        return -14;
      }
    } else {
      memset(b->kname, 0, b->orig_namelen);
    }
    b->kmsg.msg_name = b->kname;
  } else {
    b->kmsg.msg_name = NULL;
  }

  if (b->user_control && b->orig_controllen > 0) {
    size_t control_capacity = b->orig_controllen;
    if (control_capacity > 65536) {
      if (is_send) {
        socket_msg_bounce_free(b);
        return -90; // EMSGSIZE
      }
      /* Receiving needs space only for the control messages we can emit.
       * Varlink supplies 64 KiB for descriptors plus the cmsghdr. */
      control_capacity = 65536;
    }
    if (!is_user_range(b->user_control, control_capacity)) {
      socket_msg_bounce_free(b);
      return -14;
    }
    b->kcontrol = control_capacity <= sizeof(b->inline_control)
                      ? (void *)b->inline_control
                      : kmalloc_fallback(control_capacity);
    if (!b->kcontrol && !is_send) {
      while (!b->kcontrol && control_capacity > 1024) {
        control_capacity >>= 1;
        b->kcontrol = control_capacity <= sizeof(b->inline_control)
                      ? (void *)b->inline_control
                      : kmalloc_fallback(control_capacity);
      }
    }
    if (!b->kcontrol) {
      socket_msg_bounce_free(b);
      return -12;
    }
    if (is_send) {
      if (copy_from_user(b->kcontrol, b->user_control, b->orig_controllen) != 0) {
        socket_msg_bounce_free(b);
        return -14;
      }
    } else {
      memset(b->kcontrol, 0, control_capacity);
    }
    b->kmsg.msg_control = b->kcontrol;
    b->kmsg.msg_controllen = control_capacity;
  } else {
    b->kmsg.msg_control = NULL;
    b->kmsg.msg_controllen = 0;
  }

  if (b->iovlen > 0) {
    size_t iov_bytes = b->iovlen * sizeof(struct iovec);
    if (!is_user_range(b->kmsg.msg_iov, iov_bytes)) {
      socket_msg_bounce_free(b);
      return -14;
    }
    b->uiov = b->iovlen <= 4 ? b->inline_uiov : kmalloc_fallback(iov_bytes);
    if (!b->uiov) {
      socket_msg_bounce_free(b);
      return -12;
    }
    b->kiov = b->iovlen <= 4 ? b->inline_kiov : kmalloc_fallback(iov_bytes);
    if (!b->kiov) {
      socket_msg_bounce_free(b);
      return -12;
    }
    memset(b->kiov, 0, iov_bytes);
    if (copy_from_user(b->uiov, b->kmsg.msg_iov, iov_bytes) != 0) {
      socket_msg_bounce_free(b);
      return -14;
    }
    bool stream_stepdown =
        sock && sock->type == SOCK_STREAM &&
        (!is_send || b->kmsg.msg_controllen == 0);
    for (size_t i = 0; i < b->iovlen; i++) {
      size_t orig_len = b->uiov[i].iov_len;
      size_t len = orig_len;
      if (len > 0) {
        if (len > (16ULL * 1024 * 1024)) {
          socket_msg_bounce_free(b);
          return -12;
        }
        if (!is_user_range(b->uiov[i].iov_base, len)) {
          socket_msg_bounce_free(b);
          return -14;
        }
        if (stream_stepdown && len > 16384)
          len = 16384;
        void *kbuf = NULL;
        size_t inline_left = sizeof(b->inline_data) - b->inline_data_used;
        if (len <= inline_left) {
          kbuf = b->inline_data + b->inline_data_used;
          b->inline_data_used += len;
        } else {
          /* A stream can go out in smaller parts, so do not push out caches
           * looking for adjacent pages. */
          kbuf = stream_stepdown ? kmalloc_try(len) : kmalloc_fallback(len);
        }
        if (!kbuf && stream_stepdown) {
          /* A 4 KiB payload plus the heap header still needs two adjacent
           * frames. Allow single-frame and slab-sized buffers under pressure. */
          for (size_t try_len = len >> 1; try_len >= 1024; try_len >>= 1) {
            kbuf = try_len > 2048 ? kmalloc_try(try_len) : kmalloc(try_len);
            if (kbuf) {
              len = try_len;
              break;
            }
          }
          if (!kbuf && inline_left > 0) {
            len = inline_left;
            kbuf = b->inline_data + b->inline_data_used;
            b->inline_data_used += len;
          }
          if (!kbuf && i > 0) {
            b->kmsg.msg_iovlen = i;
            break;
          }
        }
        if (!kbuf) {
          socket_msg_bounce_free(b);
          return -12;
        }
        if (is_send) {
          if (copy_from_user(kbuf, b->uiov[i].iov_base, len) != 0) {
            if (!socket_msg_is_inline_data(b, kbuf))
              kfree(kbuf);
            socket_msg_bounce_free(b);
            return -14;
          }
        } else {
          memset(kbuf, 0, len);
        }
        b->kiov[i].iov_len = len;
        b->kiov[i].iov_base = kbuf;
        if (len < orig_len) {
          b->kmsg.msg_iovlen = i + 1;
          break;
        }
      }
    }
    b->kmsg.msg_iov = b->kiov;
  } else {
    b->kmsg.msg_iov = NULL;
  }

  return 0;
}

uint64_t socket_send_user_msg(uint64_t sockfd, uint64_t msg_ptr,
                                     uint64_t flags, bool *partial) {
  struct thread *caller = sched_get_current();
  if (caller && caller->seccomp_compat_dispatch)
    return compat_socket_msg((int)sockfd, msg_ptr, (int)flags, false, partial);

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
  int berr = socket_msg_bounce_init(sock, &b, msg_ptr, true);
  if (berr < 0)
    return (uint64_t)(int64_t)berr;

  // Use family-specific sendmsg if available
  if (sock->ops && sock->ops->sendmsg) {
    size_t first = 0;
    for (size_t i = 0; i < b.kmsg.msg_iovlen; i++)
      first += b.kmsg.msg_iov[i].iov_len;
    ssize_t r = sock->ops->sendmsg(sock, &b.kmsg, (int)flags);
    if (r > 0 && r == (ssize_t)first && socket_is_byte_stream(sock) &&
        socket_msg_is_partial(b.uiov, b.iovlen, r))
      r = socket_send_rest(sock, b.uiov, b.iovlen, first, (int)flags);
    if (partial)
      *partial = socket_msg_is_partial(b.uiov, b.iovlen, r);
    socket_msg_bounce_free(&b);
    return (uint64_t)r;
  }

  // Fallback to simple send from iovec array
  ssize_t total_sent = 0;
  for (size_t i = 0; i < b.iovlen; i++) {
    if (b.kiov[i].iov_len == 0) {
      continue;
    }

    ssize_t ret = socket_send(sock, b.kiov[i].iov_base, b.kiov[i].iov_len, (int)flags);
    if (ret < 0) {
      if (total_sent == 0)
        total_sent = ret;
      break;
    }

    total_sent += ret;

    // If we sent less than requested, we're done (buffer full)
    if ((size_t)ret < b.kiov[i].iov_len) {
      break;
    }
  }

  if (partial)
    *partial = socket_msg_is_partial(b.uiov, b.iovlen, total_sent);
  socket_msg_bounce_free(&b);
  return (uint64_t)total_sent;
}
