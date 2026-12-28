#include "tcp_internal.h"

static bool port_bit_test(uint16_t port)
{
    if (port < TCP_PORT_MIN || port > TCP_PORT_MAX)
        return false;
    uint32_t i = port_index(port);
    return (port_bitmap[i / 32] & (1u << (i % 32))) != 0;
}

static uint16_t alloc_ephemeral_locked(void)
{
    for (uint32_t n = 0; n < TCP_PORT_COUNT; n++) {
        uint16_t candidate = next_ephemeral;
        next_ephemeral = candidate == TCP_PORT_MAX
                             ? TCP_PORT_MIN
                             : (uint16_t)(candidate + 1);
        if (!port_bit_test(candidate)) {
            port_bit_set(candidate);
            return candidate;
        }
    }
    return 0;
}

static bool bind_conflict_locked(struct tcp_tcb *t, uint16_t port,
                                 uint8_t family, const void *address)
{
    for (struct tcp_tcb *o = active_list; o; o = o->list_next)
        if (o != t && o->used && o->local_port == port &&
            bind_overlaps(o, family, address, t->ipv6_dualstack))
            return true;
    return false;
}

/* True when every TCB holding this port is a dying one (TIME_WAIT etc). */
static bool port_reusable_locked(uint16_t port)
{
    for (struct tcp_tcb *o = active_list; o; o = o->list_next) {
        if (!o->used || o->local_port != port)
            continue;
        if (o->state == TCP_TIME_WAIT || o->state == TCP_CLOSED ||
            o->state == TCP_RESET)
            continue;
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Segment emission                                                    */
/* ------------------------------------------------------------------ */

int emit_at_mode(struct tcp_tcb *t, uint32_t seq, bool use_snd_nxt,
                        uint8_t flags, const void *data, size_t len)
{
    uint8_t segment[1514];
    size_t hdr_len = 20;
    bool is_syn = (flags & SYN) != 0;

    if (!t || len > TCP_MAX_MSS)
        return -90;

    if (is_syn)
        hdr_len = 28; /* MSS + NOP + Window Scale */

    memset(segment, 0, hdr_len + len);

    /* Snapshot header and receive-window fields under the TCP lock so
     * concurrent rx_buffer resize or RX updates cannot tear the window. */
    spinlock_acquire(&tcp_lock);
    if (!t->used) {
        spinlock_release(&tcp_lock);
        return -107;
    }
    uint32_t tx_seq = use_snd_nxt ? t->snd_nxt : seq;
    uint32_t ack_num = t->rcv_nxt;
    uint16_t local_port = t->local_port;
    uint16_t remote_port = t->remote_port;
    uint16_t mss = t->mss;
    uint8_t wscale = t->rcv_wscale;
    uint8_t af = t->address_family;
    uint32_t lip4 = t->local_ip;
    uint32_t rip4 = t->remote_ip;
    uint8_t lip6[16], rip6[16];
    if (af == 6) {
        memcpy(lip6, t->local_ip6, 16);
        memcpy(rip6, t->remote_ip6, 16);
    }
    size_t used = t->rx_head - t->rx_tail;
    size_t space = used < t->rx_capacity ? (t->rx_capacity - used) : 0;
    spinlock_release(&tcp_lock);

    p16(segment,      local_port);
    p16(segment + 2,  remote_port);
    p32(segment + 4,  tx_seq);
    p32(segment + 8,  ack_num);

    segment[12] = (uint8_t)((hdr_len / 4) << 4);
    segment[13] = flags;

    if (!is_syn)
        space >>= wscale;
    if (space > 65535)
        space = 65535;
    p16(segment + 14, (uint16_t)space);

    if (is_syn) {
        segment[20] = 0x02; /* MSS */
        segment[21] = 0x04;
        segment[22] = (uint8_t)(mss >> 8);
        segment[23] = (uint8_t)(mss & 0xff);
        segment[24] = 0x01; /* NOP */
        segment[25] = 0x03; /* Window Scale */
        segment[26] = 0x03;
        segment[27] = wscale;
    }

    if (len && data)
        memcpy(segment + hdr_len, data, len);

    if (af == 6) {
        p16(segment + 16, tcp_csum6(lip6, rip6, segment, hdr_len + len));
        return ipv6_send_raw(rip6, 6, segment, hdr_len + len);
    }
    p16(segment + 16, tcp_csum(lip4, rip4, segment, hdr_len + len));
    if (ipv4_is_loopback(rip4))
        return ipv4_send_loopback(lip4, rip4, 6, segment, hdr_len + len);
    return ipv4_send_raw(rip4, 6, segment, hdr_len + len);
}

/* ------------------------------------------------------------------ */
/* Transmit engine                                                     */
/* ------------------------------------------------------------------ */

static uint32_t send_window_locked(const struct tcp_tcb *t)
{
    uint32_t w = t->snd_wnd;
    if (t->cwnd && t->cwnd < w)
        w = t->cwnd;
    return w;
}

void ring_copy_out(const struct tcp_tcb *t, uint32_t seq, void *dst,
                          size_t len)
{
    size_t off = seq % t->tx_capacity;
    size_t first = t->tx_capacity - off;
    if (len <= first) {
        memcpy(dst, t->tx_buffer + off, len);
    } else {
        memcpy(dst, t->tx_buffer + off, first);
        memcpy((uint8_t *)dst + first, t->tx_buffer, len - first);
    }
}

void tcp_output(struct tcp_tcb *t)
{
    for (;;) {
        uint8_t segbuf[TCP_MAX_MSS];
        uint32_t seq;
        size_t len;
        uint64_t now;

        spinlock_acquire(&tcp_lock);
        if (!t->used || !t->tx_buffer || t->error ||
            (t->state != TCP_ESTABLISHED && t->state != TCP_CLOSE_WAIT)) {
            spinlock_release(&tcp_lock);
            return;
        }
        now = lapic_timer_get_ticks();

        bool data_avail = seq_lt(t->snd_nxt, t->tx_head);
        uint32_t window = send_window_locked(t);
        uint32_t win_end = t->snd_una + window;
        bool win_open = data_avail && seq_lt(t->snd_nxt, win_end);

        if (!win_open) {
            if (data_avail && window == 0 && !t->persist_deadline)
                t->persist_deadline = now + t->rto_ms;

            if (!data_avail && t->fin_pending && !t->fin_sent &&
                t->snd_nxt == t->tx_head) {
                t->fin_pending = false;
                t->fin_sent = true;
                if (t->state == TCP_CLOSE_WAIT) {
                    t->state = TCP_LAST_ACK;
                    tcp_wake(t); /* both directions closed: hang-up */
                } else {
                    t->state = TCP_FIN_WAIT_1;
                }
                seq = t->snd_nxt;
                t->snd_nxt += 1;
                t->deadline = now + t->rto_ms;
                tcp_timer_refresh_locked(t);
                spinlock_release(&tcp_lock);
                emit_at(t, seq, FIN | ACK, NULL, 0);
                return;
            }
            tcp_timer_refresh_locked(t);
            spinlock_release(&tcp_lock);
            return;
        }

        /* Nagle: hold a small tail segment while earlier data is unacked. */
        bool unacked = seq_gt(t->snd_nxt, t->snd_una);
        if (!t->nodelay && unacked) {
            size_t unsent = t->tx_head - t->snd_nxt;
            size_t flight = t->snd_nxt - t->snd_una;
            if (unsent < t->mss && flight + unsent < t->mss) {
                spinlock_release(&tcp_lock);
                return;
            }
        }

        uint32_t avail = win_end - t->snd_nxt;
        len = t->mss;
        if ((uint32_t)len > avail)
            len = avail;
        if ((uint32_t)len > t->tx_head - t->snd_nxt)
            len = t->tx_head - t->snd_nxt;
        if (!len) {
            spinlock_release(&tcp_lock);
            return;
        }

        seq = t->snd_nxt;
        ring_copy_out(t, seq, segbuf, len);
        t->snd_nxt += (uint32_t)len;
        if (!t->rtt_pending) {
            t->rtt_pending = true;
            t->rtt_seq = seq;
            t->rtt_start = now;
        }
        t->retransmit = false;
        t->last_activity = now;
        t->bytes_sent += len;
        t->persist_deadline = 0;
        if (!t->deadline)
            t->deadline = now + t->rto_ms;
        tcp_timer_refresh_locked(t);
        spinlock_release(&tcp_lock);

        emit_at(t, seq, ACK | PSH, segbuf, len);
    }
}

/* ------------------------------------------------------------------ */
/* Bind / connect                                                      */
/* ------------------------------------------------------------------ */

int tcp_bind(struct tcp_tcb *t, uint32_t ip, uint16_t port)
{
    if (!t)
        return -22;

    spinlock_acquire(&tcp_lock);
    if (!t->used || t->local_port) {
        spinlock_release(&tcp_lock);
        return -22;
    }

    if (!port) {
        port = alloc_ephemeral_locked();
        if (!port) {
            spinlock_release(&tcp_lock);
            return -98;
        }
        t->port_owned = true;
    } else if (bind_conflict_locked(t, port, 4, &ip)) {
        if (!t->reuseaddr || !port_reusable_locked(port)) {
            spinlock_release(&tcp_lock);
            return -98;
        }
        for (struct tcp_tcb *o = active_list; o; o = o->list_next)
            if (o != t && o->port_owned && o->local_port == port)
                o->port_owned = false;
        t->port_owned = true;
    } else {
        port_bit_set(port);
        t->port_owned = true;
    }

    t->address_family = 4;
    t->local_ip = ip;
    t->local_port = port;
    hash_insert_locked(t);
    spinlock_release(&tcp_lock);
    return 0;
}

int tcp_bind6(struct tcp_tcb *t, const uint8_t ip[16], uint16_t port)
{
    if (!t || !ip)
        return -22;

    spinlock_acquire(&tcp_lock);
    if (!t->used || t->local_port) {
        spinlock_release(&tcp_lock);
        return -22;
    }

    if (!port) {
        port = alloc_ephemeral_locked();
        if (!port) {
            spinlock_release(&tcp_lock);
            return -98;
        }
        t->port_owned = true;
    } else if (bind_conflict_locked(t, port, 6, ip)) {
        if (!t->reuseaddr || !port_reusable_locked(port)) {
            spinlock_release(&tcp_lock);
            return -98;
        }
        for (struct tcp_tcb *o = active_list; o; o = o->list_next)
            if (o != t && o->port_owned && o->local_port == port)
                o->port_owned = false;
        t->port_owned = true;
    } else {
        port_bit_set(port);
        t->port_owned = true;
    }

    t->address_family = 6;
    memcpy(t->local_ip6, ip, 16);
    t->local_port = port;
    hash_insert_locked(t);
    spinlock_release(&tcp_lock);
    return 0;
}

int tcp_active_open(struct tcp_tcb *t, uint32_t ip, uint16_t port)
{
    if (!t || !ip || !port)
        return -22;

    const struct ipv4_config *cfg = ipv4_get_config();
    bool loopback = ipv4_is_loopback(ip);
    if (!loopback && (!cfg || !cfg->address))
        return -101;

    spinlock_acquire(&tcp_lock);
    if (!t->used) {
        spinlock_release(&tcp_lock);
        return -22;
    }

    t->address_family = 4;
    if (loopback) {
        if (t->local_ip && !ipv4_is_loopback(t->local_ip)) {
            spinlock_release(&tcp_lock);
            return -101;
        }
        if (!t->local_ip)
            t->local_ip = IPV4_ADDR(127, 0, 0, 1);
    } else {
        if (ipv4_is_loopback(t->local_ip)) {
            spinlock_release(&tcp_lock);
            return -101;
        }
        t->local_ip = cfg->address;
    }
    t->remote_ip = ip;
    t->remote_port = port;

    if (!t->local_port) {
        t->local_port = alloc_ephemeral_locked();
        if (!t->local_port) {
            spinlock_release(&tcp_lock);
            return -98;
        }
        t->port_owned = true;
        hash_insert_locked(t);
    }

    t->snd_una = new_iss();
    t->snd_nxt = t->snd_una + 1;
    t->tx_head = t->snd_nxt; /* ring invariant: no unsent/queued bytes yet */
    t->snd_wl1 = 0;
    t->snd_wl2 = 0;
    t->snd_wnd = 0;
    t->cwnd = 0;
    t->ssthresh = 0;
    t->in_recovery = false;
    t->dup_ack_count = 0;
    t->retries = 0;
    t->rtt_pending = false;
    t->persist_deadline = 0;
    t->fin_pending = false;
    t->fin_sent = false;
    t->peer_closed = false;
    t->state = TCP_SYN_SENT;
    t->reap = false;
    t->error = 0;
    t->deadline = lapic_timer_get_ticks() + t->rto_ms;
    t->last_activity = lapic_timer_get_ticks();
    tcp_timer_refresh_locked(t);
    uint32_t seq = t->snd_una;
    spinlock_release(&tcp_lock);

    return emit_at(t, seq, SYN, NULL, 0);
}

int tcp_active_open6(struct tcp_tcb *t, const uint8_t ip[16], uint16_t port)
{
    if (!t || !ip || !port)
        return -22;

    const struct ipv6_config *cfg = ipv6_get_config();
    static const uint8_t lo6[16] = {[15] = 1};
    bool loopback = !memcmp(ip, lo6, 16);
    bool link = ip[0] == 0xfe && (ip[1] & 0xc0) == 0x80;
    bool dest_global = (ip[0] & 0xe0) == 0x20;
    bool cfg_global = cfg->global_valid && ((cfg->global[0] & 0xe0) == 0x20);
    if (!link && !loopback && (!cfg->global_valid || (dest_global && !cfg_global)))
        return -101;

    spinlock_acquire(&tcp_lock);
    if (!t->used) {
        spinlock_release(&tcp_lock);
        return -22;
    }

    t->address_family = 6;
    memcpy(t->local_ip6,
           loopback ? lo6 : link ? cfg->link_local : cfg->global, 16);
    if (loopback)
        t->mss = TCP_LOOPBACK6_MSS;
    memcpy(t->remote_ip6, ip, 16);
    t->remote_port = port;

    if (!t->local_port) {
        t->local_port = alloc_ephemeral_locked();
        if (!t->local_port) {
            spinlock_release(&tcp_lock);
            return -98;
        }
        t->port_owned = true;
        hash_insert_locked(t);
    }

    t->snd_una = new_iss();
    t->snd_nxt = t->snd_una + 1;
    t->tx_head = t->snd_nxt; /* ring invariant: no unsent/queued bytes yet */
    t->snd_wl1 = 0;
    t->snd_wl2 = 0;
    t->snd_wnd = 0;
    t->cwnd = 0;
    t->ssthresh = 0;
    t->in_recovery = false;
    t->dup_ack_count = 0;
    t->retries = 0;
    t->rtt_pending = false;
    t->persist_deadline = 0;
    t->fin_pending = false;
    t->fin_sent = false;
    t->peer_closed = false;
    t->state = TCP_SYN_SENT;
    t->reap = false;
    t->error = 0;
    t->deadline = lapic_timer_get_ticks() + t->rto_ms;
    t->last_activity = lapic_timer_get_ticks();
    tcp_timer_refresh_locked(t);
    uint32_t seq = t->snd_una;
    spinlock_release(&tcp_lock);

    return emit_at(t, seq, SYN, NULL, 0);
}

/* ------------------------------------------------------------------ */
/* Listen / accept                                                     */
/* ------------------------------------------------------------------ */

int tcp_listen(struct tcp_tcb *t, int backlog)
{
    if (!t)
        return -22;

    if (!t->local_port) {
        int r = tcp_bind(t, 0, 0);
        if (r < 0)
            return r;
    }

    if (backlog < 1)
        backlog = 1;
    if (backlog > TCP_MAX_ACCEPT_BACKLOG)
        backlog = TCP_MAX_ACCEPT_BACKLOG;

    struct tcp_tcb **queue = kmalloc(sizeof(struct tcp_tcb *) * (size_t)backlog);
    if (!queue)
        return -105;

    spinlock_acquire(&tcp_lock);
    kfree(t->accept_queue);
    t->accept_queue = queue;
    t->accept_cap = (size_t)backlog;
    t->accept_head = t->accept_tail = 0;
    t->backlog = backlog;
    t->syn_backlog = 0;
    t->state = TCP_LISTEN;
    tcp_timer_refresh_locked(t);
    spinlock_release(&tcp_lock);
    return 0;
}

struct tcp_tcb *tcp_accept(struct tcp_tcb *t, bool nonblock, uint64_t deadline,
                           int *err)
{
    *err = -22;
    if (!t)
        return NULL;

    for (;;) {
        spinlock_acquire(&tcp_lock);
        if (!t->used || t->state != TCP_LISTEN) {
            spinlock_release(&tcp_lock);
            return NULL;
        }
        if (t->accept_head != t->accept_tail) {
            struct tcp_tcb *child =
                t->accept_queue[t->accept_tail % t->accept_cap];
            t->accept_tail++;
            child->listener = NULL;
            spinlock_release(&tcp_lock);
            return child;
        }
        if (nonblock || tcp_wait_expired(deadline)) {
            spinlock_release(&tcp_lock);
            *err = -11;
            return NULL;
        }

        struct thread *cur = sched_get_current();

        if (thread_has_pending_signal(cur)) {
            spinlock_release(&tcp_lock);
            *err = -4;
            return NULL;
        }

        if (t->wait_queue) {
            wait_queue_t *wq = (wait_queue_t *)t->wait_queue;
            wait_queue_entry_t entry = { .thread = cur, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL };
            /* BLOCKED before add + recheck under TCP lock: a completed
             * handshake between the first empty check and the add would
             * otherwise lose its wake (wake sees RUNNING). */
            if (cur) {
                cur->state = THREAD_BLOCKED;
                cur->wakeup_ticks = deadline;
            }
            wait_queue_add(wq, &entry);
            /* A signal that came before BLOCKED wakes nobody. */
            if (t->accept_head != t->accept_tail ||
                thread_has_pending_signal(cur)) {
                if (cur) {
                    cur->state = THREAD_RUNNING;
                    cur->wakeup_ticks = 0;
                }
                spinlock_release(&tcp_lock);
                wait_queue_remove(wq, &entry);
                if (cur && cur->state == THREAD_BLOCKED)
                    cur->state = THREAD_RUNNING;
                continue;
            }
            spinlock_release(&tcp_lock);
            sched_yield();
            if (cur) cur->wakeup_ticks = 0;
            wait_queue_remove(wq, &entry);
            if (cur && cur->state == THREAD_BLOCKED)
                cur->state = THREAD_RUNNING;
        } else {
            spinlock_release(&tcp_lock);
            sched_yield();
        }
    }
}

/* ------------------------------------------------------------------ */
/* Close / send / receive                                              */
/* ------------------------------------------------------------------ */

int tcp_close(struct tcp_tcb *t)
{
    bool send_fin = false;
    bool send_rst = false;
    uint32_t seq = 0;
    bool kick_output = false;

    if (!t)
        return -22;

    spinlock_acquire(&tcp_lock);
    if (!t->used) {
        spinlock_release(&tcp_lock);
        return -22;
    }

    uint64_t now = lapic_timer_get_ticks();

    if (t->linger_seconds == 0 &&
        (t->state == TCP_ESTABLISHED || t->state == TCP_CLOSE_WAIT)) {
        t->state = TCP_RESET;
        if (!t->error)
            t->error = 104;
        t->reap = true;
        t->deadline = 0;
        seq = t->snd_nxt;
        send_rst = true;
        tcp_wake(t);
    } else if (!t->fin_sent && !t->fin_pending &&
               (t->state == TCP_ESTABLISHED || t->state == TCP_CLOSE_WAIT)) {
        t->fin_pending = true;
        if (t->tx_head == t->snd_nxt) {
            /* No queued data: FIN can go out now. */
            t->fin_pending = false;
            t->fin_sent = true;
            if (t->state == TCP_CLOSE_WAIT) {
                t->state = TCP_LAST_ACK;
                tcp_wake(t); /* both directions closed: hang-up */
            } else {
                t->state = TCP_FIN_WAIT_1;
            }
            seq = t->snd_nxt;
            t->snd_nxt += 1;
            t->deadline = now + t->rto_ms;
            send_fin = true;
        } else {
            kick_output = true;
        }
    } else if (t->state == TCP_SYN_SENT || t->state == TCP_SYN_RECEIVED) {
        t->reap = true;
        t->deadline = 0;
    }
    tcp_timer_refresh_locked(t);
    spinlock_release(&tcp_lock);

    if (send_rst)
        return emit_at(t, seq, RST | ACK, NULL, 0);
    if (send_fin)
        return emit_at(t, seq, FIN | ACK, NULL, 0);
    if (kick_output) {
        tcp_output(t);
        spinlock_acquire(&tcp_lock);
        if (t->used && t->fin_pending && !t->fin_sent &&
            t->tx_head == t->snd_nxt) {
            uint8_t f = FIN | ACK;
            t->fin_pending = false;
            t->fin_sent = true;
            if (t->state == TCP_CLOSE_WAIT) {
                t->state = TCP_LAST_ACK;
                tcp_wake(t); /* both directions closed: hang-up */
            } else {
                t->state = TCP_FIN_WAIT_1;
            }
            seq = t->snd_nxt;
            t->snd_nxt += 1;
            t->deadline = lapic_timer_get_ticks() + t->rto_ms;
            tcp_timer_refresh_locked(t);
            spinlock_release(&tcp_lock);
            return emit_at(t, seq, f, NULL, 0);
        }
        spinlock_release(&tcp_lock);
    }
    return 0;
}
