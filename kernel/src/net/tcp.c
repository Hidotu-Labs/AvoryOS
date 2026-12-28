#include "tcp_internal.h"

/* ------------------------------------------------------------------ */
/* Global state                                                        */
/* ------------------------------------------------------------------ */

spinlock_t tcp_lock = SPINLOCK_INIT;
struct tcp_stats tcp_stats;

struct tcp_tcb *tcp_hash[TCP_HASH_SIZE];
struct tcp_tcb *active_list;
struct rb_root timer_tree = RB_ROOT;
int active_count;

uint32_t port_bitmap[TCP_PORT_BITMAP_WORDS];
uint16_t next_ephemeral = TCP_PORT_MIN;
uint32_t iss_counter = 0x90000000u;

/* All timer-tree operations run under the TCP lock.  One node per TCB is
 * keyed by its earliest active deadline, so idle connections cost no work
 * during a timer tick. */
void tcp_timer_remove_locked(struct tcp_tcb *t)
{
    if (!t->timer_queued)
        return;
    rb_erase(&t->timer_node, &timer_tree);
    t->timer_queued = false;
    t->timer_deadline = 0;
}

static uint64_t tcp_timer_earliest_locked(const struct tcp_tcb *t)
{
    uint64_t earliest = t->deadline;

#define TCP_TIMER_MIN(candidate) do { \
    uint64_t timer_candidate = (candidate); \
    if (timer_candidate && (!earliest || timer_candidate < earliest)) \
        earliest = timer_candidate; \
} while (0)

    if (t->state == TCP_ESTABLISHED || t->state == TCP_CLOSE_WAIT) {
        if (t->unacked_packets && t->ack_deadline)
            TCP_TIMER_MIN(t->ack_deadline);
        if (t->persist_deadline &&
            seq_lt(t->snd_nxt, t->tx_head))
            TCP_TIMER_MIN(t->persist_deadline);
        if (t->keepalive && !t->deadline) {
            if (t->keepalive_probing)
                TCP_TIMER_MIN(t->keepalive_deadline);
            else
                TCP_TIMER_MIN(t->last_activity + t->keepidle_ms);
        }
    }
#undef TCP_TIMER_MIN
    return earliest;
}

void tcp_timer_refresh_locked(struct tcp_tcb *t)
{
    if (!t || !t->used)
        return;

    if (t->reap || t->state == TCP_CLOSED || t->state == TCP_RESET) {
        tcp_timer_remove_locked(t);
        return;
    }

    uint64_t deadline = tcp_timer_earliest_locked(t);
    if (t->timer_queued && t->timer_deadline == deadline)
        return;

    tcp_timer_remove_locked(t);
    if (!deadline)
        return;

    struct rb_node **link = &timer_tree.rb_node;
    struct rb_node *parent = NULL;
    while (*link) {
        struct tcp_tcb *other = rb_entry(*link, struct tcp_tcb, timer_node);
        parent = *link;
        if (deadline < other->timer_deadline ||
            (deadline == other->timer_deadline &&
             (uintptr_t)t < (uintptr_t)other))
            link = &(*link)->rb_left;
        else
            link = &(*link)->rb_right;
    }

    rb_link_node(&t->timer_node, parent, link);
    rb_insert_color(&t->timer_node, &timer_tree);
    t->timer_deadline = deadline;
    t->timer_queued = true;
    if (rb_first(&timer_tree) == &t->timer_node) {
        extern void net_timer_kick(void) __attribute__((weak));
        if (net_timer_kick)
            net_timer_kick();
    }
}

uint64_t tcp_next_timer_ms(void)
{
    spinlock_acquire(&tcp_lock);
    struct rb_node *node = rb_first(&timer_tree);
    uint64_t deadline = node ? rb_entry(node, struct tcp_tcb, timer_node)->timer_deadline : 0;
    spinlock_release(&tcp_lock);
    return deadline;
}

static uint16_t g16(const uint8_t *p)
{
    return (uint16_t)(p[0] << 8 | p[1]);
}

uint16_t tcp_csum(uint32_t s, uint32_t d, const uint8_t *p, size_t n)
{
    uint64_t x;

    x = (s >> 16) + (s & 0xffff) +
        (d >> 16) + (d & 0xffff) +
        6 + (uint64_t)n;

    while (n >= 4) {
        uint32_t v;
        __builtin_memcpy(&v, p, 4);
        x += __builtin_bswap32(v);
        p += 4;
        n -= 4;
    }

    if (n >= 2) {
        uint16_t v;
        __builtin_memcpy(&v, p, 2);
        x += __builtin_bswap16(v);
        p += 2;
        n -= 2;
    }

    if (n)
        x += (uint64_t)*p << 8;

    while (x >> 16)
        x = (x & 0xffff) + (x >> 16);

    return (uint16_t)~x;
}

