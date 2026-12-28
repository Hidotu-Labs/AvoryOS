#include "uacpi_host_internal.h"

static void acpi_spin_ns(uint64_t ns) {
  uint64_t start = lapic_timer_get_ns();
  if (!start) {
    /* No timebase yet: port 0x80 writes take roughly a microsecond. */
    for (uint64_t i = 0; i < ns / 1000 + 1; i++)
      io_wait();
    return;
  }
  while (lapic_timer_get_ns() - start < ns)
    hal_cpu_relax();
}

void uacpi_kernel_stall(uacpi_u8 usec) { acpi_spin_ns((uint64_t)usec * 1000); }

/* Whether the caller may give up the CPU: a real thread, interrupts on, and
 * not inside a sleep-state transition. */
static bool acpi_can_block(void) {
  if (__atomic_load_n(&acpi_host_atomic, __ATOMIC_ACQUIRE))
    return false;
  struct thread *t = sched_get_current();
  if (!t || t->is_idle)
    return false;
  hal_irq_state_t state = hal_irq_save();
  hal_irq_restore(state);
  return spinlock_irq_was_enabled(state);
}

/* True when the monotonic timebase is not advancing (TSC frequency never
 * calibrated: lapic_timer_get_ms/ns both stay at 0). Every deadline and
 * wakeup built on it would then wait forever, so waits fall back to
 * bounded busy loops instead. At healthy boot the counters are long past
 * 0 by the time ACPI runs, so this only fires on a dead timebase. */
static bool acpi_timebase_dead(void) {
  return lapic_timer_get_ms() == 0 && lapic_timer_get_ns() == 0;
}

static bool acpi_irqs_enabled(void) {
  hal_irq_state_t state = hal_irq_save();
  bool enabled = spinlock_irq_was_enabled(state);
  hal_irq_restore(state);
  return enabled;
}

void uacpi_kernel_sleep(uacpi_u64 msec) {
  if (!acpi_can_block() || acpi_timebase_dead()) {
    acpi_spin_ns(msec * 1000000ULL);
    return;
  }
  struct thread *t = sched_get_current();
  uint64_t target = lapic_timer_get_ticks() + msec;
  while (lapic_timer_get_ticks() < target) {
    t->wakeup_ticks = target;
    t->state = THREAD_SLEEPING;
    sched_yield();
    t->wakeup_ticks = 0;
  }
}

/* ── Semaphores ──────────────────────────────────────────────────────────── */

struct acpi_sem {
  spinlock_t lock;
  uint32_t count;
  wait_queue_t wq;
};

uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 initial_units) {
  struct acpi_sem *s = kmalloc(sizeof(*s));
  if (!s)
    return UACPI_NULL;
  memset(s, 0, sizeof(*s));
  spinlock_init(&s->lock);
  wait_queue_init(&s->wq);
  s->count = initial_units;
  return s;
}

void uacpi_kernel_free_semaphore(uacpi_handle handle) { kfree(handle); }

uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle handle,
                                             uacpi_u16 timeout_ms) {
  struct acpi_sem *s = handle;
  bool infinite = timeout_ms == 0xFFFF;
  uint64_t deadline = lapic_timer_get_ms() + timeout_ms;
  /* Decide before taking s->lock: spinlock_acquire_save() turns interrupts
   * off, which would make every caller look unable to block. kacpid then
   * spun forever on its empty queue and starved boot on the BSP. */
  bool can_block = acpi_can_block();
  /* With a dead timebase the deadline below never expires and a blocked
   * thread is never woken by wakeup_ticks, so spin with an iteration
   * budget instead (io_wait paces each spin iteration to ~1us). */
  bool dead = acpi_timebase_dead();
  uint64_t spin_budget =
      dead && !infinite ? (uint64_t)timeout_ms * 1000 + 10000 : 0;
  bool may_yield = !dead && acpi_irqs_enabled() &&
                   !__atomic_load_n(&acpi_host_atomic, __ATOMIC_ACQUIRE);
  if (dead)
    can_block = false;
  uint64_t spins = 0;

  for (;;) {
    uint64_t flags;
    spinlock_acquire_save(&s->lock, &flags);
    if (s->count) {
      s->count--;
      spinlock_release_restore(&s->lock, flags);
      return UACPI_STATUS_OK;
    }
    uint64_t now = lapic_timer_get_ms();
    if (!infinite && (timeout_ms == 0 || now >= deadline)) {
      spinlock_release_restore(&s->lock, flags);
      return UACPI_STATUS_TIMEOUT;
    }
    if (!can_block) {
      spinlock_release_restore(&s->lock, flags);
      hal_cpu_relax();
      if (dead) {
        io_wait();
        if (!infinite && --spin_budget == 0)
          return UACPI_STATUS_TIMEOUT;
      }
      /* The holder may be kacpid on this same CPU (caller is the boot /
       * idle thread, which cannot block). Yield periodically so it can
       * run and release the unit instead of relying on timer preemption
       * alone. Never during sleep-state transitions (atomic). */
      if (may_yield &&
          !__atomic_load_n(&acpi_host_atomic, __ATOMIC_ACQUIRE) &&
          (++spins & 1023) == 0)
        sched_yield();
      continue;
    }

    /* Queue ourselves before dropping the lock, so a signal that lands
     * between the unlock and sched_yield() finds us and wakes us. */
    struct thread *t = sched_get_current();
    wait_queue_entry_t entry = {.thread = t};
    t->wakeup_ticks = infinite ? 0 : deadline;
    t->state = THREAD_BLOCKED;
    wait_queue_add(&s->wq, &entry);
    spinlock_release_restore(&s->lock, flags);
    sched_yield();
    t->state = THREAD_RUNNING;
    t->wakeup_ticks = 0;
    wait_queue_remove(&s->wq, &entry);
  }
}

void uacpi_kernel_signal_semaphore(uacpi_handle handle) {
  struct acpi_sem *s = handle;
  uint64_t flags;
  spinlock_acquire_save(&s->lock, &flags);
  s->count++;
  spinlock_release_restore(&s->lock, flags);
  wait_queue_wake_one(&s->wq);
}

/* ── Threads, interrupts and spinlocks ───────────────────────────────────── */

uacpi_thread_id uacpi_kernel_get_thread_id(void) {
  struct thread *t = sched_get_current();
  if (t)
    return (uacpi_thread_id)t;
  /* Boot context without a thread: one id per CPU. */
  return (uacpi_thread_id)cpu_get_current();
}

uacpi_interrupt_state uacpi_kernel_disable_interrupts(void) {
  return (uacpi_interrupt_state)hal_irq_save();
}

void uacpi_kernel_restore_interrupts(uacpi_interrupt_state state) {
  hal_irq_restore((hal_irq_state_t)state);
}

uacpi_handle uacpi_kernel_create_spinlock(void) {
  spinlock_t *lock = kmalloc(sizeof(*lock));
  if (lock)
    spinlock_init(lock);
  return lock;
}

void uacpi_kernel_free_spinlock(uacpi_handle handle) { kfree(handle); }

uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle handle) {
  uint64_t flags;
  spinlock_acquire_save((spinlock_t *)handle, &flags);
  return (uacpi_cpu_flags)flags;
}

void uacpi_kernel_unlock_spinlock(uacpi_handle handle, uacpi_cpu_flags flags) {
  spinlock_release_restore((spinlock_t *)handle, (uint64_t)flags);
}

uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request *req) {
  switch (req->type) {
  case UACPI_FIRMWARE_REQUEST_TYPE_BREAKPOINT:
    break;
  case UACPI_FIRMWARE_REQUEST_TYPE_FATAL:
    kprintf("[ACPI] firmware fatal error: type 0x%x code 0x%x arg 0x%llx\n",
            (unsigned)req->fatal.type, (unsigned)req->fatal.code,
            (unsigned long long)req->fatal.arg);
    break;
  }
  return UACPI_STATUS_OK;
}

/* SCI and any other uACPI interrupt: the native dispatcher has no context
 * pointer, so the IRQ number indexes this table. */
#define ACPI_MAX_IRQS 224

static struct {
  uacpi_interrupt_handler handler;
  uacpi_handle ctx;
} acpi_irqs[ACPI_MAX_IRQS];
static volatile uint32_t acpi_irq_inflight;

