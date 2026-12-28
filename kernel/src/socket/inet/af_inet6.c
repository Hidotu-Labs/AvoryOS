#include "af_inet6_internal.h"
#define UDP6_PAYLOAD_FRAME 1452

struct inet6_sock *af_inet6_udp6[UDP6_MAX];
spinlock_t udp6_lock = SPINLOCK_INIT;
static uint16_t next_port = 49152;
static void put16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v; }
bool zero_addr(const uint8_t a[16]) {
  static const uint8_t zero[16];
  return memcmp(a, zero, 16) == 0;
}
static bool link_local_addr(const uint8_t a[16]) {
  return a[0] == 0xfe && (a[1] & 0xc0) == 0x80;
}
static bool loopback_addr(const uint8_t a[16]) {
  static const uint8_t loopback[16] = {
      0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
  return same_addr(a, loopback);
}

static bool port_used(uint16_t port, const struct inet6_sock *skip) {
  for (int i = 0; i < UDP6_MAX; i++)
    if (af_inet6_udp6[i] && af_inet6_udp6[i] != skip && af_inet6_udp6[i]->used && af_inet6_udp6[i]->bound &&
        af_inet6_udp6[i]->local_port == port)
      return true;
  return false;
}

static bool mapped_addr(const uint8_t a[16]) {
  static const uint8_t prefix[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
  return memcmp(a, prefix, sizeof(prefix)) == 0;
}
static uint32_t mapped_ip(const uint8_t a[16]) {
  return (uint32_t)a[12] << 24 | (uint32_t)a[13] << 16 |
         (uint32_t)a[14] << 8 | a[15];
}

static int bind_port(struct inet6_sock *s, uint16_t port) {
  if (s->bound) return -22;
  bool dual = !s->v6only && (zero_addr(s->local) || mapped_addr(s->local));
  struct udp_socket *u = dual ? udp_socket_alloc() : NULL;
  if (dual && !u) return -105;
  if (u) {
    u->deliver = udp4_input;
    u->deliver_context = s;
  }
  spinlock_acquire(&udp6_lock);
  int result = -98;
  bool ephemeral = port == 0;
  for (uint32_t n = 0; n < (ephemeral ? 16384u : 1u); n++) {
    uint16_t candidate = port;
    if (ephemeral) {
      candidate = next_port++;
      if (next_port < 49152) next_port = 49152;
    }
    if (port_used(candidate, s)) continue;
    if (u) {
      result = udp_bind(u, mapped_addr(s->local) ? mapped_ip(s->local) : 0,
                        candidate);
      if (result < 0) continue;
    }
    s->udp4 = u;
    s->local_port = candidate;
    s->bound = true;
    result = 0;
    break;
  }
  spinlock_release(&udp6_lock);
  if (result < 0 && u) udp_socket_free(u);
  return result;
}

int inet6_bind(socket_t *sock, struct sockaddr *addr, int len) {
  if (len < (int)sizeof(struct sockaddr_in6) || addr->sa_family != AF_INET6)
    return -22;
  struct inet6_sock *s = sock->sk;
  struct sockaddr_in6 *a = (struct sockaddr_in6 *)addr;
  bool mapped = mapped_addr(a->sin6_addr.s6_addr);
  if (mapped && s->v6only) return -22;
  if (s->tcp) {
    if (mapped)
      return tcp_bind(s->tcp, mapped_ip(a->sin6_addr.s6_addr),
                       get16((uint8_t *)&a->sin6_port));
    return tcp_bind6(s->tcp, a->sin6_addr.s6_addr,
                     get16((uint8_t *)&a->sin6_port));
  }
  if (s->bound) return -22;
  memcpy(s->local, a->sin6_addr.s6_addr, 16);
  s->scope_id = a->sin6_scope_id;
  return bind_port(s, get16((uint8_t *)&a->sin6_port));
}

int inet6_connect(socket_t *sock, struct sockaddr *addr, int len) {
  struct inet6_sock *s = sock->sk;
  if (!s) return -22;
  if (addr && addr->sa_family == 0 /* AF_UNSPEC */ && sock->type == SOCK_DGRAM) {
    spinlock_acquire(&udp6_lock);
    if (s->udp4) udp_disconnect(s->udp4);
    s->connected = false;
    memset(s->remote, 0, sizeof(s->remote));
    s->remote_port = 0;
    spinlock_release(&udp6_lock);
    sock->state = SS_UNCONNECTED;
    return 0;
  }
  if (len < (int)sizeof(struct sockaddr_in6) || addr->sa_family != AF_INET6)
    return -22;
  struct sockaddr_in6 *a = (struct sockaddr_in6 *)addr;
  const struct ipv6_config *cfg = ipv6_get_config();
  const uint8_t *destination = a->sin6_addr.s6_addr;
  bool mapped = mapped_addr(destination);
  if (mapped && (s->v6only || (s->bound && !s->udp4 && !s->tcp))) return -101;
  if (!mapped && (mapped_addr(s->local) ||
                  (s->tcp && s->tcp->local_port && s->tcp->address_family == 4)))
    return -101;
  if (mapped && s->tcp && s->tcp->local_port &&
      s->tcp->address_family == 6 && !zero_addr(s->tcp->local_ip6)) return -101;
  bool link = link_local_addr(destination);
  bool loop = loopback_addr(destination);
  bool mcast = destination[0] == 0xff;
  bool dest_global = (destination[0] & 0xe0) == 0x20;
  bool cfg_global = cfg->global_valid && ((cfg->global[0] & 0xe0) == 0x20);

  if (!mapped && !link && !loop && !mcast) {
    if (!cfg->global_valid || (dest_global && !cfg_global))
      return -101; // ENETUNREACH
  }

  if (s->tcp) {
    if (sock->state == SS_CONNECTED || s->tcp->state == TCP_ESTABLISHED)
      return -106;
    if (sock->state == SS_CONNECTING || s->tcp->state == TCP_SYN_SENT || s->tcp->state == TCP_SYN_RECEIVED)
      return -114;
    tcp_attach_socket(s->tcp, sock->wait_queue, sock->node);
    tcp_set_nodelay(s->tcp, s->tcp_nodelay);
    tcp_set_reuseaddr(s->tcp, sock->reuseaddr != 0);
    tcp_set_keepalive(s->tcp, s->tcp_keepalive, s->keepidle_s,
                      s->keepintvl_s, s->keepcnt);
    if (s->linger_seconds >= 0)
      tcp_set_linger(s->tcp, s->linger_seconds);
    int r = mapped
        ? tcp_active_open(s->tcp, mapped_ip(destination),
                           get16((uint8_t *)&a->sin6_port))
        : tcp_active_open6(s->tcp, destination,
                            get16((uint8_t *)&a->sin6_port));
    if (r < 0) return r;
    memcpy(s->remote, a->sin6_addr.s6_addr, 16);
    s->remote_port = get16((uint8_t *)&a->sin6_port);
    s->scope_id = a->sin6_scope_id;
    if (socket_is_nonblocking(sock)) { sock->state = SS_CONNECTING; return -115; }
    uint64_t deadline = s->sndtimeo_ms
                            ? socket_timeout_deadline(s->sndtimeo_ms)
                            : lapic_timer_get_ticks() + 10000;
    struct thread *self = sched_get_current();
    wait_queue_entry_t wqe = { .thread = self, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL };
    while (s->tcp->state == TCP_SYN_SENT && !s->tcp->error &&
           lapic_timer_get_ticks() < deadline) {
      if (s->sndtimeo_ms && thread_has_pending_signal(self)) {
        sock->state = SS_CONNECTING;
        return -4;
      }
      wait_queue_add(sock->wait_queue, &wqe);
      if (self) {
        self->wakeup_ticks = deadline;
        self->state = THREAD_BLOCKED;
      }
      if (s->tcp->state != TCP_SYN_SENT || s->tcp->error) {
        if (self) {
          self->state = THREAD_RUNNING;
          self->wakeup_ticks = 0;
        }
        wait_queue_remove(sock->wait_queue, &wqe);
        if (self && self->state == THREAD_BLOCKED)
          self->state = THREAD_RUNNING;
        continue;
      }
      sched_yield();
      if (self) self->wakeup_ticks = 0;
      wait_queue_remove(sock->wait_queue, &wqe);
      if (self) self->state = THREAD_RUNNING;
    }
    /* The peer may have closed again already. */
    if (!tcp_has_connected_peer(s->tcp->state)) {
      if (s->tcp->error) return -s->tcp->error;
      if (!s->sndtimeo_ms) return -110;
      sock->state = SS_CONNECTING; /* goes on in the background, as on Linux */
      return -115; /* EINPROGRESS */
    }
    s->connected = true; sock->state = SS_CONNECTED; return 0;
  }

  if (!s->bound) { int r = bind_port(s, 0); if (r < 0) return r; }
  if (s->udp4) {
    if (mapped) udp_connect(s->udp4, mapped_ip(destination),
                             get16((uint8_t *)&a->sin6_port));
    else udp_disconnect(s->udp4);
  }
  memcpy(s->remote, a->sin6_addr.s6_addr, 16);
  s->remote_port = get16((uint8_t *)&a->sin6_port);
  s->scope_id = a->sin6_scope_id;
  s->connected = true; sock->state = SS_CONNECTED;
  return 0;
}

ssize_t inet6_sendto(socket_t *sock, const void *buf, size_t len,
                            int flags, struct sockaddr *dest, int addrlen) {
  struct inet6_sock *s = sock->sk;
  if (s->tcp)
    return tcp_send(s->tcp, buf, len,
                    socket_is_nonblocking(sock) || (flags & MSG_DONTWAIT),
                    socket_timeout_deadline(s->sndtimeo_ms));
  const uint8_t *address; uint16_t port;
  if (dest && addrlen >= (int)sizeof(struct sockaddr_in6)) {
    struct sockaddr_in6 *a = (struct sockaddr_in6 *)dest;
    if (a->sin6_family != AF_INET6) return -97;
    address = a->sin6_addr.s6_addr;
    port = get16((uint8_t *)&a->sin6_port);
  } else if (s->connected) { address = s->remote; port = s->remote_port; }
  else return -89; /* EDESTADDRREQ */
  bool mapped = mapped_addr(address);
  if (mapped && (s->v6only || (s->bound && !s->udp4))) return -101;
  if (!mapped && mapped_addr(s->local)) return -101;
  if (len > UDP6_PAYLOAD) return -90;
  if (!s->bound) { int r = bind_port(s, 0); if (r < 0) return r; }
  if (mapped) {
    if (s->udp4) s->udp4->dont_fragment = s->dont_fragment4;
    return udp_sendto(s->udp4, buf, len, mapped_ip(address), port);
  }
  const struct ipv6_config *cfg = ipv6_get_config();
  static const uint8_t lo6[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                                  0, 0, 0, 0, 0, 0, 0, 1};
  if (s->dont_fragment && len > UDP6_PAYLOAD_FRAME && !same_addr(address, lo6))
    return -90;
  const uint8_t *source = !zero_addr(s->local) ? s->local :
      (same_addr(address, lo6) ? lo6 :
       (address[0] == 0xfe ? cfg->link_local : cfg->global));
  uint8_t small[8 + UDP6_PAYLOAD_FRAME];
  uint8_t *segment = len <= UDP6_PAYLOAD_FRAME ? small : kmalloc_fallback(8 + len);
  if (!segment) return -105;
  put16(segment, s->local_port); put16(segment + 2, port);
  put16(segment + 4, (uint16_t)(len + 8)); segment[6] = segment[7] = 0;
  memcpy(segment + 8, buf, len);
  uint16_t csum = udp6_checksum(source, address, segment, len + 8);
  if (!csum) csum = 0xffff;
  put16(segment + 6, csum);
  int r = ipv6_send_raw(address, IPPROTO_UDP, segment, len + 8);
  if (segment != small) kfree(segment);
  return r < 0 ? r : (ssize_t)len;
}
