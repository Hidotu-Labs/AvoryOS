/* Shared by af_inet.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SOCKET_INET_AF_INET_INTERNAL_H
#define SRC_SOCKET_INET_AF_INET_INTERNAL_H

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

int inet_create(socket_t *sock, int protocol);
void inet_destroy(socket_t *sock);
int inet_bind(socket_t *sock, struct sockaddr *addr, int addrlen);
int inet_connect(socket_t *sock, struct sockaddr *addr, int addrlen);
int inet_listen(socket_t *sock, int backlog);
int inet_accept(socket_t *sock, socket_t **out);
ssize_t inet_sendto(socket_t *sock, const void *buf, size_t len,
                            int flags, struct sockaddr *dest, int addrlen);
ssize_t inet_send(socket_t *sock, const void *buf, size_t len, int flags);
ssize_t inet_recvfrom(socket_t *sock, void *buf, size_t len, int flags,
                              struct sockaddr *src, int *addrlen);
static inline void fill_sin(struct sockaddr_in *out, uint32_t ip, uint16_t port) {
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    uint8_t *pb = (uint8_t *)&out->sin_port;
    pb[0]=(uint8_t)(port>>8); pb[1]=(uint8_t)port;
    uint8_t *ab = (uint8_t *)&out->sin_addr;
    ab[0]=(uint8_t)(ip>>24); ab[1]=(uint8_t)(ip>>16);
    ab[2]=(uint8_t)(ip>>8);  ab[3]=(uint8_t)ip;
}

static inline void inet_sync_node(socket_t *sock, inet_sock_t *isk) {
    if (sock && sock->node && isk) {
        if (isk->udp) isk->udp->vfs_node = sock->node;
        if (isk->tcp && isk->tcp->vfs_node != sock->node)
            tcp_attach_socket(isk->tcp, sock->wait_queue, sock->node);
    }
}

#endif
