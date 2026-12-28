/* Shared by sys_futex.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SYSCALLS_IPC_SYS_FUTEX_INTERNAL_H
#define SRC_SYSCALLS_IPC_SYS_FUTEX_INTERNAL_H

#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/cpu/features.h>
#include "../../lock/lockdiag.h"
#include "../../lock/spinlock.h"
#include <ascension/mm/vmm.h>
#include <ascension/mm/heap.h>
#include <ascension/sched/sched.h>
#include <ascension/syscalls/syscall.h>
#include "arch/uaccess.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define FUTEX_BITSET_MATCH_ANY 0xffffffff
#define EINTR 4
#define EAGAIN 11
#define EFAULT 14
#define EINVAL 22
#define ETIMEDOUT 110

// Futex hash table
// Each bucket is an intrusive linked list of waiters, protected by its own
// spinlock.  We key on the physical address so that two processes mapping the
// same physical page see the same bucket.

#define FUTEX_HASH_BITS 10
#define FUTEX_HASH_SIZE (1 << FUTEX_HASH_BITS) // 1024 buckets

struct futex_key {
  // Zero selects a shared, physical-address key. Private futexes use the
  // process mm pointer and never need a guest page-table walk.
  uint64_t space;
  uint64_t address;
};

struct futex_waiter {
  struct futex_key key;
  uint32_t bucket;       // Atomic publication when requeue moves this waiter
  struct thread *thread; // Blocked thread
  uint32_t bitset;
  uint64_t ticket;       // Position in the bucket's arrival order
  bool pi;               // Waiting in FUTEX_LOCK_PI, not FUTEX_WAIT
  bool acquired;         // FUTEX_UNLOCK_PI handed the PI lock over
  bool queued;           // True while linked in a bucket
  struct futex_waiter *next;
  struct futex_waiter *prev;
};

struct futex_bucket {
  spinlock_t lock;
  volatile uint32_t waiters;
  struct futex_waiter *head;
  struct futex_waiter *tail;
  uint64_t last_ticket; // Under lock; the queue is sorted by ticket
  volatile uint64_t wakes;
  volatile uint64_t nomatch;
} __attribute__((aligned(64)));

/* --- Deferred futex wake delivery ----------------------------------------
 *
 * A futex waiter lives on the parking thread's kernel stack, and the reaper
 * frees that stack in sched_reap_thread() after futex_remove_thread_waiters()
 * has unlinked the thread's waiters.  Unlinking a waiter and calling
 * sched_wakeup() only after dropping the bucket lock is therefore safe only
 * if the waiting thread cannot be freed in between, so the waker claims the
 * thread while it still holds the lock of the bucket the waiter was found in.
 * The reaper defers releasing the stack while any claim remains: a futex claim
 * is always made under a bucket lock the waiter currently resides in, so a
 * claim made after the reaper's scan of that bucket is impossible (the waiter
 * would already be unlinked), and checking for zero after the full scan is
 * enough.
 *
 * Wakes are batched through a small on-stack array because the waiter itself
 * must not be touched once the bucket lock is gone.
 *
 * Between two batches a woken thread can run and wait on the same word again.
 * One call must not wake it twice: with workers that finish quickly, the queue
 * would never run empty, and the waker and all of them would spin for seconds.
 * So a call only looks at waiters that were queued when it first took the lock.
 */
#define FUTEX_WAKE_BATCH 16

struct futex_wake_batch {
  struct thread *threads[FUTEX_WAKE_BATCH];
  uint32_t count;
};

// FUTEX_WAIT
// Atomically check that *uaddr == val, then block the calling thread.
// If a timeout is specified, the thread will be woken after the timeout.
// Returns 0 on success (woken by FUTEX_WAKE).
// Returns -EAGAIN if *uaddr != val at time of check.
// Returns -ETIMEDOUT if timeout expired.
/* Convert userspace clock deadlines into the scheduler's uptime clock.
 * Realtime absolute futex waits must subtract the boot epoch first. */
extern uint64_t rtc_get_boot_timestamp(void);

