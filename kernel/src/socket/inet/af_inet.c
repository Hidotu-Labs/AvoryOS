#include "af_inet_internal.h"

static inline uint32_t sa_addr(const struct sockaddr_in *a) {
    const uint8_t *b = (const uint8_t *)&a->sin_addr;
    return ((uint32_t)b[0]<<24)|((uint32_t)b[1]<<16)|
           ((uint32_t)b[2]<<8)|(uint32_t)b[3];
}
static inline uint16_t sa_port(const struct sockaddr_in *a) {
    const uint8_t *b = (const uint8_t *)&a->sin_port;
    return (uint16_t)(((uint16_t)b[0]<<8)|b[1]);
}

int inet_create(socket_t *sock, int protocol) {
    if (sock->type != SOCK_DGRAM && sock->type != SOCK_RAW && sock->type != SOCK_STREAM) return -93;
    if (sock->type == SOCK_RAW && protocol != 0 && protocol != IPPROTO_ICMP &&
        protocol != IPPROTO_RAW) return -93;
    inet_sock_t *isk = kmalloc(sizeof(inet_sock_t));
    if (!isk) return -12;
    memset(isk, 0, sizeof(*isk));
    isk->parent = sock;
    if (sock->type == SOCK_RAW) {
        isk->raw = raw_icmp_alloc();
        if (!isk->raw) { kfree(isk); return -12; }
        isk->raw->wait = sock->wait_queue;
    } else if (sock->type == SOCK_STREAM) {
        isk->tcp = tcp_alloc();
        if (!isk->tcp) { kfree(isk); return -12; }
        isk->tcp_keepidle_s = TCP_KEEPALIVE_IDLE_DEFAULT;
        isk->tcp_keepintvl_s = TCP_KEEPALIVE_INTVL_DEFAULT;
        isk->tcp_keepcnt = TCP_KEEPALIVE_CNT_DEFAULT;
        isk->linger_seconds = -1;
        tcp_attach_socket(isk->tcp, sock->wait_queue, sock->node);
    } else {
        isk->udp = udp_socket_alloc();
        if (!isk->udp) { kfree(isk); return -12; }
        isk->udp->wait_queue = sock->wait_queue;
    }
    sock->sk = isk;
    return 0;
}

void inet_destroy(socket_t *sock) {
    inet_sock_t *isk = sock->sk;
    if (!isk) return;
    if (isk->udp) {
        isk->udp->vfs_node  = NULL;
        isk->udp->wait_queue = NULL;
        udp_socket_free(isk->udp);
        isk->udp = NULL;
    }
    if (isk->raw) raw_icmp_free(isk->raw);
    if (isk->tcp) { tcp_close(isk->tcp); tcp_put(isk->tcp); isk->tcp = NULL; }
    kfree(isk);
    sock->sk = NULL;
}

int inet_bind(socket_t *sock, struct sockaddr *addr, int addrlen) {
    if (addrlen < (int)sizeof(struct sockaddr_in)) return -22;
    if (addr->sa_family != AF_INET) return -97;
    inet_sock_t *isk = sock->sk;
    if (!isk) return -22;
    inet_sync_node(sock, isk);
    struct sockaddr_in *sin = (struct sockaddr_in *)addr;
    if (isk->raw) { isk->raw->local_ip = sa_addr(sin); return 0; }
    if (isk->tcp) return tcp_bind(isk->tcp, sa_addr(sin), sa_port(sin));
    if (!isk->udp) return -22;
    int r = udp_bind(isk->udp, sa_addr(sin), sa_port(sin));
    if (r == 0) sock->state = SS_UNCONNECTED;
    return r;
}

