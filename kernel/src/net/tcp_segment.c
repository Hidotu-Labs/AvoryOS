#include "tcp_internal.h"

#define RETRIES 8
#define TCP_TIMER_WORK_MAX 24 /* expired TCBs processed per tick */
#define TCP_TIMER_WORK_PER_TCB 4
#define TCP_TIMER_WORK_ITEMS (TCP_TIMER_WORK_MAX * TCP_TIMER_WORK_PER_TCB)

enum tcp_work_kind {
  WORK_ACK,
  WORK_RETX,
  WORK_RETX_FIN,
  WORK_RETX_SYN,
  WORK_PROBE,
};

struct tcp_work {
  struct tcp_tcb *t;
  uint32_t seq;
  uint8_t kind;
};

#define RUST_TCP_PARSE_OK       0
#define RUST_TCP_PARSE_MALFORMED 1

static struct tcp_tcb *find_locked(uint32_t ip, uint16_t sp, uint16_t dp)
{
    for (struct tcp_tcb *t = tcp_hash[dp % TCP_HASH_SIZE]; t; t = t->hash_next) {
        if (!t->used || t->state == TCP_LISTEN || t->address_family != 4)
            continue;
        if (t->local_port == dp && t->remote_port == sp && t->remote_ip == ip)
            return t;
    }
    return NULL;
}

static struct tcp_tcb *find6_locked(const uint8_t ip[16], uint16_t sp,
                                    uint16_t dp)
{
    for (struct tcp_tcb *t = tcp_hash[dp % TCP_HASH_SIZE]; t; t = t->hash_next) {
        if (!t->used || t->state == TCP_LISTEN || t->address_family != 6)
            continue;
        if (t->local_port == dp && t->remote_port == sp &&
            !memcmp(t->remote_ip6, ip, 16))
            return t;
    }
    return NULL;
}

static struct tcp_tcb *find_listener_locked(uint16_t port, uint8_t family)
{
    for (struct tcp_tcb *t = tcp_hash[port % TCP_HASH_SIZE]; t; t = t->hash_next) {
        if (!t->used || t->state != TCP_LISTEN || t->local_port != port)
            continue;
        if (t->address_family == family)
            return t;
        if (family == 4 && t->address_family == 6 && t->ipv6_dualstack) {
            static const uint8_t any[16];
            if (!memcmp(t->local_ip6, any, sizeof(any)))
                return t;
        }
    }
    return NULL;
}

static struct tcp_tcb *find_listener_address_locked(uint16_t port,
                                                    uint8_t family,
                                                    const void *address)
{
    if (!find_listener_locked(port, family))
        return NULL;
    for (struct tcp_tcb *t = tcp_hash[port % TCP_HASH_SIZE]; t; t = t->hash_next)
        if (t->used && t->state == TCP_LISTEN && t->local_port == port &&
            bind_overlaps(t, family, address, false))
            return t;
    return NULL;
}

static struct tcp_tcb *alloc_locked(void)
{
    if (!tcb_slot_locked())
        return NULL;
    struct tcp_tcb *t = tcb_create();
    if (!t)
        return NULL;
    tcb_init_locked(t);
    return t;
}

static void tcp_retransmit_segment(struct tcp_tcb *t, uint32_t seq)
{
    uint8_t segbuf[TCP_MAX_MSS];
    size_t len;

    spinlock_acquire(&tcp_lock);
    if (!t->used || !t->tx_buffer || !seq_ge(seq, t->snd_una) ||
        !seq_lt(seq, t->snd_nxt)) {
        spinlock_release(&tcp_lock);
        return;
    }
    len = t->mss;
    if ((uint32_t)len > t->snd_nxt - seq)
        len = t->snd_nxt - seq;
    ring_copy_out(t, seq, segbuf, len);
    t->retransmit = true;
    t->last_activity = lapic_timer_get_ticks();
    tcp_timer_refresh_locked(t);
    spinlock_release(&tcp_lock);

    emit_at(t, seq, ACK | PSH, segbuf, len);
}

static void tcp_retransmit_fin(struct tcp_tcb *t)
{
    uint32_t seq;
    spinlock_acquire(&tcp_lock);
    if (!t->used || !t->fin_sent || t->snd_una == t->snd_nxt) {
        spinlock_release(&tcp_lock);
        return;
    }
    seq = t->snd_una; /* FIN is the final unacked sequence byte */
    t->retransmit = true;
    spinlock_release(&tcp_lock);
    emit_at(t, seq, FIN | ACK, NULL, 0);
}