/* ------------------------------------------------------------------------ *
 * Priority-inheritance futexes
 *
 * musl probes kernel PI support once in pthread_mutexattr_setprotocol() by
 * issuing FUTEX_LOCK_PI on a scratch word; libpulse and friends treat the
 * probe error as fatal, so these ops have to exist.  The kernel does not
 * schedule with priorities, so no actual priority donation happens here, but
 * the lock/hand-over protocol is the Linux one:
 *
 *   - owner TID lives in bits 0-29 of the futex word
 *   - FUTEX_WAITERS says a kernel waiter exists and unlock must hand over
 *   - FUTEX_OWNER_DIED marks a lock recovered from a dead owner
 *
 * FUTEX_LOCK_PI timeouts are absolute and measured against CLOCK_REALTIME;
 * FUTEX_LOCK_PI2 (Linux 5.14) selects CLOCK_MONOTONIC unless
 * FUTEX_CLOCK_REALTIME is set, which is what glibc's PI mutexes use.
 * ------------------------------------------------------------------------ */

extern uint64_t rtc_get_boot_timestamp(void);

extern struct futex_bucket futex_hash[FUTEX_HASH_SIZE];
void futex_wake_deliver(struct futex_wake_batch *batch);
void futex_bucket_acquire(uint32_t b1, uint32_t b2, uint64_t flags[2]);
extern int futex_initialized;
uint32_t futex_lock_waiter(struct futex_waiter *waiter);
int futex_fault_in_read(const uint32_t *uaddr);
void futex_cancel_park_on_signal(struct thread *t);
int futex_wait_deadline(const uint64_t *ts, bool absolute,
                               bool realtime, uint64_t now,
                               uint64_t *deadline);
uint64_t futex_wait(uint32_t *uaddr, uint32_t val,
                           const uint64_t *timeout_ts, bool private,
                           bool is_abs, bool realtime, uint32_t bitset);
uint64_t futex_requeue(uint32_t *uaddr1, uint32_t val, uint32_t val2,
                              uint32_t *uaddr2, bool private);
uint64_t futex_cmp_requeue(uint32_t *uaddr1, uint32_t val, uint32_t val2,
                                  uint32_t *uaddr2, uint32_t val3, bool private);

/* Per-bucket wake traffic is context, not proof of a lost wake: unrelated
 * futex keys collide, and wakes without a registered waiter are normal. */
static inline void futex_bucket_note(uint32_t bucket, bool woke_anyone) {
  if (bucket >= FUTEX_HASH_SIZE)
    return;
  __atomic_add_fetch(&futex_hash[bucket].wakes, 1, __ATOMIC_RELAXED);
  if (!woke_anyone)
    __atomic_add_fetch(&futex_hash[bucket].nomatch, 1, __ATOMIC_RELAXED);
}

/* Caller holds the bucket lock. *limit is 0 in the first batch of a call. */
static inline bool futex_was_queued(uint32_t bucket, const struct futex_waiter *w,
                                    uint64_t *limit) {
  if (!*limit)
    *limit = futex_hash[bucket].last_ticket;
  return w->ticket <= *limit;
}

static inline void futex_wake_claim(struct thread *t) {
  __atomic_add_fetch(&t->futex_wake_claims, 1, __ATOMIC_ACQ_REL);
}

static inline void futex_bucket_release(uint32_t b1, uint32_t b2, uint64_t flags[2]) {
  spinlock_release_restore(&futex_hash[b1].lock, flags[0]);
  if (b2 != b1)
    spinlock_release_restore(&futex_hash[b2].lock, flags[1]);
}

static inline uint32_t futex_hash_key(struct futex_key key) {
  uint64_t h = key.address >> 2;
  h ^= key.space + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
  h ^= h >> 33;
  h *= 0xff51afd7ed558ccdULL;
  h ^= h >> 33;
  return (uint32_t)(h & (FUTEX_HASH_SIZE - 1));
}

static inline bool futex_key_equal(struct futex_key a, struct futex_key b) {
  return a.space == b.space && a.address == b.address;
}