int inet_connect(socket_t *sock, struct sockaddr *addr, int addrlen) {
    inet_sock_t *isk = sock->sk;
    if (!isk) return -22;
    inet_sync_node(sock, isk);
    if (addr && addr->sa_family == 0 /* AF_UNSPEC */ && sock->type == SOCK_DGRAM) {
        if (isk->udp) udp_disconnect(isk->udp);
        sock->state = SS_UNCONNECTED;
        return 0;
    }
    if (addrlen < (int)sizeof(struct sockaddr_in)) return -22;
    if (addr->sa_family != AF_INET) return -97;
    struct sockaddr_in *sin = (struct sockaddr_in *)addr;
    if (isk->raw) { isk->raw->remote_ip=sa_addr(sin); isk->raw->connected=true; sock->state=SS_CONNECTED; return 0; }
    if (isk->tcp) {
        if (sock->state == SS_CONNECTED || isk->tcp->state == TCP_ESTABLISHED)
            return -106; /* EISCONN */
        if (sock->state == SS_CONNECTING || isk->tcp->state == TCP_SYN_SENT || isk->tcp->state == TCP_SYN_RECEIVED)
            return -114; /* EALREADY */
        tcp_set_nodelay(isk->tcp, isk->tcp_nodelay);
        tcp_set_reuseaddr(isk->tcp, sock->reuseaddr != 0);
        tcp_set_keepalive(isk->tcp, isk->tcp_keepalive,
                          isk->tcp_keepidle_s, isk->tcp_keepintvl_s,
                          isk->tcp_keepcnt);
        if (isk->linger_seconds >= 0)
            tcp_set_linger(isk->tcp, isk->linger_seconds);
        int r = tcp_active_open(isk->tcp, sa_addr(sin), sa_port(sin));
        if (r < 0) {
            /* Clients such as Qt retry connect() on the same socket, so a
             * persistent failure looks like a hang. Record what was asked
             * for, bounded so a retry loop cannot flood the log. */
            static volatile uint32_t connect_fail_logs;
            if (__atomic_fetch_add(&connect_fail_logs, 1, __ATOMIC_RELAXED) < 64)
                kprintf("[INET] connect failed r=%d dst=%u.%u.%u.%u:%u\n", r,
                      (sa_addr(sin) >> 24) & 0xff, (sa_addr(sin) >> 16) & 0xff,
                      (sa_addr(sin) >> 8) & 0xff, sa_addr(sin) & 0xff,
                      (unsigned)sa_port(sin));
            return r;
        }
        if (socket_is_nonblocking(sock)) {
            sock->state = SS_CONNECTING;
            return -115; /* EINPROGRESS */
        }
        /* Block on wait queue until established, error, or timeout */
        uint64_t deadline = isk->sndtimeo_ms
                                ? socket_timeout_deadline(isk->sndtimeo_ms)
                                : lapic_timer_get_ticks() + 3000;
        struct thread *self = sched_get_current();
        wait_queue_entry_t wqe = { .thread = self, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL };
        while (isk->tcp->state == TCP_SYN_SENT && !isk->tcp->error) {
            if (lapic_timer_get_ticks() >= deadline) break;
            if (isk->sndtimeo_ms && thread_has_pending_signal(self)) {
                sock->state = SS_CONNECTING;
                return -4;
            }
            wait_queue_add(sock->wait_queue, &wqe);
            if (self) {
                self->wakeup_ticks = deadline;
                self->state = THREAD_BLOCKED;
            }
            if (isk->tcp->state != TCP_SYN_SENT || isk->tcp->error) {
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
        if (tcp_has_connected_peer(isk->tcp->state)) { sock->state = SS_CONNECTED; return 0; }
        if (isk->tcp->error) return -isk->tcp->error;
        if (!isk->sndtimeo_ms) return -110; /* ETIMEDOUT */
        sock->state = SS_CONNECTING; /* goes on in the background, as on Linux */
        return -115; /* EINPROGRESS */
    }
    if (!isk->udp) return -22;
    int r = udp_connect(isk->udp, sa_addr(sin), sa_port(sin));
    if (r == 0) sock->state = SS_CONNECTED;
    return r;
}

int inet_listen(socket_t *sock, int backlog) {
    inet_sock_t *isk = sock->sk;
    if (!isk || !isk->tcp) return -95;
    inet_sync_node(sock, isk);
    int r = tcp_listen(isk->tcp, backlog);
    if (!r) sock->state = SS_LISTENING;
    return r;
}

int inet_accept(socket_t *sock, socket_t **out) {
    inet_sock_t *isk = sock->sk;
    if (!isk || !isk->tcp || !out) return -22;
    bool nb = socket_is_nonblocking(sock);
    int err;
    struct tcp_tcb *child = tcp_accept(isk->tcp, nb, socket_timeout_deadline(isk->rcvtimeo_ms), &err);
    if (!child) return err;
    socket_t *ns = socket_create_in_namespace(AF_INET, SOCK_STREAM, IPPROTO_TCP, sock->net_ns);
    if (!ns) { tcp_abort(child); return -12; }
    inet_sock_t *nisk = ns->sk;
    if (nisk->tcp) tcp_free(nisk->tcp);
    nisk->tcp = child;
    nisk->rcvtimeo_ms = isk->rcvtimeo_ms;
    nisk->sndtimeo_ms = isk->sndtimeo_ms;
    tcp_attach_socket(child, ns->wait_queue, ns->node);
    ns->state = SS_CONNECTED;
    *out = ns;
    return 0;
}

ssize_t inet_sendto(socket_t *sock, const void *buf, size_t len,
                            int flags, struct sockaddr *dest, int addrlen) {
    inet_sock_t *isk = sock->sk;
    if (!isk) return -22;
    inet_sync_node(sock, isk);
    if (isk->tcp)
        return tcp_send(isk->tcp, buf, len,
                        socket_is_nonblocking(sock) || (flags & MSG_DONTWAIT),
                        socket_timeout_deadline(isk->sndtimeo_ms));
    uint32_t dip;
    uint16_t dport;
    if (dest && addrlen >= (int)sizeof(struct sockaddr_in)) {
        struct sockaddr_in *sin = (struct sockaddr_in *)dest;
        dip   = sa_addr(sin);
        dport = sa_port(sin);
    } else if (isk->raw && isk->raw->connected) {
        dip=isk->raw->remote_ip; dport=0;
    } else if (isk->udp && isk->udp->connected) {
        dip   = isk->udp->remote_ip;
        dport = isk->udp->remote_port;
    } else {
        return -89; /* EDESTADDRREQ */
    }
    if (isk->raw) return raw_icmp_send(isk->raw,buf,len,dip);
    if (!isk->udp) return -22;
    return udp_sendto(isk->udp,buf,len,dip,dport);
}

ssize_t inet_send(socket_t *sock, const void *buf, size_t len, int flags) {
    return inet_sendto(sock, buf, len, flags, NULL, 0);
}

ssize_t inet_recvfrom(socket_t *sock, void *buf, size_t len, int flags,
                              struct sockaddr *src, int *addrlen) {
    inet_sock_t *isk = sock->sk;
    if (!isk) return -22;
    inet_sync_node(sock, isk);
    if (isk->tcp)
        return tcp_recv(isk->tcp, buf, len,
                        socket_is_nonblocking(sock) || (flags & MSG_DONTWAIT),
                        (flags & MSG_PEEK) != 0,
                        socket_timeout_deadline(isk->rcvtimeo_ms));
    if (isk->raw) {
        uint32_t rip=0;
        ssize_t r=raw_icmp_recv(isk->raw,buf,len,&rip,socket_is_nonblocking(sock)||(flags&MSG_DONTWAIT));
        if(r>=0&&src&&addrlen&&*addrlen>=(int)sizeof(struct sockaddr_in)){ fill_sin((struct sockaddr_in*)src,rip,0); *addrlen=sizeof(struct sockaddr_in); }
        return r;
    }
    if (!isk->udp) return -22;
    bool nb = socket_is_nonblocking(sock) || (flags & MSG_DONTWAIT);
    int tmo = isk->udp->rcvtimeo_ms;
    uint32_t rip = 0; uint16_t rport = 0;
    ssize_t r = udp_recvfrom(isk->udp, buf, len, &rip, &rport, flags, nb, tmo);
    if (r >= 0 && src && addrlen && *addrlen >= (int)sizeof(struct sockaddr_in)) {
        fill_sin((struct sockaddr_in *)src, rip, rport);
        *addrlen = sizeof(struct sockaddr_in);
    }
    return r;
}
