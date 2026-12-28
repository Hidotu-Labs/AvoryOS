#include "sys_futex_internal.h"

// Futex operation constants (Linux ABI)
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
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
#define EDEADLK 35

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

/* Also breaks copy-on-write. The word keeps its value. */
static int futex_fault_in_write(uint32_t *uaddr) {
  uint32_t word;
  if (copy_from_user(&word, uaddr, sizeof(word)))
    return -EFAULT;
  return cmpxchg_user_u32(uaddr, &word, word) < 0 ? -EFAULT : 0;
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
    uint32_t cur;
    if (copy_from_user(&cur, uaddr, sizeof(cur)))
      return (uint64_t)(-(int64_t)EFAULT);
    uint32_t owner = cur & FUTEX_TID_MASK;

    if (owner == self_tid)
      return (uint64_t)(-(int64_t)EDEADLK);

    if (owner == 0) {
      /* Keep FUTEX_WAITERS so a racing unlock still knows to look. */
      uint32_t newv = (cur & FUTEX_WAITERS) | self_tid;
      int rc = cmpxchg_user_u32(uaddr, &cur, newv);
      if (rc < 0)
        return (uint64_t)(-(int64_t)EFAULT);
      if (rc)
        return 0;
      continue;
    }

    if (futex_pi_owner_gone(owner)) {
      /* The owner died without unlocking.  Take the lock and leave
       * FUTEX_OWNER_DIED set so robust userspace can clean up. */
      uint32_t newv = (cur & FUTEX_WAITERS) | self_tid | FUTEX_OWNER_DIED;
      int rc = cmpxchg_user_u32(uaddr, &cur, newv);
      if (rc < 0)
        return (uint64_t)(-(int64_t)EFAULT);
      if (rc)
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
    uint32_t cur;
    if (copy_from_user(&cur, uaddr, sizeof(cur)))
      return (uint64_t)(-(int64_t)EFAULT);
    if (cur & FUTEX_WAITERS)
      break;
    int rc = cmpxchg_user_u32(uaddr, &cur, cur | FUTEX_WAITERS);
    if (rc < 0)
      return (uint64_t)(-(int64_t)EFAULT);
    if (rc)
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
  uint32_t cur;
  if (load_user_u32_nofault(&cur, uaddr)) {
    spinlock_release(&futex_hash[bucket].lock);
    goto retry; /* its first access pages the word in, or fails */
  }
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
  futex_cancel_park_on_signal(self);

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
  int error;
retry:
  error = futex_get_key(uaddr, private, &key);
  if (error)
    return (uint64_t)(int64_t)error;

  struct thread *self = sched_get_current();
  if (!self)
    return (uint64_t)(-(int64_t)EFAULT);

  uint32_t cur;
  if (copy_from_user(&cur, uaddr, sizeof(cur)))
    return (uint64_t)(-(int64_t)EFAULT);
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

  /* No blocked waiter (or a stale FUTEX_WAITERS bit): release with 0.
   * Otherwise keep FUTEX_WAITERS set while more blocked waiters remain. */
  uint32_t newv = next ? next->thread->tid : 0;
  for (struct futex_waiter *w = next ? futex_hash[bucket].head : NULL; w;
       w = w->next) {
    if (w != next && w->pi && w->thread && w->thread->state == THREAD_BLOCKED &&
        futex_key_equal(w->key, key)) {
      newv |= FUTEX_WAITERS;
      break;
    }
  }

  /* Store first: nothing is handed over yet if the word is not writable. */
  if (store_user_u32_nofault(uaddr, newv)) {
    futex_bucket_release(bucket, bucket, lock_flags);
    hal_irq_restore(irq_flags);
    error = futex_fault_in_write(uaddr);
    if (error)
      return (uint64_t)(int64_t)error;
    goto retry;
  }
  if (!next) {
    futex_bucket_release(bucket, bucket, lock_flags);
    hal_irq_restore(irq_flags);
    return 0;
  }
  futex_dequeue(bucket, next);
  next->acquired = true;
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
enqueue_all:
  for (uint32_t i = 0; i < nr; i++) {
    spinlock_acquire(&futex_hash[w[i].bucket].lock);
    futex_enqueue(w[i].bucket, &w[i]);
    uint32_t cur = 0;
    bool faulted =
        load_user_u32_nofault(&cur, (const uint32_t *)uv[i].uaddr) != 0;
    spinlock_release(&futex_hash[w[i].bucket].lock);
    if (faulted) {
      /* Paging in can sleep, so no waiter may stay queued across it. */
      int woken = futex_waitv_unqueue_all(w, i + 1);
      if (woken >= 0) {
        ret = (uint64_t)woken;
        goto out;
      }
      if (futex_fault_in_read((const uint32_t *)uv[i].uaddr)) {
        ret = (uint64_t)-EFAULT;
        goto out;
      }
      goto enqueue_all;
    }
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
