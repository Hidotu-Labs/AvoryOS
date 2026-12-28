/* Host test for kernel/src/net/tcp.c: local connections as Steam and browsers
 * use them. Packets wait in a queue; the test delivers them in any order, as
 * the two receive workers can. */
#include "net/core.h"
#include "net/ipv4.h"
#include "net/ipv6.h"
#include "net/tcp.h"
#include <ascension/fs/vfs.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include "smp/smp.h"

extern void *malloc(size_t), free(void *), exit(int) __attribute__((noreturn));
extern int rand(void);
extern int printf(const char *, ...), strcmp(const char *, const char *);
extern void *memcpy(void *, const void *, size_t);
extern int memcmp(const void *, const void *, size_t);
extern void *memset(void *, int, size_t);

static const char *name;
#define CHECK(c)                                                               \
  do {                                                                         \
    if (!(c)) {                                                                \
      printf("%s: FAIL line %d: %s\n", name, __LINE__, #c);                    \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

/* ---- kernel services ---- */
static uint64_t now = 1000;
uint64_t lapic_timer_get_ticks(void) { return now; }
uint64_t lapic_timer_get_ms(void) { return now; }
volatile bool cpu_gs_installed = false;
static struct cpu_info host_cpu;
struct cpu_info *cpu_get_current_slow(void) { return &host_cpu; }
static struct thread *running;
struct thread *sched_get_current_slow(void) { return running; }
/* The only thread sleeps: time passes until its timer, or `event` comes. */
static void (*event)(void);
static unsigned sleeps;
void sched_yield(void) {
  if (!running) return;
  sleeps++;
  CHECK(running->state == THREAD_BLOCKED);
  if (event) {
    void (*e)(void) = event;
    event = NULL;
    now += 5;
    e();
  } else {
    CHECK(running->wakeup_ticks > now); /* 0: would sleep for ever */
    now = running->wakeup_ticks;
  }
  running->state = THREAD_RUNNING;
}
hal_irq_state_t hal_irq_save(void) { return 0; }
void hal_irq_restore(hal_irq_state_t s) { (void)s; }
void hal_irq_enable(void) {}
void hal_irq_disable(void) {}
bool hal_irq_enabled(void) { return true; }
void tlb_shootdown_poll(void) {}
void vfs_rcu_poll(void) {}
void lockdiag_spin_begin(const void *l, uint64_t ip) { (void)l; (void)ip; }
void lockdiag_spin_end(const void *l) { (void)l; }
/* Bytes in use, so that a test can see what closed connections keep. */
static size_t heap_used;
void *kmalloc(size_t n) {
  size_t *p = malloc(n + 16);
  heap_used += *p = n;
  return p + 2;
}
void *kmalloc_fallback(size_t n) { return kmalloc(n); }
void kfree(void *p) {
  if (!p) return;
  heap_used -= ((size_t *)p)[-2];
  free((size_t *)p - 2);
}
int kprintf(const char *f, ...) { (void)f; return 0; }
void wait_queue_init(wait_queue_t *q) { (void)q; }
void wait_queue_add(wait_queue_t *q, wait_queue_entry_t *e) { (void)q; (void)e; }
void wait_queue_remove(wait_queue_t *q, wait_queue_entry_t *e) { (void)q; (void)e; }
void wait_queue_wake_all(wait_queue_t *q) { (void)q; }
/* What each watched socket was told since the last look. */
static vfs_node_t watched[3];
static uint32_t told[3];
void epoll_notify_event(vfs_node_t *n, uint32_t e) {
  for (int i = 0; i < 3; i++)
    if (n == &watched[i]) told[i] |= e;
}
struct net_device *net_device_default_acquire(void) { return NULL; }
void net_device_put(struct net_device *d) { (void)d; }
int net_transmit(struct net_device *d, const void *p, size_t n) { return -1; }
bool rust_ipv6_parse_packet(const void *p, size_t n, void *o) { return 0; }

/* ---- the loopback queue ---- */
struct pkt { size_t len; uint8_t data[1600]; };
static struct pkt q[256];
static unsigned head, tail;
static bool push(const void *d, size_t n) {
  CHECK(n <= NET_FRAME_MAX && tail - head < 256);
  q[tail % 256].len = n;
  memcpy(q[tail++ % 256].data, d, n);
  return true;
}
bool net_rx_submit_loopback(const void *d, size_t n) { return push(d, n); }
static struct ipv4_config cfg4;
const struct ipv4_config *ipv4_get_config(void) { return &cfg4; }
#define LO 0x7f000001u
/* IPv4 packets here are only the two addresses and the segment. */
int ipv4_send_loopback(uint32_t s, uint32_t d, uint8_t proto, const void *p,
                       size_t n) {
  uint8_t b[1600] = {0x45};
  memcpy(b + 4, &s, 4);
  memcpy(b + 8, &d, 4);
  memcpy(b + 12, p, n);
  return push(b, n + 12) ? 0 : -105;
}
int ipv4_send_raw(uint32_t d, uint8_t proto, const void *p, size_t n) { return -101; }

static void deliver(unsigned i) {
  struct pkt p = q[i % 256];
  if (p.data[0] >> 4 == 6) {
    ipv6_receive_loopback(p.data, p.len);
    return;
  }
  uint32_t s, d;
  memcpy(&s, p.data + 4, 4);
  memcpy(&d, p.data + 8, 4);
  tcp_input_ipv4(s, d, p.data + 12, p.len - 12);
}
static void run(void) { while (head != tail) deliver(head++); }
/* Deliver everything waiting now, newest first. */
static void run_reversed(void) {
  unsigned from = head, to = tail;
  head = tail;
  while (to != from) deliver(--to);
}

/* ---- segment parsing, in place of the Rust parser ---- */
struct opts { uint16_t mss; uint8_t wscale; bool has_mss, has_wscale; };
struct seg {
  uint16_t sp, dp; uint32_t seq, ack; uint16_t wnd; uint8_t flags, pad;
  size_t hlen, plen; struct opts o;
};
static uint32_t sum(uint32_t x, const uint8_t *p, size_t n) {
  for (size_t i = 0; i < n; i++) x += i & 1 ? p[i] : p[i] << 8;
  while (x >> 16) x = (x & 0xffff) + (x >> 16);
  return x;
}
static uint32_t g32(const uint8_t *p) {
  return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}
static int parse(uint32_t pseudo, const uint8_t *p, size_t n, struct seg *o) {
  if (sum(pseudo + 6 + n, p, n) != 0xffff) return 2;
  memset(o, 0, sizeof(*o));
  o->sp = p[0] << 8 | p[1]; o->dp = p[2] << 8 | p[3];
  o->seq = g32(p + 4); o->ack = g32(p + 8);
  o->flags = p[13]; o->wnd = p[14] << 8 | p[15];
  o->hlen = (p[12] >> 4) * 4; o->plen = n - o->hlen;
  if (o->hlen == 28) {
    o->o = (struct opts){p[22] << 8 | p[23], p[27], true, true};
  }
  return 0;
}
int rust_tcp_parse_segment_v4(uint32_t s, uint32_t d, const uint8_t *p,
                              size_t n, struct seg *o) {
  return parse((s >> 16) + (s & 0xffff) + (d >> 16) + (d & 0xffff), p, n, o);
}
int rust_tcp_parse_segment_v6(const uint8_t *s, const uint8_t *d,
                              const uint8_t *p, size_t n, struct seg *o) {
  return parse(sum(sum(0, s, 16), d, 16), p, n, o);
}

/* ---- scenarios ---- */
#define PORT 8123
static wait_queue_t wq;
static struct tcp_tcb *listener(int backlog) {
  struct tcp_tcb *l = tcp_alloc();
  tcp_attach_socket(l, &wq, NULL);
  CHECK(tcp_bind(l, LO, PORT) == 0 && tcp_listen(l, backlog) == 0);
  return l;
}
static struct tcp_tcb *client(void) {
  struct tcp_tcb *c = tcp_alloc();
  tcp_attach_socket(c, &wq, NULL);
  tcp_set_nodelay(c, true);
  CHECK(tcp_active_open(c, LO, PORT) == 0);
  return c;
}
static struct tcp_tcb *accept_one(struct tcp_tcb *l) {
  struct tcp_tcb *s = tcp_accept(l, true, 0, &(int){0});
  if (s) tcp_attach_socket(s, &wq, NULL);
  return s;
}
static void expect(struct tcp_tcb *t, const char *want, size_t n) {
  char b[64];
  CHECK(tcp_recv(t, b, sizeof(b), true, false, 0) == (int)n);
  CHECK(!memcmp(b, want, n));
}
/* Handshake up to the client being connected; its bare ACK stays queued. */
static struct tcp_tcb *half_open(void) {
  struct tcp_tcb *c = client();
  deliver(head++); /* SYN */
  deliver(head++); /* SYN+ACK */
  CHECK(c->state == TCP_ESTABLISHED && tail - head == 1);
  return c;
}
static void early_data(void) {
  struct tcp_tcb *l = listener(8), *c = half_open();
  CHECK(tcp_send(c, "GET /", 5, true, 0) == 5);
  run_reversed();
  struct tcp_tcb *s = accept_one(l);
  CHECK(s);
  expect(s, "GET /", 5); /* at once, without a retransmission */
}
static void early_fin(void) {
  struct tcp_tcb *l = listener(8), *c = half_open();
  CHECK(tcp_close(c) == 0);
  run_reversed();
  run();
  struct tcp_tcb *s = accept_one(l);
  char b[8];
  CHECK(s && tcp_recv(s, b, sizeof(b), true, false, 0) == 0);
}
static void backlog(void) {
  struct tcp_tcb *l = listener(1), *a = half_open(), *b = client();
  /* Both handshakes are in progress before either can be queued. */
  l->syn_backlog = 0;
  now += 1100;
  run();
  tcp_timer_tick(now);
  run();
  CHECK(a->state == TCP_ESTABLISHED && b->state == TCP_ESTABLISHED);
  CHECK(tcp_send(b, "hello", 5, true, 0) == 5);
  run();
  CHECK(!b->error);
  struct tcp_tcb *first = accept_one(l), *s = NULL;
  CHECK(first && !accept_one(l));
  for (int i = 0; i < 400 && !s; i++) {
    now += 50;
    tcp_timer_tick(now);
    run();
    s = accept_one(l);
  }
  CHECK(s && !b->error);
  for (int i = 0; i < 400 && !tcp_rx_available(s); i++) {
    now += 50;
    tcp_timer_tick(now);
    run();
  }
  expect(s, "hello", 5);
}
static void half_close(void) {
  struct tcp_tcb *l = listener(8), *c = half_open();
  run();
  struct tcp_tcb *s = accept_one(l);
  CHECK(s && tcp_send(c, "ask", 3, true, 0) == 3);
  tcp_close(c); /* what shutdown(SHUT_WR) does */
  run();
  expect(s, "ask", 3);
  CHECK(s->state == TCP_CLOSE_WAIT && tcp_writable(s));
  CHECK(tcp_send(s, "answer", 6, true, 0) == 6);
  run();
  expect(c, "answer", 6);
  tcp_close(s);
  run();
  CHECK(tcp_send(s, "x", 1, true, 0) < 0);
}
/* Many short connections, all inside one TIME_WAIT period: more than the table
 * holds, and none may keep its buffers or make a new one fail. */
static void time_wait(void) {
  struct tcp_tcb *l = listener(8);
  size_t before = heap_used;
  for (int i = 0; i < TCP_MAX_CONNECTIONS + 500; i++) {
    struct tcp_tcb *c = client();
    run();
    struct tcp_tcb *s = accept_one(l);
    CHECK(s && tcp_send(c, "ping", 4, true, 0) == 4);
    run();
    expect(s, "ping", 4);
    struct tcp_tcb *first = i & 1 ? c : s, *last = i & 1 ? s : c;
    tcp_close(first), tcp_put(first);
    run();
    /* Stray data and a repeated FIN for a closed connection are harmless. */
    if (i % 3 == 0) CHECK(tcp_send(last, "late", 4, true, 0) != 0);
    tcp_close(last), tcp_put(last);
    run();
    CHECK(heap_used - before < 8u << 20);
  }
  now += 5000;
  for (int i = 0; i < 200; i++) tcp_timer_tick(now);
  CHECK(heap_used == before && tcp_active_count() == 1);
}
static void refused(void) {
  struct tcp_tcb *c = client();
  run();
  CHECK(c->error == 111);
}
static const uint8_t lo6[16] = {[15] = 1};
static struct tcp_tcb *client6(void) {
  struct tcp_tcb *c = tcp_alloc();
  tcp_attach_socket(c, &wq, NULL);
  CHECK(tcp_active_open6(c, lo6, PORT) == 0);
  return c;
}
static void ipv6(void) {
  static uint8_t big[20000], got[20000];
  struct tcp_tcb *l = tcp_alloc();
  ipv6_set_tcp_handler(tcp_input_ipv6);
  tcp_attach_socket(l, &wq, NULL);
  CHECK(tcp_bind6(l, lo6, PORT) == 0 && tcp_listen(l, 8) == 0);
  struct tcp_tcb *c = client6();
  run();
  struct tcp_tcb *s = accept_one(l);
  CHECK(c->state == TCP_ESTABLISHED && s);
  for (size_t i = 0; i < sizeof(big); i++) big[i] = i * 7;
  CHECK(tcp_send(c, big, sizeof(big), true, 0) == sizeof(big));
  run();
  CHECK(tcp_recv(s, got, sizeof(got), true, false, 0) == sizeof(got));
  CHECK(!memcmp(big, got, sizeof(got)));
}
static void ipv6_refused(void) {
  ipv6_set_tcp_handler(tcp_input_ipv6);
  struct tcp_tcb *c = client6();
  run();
  CHECK(c->error == 111);
}
static struct tcp_tcb *peer;
static void peer_writes(void) { CHECK(tcp_send(peer, "late", 4, true, 0) == 4); run(); }
static void peer_reads(void) {
  static char b[1 << 20];
  CHECK(tcp_recv(peer, b, sizeof(b), true, false, 0) > 0);
  run();
}
static void again(void) { run(); if (tcp_rx_available(peer)) peer_reads(); event = again; }
static void peer_connects(void) { client(); run(); }
static void signal_comes(void) { running->pending_signals = 1ull << 9; }
/* SO_RCVTIMEO and SO_SNDTIMEO: waits end at the deadline, not before, and an
 * event or a signal still ends them at once. */
static void timeouts(void) {
  struct tcp_tcb *l = listener(8);
  struct thread *me = kmalloc(sizeof(*me));
  int err;
  memset(me, 0, sizeof(*me));
  me->state = THREAD_RUNNING;
  running = host_cpu.current_thread = me;
#define EXPIRES(call, ms)                                                      \
  do {                                                                         \
    uint64_t t0 = now, end = now + (ms);                                       \
    sleeps = 0;                                                                \
    CHECK((call) == -11 && now - t0 == (ms) && sleeps == 1);                   \
    CHECK(me->state == THREAD_RUNNING && !me->wakeup_ticks);                   \
  } while (0)
#define NOW(call, want)                                                        \
  do {                                                                         \
    uint64_t t0 = now, end = now + 700;                                        \
    CHECK((call) == (want) && now - t0 == 5);                                  \
  } while (0)
  EXPIRES((tcp_accept(l, false, end, &err), err), 250);
  event = peer_connects;
  uint64_t t0 = now;
  struct tcp_tcb *s = tcp_accept(l, false, now + 700, &err);
  CHECK(s && now == t0 + 5);
  tcp_attach_socket(s, &wq, NULL);
  peer = client();
  run();
  tcp_put(s);
  s = accept_one(l);
  CHECK(s);
  static char big[1 << 20];
  char b[8];
  EXPIRES(tcp_recv(s, b, 8, false, false, end), 300);
  event = peer_writes;
  NOW(tcp_recv(s, b, 8, false, false, end), 4);
  event = peer_writes;
  NOW(tcp_recv(s, b, 8, false, false, 0), 4);
  event = signal_comes;
  NOW(tcp_recv(s, b, 8, false, false, end), -4);
  me->pending_signals = 0;
  while (tcp_send(s, big, sizeof(big), true, 0) > 0) run();
  EXPIRES(tcp_send(s, big, 100, false, end), 400);
  event = signal_comes;
  NOW(tcp_send(s, big, 100, false, end), -4);
  me->pending_signals = 0;
  event = peer_reads;
  NOW(tcp_send(s, big, 100, false, end), 100);
  /* More than fits: wait and send all of it, or report what went out. */
  sleeps = 0;
  event = again;
  CHECK(tcp_send(s, big, sizeof(big), false, 0) == sizeof(big) && sleeps > 2);
  event = NULL;
  while (tcp_send(s, big, sizeof(big), true, 0) > 0) run();
  peer_reads();
  t0 = now;
  int part = tcp_send(s, big, sizeof(big), false, now + 200);
  CHECK(part > 0 && part < (int)sizeof(big) && now == t0 + 200);
  peer_reads();
  event = signal_comes;
  part = tcp_send(s, big, sizeof(big), false, 0);
  CHECK(part > 0 && part < (int)sizeof(big));
  me->pending_signals = 0;
  running = host_cpu.current_thread = NULL;
}
/* The same answers as inet_poll(). */
static int bits(struct tcp_tcb *t) {
  int r = 0;
  if (!t) return 0;
  switch (t->state) {
  case TCP_LISTEN: return tcp_accept_pending(t) ? 1 : 0;
  case TCP_SYN_SENT: case TCP_SYN_RECEIVED: return t->error ? 8 | 4 : 0;
  case TCP_ESTABLISHED: case TCP_CLOSE_WAIT:
    r = (tcp_readable(t) ? 1 : 0) | (tcp_writable(t) ? 4 : 0);
    if (t->state == TCP_CLOSE_WAIT) r |= 0x2000 | 1;
    break;
  case TCP_RESET: return 8 | 0x10 | 1 | 4;
  case TCP_FIN_WAIT_1: case TCP_FIN_WAIT_2: r = tcp_readable(t) ? 1 : 0; break;
  default: r = 0x10 | (tcp_readable(t) ? 1 : 0) | (t->error ? 4 : 0);
  }
  return r | (t->error ? 8 : 0);
}
/* An edge-triggered watcher only sees what is announced: whatever poll newly
 * reports after a step must have been passed to epoll_notify_event(). */
static void announce(void) {
  static char big[1 << 17];
  for (int round = 0; round < 3000; round++) {
    head = tail = 0;
    struct tcp_tcb *t[3] = {listener(2), tcp_alloc(), NULL};
    tcp_attach_socket(t[0], &wq, &watched[0]);
    tcp_attach_socket(t[1], &wq, &watched[1]);
    bool shut[3] = {0};
    for (int k = 0; k < 120; k++) {
      int before[3], i = 1 + rand() % 2, op = k ? rand() % 16 : -1;
      for (int w = 0; w < 3; w++) before[w] = bits(t[w]);
      memset(told, 0, sizeof(told));
      if (op == -1) {
        CHECK(tcp_active_open(t[1], LO, round % 8 ? PORT : PORT + 1) == 0);
      } else if (op < 8) {
        if (tail - head > 1 && rand() % 4 == 0) {
          struct pkt p = q[head % 256];
          q[head % 256] = q[(head + 1) % 256];
          q[(head + 1) % 256] = p;
        }
        if (head != tail) deliver(head++);
      } else if (op < 11) {
        if (t[i] && tail - head < 100) tcp_send(t[i], big, 1 + rand() % (rand() % 2 ? 100 : sizeof(big)), true, 0);
      } else if (op < 13) {
        if (t[i] && t[i]->state >= TCP_ESTABLISHED) tcp_recv(t[i], big, 1 + rand() % sizeof(big), true, false, 0);
      } else if (op == 13) {
        if (!t[2] && (t[2] = accept_one(t[0]))) {
          tcp_attach_socket(t[2], &wq, &watched[2]);
          before[2] = ~0; /* EPOLL_CTL_ADD looks by itself */
        }
      } else if (op == 14) {
        if (rand() % 3) { if (t[i]) tcp_set_sndbuf(t[i], 1024u << rand() % 9); }
        else if (t[i] && !shut[i] && k > 40) { shut[i] = true; tcp_close(t[i]); }
      } else {
        now += rand() % 4 ? 50 : 3000;
        tcp_timer_tick(now);
      }
      for (int w = 0; w < 3; w++) {
        int rose = bits(t[w]) & ~before[w];
        if (rose & ~told[w])
          printf("round %d step %d op %d socket %d state %d: %#x announced %#x\n",
                 round, k, op, w, t[w]->state, rose, told[w]);
        CHECK(!(rose & ~told[w]));
      }
      if (tail - head > 150) run();
    }
    for (int w = 0; w < 3; w++) if (t[w]) tcp_abort(t[w]), tcp_put(t[w]);
  }
}
int main(int argc, char **argv) {
  struct { const char *n; void (*f)(void); } t[] = {
      {"early_data", early_data}, {"early_fin", early_fin},
      {"backlog", backlog},       {"half_close", half_close},
      {"refused", refused},       {"time_wait", time_wait},
      {"ipv6", ipv6},             {"timeouts", timeouts},
      {"ipv6_refused", ipv6_refused}, {"announce", announce}};
  name = argv[1];
  for (unsigned i = 0; i < sizeof(t) / sizeof(*t); i++)
    if (!strcmp(name, t[i].n)) {
      t[i].f();
      printf("%s: PASS\n", name);
      return 0;
    }
  return 2;
}
