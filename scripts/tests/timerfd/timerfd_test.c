#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rbtree.h"

/* What the kernel provides. Locks check their order and balance. */
typedef struct { int held; } spinlock_t;
#define SPINLOCK_INIT {0}
static int ctx_locks, fails; static bool busy;
#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); if (++fails > 5) exit(1); } } while (0)
static void spinlock_init(spinlock_t *l) { l->held = 0; }
static void spinlock_acquire(spinlock_t *l);
static void spinlock_release(spinlock_t *l);
static bool spinlock_try_acquire(spinlock_t *l) { if (busy) return false; spinlock_acquire(l); return true; }
typedef struct { int wakes; } wait_queue_t;
typedef struct { void *thread, *next, *wq, *thread_next, *thread_prev; } wait_queue_entry_t;
typedef struct vfs_node { uint32_t flags; void *device; void *read, *poll, *close; const void *ops; void *wait_queue; int refs, events; } vfs_node_t;
struct files { vfs_node_t *fds[4096]; uint64_t fd_offsets[4096]; uint32_t fd_flags[4096]; };
struct thread { struct files *files; int state; uint32_t current_io_flags; };
#define IO_FLAGS_VALID (1u << 31)
static struct files files; static struct thread self = {&files, 0, 0};
enum { THREAD_BLOCKED, THREAD_RUNNING, POLLIN = 1, FS_FILE = 1, FS_POLL_NOTIFIES = 0x8000, O_NONBLOCK = 0x800, FD_FLAGS_CLOEXEC_BIT = 1 << 24 };
static const int aio_anon_node_ops;
static uint64_t now_ns = 5000000000ull, armed; static int next_fd = 3, tick_calls;
static uint64_t lapic_timer_get_ns(void) { return now_ns; }
static uint64_t lapic_timer_get_ms(void) { return now_ns / 1000000; }
static void lapic_timer_rearm_if_earlier(uint64_t ms) { if (!armed || ms < armed) armed = ms; }
uint64_t rtc_get_boot_timestamp(void); uint64_t rtc_get_boot_timestamp(void) { return 1700000000; }
static struct thread *sched_get_current(void) { return &self; }
static uint32_t thread_fd_capacity(struct thread *t) { (void)t; return 4096; }
static bool thread_has_pending_signal(struct thread *t) { (void)t; return false; }
static void sched_yield(void) { abort(); }
static void wait_queue_init(wait_queue_t *q) { q->wakes = 0; }
static void wait_queue_add(wait_queue_t *q, wait_queue_entry_t *e) { (void)q; (void)e; }
static void wait_queue_remove(wait_queue_t *q, wait_queue_entry_t *e) { (void)q; (void)e; }
static void wait_queue_wake_all(wait_queue_t *q) { q->wakes++; }
static void epoll_notify_event(vfs_node_t *n, uint32_t ev) { CHECK(!ctx_locks); n->events += ev == POLLIN; }
static void vfs_node_init(vfs_node_t *n) { memset(n, 0, sizeof *n); n->refs = 1; }
static void vfs_close(vfs_node_t *n) { if (--n->refs) return; if (n->close) ((void (*)(vfs_node_t *))n->close)(n); free(n); }
static vfs_node_t *fd_node_get(struct thread *t, uint64_t fd) { if (fd >= 4096 || !t->files->fds[fd]) return NULL; t->files->fds[fd]->refs++; return t->files->fds[fd]; }
static int alloc_fd(struct thread *t) { (void)t; return next_fd < 4096 ? next_fd++ : -1; }
static void fd_release_reserved(struct thread *t, int fd) { (void)t; (void)fd; }
static bool is_user_range(const void *p, size_t n) { (void)n; return (uintptr_t)p > 4096; }
static size_t copy_from_user(void *d, const void *s, size_t n) { CHECK(!ctx_locks); memcpy(d, s, n); return 0; }
static size_t copy_to_user(void *d, const void *s, size_t n) { CHECK(!ctx_locks); memcpy(d, s, n); return 0; }
#define kmalloc malloc
#define kfree free

#include "timerfd.inc"

static void spinlock_acquire(spinlock_t *l) { CHECK(!l->held); if (l == &timerfd_lock) CHECK(!ctx_locks); else ctx_locks++; l->held = 1; }
static void spinlock_release(spinlock_t *l) { CHECK(l->held); if (l != &timerfd_lock) ctx_locks--; l->held = 0; }

#define N 1500
static struct { uint64_t due, every, count; } m[N];
static int fd[N];
static uint32_t rnd(uint32_t n) { static uint32_t x = 1; x = x * 1103515245u + 12345u; return (x >> 8) % n; }
static uint64_t ms(void) { return now_ns / 1000000; }
static void close_fd(int f) { vfs_node_t *n = files.fds[f]; files.fds[f] = NULL; vfs_close(n); }
static uint64_t set(int f, uint64_t vs, uint64_t vn, uint64_t is, uint64_t in, int abs, struct itimerspec *old) {
  struct itimerspec v = {is, in, vs, vn}; return sys_timerfd_settime(f, abs, (uintptr_t)&v, (uintptr_t)old, 0, 0); }
static uint64_t take(int f) { uint64_t v = 0; uint32_t r = timerfd_read(files.fds[f], 0, 8, (uint8_t *)&v); return r == 8 ? v : 0; }
/* The hardware: ticks only when armed, and every tick uses up the arming. */
static void pass(uint64_t until) {
  while (armed && armed <= until) { if (armed > ms()) now_ns = armed * 1000000; armed = 0; tick_calls++; timerfd_tick(); }
  now_ns = until * 1000000; }