/* Caller holds the bucket lock. FIFO queue preserves fairness with O(1) insertion. */
static inline void futex_enqueue(uint32_t bucket, struct futex_waiter *waiter) {
  waiter->bucket = bucket;
  waiter->queued = true;
  waiter->next = NULL;
  waiter->ticket = ++futex_hash[bucket].last_ticket;
  waiter->prev = futex_hash[bucket].tail;
  if (futex_hash[bucket].tail) {
    futex_hash[bucket].tail->next = waiter;
  } else {
    futex_hash[bucket].head = waiter;
  }
  futex_hash[bucket].tail = waiter;
  if (waiter->thread)
    __atomic_add_fetch(&waiter->thread->futex_active_waiters, 1, __ATOMIC_RELEASE);
  __atomic_add_fetch(&futex_hash[bucket].waiters, 1, __ATOMIC_SEQ_CST);
}

/* Caller holds the bucket lock. Dequeues waiter in O(1). */
static inline void futex_dequeue(uint32_t bucket, struct futex_waiter *waiter) {
  if (!waiter->queued)
    return;
  if (waiter->prev) {
    waiter->prev->next = waiter->next;
  } else {
    futex_hash[bucket].head = waiter->next;
  }
  if (waiter->next) {
    waiter->next->prev = waiter->prev;
  } else {
    futex_hash[bucket].tail = waiter->prev;
  }
  waiter->prev = NULL;
  waiter->next = NULL;
  waiter->queued = false;
  if (waiter->thread)
    __atomic_sub_fetch(&waiter->thread->futex_active_waiters, 1, __ATOMIC_RELEASE);
  __atomic_sub_fetch(&futex_hash[bucket].waiters, 1, __ATOMIC_SEQ_CST);
}

/* The operation's PRIVATE flag is a fast-path promise, not a requirement for
 * a process-local identity. A private VMA must also use (mm, uaddr) without
 * that flag: CoW/KSM can replace its physical page while a waiter is parked.
 * Using the replacement frame as the wake key loses the registered waiter. */
static inline int futex_get_key(uint32_t *uaddr, bool private,
                                struct futex_key *key) {
  struct thread *t = sched_get_current();
  if (__builtin_expect(!t || !key, 0))
    return -EFAULT;

  uint64_t vaddr = (uint64_t)uaddr;
  if (__builtin_expect((vaddr & (sizeof(uint32_t) - 1)) != 0, 0))
    return -EINVAL;
  if (__builtin_expect(!is_user_range((const void *)vaddr, sizeof(uint32_t)), 0))
    return -EFAULT;

  if (__builtin_expect(private, 1)) {
    if (__builtin_expect(!t->mm, 0))
      return -EFAULT;
    key->space = (uint64_t)t->mm;
    key->address = vaddr;
    return 0;
  }

  if (!t->cr3 || !t->mm)
    return -EFAULT;
  spinlock_acquire(&t->mm->lock);
  struct vma *v = vma_find(&t->mm->vmas, vaddr);
  if (!v) {
    spinlock_release(&t->mm->lock);
    return -EFAULT;
  }
  if ((v->flags & MAP_PRIVATE) &&
      !(v->flags & (MAP_SHARED | MAP_SYSV_SHM))) {
    key->space = (uint64_t)t->mm;
    key->address = vaddr;
    spinlock_release(&t->mm->lock);
    return 0;
  }
  uint64_t phys = vmm_virt_to_phys((uint64_t *)t->cr3, vaddr);
  spinlock_release(&t->mm->lock);
  if (!phys) {
    /* Not mapped in this process yet (a fresh MAP_SHARED view of a memfd or
     * shm file the caller has not touched). Linux faults it in here; failing
     * with EFAULT instead broke cross-process xshmfence waits/wakes, so a
     * 32-bit GLX client (Steam's update UI) never saw its Present complete. */
    uint32_t probe;
    if (copy_from_user(&probe, (const void *)vaddr, sizeof(probe)) != 0)
      return -EFAULT;
    spinlock_acquire(&t->mm->lock);
    phys = vmm_virt_to_phys((uint64_t *)t->cr3, vaddr);
    spinlock_release(&t->mm->lock);
    if (!phys)
      return -EFAULT;
  }
  key->space = 0;
  key->address = phys;
  return 0;
}