static void tcp_retransmit_syn(struct tcp_tcb *t)
{
    uint32_t seq;
    uint8_t flags;

    spinlock_acquire(&tcp_lock);
    if (!t->used) {
        spinlock_release(&tcp_lock);
        return;
    }
    if (t->state == TCP_SYN_SENT)
        flags = SYN;
    else if (t->state == TCP_SYN_RECEIVED)
        flags = SYN | ACK;
    else {
        spinlock_release(&tcp_lock);
        return;
    }
    seq = t->snd_una;
    t->retransmit = true;
    spinlock_release(&tcp_lock);
    emit_at(t, seq, flags, NULL, 0);
}

static void tcp_send_probe(struct tcp_tcb *t)
{
    uint32_t seq;
    spinlock_acquire(&tcp_lock);
    if (!t->used || t->error ||
        (t->state != TCP_ESTABLISHED && t->state != TCP_CLOSE_WAIT)) {
        spinlock_release(&tcp_lock);
        return;
    }
    seq = t->snd_una - 1;
    t->persist_deadline = lapic_timer_get_ticks() + (uint64_t)t->rto_ms * 2;
    tcp_timer_refresh_locked(t);
    spinlock_release(&tcp_lock);
    emit_at(t, seq, ACK, NULL, 0);
}

static void apply_rust_options_locked(struct tcp_tcb *t,
                                      const struct rust_tcp_options *opts)
{
    if (opts->has_mss)
        t->mss = opts->mss;
    if (opts->has_wscale)
        t->snd_wscale = opts->wscale;
    else
        t->rcv_wscale = 0; /* peer cannot scale our window */
}

/* ------------------------------------------------------------------ */
/* Packet input                                                        */
/* ------------------------------------------------------------------ */

/* Answer a segment that belongs to no socket with a reset (RFC 9293 3.10.7.1),
 * so that connecting to a closed port fails at once with ECONNREFUSED. Without
 * it a program that probes a local service hung until its own timeout. The
 * addresses are the segment's; src6 is NULL for IPv4. */
static void send_refusal(const struct rust_tcp_segment *seg, uint32_t src4,
                         uint32_t dst4, const uint8_t *src6,
                         const uint8_t *dst6)
{
    uint8_t rst[20] = {0};
    p16(rst, seg->dst_port);
    p16(rst + 2, seg->src_port);
    if (seg->flags & ACK) {
        p32(rst + 4, seg->ack);
        rst[13] = RST;
    } else {
        p32(rst + 8, seg->seq + (uint32_t)seg->payload_len +
                         !!(seg->flags & SYN) + !!(seg->flags & FIN));
        rst[13] = RST | ACK;
    }
    rst[12] = 5 << 4;
    if (src6) {
        p16(rst + 16, tcp_csum6(dst6, src6, rst, sizeof(rst)));
        (void)ipv6_send_raw(src6, 6, rst, sizeof(rst));
        return;
    }
    p16(rst + 16, tcp_csum(dst4, src4, rst, sizeof(rst)));
    if (ipv4_is_loopback(src4))
        (void)ipv4_send_loopback(dst4, src4, 6, rst, sizeof(rst));
    else
        (void)ipv4_send_raw(src4, 6, rst, sizeof(rst));
}

