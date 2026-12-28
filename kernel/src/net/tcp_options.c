#include "tcp_internal.h"

/* ------------------------------------------------------------------ */
/* Socket option plumbing                                              */
/* ------------------------------------------------------------------ */

void tcp_set_rcvbuf(struct tcp_tcb *t, size_t bytes)
{
    if (!t)
        return;

    if (bytes < TCP_MIN_RCVBUF)
        bytes = TCP_MIN_RCVBUF;
    if (bytes > TCP_MAX_RCVBUF)
        bytes = TCP_MAX_RCVBUF;

    uint8_t *nb = kmalloc_fallback(bytes);
    if (!nb)
        return;

    spinlock_acquire(&tcp_lock);
    if (!t->used || t->rx_capacity == bytes) {
        spinlock_release(&tcp_lock);
        kfree(nb);
        return;
    }

    size_t used = t->rx_head - t->rx_tail;
    if (bytes < used) {
        spinlock_release(&tcp_lock);
        kfree(nb);
        return;
    }

    for (size_t i = 0; i < used; i++)
        nb[i] = t->rx_buffer[(t->rx_tail + i) % t->rx_capacity];

    uint8_t *old = t->rx_buffer;
    t->rx_buffer = nb;
    t->rx_capacity = bytes;
    t->rx_tail = 0;
    t->rx_head = used;
    t->rcv_wnd = bytes > 65535 ? 65535 : (uint16_t)bytes;
    spinlock_release(&tcp_lock);

    kfree(old);
}

void tcp_set_sndbuf(struct tcp_tcb *t, size_t bytes)
{
    if (!t)
        return;

    if (bytes < TCP_MIN_SNDBUF)
        bytes = TCP_MIN_SNDBUF;
    if (bytes > TCP_MAX_SNDBUF)
        bytes = TCP_MAX_SNDBUF;
    /* The send ring is indexed by the 32-bit sequence number modulo its
     * size. Only a power-of-two size keeps that mapping contiguous across the
     * 2^32 sequence wrap; any other SO_SNDBUF value corrupted queued bytes
     * once a long upload crossed it. */
    while (bytes & (bytes - 1))
        bytes &= bytes - 1;

    uint8_t *nb = kmalloc_fallback(bytes);
    if (!nb)
        return;

    spinlock_acquire(&tcp_lock);
    if (!t->used || t->tx_capacity == bytes) {
        spinlock_release(&tcp_lock);
        kfree(nb);
        return;
    }

    size_t used = t->tx_head - t->snd_una;
    if (bytes < used) {
        spinlock_release(&tcp_lock);
        kfree(nb);
        return;
    }

    for (size_t i = 0; i < used; i++) {
        uint32_t seq = t->snd_una + (uint32_t)i;
        nb[seq % bytes] = t->tx_buffer[seq % t->tx_capacity];
    }

    uint8_t *old = t->tx_buffer;
    t->tx_buffer = nb;
    t->tx_capacity = bytes;
    t->sndbuf = (uint32_t)bytes;
    tcp_wake(t); /* a larger buffer can make it writable */
    spinlock_release(&tcp_lock);

    kfree(old);
}

void tcp_set_nodelay(struct tcp_tcb *t, bool enabled)
{
    if (!t)
        return;
    bool output = false;
    spinlock_acquire(&tcp_lock);
    if (t->used) {
        t->nodelay = enabled;
        output = enabled && seq_lt(t->snd_nxt, t->tx_head);
        if (output)
            t->refs++;
    }
    spinlock_release(&tcp_lock);
    if (output) {
        tcp_output(t);
        spinlock_acquire(&tcp_lock);
        tcb_put_locked(t);
        spinlock_release(&tcp_lock);
    }
}

void tcp_set_keepalive(struct tcp_tcb *t, bool enabled, int idle_s,
                       int intvl_s, int cnt)
{
    if (!t)
        return;
    spinlock_acquire(&tcp_lock);
    if (t->used) {
        t->keepalive = enabled;
        if (idle_s > 0)
            t->keepidle_ms = (uint32_t)idle_s * 1000u;
        if (intvl_s > 0)
            t->keepintvl_ms = (uint32_t)intvl_s * 1000u;
        if (cnt > 0)
            t->keepcnt = cnt > 127 ? 127 : (uint8_t)cnt;
        if (!enabled) {
            t->keepalive_probing = false;
            t->keepalive_probes = 0;
        }
        tcp_timer_refresh_locked(t);
    }
    spinlock_release(&tcp_lock);
}

