// Futex Syscall (202)
// Implements FUTEX_WAIT and FUTEX_WAKE using a hash table. Shared mappings use
// physical addresses; private mappings use (mm, virtual address) identities.
//
// Linux futex(2) signature:
//   long futex(uint32_t *uaddr, int futex_op, uint32_t val,
//              const struct timespec *timeout, uint32_t *uaddr2, uint32_t val3)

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

// Futex operation constants (Linux ABI)
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_WAIT_PRIVATE 128 // FUTEX_WAIT | FUTEX_PRIVATE_FLAG
#define FUTEX_WAKE_PRIVATE 129 // FUTEX_WAKE | FUTEX_PRIVATE_FLAG
#define FUTEX_PRIVATE_FLAG 128
#define FUTEX_CLOCK_REALTIME 256
#define FUTEX_REQUEUE      3
#define FUTEX_CMP_REQUEUE  4
#define FUTEX_WAKE_OP      5
#define FUTEX_LOCK_PI      6
#define FUTEX_UNLOCK_PI    7
#define FUTEX_TRYLOCK_PI   8
#define FUTEX_WAIT_BITSET  9
#define FUTEX_WAKE_BITSET  10
#define FUTEX_WAIT_REQUEUE_PI 11
#define FUTEX_CMP_REQUEUE_PI  12
#define FUTEX_LOCK_PI2     13
#define FUTEX_CMD_MASK     127
#define FUTEX_BITSET_MATCH_ANY 0xffffffff

// PI futex word layout (futex(2) policy).  Bits 0-29 hold the owner TID.
#define FUTEX_TID_MASK     0x3fffffff
#define FUTEX_OWNER_DIED   0x40000000
#define FUTEX_WAITERS      0x80000000

// FUTEX_WAKE_OP encoded field widths (val3 argument)
#define FUTEX_OP_OP_SHIFT    28
#define FUTEX_OP_CMP_SHIFT   24
#define FUTEX_OP_OPARG_SHIFT 12
#define FUTEX_OP_OP_MASK     0xf
#define FUTEX_OP_CMP_MASK    0xf
#define FUTEX_OP_OPARG_MASK  0xfff
#define FUTEX_OP_CMPARG_MASK 0xfff

// Encoded op codes (FUTEX_OP_*)
#define FUTEX_OP_SET        0  // *uaddr2 = oparg
#define FUTEX_OP_ADD        1  // *uaddr2 += oparg
#define FUTEX_OP_OR         2  // *uaddr2 |= oparg
#define FUTEX_OP_ANDN       3  // *uaddr2 &= ~oparg
#define FUTEX_OP_XOR        4  // *uaddr2 ^= oparg
#define FUTEX_OP_ARG_SHIFT  8  // oparg = 1 << oparg (bit in op field)

// Encoded cmp codes (FUTEX_OP_CMP_*)
#define FUTEX_OP_CMP_EQ     0
#define FUTEX_OP_CMP_NE     1
#define FUTEX_OP_CMP_LT     2
#define FUTEX_OP_CMP_LE     3
#define FUTEX_OP_CMP_GT     4
#define FUTEX_OP_CMP_GE     5

// Error codes
#define EPERM 1
#define EINTR 4
#define EAGAIN 11
#define EFAULT 14
#define EINVAL 22
#define EDEADLK 35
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
  volatile uint64_t wakes;
  volatile uint64_t nomatch;
} __attribute__((aligned(64)));

static struct futex_bucket futex_hash[FUTEX_HASH_SIZE];

/* Per-bucket wake traffic is context, not proof of a lost wake: unrelated
 * futex keys collide, and wakes without a registered waiter are normal. */
static inline void futex_bucket_note(uint32_t bucket, bool woke_anyone) {
  if (bucket >= FUTEX_HASH_SIZE)
    return;
  __atomic_add_fetch(&futex_hash[bucket].wakes, 1, __ATOMIC_RELAXED);
  if (!woke_anyone)
    __atomic_add_fetch(&futex_hash[bucket].nomatch, 1, __ATOMIC_RELAXED);
}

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
 */
#define FUTEX_WAKE_BATCH 16

struct futex_wake_batch {
  struct thread *threads[FUTEX_WAKE_BATCH];
  uint32_t count;
};

static inline void futex_wake_claim(struct thread *t) {
  __atomic_add_fetch(&t->futex_wake_claims, 1, __ATOMIC_ACQ_REL);
}

/* Deliver claimed wakes and drop their claims.  Callers keep interrupts masked
 * from the claim until the last delivery, so a claim is never held across a
 * preemption and the reaper's wait is bounded by one sched_wakeup(). */
static void futex_wake_deliver(struct futex_wake_batch *batch) {
  for (uint32_t i = 0; i < batch->count; i++) {
    struct thread *t = batch->threads[i];
    sched_wakeup(t);
    __atomic_sub_fetch(&t->futex_wake_claims, 1, __ATOMIC_RELEASE);
  }
  batch->count = 0;
}

