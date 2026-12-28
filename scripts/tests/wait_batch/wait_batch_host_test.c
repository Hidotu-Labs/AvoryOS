/* Entries live on the poller's stack, so nobody may touch one after it was
 * removed. The queue lock is a real lock and each frame is freed after use. */
#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef pthread_mutex_t spinlock_t;
#define spinlock_acquire pthread_mutex_lock
#define spinlock_release pthread_mutex_unlock
typedef int hal_irq_state_t;
#define hal_irq_save() 0
#define hal_irq_restore(f) ((void)(f))
#define LOCKDIAG_WQ_LOCK(q) pthread_mutex_lock(&(q)->lock)
#define LOCKDIAG_WQ_UNLOCK(q) pthread_mutex_unlock(&(q)->lock)
#define LOCKDIAG_STAT(...)
#define wq_entry_ptr_sane(p) ((p) != NULL)
enum { THREAD_RUNNING, THREAD_BLOCKED, THREAD_DEAD, THREAD_ZOMBIE };
/* Two wakers may both clear wakeup_ticks; the kernel relies on that. */
struct thread { int state; _Atomic uint64_t wakeup_ticks; struct wait_queue_entry *wait_entries_head; spinlock_t wait_entries_lock; int woken; };
typedef struct wait_queue_entry { struct thread *thread; struct wait_queue_entry *next; struct wait_queue *wq; struct wait_queue_entry *thread_next, *thread_prev; } wait_queue_entry_t;
typedef struct wait_queue { wait_queue_entry_t *head; spinlock_t lock; } wait_queue_t;
static void sched_wakeup(struct thread *t) { __atomic_store_n(&t->woken, 1, __ATOMIC_RELEASE); }
#include "real.inc"

enum { QUEUES = 5, WAITERS = 3, ROUNDS = 30000 };
static wait_queue_t q[QUEUES];
static bool stop;
static void *waker(void *x) {
  for (unsigned i = (uintptr_t)x; !__atomic_load_n(&stop, __ATOMIC_RELAXED); i++) {
    if (i % 3) wait_queue_wake_all(&q[i % QUEUES]); else wait_queue_wake_one(&q[i % QUEUES]);
  }
  return NULL;
}
static bool listed(wait_queue_t *w, wait_queue_entry_t *e) {
  bool found = false;
  pthread_mutex_lock(&w->lock);
  for (wait_queue_entry_t *c = w->head; c; c = c->next) found |= c == e;
  pthread_mutex_unlock(&w->lock);
  return found;
}
static void *waiter(void *x) {
  struct thread t = {.wait_entries_lock = PTHREAD_MUTEX_INITIALIZER};
  wait_queue_entry_t outer = {.thread = &t};
  unsigned r = (uintptr_t)x;
  for (int i = 0; i < ROUNDS; i++) {
    r = r * 1103515245 + 12345;
    unsigned n = (r >> 16) % (QUEUES + 1);
    bool around = r >> 30 & 1, inside = r >> 29 & 1;
    if (around) wait_queue_add(&q[0], &outer);
    wait_queue_entry_t *e = malloc((n + 1) * sizeof *e), nested = {.thread = &t};
    for (unsigned k = 0; k < n; k++) e[k].wq = &q[(k + r) % QUEUES];
    wait_queue_add_batch(&t, e, n);
    /* A driver's poll handler may sleep on a queue of its own meanwhile. */
    if (inside) { wait_queue_add(&q[1], &nested); wait_queue_remove(&q[1], &nested); }
    wait_queue_remove_batch(&t, e, n);
    for (unsigned k = 0; k < n; k++) assert(!listed(&q[(k + r) % QUEUES], &e[k]));
    free(e);
    assert(t.wait_entries_head == (around ? &outer : NULL));
    if (around) { wait_queue_remove(&q[0], &outer); outer = (wait_queue_entry_t){.thread = &t}; }
    assert(!t.wait_entries_head);
  }
  return NULL;
}
int main(void) {
  pthread_t w[2], t[WAITERS];
  for (int i = 0; i < QUEUES; i++) pthread_mutex_init(&q[i].lock, NULL);
  /* One waiter, one queue: a wake-up must reach a queued thread. */
  struct thread me = {.wait_entries_lock = PTHREAD_MUTEX_INITIALIZER};
  wait_queue_entry_t e[2] = {{.wq = &q[0]}, {.wq = &q[1]}};
  wait_queue_add_batch(&me, e, 2);
  wait_queue_wake_all(&q[1]);
  assert(me.woken && !e[1].wq && e[0].wq);
  wait_queue_remove_batch(&me, e, 2);
  assert(!q[0].head && !q[1].head && !me.wait_entries_head);
  for (long i = 0; i < 2; i++) pthread_create(&w[i], NULL, waker, (void *)i);
  for (long i = 0; i < WAITERS; i++) pthread_create(&t[i], NULL, waiter, (void *)(i + 1));
  for (int i = 0; i < WAITERS; i++) pthread_join(t[i], NULL);
  __atomic_store_n(&stop, true, __ATOMIC_RELAXED);
  for (int i = 0; i < 2; i++) pthread_join(w[i], NULL);
  for (int i = 0; i < QUEUES; i++) assert(!q[i].head);
  printf("wait_batch: PASS\n");
}
