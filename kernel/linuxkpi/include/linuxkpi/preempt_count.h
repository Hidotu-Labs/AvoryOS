#ifndef LINUXKPI_PREEMPT_COUNT_H
#define LINUXKPI_PREEMPT_COUNT_H

/* Preemption count of this CPU, in the native struct cpu_info that GS points
 * at. Every driver spinlock changes it, so it has to be cheap.
 *
 * Each access is one instruction. An interrupt, and with it a move to another
 * CPU, comes before or after it, so interrupts need no masking. A handler
 * leaves the count as it found it. These updates are not memory barriers. */
#define KPI_PREEMPT_COUNT_OFFSET 448 /* checked in native_sched.c */

static inline __attribute__((always_inline)) unsigned int
kpi_preempt_count_read(void) {
  unsigned int count;
  __asm__ volatile("movl %%gs:%c1, %0"
                   : "=r"(count)
                   : "i"(KPI_PREEMPT_COUNT_OFFSET)
                   : "memory");
  return count;
}

static inline __attribute__((always_inline)) void
kpi_preempt_count_add(unsigned int val) {
  __asm__ volatile("addl %0, %%gs:%c1"
                   :
                   : "ri"(val), "i"(KPI_PREEMPT_COUNT_OFFSET)
                   : "memory", "cc");
}

/* Returns the count left. A count above zero pins the caller to this CPU, so
 * the read stays valid. An unbalanced call stops at zero: wrapping around would
 * switch preemption off for good. */
static inline __attribute__((always_inline)) unsigned int
kpi_preempt_count_sub(unsigned int val) {
  unsigned int count = kpi_preempt_count_read();
  if (count < val)
    return count;
  __asm__ volatile("subl %0, %%gs:%c1"
                   :
                   : "ri"(val), "i"(KPI_PREEMPT_COUNT_OFFSET)
                   : "memory", "cc");
  return count - val;
}

#endif
