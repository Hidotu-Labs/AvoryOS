#include <ascension/socket/af_inet.h>
#include "console/klog.h"
#include "apic/lapic_timer.h"
#include <ascension/fs/vfs.h>
#include "lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/vmm.h>
#include "net/ipv4.h"
#include "net/raw_icmp.h"
#include "net/tcp.h"
#include "net/udp.h"
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include <ascension/socket/epoll.h>
#include <ascension/socket/socket.h>
#include <ascension/socket/socket_internal.h>
#include "arch/uaccess.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct inet_sock {
    socket_t        *parent;
    struct udp_socket *udp;
    struct raw_icmp_socket *raw;
    struct tcp_tcb *tcp;
    /* TCP socket options */
    int              rcvtimeo_ms;   /* SO_RCVTIMEO  */
    int              sndtimeo_ms;   /* SO_SNDTIMEO  */
    bool             tcp_nodelay;   /* TCP_NODELAY  */
    bool             tcp_keepalive; /* SO_KEEPALIVE */
    int              tcp_keepidle_s;  /* TCP_KEEPIDLE  (seconds) */
    int              tcp_keepintvl_s; /* TCP_KEEPINTVL (seconds) */
    int              tcp_keepcnt;     /* TCP_KEEPCNT */
    int              linger_seconds;  /* SO_LINGER, -1 = disabled */
    bool             shut_rd;
    bool             shut_wr;
} inet_sock_t;

static inline uint32_t sa_addr(const struct sockaddr_in *a) {
    const uint8_t *b = (const uint8_t *)&a->sin_addr;
    return ((uint32_t)b[0]<<24)|((uint32_t)b[1]<<16)|
           ((uint32_t)b[2]<<8)|(uint32_t)b[3];
}
static inline uint16_t sa_port(const struct sockaddr_in *a) {
    const uint8_t *b = (const uint8_t *)&a->sin_port;
    return (uint16_t)(((uint16_t)b[0]<<8)|b[1]);
}
static void fill_sin(struct sockaddr_in *out, uint32_t ip, uint16_t port) {
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    uint8_t *pb = (uint8_t *)&out->sin_port;
    pb[0]=(uint8_t)(port>>8); pb[1]=(uint8_t)port;
    uint8_t *ab = (uint8_t *)&out->sin_addr;
    ab[0]=(uint8_t)(ip>>24); ab[1]=(uint8_t)(ip>>16);
    ab[2]=(uint8_t)(ip>>8);  ab[3]=(uint8_t)ip;
}