uint16_t tcp_csum6(const uint8_t s[16], const uint8_t d[16],
                      const uint8_t *p, size_t n)
{
    uint32_t x = 6 + (uint32_t)n;
    for (int i = 0; i < 16; i += 2) {
        x += g16(s + i);
        x += g16(d + i);
    }
    size_t left = n;
    while (left > 1) { x += g16(p); p += 2; left -= 2; }
    if (left) x += (uint32_t)*p << 8;
    while (x >> 16) x = (x & 0xffff) + (x >> 16);
    return (uint16_t)~x;
}

static void port_bit_clear(uint16_t port)
{
    if (port < TCP_PORT_MIN || port > TCP_PORT_MAX)
        return;
    uint32_t i = port_index(port);
    port_bitmap[i / 32] &= ~(1u << (i % 32));
}

/* ------------------------------------------------------------------ */
/* Hash table and active list                                          */
/* ------------------------------------------------------------------ */

void hash_insert_locked(struct tcp_tcb *t)
{
    uint32_t idx = t->local_port % TCP_HASH_SIZE;
    t->hash_next = tcp_hash[idx];
    tcp_hash[idx] = t;
}

static void hash_remove_locked(struct tcp_tcb *t)
{
    uint32_t idx = t->local_port % TCP_HASH_SIZE;
    struct tcp_tcb **pp = &tcp_hash[idx];
    while (*pp) {
        if (*pp == t) {
            *pp = t->hash_next;
            t->hash_next = NULL;
            return;
        }
        pp = &(*pp)->hash_next;
    }
}

static void list_insert_locked(struct tcp_tcb *t)
{
    t->list_prev = NULL;
    t->list_next = active_list;
    if (active_list)
        active_list->list_prev = t;
    active_list = t;
}

static void list_remove_locked(struct tcp_tcb *t)
{
    if (t->list_prev)
        t->list_prev->list_next = t->list_next;
    else
        active_list = t->list_next;
    if (t->list_next)
        t->list_next->list_prev = t->list_prev;
    t->list_prev = NULL;
    t->list_next = NULL;
}

static bool port_owned_by_other_locked(uint16_t port, struct tcp_tcb *except)
{
    for (struct tcp_tcb *o = active_list; o; o = o->list_next) {
        if (o != except && o->used && o->port_owned && o->local_port == port)
            return true;
    }
    return false;
}

/* Check address overlap as well as port when binding per-interface sockets. */
bool bind_overlaps(const struct tcp_tcb *a, uint8_t family,
                          const void *address, bool dualstack)
{
    static const uint8_t any6[16];
    if (a->address_family == 4 && family == 4) {
        uint32_t ip; memcpy(&ip, address, sizeof(ip));
        return !a->local_ip || !ip || a->local_ip == ip;
    }
    if (a->address_family == 6 && family == 6)
        return !memcmp(a->local_ip6, any6, 16) ||
               !memcmp(address, any6, 16) || !memcmp(a->local_ip6, address, 16);
    if (a->address_family == 6)
        return a->ipv6_dualstack && !memcmp(a->local_ip6, any6, 16);
    return dualstack && !memcmp(address, any6, 16);
}

/* ------------------------------------------------------------------ */
/* TCB lifecycle                                                       */
/* ------------------------------------------------------------------ */

/* Only the CPU touches these rings, so they need no contiguous run: that used
 * to fail socket() with ENOMEM on a fragmented machine. When memory is short
 * a smaller ring still works, and SO_RCVBUF/SO_SNDBUF resize it later. */
static void *tcp_buf_alloc(size_t want, size_t min, size_t *got)
{
    for (size_t sz = want; sz >= min; sz >>= 1) {
        void *p = kmalloc_fallback(sz);
        if (p) {
            *got = sz;
            return p;
        }
    }
    return NULL;
}

struct tcp_tcb *tcb_create(void)
{
    struct tcp_tcb *t = kmalloc(sizeof(struct tcp_tcb));
    if (!t)
        return NULL;
    memset(t, 0, sizeof(*t));

    t->rx_buffer = tcp_buf_alloc(TCP_DEFAULT_RCVBUF, TCP_MIN_RCVBUF,
                                 &t->rx_capacity);
    if (!t->rx_buffer) {
        kfree(t);
        return NULL;
    }