static void acpi_irq_trampoline(struct registers *regs) {
  uint32_t irq = (uint32_t)regs->int_no - 32;
  if (irq >= ACPI_MAX_IRQS)
    return;
  uacpi_interrupt_handler handler = acpi_irqs[irq].handler;
  if (!handler)
    return;
  __atomic_add_fetch(&acpi_irq_inflight, 1, __ATOMIC_ACQ_REL);
  handler(acpi_irqs[irq].ctx);
  __atomic_sub_fetch(&acpi_irq_inflight, 1, __ATOMIC_ACQ_REL);
}

uacpi_status uacpi_kernel_install_interrupt_handler(
    uacpi_u32 irq, uacpi_interrupt_handler handler, uacpi_handle ctx,
    uacpi_handle *out_irq_handle) {
  if (irq >= ACPI_MAX_IRQS)
    return UACPI_STATUS_INVALID_ARGUMENT;
  if (acpi_irqs[irq].handler)
    return UACPI_STATUS_ALREADY_EXISTS;

  /* The SCI is a shared, level-triggered, active-low interrupt. A MADT
   * override with explicit polarity/trigger wins (flags 0 makes
   * irq_install_handler apply it); otherwise route level/low ourselves. */
  uint32_t gsi = irq;
  uint16_t iso_flags = 0;
  uint16_t flags = 0x000F;
  if (acpi_get_irq_override((uint8_t)irq, &gsi, &iso_flags)) {
    if (iso_flags & (ACPI_MADT_POLARITY_MASK | ACPI_MADT_TRIGGERING_MASK))
      flags = 0;
    else if (gsi != irq) {
      /* irq_install_handler() only applies the GSI remap with flags 0. */
      kprintf("[ACPI] IRQ %u -> GSI %u override is conforming; routing "
              "with ISA defaults\n", (unsigned)irq, (unsigned)gsi);
      flags = 0;
    }
  }

  acpi_irqs[irq].ctx = ctx;
  __atomic_store_n(&acpi_irqs[irq].handler, handler, __ATOMIC_RELEASE);
  if (!irq_install_handler((uint8_t)irq, acpi_irq_trampoline, flags)) {
    acpi_irqs[irq].handler = UACPI_NULL;
    return UACPI_STATUS_INTERNAL_ERROR;
  }
  *out_irq_handle = (uacpi_handle)(uintptr_t)(irq + 1);
  return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_uninstall_interrupt_handler(
    uacpi_interrupt_handler handler, uacpi_handle irq_handle) {
  uint32_t irq = (uint32_t)(uintptr_t)irq_handle - 1;
  if (irq >= ACPI_MAX_IRQS || acpi_irqs[irq].handler != handler)
    return UACPI_STATUS_INVALID_ARGUMENT;
  irq_uninstall_handler((uint8_t)irq, acpi_irq_trampoline);
  __atomic_store_n(&acpi_irqs[irq].handler, UACPI_NULL, __ATOMIC_RELEASE);
  return UACPI_STATUS_OK;
}

/* ── Deferred work: the kacpid thread ────────────────────────────────────── */

struct acpi_work {
  struct acpi_work *next;
  uacpi_work_handler handler;
  uacpi_handle ctx;
};

static spinlock_t acpi_work_lock = SPINLOCK_INIT;
static struct acpi_work *acpi_work_head, *acpi_work_tail;
static uacpi_handle acpi_work_sem;
static volatile uint32_t acpi_work_pending; /* queued + running */
static struct thread *acpi_worker;

/* Pops and runs one queued item; false if the queue was empty. */
static bool acpi_run_one_work(void) {
  uint64_t flags;
  spinlock_acquire_save(&acpi_work_lock, &flags);
  struct acpi_work *w = acpi_work_head;
  if (w) {
    acpi_work_head = w->next;
    if (!acpi_work_head)
      acpi_work_tail = NULL;
  }
  spinlock_release_restore(&acpi_work_lock, flags);
  if (!w)
    return false;
  /* The handler may reschedule or free the item: take what we need first. */
  uacpi_work_handler handler = w->handler;
  uacpi_handle ctx = w->ctx;
  handler(ctx);
  __atomic_sub_fetch(&acpi_work_pending, 1, __ATOMIC_ACQ_REL);
  return true;
}

static void acpi_worker_main(void) {
  for (;;) {
    uacpi_kernel_wait_for_semaphore(acpi_work_sem, 0xFFFF);
    (void)acpi_run_one_work();
  }
}

bool acpi_host_start_worker(void) {
  if (acpi_worker)
    return true;
  acpi_work_sem = uacpi_kernel_create_semaphore(0);
  if (!acpi_work_sem)
    return false;
  /* GPE methods should run on CPU0 (firmware SMI quirks). */
  acpi_worker = sched_create_kernel_thread(acpi_worker_main, cpu_get_bsp(),
                                           false);
  if (!acpi_worker)
    return false;
  strcpy(acpi_worker->comm, "kacpid");
  sched_enqueue_thread(acpi_worker, cpu_get_bsp());
  return true;
}

uacpi_handle uacpi_kernel_create_work_item(void) {
  struct acpi_work *w = kmalloc(sizeof(*w));
  if (w)
    memset(w, 0, sizeof(*w));
  return w;
}

void uacpi_kernel_free_work_item(uacpi_handle handle) { kfree(handle); }

void uacpi_kernel_schedule_work(uacpi_work_type type, uacpi_handle work_item,
                                uacpi_work_handler handler, uacpi_handle ctx) {
  (void)type;
  struct acpi_work *w = work_item;
  w->handler = handler;
  w->ctx = ctx;
  w->next = NULL;
  __atomic_add_fetch(&acpi_work_pending, 1, __ATOMIC_ACQ_REL);
  uint64_t flags;
  spinlock_acquire_save(&acpi_work_lock, &flags);
  if (acpi_work_tail)
    acpi_work_tail->next = w;
  else
    acpi_work_head = w;
  acpi_work_tail = w;
  spinlock_release_restore(&acpi_work_lock, flags);
  uacpi_kernel_signal_semaphore(acpi_work_sem);
}

/* Upper bound for quiescing GPE/notify work. Healthy firmware drains its
 * queue in milliseconds; a wedged AML method, a dead EC or an SCI storm
 * (new work arriving as fast as it drains) must not hang boot inside
 * uACPI_finalize_gpe_initialization() for ever. Returning TIMEOUT lets
 * uACPI carry on assuming quiescence - racing a still-running GPE method
 * is survivable, a hung boot is not. */
#define ACPI_WORK_WAIT_MS 10000ULL

uacpi_status uacpi_kernel_wait_for_work_completion(void) {
  bool dead = acpi_timebase_dead();
  uint64_t deadline_ms = lapic_timer_get_ms() + ACPI_WORK_WAIT_MS;
  uint64_t guard = 0;

  while (__atomic_load_n(&acpi_irq_inflight, __ATOMIC_ACQUIRE)) {
    if ((!dead && lapic_timer_get_ms() >= deadline_ms) ||
        (dead && ++guard > 50000000ULL)) {
      kprintf("[ACPI] timed out waiting for interrupts to quiesce "
              "(pending work %u)\n",
              (unsigned)__atomic_load_n(&acpi_work_pending, __ATOMIC_ACQUIRE));
      return UACPI_STATUS_TIMEOUT;
    }
    hal_cpu_relax();
  }
  guard = 0;
  while (__atomic_load_n(&acpi_work_pending, __ATOMIC_ACQUIRE)) {
    if ((!dead && lapic_timer_get_ms() >= deadline_ms) ||
        (dead && ++guard > 10000ULL)) {
      kprintf("[ACPI] timed out waiting for deferred work to quiesce "
              "(%u items pending)\n",
              (unsigned)__atomic_load_n(&acpi_work_pending, __ATOMIC_ACQUIRE));
      return UACPI_STATUS_TIMEOUT;
    }
    /* kacpid lives on the BSP; boot code running there cannot let it in,
     * so drain the queue here. A semaphore unit left behind only makes
     * kacpid find an empty queue later. */
    if (!acpi_can_block()) {
      if (!acpi_run_one_work()) {
        hal_cpu_relax();
        if (dead)
          for (int i = 0; i < 100; i++)
            io_wait();
      }
      continue;
    }
    uacpi_kernel_sleep(1);
  }
  return UACPI_STATUS_OK;
}
