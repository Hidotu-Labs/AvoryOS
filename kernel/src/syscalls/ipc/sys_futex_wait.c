#include "sys_futex_internal.h"

/* Deliver claimed wakes and drop their claims.  Callers keep interrupts masked
 * from the claim until the last delivery, so a claim is never held across a
 * preemption and the reaper's wait is bounded by one sched_wakeup(). */
void futex_wake_deliver(struct futex_wake_batch *batch) {
  for (uint32_t i = 0; i < batch->count; i++) {
    struct thread *t = batch->threads[i];
    sched_wakeup(t);
    __atomic_sub_fetch(&t->futex_wake_claims, 1, __ATOMIC_RELEASE);
  }
  batch->count = 0;
}

/* Call with the bucket lock held, after the thread is marked BLOCKED. A sender
 * queues the signal and then wakes only a thread it sees BLOCKED, so a signal
 * that arrived just before that store woke nobody. Sleeping on it would lose
 * it: glibc's setuid() family signals every thread and waits for each to
 * answer, and Xwayland hung there at login on its idle Mesa disk$0 thread. */
void futex_cancel_park_on_signal(struct thread *t) {
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  if (thread_has_pending_signal(t))
    __atomic_store_n(&t->state, THREAD_RUNNING, __ATOMIC_RELEASE);
}
int futex_wait_deadline(const uint64_t *ts, bool absolute,
                               bool realtime, uint64_t now,
                               uint64_t *deadline) {
  uint64_t sec = ts[0], nsec = ts[1];
  if ((int64_t)sec < 0 || nsec >= 1000000000ULL)
    return -EINVAL;
  uint64_t fraction = (nsec + 999999ULL) / 1000000ULL;
  uint64_t target = sec > (UINT64_MAX - fraction) / 1000ULL
                        ? UINT64_MAX : sec * 1000ULL + fraction;
  if (absolute && realtime) {
    uint64_t epoch = rtc_get_boot_timestamp() * 1000ULL;
    target = target > epoch ? target - epoch : 0;
  }
  if (absolute) {
    *deadline = target;
  } else {
    *deadline = target > UINT64_MAX - now ? UINT64_MAX : now + target;
  }
  return 0;
}