    t->tx_buffer = tcp_buf_alloc(TCP_DEFAULT_SNDBUF, TCP_MIN_SNDBUF,
                                 &t->tx_capacity);
    if (!t->tx_buffer) {
        kfree(t->rx_buffer);
        kfree(t);
        return NULL;
    }
    return t;
}

void tcb_init_locked(struct tcp_tcb *t)
{
    t->used = true;
    t->state = TCP_CLOSED;
    t->mss = TCP_MAX_MSS;
    t->rcv_wnd = TCP_DEFAULT_WINDOW;
    t->sndbuf = TCP_DEFAULT_SNDBUF < t->tx_capacity ? TCP_DEFAULT_SNDBUF
                                                    : (uint32_t)t->tx_capacity;
    t->linger_seconds = -1;
    t->keepcnt = TCP_KEEPALIVE_CNT_DEFAULT;
    t->keepidle_ms = (uint32_t)TCP_KEEPALIVE_IDLE_DEFAULT * 1000u;
    t->keepintvl_ms = (uint32_t)TCP_KEEPALIVE_INTVL_DEFAULT * 1000u;
    t->rto_ms = TCP_DEFAULT_RTO_MS;
    t->rcv_wscale = TCP_WS_SHIFT;
    t->last_activity = lapic_timer_get_ticks();
    list_insert_locked(t);
    active_count++;
}

static void ooo_free_locked(struct tcp_tcb *t)
{
    struct tcp_ooo_seg *s = t->ooo_head;
    while (s) {
        struct tcp_ooo_seg *next = s->next;
        kfree(s);
        s = next;
    }
    t->ooo_head = NULL;
    t->ooo_count = 0;
    t->ooo_bytes = 0;
}

/* A connection in TIME_WAIT that no program holds only answers late segments
 * and needs no data. Keeping its 320 KiB of rings until the timeout used up
 * 450 MB after 1400 short connections. A capacity of zero makes the input path
 * drop any stray data. */
static void release_rings_locked(struct tcp_tcb *t)
{
    if (!t->used || t->socket_ref || t->state != TCP_TIME_WAIT)
        return;
    if (t->rx_buffer) {
        kfree(t->rx_buffer);
        t->rx_buffer = NULL;
        t->rx_capacity = 0;
        t->rx_head = t->rx_tail = 0;
        ooo_free_locked(t);
    }
    /* Data the peer has not acknowledged may still be sent again. */
    if (t->tx_buffer && t->snd_una == t->snd_nxt) {
        kfree(t->tx_buffer);
        t->tx_buffer = NULL;
        t->tx_capacity = 0;
    }
}

void free_tcb_locked(struct tcp_tcb *t)
{
    if (!t || !t->used)
        return;

    tcp_timer_remove_locked(t);

    hash_remove_locked(t);
    list_remove_locked(t);

    if (t->syn_accounted && t->listener) {
        if (t->listener->syn_backlog > 0)
            t->listener->syn_backlog--;
        t->syn_accounted = false;
    }

    for (struct tcp_tcb *c = active_list; c; ) {
        struct tcp_tcb *next = c->list_next;
        if (c != t && c->listener == t) {
            c->listener = NULL;
            c->reap = true;
            c->syn_accounted = false;
            tcp_timer_remove_locked(c);
            if (!c->socket_ref && c->refs == 0)
                free_tcb_locked(c);
        }
        c = next;
    }

    if (t->accept_queue) {
        kfree(t->accept_queue);
        t->accept_queue = NULL;
        t->accept_cap = 0;
        t->accept_head = t->accept_tail = 0;
    }

    ooo_free_locked(t);

    if (t->port_owned && !port_owned_by_other_locked(t->local_port, t))
        port_bit_clear(t->local_port);

    t->used = false;
    active_count--;
    kfree(t->rx_buffer);
    t->rx_buffer = NULL;
    kfree(t->tx_buffer);
    t->tx_buffer = NULL;
    kfree(t);
}

/* Make room for one more connection. When the table is full, the closed
 * connection that would expire first gives up its place. */
bool tcb_slot_locked(void)
{
    if (active_count < TCP_MAX_CONNECTIONS)
        return true;
    struct tcp_tcb *oldest = NULL;
    for (struct tcp_tcb *t = active_list; t; t = t->list_next)
        if (t->used && t->state == TCP_TIME_WAIT && !t->socket_ref &&
            t->refs == 0 && (!oldest || t->deadline < oldest->deadline))
            oldest = t;
    if (!oldest)
        return false;
    free_tcb_locked(oldest);
    return true;
}

struct tcp_tcb *tcp_alloc(void)
{
    struct tcp_tcb *t = tcb_create();
    if (!t)
        return NULL;

