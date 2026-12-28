#include "socket_internal.h"

// Socket Family Registry
static net_family_t *family_registry = NULL;

/* MSG_PEEK|MSG_TRUNC with a zero-byte buffer asks for the packet size. Let the
 * family report the queued length without consuming it. */
static bool socket_size_query(const socket_t *sock, int flags) {
  return sock && (sock->domain == AF_NETLINK ||
                  ((sock->domain == AF_INET || sock->domain == AF_INET6) &&
                   sock->type == SOCK_DGRAM &&
                   (flags & MSG_PEEK)));
}

ssize_t socket_recv(socket_t *sock, void *buf, size_t len, int flags) {
  if (len == 0 && !socket_size_query(sock, flags))
    return 0;

  if (!sock || (!buf && len))
    return -22; // EINVAL

  if (sock->net_ns && (sock->domain == AF_INET || sock->domain == AF_INET6)) return -101;

  if (!sock->ops || !sock->ops->recv)
    return -95; // EOPNOTSUPP

  return sock->ops->recv(sock, buf, len, flags);
}

ssize_t socket_sendto(socket_t *sock, const void *buf, size_t len, int flags,
                      struct sockaddr *dest_addr, int addrlen) {
  if (len == 0)
    return 0;

  if (!sock || !buf)
    return -22;

  if (sock->net_ns && (sock->domain == AF_INET || sock->domain == AF_INET6)) return -101;

  if (!sock->ops || !sock->ops->sendto)
    return -95;

  return sock->ops->sendto(sock, buf, len, flags, dest_addr, addrlen);
}

ssize_t socket_recvfrom(socket_t *sock, void *buf, size_t len, int flags,
                        struct sockaddr *src_addr, int *addrlen) {
  if (len == 0 && !socket_size_query(sock, flags))
    return 0;

  if (!sock || (!buf && len))
    return -22;

  if (sock->net_ns && (sock->domain == AF_INET || sock->domain == AF_INET6)) return -101;

  if (!sock->ops || !sock->ops->recvfrom)
    return -95;

  return sock->ops->recvfrom(sock, buf, len, flags, src_addr, addrlen);
}

int socket_getsockname(socket_t *sock, struct sockaddr *addr, int *addrlen) {
  if (!sock) return -9; // EBADF
  if (!sock->ops || !sock->ops->getsockname) return -95; // EOPNOTSUPP
  return sock->ops->getsockname(sock, addr, addrlen);
}

int socket_getpeername(socket_t *sock, struct sockaddr *addr, int *addrlen) {
  if (!sock) return -9; // EBADF
  if (!sock->ops || !sock->ops->getpeername) return -95; // EOPNOTSUPP
  return sock->ops->getpeername(sock, addr, addrlen);
}

// Socketpair Creation

int socket_create_pair(int domain, int type, int protocol, socket_t *sv[2]) {
  // Validate domain
  if (domain != AF_UNIX) {
    return -EAFNOSUPPORT;
  }

  // Extract base type
  int base_type = type & ~SOCK_NONBLOCK & ~SOCK_CLOEXEC;

  // Validate type
  if (base_type != SOCK_STREAM && base_type != SOCK_DGRAM &&
      base_type != SOCK_SEQPACKET) {
    return -EPROTONOSUPPORT;
  }

  // Create two sockets
  socket_t *sock0 = socket_create(domain, type, protocol);
  if (!sock0)
    return -12; // ENOMEM

  socket_t *sock1 = socket_create(domain, type, protocol);
  if (!sock1) {
    socket_put(sock0);
    return -12; // ENOMEM
  }

  // Connect them to each other
  sock0->peer = sock1;
  sock1->peer = sock0;
  sock0->state = SS_CONNECTED;
  sock1->state = SS_CONNECTED;

  // Also connect the AF_UNIX internal peers
  unix_sock_t *usk0 = (unix_sock_t *)sock0->sk;
  unix_sock_t *usk1 = (unix_sock_t *)sock1->sk;
  if (usk0 && usk1) {
    usk0->peer = usk1;
    usk1->peer = usk0;
    usk0->was_connected = true;
    usk1->was_connected = true;
    usk0->peer_cred_pid = usk1->owner_pid;
    usk0->peer_cred_uid = usk1->owner_uid;
    usk0->peer_cred_gid = usk1->owner_gid;
    usk0->peer_cred_valid = true;
    unix_cache_peer_groups(usk0, usk1);
    usk1->peer_cred_pid = usk0->owner_pid;
    usk1->peer_cred_uid = usk0->owner_uid;
    usk1->peer_cred_gid = usk0->owner_gid;
    usk1->peer_cred_valid = true;
    unix_cache_peer_groups(usk1, usk0);
  }

  sv[0] = sock0;
  sv[1] = sock1;

  return 0;
}

