#include <ascension/sched/wait.h>
#include "../../lock/lockdiag.h"
#include "hal/hal.h"
#include <ascension/mm/heap.h>
#include <ascension/sched/sched.h>
#include <stddef.h>

void wait_queue_init(wait_queue_t *wq) {
  if (!wq)
    return;
  spinlock_init(&wq->lock);
  wq->head = NULL;
}

/* Wait-queue entry pointers must live in kernel space.  A user-space-looking
 * value in a list means the queue or an entry was reused after being freed
 * (destroy paths wake waiters and then free the queue), and chasing that
 * pointer would fault the kernel in the middle of process teardown.  Stop the
 * walk instead of dereferencing it. */
static inline bool wq_entry_ptr_sane(const void *p) {
  return (uint64_t)p >= 0xFFFF800000000000ULL;
}

void wait_queue_add(wait_queue_t *wq, wait_queue_entry_t *entry) {
  if (!wq || !entry)
    return;

  entry->wq = wq;
  struct thread *t = entry->thread;

  LOCKDIAG_WQ_LOCK(wq);
  entry->next = wq->head;
  wq->head = entry;
  LOCKDIAG_WQ_UNLOCK(wq);
  LOCKDIAG_STAT(wq_adds, 1);

  if (t) {
    spinlock_acquire(&t->wait_entries_lock);
    entry->thread_next = t->wait_entries_head;
    entry->thread_prev = NULL;
    if (t->wait_entries_head)
      t->wait_entries_head->thread_prev = entry;
    t->wait_entries_head = entry;
    spinlock_release(&t->wait_entries_lock);
  }
}

/* FIFO append for queues whose wakeups must respect arrival order (journal
 * ownership handoff): wait_queue_wake_one takes from the head, and
 * wait_queue_handoff hands the head entry to its owner. Without an ordered
 * append a fresh arrival landing at the head could jump a long queue. */
void wait_queue_add_tail(wait_queue_t *wq, wait_queue_entry_t *entry) {
  if (!wq || !entry)
    return;

  entry->wq = wq;
  struct thread *t = entry->thread;

  LOCKDIAG_WQ_LOCK(wq);
  entry->next = NULL;
  wait_queue_entry_t **pp = &wq->head;
  while (*pp) {
    if (!wq_entry_ptr_sane(*pp))
      break; /* corrupt list: append at the last plausible node */
    pp = &(*pp)->next;
  }
  *pp = entry;
  LOCKDIAG_WQ_UNLOCK(wq);
  LOCKDIAG_STAT(wq_adds, 1);

  if (t) {
    spinlock_acquire(&t->wait_entries_lock);
    entry->thread_next = t->wait_entries_head;
    entry->thread_prev = NULL;
    if (t->wait_entries_head)
      t->wait_entries_head->thread_prev = entry;
    t->wait_entries_head = entry;
    spinlock_release(&t->wait_entries_lock);
  }
}

/* Take the entry off its queue, unless a waker already did. */
static inline void wq_unlink_entry(wait_queue_entry_t *entry) {
  /* Pairs with the release store in wait_queue_wake_all(). */
  wait_queue_t *queue = __atomic_load_n(&entry->wq, __ATOMIC_ACQUIRE);
  if (!queue)
    return;

  LOCKDIAG_WQ_LOCK(queue);
  wait_queue_entry_t **pp = &queue->head;
  while (*pp) {
    wait_queue_entry_t *curr = *pp;
    if (!wq_entry_ptr_sane(curr))
      break; /* corrupt list: leave it alone rather than fault */
    if (curr == entry) {
      *pp = entry->next;
      break;
    }
    pp = &curr->next;
  }
  entry->next = NULL;
  entry->wq = NULL;
  LOCKDIAG_WQ_UNLOCK(queue);
}

