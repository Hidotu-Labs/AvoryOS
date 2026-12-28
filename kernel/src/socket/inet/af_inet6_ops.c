#include "af_inet6_internal.h"
#define UDP6_QUEUE_BYTES (256 * 1024)
#define IP_MTU_DISCOVER 10
#define IPV6_MTU_DISCOVER 23
#define IPV6_DONTFRAG 62
static void map_ip(uint8_t a[16], uint32_t ip) {
  memset(a, 0, 16); a[10] = a[11] = 0xff;
  a[12] = ip >> 24; a[13] = ip >> 16; a[14] = ip >> 8; a[15] = ip;
}

static void fill_addr(struct sockaddr_in6 *out, const uint8_t addr[16],
                      uint16_t port, uint32_t scope) {
  memset(out, 0, sizeof(*out));
  out->sin6_family = AF_INET6;
  out->sin6_port = (uint16_t)(port << 8 | port >> 8);
  memcpy(out->sin6_addr.s6_addr, addr, 16);
  out->sin6_scope_id = scope;
}

static ssize_t inet6_send(socket_t *s, const void *b, size_t n, int f) {
  return inet6_sendto(s, b, n, f, NULL, 0);
}

static ssize_t inet6_recvfrom(socket_t *sock, void *buf, size_t len, int flags,
                              struct sockaddr *src, int *addrlen) {
  struct inet6_sock *s = sock->sk;
  if (s->tcp)
    return tcp_recv(s->tcp, buf, len,
                    socket_is_nonblocking(sock) || (flags & MSG_DONTWAIT),
                    (flags & MSG_PEEK) != 0,
                    socket_timeout_deadline(s->rcvtimeo_ms));
  uint64_t deadline = socket_timeout_deadline(s->rcvtimeo_ms);
  for (;;) {
    spinlock_acquire(&udp6_lock);
    if (s->tail != s->head) {
      struct udp6_packet *p = s->queue[s->tail % UDP6_QUEUE];
      size_t length = p->length, copy = length < len ? length : len;
      memcpy(buf, p->data, copy);
      if (src && addrlen && *addrlen >= (int)sizeof(struct sockaddr_in6)) {
        fill_addr((struct sockaddr_in6 *)src, p->source, p->port, s->scope_id);
        *addrlen = sizeof(struct sockaddr_in6);
      }
      bool peek = (flags & MSG_PEEK) != 0;
      if (!peek) {
        s->tail++;
        s->queued_bytes -= length;
      }
      spinlock_release(&udp6_lock);
      if (!peek) kfree(p);
      return (flags & MSG_TRUNC) ? length : copy;
    }
    if (socket_is_nonblocking(sock) || (flags & MSG_DONTWAIT)) {
      spinlock_release(&udp6_lock);
      return -11;
    }
    struct thread *t = sched_get_current();
    if (deadline && lapic_timer_get_ticks() >= deadline) {
      spinlock_release(&udp6_lock);
      return -11;
    }
    wait_queue_entry_t e = {.thread = t, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
    wait_queue_t *wq = (wait_queue_t *)(sock->wait_queue ? sock->wait_queue : &s->wait);
    /* BLOCKED before add + recheck under udp6_lock. udp6_input() takes this
     * lock before queueing and waking, so a datagram cannot land between the
     * empty check and waiter registration and leave recvfrom asleep. */
    if (t) {
      t->wakeup_ticks = deadline;
      t->state = THREAD_BLOCKED;
    }
    wait_queue_add(wq, &e);
    /* Checked after BLOCKED: a signal that came earlier wakes nobody. */
    bool interrupted = t && thread_has_pending_signal(t);
    if (s->tail != s->head || interrupted) {
      if (t) {
        t->state = THREAD_RUNNING;
        t->wakeup_ticks = 0;
      }
      spinlock_release(&udp6_lock);
      wait_queue_remove(wq, &e);
      if (t && t->state == THREAD_BLOCKED)
        t->state = THREAD_RUNNING;
      if (interrupted) return -4;
      continue;
    }
    spinlock_release(&udp6_lock);
    sched_yield();
    if (t) {
      t->wakeup_ticks = 0;
      if (t->state == THREAD_BLOCKED) t->state = THREAD_RUNNING;
    }
    wait_queue_remove(wq, &e);
  }
}

static ssize_t inet6_recv(socket_t *s, void *b, size_t n, int f) {
  return inet6_recvfrom(s, b, n, f, NULL, NULL);
}

static int inet6_name(socket_t *sock, struct sockaddr *addr, int *len,
                      bool peer) {
  if (!addr || !len || *len < (int)sizeof(struct sockaddr_in6)) return -22;
  struct inet6_sock *s = sock->sk;
  if (s->tcp) {
    if (peer && (!tcp_has_connected_peer(s->tcp->state) || !s->tcp->remote_port))
      return -107; /* ENOTCONN */
    const uint8_t *a = peer ? s->tcp->remote_ip6 : s->tcp->local_ip6;
    uint8_t mapped[16];
    if (s->tcp->address_family == 4) {
      map_ip(mapped, peer ? s->tcp->remote_ip : s->tcp->local_ip);
      a = mapped;
    }
    fill_addr((struct sockaddr_in6 *)addr, a,
              peer ? s->tcp->remote_port : s->tcp->local_port, s->scope_id);
    *len = sizeof(struct sockaddr_in6); return 0;
  }
  if (peer && !s->connected) return -107;
  const uint8_t *a = peer ? s->remote : s->local;
  fill_addr((struct sockaddr_in6 *)addr, a,
            peer ? s->remote_port : s->local_port, s->scope_id);
  *len = sizeof(struct sockaddr_in6); return 0;
}
static int inet6_getsockname(socket_t *s, struct sockaddr *a, int *l) {
  return inet6_name(s, a, l, false);
}
static int inet6_getpeername(socket_t *s, struct sockaddr *a, int *l) {
  return inet6_name(s, a, l, true);
}
static int inet6_poll(socket_t *sock, int events) {
  struct inet6_sock *s = sock->sk; int r = 0;
  if (s->tcp) {
    if (s->tcp->vfs_node != sock->node)
      tcp_attach_socket(s->tcp, sock->wait_queue, sock->node);
    if (s->tcp->state == TCP_LISTEN) {
      if ((events & POLLIN) && tcp_accept_pending(s->tcp))
        r |= POLLIN;
      return r;
    }
    if (s->tcp->state == TCP_ESTABLISHED || s->tcp->state == TCP_CLOSE_WAIT) {
      if ((events & POLLIN) && tcp_readable(s->tcp)) r |= POLLIN;
      if ((events & POLLOUT) && tcp_writable(s->tcp)) r |= POLLOUT;
      if (s->tcp->state == TCP_CLOSE_WAIT) r |= EPOLLRDHUP | POLLIN;
    } else if (s->tcp->state == TCP_FIN_WAIT_1 ||
               s->tcp->state == TCP_FIN_WAIT_2) {
      /* Local half-close: no hangup/readability until the peer sends data
       * or its FIN; a nonblocking read is still EAGAIN here. */
      if ((events & POLLIN) && tcp_readable(s->tcp)) r |= POLLIN;
    } else if (s->tcp->state == TCP_LAST_ACK ||
               s->tcp->state == TCP_TIME_WAIT ||
               s->tcp->state == TCP_CLOSED) {
      if ((events & POLLIN) && tcp_readable(s->tcp)) r |= POLLIN;
      r |= POLLHUP;
    } else if (s->tcp->state == TCP_RESET) {
      r |= POLLERR | POLLHUP;
    } else if (s->tcp->state != TCP_SYN_SENT) {
      r |= POLLHUP;
    }
    if (s->tcp->error) r |= POLLERR;
    return r;
  }
  if ((events & POLLIN) && s->head != s->tail) r |= POLLIN;
  if (events & POLLOUT) r |= POLLOUT;
  return r;
}
static void inet6_destroy(socket_t *sock) {
  struct inet6_sock *s = sock->sk;
  if (!s) return;
  if (s->tcp) { tcp_close(s->tcp); tcp_put(s->tcp); s->tcp = NULL; }
  spinlock_acquire(&udp6_lock);
  struct udp_socket *u = s->udp4;
  s->udp4 = NULL;
  s->used = false;
  for (int i = 0; i < UDP6_MAX; i++) {
    if (af_inet6_udp6[i] == s) {
      af_inet6_udp6[i] = NULL;
      break;
    }
  }
  spinlock_release(&udp6_lock);
  if (u) udp_socket_free(u);
  while (s->tail != s->head) kfree(s->queue[s->tail++ % UDP6_QUEUE]);
  if (s->heap_allocated) kfree(s);
  sock->sk = NULL;
}

static int inet6_listen(socket_t *sock, int backlog) {
  struct inet6_sock *s = sock->sk;
  if (!s->tcp) return -95;
  if (!s->tcp->local_port) {
    int r = tcp_bind6(s->tcp, s->local, 0);
    if (r < 0) return r;
  }
  int r = tcp_listen(s->tcp, backlog);
  if (!r) sock->state = SS_LISTENING;
  return r;
}

static int inet6_accept(socket_t *sock, socket_t **out) {
  struct inet6_sock *s = sock->sk;
  if (!s->tcp || !out) return -22;
  int err;
  struct tcp_tcb *child = tcp_accept(s->tcp, socket_is_nonblocking(sock),
                                     socket_timeout_deadline(s->rcvtimeo_ms), &err);
  if (!child) return err;
  socket_t *ns = socket_create_in_namespace(AF_INET6, SOCK_STREAM, IPPROTO_TCP, sock->net_ns);
  if (!ns) { tcp_abort(child); return -12; }
  struct inet6_sock *n = ns->sk;
  tcp_free(n->tcp);
  n->tcp = child;
  n->v6only = s->v6only;
  n->rcvtimeo_ms = s->rcvtimeo_ms;
  n->sndtimeo_ms = s->sndtimeo_ms;
  tcp_attach_socket(child, &n->wait, ns->node);
  memcpy(n->remote, child->remote_ip6, 16); n->remote_port = child->remote_port;
  n->connected = true; ns->state = SS_CONNECTED; *out = ns; return 0;
}

static int inet6_shutdown(socket_t *sock, int how) {
  struct inet6_sock *s = sock->sk;
  if (s && s->tcp && (how == SHUT_WR || how == SHUT_RDWR) && !s->shut_wr) {
    s->shut_wr = true;
    tcp_close(s->tcp);
  }
  if (sock->wait_queue) wait_queue_wake_all((wait_queue_t *)sock->wait_queue);
  return 0;
}

static ssize_t inet6_sendmsg(socket_t *sock, struct msghdr *msg, int flags) {
  if (!msg || !msg->msg_iov || !msg->msg_iovlen) return -22;
  struct inet6_sock *s = sock->sk;
  if (s->tcp) {
    ssize_t total = 0;
    for (size_t i = 0; i < msg->msg_iovlen; i++) {
      ssize_t r = inet6_send(sock, msg->msg_iov[i].iov_base,
                             msg->msg_iov[i].iov_len, flags);
      if (r < 0) return total ? total : r;
      total += r;
      if ((size_t)r < msg->msg_iov[i].iov_len) break;
    }
    return total;
  }
  return socket_datagram_sendmsg(sock, msg, flags, UDP6_PAYLOAD);
}

static ssize_t inet6_recvmsg(socket_t *sock, struct msghdr *msg, int flags) {
  if (!msg || !msg->msg_iov || !msg->msg_iovlen) return -22;
  struct inet6_sock *s = sock ? (struct inet6_sock *)sock->sk : NULL;
  if (!s) return -22;
  if (s->tcp) {
    size_t capacity = 0;
    for (size_t i = 0; i < msg->msg_iovlen; i++) {
      if (msg->msg_iov[i].iov_len > (size_t)-1 - capacity) return -90;
      capacity += msg->msg_iov[i].iov_len;
    }
    if (!capacity) return 0;
    uint8_t *buffer = kmalloc_fallback(capacity);
    if (!buffer) return -12;
    ssize_t received = inet6_recvfrom(sock, buffer, capacity, flags, NULL, NULL);
    if (received > 0) {
      size_t remaining = (size_t)received;
      size_t copied = 0;
      for (size_t i = 0; i < msg->msg_iovlen && remaining; i++) {
        size_t count = msg->msg_iov[i].iov_len;
        if (count > remaining) count = remaining;
        if (count) {
          memcpy(msg->msg_iov[i].iov_base, buffer + copied, count);
          copied += count;
          remaining -= count;
        }
      }
    }
    kfree(buffer);
    return received;
  }

  return socket_datagram_recvmsg(sock, msg, flags, UDP6_PAYLOAD);
}

static int inet6_getsockopt(socket_t *sock, int level, int option,
                            void *value, int *length) {
  if (!value || !length) return -22;
  int klen = 0;
  if (!is_user_range(length, sizeof(int)) ||
      copy_from_user(&klen, length, sizeof(int)))
    return -14;
  if (klen < (int)sizeof(int)) return -22;
  struct inet6_sock *s = sock->sk;
  if (level == SOL_SOCKET && option == SO_LINGER) {
    int linger[2] = {s->linger_seconds >= 0,
                    s->linger_seconds >= 0 ? s->linger_seconds : 0};
    int n = klen < (int)sizeof(linger) ? klen : (int)sizeof(linger);
    if (!is_user_range(value, (size_t)n) ||
        copy_to_user(value, linger, n) ||
        copy_to_user(length, &n, sizeof(int)))
      return -14;
    return 0;
  }
  if (level == SOL_SOCKET && (option == SO_RCVTIMEO || option == SO_SNDTIMEO))
    return socket_timeval_put(value, length, klen,
                              option == SO_RCVTIMEO ? s->rcvtimeo_ms : s->sndtimeo_ms);
  int result;
  if (level == SOL_SOCKET && option == SO_ERROR) {
    result = s->tcp ? s->tcp->error : sock->error;
    if (s->tcp) s->tcp->error = 0; else sock->error = 0;
  } else if (level == SOL_SOCKET && option == SO_TYPE) result = sock->type;
  else if (level == SOL_SOCKET && option == SO_DOMAIN) result = AF_INET6;
  else if (level == SOL_SOCKET && option == SO_PROTOCOL) result = sock->protocol;
  else if (level == SOL_SOCKET && option == SO_KEEPALIVE) result = s->tcp_keepalive ? 1 : 0;
  else if (level == SOL_SOCKET && option == SO_ACCEPTCONN)
    result = (s->tcp && s->tcp->state == TCP_LISTEN) ? 1 : 0;
  else if (level == SOL_TCP && option == TCP_NODELAY) result = s->tcp_nodelay ? 1 : 0;
  else if (level == SOL_TCP && option == TCP_KEEPIDLE) result = s->keepidle_s;
  else if (level == SOL_TCP && option == TCP_KEEPINTVL) result = s->keepintvl_s;
  else if (level == SOL_TCP && option == TCP_KEEPCNT) result = s->keepcnt;
  else if (level == SOL_IPV6 && option == IPV6_V6ONLY) result = s->v6only ? 1 : 0;
  else if (level == SOL_IPV6 && option == 24 /* IPV6_MTU */) result = 1500;
  else if (level == SOL_IPV6 && option == IPV6_MTU_DISCOVER)
    result = s->dont_fragment ? 2 : 1;
  else if (level == SOL_IPV6 && option == IPV6_DONTFRAG)
    result = s->dont_fragment ? 1 : 0;
  else if (level == SOL_IP && option == IP_MTU_DISCOVER)
    result = s->dont_fragment4 ? 2 : 1;
  else return -92;
  int out_len = (int)sizeof(int);
  if (!is_user_range(value, sizeof(int)) ||
      copy_to_user(value, &result, sizeof(int)) ||
      copy_to_user(length, &out_len, sizeof(int)))
    return -14;
  return 0;
}

static int inet6_setsockopt(socket_t *sock, int level, int option,
                            const void *value, int length) {
  struct inet6_sock *s = sock->sk;
  if (!s || !value || length < (int)sizeof(int)) return -22;
  int v = 0;
  if (!is_user_range(value, sizeof(v)) ||
      copy_from_user(&v, value, sizeof(v)))
    return -14;

  if (level == SOL_IPV6 && option == IPV6_V6ONLY) {
    if (s->bound || (s->tcp && s->tcp->local_port)) return -22;
    s->v6only = v != 0;
    if (s->tcp) s->tcp->ipv6_dualstack = !s->v6only;
    return 0;
  }

  if ((level == SOL_IPV6 && option == IPV6_MTU_DISCOVER) ||
      (level == SOL_IP && option == IP_MTU_DISCOVER)) {
    if (v < 0 || v > 5) return -22;
    bool dont = v == 2 || v == 3; /* DO, PROBE */
    if (level == SOL_IPV6) s->dont_fragment = dont;
    else s->dont_fragment4 = dont;
    return 0;
  }
  if (level == SOL_IPV6 && option == IPV6_DONTFRAG) {
    s->dont_fragment = v != 0;
    return 0;
  }

  if (level == SOL_SOCKET) {
    if (option == SO_REUSEADDR) {
      sock->reuseaddr = v;
      if (s->tcp) tcp_set_reuseaddr(s->tcp, v != 0);
      return 0;
    }
    if (option == SO_KEEPALIVE) {
      s->tcp_keepalive = v != 0;
      if (s->tcp)
        tcp_set_keepalive(s->tcp, s->tcp_keepalive, s->keepidle_s,
                          s->keepintvl_s, s->keepcnt);
      return 0;
    }
    if (option == SO_RCVBUF || option == SO_RCVBUFFORCE) {
      if (s->tcp) tcp_set_rcvbuf(s->tcp, v < 0 ? 0 : (size_t)v);
      return 0;
    }
    if (option == SO_SNDBUF || option == SO_SNDBUFFORCE) {
      if (s->tcp) tcp_set_sndbuf(s->tcp, v < 0 ? 0 : (size_t)v);
      return 0;
    }
    if (option == SO_LINGER && length >= (int)(2 * sizeof(int))) {
      int lv[2];
      if (!is_user_range(value, sizeof(lv)) ||
          copy_from_user(lv, value, sizeof(lv)))
        return -14;
      if (!lv[0]) s->linger_seconds = -1;
      else if (lv[1] <= 0) s->linger_seconds = 0;
      else s->linger_seconds = lv[1] > 3600 ? 3600 : lv[1];
      if (s->tcp) tcp_set_linger(s->tcp, s->linger_seconds);
      return 0;
    }
    if (option == SO_RCVTIMEO) {
      int ms = socket_timeval_get(value, length);
      if (ms < 0) return ms;
      s->rcvtimeo_ms = ms;
      return 0;
    }
    if (option == SO_SNDTIMEO) {
      int ms = socket_timeval_get(value, length);
      if (ms < 0) return ms;
      s->sndtimeo_ms = ms;
      return 0;
    }
    if (option == SO_BROADCAST)
      return 0;
  }

  if (level == SOL_TCP && s->tcp) {
    switch (option) {
    case TCP_NODELAY:
      s->tcp_nodelay = v != 0;
      tcp_set_nodelay(s->tcp, v != 0);
      return 0;
    case TCP_MAXSEG:
      tcp_set_mss(s->tcp, (uint16_t)v);
      return 0;
    case TCP_KEEPIDLE:
      s->keepidle_s = v;
      tcp_set_keepalive(s->tcp, s->tcp_keepalive, s->keepidle_s,
                        s->keepintvl_s, s->keepcnt);
      return 0;
    case TCP_KEEPINTVL:
      s->keepintvl_s = v;
      tcp_set_keepalive(s->tcp, s->tcp_keepalive, s->keepidle_s,
                        s->keepintvl_s, s->keepcnt);
      return 0;
    case TCP_KEEPCNT:
      s->keepcnt = v;
      tcp_set_keepalive(s->tcp, s->tcp_keepalive, s->keepidle_s,
                        s->keepintvl_s, s->keepcnt);
      return 0;
    default:
      return 0;
    }
  }
  return 0;
}

static int inet6_ioctl(socket_t *sock, uint32_t request, uint64_t arg) {
  if (request != 0x541B) /* FIONREAD / TIOCINQ */
    return -25;
  if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(int)))
    return -14;

  struct inet6_sock *s = sock ? (struct inet6_sock *)sock->sk : NULL;
  if (!s)
    return -9;

  size_t available = 0;
  if (s->tcp) {
    available = tcp_rx_available(s->tcp);
  } else {
    spinlock_acquire(&udp6_lock);
    if (s->used && s->tail != s->head)
      available = s->queue[s->tail % UDP6_QUEUE]->length;
    spinlock_release(&udp6_lock);
  }
  *(int *)arg = available > 0x7fffffffU ? 0x7fffffff : (int)available;
  return 0;
}