/* Bucket lock(s) with interrupts masked past release (spinlock_acquire_save
 * semantics), in the fixed bucket order the requeue paths need.  Pair with
 * futex_bucket_release(). */
static void futex_bucket_acquire(uint32_t b1, uint32_t b2, uint64_t flags[2]) {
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

static void futex_bucket_release(uint32_t b1, uint32_t b2, uint64_t flags[2]) {
  spinlock_release_restore(&futex_hash[b1].lock, flags[0]);
  if (b2 != b1)
    spinlock_release_restore(&futex_hash[b2].lock, flags[1]);
}

static int futex_initialized = 0;

static void futex_init_once(void) {
  if (futex_initialized)
    return;
  for (int i = 0; i < FUTEX_HASH_SIZE; i++) {
    spinlock_init(&futex_hash[i].lock);
    futex_hash[i].head = NULL;
    futex_hash[i].tail = NULL;
    futex_hash[i].waiters = 0;
    futex_hash[i].wakes = 0;
    futex_hash[i].nomatch = 0;
  }
  futex_initialized = 1;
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

/* Timeout/signal cleanup races requeue. Reading key then locking its hash
 * can lock the old bucket after requeue moved the stack-owned waiter. Retry
 * until the acquired lock protects the waiter's published bucket. */
static uint32_t futex_lock_waiter(struct futex_waiter *waiter) {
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

// FUTEX_WAIT
static inline uint32_t futex_uaccess_load32(const uint32_t *uaddr, int memorder) {
  user_access_begin();
  uint32_t v = __atomic_load_n(uaddr, memorder);
  user_access_end();
  return v;
}

static inline void futex_uaccess_store32(uint32_t *uaddr, uint32_t val, int memorder) {
  user_access_begin();
  __atomic_store_n(uaddr, val, memorder);
  user_access_end();
}

static inline bool futex_uaccess_cas32(uint32_t *uaddr, uint32_t *expected,
                                       uint32_t desired) {
  user_access_begin();
  bool ok = __atomic_compare_exchange_n(uaddr, expected, desired, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  user_access_end();
  return ok;
}

// Atomically check that *uaddr == val, then block the calling thread.
// If a timeout is specified, the thread will be woken after the timeout.
// Returns 0 on success (woken by FUTEX_WAKE).
// Returns -EAGAIN if *uaddr != val at time of check.
// Returns -ETIMEDOUT if timeout expired.
/* Convert userspace clock deadlines into the scheduler's uptime clock.
 * Realtime absolute futex waits must subtract the boot epoch first. */
extern uint64_t rtc_get_boot_timestamp(void);
static int futex_wait_deadline(const uint64_t *ts, bool absolute,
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

static uint64_t futex_wait(uint32_t *uaddr, uint32_t val,
                           const uint64_t *timeout_ts, bool private,
                           bool is_abs, bool realtime, uint32_t bitset) {
  struct futex_key key;
  int error = futex_get_key(uaddr, private, &key);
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

  // Critical section: enqueue + check value + block
  spinlock_acquire(&futex_hash[bucket].lock);

  // Enqueue waiter into bucket with SEQ_CST waiters increment before checking *uaddr
  futex_enqueue(bucket, &waiter);

  // Re-read user value with SEQ_CST barrier to pair with lockless futex_wake_key check.
  // If *uaddr changed since caller read it, we must not block (Linux returns -EAGAIN).
  uint32_t current_val = futex_uaccess_load32(uaddr, __ATOMIC_SEQ_CST);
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
    if (futex_uaccess_load32(uaddr, __ATOMIC_SEQ_CST) != val) {
      futex_dequeue(final_bucket, &waiter);
      spinlock_release(&futex_hash[final_bucket].lock);
      return 0;
    }
    /* An unrelated/spurious scheduler wake is not a timeout. Keep the
     * registered waiter and re-arm under its bucket lock until the actual
     * clock deadline, a matching futex wake, or a signal. */
    if ((!timeout_ts || lapic_timer_get_ticks() < wait_deadline) &&
        !thread_has_pending_signal(waiter.thread)) {
      waiter.thread->wakeup_ticks = wait_deadline;
      waiter.thread->state = THREAD_BLOCKED;
      waiter.thread->in_futex_wait = true;
      waiter.thread->blocked_since_ms = parked_since_ms;
      waiter.thread->futex_bucket = final_bucket;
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
  hal_irq_state_t irq_flags = hal_irq_save();

  while (woken < val) {
    struct futex_wake_batch batch = { .count = 0 };
    uint64_t lock_flags[2];
    futex_bucket_acquire(bucket, bucket, lock_flags);

    struct futex_waiter *w = futex_hash[bucket].head;
    while (w && batch.count < val - woken &&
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
    bool exhausted = (w == NULL);
    futex_bucket_release(bucket, bucket, lock_flags);

    uint32_t delivered = batch.count;
    futex_wake_deliver(&batch);
    woken += delivered;

    if (exhausted || woken >= val)
      break;
  }

  hal_irq_restore(irq_flags);
  futex_bucket_note(bucket, woken != 0);
  if (!woken)
    LOCKDIAG_STAT(futex_wake_nomatch, 1);
  return (uint64_t)woken;
}

// FUTEX_WAKE
// Wake at most `val` threads waiting on the futex at *uaddr.
// Returns the number of threads woken.
static uint64_t futex_wake(uint32_t *uaddr, uint32_t val, bool private) {
  struct futex_key key;
  int error = futex_get_key(uaddr, private, &key);
  if (error)
    return (uint64_t)(int64_t)error;

  return futex_wake_key(key, val, FUTEX_BITSET_MATCH_ANY);
}

static uint64_t futex_wake_bitset(uint32_t *uaddr, uint32_t val, uint32_t bitset, bool private) {
  struct futex_key key;
  int error = futex_get_key(uaddr, private, &key);
  if (error)
    return (uint64_t)(int64_t)error;

  return futex_wake_key(key, val, bitset);
}

// FUTEX_REQUEUE
// Wake at most `val` threads waiting on uaddr1, and move at most `val2`
// remaining threads to wait on uaddr2 instead.
static uint64_t futex_requeue(uint32_t *uaddr1, uint32_t val, uint32_t val2,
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
    while (w) {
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
static uint64_t futex_cmp_requeue(uint32_t *uaddr1, uint32_t val, uint32_t val2,
                                  uint32_t *uaddr2, uint32_t val3, bool private) {
  struct futex_key key1, key2;
  int error = futex_get_key(uaddr1, private, &key1);
  if (error)
    return (uint64_t)(int64_t)error;
  error = futex_get_key(uaddr2, private, &key2);
  if (error)
    return (uint64_t)(int64_t)error;

  uint32_t bucket1 = futex_hash_key(key1);
  uint32_t bucket2 = futex_hash_key(key2);

  uint32_t total_woken = 0;
  uint32_t total_requeued = 0;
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
      uint32_t cur = futex_uaccess_load32(uaddr1, __ATOMIC_RELAXED);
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
    while (w) {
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

// FUTEX_WAKE_OP
// Atomically applies an encoded operation to *uaddr2, wakes up to val threads
// on uaddr, then conditionally wakes up to val2 threads on uaddr2 depending on
// whether the old value of *uaddr2 satisfies a comparison.
// val3 encodes: op[31:28] | cmp[27:24] | oparg[23:12] | cmparg[11:0]
static uint64_t futex_wake_op(uint32_t *uaddr, uint32_t val,
                              uint32_t val2, uint32_t *uaddr2,
                              uint32_t val3, bool private) {
  // Decode val3
  uint32_t op_code  = (val3 >> FUTEX_OP_OP_SHIFT)   & FUTEX_OP_OP_MASK;
  uint32_t cmp_code = (val3 >> FUTEX_OP_CMP_SHIFT)  & FUTEX_OP_CMP_MASK;
  uint32_t oparg    = (val3 >> FUTEX_OP_OPARG_SHIFT) & FUTEX_OP_OPARG_MASK;
  uint32_t cmparg   =  val3                          & FUTEX_OP_CMPARG_MASK;

  // FUTEX_OP_ARG_SHIFT: oparg is a shift count rather than a literal value
  if (op_code & FUTEX_OP_ARG_SHIFT) {
    op_code &= ~FUTEX_OP_ARG_SHIFT;
    if (oparg >= 32)
      return (uint64_t)(-(int64_t)EINVAL);
    oparg = 1u << oparg;
  }

  // Validate uaddr2
  uint64_t vaddr2 = (uint64_t)uaddr2;
  if ((vaddr2 & (sizeof(uint32_t) - 1)) != 0)
    return (uint64_t)(-(int64_t)EINVAL);
  if (!vmm_is_user_addr_range_valid(vaddr2, sizeof(uint32_t)))
    return (uint64_t)(-(int64_t)EFAULT);

  // Atomically apply the operation to *uaddr2 and capture the old value
  uint32_t old_val = 0;
  if (copy_from_user(&old_val, uaddr2, sizeof(old_val)) != 0)
    return (uint64_t)(-(int64_t)EFAULT);
  for (;;) {
    uint32_t new_val;
    switch (op_code) {
    case FUTEX_OP_SET:
      new_val = oparg;
      break;
    case FUTEX_OP_ADD:
      new_val = old_val + oparg;
      break;
    case FUTEX_OP_OR:
      new_val = old_val | oparg;
      break;
    case FUTEX_OP_ANDN:
      new_val = old_val & ~oparg;
      break;
    case FUTEX_OP_XOR:
      new_val = old_val ^ oparg;
      break;
    default:
      return (uint64_t)(-(int64_t)EINVAL);
    }
    int rc = cmpxchg_user_u32(uaddr2, &old_val, new_val);
    if (rc < 0)
      return (uint64_t)(-(int64_t)EFAULT);
    if (rc == 1)
      break;
  }

  // Wake up to val threads waiting on uaddr (always)
  uint64_t woken = futex_wake(uaddr, val, private);

  // Evaluate the comparison against old_val
  bool cmp_result;
  switch (cmp_code) {
  case FUTEX_OP_CMP_EQ: cmp_result = (old_val == cmparg); break;
  case FUTEX_OP_CMP_NE: cmp_result = (old_val != cmparg); break;
  case FUTEX_OP_CMP_LT: cmp_result = (old_val <  cmparg); break;
  case FUTEX_OP_CMP_LE: cmp_result = (old_val <= cmparg); break;
  case FUTEX_OP_CMP_GT: cmp_result = (old_val >  cmparg); break;
  case FUTEX_OP_CMP_GE: cmp_result = (old_val >= cmparg); break;
  default:
    return (uint64_t)(-(int64_t)EINVAL);
  }

  // Conditionally wake up to val2 threads waiting on uaddr2
  if (cmp_result)
    woken += futex_wake(uaddr2, val2, private);

  return woken;
}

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

/* A PI owner is gone once it has left the task list or published DEAD/ZOMBIE:
 * either way it cannot run the matching FUTEX_UNLOCK_PI anymore. */
static bool futex_pi_owner_gone(uint32_t owner) {
  if (owner == 0)
    return true;

  struct sched_thread_snapshot snap;
  if (!sched_get_thread_snapshot(owner, &snap))
    return true;

  return snap.state == THREAD_DEAD || snap.state == THREAD_ZOMBIE;
}

/* Validate an absolute PI timeout and convert it into remaining LAPIC ticks
 * (ms).  Returns 0 and stores the remaining time, or a negative -errno. */
static int futex_pi_timeout_to_ms(const uint64_t *ts, bool realtime,
                                  uint64_t *remaining_ms) {
  /* ts is the syscall's fault-safe kernel snapshot. */

  uint64_t sec = ts[0];
  uint64_t nsec = ts[1];
  if ((int64_t)sec < 0 || nsec >= 1000000000ULL)
    return -EINVAL;

  uint64_t target_ms = sec * 1000ULL + nsec / 1000000ULL;
  uint64_t now_ms = realtime
      ? rtc_get_boot_timestamp() * 1000ULL + lapic_timer_get_ticks()
      : lapic_timer_get_ticks();

  *remaining_ms = target_ms > now_ms ? target_ms - now_ms : 0;
  return 0;
}

/* FUTEX_LOCK_PI / FUTEX_LOCK_PI2 / FUTEX_TRYLOCK_PI. */
static uint64_t futex_pi_lock(uint32_t *uaddr, bool private,
                              const uint64_t *timeout_ts, bool trylock,
                              bool realtime) {
  struct futex_key key;
  int error = futex_get_key(uaddr, private, &key);
  if (error)
    return (uint64_t)(int64_t)error;

  struct thread *self = sched_get_current();
  if (!self)
    return (uint64_t)(-(int64_t)EFAULT);
  const uint32_t self_tid = self->tid;

  /* Validate the timespec up front even if the lock is free: Linux reports
   * EFAULT/EINVAL for a bad timeout regardless of contention. */
  if (timeout_ts) {
    uint64_t remaining;
    error = futex_pi_timeout_to_ms(timeout_ts, realtime, &remaining);
    if (error)
      return (uint64_t)(int64_t)error;
  }

retry:
  /* Uncontended / recover-from-dead-owner fast path. */
  for (;;) {
    uint32_t cur = futex_uaccess_load32(uaddr, __ATOMIC_ACQUIRE);
    uint32_t owner = cur & FUTEX_TID_MASK;

    if (owner == self_tid)
      return (uint64_t)(-(int64_t)EDEADLK);

    if (owner == 0) {
      /* Keep FUTEX_WAITERS so a racing unlock still knows to look. */
      uint32_t newv = (cur & FUTEX_WAITERS) | self_tid;
      if (futex_uaccess_cas32(uaddr, &cur, newv))
        return 0;
      continue;
    }

    if (futex_pi_owner_gone(owner)) {
      /* The owner died without unlocking.  Take the lock and leave
       * FUTEX_OWNER_DIED set so robust userspace can clean up. */
      uint32_t newv = (cur & FUTEX_WAITERS) | self_tid | FUTEX_OWNER_DIED;
      if (futex_uaccess_cas32(uaddr, &cur, newv))
        return 0;
      continue;
    }

    break; /* held by a live thread */
  }

  if (trylock)
    return (uint64_t)(-(int64_t)EAGAIN);

  /* An expired absolute timeout fails immediately rather than enqueueing. */
  if (timeout_ts) {
    uint64_t remaining;
    error = futex_pi_timeout_to_ms(timeout_ts, realtime, &remaining);
    if (error)
      return (uint64_t)(int64_t)error;
    if (remaining == 0)
      return (uint64_t)(-(int64_t)ETIMEDOUT);
  }

  /* Mark that unlockers must go through the kernel for this word. */
  for (;;) {
    uint32_t cur = futex_uaccess_load32(uaddr, __ATOMIC_ACQUIRE);
    if (cur & FUTEX_WAITERS)
      break;
    if (futex_uaccess_cas32(uaddr, &cur, cur | FUTEX_WAITERS))
      break;
  }

  struct futex_waiter waiter;
  waiter.key = key;
  waiter.bucket = futex_hash_key(key);
  waiter.thread = self;
  waiter.bitset = FUTEX_BITSET_MATCH_ANY;
  waiter.pi = true;
  waiter.acquired = false;
  waiter.queued = false;
  waiter.next = NULL;
  waiter.prev = NULL;

  uint32_t bucket = futex_hash_key(key);
  spinlock_acquire(&futex_hash[bucket].lock);

  /* Re-check under the bucket lock: the owner may have released (or died)
   * while the waiters bit was being set, or a new owner may have acquired the
   * lock in userspace without FUTEX_WAITERS. */
  uint32_t cur = futex_uaccess_load32(uaddr, __ATOMIC_ACQUIRE);
  uint32_t owner = cur & FUTEX_TID_MASK;
  if (owner == 0 || owner == self_tid || futex_pi_owner_gone(owner) ||
      !(cur & FUTEX_WAITERS)) {
    spinlock_release(&futex_hash[bucket].lock);
    goto retry;
  }

  /* FIFO hand-over order. */
  futex_enqueue(bucket, &waiter);

  self->state = THREAD_BLOCKED;
  self->wakeup_ticks = 0;

  if (timeout_ts) {
    uint64_t remaining;
    error = futex_pi_timeout_to_ms(timeout_ts, realtime, &remaining);
    if (error || remaining == 0) {
      self->state = THREAD_RUNNING;
      futex_dequeue(bucket, &waiter);
      spinlock_release(&futex_hash[bucket].lock);
      LOCKDIAG_STAT(futex_timeouts, 1);
      return error ? (uint64_t)(int64_t)error
                   : (uint64_t)(-(int64_t)ETIMEDOUT);
    }
    self->wakeup_ticks = lapic_timer_get_ticks() + remaining;
  }

  /* Same park diagnostics as FUTEX_WAIT; a PI waiter stuck without a
   * hand-over is exactly the shape a lost-wakeup report must be able to name. */
  self->in_futex_wait = true;
  self->blocked_since_ms = lapic_timer_get_ticks();
  self->futex_bucket = bucket;
  self->blocked_reported = false;
  LOCKDIAG_STAT(futex_waits, 1);

  spinlock_release(&futex_hash[bucket].lock);
  if (self->state == THREAD_BLOCKED)
    sched_yield();

  self->in_futex_wait = false;
  self->blocked_since_ms = 0;

  /* Remove ourselves if unlock did not already do so, then check whether the
   * lock was handed over. */
  uint32_t final_bucket = futex_lock_waiter(&waiter);
  if (waiter.queued) {
    futex_dequeue(final_bucket, &waiter);
  }
  bool acquired = waiter.acquired;
  spinlock_release(&futex_hash[final_bucket].lock);

  if (acquired)
    return 0;
  if (thread_has_pending_signal(self))
    return (uint64_t)(-(int64_t)EINTR);
  if (timeout_ts)
    return (uint64_t)(-(int64_t)ETIMEDOUT);

  /* Spurious wake without the lock: try again. */
  goto retry;
}

/* FUTEX_UNLOCK_PI: hand the lock to the first queued waiter, or clear it. */
static uint64_t futex_pi_unlock(uint32_t *uaddr, bool private) {
  struct futex_key key;
  int error = futex_get_key(uaddr, private, &key);
  if (error)
    return (uint64_t)(int64_t)error;

  struct thread *self = sched_get_current();
  if (!self)
    return (uint64_t)(-(int64_t)EFAULT);

  uint32_t cur = futex_uaccess_load32(uaddr, __ATOMIC_ACQUIRE);
  if ((cur & FUTEX_TID_MASK) != self->tid)
    return (uint64_t)(-(int64_t)EPERM);

  uint32_t bucket = futex_hash_key(key);
  hal_irq_state_t irq_flags = hal_irq_save();
  uint64_t lock_flags[2];
  futex_bucket_acquire(bucket, bucket, lock_flags);

  struct futex_waiter *next = NULL;
  for (struct futex_waiter *w = futex_hash[bucket].head; w; w = w->next) {
    if (w->pi && w->thread && w->thread->state == THREAD_BLOCKED &&
        futex_key_equal(w->key, key)) {
      next = w;
      break;
    }
  }

  if (!next) {
    /* No blocked waiter (or a stale FUTEX_WAITERS bit): release. */
    futex_uaccess_store32(uaddr, 0, __ATOMIC_RELEASE);
    futex_bucket_release(bucket, bucket, lock_flags);
    hal_irq_restore(irq_flags);
    return 0;
  }

  futex_dequeue(bucket, next);

  /* Keep FUTEX_WAITERS set while more blocked waiters remain. */
  uint32_t newv = next->thread->tid;
  for (struct futex_waiter *w = futex_hash[bucket].head; w; w = w->next) {
    if (w->pi && w->thread && w->thread->state == THREAD_BLOCKED &&
        futex_key_equal(w->key, key)) {
      newv |= FUTEX_WAITERS;
      break;
    }
  }

  next->acquired = true;
  futex_uaccess_store32(uaddr, newv, __ATOMIC_RELEASE);
  /* Hand the lock over outside the bucket lock; the claim keeps the waiter's
   * stack alive until the wake lands (see the deferred wake note above). */
  struct thread *woken = next->thread;
  futex_wake_claim(woken);
  futex_bucket_release(bucket, bucket, lock_flags);
  sched_wakeup(woken);
  __atomic_sub_fetch(&woken->futex_wake_claims, 1, __ATOMIC_RELEASE);
  hal_irq_restore(irq_flags);
  return 0;
}

// sys_futex dispatcher
static uint64_t sys_futex(uint64_t uaddr_val, uint64_t op_val, uint64_t val_arg,
                          uint64_t timeout_ptr, uint64_t uaddr2_val,
                          uint64_t val3) {
  (void)val3;

  uint32_t *uaddr = (uint32_t *)uaddr_val;
  bool private = (op_val & FUTEX_PRIVATE_FLAG) != 0;
  int op = (int)(op_val & FUTEX_CMD_MASK);
  uint32_t val = (uint32_t)val_arg;
  /* Only wait/PI-lock operations interpret argument four as a timespec.
   * Requeue and wake-op use it as a scalar count. Snapshot before locking. */
  uint64_t timeout[2];
  bool timed_op = op == FUTEX_WAIT || op == FUTEX_WAIT_BITSET ||
                  op == FUTEX_WAIT_REQUEUE_PI || op == FUTEX_LOCK_PI ||
                  op == FUTEX_LOCK_PI2;
  if (timeout_ptr && timed_op) {
    struct thread *t = sched_get_current();
    if (t && t->seccomp_compat_dispatch) {
      int32_t narrow[2];
      if (copy_from_user(narrow, (void *)timeout_ptr, sizeof(narrow)))
        return (uint64_t)-EFAULT;
      timeout[0] = (uint64_t)(int64_t)narrow[0];
      timeout[1] = (uint64_t)(int64_t)narrow[1];
    } else if (copy_from_user(timeout, (void *)timeout_ptr, sizeof(timeout))) {
      return (uint64_t)-EFAULT;
    }
    if ((int64_t)timeout[0] < 0 || timeout[1] >= 1000000000ULL)
      return (uint64_t)-EINVAL;
    timeout_ptr = (uint64_t)timeout;
  }


  switch (op) {
  case FUTEX_WAIT: {
    const uint64_t *timeout =
        timeout_ptr ? (const uint64_t *)timeout_ptr : NULL;
    bool is_abs = (op_val & FUTEX_CLOCK_REALTIME) != 0;
    return futex_wait(uaddr, val, timeout, private, is_abs,
                      (op_val & FUTEX_CLOCK_REALTIME) != 0, FUTEX_BITSET_MATCH_ANY);
  }

  case FUTEX_WAIT_BITSET: {
    if (val3 == 0)
      return (uint64_t)(-(int64_t)EINVAL);
    const uint64_t *timeout =
        timeout_ptr ? (const uint64_t *)timeout_ptr : NULL;
    bool is_abs = true; // FUTEX_WAIT_BITSET timeout is absolute
    return futex_wait(uaddr, val, timeout, private, is_abs,
                      (op_val & FUTEX_CLOCK_REALTIME) != 0, (uint32_t)val3);
  }

  case FUTEX_WAKE: {
    uint64_t woken = futex_wake(uaddr, val, private);
    if (woken == 0 && !private) {
      woken = futex_wake(uaddr, val, true);
    }
    return woken;
  }

  case FUTEX_WAKE_BITSET: {
    if (val3 == 0)
      return (uint64_t)(-(int64_t)EINVAL);
    uint64_t woken = futex_wake_bitset(uaddr, val, (uint32_t)val3, private);
    if (woken == 0 && !private) {
      woken = futex_wake_bitset(uaddr, val, (uint32_t)val3, true);
    }
    return woken;
  }

  case FUTEX_REQUEUE:
    return futex_requeue(uaddr, val, (uint32_t)timeout_ptr,
                         (uint32_t *)uaddr2_val, private);

  case FUTEX_CMP_REQUEUE:
  case FUTEX_CMP_REQUEUE_PI:
    return futex_cmp_requeue(uaddr, val, (uint32_t)timeout_ptr,
                             (uint32_t *)uaddr2_val, (uint32_t)val3, private);

  case FUTEX_WAIT_REQUEUE_PI: {
    const uint64_t *timeout =
        timeout_ptr ? (const uint64_t *)timeout_ptr : NULL;
    bool is_abs = true; // requeue wait uses an absolute deadline
    return futex_wait(uaddr, val, timeout, private, is_abs,
                      (op_val & FUTEX_CLOCK_REALTIME) != 0, FUTEX_BITSET_MATCH_ANY);
  }

  case FUTEX_WAKE_OP:
    return futex_wake_op(uaddr, val, (uint32_t)timeout_ptr,
                         (uint32_t *)uaddr2_val, (uint32_t)val3, private);

  case FUTEX_LOCK_PI: {
    const uint64_t *timeout =
        timeout_ptr ? (const uint64_t *)timeout_ptr : NULL;
    /* FUTEX_LOCK_PI timeouts are always absolute CLOCK_REALTIME values. */
    return futex_pi_lock(uaddr, private, timeout, false, true);
  }

  case FUTEX_LOCK_PI2: {
    const uint64_t *timeout =
        timeout_ptr ? (const uint64_t *)timeout_ptr : NULL;
    bool realtime = (op_val & FUTEX_CLOCK_REALTIME) != 0;
    return futex_pi_lock(uaddr, private, timeout, false, realtime);
  }

  case FUTEX_TRYLOCK_PI:
    /* The timeout is meaningless for a non-blocking lock. */
    return futex_pi_lock(uaddr, private, NULL, true, false);

  case FUTEX_UNLOCK_PI:
    return futex_pi_unlock(uaddr, private);

  default:
    kprintf("%s", ("[FUTEX] Unsupported op: "));
    kprintf("%llu", (unsigned long long)(op_val));
    kprintf("%s", ("\n"));
    return (uint64_t)(-(int64_t)EINVAL);
  }
}

/* futex_waitv(2): wait on up to 128 32-bit futexes; returns the index of the
 * woken entry. Waiters are heap-allocated (128 on the kernel stack would blow
 * it) and each links into its own bucket, all pointing at this thread. */
#define FUTEX_WAITV_MAX 128
#define FUTEX2_SIZE_MASK 0x03
#define FUTEX2_SIZE_U32 0x02
#define FUTEX2_PRIVATE 128
struct futex_waitv_user {
  uint64_t val;
  uint64_t uaddr;
  uint32_t flags;
  uint32_t reserved;
};

static int futex_waitv_unqueue_all(struct futex_waiter *w, uint32_t n) {
  int woken = -1;
  for (uint32_t i = 0; i < n; i++) {
    uint32_t b = futex_lock_waiter(&w[i]);
    if (w[i].queued)
      futex_dequeue(b, &w[i]);
    else if (woken < 0)
      woken = (int)i;
    spinlock_release(&futex_hash[b].lock);
  }
  return woken;
}

static uint64_t sys_futex_waitv(uint64_t waiters_ptr, uint64_t nr,
                                uint64_t flags, uint64_t timeout_ptr,
                                uint64_t clockid, uint64_t a6) {
  (void)a6;
  if (flags || nr == 0 || nr > FUTEX_WAITV_MAX)
    return (uint64_t)-EINVAL;
  if (!waiters_ptr)
    return (uint64_t)-EINVAL;
  uint64_t ts[2];
  bool have_timeout = timeout_ptr != 0;
  if (have_timeout) {
    if (clockid != 0 && clockid != 1)
      return (uint64_t)-EINVAL;
    if (copy_from_user(ts, (void *)timeout_ptr, sizeof(ts)))
      return (uint64_t)-EFAULT;
    if ((int64_t)ts[0] < 0 || ts[1] >= 1000000000ULL)
      return (uint64_t)-EINVAL;
  }

  struct thread *self = sched_get_current();
  if (!self)
    return (uint64_t)-EFAULT;

  size_t ubytes = (size_t)nr * sizeof(struct futex_waitv_user);
  struct futex_waitv_user *uv = kmalloc(ubytes);
  struct futex_waiter *w = kmalloc((size_t)nr * sizeof(*w));
  uint64_t ret = 0;
  if (!uv || !w) {
    ret = (uint64_t)-12; /* ENOMEM */
    goto out;
  }
  if (copy_from_user(uv, (void *)waiters_ptr, ubytes)) {
    ret = (uint64_t)-EFAULT;
    goto out;
  }
  for (uint32_t i = 0; i < nr; i++) {
    if (uv[i].reserved || (uv[i].flags & ~(FUTEX2_SIZE_MASK | FUTEX2_PRIVATE)) ||
        (uv[i].flags & FUTEX2_SIZE_MASK) != FUTEX2_SIZE_U32 ||
        (uv[i].val >> 32)) {
      ret = (uint64_t)-EINVAL;
      goto out;
    }
    int err = futex_get_key((uint32_t *)uv[i].uaddr,
                            (uv[i].flags & FUTEX2_PRIVATE) != 0, &w[i].key);
    if (err) {
      ret = (uint64_t)(int64_t)err;
      goto out;
    }
    w[i].bucket = futex_hash_key(w[i].key);
    w[i].thread = self;
    w[i].bitset = 0xffffffffU;
    w[i].pi = false;
    w[i].acquired = false;
    w[i].queued = false;
    w[i].next = w[i].prev = NULL;
  }

  uint64_t deadline = 0;
  if (have_timeout) {
    uint64_t now = lapic_timer_get_ticks();
    int terr = futex_wait_deadline(ts, true, clockid == 0, now, &deadline);
    if (terr) {
      ret = (uint64_t)(int64_t)terr;
      goto out;
    }
  }

  /* Enqueue each waiter before checking its value so a concurrent wake can
   * never be lost; abort with EAGAIN on the first mismatch. */
  for (uint32_t i = 0; i < nr; i++) {
    spinlock_acquire(&futex_hash[w[i].bucket].lock);
    futex_enqueue(w[i].bucket, &w[i]);
    uint32_t cur = futex_uaccess_load32((uint32_t *)uv[i].uaddr,
                                        __ATOMIC_SEQ_CST);
    spinlock_release(&futex_hash[w[i].bucket].lock);
    if (cur != (uint32_t)uv[i].val) {
      int woken = futex_waitv_unqueue_all(w, i + 1);
      ret = woken >= 0 ? (uint64_t)woken : (uint64_t)-EAGAIN;
      goto out;
    }
  }

  for (;;) {
    if (have_timeout && lapic_timer_get_ticks() >= deadline) {
      int woken = futex_waitv_unqueue_all(w, (uint32_t)nr);
      ret = woken >= 0 ? (uint64_t)woken : (uint64_t)-ETIMEDOUT;
      break;
    }
    /* Publish BLOCKED, then look for a wake that already dequeued one of our
     * waiters: either we see it here or the waker's sched_wakeup follows. */
    hal_irq_state_t irq = hal_irq_save();
    self->wakeup_ticks = have_timeout ? deadline : 0;
    __atomic_store_n(&self->state, THREAD_BLOCKED, __ATOMIC_SEQ_CST);
    bool any_woken = false;
    for (uint32_t i = 0; i < nr && !any_woken; i++)
      any_woken = !__atomic_load_n(&w[i].queued, __ATOMIC_SEQ_CST);
    if (any_woken || thread_has_pending_signal(self))
      self->state = THREAD_RUNNING;
    hal_irq_restore(irq);
    if (self->state == THREAD_BLOCKED)
      sched_yield();
    self->wakeup_ticks = 0;

    bool any = false;
    for (uint32_t i = 0; i < nr && !any; i++)
      any = !__atomic_load_n(&w[i].queued, __ATOMIC_SEQ_CST);
    if (any || thread_has_pending_signal(self)) {
      int woken = futex_waitv_unqueue_all(w, (uint32_t)nr);
      ret = woken >= 0 ? (uint64_t)woken : (uint64_t)-EINTR;
      break;
    }
  }

out:
  if (uv)
    kfree(uv);
  if (w)
    kfree(w);
  return ret;
}

// Registration
uint64_t futex_wake_user(uint32_t *uaddr, uint32_t count) {
  // CLONE_CHILD_CLEARTID is paired with pthread-private futex waits in musl,
  // but glibc pthread_join/lll_wait_tid uses shared futex waits (LLL_SHARED).
  // Wake private waiters first, and if there are remaining slots, wake shared waiters.
  uint64_t woken = futex_wake(uaddr, count, true);
  if (woken < count) {
    woken += futex_wake(uaddr, count - (uint32_t)woken, false);
  }
  return woken;
}
/* Per-bucket wake traffic is defined next to the hash table above; this is the
 * read side used by the hang report. */
uint64_t futex_bucket_stats(uint32_t bucket, uint64_t *wakes,
                            uint64_t *no_match) {
  if (bucket >= FUTEX_HASH_SIZE)
    return 0;
  if (wakes)
    *wakes = __atomic_load_n(&futex_hash[bucket].wakes, __ATOMIC_RELAXED);
  if (no_match)
    *no_match = __atomic_load_n(&futex_hash[bucket].nomatch, __ATOMIC_RELAXED);
  return 1;
}
void syscall_register_futex(void) {
  // Registration runs before userspace and makes lazy initialization and its
  // race/branch unnecessary in every futex operation.
  futex_init_once();
  syscall_register(SYS_FUTEX, sys_futex);
  syscall_register(449, sys_futex_waitv);
}
