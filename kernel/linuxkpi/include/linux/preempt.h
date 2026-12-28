#ifndef __AVORY_LINUXKPI_PREEMPT_H
#define __AVORY_LINUXKPI_PREEMPT_H

/* Native-backed Linux <linux/preempt.h> overlay.
 *
 * The preemption counter is per-CPU (linuxkpi/preempt_count.h) and is honored
 * by the native scheduler: a tick or a reschedule IPI will not switch away
 * from a thread whose counter is non-zero (weak linuxkpi_preempt_allowed()
 * hook).  That lets the plain spin_lock()/spin_unlock() pair disable
 * preemption instead of masking interrupts, as Linux does.
 *
 * Hardirq/softirq nesting is tracked per-thread by the native ISR hooks
 * (linuxkpi_irq_enter/exit from src/cpu/isr.c), which gives in_interrupt()
 * and in_softirq().  Per-thread, not per-CPU: the scheduler can switch to
 * another thread from inside a handler, and that thread must not observe the
 * suspended handler's context.  There are no softirqs yet, so in_softirq() is
 * always false. */

#include <linux/compiler.h>
#include <linux/types.h>
#include <linux/cleanup.h>
#include <linuxkpi/preempt_count.h>

unsigned int __kpi_preempt_count(void);
void __kpi_preempt_disable(void);
void __kpi_preempt_enable(void);
void __kpi_preempt_enable_resched(void);

bool __kpi_in_interrupt(void);
bool __kpi_in_softirq(void);

#define preempt_count() (kpi_preempt_count_read())
#define preempt_disable() kpi_preempt_count_add(1)
#define preempt_enable() ((void)kpi_preempt_count_sub(1))
#define preempt_enable_resched() __kpi_preempt_enable_resched()
#define preempt_disable_notrace() preempt_disable()
#define preempt_enable_notrace() preempt_enable()
#define preempt_enable_no_resched() preempt_enable()
DEFINE_LOCK_GUARD_0(preempt, preempt_disable(), preempt_enable())

static inline void preempt_count_add(int val) { kpi_preempt_count_add((unsigned int)val); }
static inline void preempt_count_sub(int val) { kpi_preempt_count_sub((unsigned int)val); }

static inline bool in_atomic(void) {
  return preempt_count() != 0 || __kpi_in_interrupt();
}
static inline bool in_interrupt(void) { return __kpi_in_interrupt(); }
static inline bool in_task(void) { return !__kpi_in_interrupt(); }
static inline bool in_softirq(void) { return __kpi_in_softirq(); }
static inline bool in_serving_softirq(void) { return __kpi_in_softirq(); }

/* might_sleep()/might_sleep_if() live in <linux/kernel.h> upstream (they call
 * might_resched()); do not redefine them here. */
#define might_resched() do { } while (0)
static inline void cond_resched(void) { }

static inline void preempt_fold_need_resched(void) { }

/* CPU migration must stay disabled while a local mapping/FPU section is
 * active. Native scheduling has no separate migration pin, so use its
 * stronger preemption pin. This concerns tasks, not physical page migration. */
static inline void migrate_disable(void) { preempt_disable(); }
static inline void migrate_enable(void) { preempt_enable(); }

/* Preempt-count bit layout, matching upstream <linux/preempt.h>.  The AvoryOS
 * preempt_count is advisory, but imported headers compute offsets/masks from
 * these (vtime.h uses HARDIRQ_OFFSET; softirq paths use NR_SOFTIRQS). */
#define PREEMPT_BITS 8
#define SOFTIRQ_BITS 8
#define HARDIRQ_BITS 4
#define NMI_BITS 1

#define PREEMPT_SHIFT 0
#define SOFTIRQ_SHIFT (PREEMPT_SHIFT + PREEMPT_BITS)
#define HARDIRQ_SHIFT (SOFTIRQ_SHIFT + SOFTIRQ_BITS)
#define NMI_SHIFT (HARDIRQ_SHIFT + HARDIRQ_BITS)

#define SOFTIRQ_OFFSET (1UL << SOFTIRQ_SHIFT)
#define HARDIRQ_OFFSET (1UL << HARDIRQ_SHIFT)
#define NMI_OFFSET (1UL << NMI_SHIFT)
#define SOFTIRQ_DISABLE_OFFSET (2 * SOFTIRQ_OFFSET)

#endif /* __AVORY_LINUXKPI_PREEMPT_H */