static sock_ops_t inet6_ops = {
  .bind=inet6_bind, .connect=inet6_connect, .listen=inet6_listen,
  .accept=inet6_accept,
  .send=inet6_send, .recv=inet6_recv,
  .sendto=inet6_sendto, .recvfrom=inet6_recvfrom,
  .sendmsg=inet6_sendmsg, .recvmsg=inet6_recvmsg,
  .poll=inet6_poll, .getsockname=inet6_getsockname,
  .getpeername=inet6_getpeername, .destroy=inet6_destroy,
  .ioctl=inet6_ioctl,
  .shutdown=inet6_shutdown,
  .getsockopt=inet6_getsockopt, .setsockopt=inet6_setsockopt,
};

static int inet6_create(socket_t *sock, int protocol) {
  if (sock->type == SOCK_STREAM) {
    if (protocol && protocol != IPPROTO_TCP) return -93;
    struct inet6_sock *s = kmalloc_fallback(sizeof(*s));
    if (!s) return -12;
    memset(s, 0, sizeof(*s)); s->used = true; s->heap_allocated = true;
    s->v6only = true;
    s->parent = sock; wait_queue_init(&s->wait); s->tcp = tcp_alloc();
    if (!s->tcp) { kfree(s); return -105; }
    s->tcp->address_family = 6;
    s->keepidle_s = TCP_KEEPALIVE_IDLE_DEFAULT;
    s->keepintvl_s = TCP_KEEPALIVE_INTVL_DEFAULT;
    s->keepcnt = TCP_KEEPALIVE_CNT_DEFAULT;
    s->linger_seconds = -1;
    tcp_attach_socket(s->tcp, sock->wait_queue, sock->node);
    sock->sk = s; sock->ops = &inet6_ops; return 0;
  }
  if (sock->type != SOCK_DGRAM || (protocol && protocol != IPPROTO_UDP))
    return -93;
  struct inet6_sock *s = kmalloc_fallback(sizeof(*s));
  if (!s) return -105;
  memset(s, 0, sizeof(*s));
  s->used = true;
  s->heap_allocated = true;
  spinlock_acquire(&udp6_lock);
  int slot = -1;
  for (int i = 0; i < UDP6_MAX; i++) if (!af_inet6_udp6[i]) {
    af_inet6_udp6[i] = s; slot = i; break;
  }
  spinlock_release(&udp6_lock);
  if (slot < 0) { kfree(s); return -105; }
  s->v6only = true;
  s->parent = sock; wait_queue_init(&s->wait);
  sock->sk = s; sock->ops = &inet6_ops; return 0;
}