void tcp_set_reuseaddr(struct tcp_tcb *t, bool enabled)
{
    if (!t)
        return;
    spinlock_acquire(&tcp_lock);
    if (t->used)
        t->reuseaddr = enabled;
    spinlock_release(&tcp_lock);
}

void tcp_set_linger(struct tcp_tcb *t, int seconds)
{
    if (!t)
        return;
    spinlock_acquire(&tcp_lock);
    if (t->used)
        t->linger_seconds = seconds;
    spinlock_release(&tcp_lock);
}

void tcp_set_mss(struct tcp_tcb *t, uint16_t mss)
{
    if (!t)
        return;
    if (mss < TCP_MIN_MSS)
        mss = TCP_MIN_MSS;
    if (mss > TCP_MAX_MSS)
        mss = TCP_MAX_MSS;
    bool output = false;
    spinlock_acquire(&tcp_lock);
    if (t->used) {
        t->mss = mss;
        output = seq_lt(t->snd_nxt, t->tx_head);
        if (output)
            t->refs++;
    }
    spinlock_release(&tcp_lock);
    if (output) {
        tcp_output(t);
        spinlock_acquire(&tcp_lock);
        tcb_put_locked(t);
        spinlock_release(&tcp_lock);
    }
}

/* ------------------------------------------------------------------ */
/* Introspection                                                       */
/* ------------------------------------------------------------------ */

bool tcp_readable(const struct tcp_tcb *t)
{
    return t && (
        t->rx_head != t->rx_tail ||
        t->peer_closed ||
        t->state == TCP_CLOSE_WAIT ||
        t->state == TCP_TIME_WAIT ||
        t->error
    );
}

bool tcp_writable(const struct tcp_tcb *t)
{
    if (!t || !may_send(t) || t->error || !t->tx_buffer)
        return false;
    return (t->tx_head - t->snd_una) < t->tx_capacity;
}

bool tcp_accept_pending(const struct tcp_tcb *t)
{
    return t && t->state == TCP_LISTEN && t->accept_head != t->accept_tail;
}

size_t tcp_rx_available(const struct tcp_tcb *t)
{
    if (!t)
        return 0;
    spinlock_acquire(&tcp_lock);
    size_t available = t->used ? t->rx_head - t->rx_tail : 0;
    spinlock_release(&tcp_lock);
    return available;
}

int tcp_get_snapshot(struct tcp_entry_snapshot *out, int max)
{
    int n = 0;
    if (!out || max <= 0)
        return 0;

    spinlock_acquire(&tcp_lock);
    for (struct tcp_tcb *t = active_list; t && n < max; t = t->list_next) {
        if (!t->used)
            continue;
        if (t->state == TCP_CLOSED && t->local_port == 0)
            continue;
        out[n].local_ip = t->local_ip;
        out[n].remote_ip = t->remote_ip;
        out[n].local_port = t->local_port;
        out[n].remote_port = t->remote_port;
        out[n].state = (uint8_t)t->state;
        out[n].address_family = t->address_family;
        out[n]._pad = 0;
        out[n].bytes_sent = t->bytes_sent;
        out[n].bytes_recv = t->bytes_recv;
        out[n].retransmits = t->retransmits;
        out[n].rx_queued = (uint32_t)(t->rx_head - t->rx_tail);
        out[n].tx_queued = seq_gt(t->tx_head, t->snd_una)
                              ? t->tx_head - t->snd_una : 0;
        out[n].inode = t->socket_inode;
        out[n].uid = t->socket_inode ? t->socket_uid : 0;
        out[n].cwnd = t->cwnd;
        out[n].srtt_ms = t->srtt_ms;
        n++;
    }
    spinlock_release(&tcp_lock);
    return n;
}

int tcp_active_count(void)
{
    spinlock_acquire(&tcp_lock);
    int count = active_count;
    spinlock_release(&tcp_lock);
    return count;
}

const struct tcp_stats *tcp_get_stats(void)
{
    return &tcp_stats;
}

void tcp_init(void)
{
    spinlock_init(&tcp_lock);
    memset(tcp_hash, 0, sizeof(tcp_hash));
    memset(&tcp_stats, 0, sizeof(tcp_stats));
    memset(port_bitmap, 0, sizeof(port_bitmap));
    active_list = NULL;
    timer_tree.rb_node = NULL;
    active_count = 0;
    next_ephemeral = TCP_PORT_MIN;
    iss_counter = 0x90000000u;
}

bool net_phase8_init(void)
{
    tcp_init();
    net_core_start_timer();
    kprintf("%s", ("[NET] TCP initialized (sliding window + congestion control)\n"));
    return true;
}
