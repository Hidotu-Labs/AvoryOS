#ifndef SCHED_CPUTIME_H
#define SCHED_CPUTIME_H

#include <ascension/sched/sched.h>

struct cpu_info;
struct registers;

/* CPU time accounting (sched/core/sched_cputime.c). Times are TSC cycles. */

/* What a charge point knows about the time that just passed. */
enum cputime_point {
  CPUTIME_TICK_USER,   /* a tick interrupted user mode */
  CPUTIME_TICK_SYSTEM, /* a tick interrupted the kernel */
  CPUTIME_SWITCH,      /* a thread switch, a block, or a reader */
};

void sched_cputime_mode_slow(struct thread *t, bool to_system);

/* Called where a thread enters the kernel from user mode, and where it leaves.
 * Costs one load and a branch while the thread's modes are sampled. */
static inline void sched_cputime_enter(struct thread *t) {
  if (t && t->acct_exact)
    sched_cputime_mode_slow(t, true);
}
static inline void sched_cputime_exit(struct thread *t) {
  if (t && t->acct_exact)
    sched_cputime_mode_slow(t, false);
}

/* For the scheduler: this CPU, with its queue_lock held. */
void sched_cputime_account_locked(struct cpu_info *cpu,
                                  enum cputime_point point);
void sched_cputime_reset_locked(struct cpu_info *cpu);
enum cputime_point sched_cputime_tick_point(struct thread *t,
                                            const struct registers *regs);

/* User and system time of a thread, or of a whole process with its exited
 * threads. False if there is no such id. */
bool sched_cputime_ns(uint32_t id, bool group, uint64_t *user_ns,
                      uint64_t *system_ns);
/* The same for `t`'s process, for callers that may hold tid_lock already. */
void sched_cputime_group_ns(struct thread *t, bool tid_locked,
                            uint64_t *user_ns, uint64_t *system_ns);
/* Time of the children the current process has waited for. */
void sched_cputime_children_ns(uint64_t *user_ns, uint64_t *system_ns);
void sched_cputime_add_child(struct thread *parent, struct thread *child);
void sched_cputime_sync_current(void);
uint64_t sched_cputime_to_ns(uint64_t cycles);

#endif