static struct udp6_packet *make_datagram(const uint8_t src[16], uint16_t sport,
                                         const uint8_t *payload,
                                         uint16_t length) {
  struct udp6_packet *p = kmalloc_fallback(sizeof(*p) + length);
  if (!p) return NULL;
  memcpy(p->source, src, 16); p->port = sport;
  p->length = length;
  memcpy(p->data, payload, length);
  return p;
}

/* udp6_lock held. Takes the packet and returns true, or leaves it alone. */
static bool queue_datagram(struct inet6_sock *s, struct udp6_packet *p) {
  if (s->head - s->tail >= UDP6_QUEUE ||
      s->queued_bytes + p->length > UDP6_QUEUE_BYTES) return false;
  s->queue[s->head++ % UDP6_QUEUE] = p;
  s->queued_bytes += p->length;
  wait_queue_wake_all(&s->wait);
  if (s->parent) {
    if (s->parent->wait_queue)
      wait_queue_wake_all((wait_queue_t *)s->parent->wait_queue);
    if (s->parent->node)
      epoll_notify_event(s->parent->node, EPOLLIN);
  }
  return true;
}

void udp4_input(struct udp_socket *u, uint32_t ip, uint16_t port,
                        const uint8_t *payload, uint16_t length) {
  struct inet6_sock *s = u->deliver_context;
  uint8_t source[16]; map_ip(source, ip);
  struct udp6_packet *p = make_datagram(source, port, payload, length);
  if (!p) return;
  bool taken = false;
  spinlock_acquire(&udp6_lock);
  if (s->used && s->udp4 == u &&
      (!s->connected || (same_addr(s->remote, source) && s->remote_port == port)))
    taken = queue_datagram(s, p);
  spinlock_release(&udp6_lock);
  if (!taken) kfree(p);
}