void tcp_input_ipv4(uint32_t s, uint32_t d, const uint8_t *p, size_t len)
{
    struct rust_tcp_segment seg;
    int parse_rc = rust_tcp_parse_segment_v4(s, d, p, len, &seg);
    if (parse_rc == RUST_TCP_PARSE_MALFORMED) {
        tcp_stats.malformed++;
        return;
    }
    if (parse_rc != RUST_TCP_PARSE_OK) {
        tcp_stats.bad_checksum++;
        return;
    }
    size_t header_len = seg.header_len;
    uint16_t sp = seg.src_port;
    uint16_t dp = seg.dst_port;
    uint8_t flags = seg.flags;
    uint32_t seq = seg.seq;
    uint32_t ack = seg.ack;
    uint32_t raw_wnd = seg.raw_wnd;

    spinlock_acquire(&tcp_lock);

    struct tcp_tcb *t = find_locked(s, sp, dp);
    if (t) {
        t->refs++;
        tcp_stats.rx_segments++;
        if ((flags & SYN) &&
            (t->state == TCP_SYN_SENT || t->state == TCP_SYN_RECEIVED)) {
            apply_rust_options_locked(t, &seg.options);
        }

        struct tcp_rx_actions act = {0};
        input_locked(t, seq, ack, flags, p + header_len, len - header_len,
                     raw_wnd, &act);
        tcp_timer_refresh_locked(t);
        spinlock_release(&tcp_lock);

        if (act.send_ack)
            emit(t, ACK, NULL, 0);
        if (act.retransmit)
            tcp_retransmit_segment(t, act.retx_seq);
        if (act.output)
            tcp_output(t);

        spinlock_acquire(&tcp_lock);
        tcb_put_locked(t);
        spinlock_release(&tcp_lock);
        return;
    }

    bool refuse = !(flags & RST);
    if (flags & SYN) {
        struct tcp_tcb *lis = find_listener_address_locked(dp, 4, &d);
        if (lis) {
            refuse = false; /* a full backlog drops the SYN; the peer retries */
            if (!lis->accept_queue ||
                lis->syn_backlog >= lis->backlog ||
                !tcb_slot_locked()) {
                tcp_stats.connections_rejected++;
                spinlock_release(&tcp_lock);
                return;
            }

            struct tcp_tcb *child = alloc_locked();
            if (child) {
                child->address_family = 4;
                child->listener = lis;
                child->local_ip = d;
                child->remote_ip = s;
                child->local_port = dp;
                child->remote_port = sp;
                child->rcv_nxt = seq + 1;
                child->snd_una = new_iss();
                child->snd_nxt = child->snd_una + 1;
                child->tx_head = child->snd_nxt;
                child->snd_wnd = raw_wnd;
                child->snd_wl1 = seq;
                child->snd_wl2 = child->snd_una;
                child->state = TCP_SYN_RECEIVED;
                child->deadline =
                    lapic_timer_get_ticks() + child->rto_ms;
                child->last_activity = lapic_timer_get_ticks();
                apply_rust_options_locked(child, &seg.options);
                hash_insert_locked(child);
                lis->syn_backlog++;
                child->syn_accounted = true;
                tcp_timer_refresh_locked(child);

                uint32_t tx_seq = child->snd_una;
                child->refs++;
                spinlock_release(&tcp_lock);

                emit_at(child, tx_seq, SYN | ACK, NULL, 0);

                spinlock_acquire(&tcp_lock);
                tcb_put_locked(child);
                spinlock_release(&tcp_lock);
                return;
            }
        }
    }

    spinlock_release(&tcp_lock);
    if (refuse)
        send_refusal(&seg, s, d, NULL, NULL);
}

void tcp_input_ipv6(const uint8_t s[16], const uint8_t d[16],
                    const uint8_t *p, size_t len)
{
    struct rust_tcp_segment seg;
    int parse_rc = rust_tcp_parse_segment_v6(s, d, p, len, &seg);
    if (parse_rc == RUST_TCP_PARSE_MALFORMED) {
        tcp_stats.malformed++;
        return;
    }
    if (parse_rc != RUST_TCP_PARSE_OK) {
        tcp_stats.bad_checksum++;
        return;
    }
    size_t header_len = seg.header_len;
    uint16_t sp = seg.src_port;
    uint16_t dp = seg.dst_port;
    uint8_t flags = seg.flags;
    uint32_t seq = seg.seq;
    uint32_t ack = seg.ack;
    uint32_t raw_wnd = seg.raw_wnd;

    spinlock_acquire(&tcp_lock);

    struct tcp_tcb *t = find6_locked(s, sp, dp);
    if (t) {
        t->refs++;
        tcp_stats.rx_segments++;
        if ((flags & SYN) &&
            (t->state == TCP_SYN_SENT || t->state == TCP_SYN_RECEIVED)) {
            apply_rust_options_locked(t, &seg.options);
        }

        struct tcp_rx_actions act = {0};
        input_locked(t, seq, ack, flags, p + header_len, len - header_len,
                     raw_wnd, &act);
        tcp_timer_refresh_locked(t);
        spinlock_release(&tcp_lock);

        if (act.send_ack)
            emit(t, ACK, NULL, 0);
        if (act.retransmit)
            tcp_retransmit_segment(t, act.retx_seq);
        if (act.output)
            tcp_output(t);

        spinlock_acquire(&tcp_lock);
        tcb_put_locked(t);
        spinlock_release(&tcp_lock);
        return;
    }

    bool refuse = !(flags & RST);
    if (flags & SYN) {
        struct tcp_tcb *lis = find_listener_address_locked(dp, 6, d);
        if (lis) {
            refuse = false; /* a full backlog drops the SYN; the peer retries */
            if (!lis->accept_queue ||
                lis->syn_backlog >= lis->backlog ||
                !tcb_slot_locked()) {
                tcp_stats.connections_rejected++;
                spinlock_release(&tcp_lock);
                return;
            }

            struct tcp_tcb *child = alloc_locked();
            if (child) {
                child->address_family = 6;
                if (d[15] == 1 && !memcmp(d, s, 16))
                    child->mss = TCP_LOOPBACK6_MSS;
                child->listener = lis;
                memcpy(child->local_ip6, d, 16);
                memcpy(child->remote_ip6, s, 16);
                child->local_port = dp;
                child->remote_port = sp;
                child->rcv_nxt = seq + 1;
                child->snd_una = new_iss();
                child->snd_nxt = child->snd_una + 1;
                child->tx_head = child->snd_nxt;
                child->snd_wnd = raw_wnd;
                child->snd_wl1 = seq;
                child->snd_wl2 = child->snd_una;
                child->state = TCP_SYN_RECEIVED;
                child->deadline =
                    lapic_timer_get_ticks() + child->rto_ms;
                child->last_activity = lapic_timer_get_ticks();
                apply_rust_options_locked(child, &seg.options);
                hash_insert_locked(child);
                lis->syn_backlog++;
                child->syn_accounted = true;
                tcp_timer_refresh_locked(child);

                uint32_t tx_seq = child->snd_una;
                child->refs++;
                spinlock_release(&tcp_lock);

                emit_at(child, tx_seq, SYN | ACK, NULL, 0);

                spinlock_acquire(&tcp_lock);
                tcb_put_locked(child);
                spinlock_release(&tcp_lock);
                return;
            }
        }
    }

    spinlock_release(&tcp_lock);
    if (refuse)
        send_refusal(&seg, 0, 0, s, d);
}

