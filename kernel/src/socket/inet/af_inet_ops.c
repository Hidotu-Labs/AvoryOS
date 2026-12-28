#include "af_inet_internal.h"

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

    if (isk->udp)
        return socket_datagram_sendmsg(sock, msg, flags, UDP_PAYLOAD_MAX);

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
        uint8_t *buffer = kmalloc_fallback(capacity);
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

    if (isk->udp)
        return socket_datagram_recvmsg(sock, msg, flags, UDP_PAYLOAD_MAX);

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
            else if (isk->udp) err = udp_take_error(isk->udp);
            return inet_opt_put_int(optval, optlen, klen, err);
        }
        if (optname == SO_RCVTIMEO) {
            return socket_timeval_put(optval, optlen, klen,
                                      isk->udp ? isk->udp->rcvtimeo_ms : isk->rcvtimeo_ms);
        }
        if (optname == SO_SNDTIMEO) {
            return socket_timeval_put(optval, optlen, klen,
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
        if (optname == 10 /* IP_MTU_DISCOVER */ && isk->udp)
            return inet_opt_put_int(optval, optlen, klen,
                                    isk->udp->dont_fragment ? 2 : 1);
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
            int ms = socket_timeval_get(optval, optlen);
            if (ms < 0) return ms;
            isk->rcvtimeo_ms = ms;
            if (isk->udp) isk->udp->rcvtimeo_ms = ms;
            return 0;
        }
        if (optname == SO_SNDTIMEO) {
            int ms = socket_timeval_get(optval, optlen);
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

    if ((level == SOL_IP || level == IPPROTO_IP) &&
        optname == 10 /* IP_MTU_DISCOVER */ && isk->udp &&
        optlen >= (int)sizeof(int)) {
        int mode = 0;
        if (!is_user_range(optval, sizeof(mode)) ||
            copy_from_user(&mode, optval, sizeof(mode)))
            return -14;
        if (mode < 0 || mode > 5) return -22;
        isk->udp->dont_fragment = mode == 2 || mode == 3; /* DO, PROBE */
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
    if (isk->udp->error) revents |= POLLERR | (events & POLLIN);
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