static void udp6_input(const uint8_t src[16], const uint8_t dst[16],
                       const uint8_t *segment, size_t length) {
  if (length < 8 || get16(segment + 4) < 8 || get16(segment + 4) > length ||
      get16(segment + 4) - 8 > UDP6_PAYLOAD ||
      !get16(segment + 6) || udp6_checksum(src, dst, segment,
                                           get16(segment + 4)) != 0)
      return;
  uint16_t sport = get16(segment), dport = get16(segment + 2);
  struct udp6_packet *p = make_datagram(src, sport, segment + 8,
                                        (uint16_t)(get16(segment + 4) - 8));
  if (!p) return;
  bool taken = false;
  spinlock_acquire(&udp6_lock);
  for (int i = 0; i < UDP6_MAX; i++) {
    struct inet6_sock *s = af_inet6_udp6[i];
    if (!s || !s->used || !s->bound || s->local_port != dport ||
        (!zero_addr(s->local) && !same_addr(s->local, dst)) ||
        (s->connected && (!same_addr(s->remote, src) || s->remote_port != sport)))
      continue;
    taken = queue_datagram(s, p);
    break;
  }
  spinlock_release(&udp6_lock);
  if (!taken) kfree(p);
}

static net_family_t family = {.family=AF_INET6, .create=inet6_create};
void inet6_diag_describe(struct socket *sock, char *out, size_t outsz) {
  if (!sock || !sock->sk || !out || outsz < 2)
    return;
  struct inet6_sock *s = (struct inet6_sock *)sock->sk;

  if (s->tcp) {
    struct tcp_tcb *t = s->tcp;
    snprintf(out, outsz,
             " inet6:tcp st=%d pc=%d err=%d rx=%lu tx=%lu list=%d",
             t->state, t->peer_closed ? 1 : 0, t->error,
             (unsigned long)(t->rx_head - t->rx_tail),
             (unsigned long)(t->tx_head - t->snd_una),
             t->state == TCP_LISTEN ? 1 : 0);
  } else if (s->udp4) {
    struct udp_socket *u = s->udp4;
    snprintf(out, outsz, " inet6:udp4 used=%d q=%lu depth=%lu conn=%d",
             u->used ? 1 : 0,
             (unsigned long)(u->q_head - u->q_tail),
             (unsigned long)u->rx_depth, u->connected ? 1 : 0);
  } else {
    snprintf(out, outsz, " inet6:udp6 q=%lu used=%d conn=%d",
             (unsigned long)(s->head - s->tail), s->used ? 1 : 0,
             s->connected ? 1 : 0);
  }
}

void af_inet6_init(void) {
  spinlock_init(&udp6_lock); memset(af_inet6_udp6, 0, sizeof(af_inet6_udp6));
  sock_register_family(&family); ipv6_set_udp_handler(udp6_input);
  ipv6_set_tcp_handler(tcp_input_ipv6);
}