/* ------------------------------------------------------------------ */
/* Timer                                                               */
/* ------------------------------------------------------------------ */

void tcp_timer_tick(uint64_t now)
{
    struct tcp_work work[TCP_TIMER_WORK_ITEMS];
    int nw = 0;
    int processed = 0;

    spinlock_acquire(&tcp_lock);
    /* Data output is kicked by send, ACK/window updates, close, and relevant
     * socket options. This worker handles only actual TCP deadlines. */
    /* Bound lock hold time even when many connections expire together.  Each
     * TCB can queue at most four independent actions in this pass. */
    while (processed < TCP_TIMER_WORK_MAX &&
           nw + TCP_TIMER_WORK_PER_TCB <= TCP_TIMER_WORK_ITEMS) {
        struct rb_node *node = rb_first(&timer_tree);
        if (!node)
            break;

        struct tcp_tcb *t = rb_entry(node, struct tcp_tcb, timer_node);
        if (t->timer_deadline > now)
            break;

        tcp_timer_remove_locked(t);
        processed++;
        if (!t->used)
            continue;

        if ((t->reap || t->state == TCP_CLOSED || t->state == TCP_RESET) &&
            !t->socket_ref && t->refs == 0) {
            free_tcb_locked(t);
            continue;
        }

        if ((t->state == TCP_TIME_WAIT || t->state == TCP_FIN_WAIT_2) &&
            t->deadline && now >= t->deadline) {
            t->state = TCP_CLOSED;
            t->deadline = 0;
            t->reap = true;
        }

        if ((t->state == TCP_ESTABLISHED || t->state == TCP_CLOSE_WAIT) &&
            t->unacked_packets && t->ack_deadline &&
            now >= t->ack_deadline) {
            t->unacked_packets = 0;
            t->ack_deadline = 0;
            work[nw++] = (struct tcp_work){
                .t = t, .seq = t->snd_nxt, .kind = WORK_ACK,
            };
            t->refs++;
        }

        if (t->keepalive && !t->deadline &&
            (t->state == TCP_ESTABLISHED || t->state == TCP_CLOSE_WAIT)) {
            if (!t->keepalive_probing) {
                if (now >= t->last_activity + t->keepidle_ms) {
                    t->keepalive_probing = true;
                    t->keepalive_probes = 1;
                    t->keepalive_deadline = now + t->keepintvl_ms;
                    work[nw++] = (struct tcp_work){
                        .t = t, .seq = 0, .kind = WORK_PROBE,
                    };
                    t->refs++;
                }
            } else if (now >= t->keepalive_deadline) {
                if (t->keepalive_probes >= t->keepcnt) {
                    t->error = 110;
                    t->state = TCP_CLOSED;
                    t->deadline = 0;
                    t->reap = true;
                    tcp_stats.timeouts++;
                    tcp_wake(t);
                } else {
                    t->keepalive_probes++;
                    t->keepalive_deadline = now + t->keepintvl_ms;
                    work[nw++] = (struct tcp_work){
                        .t = t, .seq = 0, .kind = WORK_PROBE,
                    };
                    t->refs++;
                }
            }
        }

        if (t->persist_deadline && now >= t->persist_deadline &&
            (t->state == TCP_ESTABLISHED || t->state == TCP_CLOSE_WAIT) &&
            seq_lt(t->snd_nxt, t->tx_head)) {
            /* The probe worker installs the next persist deadline after send. */
            t->persist_deadline = 0;
            work[nw++] = (struct tcp_work){
                .t = t, .seq = 0, .kind = WORK_PROBE,
            };
            t->refs++;
        }

        if (t->deadline && now >= t->deadline) {
            if (t->state == TCP_SYN_SENT || t->state == TCP_SYN_RECEIVED) {
                if (t->retries >= RETRIES) {
                    t->state = TCP_CLOSED;
                    t->deadline = 0;
                    t->error = 110;
                    t->reap = true;
                    tcp_stats.timeouts++;
                    tcp_wake(t);
                } else {
                    t->retries++;
                    t->deadline = now + ((uint64_t)t->rto_ms
                                         << (t->retries > 4 ? 4 : t->retries));
                    tcp_stats.retransmits++;
                    t->retransmits++;
                    work[nw++] = (struct tcp_work){
                        .t = t, .seq = 0, .kind = WORK_RETX_SYN,
                    };
                    t->refs++;
                }
            } else if (t->state == TCP_ESTABLISHED ||
                       t->state == TCP_CLOSE_WAIT ||
                       t->state == TCP_FIN_WAIT_1 ||
                       t->state == TCP_LAST_ACK) {
                if (t->snd_una == t->snd_nxt) {
                    t->deadline = 0;
                } else if (t->retries >= RETRIES) {
                    t->state = TCP_CLOSED;
                    t->deadline = 0;
                    t->error = 110;
                    t->reap = true;
                    tcp_stats.timeouts++;
                    tcp_wake(t);
                } else {
                    t->retries++;
                    uint64_t backoff =
                        (uint64_t)t->rto_ms << (t->retries > 4 ? 4 : t->retries);
                    t->deadline = now + backoff;
                    tcp_stats.retransmits++;
                    t->retransmits++;
                    t->rtt_pending = false;
                    t->retransmit = true;
                    t->ssthresh = (t->snd_nxt - t->snd_una) / 2;
                    if (t->ssthresh < 2 * t->mss)
                        t->ssthresh = 2 * t->mss;
                    t->cwnd = t->mss;
                    t->in_recovery = false;
                    t->dup_ack_count = 0;
                    if (t->fin_sent && t->snd_nxt - t->snd_una == 1) {
                        work[nw++] = (struct tcp_work){
                            .t = t, .seq = 0, .kind = WORK_RETX_FIN,
                        };
                    } else {
                        work[nw++] = (struct tcp_work){
                            .t = t, .seq = t->snd_una, .kind = WORK_RETX,
                        };
                    }
                    t->refs++;
                }
            }
        }

        if (t->used && (t->reap || t->state == TCP_CLOSED ||
                        t->state == TCP_RESET) &&
            !t->socket_ref && t->refs == 0) {
            free_tcb_locked(t);
        } else {
            tcp_timer_refresh_locked(t);
        }
    }

    spinlock_release(&tcp_lock);

    for (int i = 0; i < nw; i++) {
        struct tcp_tcb *wt = work[i].t;
        if (!wt)
            continue;
        switch (work[i].kind) {
        case WORK_ACK:
            emit_at(wt, work[i].seq, ACK, NULL, 0);
            break;
        case WORK_RETX:
            tcp_retransmit_segment(wt, work[i].seq);
            break;
        case WORK_RETX_FIN:
            tcp_retransmit_fin(wt);
            break;
        case WORK_RETX_SYN:
            tcp_retransmit_syn(wt);
            break;
        case WORK_PROBE:
            tcp_send_probe(wt);
            break;
        }
    }

    if (nw) {
        spinlock_acquire(&tcp_lock);
        for (int i = 0; i < nw; i++) {
            struct tcp_tcb *wt = work[i].t;
            if (wt && wt->used)
                tcb_put_locked(wt);
        }
        spinlock_release(&tcp_lock);
    }
}