    spinlock_acquire(&tcp_lock);
    if (!tcb_slot_locked()) {
        spinlock_release(&tcp_lock);
        kfree(t->rx_buffer);
        kfree(t->tx_buffer);
        kfree(t);
        return NULL;
    }
    tcb_init_locked(t);
    spinlock_release(&tcp_lock);
    return t;
}

void tcp_free(struct tcp_tcb *t)
{
    if (!t)
        return;
    spinlock_acquire(&tcp_lock);
    if (t->used) {
        t->socket_ref = false;
        if (t->refs > 0) {
            t->reap = true;
            tcp_timer_remove_locked(t);
        } else {
            free_tcb_locked(t);
        }
    }
    spinlock_release(&tcp_lock);
}

void tcp_put(struct tcp_tcb *t)
{
    if (!t)
        return;

    spinlock_acquire(&tcp_lock);
    bool had_ref = t->socket_ref;
    t->socket_ref = false;
    if (had_ref) {
        t->wait_queue = NULL;
        t->vfs_node = NULL;
        t->socket_inode = 0;
    }
    enum tcp_state st = t->state;
    spinlock_release(&tcp_lock);

    if (had_ref && (st == TCP_ESTABLISHED || st == TCP_CLOSE_WAIT))
        tcp_close(t);

    spinlock_acquire(&tcp_lock);
    if (t->used && t->refs == 0 &&
        (t->reap || t->state == TCP_CLOSED || t->state == TCP_RESET ||
         t->state == TCP_LISTEN || t->state == TCP_FIN_WAIT_2))
        free_tcb_locked(t);
    else
        release_rings_locked(t);
    spinlock_release(&tcp_lock);
}

void tcp_abort(struct tcp_tcb *t)
{
    if (!t)
        return;
    spinlock_acquire(&tcp_lock);
    if (t->used) {
        if (t->state == TCP_ESTABLISHED || t->state == TCP_CLOSE_WAIT) {
            t->state = TCP_RESET;
            if (!t->error)
                t->error = 104; /* ECONNRESET */
            tcp_wake(t);
        }
        t->deadline = 0;
        t->reap = true;
        t->persist_deadline = 0;
        t->ack_deadline = 0;
        tcp_timer_refresh_locked(t);
        if (t->refs == 0 && !t->socket_ref)
            free_tcb_locked(t);
    }
    spinlock_release(&tcp_lock);
}

void tcp_attach_socket(struct tcp_tcb *t, void *wait_queue, void *vfs_node)
{
    if (!t)
        return;
    spinlock_acquire(&tcp_lock);
    if (t->used) {
        t->socket_ref = true;
        t->reap = false;
        t->wait_queue = wait_queue;
        t->vfs_node = vfs_node;
        const vfs_node_t *node = vfs_node;
        t->socket_inode = node ? node->inode : 0;
        t->socket_uid = node ? node->uid : 0;
        tcp_timer_refresh_locked(t);
    }
    spinlock_release(&tcp_lock);
}

void tcb_put_locked(struct tcp_tcb *t)
{
    if (!t || !t->used)
        return;
    if (t->refs > 0)
        t->refs--;
    if (t->refs == 0 &&
        (t->reap || t->state == TCP_CLOSED || t->state == TCP_RESET) &&
        !t->socket_ref)
        free_tcb_locked(t);
    else
        release_rings_locked(t);
}

/* ------------------------------------------------------------------ */
/* Wakeups                                                             */
/* ------------------------------------------------------------------ */

void tcp_wake(struct tcp_tcb *t)
{
    if (t->wait_queue)
        wait_queue_wake_all((wait_queue_t *)t->wait_queue);

    if (t->vfs_node) {
        uint32_t ev = 0;
        if (t->rx_head != t->rx_tail || t->peer_closed ||
            t->state == TCP_CLOSE_WAIT || t->state == TCP_TIME_WAIT ||
            t->state == TCP_CLOSED || t->state == TCP_RESET ||
            t->state == TCP_LISTEN)
            ev |= 0x1; /* EPOLLIN */
        if (tcp_writable(t) || t->error)
            ev |= 0x4; /* EPOLLOUT: a failed send does not block either */
        if (t->error)
            ev |= 0x8; /* EPOLLERR */
        if (t->peer_closed || t->state == TCP_CLOSE_WAIT ||
            t->state == TCP_CLOSED || t->state == TCP_RESET ||
            t->state == TCP_TIME_WAIT)
            ev |= 0x10 | 0x2000; /* EPOLLHUP | EPOLLRDHUP */
        if (ev)
            epoll_notify_event((vfs_node_t *)t->vfs_node, ev);
    }
}
