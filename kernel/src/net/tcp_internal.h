/* Shared by tcp.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_NET_TCP_INTERNAL_H
#define SRC_NET_TCP_INTERNAL_H

#include "net/tcp.h"
#include "apic/lapic_timer.h"
#include "console/klog.h"
#include <ascension/fs/vfs.h>
#include "lib/rbtree.h"
#include "lib/string.h"
#include "lock/spinlock.h"
#include <ascension/mm/heap.h>
#include "net/core.h"
#include "net/ipv4.h"
#include "net/ipv6.h"
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include <ascension/socket/epoll.h>

#define FIN     0x01
#define SYN     0x02
#define RST     0x04
#define ACK     0x10
#define PSH     0x08

#define TCP_PORT_MIN 32768
#define TCP_PORT_MAX 60999
#define TCP_PORT_COUNT (TCP_PORT_MAX - TCP_PORT_MIN + 1)
#define TCP_PORT_BITMAP_WORDS ((TCP_PORT_COUNT + 31) / 32)

#define TCP_HASH_SIZE 512

/* Reassembly segment (lazily allocated on out-of-order arrival). */
struct tcp_ooo_seg {
  struct tcp_ooo_seg *next;
  uint32_t seq;
  uint16_t len;
  uint8_t data[];
};

/* Actions produced while holding the TCP lock, performed after it is dropped. */
struct tcp_rx_actions {
  bool send_ack;
  bool retransmit;
  uint32_t retx_seq;
  bool output;
};

/* ------------------------------------------------------------------ */
/* Option parsing                                                      */
/* ------------------------------------------------------------------ */

struct rust_tcp_options {
    uint16_t mss;
    uint8_t wscale;
    bool has_mss;
    bool has_wscale;
};

struct rust_tcp_segment {
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t seq;
    uint32_t ack;
    uint16_t raw_wnd;
    uint8_t flags;
    uint8_t _pad;
    size_t header_len;
    size_t payload_len;
    struct rust_tcp_options options;
};

extern int rust_tcp_parse_segment_v4(uint32_t src_ip, uint32_t dst_ip,
                                     const uint8_t *seg, size_t len,
                                     struct rust_tcp_segment *out);
extern int rust_tcp_parse_segment_v6(const uint8_t src_ip[16],
                                     const uint8_t dst_ip[16],
                                     const uint8_t *seg, size_t len,
                                     struct rust_tcp_segment *out);
extern bool rust_tcp_parse_options(const uint8_t *header, size_t header_len,
                                   struct rust_tcp_options *out);

extern spinlock_t tcp_lock;
extern struct tcp_stats tcp_stats;
extern struct tcp_tcb *tcp_hash[TCP_HASH_SIZE];
extern struct tcp_tcb *active_list;
extern struct rb_root timer_tree;
extern int active_count;
extern uint32_t port_bitmap[TCP_PORT_BITMAP_WORDS];
extern uint16_t next_ephemeral;
extern uint32_t iss_counter;
void tcp_timer_remove_locked(struct tcp_tcb *t);
void tcp_timer_refresh_locked(struct tcp_tcb *t);
uint16_t tcp_csum(uint32_t s, uint32_t d, const uint8_t *p, size_t n);
uint16_t tcp_csum6(const uint8_t s[16], const uint8_t d[16],
                      const uint8_t *p, size_t n);
void hash_insert_locked(struct tcp_tcb *t);
bool bind_overlaps(const struct tcp_tcb *a, uint8_t family,
                          const void *address, bool dualstack);
struct tcp_tcb *tcb_create(void);
void tcb_init_locked(struct tcp_tcb *t);
void free_tcb_locked(struct tcp_tcb *t);
bool tcb_slot_locked(void);
void tcb_put_locked(struct tcp_tcb *t);
void tcp_wake(struct tcp_tcb *t);
int emit_at_mode(struct tcp_tcb *t, uint32_t seq, bool use_snd_nxt,
                        uint8_t flags, const void *data, size_t len);
void ring_copy_out(const struct tcp_tcb *t, uint32_t seq, void *dst,
                          size_t len);
void tcp_output(struct tcp_tcb *t);
int tcp_close(struct tcp_tcb *t);
void input_locked(struct tcp_tcb *t, uint32_t seq, uint32_t ack,
                         uint8_t flags, const void *payload, size_t len,
                         uint32_t raw_wnd, struct tcp_rx_actions *act);
bool tcp_writable(const struct tcp_tcb *t);

static inline bool seq_lt(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static inline bool seq_gt(uint32_t a, uint32_t b) { return (int32_t)(a - b) > 0; }
static inline bool seq_ge(uint32_t a, uint32_t b) { return (int32_t)(a - b) >= 0; }

/* The peer closing its side does not stop us from sending. */
static inline bool may_send(const struct tcp_tcb *t)
{
    return (t->state == TCP_ESTABLISHED || t->state == TCP_CLOSE_WAIT) &&
           !t->fin_pending && !t->fin_sent;
}

static inline void p16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static inline void p32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* ------------------------------------------------------------------ */
/* Port bitmap (32768 - 60999, Linux default ip_local_port_range)      */
/* ------------------------------------------------------------------ */

static inline uint32_t port_index(uint16_t port)
{
    return (uint32_t)(port - TCP_PORT_MIN);
}

static inline void port_bit_set(uint16_t port)
{
    if (port < TCP_PORT_MIN || port > TCP_PORT_MAX)
        return;
    uint32_t i = port_index(port);
    port_bitmap[i / 32] |= (1u << (i % 32));
}

static inline int emit_at(struct tcp_tcb *t, uint32_t seq, uint8_t flags,
                   const void *data, size_t len)
{
    return emit_at_mode(t, seq, false, flags, data, len);
}

/* Keep retransmission diagnostics sparse: one early and one sustained retry
 * per connection is enough to distinguish a missing SYN-ACK from a stalled
 * established stream without flooding the serial console during CDN fanout. */
static inline int emit(struct tcp_tcb *t, uint8_t flags, const void *data, size_t len)
{
    return emit_at_mode(t, 0, true, flags, data, len);
}

static inline uint32_t new_iss(void)
{
    iss_counter += 4096;
    return iss_counter;
}

static inline bool tcp_wait_expired(uint64_t deadline)
{
    return deadline && lapic_timer_get_ticks() >= deadline;
}

#endif
