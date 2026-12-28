// Futex Syscall (202)
// Implements FUTEX_WAIT and FUTEX_WAKE using a hash table. Shared mappings use
// physical addresses; private mappings use (mm, virtual address) identities.
//
// Linux futex(2) signature:
//   long futex(uint32_t *uaddr, int futex_op, uint32_t val,
//              const struct timespec *timeout, uint32_t *uaddr2, uint32_t val3)

#include "sys_futex_internal.h"
#define FUTEX_WAIT_PRIVATE 128 // FUTEX_WAIT | FUTEX_PRIVATE_FLAG
#define FUTEX_WAKE_PRIVATE 129 // FUTEX_WAKE | FUTEX_PRIVATE_FLAG

struct futex_bucket futex_hash[FUTEX_HASH_SIZE];

/* Bucket lock(s) with interrupts masked past release (spinlock_acquire_save
 * semantics), in the fixed bucket order the requeue paths need.  Pair with
 * futex_bucket_release(). */
void futex_bucket_acquire(uint32_t b1, uint32_t b2, uint64_t flags[2]) {
  if (b1 == b2) {
    spinlock_acquire_save(&futex_hash[b1].lock, &flags[0]);
  } else if (b1 < b2) {
    spinlock_acquire_save(&futex_hash[b1].lock, &flags[0]);
    spinlock_acquire_save(&futex_hash[b2].lock, &flags[1]);
  } else {
    spinlock_acquire_save(&futex_hash[b2].lock, &flags[1]);
    spinlock_acquire_save(&futex_hash[b1].lock, &flags[0]);
  }
}

int futex_initialized = 0;

/* Timeout/signal cleanup races requeue. Reading key then locking its hash
 * can lock the old bucket after requeue moved the stack-owned waiter. Retry
 * until the acquired lock protects the waiter's published bucket. */
uint32_t futex_lock_waiter(struct futex_waiter *waiter) {
  for (;;) {
    uint32_t bucket = __atomic_load_n(&waiter->bucket, __ATOMIC_ACQUIRE);
    spinlock_acquire(&futex_hash[bucket].lock);
    if (bucket == __atomic_load_n(&waiter->bucket, __ATOMIC_ACQUIRE))
      return bucket;
    spinlock_release(&futex_hash[bucket].lock);
  }
}

// Remove every waiter owned by a thread that is about to be reaped. Futex
// waiters live in futex_wait() stack frames; forced exit_group teardown does
// not return through that function, so entries must be detached before the
// kernel stack is released.
bool futex_remove_thread_waiters(struct thread *thread) {
  if (!thread)
    return true;

  if (!futex_initialized ||
      __atomic_load_n(&thread->futex_active_waiters, __ATOMIC_ACQUIRE) == 0) {
    return __atomic_load_n(&thread->futex_wake_claims, __ATOMIC_ACQUIRE) == 0;
  }

  uint32_t hint_b = __atomic_load_n(&thread->futex_bucket, __ATOMIC_RELAXED);
  if (hint_b < FUTEX_HASH_SIZE &&
      __atomic_load_n(&futex_hash[hint_b].waiters, __ATOMIC_RELAXED) != 0) {
    spinlock_acquire(&futex_hash[hint_b].lock);
    struct futex_waiter *w = futex_hash[hint_b].head;
    while (w) {
      struct futex_waiter *next = w->next;
      if (w->thread == thread)
        futex_dequeue(hint_b, w);
      w = next;
    }
    spinlock_release(&futex_hash[hint_b].lock);
  }

  for (uint32_t bucket = 0;
       bucket < FUTEX_HASH_SIZE &&
       __atomic_load_n(&thread->futex_active_waiters, __ATOMIC_ACQUIRE) > 0;
       bucket++) {
    if (bucket == hint_b)
      continue;
    // Fast path: skip empty buckets locklessly without touching spinlock
    if (__atomic_load_n(&futex_hash[bucket].waiters, __ATOMIC_RELAXED) == 0)
      continue;

    spinlock_acquire(&futex_hash[bucket].lock);
    struct futex_waiter *w = futex_hash[bucket].head;
    while (w) {
      struct futex_waiter *next = w->next;
      if (w->thread == thread) {
        futex_dequeue(bucket, w);
      }
      w = next;
    }
    spinlock_release(&futex_hash[bucket].lock);
  }

  /* A waker that unlinked one of the waiters above claimed the thread before
   * dropping the bucket lock and still has to deliver its sched_wakeup().
   * Futex claims cannot grow again after the scan: they are made under a
   * bucket lock while the waiter is linked, so the claim is either observed
   * here or the scan unlinked the waiter first. Signal pins are rechecked
   * under tid_lock by the reaper. Never spin here: sched_reap_thread() defers
   * cleanup while any wake pin is live, allowing its owner to run. */
  return __atomic_load_n(&thread->futex_wake_claims, __ATOMIC_ACQUIRE) == 0;
}

/* A bucket lock is a spinlock, so the futex word may only be touched with the
 * nofault routines while one is held. A plain access can fault on a page that
 * was swapped out; the paging engine then opens interrupts and the thread can
 * be switched out with the bucket still locked. Wakers spin on it with
 * interrupts masked, and the owner may be queued on that very CPU: a hard
 * hang. When a nofault access fails, release the locks, call one of these and
 * start over. They return 0, or -EFAULT for a word that is really bad. */
int futex_fault_in_read(const uint32_t *uaddr) {
  uint32_t word;
  return copy_from_user(&word, uaddr, sizeof(word)) ? -EFAULT : 0;
}