// Socket FD Management

int socket_alloc_fd(socket_t *sock) {
  struct thread *t = sched_get_current();
  if (!t)
    return -1;

  int fd = alloc_fd(t);
  if (fd < 0)
    return -24; // EMFILE

  // Create VFS node for socket
  vfs_node_t *node = kmalloc(sizeof(vfs_node_t));
  if (!node) {
    fd_release_reserved(t, fd);
    return -12; // ENOMEM
  }

  vfs_node_init(node);
  node->flags = FS_SOCKET;
  /* AF_PACKET becomes writable when a network card appears and AF_QIPCRTR
   * never notifies, so those stay on epoll's short recheck gap. */
  if (sock->domain == AF_UNIX || sock->domain == AF_INET ||
      sock->domain == AF_INET6 || sock->domain == AF_NETLINK)
    node->flags |= FS_POLL_NOTIFIES;
  static uint32_t next_socket_inode = 0x40000000;
  node->inode = __atomic_fetch_add(&next_socket_inode, 1, __ATOMIC_RELAXED);
  node->uid = t->fsuid;
  node->gid = t->fsgid;
  node->mask = 0777;
  snprintf(node->name, sizeof(node->name), "socket:[%u]", node->inode);
  node->device = sock;
  node->wait_queue = sock->wait_queue;

  // Set socket VFS operations.
  // NOTE: node->open is intentionally left NULL.  socket_vfs_open calls
  // socket_get, but vfs_close only fires the close handler once (when
  // node->refcount reaches 0).  If node->open were set, fork would call
  // socket_get for every inherited fd, but socket_vfs_close would only run
  // once, leaving sock->refcount permanently elevated after the child exits.
  // Leaving node->open = NULL means sock->refcount stays at 1 (owned by the
  // VFS node) and socket_vfs_close drops it to 0 exactly once — when the
  // last file-table reference (parent or child) is closed.
  node->read = socket_vfs_read;
  node->write = socket_vfs_write;
  node->open = NULL;
  node->close = socket_vfs_close;
  node->poll = socket_vfs_poll;
  node->ioctl = socket_vfs_ioctl;

  sock->fd = fd;
  sock->node = node;
  t->files->fds[fd] = node;
  t->files->fd_offsets[fd] = 0;
  t->files->fd_flags[fd] = O_RDWR | ((sock->flags & SOCK_CLOEXEC) ? FD_FLAGS_CLOEXEC_BIT : 0);

  // node->refcount = 1 (from vfs_node_init) — the fd-table's reference.
  // sock->refcount = 1 (from socket_create) — the VFS node's reference.
  // These are balanced: the last vfs_close fires socket_vfs_close once.

  return fd;
}

/* Return an owned socket reference. Descriptor reservation is not a file,
 * and closing/replacing a descriptor must not free a socket during lookup. */
socket_t *socket_from_fd(int fd) {
  struct thread *t = sched_get_current();
  if (!t || !t->files || fd < 0 || !FD_IN_RANGE(t, (uint32_t)fd))
    return NULL;

  spinlock_acquire(&t->files->lock);
  vfs_node_t *node = t->files->fds[fd];
  socket_t *sock = NULL;
  if (fd_is_valid_node(node) &&
      (node->flags & FS_TYPE_MASK) == FS_SOCKET) {
    socket_t *candidate = (socket_t *)node->device;
    if (socket_try_get(candidate)) {
      vfs_node_ref(node);
      sock = candidate;
    }
  }
  spinlock_release(&t->files->lock);
  return sock;
}