int main(void) {
  for (int i = 0; i < N; i++) { fd[i] = sys_timerfd_create(1, TFD_NONBLOCK, 0, 0, 0, 0); CHECK(fd[i] >= 3); }
  timerfd_tick(); CHECK(!armed); /* nothing armed: no wake-ups */
  /* all at once: more than one batch, each exactly once */
  for (int i = 0; i < N; i++) CHECK(!set(fd[i], 0, 50000000, 0, 0, 0, NULL));
  pass(ms() + 49); for (int i = 0; i < N; i++) CHECK(!take(fd[i]));
  pass(ms() + 1 + N / 64 + 1); for (int i = 0; i < N; i++) { CHECK(take(fd[i]) == 1); CHECK(files.fds[fd[i]]->events == 1); }
  CHECK(!armed && !timerfd_tree.rb_node); tick_calls = 0; pass(ms() + 1000); CHECK(!tick_calls);
  /* random use against the list */
  for (int step = 0; step < 60000; step++) {
    int i = rnd(N); uint64_t t = ms();
    switch (rnd(8)) {
    case 0: case 1: case 2: { uint64_t v = rnd(4) ? 1 + rnd(400) : 0, e = rnd(2) ? 1 + rnd(90) : 0; bool abs = v && rnd(3) == 0; struct itimerspec old;
      uint64_t arg = abs ? t + v : v; CHECK(!set(fd[i], arg / 1000, arg % 1000 * 1000000, 0, e * 1000000, abs, &old));
      uint64_t left = old.it_value_sec * 1000 + old.it_value_nsec / 1000000; CHECK(left == (m[i].due ? m[i].due - t : 0) && old.it_interval_nsec == m[i].every * 1000000);
      m[i].due = v ? t + v : 0; m[i].every = e; m[i].count = 0; break; }
    case 3: { struct itimerspec c; CHECK(!sys_timerfd_gettime(fd[i], (uintptr_t)&c, 0, 0, 0, 0)); CHECK(c.it_value_sec * 1000 + c.it_value_nsec / 1000000 == (m[i].due ? m[i].due - t : 0)); break; }
    case 4: close_fd(fd[i]); next_fd = fd[i]; fd[i] = sys_timerfd_create(1, TFD_NONBLOCK, 0, 0, 0, 0); memset(&m[i], 0, sizeof m[i]); break;
    case 5: CHECK(take(fd[i]) == m[i].count); m[i].count = 0; break;
    default: { uint64_t to = t + rnd(6); /* few enough at a time to stay within one batch */
      for (uint64_t at = t + 1; at <= to; at++) for (int k = 0; k < N; k++) if (m[k].due && m[k].due <= at) { m[k].count++; m[k].due = m[k].every ? m[k].due + m[k].every : 0; }
      for (uint64_t at = t + 1; at <= to; at++) { pass(at); while (timerfd_next_ms && timerfd_next_ms <= at) timerfd_tick(); } } }
    CHECK(rb_validate_tree(&timerfd_tree));
  }
  for (int i = 0; i < N; i++) CHECK(take(fd[i]) == m[i].count);
  for (int i = 1; i < N; i++) close_fd(fd[i]);
  /* late tick counts every period; a busy lock only delays */
  int f = fd[0]; armed = 0; CHECK(!set(f, 0, 10000000, 0, 10000000, 0, NULL)); now_ns += 105000000; busy = true; timerfd_tick(); CHECK(armed && !take(f)); busy = false; timerfd_tick(); CHECK(take(f) == 10);
  now_ns += 10000000000ull; int woken = files.fds[f]->events; timerfd_tick(); CHECK(take(f) == 1000 && files.fds[f]->events == woken + 1); /* after a long stall, in one go */
  /* wall clock, the past, huge and wrong values */
  CHECK(!set(f, 1, 0, 0, 0, 1, NULL)); CHECK(timerfd_next_ms == ms() + 1);
  int w = (next_fd = 3000, sys_timerfd_create(0, TFD_NONBLOCK, 0, 0, 0, 0)); CHECK(!set(w, 1700000000 + ms() / 1000 + 2, 0, 0, 0, 1, NULL));
  struct itimerspec c; sys_timerfd_gettime(w, (uintptr_t)&c, 0, 0, 0, 0); CHECK(c.it_value_sec == 1 || c.it_value_sec == 2);
  CHECK(!set(f, INT64_MAX, 0, INT64_MAX, 0, 0, NULL)); armed = 0; timerfd_tick(); CHECK(!take(f));
  CHECK(!set(f, 0, 1, INT64_MAX, 999999999, 0, NULL)); now_ns += 5000000; timerfd_tick(); CHECK(take(f) == 1);
  CHECK(set(f, 0, 1000000000, 0, 0, 0, NULL) == (uint64_t)-22); CHECK(set(f, -1ull, 0, 0, 0, 0, NULL) == (uint64_t)-22);
  CHECK(set(4000, 1, 0, 0, 0, 0, NULL) == (uint64_t)-9);
  vfs_node_t *other = malloc(sizeof *other); vfs_node_init(other); files.fds[4001] = other;
  CHECK(set(4001, 1, 0, 0, 0, 0, NULL) == (uint64_t)-22 && other->refs == 1); CHECK(sys_timerfd_gettime(4001, (uintptr_t)&c, 0, 0, 0, 0) == (uint64_t)-22);
  close_fd(4001); close_fd(f); close_fd(w); CHECK(!timerfd_tree.rb_node && !timerfd_next_ms);
  CHECK(!ctx_locks); puts(fails ? "FAIL" : "timerfd: PASS"); return !!fails; }
