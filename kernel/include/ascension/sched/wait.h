#ifndef SCHED_WAIT_H
#define SCHED_WAIT_H

#include "lock/spinlock.h"
#include <stdint.h>

struct thread;

struct wait_queue;

typedef struct wait_queue_entry {
  struct thread *thread;
  struct wait_queue *wq;
  struct wait_queue_entry *next;
  struct wait_queue_entry *thread_next;
  struct wait_queue_entry *thread_prev;
} wait_queue_entry_t;

typedef struct wait_queue {
  spinlock_t lock;
  wait_queue_entry_t *head;
} wait_queue_t;

void wait_queue_init(wait_queue_t *wq);
void wait_queue_add(wait_queue_t *wq, wait_queue_entry_t *entry);
void wait_queue_add_tail(wait_queue_t *wq, wait_queue_entry_t *entry);
void wait_queue_remove(wait_queue_t *wq, wait_queue_entry_t *entry);
/* Queue t on entries[i].wq (set by the caller) for each i < count. The caller
 * keeps interrupts masked, so t cannot die with only some entries linked. */
void wait_queue_add_batch(struct thread *t, wait_queue_entry_t *entries,
                              uint64_t count);
/* Undo wait_queue_add_batch() with the same entries and count. */
void wait_queue_remove_batch(struct thread *t, wait_queue_entry_t *entries,
                                 uint64_t count);
void wait_queue_cleanup_thread(struct thread *t);
void wait_queue_wake_all(wait_queue_t *wq);
void wait_queue_wake_one(wait_queue_t *wq);

/* Publish ownership and wake the oldest live waiter while its queue lock
 * still protects the thread from cleanup/reaping. publish must not sleep or
 * acquire this queue's lock. Returns false when no live waiter exists. */
bool wait_queue_handoff(wait_queue_t *wq,
                        void (*publish)(struct thread *, void *), void *arg);

#endif