void wait_queue_remove(wait_queue_t *wq, wait_queue_entry_t *entry) {
  if (!entry)
    return;

  /* Trust entry->wq, not the caller's argument.  Wakers unlink entries and
   * clear entry->wq before the owning object can free the queue; the caller's
   * `wq` is frequently read after the wake, so it may already be dangling.
   * entry->wq == NULL means "not on any queue anymore": only the thread-list
   * link below is left to clear. */
  (void)wq;
  wq_unlink_entry(entry);

  struct thread *t = entry->thread;
  if (t) {
    spinlock_acquire(&t->wait_entries_lock);
    if (entry->thread_prev)
      entry->thread_prev->thread_next = entry->thread_next;
    else if (t->wait_entries_head == entry)
      t->wait_entries_head = entry->thread_next;

    if (entry->thread_next)
      entry->thread_next->thread_prev = entry->thread_prev;

    entry->thread_prev = NULL;
    entry->thread_next = NULL;
    spinlock_release(&t->wait_entries_lock);
  }
}

void wait_queue_add_batch(struct thread *t, wait_queue_entry_t *entries,
                              uint64_t count) {
  if (!count)
    return;

  for (uint64_t i = 0; i < count; i++) {
    wait_queue_entry_t *entry = &entries[i];
    wait_queue_t *wq = entry->wq;
    entry->thread = t;
    entry->thread_prev = i ? entry - 1 : NULL;
    entry->thread_next = entry + 1;
    LOCKDIAG_WQ_LOCK(wq);
    entry->next = wq->head;
    wq->head = entry;
    LOCKDIAG_WQ_UNLOCK(wq);
  }
  LOCKDIAG_STAT(wq_adds, count);

  wait_queue_entry_t *last = &entries[count - 1];
  spinlock_acquire(&t->wait_entries_lock);
  last->thread_next = t->wait_entries_head;
  if (last->thread_next)
    last->thread_next->thread_prev = last;
  t->wait_entries_head = entries;
  spinlock_release(&t->wait_entries_lock);
}

void wait_queue_remove_batch(struct thread *t, wait_queue_entry_t *entries,
                                 uint64_t count) {
  if (!count)
    return;

  for (uint64_t i = 0; i < count; i++)
    wq_unlink_entry(&entries[i]);

  /* New entries only go to the head of the thread's list, so the batch is
   * still in one piece. */
  spinlock_acquire(&t->wait_entries_lock);
  wait_queue_entry_t *prev = entries[0].thread_prev;
  wait_queue_entry_t *next = entries[count - 1].thread_next;
  if (prev)
    prev->thread_next = next;
  else
    t->wait_entries_head = next;
  if (next)
    next->thread_prev = prev;
  spinlock_release(&t->wait_entries_lock);
}

void wait_queue_cleanup_thread(struct thread *t) {
  if (!t)
    return;

  spinlock_acquire(&t->wait_entries_lock);
  wait_queue_entry_t *curr = t->wait_entries_head;
  t->wait_entries_head = NULL;
  spinlock_release(&t->wait_entries_lock);

  while (curr) {
    wait_queue_entry_t *next = curr->thread_next;
    curr->thread_prev = NULL;
    curr->thread_next = NULL;
    wait_queue_t *wq = curr->wq;
    if (wq) {
      LOCKDIAG_WQ_LOCK(wq);
      wait_queue_entry_t **pp = &wq->head;
      while (*pp) {
        wait_queue_entry_t *p = *pp;
        if (!wq_entry_ptr_sane(p))
          break; /* queue memory was reused after a free: stop walking it */
        if (p == curr) {
          *pp = curr->next;
          break;
        }
        pp = &p->next;
      }
      curr->next = NULL;
      curr->thread = NULL;
      curr->wq = NULL;
      LOCKDIAG_WQ_UNLOCK(wq);
    }
    curr = next;
  }
}

