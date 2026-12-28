#include <ascension/cpu/smp_call.h>
#include <ascension/apic/lapic.h>
#include <ascension/cpu/isr.h>
#include "smp.h"
#include "lock/spinlock.h"
#include "hal/hal.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Only one synchronous remote call is in flight at a time; the caller's stack
 * context stays valid until the target acknowledges completion. */
static spinlock_t smp_call_lock = SPINLOCK_INIT;
static int smp_call_vector = -1;
static volatile uint32_t smp_call_state; /* 0 idle, 1 pending, 2 complete */
static void (*volatile smp_call_fn)(void *);
static void *volatile smp_call_ctx;

static void smp_call_ipi_handler(struct registers *regs) {
  (void)regs;
  if (__atomic_load_n(&smp_call_state, __ATOMIC_ACQUIRE) != 1)
    return;
  smp_call_fn_t fn = smp_call_fn;
  void *ctx = smp_call_ctx;
  if (fn)
    fn(ctx);
  __atomic_store_n(&smp_call_state, 2, __ATOMIC_RELEASE);
}

static bool cpu_is_callable(const struct cpu_info *cpu) {
  uint8_t state;
  if (!cpu)
    return false;
  state = __atomic_load_n(&cpu->status, __ATOMIC_ACQUIRE);
  return state == CPU_STATUS_BSP || state == CPU_STATUS_ONLINE;
}

int smp_call_single(uint32_t cpu_id, smp_call_fn_t fn, void *ctx) {
  if (!fn)
    return -22; /* EINVAL */
  if (cpu_id >= cpu_get_count())
    return -19; /* ENODEV */

  struct cpu_info *target = cpu_get_info(cpu_id);
  if (!cpu_is_callable(target))
    return -19; /* ENODEV */

  /* Masked, so that fn runs here and not on a CPU this thread is moved to. */
  hal_irq_state_t flags = hal_irq_save();
  if (cpu_get_current() == target) {
    fn(ctx);
    hal_irq_restore(flags);
    return 0;
  }
  hal_irq_restore(flags);
  if (!lapic_is_ready())
    return -38; /* ENOSYS */

  spinlock_acquire(&smp_call_lock);
  if (smp_call_vector < 0) {
    int vector = interrupt_vector_alloc(smp_call_ipi_handler);
    if (vector < 0) {
      spinlock_release(&smp_call_lock);
      return -12; /* ENOMEM */
    }
    smp_call_vector = vector;
  }
  if (!cpu_is_callable(target)) {
    spinlock_release(&smp_call_lock);
    return -19;
  }
  /* The thread may have been moved to the target before the lock masked
   * interrupts. An IPI to this CPU could not be taken while waiting below. */
  if (cpu_get_current() == target) {
    fn(ctx);
    spinlock_release(&smp_call_lock);
    return 0;
  }

  smp_call_fn = fn;
  smp_call_ctx = ctx;
  __atomic_store_n(&smp_call_state, 1, __ATOMIC_RELEASE);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  lapic_send_ipi(target->apic_id, (uint8_t)smp_call_vector);

  /* Interrupts are masked here. If the target is itself waiting for this CPU
   * to acknowledge a TLB shootdown or an RCU barrier, it cannot take our IPI
   * until we do, so answer those requests while waiting. */
  while (__atomic_load_n(&smp_call_state, __ATOMIC_ACQUIRE) != 2) {
    tlb_shootdown_poll();
    vfs_rcu_poll();
    hal_cpu_relax();
  }

  smp_call_fn = NULL;
  smp_call_ctx = NULL;
  __atomic_store_n(&smp_call_state, 0, __ATOMIC_RELEASE);
  spinlock_release(&smp_call_lock);
  return 0;
}