void socket_fd_put(socket_t *sock) {
  if (!sock)
    return;
  /* The node protects poll/notification hooks until this syscall finishes;
   * the socket reference keeps sock alive while the final node close runs. */
  vfs_close(sock->node);
  socket_put(sock);
}

int socket_close_fd(int fd) {
  struct thread *t = sched_get_current();
  if (!t || !t->files || fd < 0 || !FD_IN_RANGE(t, (uint32_t)fd))
    return -9;
  spinlock_acquire(&t->files->lock);
  vfs_node_t *node = t->files->fds[fd];
  if (!fd_is_valid_node(node)) {
    spinlock_release(&t->files->lock);
    return -9;
  }
  if ((node->flags & FS_TYPE_MASK) != FS_SOCKET) {
    spinlock_release(&t->files->lock);
    return -22;
  }
  t->files->fds[fd] = NULL;
  t->files->fd_offsets[fd] = 0;
  t->files->fd_flags[fd] = 0;
  fd_path_clear(t, fd);
  if ((uint32_t)fd < t->files->next_fd)
    t->files->next_fd = (uint32_t)fd;
  spinlock_release(&t->files->lock);
  vfs_close(node);
  return 0;
}

// Socket VFS Operations

uint32_t socket_vfs_read(struct vfs_node *node, uint32_t offset, uint32_t size,
                         uint8_t *buffer) {
  (void)offset; // Sockets don't use offset

  if (size == 0)
    return 0;

  if (!node || !buffer)
    return (uint32_t)(int32_t)-14;

  socket_t *sock = (socket_t *)node->device;
  if (!sock)
    return (uint32_t)(int32_t)-9;

  if (!socket_try_get(sock))
    return (uint32_t)(int32_t)-9;
  if (sock->closing) {
    socket_put(sock);
    return 0; // EOF on closed socket
  }

  ssize_t ret = socket_recv(sock, buffer, size, 0);
  socket_put(sock);
  return (uint32_t)ret;
}

uint32_t socket_vfs_write(struct vfs_node *node, uint32_t offset, uint32_t size,
                          uint8_t *buffer) {
  (void)offset; // Sockets don't use offset

  if (!node || (size > 0 && !buffer))
    return (uint32_t)(int32_t)-14;

  socket_t *sock = (socket_t *)node->device;
  if (!sock)
    return (uint32_t)(int32_t)-9;

  if (size == 0 &&
      !(sock->domain == AF_UNIX &&
        (sock->type == SOCK_DGRAM || sock->type == SOCK_SEQPACKET)))
    return 0;

  if (!socket_try_get(sock))
    return (uint32_t)(int32_t)-9;
  if (sock->closing) {
    socket_put(sock);
    return (uint32_t)(int32_t)-32;
  }

  ssize_t ret = socket_send(sock, buffer, size, 0);
  socket_put(sock);
  if (ret == 0 && size > 0)
    return (uint32_t)(int32_t)-11; // EAGAIN
  return (uint32_t)ret;
}

void socket_vfs_open(struct vfs_node *node) {
  if (!node)
    return;
  socket_t *sock = (socket_t *)node->device;
  if (sock)
    socket_get(sock);
}

void socket_vfs_close(struct vfs_node *node) {
  if (!node)
    return;

  socket_t *sock = (socket_t *)node->device;
  if (!sock)
    return;

  socket_t *peer_sock = NULL;

  spinlock_acquire(&sock->lock);
  sock->closing = true;
  sock->node = NULL;
  if (sock->domain == AF_UNIX && sock->sk) {
    unix_sock_t *usk = (unix_sock_t *)sock->sk;
    if (usk->peer && usk->peer->parent && socket_try_get(usk->peer->parent))
      peer_sock = usk->peer->parent;
  }
  spinlock_release(&sock->lock);

  if (sock->wait_queue)
    wait_queue_wake_all((wait_queue_t *)sock->wait_queue);

  if (sock->domain == AF_UNIX && sock->sk) {
    unix_sock_t *usk = (unix_sock_t *)sock->sk;
    if (usk->wait)
      wait_queue_wake_all(usk->wait);
  }

  if (peer_sock) {
    unix_sock_t *peer = (unix_sock_t *)peer_sock->sk;
    if (peer && peer->wait)
      wait_queue_wake_all(peer->wait);
    socket_put(peer_sock);
  }

  socket_put(sock);
}