static int inet_create(socket_t *sock, int protocol) {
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

static void inet_destroy(socket_t *sock) {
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

static inline void inet_sync_node(socket_t *sock, inet_sock_t *isk) {
    if (sock && sock->node && isk) {
        if (isk->udp) isk->udp->vfs_node = sock->node;
        if (isk->tcp && isk->tcp->vfs_node != sock->node)
            tcp_attach_socket(isk->tcp, sock->wait_queue, sock->node);
    }
}

static int inet_bind(socket_t *sock, struct sockaddr *addr, int addrlen) {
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

static int inet_connect(socket_t *sock, struct sockaddr *addr, int addrlen) {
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
        uint64_t deadline = lapic_timer_get_ticks() + 3000;
        struct thread *self = sched_get_current();
        wait_queue_entry_t wqe = { .thread = self, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL };
        while (isk->tcp->state == TCP_SYN_SENT && !isk->tcp->error) {
            if (lapic_timer_get_ticks() >= deadline) break;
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
        if (isk->tcp->state == TCP_ESTABLISHED) { sock->state = SS_CONNECTED; return 0; }
        return isk->tcp->error ? -isk->tcp->error : -110; /* ETIMEDOUT */
    }
    if (!isk->udp) return -22;
    int r = udp_connect(isk->udp, sa_addr(sin), sa_port(sin));
    if (r == 0) sock->state = SS_CONNECTED;
    return r;
}

static int inet_listen(socket_t *sock, int backlog) {
    inet_sock_t *isk = sock->sk;
    if (!isk || !isk->tcp) return -95;
    inet_sync_node(sock, isk);
    int r = tcp_listen(isk->tcp, backlog);
    if (!r) sock->state = SS_LISTENING;
    return r;
}

static int inet_accept(socket_t *sock, socket_t **out) {
    inet_sock_t *isk = sock->sk;
    if (!isk || !isk->tcp || !out) return -22;
    bool nb = socket_is_nonblocking(sock);
    struct tcp_tcb *child = tcp_accept(isk->tcp, nb);
    if (!child) return nb ? -11 : -4;
    socket_t *ns = socket_create_in_namespace(AF_INET, SOCK_STREAM, IPPROTO_TCP, sock->net_ns);
    if (!ns) { tcp_abort(child); return -12; }
    inet_sock_t *nisk = ns->sk;
    if (nisk->tcp) tcp_free(nisk->tcp);
    nisk->tcp = child;
    tcp_attach_socket(child, ns->wait_queue, ns->node);
    ns->state = SS_CONNECTED;
    *out = ns;
    return 0;
}

static ssize_t inet_sendto(socket_t *sock, const void *buf, size_t len,
                            int flags, struct sockaddr *dest, int addrlen) {
    inet_sock_t *isk = sock->sk;
    if (!isk) return -22;
    inet_sync_node(sock, isk);
    if (isk->tcp)
        return tcp_send(isk->tcp, buf, len,
                        socket_is_nonblocking(sock) || (flags & MSG_DONTWAIT));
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
        return -107;
    }
    if (isk->raw) return raw_icmp_send(isk->raw,buf,len,dip);
    if (!isk->udp) return -22;
    return udp_sendto(isk->udp,buf,len,dip,dport);
}

static ssize_t inet_send(socket_t *sock, const void *buf, size_t len, int flags) {
    return inet_sendto(sock, buf, len, flags, NULL, 0);
}

static ssize_t inet_recvfrom(socket_t *sock, void *buf, size_t len, int flags,
                              struct sockaddr *src, int *addrlen) {
    inet_sock_t *isk = sock->sk;
    if (!isk) return -22;
    inet_sync_node(sock, isk);
    if (isk->tcp) return tcp_recv(isk->tcp,buf,len,socket_is_nonblocking(sock)||(flags&MSG_DONTWAIT),(flags&MSG_PEEK)!=0);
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
    ssize_t r = udp_recvfrom(isk->udp, buf, len, &rip, &rport, nb, tmo);
    if (r >= 0 && src && addrlen && *addrlen >= (int)sizeof(struct sockaddr_in)) {
        fill_sin((struct sockaddr_in *)src, rip, rport);
        *addrlen = sizeof(struct sockaddr_in);
    }
    return r;
}

static ssize_t inet_recv(socket_t *sock, void *buf, size_t len, int flags) {
    return inet_recvfrom(sock, buf, len, flags, NULL, NULL);
}

static ssize_t inet_sendmsg(socket_t *sock, struct msghdr *msg, int flags) {
    inet_sock_t *isk = sock ? (inet_sock_t *)sock->sk : NULL;
    if (!isk || !msg || !msg->msg_iov) return -22;
    struct sockaddr *dest = NULL;
    int addrlen = 0;
    if (msg->msg_name && msg->msg_namelen >= sizeof(struct sockaddr_in)) {
        dest = (struct sockaddr *)msg->msg_name;
        addrlen = (int)msg->msg_namelen;
    }

    /* A datagram sendmsg is one packet whose payload is the concatenation of
     * all iovecs. Sending each vector through udp_sendto() creates multiple
     * unrelated datagrams, breaking scatter/gather UDP protocols. */
    if (isk->udp) {
        uint8_t datagram[UDP_PAYLOAD_MAX];
        size_t total = 0;
        for (size_t i = 0; i < msg->msg_iovlen; i++) {
            size_t length = msg->msg_iov[i].iov_len;
            if (length > sizeof(datagram) - total) return -90;
            memcpy(datagram + total, msg->msg_iov[i].iov_base, length);
            total += length;
        }
        return inet_sendto(sock, datagram, total, flags, dest, addrlen);
    }

    ssize_t total = 0;
    for (size_t i = 0; i < msg->msg_iovlen; i++) {
        ssize_t r = inet_sendto(sock, msg->msg_iov[i].iov_base,
                                msg->msg_iov[i].iov_len, flags, dest, addrlen);
        if (r < 0) return total > 0 ? total : r;
        total += r;
        if ((size_t)r < msg->msg_iov[i].iov_len) break;
    }
    return total;
}

static ssize_t inet_recvmsg(socket_t *sock, struct msghdr *msg, int flags) {
    inet_sock_t *isk = sock ? (inet_sock_t *)sock->sk : NULL;
    if (!isk || !msg || !msg->msg_iov) return -22;

    /* Stream recvmsg/readv is one read across the concatenated vectors. Doing
     * a blocking recv once per vector can consume the available bytes from
     * the first vector, then sleep waiting for more before returning. */
    if (isk->tcp) {
        size_t capacity = 0;
        for (size_t i = 0; i < msg->msg_iovlen; i++) {
            if (msg->msg_iov[i].iov_len > (size_t)-1 - capacity) return -90;
            capacity += msg->msg_iov[i].iov_len;
        }
        if (!capacity) return 0;
        uint8_t *buffer = kmalloc(capacity);
        if (!buffer) return -12;
        ssize_t received = inet_recvfrom(sock, buffer, capacity, flags,
                                         NULL, NULL);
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

    /* recvmsg consumes one UDP datagram. Receive once, then scatter its bytes
     * across the iovecs; receiving once per iovec can consume the first
     * packet and block forever waiting for another. */
    if (isk->udp) {
        uint8_t datagram[UDP_PAYLOAD_MAX];
        size_t capacity = 0;
        for (size_t i = 0; i < msg->msg_iovlen &&
                            capacity < sizeof(datagram); i++) {
            size_t room = sizeof(datagram) - capacity;
            capacity += msg->msg_iov[i].iov_len < room
                            ? msg->msg_iov[i].iov_len
                            : room;
        }
        struct sockaddr_in source;
        memset(&source, 0, sizeof(source));
        int source_len = sizeof(source);
        ssize_t received = inet_recvfrom(
            sock, datagram, capacity, flags,
            msg->msg_name ? (struct sockaddr *)&source : NULL,
            msg->msg_name ? &source_len : NULL);
        if (received < 0) return received;

        size_t remaining = (size_t)received;
        size_t copied = 0;
        for (size_t i = 0; i < msg->msg_iovlen && remaining; i++) {
            size_t count = msg->msg_iov[i].iov_len;
            if (count > remaining) count = remaining;
            if (count) {
                memcpy(msg->msg_iov[i].iov_base, datagram + copied, count);
                copied += count;
                remaining -= count;
            }
        }
        if (msg->msg_name) {
            size_t name_bytes = msg->msg_namelen < sizeof(source)
                                    ? msg->msg_namelen
                                    : sizeof(source);
            if (name_bytes) memcpy(msg->msg_name, &source, name_bytes);
            msg->msg_namelen = sizeof(source);
        }
        msg->msg_flags = 0;
        return received;
    }

    struct sockaddr *src = NULL;
    int addrlen = 0;
    if (msg->msg_name && msg->msg_namelen >= sizeof(struct sockaddr_in)) {
        src = (struct sockaddr *)msg->msg_name;
        addrlen = (int)msg->msg_namelen;
    }
    ssize_t total = 0;
    for (size_t i = 0; i < msg->msg_iovlen; i++) {
        ssize_t r = inet_recvfrom(sock, msg->msg_iov[i].iov_base,
                                  msg->msg_iov[i].iov_len, flags, src, &addrlen);
        if (r < 0) return total > 0 ? total : r;
        if (src) { msg->msg_namelen = (uint32_t)addrlen; src = NULL; }
        total += r;
        if ((size_t)r < msg->msg_iov[i].iov_len) break;
    }
    return total;
}

static int inet_getsockname(socket_t *sock, struct sockaddr *addr, int *addrlen) {
    if (!addr || !addrlen || *addrlen < (int)sizeof(struct sockaddr_in)) return -22;
    inet_sock_t *isk = sock->sk;
    if (!isk) return -22;
    if (isk->tcp) fill_sin((struct sockaddr_in *)addr, isk->tcp->local_ip ? isk->tcp->local_ip : ipv4_get_config()->address, isk->tcp->local_port);
    else if (isk->raw) fill_sin((struct sockaddr_in *)addr, isk->raw->local_ip ? isk->raw->local_ip : ipv4_get_config()->address, 0);
    else if (isk->udp) fill_sin((struct sockaddr_in *)addr, isk->udp->local_ip ? isk->udp->local_ip : ipv4_get_config()->address, isk->udp->local_port);
    else return -22;
    *addrlen = sizeof(struct sockaddr_in);
    return 0;
}

static int inet_getpeername(socket_t *sock, struct sockaddr *addr, int *addrlen) {
    if (!addr || !addrlen || *addrlen < (int)sizeof(struct sockaddr_in)) return -22;
    inet_sock_t *isk = sock->sk;
    if (!isk) return -107;
    if (isk->tcp) {
        if (!tcp_has_connected_peer(isk->tcp->state) || !isk->tcp->remote_port)
            return -107; /* ENOTCONN */
        fill_sin((struct sockaddr_in *)addr, isk->tcp->remote_ip,
                 isk->tcp->remote_port);
    }
    else if (isk->raw && isk->raw->connected) fill_sin((struct sockaddr_in *)addr, isk->raw->remote_ip, 0);
    else if (isk->udp && isk->udp->connected) fill_sin((struct sockaddr_in *)addr, isk->udp->remote_ip, isk->udp->remote_port);
    else return -107;
    *addrlen = sizeof(struct sockaddr_in);
    return 0;
}

static int inet_opt_put_int(void *optval, int *optlen, int klen, int val) {
    if (klen < (int)sizeof(int))
        return -22;
    int out_len = (int)sizeof(int);
    if (!is_user_range(optval, sizeof(int)) ||
        copy_to_user(optval, &val, sizeof(int)) ||
        copy_to_user(optlen, &out_len, sizeof(int)))
        return -14;
    return 0;
}

static int inet_getsockopt(socket_t *sock, int level, int optname,
                            void *optval, int *optlen) {
    inet_sock_t *isk = sock->sk;
    if (!isk || !optlen) return -22;
    int klen = 0;
    if (!is_user_range(optlen, sizeof(int)) ||
        copy_from_user(&klen, optlen, sizeof(int)))
        return -14;
    if (level == SOL_SOCKET) {
        if (optname == SO_LINGER) {
            if (klen < 0) return -22;
            int linger[2] = {isk->linger_seconds >= 0,
                            isk->linger_seconds >= 0 ? isk->linger_seconds : 0};
            int length = klen < (int)sizeof(linger) ? klen : (int)sizeof(linger);
            if ((length > 0 && (!is_user_range(optval, (size_t)length) ||
                                copy_to_user(optval, linger, (size_t)length))) ||
                copy_to_user(optlen, &length, sizeof(int)))
                return -14;
            return 0;
        }
        if (optname == SO_ERROR && klen >= (int)sizeof(int)) {
            int err = 0;
            if (isk->tcp) { err = isk->tcp->error; isk->tcp->error = 0; }
            return inet_opt_put_int(optval, optlen, klen, err);
        }
        if (optname == SO_RCVTIMEO && klen >= (int)sizeof(int)) {
            return inet_opt_put_int(optval, optlen, klen,
                                    isk->udp ? isk->udp->rcvtimeo_ms : isk->rcvtimeo_ms);
        }
        if (optname == SO_SNDTIMEO && klen >= (int)sizeof(int)) {
            return inet_opt_put_int(optval, optlen, klen,
                                    isk->udp ? isk->udp->sndtimeo_ms : isk->sndtimeo_ms);
        }
        if (optname == SO_KEEPALIVE && klen >= (int)sizeof(int)) {
            return inet_opt_put_int(optval, optlen, klen, isk->tcp_keepalive ? 1 : 0);
        }
        if (optname == SO_ACCEPTCONN && klen >= (int)sizeof(int)) {
            return inet_opt_put_int(optval, optlen, klen,
                                    (isk->tcp && isk->tcp->state == TCP_LISTEN) ? 1 : 0);
        }
    }
    if (level == SOL_IP || level == IPPROTO_IP) {
        if (optname == 14 /* IP_MTU */ && klen >= (int)sizeof(int)) {
            return inet_opt_put_int(optval, optlen, klen, 1500);
        }
    }
    if (level == SOL_TCP || level == IPPROTO_TCP) {
        if (optname == TCP_NODELAY && klen >= (int)sizeof(int)) {
            return inet_opt_put_int(optval, optlen, klen, isk->tcp_nodelay ? 1 : 0);
        }
        if (optname == TCP_MAXSEG && klen >= (int)sizeof(int)) {
            return inet_opt_put_int(optval, optlen, klen,
                                    isk->tcp && isk->tcp->mss ? isk->tcp->mss : TCP_MAX_MSS);
        }
        if (optname == TCP_KEEPIDLE && klen >= (int)sizeof(int)) {
            return inet_opt_put_int(optval, optlen, klen, isk->tcp_keepidle_s);
        }
        if (optname == TCP_KEEPINTVL && klen >= (int)sizeof(int)) {
            return inet_opt_put_int(optval, optlen, klen, isk->tcp_keepintvl_s);
        }
        if (optname == TCP_KEEPCNT && klen >= (int)sizeof(int)) {
            return inet_opt_put_int(optval, optlen, klen, isk->tcp_keepcnt);
        }
    }
    /* Unknown option — return ENOPROTOOPT */
    return -92;
}

static int inet_timeval_ms(const void *optval, int optlen) {
    if (optlen >= (int)(2 * sizeof(int64_t))) {
        int64_t tv[2];
        if (!is_user_range(optval, sizeof(tv)) ||
            copy_from_user(tv, optval, sizeof(tv)))
            return -14;
        int64_t ms = tv[0] * 1000 + tv[1] / 1000;
        if (ms < 0) ms = 0;
        if (ms > 3600000) ms = 3600000;
        return (int)ms;
    }
    if (optlen >= (int)sizeof(int)) {
        int v = 0;
        if (!is_user_range(optval, sizeof(v)) ||
            copy_from_user(&v, optval, sizeof(v)))
            return -14;
        return v < 0 ? 0 : v;
    }
    return 0;
}

static int inet_setsockopt(socket_t *sock, int level, int optname,
                            const void *optval, int optlen) {
    inet_sock_t *isk = sock->sk;
    if (!isk || !optval) return -22;

    if (level == SOL_SOCKET && optlen >= (int)sizeof(int)) {
        int v = 0;
        if (!is_user_range(optval, sizeof(v)) ||
            copy_from_user(&v, optval, sizeof(v)))
            return -14;

        if (optname == SO_RCVBUF || optname == SO_RCVBUFFORCE) {
            if (isk->tcp) tcp_set_rcvbuf(isk->tcp, v < 0 ? 0 : (size_t)v);
            if (isk->udp) udp_set_rcvbuf(isk->udp, v < 0 ? 0 : (size_t)v);
            return 0;
        }
        if (optname == SO_SNDBUF || optname == SO_SNDBUFFORCE) {
            if (isk->tcp) tcp_set_sndbuf(isk->tcp, v < 0 ? 0 : (size_t)v);
            return 0;
        }
        if (optname == SO_KEEPALIVE) {
            isk->tcp_keepalive = v != 0;
            if (isk->tcp)
                tcp_set_keepalive(isk->tcp, isk->tcp_keepalive,
                                  isk->tcp_keepidle_s, isk->tcp_keepintvl_s,
                                  isk->tcp_keepcnt);
            return 0;
        }
        if (optname == SO_REUSEADDR) {
            sock->reuseaddr = v;
            if (isk->tcp) tcp_set_reuseaddr(isk->tcp, v != 0);
            return 0;
        }
        if (optname == SO_RCVTIMEO) {
            int ms = inet_timeval_ms(optval, optlen);
            if (ms < 0) return ms;
            isk->rcvtimeo_ms = ms;
            if (isk->udp) isk->udp->rcvtimeo_ms = ms;
            return 0;
        }
        if (optname == SO_SNDTIMEO) {
            int ms = inet_timeval_ms(optval, optlen);
            if (ms < 0) return ms;
            isk->sndtimeo_ms = ms;
            if (isk->udp) isk->udp->sndtimeo_ms = ms;
            return 0;
        }
        if (optname == SO_LINGER && optlen >= (int)(2 * sizeof(int))) {
            int lv[2];
            if (!is_user_range(optval, sizeof(lv)) ||
                copy_from_user(lv, optval, sizeof(lv)))
                return -14;
            if (!lv[0]) isk->linger_seconds = -1;
            else if (lv[1] <= 0) isk->linger_seconds = 0;
            else isk->linger_seconds = lv[1] > 3600 ? 3600 : lv[1];
            if (isk->tcp) tcp_set_linger(isk->tcp, isk->linger_seconds);
            return 0;
        }
        if (optname == SO_BROADCAST) return 0;
    }

    if ((level == SOL_IP || level == IPPROTO_IP) && optname == 1 /* IP_TOS */
        && optlen >= (int)sizeof(int)) {
        int tos = 0;
        if (!is_user_range(optval, sizeof(tos)) ||
            copy_from_user(&tos, optval, sizeof(tos)))
            return -14;
        if (isk->udp)
            udp_set_tos(isk->udp, tos);
        return 0;
    }

    if ((level == SOL_TCP || level == IPPROTO_TCP) && isk->tcp) {
        if (optlen < (int)sizeof(int)) return -22;
        int v = 0;
        if (!is_user_range(optval, sizeof(v)) ||
            copy_from_user(&v, optval, sizeof(v)))
            return -14;
        switch (optname) {
        case TCP_NODELAY:
            isk->tcp_nodelay = v != 0;
            tcp_set_nodelay(isk->tcp, v != 0);
            return 0;
        case TCP_MAXSEG:
            tcp_set_mss(isk->tcp, (uint16_t)v);
            return 0;
        case TCP_KEEPIDLE:
            isk->tcp_keepidle_s = v;
            tcp_set_keepalive(isk->tcp, isk->tcp_keepalive,
                              isk->tcp_keepidle_s, isk->tcp_keepintvl_s,
                              isk->tcp_keepcnt);
            return 0;
        case TCP_KEEPINTVL:
            isk->tcp_keepintvl_s = v;
            tcp_set_keepalive(isk->tcp, isk->tcp_keepalive,
                              isk->tcp_keepidle_s, isk->tcp_keepintvl_s,
                              isk->tcp_keepcnt);
            return 0;
        case TCP_KEEPCNT:
            isk->tcp_keepcnt = v;
            tcp_set_keepalive(isk->tcp, isk->tcp_keepalive,
                              isk->tcp_keepidle_s, isk->tcp_keepintvl_s,
                              isk->tcp_keepcnt);
            return 0;
        default:
            return 0;
        }
    }

    if (level == IPPROTO_UDP) return 0;
    return 0;
}

static int inet_shutdown(socket_t *sock, int how) {
    inet_sock_t *isk = sock->sk;
    if (!isk) return -107; /* ENOTCONN */
    if (isk->tcp) {
        if ((how == SHUT_RD || how == SHUT_RDWR) && !isk->shut_rd)
            isk->shut_rd = true;
        if ((how == SHUT_WR || how == SHUT_RDWR) && !isk->shut_wr) {
            isk->shut_wr = true;
            tcp_close(isk->tcp);
        }
    }
    if (sock->wait_queue)
        wait_queue_wake_all((wait_queue_t *)sock->wait_queue);
    return 0;
}

static int inet_poll(socket_t *sock, int events) {
    inet_sock_t *isk = sock->sk;
    if (!isk) return POLLNVAL;
    if (isk->tcp) {
        /* Keep vfs_node in sync so wake() can notify epoll */
        inet_sync_node(sock, isk);
        int r = 0;
        switch (isk->tcp->state) {
        case TCP_LISTEN:
            /* Readable when there's a connection to accept */
            if ((events & POLLIN) && tcp_accept_pending(isk->tcp))
                r |= POLLIN;
            break;
        case TCP_SYN_SENT:
        case TCP_SYN_RECEIVED:
            /* Don't drive the timer here — let the net worker process the
             * incoming SYN+ACK without lock contention. Report nothing until
             * the state transitions, or POLLERR|POLLOUT on connect failure. */
            if (isk->tcp->error) {
                r |= POLLERR;
                if (events & POLLOUT) r |= POLLOUT;
            }
            break;
        case TCP_ESTABLISHED:
        case TCP_CLOSE_WAIT:
            if ((events & POLLIN)  && tcp_readable(isk->tcp)) r |= POLLIN;
            if ((events & POLLOUT) && tcp_writable(isk->tcp))  r |= POLLOUT;
            if (isk->tcp->error) r |= POLLERR;
            /* CLOSE_WAIT means peer sent FIN — signal RDHUP and POLLIN (EOF) */
            if (isk->tcp->state == TCP_CLOSE_WAIT)
                r |= EPOLLRDHUP | POLLIN;
            break;
        case TCP_RESET:
            r |= POLLERR | POLLHUP;
            if (events & POLLIN)  r |= POLLIN;
            if (events & POLLOUT) r |= POLLOUT;
            break;
        case TCP_FIN_WAIT_1:
        case TCP_FIN_WAIT_2:
            /* shutdown(SHUT_WR) closes only the write direction.  The peer
             * may still send data and its FIN, so recv() must not report
             * readable while the receive queue is empty: a nonblocking read
             * returns EAGAIN, and level-triggered pollers would spin. */
            if ((events & POLLIN) && tcp_readable(isk->tcp)) r |= POLLIN;
            if (isk->tcp->error) r |= POLLERR;
            break;
        case TCP_LAST_ACK:
        case TCP_TIME_WAIT:
        case TCP_CLOSED:
            /* Peer FIN has arrived (LAST_ACK/TIME_WAIT) or the TCB has been
             * closed/timed out.  Pending data stays readable; otherwise the
             * next recv() returns EOF or the connection error. */
            if ((events & POLLIN) && tcp_readable(isk->tcp)) r |= POLLIN;
            r |= POLLHUP;
            if (isk->tcp->error) {
                r |= POLLERR;
                if (events & POLLOUT) r |= POLLOUT;
            }
            break;
        default:
            break;
        }
        return r;
    }
    if (isk->raw) {
        isk->raw->node = sock->node;
        return (((events & POLLIN) && raw_icmp_readable(isk->raw)) ? POLLIN : 0)
               | (events & POLLOUT);
    }
    if (!isk->udp) return POLLNVAL;
    isk->udp->vfs_node = sock->node;
    int revents = 0;
    if ((events & POLLIN) && isk->udp->q_head != isk->udp->q_tail)
        revents |= POLLIN;
    if (events & POLLOUT) revents |= POLLOUT;
    return revents;
}

static int inet_ioctl(socket_t *sock, uint32_t request, uint64_t arg) {
    if (request != 0x541B) /* FIONREAD / TIOCINQ */
        return -25;
    if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(int)))
        return -14;

    inet_sock_t *isk = sock ? (inet_sock_t *)sock->sk : NULL;
    if (!isk)
        return -9;

    size_t available = 0;
    if (isk->tcp) {
        available = tcp_rx_available(isk->tcp);
    } else if (isk->udp) {
        spinlock_acquire(&isk->udp->lock);
        if (isk->udp->q_tail != isk->udp->q_head && isk->udp->rx_depth) {
            struct udp_rxdesc *next =
                &isk->udp->rx_desc[isk->udp->q_tail % isk->udp->rx_depth];
            available = next->len;
        }
        spinlock_release(&isk->udp->lock);
    } else if (isk->raw) {
        available = raw_icmp_available(isk->raw);
    }

    *(int *)arg = available > 0x7fffffffU ? 0x7fffffff : (int)available;
    return 0;
}

static sock_ops_t inet_udp_ops = {
    .bind        = inet_bind,
    .connect     = inet_connect,
    .listen      = inet_listen,
    .accept      = inet_accept,
    .send        = inet_send,
    .recv        = inet_recv,
    .sendto      = inet_sendto,
    .recvfrom    = inet_recvfrom,
    .sendmsg     = inet_sendmsg,
    .recvmsg     = inet_recvmsg,
    .getsockopt  = inet_getsockopt,
    .setsockopt  = inet_setsockopt,
    .shutdown    = inet_shutdown,
    .poll        = inet_poll,
    .ioctl       = inet_ioctl,
    .getsockname = inet_getsockname,
    .getpeername = inet_getpeername,
    .destroy     = inet_destroy,
};

static int inet_family_create(socket_t *sock, int protocol) {
    sock->ops = &inet_udp_ops;
    return inet_create(sock, protocol);
}

static net_family_t inet_family = {
    .family = AF_INET,
    .create = inet_family_create,
    .next   = NULL,
};

void inet_diag_describe(socket_t *sock, char *out, size_t outsz) {
  if (!sock || !sock->sk || !out || outsz < 2)
    return;
  inet_sock_t *isk = (inet_sock_t *)sock->sk;

  if (isk->tcp) {
    struct tcp_tcb *t = isk->tcp;
    snprintf(out, outsz,
             " inet:tcp st=%d pc=%d err=%d rx=%lu tx=%lu list=%d",
             t->state, t->peer_closed ? 1 : 0, t->error,
             (unsigned long)(t->rx_head - t->rx_tail),
             (unsigned long)(t->tx_head - t->snd_una),
             t->state == TCP_LISTEN ? 1 : 0);
  } else if (isk->udp) {
    struct udp_socket *u = isk->udp;
    snprintf(out, outsz, " inet:udp used=%d q=%lu depth=%lu conn=%d",
             u->used ? 1 : 0,
             (unsigned long)(u->q_head - u->q_tail),
             (unsigned long)u->rx_depth, u->connected ? 1 : 0);
  } else if (isk->raw) {
    snprintf(out, outsz, " inet:raw readable=%d",
             raw_icmp_readable(isk->raw) ? 1 : 0);
  } else {
    snprintf(out, outsz, " inet:none");
  }
}

void af_inet_init(void) {
    raw_icmp_init();
    sock_register_family(&inet_family);
    ipv4_set_udp_handler(udp_deliver);
    ipv4_set_icmp_handler(raw_icmp_deliver);
    ipv4_set_tcp_handler(tcp_input_ipv4);
    kprintf("%s", ("[OK] AF_INET registered (UDP, TCP, and raw ICMP)\n"));
}