uint64_t futex_wait(uint32_t *uaddr, uint32_t val,
                           const uint64_t *timeout_ts, bool private,
                           bool is_abs, bool realtime, uint32_t bitset) {
  struct futex_key key;
  int error;
retry:
  error = futex_get_key(uaddr, private, &key);
  if (error)
    return (uint64_t)(int64_t)error;

  uint32_t bucket = futex_hash_key(key);

  // Allocate waiter on the kernel stack — it's safe because we block in this
  // function and only return after being woken (the stack frame stays valid).
  struct futex_waiter waiter;
  waiter.key = key;
  waiter.bucket = bucket;
  waiter.thread = sched_get_current();
  waiter.bitset = bitset;
  waiter.pi = false;
  waiter.acquired = false;
  waiter.queued = false;
  waiter.next = NULL;
  waiter.prev = NULL;

  if (!waiter.thread)
    return (uint64_t)(-(int64_t)EFAULT);

  /* A word that already changed needs neither the lock nor the queue. This is
   * only a shortcut: the check that decides about sleeping is the one below,
   * after the waiter is visible to futex_wake_key()'s lockless test. */
  uint32_t early_val;
  if (load_user_u32_nofault(&early_val, uaddr) == 0 && early_val != val) {
    LOCKDIAG_STAT(futex_eagain, 1);
    return (uint64_t)(-(int64_t)EAGAIN);
  }

  // Critical section: enqueue + check value + block
  spinlock_acquire(&futex_hash[bucket].lock);

  // Enqueue waiter into bucket with SEQ_CST waiters increment before checking *uaddr
  futex_enqueue(bucket, &waiter);

  // Re-read user value with SEQ_CST barrier to pair with lockless futex_wake_key check.
  // If *uaddr changed since caller read it, we must not block (Linux returns -EAGAIN).
  uint32_t current_val;
  if (load_user_u32_nofault(&current_val, uaddr)) {
    futex_dequeue(bucket, &waiter);
    spinlock_release(&futex_hash[bucket].lock);
    error = futex_fault_in_read(uaddr);
    if (error)
      return (uint64_t)(int64_t)error;
    goto retry;
  }
  if (current_val != val) {
    futex_dequeue(bucket, &waiter);
    spinlock_release(&futex_hash[bucket].lock);
    LOCKDIAG_STAT(futex_eagain, 1);
    return (uint64_t)(-(int64_t)EAGAIN);
  }

  /* FUTEX_WAIT with a {0,0} relative timeout is a non-blocking value probe on
   * Linux: the value still matches, so report the timeout instead of parking. */
  if (timeout_ts && !is_abs && timeout_ts[0] == 0 && timeout_ts[1] == 0) {
    futex_dequeue(bucket, &waiter);
    spinlock_release(&futex_hash[bucket].lock);
    LOCKDIAG_STAT(futex_zero_timeout, 1);
    LOCKDIAG_STAT(futex_timeouts, 1);
    return (uint64_t)(-(int64_t)ETIMEDOUT);
  }

  uint64_t wait_deadline = 0;
  /* Park start for the hang report. A spurious-wake repark below must keep
   * this original timestamp: resetting it on every repark makes a genuinely
   * wedged waiter read parked=0ms (it reparked after the report snapshot),
   * which hid exactly the threads a hang report exists to name. */
  uint64_t parked_since_ms = lapic_timer_get_ticks();
  // Set up the thread for blocking
  waiter.thread->state = THREAD_BLOCKED;

  // Deadlines are always uptime milliseconds, regardless of caller clock.
  waiter.thread->wakeup_ticks = 0;
  if (timeout_ts) {
    uint64_t now_ms = lapic_timer_get_ticks(), deadline;
    int timeout_error = futex_wait_deadline(timeout_ts, is_abs, realtime,
                                           now_ms, &deadline);
    if (timeout_error || deadline <= now_ms) {
      waiter.thread->state = THREAD_RUNNING;
      futex_dequeue(bucket, &waiter);
      spinlock_release(&futex_hash[bucket].lock);
      if (timeout_error)
        return (uint64_t)(int64_t)timeout_error;
      LOCKDIAG_STAT(futex_timeouts, 1);
      return (uint64_t)(-(int64_t)ETIMEDOUT);
    }
    wait_deadline = deadline;
    waiter.thread->wakeup_ticks = deadline;
  }

  /* Publish the park for the hang report before dropping the bucket lock: a
   * lost wakeup is only distinguishable from an idle worker pool if the report
   * can see which bucket this thread parked on and the wake traffic against
   * it.  Cleared again the moment the thread runs (below). */
  waiter.thread->in_futex_wait = true;
  waiter.thread->blocked_since_ms = parked_since_ms;
  waiter.thread->futex_bucket = bucket;
  waiter.thread->blocked_reported = false;
  LOCKDIAG_STAT(futex_waits, 1);
  futex_cancel_park_on_signal(waiter.thread);

  spinlock_release(&futex_hash[bucket].lock);

park_again:
  // Yield the CPU — we'll be rescheduled when woken by FUTEX_WAKE or timeout
  if (waiter.thread->state == THREAD_BLOCKED)
    sched_yield();

  /* Running again: this park is over either way. */
  waiter.thread->in_futex_wait = false;
  waiter.thread->blocked_since_ms = 0;

  // We're back!  Remove ourselves from the hash bucket
  // The waiter might have been requeued to a different bucket.
  uint32_t final_bucket = futex_lock_waiter(&waiter);

  bool was_woken = true;
  if (waiter.queued) {
    /* The word changed while we were in transit on a spurious wake, but the
     * wake that accompanied the change did not dequeue us (consumed by
     * another waiter on this word, or never reached this waiter). Re-parking
     * without rechecking would sleep on a stale expectation forever -- the
     * exact shape of a wedged condvar handshake. Match the initial park's
     * value check: report the wake and let userspace revalidate its
     * predicate/sequence under its mutex. */
    uint32_t now_val;
    bool readable = load_user_u32_nofault(&now_val, uaddr) == 0;
    if (readable && now_val != val) {
      futex_dequeue(final_bucket, &waiter);
      spinlock_release(&futex_hash[final_bucket].lock);
      return 0;
    }
    /* An unrelated/spurious scheduler wake is not a timeout. Keep the
     * registered waiter and re-arm under its bucket lock until the actual
     * clock deadline, a matching futex wake, or a signal. */
    if ((!timeout_ts || lapic_timer_get_ticks() < wait_deadline) &&
        !thread_has_pending_signal(waiter.thread)) {
      if (!readable) {
        /* Swapped out: the value is unknown, so report a spurious wake,
         * which futex(2) allows, and let userspace look for itself. */
        futex_dequeue(final_bucket, &waiter);
        spinlock_release(&futex_hash[final_bucket].lock);
        return 0;
      }
      waiter.thread->wakeup_ticks = wait_deadline;
      waiter.thread->state = THREAD_BLOCKED;
      waiter.thread->in_futex_wait = true;
      waiter.thread->blocked_since_ms = parked_since_ms;
      waiter.thread->futex_bucket = final_bucket;
      futex_cancel_park_on_signal(waiter.thread);
      spinlock_release(&futex_hash[final_bucket].lock);
      goto park_again;
    }
    futex_dequeue(final_bucket, &waiter);
    was_woken = false; // We were still in the list, so we were NOT woken by FUTEX_WAKE!
  }

  spinlock_release(&futex_hash[final_bucket].lock);

  if (thread_has_pending_signal(waiter.thread) && !was_woken) {
    return (uint64_t)(-(int64_t)EINTR);
  }

  // Check if we timed out: if a timeout was set, and we removed ourselves from the
  // list (meaning futex_wake didn't wake us up), return -ETIMEDOUT.
  if (timeout_ts && !was_woken) {
    LOCKDIAG_STAT(futex_timeouts, 1);
    return (uint64_t)(-(int64_t)ETIMEDOUT);
  }

  return 0;
}

