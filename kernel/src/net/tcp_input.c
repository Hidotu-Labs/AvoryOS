#include "tcp_internal.h"
#define TCP_DELAYED_ACK_MS 10
static inline bool seq_le(uint32_t a, uint32_t b) { return (int32_t)(a - b) <= 0; }

int tcp_send(struct tcp_tcb *t, const void *buf, size_t len, bool nonblock,
             uint64_t deadline)
{
    size_t copied = 0;

    if (!t || !buf)
        return -22;
    if (!len)
        return 0;

    for (;;) {
        spinlock_acquire(&tcp_lock);
        if (!t->used || !t->tx_buffer) {
            spinlock_release(&tcp_lock);
            return copied ? (int)copied : -107;
        }
        if (!may_send(t)) {
            int err = t->error ? -t->error : -107;
            spinlock_release(&tcp_lock);
            return copied ? (int)copied : err;
        }
        if (t->error) {
            int err = -t->error;
            spinlock_release(&tcp_lock);
            return copied ? (int)copied : err;
        }

        size_t used_bytes = t->tx_head - t->snd_una;
        size_t space = used_bytes < t->tx_capacity
                           ? t->tx_capacity - used_bytes
                           : 0;

        if (space == 0) {
            if (nonblock || tcp_wait_expired(deadline)) {
                spinlock_release(&tcp_lock);
                return copied ? (int)copied : -11;
            }

            struct thread *cur = sched_get_current();
            if (thread_has_pending_signal(cur)) {
                spinlock_release(&tcp_lock);
                return copied ? (int)copied : -4;
            }

            if (t->wait_queue) {
                wait_queue_t *wq = (wait_queue_t *)t->wait_queue;
                wait_queue_entry_t entry = { .thread = cur, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL };
                /* ACK processing wakes senders under the TCP lock.  BLOCKED
                 * before add + recheck space so an ACK cannot be lost. */
                if (cur) {
                    cur->state = THREAD_BLOCKED;
                    cur->wakeup_ticks = deadline;
                }
                wait_queue_add(wq, &entry);
                {
                    size_t ub = t->tx_head - t->snd_una;
                    size_t rsp = ub < t->tx_capacity ? t->tx_capacity - ub : 0;
                    if (rsp != 0 || !t->used || !may_send(t) || t->error ||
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
            continue;
        }

        size_t chunk = len - copied;
        if (chunk > space)
            chunk = space;

        size_t off = t->tx_head % t->tx_capacity;
        size_t first = t->tx_capacity - off;
        const uint8_t *src = (const uint8_t *)buf + copied;
        if (chunk <= first) {
            memcpy(t->tx_buffer + off, src, chunk);
        } else {
            memcpy(t->tx_buffer + off, src, first);
            memcpy(t->tx_buffer, src + first, chunk - first);
        }
        t->tx_head += (uint32_t)chunk;
        t->last_activity = lapic_timer_get_ticks();
        tcp_timer_refresh_locked(t);
        spinlock_release(&tcp_lock);

        copied += chunk;
        tcp_output(t);

        if (copied == len)
            return (int)copied;
        if (nonblock)
            return (int)copied;
    }
}

int tcp_recv(struct tcp_tcb *t, void *buf, size_t len, bool nonblock, bool peek,
             uint64_t deadline)
{
    for (;;) {
        size_t avail;

        if (!t || !buf)
            return -22;

        spinlock_acquire(&tcp_lock);

        if (!t->used || !t->rx_buffer || !t->rx_capacity) {
            spinlock_release(&tcp_lock);
            return -105;
        }

        avail = t->rx_head - t->rx_tail;

        if (avail) {
            size_t count = avail < len ? avail : len;

            size_t off = t->rx_tail % t->rx_capacity;
            size_t first = t->rx_capacity - off;
            if (count <= first) {
                memcpy(buf, &t->rx_buffer[off], count);
            } else {
                memcpy(buf, &t->rx_buffer[off], first);
                memcpy((uint8_t *)buf + first, &t->rx_buffer[0], count - first);
            }

            bool send_ack = false;
            if (!peek) {
                size_t used_before = t->rx_head - t->rx_tail;
                size_t old_space = used_before < t->rx_capacity
                                       ? (t->rx_capacity - used_before)
                                       : 0;
                t->rx_tail += count;
                size_t used_after = t->rx_head - t->rx_tail;

                size_t new_space = used_after < t->rx_capacity
                                       ? (t->rx_capacity - used_after)
                                       : 0;
                size_t old_wnd = (old_space >> t->rcv_wscale) << t->rcv_wscale;
                size_t new_wnd = (new_space >> t->rcv_wscale) << t->rcv_wscale;
                if ((t->state == TCP_ESTABLISHED || t->state == TCP_CLOSE_WAIT) &&
                    (t->unacked_packets > 0 ||
                     (old_wnd < t->mss && new_wnd >= t->mss) ||
                     (old_wnd < t->rx_capacity / 2 &&
                      new_wnd >= t->rx_capacity / 2))) {
                    t->unacked_packets = 0;
                    t->ack_deadline = 0;
                    send_ack = true;
                }

                tcp_timer_refresh_locked(t);
            }
            spinlock_release(&tcp_lock);
            if (send_ack)
                emit(t, ACK, NULL, 0);
            return (int)count;
        }

        if (t->peer_closed || t->state == TCP_CLOSE_WAIT ||
            t->state == TCP_TIME_WAIT) {
            spinlock_release(&tcp_lock);
            return 0;
        }

        if (t->state == TCP_CLOSED || t->state == TCP_RESET) {
            int err = t->error ? t->error
                               : (t->state == TCP_RESET ? 104 : 107);
            spinlock_release(&tcp_lock);
            return -err;
        }

        bool send_flush_ack = false;
        if ((t->state == TCP_ESTABLISHED || t->state == TCP_CLOSE_WAIT) &&
            t->unacked_packets > 0) {
            t->unacked_packets = 0;
            t->ack_deadline = 0;
            send_flush_ack = true;
        }

        tcp_timer_refresh_locked(t);

        int err = t->error;

        if (err) {
            spinlock_release(&tcp_lock);
            if (send_flush_ack)
                emit(t, ACK, NULL, 0);
            return -err;
        }

        if (nonblock || tcp_wait_expired(deadline)) {
            spinlock_release(&tcp_lock);
            if (send_flush_ack)
                emit(t, ACK, NULL, 0);
            return -11;
        }

        struct thread *cur = sched_get_current();

        if (thread_has_pending_signal(cur)) {
            spinlock_release(&tcp_lock);
            if (send_flush_ack)
                emit(t, ACK, NULL, 0);
            return -4;
        }

        if (t->wait_queue) {
            wait_queue_t *wq = (wait_queue_t *)t->wait_queue;
            wait_queue_entry_t entry = { .thread = cur, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL };
            /* BLOCKED before add + recheck data under TCP lock. Incoming
             * data takes this same lock before waking us. */
            if (cur) {
                cur->state = THREAD_BLOCKED;
                cur->wakeup_ticks = deadline;
            }
            wait_queue_add(wq, &entry);
            if ((t->rx_head - t->rx_tail) != 0 || !t->used || t->peer_closed ||
                t->error || thread_has_pending_signal(cur)) {
                if (cur) {
                    cur->state = THREAD_RUNNING;
                    cur->wakeup_ticks = 0;
                }
                spinlock_release(&tcp_lock);
                if (send_flush_ack)
                    emit(t, ACK, NULL, 0);
                wait_queue_remove(wq, &entry);
                if (cur && cur->state == THREAD_BLOCKED)
                    cur->state = THREAD_RUNNING;
                continue;
            }
            spinlock_release(&tcp_lock);
            if (send_flush_ack)
                emit(t, ACK, NULL, 0);
            sched_yield();
            if (cur) cur->wakeup_ticks = 0;
            wait_queue_remove(wq, &entry);
            if (cur && cur->state == THREAD_BLOCKED)
                cur->state = THREAD_RUNNING;
        } else {
            spinlock_release(&tcp_lock);
            if (send_flush_ack)
                emit(t, ACK, NULL, 0);
            if (cur) cur->wakeup_ticks = lapic_timer_get_ticks() + 50;
            sched_yield();
            if (cur) cur->wakeup_ticks = 0;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Out-of-order reassembly                                             */
/* ------------------------------------------------------------------ */

static size_t ooo_drain_locked(struct tcp_tcb *t)
{
    size_t total = 0;
    for (;;) {
        struct tcp_ooo_seg *s = t->ooo_head;
        if (!s)
            break;

        /* An in-order segment can cover bytes that were already queued here
         * (a coalesced retransmission, for example).  Drop or trim the stale
         * prefix first, otherwise the queue head stays below rcv_nxt and no
         * later segment ever drains. */
        if (seq_lt(s->seq, t->rcv_nxt)) {
            uint32_t skip = t->rcv_nxt - s->seq;
            if (skip >= s->len) {
                t->ooo_head = s->next;
                t->ooo_count--;
                t->ooo_bytes -= s->len;
                kfree(s);
                continue;
            }
            memmove(s->data, s->data + skip, (size_t)s->len - skip);
            s->seq = t->rcv_nxt;
            s->len = (uint16_t)(s->len - skip);
            t->ooo_bytes -= skip;
        }

        if (s->seq != t->rcv_nxt)
            break;
        size_t used = t->rx_head - t->rx_tail;
        size_t space = used < t->rx_capacity ? (t->rx_capacity - used) : 0;
        if (s->len > space)
            break;

        size_t off = t->rx_head % t->rx_capacity;
        size_t first = t->rx_capacity - off;
        if (s->len <= first) {
            memcpy(t->rx_buffer + off, s->data, s->len);
        } else {
            memcpy(t->rx_buffer + off, s->data, first);
            memcpy(t->rx_buffer, s->data + first, s->len - first);
        }
        t->rx_head += s->len;
        t->rcv_nxt += s->len;
        t->bytes_recv += s->len;
        total += s->len;

        t->ooo_head = s->next;
        t->ooo_count--;
        t->ooo_bytes -= s->len;
        kfree(s);
        tcp_wake(t);
    }
    return total;
}

static void ooo_insert_locked(struct tcp_tcb *t, uint32_t seq,
                              const uint8_t *data, size_t len)
{
    if (!len)
        return;
    if ((uint32_t)(seq - t->rcv_nxt) >= t->rx_capacity)
        return;

    uint32_t start = seq;
    uint32_t end = seq + (uint32_t)len;

    /* Trim any parts already covered by queued segments. */
    struct tcp_ooo_seg *s = t->ooo_head;
    while (s && seq_lt(start, end)) {
        uint32_t s_start = s->seq;
        uint32_t s_end = s->seq + s->len;
        if (seq_le(end, s_start) || seq_ge(start, s_end)) {
            s = s->next;
            continue;
        }
        if (seq_lt(start, s_start)) {
            end = s_start;
            break;
        }
        start = s_end;
        s = s->next;
    }
    if (seq_ge(start, end))
        return;

    size_t new_len = end - start;
    if (t->ooo_count >= TCP_MAX_OOO_SEGS ||
        t->ooo_bytes + new_len > TCP_MAX_OOO_BYTES)
        return;

    struct tcp_ooo_seg *ns = kmalloc(sizeof(*ns) + new_len);
    if (!ns)
        return;
    ns->seq = start;
    ns->len = (uint16_t)new_len;
    memcpy(ns->data, data + (start - seq), new_len);

    struct tcp_ooo_seg **pp = &t->ooo_head;
    while (*pp && seq_lt((*pp)->seq, start))
        pp = &(*pp)->next;
    ns->next = *pp;
    *pp = ns;
    t->ooo_count++;
    t->ooo_bytes += new_len;
}

/* ------------------------------------------------------------------ */
/* ACK processing (lock held)                                          */
/* ------------------------------------------------------------------ */

static void ack_input_locked(struct tcp_tcb *t, uint32_t ack, uint8_t flags,
                             size_t len, bool wnd_grew, uint64_t now,
                             struct tcp_rx_actions *act)
{
    if (!(flags & ACK))
        return;

    if (seq_gt(ack, t->snd_una) && seq_le(ack, t->snd_nxt)) {
        uint32_t acked = ack - t->snd_una;
        t->snd_una = ack;
        t->retries = 0;
        t->dup_ack_count = 0;

        /* RTT sample (Karn's algorithm). */
        if (t->rtt_pending && !t->retransmit && seq_ge(ack, t->rtt_seq)) {
            int64_t sample = (int64_t)(now - t->rtt_start);
            if (sample < 1)
                sample = 1;
            if (sample > TCP_MAX_RTO_MS)
                sample = TCP_MAX_RTO_MS;
            if (t->srtt_ms == 0) {
                t->srtt_ms = (uint32_t)sample;
                t->rttvar_ms = (uint32_t)(sample / 2);
            } else {
                int64_t delta = sample - (int64_t)t->srtt_ms;
                if (delta < 0)
                    delta = -delta;
                t->rttvar_ms =
                    (uint32_t)((3 * (int64_t)t->rttvar_ms + delta) / 4);
                t->srtt_ms =
                    (uint32_t)((7 * (int64_t)t->srtt_ms + sample) / 8);
            }
            int64_t rto = (int64_t)t->srtt_ms + 4 * (int64_t)t->rttvar_ms;
            if (rto < TCP_MIN_RTO_MS)
                rto = TCP_MIN_RTO_MS;
            if (rto > TCP_MAX_RTO_MS)
                rto = TCP_MAX_RTO_MS;
            t->rto_ms = (uint32_t)rto;
            t->rtt_pending = false;
        }

        if (t->in_recovery) {
            if (seq_ge(ack, t->recover)) {
                t->in_recovery = false;
                t->cwnd = t->ssthresh ? t->ssthresh : t->mss;
            } else {
                /* NewReno partial ACK: retransmit the new head. */
                act->retransmit = true;
                act->retx_seq = t->snd_una;
                t->cwnd = (t->ssthresh ? t->ssthresh : t->mss) + 3 * t->mss;
                if (seq_ge(t->snd_una, t->snd_nxt))
                    t->in_recovery = false;
            }
        } else {
            if (t->cwnd < t->ssthresh) {
                t->cwnd += acked;
            } else {
                uint64_t inc =
                    ((uint64_t)t->mss * acked) / (t->cwnd ? t->cwnd : 1);
                if (inc < 1)
                    inc = 1;
                t->cwnd += (uint32_t)inc;
            }
            if (t->cwnd > TCP_CWND_MAX_BYTES)
                t->cwnd = TCP_CWND_MAX_BYTES;
        }

        if (seq_ge(ack, t->snd_nxt)) {
            t->deadline = 0;
            if (t->state == TCP_LAST_ACK)
                t->state = TCP_CLOSED;
            else if (t->state == TCP_FIN_WAIT_1) {
                t->state = TCP_FIN_WAIT_2;
                t->deadline = now + TCP_FIN_WAIT_2_TIMEOUT_MS;
            }
        } else {
            t->deadline = now + t->rto_ms;
        }

        act->output = true;
        tcp_wake(t);
        return;
    }

    /* Duplicate ACK: same sequence, no data, no window growth. */
    if (ack == t->snd_una && len == 0 && !(flags & (SYN | FIN)) && !wnd_grew &&
        t->snd_una != t->snd_nxt) {
        t->dup_acks++;
        if (++t->dup_ack_count == 3) {
            uint32_t flight = t->snd_nxt - t->snd_una;
            t->ssthresh = flight / 2;
            if (t->ssthresh < 2 * t->mss)
                t->ssthresh = 2 * t->mss;
            t->cwnd = t->ssthresh + 3 * t->mss;
            if (t->cwnd > TCP_CWND_MAX_BYTES)
                t->cwnd = TCP_CWND_MAX_BYTES;
            t->recover = t->snd_nxt;
            t->in_recovery = true;
            t->retransmit = true;
            t->deadline = now + t->rto_ms;
            act->retransmit = true;
            act->retx_seq = t->snd_una;
            act->output = true;
            tcp_stats.retransmits++;
            t->retransmits++;
        } else if (t->dup_ack_count > 3 && t->in_recovery) {
            t->cwnd += t->mss;
            if (t->cwnd > TCP_CWND_MAX_BYTES)
                t->cwnd = TCP_CWND_MAX_BYTES;
            act->output = true;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Segment processing (lock held)                                      */
/* ------------------------------------------------------------------ */

/* Duplicate, out-of-window and zero-window ACKs are rate limited, never
 * capped for the connection's lifetime.  A lifetime cap made a long transfer
 * silently stop answering keepalives, zero-window probes and retransmissions
 * once 64 had accumulated without in-order data in between, so the peer
 * stalled or timed the connection out. */
#define TCP_DUP_ACK_BURST     64
#define TCP_DUP_ACK_WINDOW_MS 1000

static bool dup_ack_allowed_locked(struct tcp_tcb *t, uint64_t now)
{
    if (now - t->ooo_ack_window >= TCP_DUP_ACK_WINDOW_MS) {
        t->ooo_ack_window = now;
        t->ooo_ack_count = 0;
    }
    if (t->ooo_ack_count >= TCP_DUP_ACK_BURST)
        return false;
    t->ooo_ack_count++;
    return true;
}

void input_locked(struct tcp_tcb *t, uint32_t seq, uint32_t ack,
                         uint8_t flags, const void *payload, size_t len,
                         uint32_t raw_wnd, struct tcp_rx_actions *act)
{
    uint64_t now = lapic_timer_get_ticks();

    t->last_activity = now;
    t->keepalive_probing = false;
    t->keepalive_probes = 0;

    /* Update the peer window once synchronized. In SYN-SENT, snd_wl1/snd_wl2
     * are not yet initialized, so RFC 793 initializes them unconditionally
     * from the valid SYN+ACK below (otherwise seq >= 0x80000000 fails
     * seq_gt(seq, 0) and leaves snd_wnd stuck at 0). */
    bool wnd_grew = false;
    /* The window in a SYN is never scaled, so a repeated SYN+ACK says nothing
     * about the current one. */
    if (t->state != TCP_SYN_SENT && !(flags & SYN)) {
        uint32_t new_wnd = raw_wnd << t->snd_wscale;
        if (seq_gt(seq, t->snd_wl1) ||
            (seq == t->snd_wl1 && seq_ge(ack, t->snd_wl2))) {
            wnd_grew = new_wnd > t->snd_wnd;
            t->snd_wnd = new_wnd;
            t->snd_wl1 = seq;
            t->snd_wl2 = ack;
            if (wnd_grew)
                act->output = true;
        }
    }

    if (flags & RST) {
        /* RFC 5961: only accept a reset that is in the receive window.  A
         * stale reset from an earlier incarnation of the same 4-tuple must
         * not tear down the live connection. */
        bool acceptable;
        if (t->state == TCP_SYN_SENT)
            acceptable = (flags & ACK) && ack == t->snd_nxt;
        else
            acceptable = seq == t->rcv_nxt;
        if (!acceptable) {
            tcp_stats.duplicates++;
            /* Challenge ACK, except in SYN-SENT: the peer has no connection
             * and would answer it with another reset, forever. */
            act->send_ack = t->state != TCP_SYN_SENT;
            return;
        }
        t->error = t->state == TCP_SYN_SENT ? 111 : 104;
        t->state = TCP_RESET;
        t->deadline = 0;
        tcp_stats.resets++;
        tcp_wake(t);
        return;
    }

    if (t->state == TCP_SYN_SENT) {
        if ((flags & (SYN | ACK)) == (SYN | ACK) && ack == t->snd_nxt) {
            t->snd_una = ack;
            t->rcv_nxt = seq + 1;
            t->snd_wnd = raw_wnd;
            t->snd_wl1 = seq;
            t->snd_wl2 = ack;
            t->state = TCP_ESTABLISHED;
            t->retries = 0;
            t->deadline = 0;
            t->cwnd = TCP_INITIAL_CWND_MSS * t->mss;
            t->ssthresh = t->tx_capacity > 2 * t->mss
                              ? (uint32_t)t->tx_capacity
                              : 2 * t->mss;
            tcp_stats.connections_opened++;
            act->send_ack = true;
            act->output = true;
            tcp_wake(t);
        }
        return;
    }

    if (t->state == TCP_SYN_RECEIVED) {
        if (!(flags & ACK) || ack != t->snd_nxt)
            return;
        {
            struct tcp_tcb *lis = t->listener;
            if (lis && lis->accept_queue &&
                lis->accept_head - lis->accept_tail >= lis->accept_cap) {
                /* The program is slow to accept(). The peer already believes
                 * it is connected, so do not drop it: ignore this segment and
                 * let the repeated SYN+ACK finish the handshake later. */
                tcp_stats.accept_overflow++;
                return;
            }

            t->snd_una = ack;
            t->state = TCP_ESTABLISHED;
            t->retries = 0;
            t->deadline = 0;
            t->cwnd = TCP_INITIAL_CWND_MSS * t->mss;
            t->ssthresh = t->tx_capacity > 2 * t->mss
                              ? (uint32_t)t->tx_capacity
                              : 2 * t->mss;

            bool enqueued = false;
            if (lis && lis->accept_queue) {
                lis->accept_queue[lis->accept_head % lis->accept_cap] = t;
                lis->accept_head++;
                if (t->syn_accounted) {
                    if (lis->syn_backlog > 0)
                        lis->syn_backlog--;
                    t->syn_accounted = false;
                }
                enqueued = true;
                tcp_stats.connections_opened++;
                tcp_wake(lis);
            }
            if (!enqueued) { /* the listener is gone */
                if (t->syn_accounted && lis) {
                    if (lis->syn_backlog > 0)
                        lis->syn_backlog--;
                    t->syn_accounted = false;
                }
                t->reap = true;
                t->state = TCP_CLOSED;
                t->error = 103; /* ECONNABORTED */
                tcp_wake(t);
                return;
            }
        }
        /* This segment can already carry data or a FIN: the client may send as
         * soon as it is connected, and two workers handle packets at once, so
         * its request can overtake the bare ACK. Process it like any other. */
    }

    ack_input_locked(t, ack, flags, len, wnd_grew, now, act);

    if (seq_lt(seq, t->rcv_nxt)) {
        uint32_t trim = t->rcv_nxt - seq;
        if (trim >= len) {
            tcp_stats.duplicates++;
            t->dup_acks++;
            if (dup_ack_allowed_locked(t, now))
                act->send_ack = true;
            return;
        }
        payload = (const uint8_t *)payload + trim;
        len -= trim;
        seq = t->rcv_nxt;
    }

    if (len && seq == t->rcv_nxt) {
        size_t used = t->rx_head - t->rx_tail;
        size_t space = used < t->rx_capacity ? (t->rx_capacity - used) : 0;

        if (len > space) {
            t->dropped_rx++;
            if (dup_ack_allowed_locked(t, now))
                act->send_ack = true;
            return;
        }

        size_t off = t->rx_head % t->rx_capacity;
        size_t first = t->rx_capacity - off;
        if (len <= first) {
            memcpy(&t->rx_buffer[off], payload, len);
        } else {
            memcpy(&t->rx_buffer[off], payload, first);
            memcpy(&t->rx_buffer[0], (const uint8_t *)payload + first,
                   len - first);
        }

        t->rx_head += len;
        t->rcv_nxt += (uint32_t)len;
        t->bytes_recv += len;
        t->ooo_ack_count = 0;

        size_t drained = ooo_drain_locked(t);

        if ((flags & PSH) || ++t->unacked_packets >= 2 || drained) {
            act->send_ack = true;
            t->unacked_packets = 0;
            t->ack_deadline = 0;
        } else if (!t->ack_deadline) {
            t->ack_deadline = now + TCP_DELAYED_ACK_MS;
        }
        act->output = true;
        tcp_wake(t);
    } else if (len && seq_gt(seq, t->rcv_nxt)) {
        tcp_stats.out_of_order++;
        ooo_insert_locked(t, seq, payload, len);
        if (dup_ack_allowed_locked(t, now))
            act->send_ack = true;
    }

    if (flags & FIN) {
        /* The FIN sequence number is seq+len.  Only accept it when it is the
         * next byte in the stream: an out-of-order FIN would otherwise skip
         * the missing gap, advance rcv_nxt past it and silently truncate the
         * peer's data. */
        if (!t->peer_closed && t->rcv_nxt == seq + (uint32_t)len) {
            t->rcv_nxt++;
            t->peer_closed = true;
            t->unacked_packets = 0;
            t->ack_deadline = 0;

            if (t->state == TCP_ESTABLISHED) {
                t->state = TCP_CLOSE_WAIT;
                t->deadline = 0;
                t->retries = 0;
            } else {
                t->state = TCP_TIME_WAIT;
                t->deadline = now + TCP_TIME_WAIT_TIMEOUT_MS;
            }

            act->send_ack = true;
            tcp_wake(t);
        } else if (!t->peer_closed && dup_ack_allowed_locked(t, now)) {
            /* Gap before the FIN: ACK now so the peer retransmits the hole
             * instead of waiting for its retransmission timeout. */
            act->send_ack = true;
        }
    }
}
#define RUST_TCP_PARSE_BAD_CSUM 2