/* Diagnostic-only snapshot used by sysdiag when a nonblocking receive keeps
 * returning EAGAIN.  The generic socket fields answer "which family/state",
 * and each family appends its queue/peer state.  Never called on a data
 * path; readers only need this while investigating a poll/read mismatch. */
void socket_diag_describe(socket_t *sock, char *out, size_t outsz) {
  if (!out || outsz < 2)
    return;
  out[0] = '\0';
  if (!sock)
    return;

  int n = snprintf(out, outsz, "dom=%d typ=%d st=%d err=%d fl=0x%x",
                   sock->domain, sock->type, sock->state, sock->error,
                   (unsigned)sock->flags);
  if (n < 0) {
    out[0] = '\0';
    return;
  }
  size_t used = (size_t)n < outsz ? (size_t)n : outsz - 1;
  char *tail = out + used;
  size_t tail_size = outsz - used;
  if (tail_size < 2)
    return;

  switch (sock->domain) {
  case AF_UNIX:
    unix_diag_describe(sock, tail, tail_size);
    break;
  case AF_INET:
    inet_diag_describe(sock, tail, tail_size);
    break;
  case AF_INET6:
    inet6_diag_describe(sock, tail, tail_size);
    break;
  default:
    break;
  }
}

int socket_vfs_poll(struct vfs_node *node, int events) {
  if (!node)
    return POLLNVAL;

  socket_t *sock = (socket_t *)node->device;
  if (!sock)
    return POLLNVAL;

  if (!socket_try_get(sock))
    return POLLNVAL;
  if (sock->closing) {
    socket_put(sock);
    return POLLHUP;
  }

  if (sock->ops && sock->ops->poll) {
    int ret = sock->ops->poll(sock, events);
    socket_put(sock);
    return ret;
  }

  // Default: socket is always writable if connected
  int revents = 0;
  if (socket_is_connected(sock)) {
    if (events & POLLOUT)
      revents |= POLLOUT;
  }
  socket_put(sock);
  return revents;
}

