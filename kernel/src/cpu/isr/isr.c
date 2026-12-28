#include <ascension/cpu/isr.h>
#include "isr_internal.h"
#include <ascension/sched/sched.h>
#include <ascension/sched/cputime.h>
#include <ascension/syscalls/syscall.h>
#include "../smp/smp.h"

static void isr_dispatch(struct registers *regs) {
  if (regs->int_no == 0x80) {
    syscall_compat_dispatch(regs);
    return;
  }

  if (regs->int_no >= 32 && regs->int_no < 256) {
    struct cpu_info *cpu = cpu_get_current();
    uint32_t cpu_id = cpu ? cpu->cpu_id : 0;
    isr_record_vector_delivery(cpu_id, regs->int_no);
  }

  int is_hw_irq = regs->int_no >= 32;
  extern void linuxkpi_irq_enter(void) __attribute__((weak));
  extern void linuxkpi_irq_exit(void) __attribute__((weak));

  if (is_hw_irq && linuxkpi_irq_enter)
    linuxkpi_irq_enter();

  if (!isr_interrupt_dispatch(regs))
    isr_panic(regs, "Unhandled CPU Exception");

  if (is_hw_irq && linuxkpi_irq_exit)
    linuxkpi_irq_exit();

  if ((regs->cs & 0x3) == 0x3)
    signal_deliver(regs);

  if (is_hw_irq && (regs->rflags & (1ULL << 9)))
    sched_check_resched((regs->cs & 0x3) == 0x3);

  if ((regs->cs & 0x3) == 0x3) {
    struct thread *rt = sched_get_current();
    if (rt && __builtin_expect(rt->rseq_addr != 0, 0)) {
      rseq_update_cpu_id(rt);
      rseq_maybe_abort(rt, &regs->rip);
    }
  }
}

void isr_handler(struct registers *regs) {
  /* Faults and int 0x80 from user mode are the thread's own kernel time.
   * Device interrupts are not: they stay with the mode they interrupted. */
  struct thread *t = (regs->cs & 3) == 3 &&
                             (regs->int_no < 32 || regs->int_no == 0x80)
                         ? sched_get_current()
                         : NULL;
  sched_cputime_enter(t);
  isr_dispatch(regs);
  if (t) {
    t->acct_fault_rip = regs->rip;
    t->acct_fault_rcx = regs->rcx;
    sched_cputime_exit(t);
  }
}