void wait_queue_wake_all(wait_queue_t *wq) {
  if (!wq)
    return;

  hal_irq_state_t rflags = hal_irq_save();
  LOCKDIAG_WQ_LOCK(wq);

  /* Detach every entry and clear its back-pointer before waking it: destroy
   * paths (e.g. socket_destroy(), eventfd_close()) free the queue as soon as
   * this returns, so a woken thread that reaches wait_queue_remove() later
   * must not touch this queue.  The wake still happens under the lock so a
   * concurrent sched_reap_thread()/wait_queue_cleanup_thread() cannot free the
   * thread between the detach and sched_wakeup(). */
  wait_queue_entry_t *curr = wq->head;
  wq->head = NULL;

  while (curr) {
    if (!wq_entry_ptr_sane(curr))
      break; /* corrupt/dangling list: stop rather than fault the kernel */
    wait_queue_entry_t *next = curr->next;
    struct thread *t = curr->thread;
    curr->next = NULL;
    /* Last access: once wq is NULL the sleeper may drop its stack frame
     * without taking the queue lock. */
    __atomic_store_n(&curr->wq, NULL, __ATOMIC_RELEASE);
    if (t && t->state != THREAD_DEAD && t->state != THREAD_ZOMBIE) {
      t->wakeup_ticks = 0;
      sched_wakeup(t);
      LOCKDIAG_STAT(wq_wakes, 1);
    }
    curr = next;
  }

  LOCKDIAG_WQ_UNLOCK(wq);
  hal_irq_restore(rflags);
}

void wait_queue_wake_one(wait_queue_t *wq) {
  if (!wq)
    return;

  hal_irq_state_t rflags = hal_irq_save();
  LOCKDIAG_WQ_LOCK(wq);

  /* Unlink the entry being woken and clear its back-pointer before the lock is
   * dropped, for the same reason wake_all() does: the owner may free the queue
   * the moment we return.  Waking under the lock keeps the thread pointer safe
   * against a concurrent wait_queue_cleanup_thread(). */
  wait_queue_entry_t **pp = &wq->head;
  while (*pp) {
    wait_queue_entry_t *curr = *pp;
    if (!wq_entry_ptr_sane(curr))
      break; /* corrupt/dangling list: stop rather than fault the kernel */
    struct thread *t = curr->thread;
    if (t && t->state != THREAD_DEAD && t->state != THREAD_ZOMBIE) {
      *pp = curr->next;
      curr->next = NULL;
      __atomic_store_n(&curr->wq, NULL, __ATOMIC_RELEASE); /* as in wake_all */
      t->wakeup_ticks = 0;
      sched_wakeup(t);
      LOCKDIAG_STAT(wq_wakes, 1);
      break;
    }
    pp = &curr->next;
  }

  LOCKDIAG_WQ_UNLOCK(wq);
  hal_irq_restore(rflags);
}

bool wait_queue_handoff(wait_queue_t *wq,
                        void (*publish)(struct thread *, void *), void *arg) {
  if (!wq || !publish)
    return false;

  hal_irq_state_t rflags = hal_irq_save();
  LOCKDIAG_WQ_LOCK(wq);

  /* Keep selection, publication and wake protected against both local
   * preemption and remote cleanup. Returning a detached thread pointer lets
   * the reaper free it before the caller publishes ownership or wakes it. */
  bool result = false;
  wait_queue_entry_t **pp = &wq->head;
  while (*pp) {
    wait_queue_entry_t *curr = *pp;
    if (!wq_entry_ptr_sane(curr))
      break; /* corrupt/dangling list: stop rather than fault the kernel */
    struct thread *t = curr->thread;
    if (t && t->state != THREAD_DEAD && t->state != THREAD_ZOMBIE) {
      *pp = curr->next;
      curr->next = NULL;
      publish(t, arg);
      t->wakeup_ticks = 0;
      sched_wakeup(t);
      /* Leave the back-pointer intact until the last use of t: cleanup
       * must still take this lock if it finds the detached entry through
       * the thread's entry list while publication/wake is in progress. */
      curr->wq = NULL;
      result = true;
      break;
    }
    pp = &curr->next;
  }

  LOCKDIAG_WQ_UNLOCK(wq);
  hal_irq_restore(rflags);
  return result;
}