int socket_vfs_ioctl(struct vfs_node *node, uint32_t request, uint64_t arg) {
  if (!node)
    return -25; // ENOTTY

  socket_t *sock = (socket_t *)node->device;
  if (!sock)
    return -25; // ENOTTY

  if (!socket_try_get(sock))
    return -9;
  if (sock->closing) {
    socket_put(sock);
    return -9;
  }

  if (sock->net_ns && (request >= 0x8910 && request <= 0x89ff)) {
    int ret = -19;
    if (request == 0x8912) {
      struct avory_ifconf64 conf;
      if (socket_ifconf_read(&conf, arg)) ret = -14;
      else {
        if (conf.length < 0) ret = -22;
        else {
          bool configured = sock->net_ns->loopback_address != 0;
          struct avory_ifreq64 loop = {0}; memcpy(loop.name, "lo", 3);
          loop.family = 2; loop.address_data[2] = 127; loop.address_data[5] = 1;
          if (!conf.buffer) conf.length = configured ? socket_ifreq_size() : 0;
          else if (configured && conf.length >= (int)socket_ifreq_size()) {
            ret = copy_to_user((void *)conf.buffer, &loop, socket_ifreq_size()) ? -14 : 0;
            conf.length = ret ? 0 : socket_ifreq_size();
          } else conf.length = 0;
          if (ret != -14) ret = socket_ifconf_write(arg, &conf) ? -14 : 0;
        }
      }
    } else {
      struct avory_ifreq64 req = {0};
      if (copy_from_user(&req, (void *)arg, socket_ifreq_size())) ret = -14;
      else if ((request == 0x8910 && req.family == 1 && req.address_data[0] == 0 && req.address_data[1] == 0) ||
               socket_ifreq_name_is(req.name, "lo")) {
        ret = 0;
        if (request == 0x8910) { memset(req.name, 0, 16); memcpy(req.name, "lo", 3); }
        else if (request == 0x8933) { uint32_t index = 1; memcpy(&req.family, &index, 4); }
        else if (request == 0x8913) req.family = sock->net_ns->loopback_flags;
        else if (request == 0x8914) {
          struct thread *cur = sched_get_current();
          bool allowed = capability_has_init_ns(cur, CAP_NET_ADMIN) ||
                         (cur && cur->net_ns == sock->net_ns &&
                          capability_has(cur, CAP_NET_ADMIN));
          if (!allowed) ret = -1;
          else __atomic_store_n(&sock->net_ns->loopback_flags, (uint32_t)(req.family & 1) | 8, __ATOMIC_RELEASE);
        } else if (request == 0x8915 && sock->net_ns->loopback_address) {
          memset(&req.family, 0, sizeof(req) - 16); req.family = 2;
          req.address_data[2] = 127; req.address_data[5] = 1;
        } else ret = request == 0x8915 ? -99 : -25;
        if (!ret && copy_to_user((void *)arg, &req, socket_ifreq_size())) ret = -14;
      }
    }
    socket_put(sock); return ret;
  }

  /* SIOCGIFCONF is a socket ioctl used by libc and clients to enumerate
   * configured IPv4 interfaces. The network stack has one IPv4 config tied
   * to its default device, which is the complete set currently available. */
  if (request == 0x8912) {
    int ret = socket_ioctl_ifconf(arg);
    socket_put(sock);
    return ret;
  }
  if (request == 0x890b || request == 0x890c) { /* SIOCADDRT / SIOCDELRT */
    if (sock->net_ns || !capability_has_init_ns(sched_get_current(), CAP_NET_ADMIN)) {
      socket_put(sock);
      return -1; /* EPERM */
    }
    /* Linux x86_64 struct rtentry: rt_pad1(8), rt_dst(16), rt_gateway(16), rt_genmask(16) */
    uint8_t rtbuf[56];
    if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(rtbuf)) ||
        copy_from_user(rtbuf, (const void *)arg, sizeof(rtbuf)) != 0) {
      socket_put(sock);
      return -14;
    }
    uint16_t dst_fam = 0, gw_fam = 0;
    memcpy(&dst_fam, rtbuf + 8, sizeof(dst_fam));
    memcpy(&gw_fam, rtbuf + 24, sizeof(gw_fam));
    uint32_t dst_ip = ((uint32_t)rtbuf[12] << 24) | ((uint32_t)rtbuf[13] << 16) |
                      ((uint32_t)rtbuf[14] << 8) | (uint32_t)rtbuf[15];
    uint32_t gw_ip = ((uint32_t)rtbuf[28] << 24) | ((uint32_t)rtbuf[29] << 16) |
                     ((uint32_t)rtbuf[30] << 8) | (uint32_t)rtbuf[31];
    if (dst_fam == 2 && dst_ip == 0) {
      const struct ipv4_config *cur = ipv4_get_config();
      struct ipv4_config next = cur ? *cur : (struct ipv4_config){0};
      next.gateway = (request == 0x890b && gw_fam == 2) ? gw_ip : 0;
      ipv4_apply_config(&next);
    }
    socket_put(sock);
    return 0;
  }
  if (request == 0x8946 || request == 0x8947) { /* SIOCETHTOOL / SIOCGMIIPHY */
    socket_put(sock);
    return -95; /* EOPNOTSUPP */
  }
  if (request == 0x8910 || request == 0x8913 || request == 0x8914 ||
      request == 0x8915 || request == 0x8916 || request == 0x8919 ||
      request == 0x891a || request == 0x891b || request == 0x891c ||
      request == 0x8921 || request == 0x8927 || request == 0x8933) {
    int ret = socket_ioctl_ifreq(request, arg);
    socket_put(sock);
    return ret;
  }

  /* FIONBIO is a generic socket ioctl. Rust std/rustix uses it to put TCP
   * sockets into nonblocking mode before connect(2), so handling it only in
   * AF_UNIX makes AF_INET and AF_INET6 fail with ENOTTY. */
  if (request == 0x5421) { /* FIONBIO */
    if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(int))) {
      socket_put(sock);
      return -14; /* EFAULT */
    }

    int nonblocking;
    memcpy(&nonblocking, (const void *)arg, sizeof(nonblocking));
    spinlock_acquire(&sock->lock);
    if (nonblocking)
      sock->flags |= SOCK_NONBLOCK;
    else
      sock->flags &= ~SOCK_NONBLOCK;
    spinlock_release(&sock->lock);

    socket_put(sock);
    return 0;
  }

  if (sock->ops && sock->ops->ioctl) {
    int ret = sock->ops->ioctl(sock, request, arg);
    if (ret != -25 || request != 0x541B) {
      socket_put(sock);
      return ret;
    }
  }

  if (request == 0x541B) { /* FIONREAD / TIOCINQ fallback */
    if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(int))) {
      socket_put(sock);
      return -14;
    }
    int unread = 0;
    if (copy_to_user((void *)arg, &unread, sizeof(int)) != 0) {
      socket_put(sock);
      return -14;
    }
    socket_put(sock);
    return 0;
  }

  socket_put(sock);
  return -25; // ENOTTY
}