// FUTEX_REQUEUE
// Wake at most `val` threads waiting on uaddr1, and move at most `val2`
// remaining threads to wait on uaddr2 instead.
uint64_t futex_requeue(uint32_t *uaddr1, uint32_t val, uint32_t val2,
                              uint32_t *uaddr2, bool private) {
  struct futex_key key1, key2;
  int error = futex_get_key(uaddr1, private, &key1);
  if (error)
    return (uint64_t)(int64_t)error;
  error = futex_get_key(uaddr2, private, &key2);
  if (error)
    return (uint64_t)(int64_t)error;

  if (futex_key_equal(key1, key2))
    return futex_wake_key(key1, val, FUTEX_BITSET_MATCH_ANY);

  uint32_t bucket1 = futex_hash_key(key1);
  uint32_t bucket2 = futex_hash_key(key2);

  uint32_t total_woken = 0;
  uint32_t total_requeued = 0;
  uint64_t limit = 0;
  bool more;

  /* Deferred wakes: claim under the bucket locks, deliver after releasing
   * them (see the note above).  A full wake batch restarts the scan; the
   * consumed waiters are unlinked and the requeued ones moved, so progress is
   * guaranteed and the remaining waiters keep their order. */
  hal_irq_state_t irq_flags = hal_irq_save();
  do {
    more = false;
    struct futex_wake_batch batch = { .count = 0 };
    uint64_t lock_flags[2];
    futex_bucket_acquire(bucket1, bucket2, lock_flags);

    struct futex_waiter *w = futex_hash[bucket1].head;
    while (w && futex_was_queued(bucket1, w, &limit)) {
      struct futex_waiter *next = w->next;
      if (futex_key_equal(w->key, key1)) {
        if (total_woken < val) {
          // Wake this thread (delivered once both bucket locks are dropped)
          if (w->thread) {
            futex_wake_claim(w->thread);
            batch.threads[batch.count++] = w->thread;
            total_woken++;
          }
          // Remove from bucket1
          futex_dequeue(bucket1, w);
          if (batch.count == FUTEX_WAKE_BATCH) {
            more = true;
            break;
          }
        } else if (total_requeued < val2) {
          // Requeue: move to bucket2
          futex_dequeue(bucket1, w);
          w->key = key2;
          futex_enqueue(bucket2, w);
          __atomic_store_n(&w->bucket, bucket2, __ATOMIC_RELEASE);
          if (w->thread)
            w->thread->futex_bucket = bucket2; // keep the hang report's key in sync
          total_requeued++;
        }
      }
      w = next;
    }

    futex_bucket_release(bucket1, bucket2, lock_flags);
    futex_wake_deliver(&batch);
  } while (more);
  hal_irq_restore(irq_flags);

  return (uint64_t)(total_woken + total_requeued);
}