static inline uint64_t futex_wake_key(struct futex_key key, uint32_t val, uint32_t bitset) {
  if (__builtin_expect(val == 0, 0))
    return 0;

  uint32_t bucket = futex_hash_key(key);

  // Fast path: if there are no waiters registered on this bucket, return immediately.
  // Dekker barrier guarantees that if a waiter enqueued, we observe waiters > 0,
  // or the waiter observed the new user value and aborted with -EAGAIN.
  if (__builtin_expect(__atomic_load_n(&futex_hash[bucket].waiters, __ATOMIC_SEQ_CST) == 0, 1)) {
    return 0;
  }

  /* Fast path: single-waiter wakeup (val == 1 is the dominant case in pthread_mutex_unlock) */
  if (val == 1) {
    struct thread *to_wake = NULL;
    uint64_t lock_flags[2];
    /* Keep the claim-to-delivery interval non-preemptible, like the batched
     * path below. This avoids a same-CPU reaper retry between unlink and wake. */
    hal_irq_state_t irq_flags = hal_irq_save();
    futex_bucket_acquire(bucket, bucket, lock_flags);

    struct futex_waiter *w = futex_hash[bucket].head;
    while (w) {
      if (futex_key_equal(w->key, key) && (w->bitset & bitset) != 0) {
        if (w->thread) {
          futex_wake_claim(w->thread);
          to_wake = w->thread;
          LOCKDIAG_STAT(futex_wakes, 1);
        }
        futex_dequeue(bucket, w);
        break;
      }
      w = w->next;
    }
    futex_bucket_release(bucket, bucket, lock_flags);

    if (to_wake) {
      sched_wakeup(to_wake);
      __atomic_sub_fetch(&to_wake->futex_wake_claims, 1, __ATOMIC_RELEASE);
      hal_irq_restore(irq_flags);
      futex_bucket_note(bucket, true);
      return 1;
    }
    hal_irq_restore(irq_flags);
    futex_bucket_note(bucket, false);
    LOCKDIAG_STAT(futex_wake_nomatch, 1);
    return 0;
  }

  uint32_t woken = 0;
  uint64_t limit = 0;

  /* Interrupts stay masked from the claims to their delivery, but are let in
   * between batches: a broadcast to many threads is not one long blackout. */
  while (woken < val) {
    struct futex_wake_batch batch = { .count = 0 };
    uint64_t lock_flags[2];
    hal_irq_state_t irq_flags = hal_irq_save();
    futex_bucket_acquire(bucket, bucket, lock_flags);

    struct futex_waiter *w = futex_hash[bucket].head;
    while (w && futex_was_queued(bucket, w, &limit) &&
           batch.count < val - woken &&
           batch.count < FUTEX_WAKE_BATCH) {
      struct futex_waiter *next = w->next;
      if (futex_key_equal(w->key, key) && (w->bitset & bitset) != 0) {
        if (w->thread) {
          /* The registered waiter consumes the wake even if a deadline or
           * signal already made its thread runnable. Counting only BLOCKED
           * threads can consume more than val waiters or report a false zero. */
          futex_wake_claim(w->thread);
          batch.threads[batch.count++] = w->thread;
          LOCKDIAG_STAT(futex_wakes, 1);
        }
        futex_dequeue(bucket, w);
      }
      w = next;
    }
    bool exhausted = !w || !futex_was_queued(bucket, w, &limit);
    futex_bucket_release(bucket, bucket, lock_flags);

    uint32_t delivered = batch.count;
    futex_wake_deliver(&batch);
    hal_irq_restore(irq_flags);
    woken += delivered;

    if (exhausted || woken >= val)
      break;
  }

  futex_bucket_note(bucket, woken != 0);
  if (!woken)
    LOCKDIAG_STAT(futex_wake_nomatch, 1);
  return (uint64_t)woken;
}

#endif