// Family Registration

void sock_register_family(net_family_t *family) {
  if (!family)
    return;

  family->next = family_registry;
  family_registry = family;
}

net_family_t *sock_lookup_family(int family) {
  net_family_t *f = family_registry;
  while (f) {
    if (f->family == family)
      return f;
    f = f->next;
  }
  return NULL;
}

// Socket Subsystem Initialization

void socket_init(void) {
  // Initialize socket table
  memset(socket_table, 0, sizeof(socket_table));
  socket_count = 0;
  spinlock_init(&socket_table_lock);

  // Register socket families
  af_unix_init();
  af_netlink_init();
  af_inet_init();
  af_packet_init();
  af_inet6_init();
  af_qrtr_init();

  kprintf("%s", ("[OK] Socket subsystem initialized (max sockets: "));
  kprintf("%llu", (unsigned long long)(SOCKET_MAX_COUNT));
  kprintf("%s", (")\n"));
}

int socket_timeval_get(const void *optval, int optlen) {
  int64_t tv[2];
  int32_t tv32[2];
  bool wide = optlen >= (int)sizeof(tv);
  size_t size = wide ? sizeof(tv) : sizeof(tv32);
  if (optlen < (int)sizeof(tv32))
    return -22;
  if (!is_user_range(optval, size) ||
      copy_from_user(wide ? (void *)tv : (void *)tv32, optval, size))
    return -14;
  if (!wide) {
    tv[0] = tv32[0];
    tv[1] = tv32[1];
  }
  if (tv[1] < 0 || tv[1] >= 1000000)
    return -33; /* EDOM */
  if (tv[0] < 0)
    return 1; /* Linux: do not wait */
  if (tv[0] >= 0x7fffffff / 1000)
    return 0x7fffffff;
  return (int)(tv[0] * 1000 + (tv[1] + 999) / 1000);
}

int socket_timeval_put(void *optval, int *optlen, int klen, int ms) {
  int64_t tv[2] = {ms / 1000, (ms % 1000) * 1000};
  int32_t tv32[2] = {(int32_t)tv[0], (int32_t)tv[1]};
  bool wide = klen >= (int)sizeof(tv);
  int size = wide ? (int)sizeof(tv) : (int)sizeof(tv32);
  if (klen < size)
    return -22;
  if (!is_user_range(optval, (size_t)size) ||
      copy_to_user(optval, wide ? (void *)tv : (void *)tv32, (size_t)size) ||
      copy_to_user(optlen, &size, sizeof(int)))
    return -14;
  return 0;
}

uint64_t socket_timeout_deadline(int ms) {
  /* One more: the current tick has already begun. */
  return ms > 0 ? lapic_timer_get_ticks() + (uint32_t)ms + 1 : 0;
}