// FUTEX_CMP_REQUEUE (4)
uint64_t futex_cmp_requeue(uint32_t *uaddr1, uint32_t val, uint32_t val2,
                                  uint32_t *uaddr2, uint32_t val3, bool private) {
  struct futex_key key1, key2;
  int error;
retry:
  error = futex_get_key(uaddr1, private, &key1);
  if (error)
    return (uint64_t)(int64_t)error;
  error = futex_get_key(uaddr2, private, &key2);
  if (error)
    return (uint64_t)(int64_t)error;

  uint32_t bucket1 = futex_hash_key(key1);
  uint32_t bucket2 = futex_hash_key(key2);

  uint32_t total_woken = 0;
  uint32_t total_requeued = 0;
  uint64_t limit = 0;
  bool first_pass = true;
  bool more;

  /* Same deferred-wake shape as futex_requeue(); the value comparison and the
   * key-equal shortcut run under the first pass's locks, before any waiter is
   * consumed. */
  hal_irq_state_t irq_flags = hal_irq_save();
  do {
    more = false;
    struct futex_wake_batch batch = { .count = 0 };
    uint64_t lock_flags[2];
    futex_bucket_acquire(bucket1, bucket2, lock_flags);

    if (first_pass) {
      first_pass = false;
      uint32_t cur;
      if (load_user_u32_nofault(&cur, uaddr1)) {
        futex_bucket_release(bucket1, bucket2, lock_flags);
        hal_irq_restore(irq_flags);
        error = futex_fault_in_read(uaddr1);
        if (error)
          return (uint64_t)(int64_t)error;
        goto retry;
      }
      if (cur != val3) {
        futex_bucket_release(bucket1, bucket2, lock_flags);
        hal_irq_restore(irq_flags);
        return (uint64_t)(-(int64_t)EAGAIN);
      }

      if (futex_key_equal(key1, key2)) {
        futex_bucket_release(bucket1, bucket2, lock_flags);
        hal_irq_restore(irq_flags);
        return futex_wake_key(key1, val, FUTEX_BITSET_MATCH_ANY);
      }
    }

    struct futex_waiter *w = futex_hash[bucket1].head;
    while (w && futex_was_queued(bucket1, w, &limit)) {
      struct futex_waiter *next = w->next;
      if (futex_key_equal(w->key, key1)) {
        if (total_woken < val) {
          if (w->thread) {
            futex_wake_claim(w->thread);
            batch.threads[batch.count++] = w->thread;
            total_woken++;
          }
          futex_dequeue(bucket1, w);
          if (batch.count == FUTEX_WAKE_BATCH) {
            more = true;
            break;
          }
        } else if (total_requeued < val2) {
          futex_dequeue(bucket1, w);
          w->key = key2;
          futex_enqueue(bucket2, w);
          __atomic_store_n(&w->bucket, bucket2, __ATOMIC_RELEASE);
          if (w->thread)
            w->thread->futex_bucket = bucket2;
          total_requeued++;
        }
      }
      w = next;
    }

    futex_bucket_release(bucket1, bucket2, lock_flags);
    futex_wake_deliver(&batch);
  } while (more);
  hal_irq_restore(irq_flags);

  return (uint64_t)(total_woken + total_requeued);
}
