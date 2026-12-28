/* CPU time accounting.
 *
 * Every charge covers the exact time since the last one on this CPU, so totals
 * do not depend on when ticks happen. Only the split between user and system
 * can be an estimate:
 *
 *  - Exact: the thread's kernel entries and exits are timestamped. That costs
 *    about 25 ns each, so it is paid from a budget which running time refills,
 *    one timestamp for each CPUTIME_TOKEN_CYCLES. Threads that enter the
 *    kernel less often than that are always exact.
 *  - Sampled: when the budget is used up, a tick charges the time before it to
 *    the mode it interrupted. Time that ends without a tick, because the
 *    thread slept or asked, is split in the ratio seen over its last ticks
 *    and exact stretches.
 *
 * All writers run on the CPU they charge, with interrupts masked.
 */
#include <ascension/sched/cputime.h>
#include <ascension/sched/sched_internal.h>
#include <ascension/cpu/isr.h>
#include <ascension/fs/cgroupfs.h>
#include "apic/lapic_timer.h"
#include "hal/hal.h"
#include "lib/tsc.h"
#include "lock/spinlock.h"
#include "smp/smp.h"
#include <ascension/cpu/tsc.h>

#define CPUTIME_TOKEN_CYCLES 8192U
#define CPUTIME_TOKENS_MAX 16U
/* Exact mode restarts with enough budget for two trips into the kernel. */
#define CPUTIME_TOKENS_START 4U
#define CPUTIME_SEEN_MS 200ULL

uint64_t sched_cputime_to_ns(uint64_t cycles) {
  uint64_t khz = tsc_get_freq_khz();
  if (!khz)
    return 0;
  return cycles / khz * 1000000ULL + cycles % khz * 1000000ULL / khz;
}

static inline void add_local(uint64_t *counter, uint64_t cycles) {
  __atomic_store_n(counter, __atomic_load_n(counter, __ATOMIC_RELAXED) + cycles,
                   __ATOMIC_RELAXED);
}

/* Charge this CPU's time since the last charge to the thread it runs. */
static void cputime_charge(struct cpu_info *cpu, enum cputime_point point) {
  uint64_t now = rdtsc();
  uint64_t cycles = now - cpu->stats_last_tsc;
  /* The baseline can be ahead: the TSC restarts in S3. */
  cpu->stats_last_tsc = now;
  if ((int64_t)cycles <= 0)
    return;
  struct thread *t = cpu->current_thread;
  if (!t)
    return;
  if (t->is_idle) {
    add_local(&cpu->stats_idle_cycles, cycles);
    return;
  }

  uint64_t system;
  if (!t->cr3)
    system = cycles;
  else if (t->acct_exact)
    system = t->acct_system ? cycles : 0;
  else if (point == CPUTIME_SWITCH) {
    uint64_t seen = t->acct_seen_user + t->acct_seen_system;
    system = seen ? (uint64_t)((__uint128_t)cycles * t->acct_seen_system / seen)
                  : (t->acct_system ? cycles : 0);
  } else
    system = point == CPUTIME_TICK_SYSTEM ? cycles : 0;
  uint64_t user = cycles - system;

  add_local(&t->utime_cycles, user);
  add_local(&t->stime_cycles, system);
  add_local(&cpu->stats_user_cycles, user);
  add_local(&cpu->stats_system_cycles, system);
  t->acct_cgroup_user += user;
  t->acct_cgroup_system += system;
  if (t->acct_exact || point != CPUTIME_SWITCH) {
    t->acct_seen_user += user;
    t->acct_seen_system += system;
    /* Let the ratio follow a thread whose behaviour changes. */
    if (t->acct_seen_user + t->acct_seen_system >=
        CPUTIME_SEEN_MS * tsc_get_freq_khz()) {
      t->acct_seen_user /= 2;
      t->acct_seen_system /= 2;
    }
  }

  uint64_t budget = t->acct_budget + cycles;
  uint64_t max = CPUTIME_TOKENS_MAX * CPUTIME_TOKEN_CYCLES;
  t->acct_budget = (uint32_t)(budget < max ? budget : max);
}

/* Start timestamping again. The caller knows the mode the thread is in. */
static void cputime_restart_exact(struct thread *t, bool system) {
  if (t->acct_exact || !t->cr3 ||
      t->acct_budget < CPUTIME_TOKENS_START * CPUTIME_TOKEN_CYCLES)
    return;
  t->acct_exact = true;
  t->acct_system = system;
}

void sched_cputime_mode_slow(struct thread *t, bool to_system) {
  hal_irq_state_t flags = hal_irq_save();
  cputime_charge(cpu_get_current(), CPUTIME_SWITCH);
  t->acct_system = to_system;
  if (t->acct_budget >= CPUTIME_TOKEN_CYCLES)
    t->acct_budget -= CPUTIME_TOKEN_CYCLES;
  else
    t->acct_exact = false;
  hal_irq_restore(flags);
}

/* A tick that came due while the kernel had interrupts masked is taken at the
 * first user instruction, but the time before it was kernel time. Without
 * this, a program that only takes page faults seems to run in user mode. */
enum cputime_point sched_cputime_tick_point(struct thread *t,
                                            const struct registers *regs) {
  if (!regs || (regs->cs & 3) != 3)
    return CPUTIME_TICK_SYSTEM;
  /* SYSRET leaves the return address in RCX. */
  bool returned = regs->rcx == regs->rip;
  /* RCX tells the return from a fault apart from a later iteration of the same
   * REP instruction. One fault explains one tick at most. */
  if (t && regs->rip == t->acct_fault_rip && regs->rcx == t->acct_fault_rcx) {
    t->acct_fault_rip = 0;
    returned = true;
  }
  return returned ? CPUTIME_TICK_SYSTEM : CPUTIME_TICK_USER;
}

void sched_cputime_account_locked(struct cpu_info *cpu,
                                  enum cputime_point point) {
  if (!cpu)
    return;
  cputime_charge(cpu, point);
  struct thread *t = cpu->current_thread;
  if (!t || t->is_idle)
    return;

  uint8_t state = __atomic_load_n(&t->state, __ATOMIC_RELAXED);
  if (point != CPUTIME_SWITCH)
    cputime_restart_exact(t, point == CPUTIME_TICK_SYSTEM);
  else if (state == THREAD_BLOCKED || state == THREAD_SLEEPING)
    /* Threads block only in the kernel, and leave it through the hooks. */
    cputime_restart_exact(t, true);

  /* Groups have atomic counters up the whole tree: pass on whole milliseconds,
   * and what is left when the thread ends. */
  uint64_t pending = t->acct_cgroup_user + t->acct_cgroup_system;
  if (pending >= tsc_get_freq_khz() ||
      state == THREAD_DEAD || state == THREAD_ZOMBIE) {
    uint64_t now_ns = lapic_timer_get_ns();
    cgroupfs_account_cpu_tick(t, sched_cputime_to_ns(t->acct_cgroup_user),
                              now_ns, true);
    cgroupfs_account_cpu_tick(t, sched_cputime_to_ns(t->acct_cgroup_system),
                              now_ns, false);
    t->acct_cgroup_user = 0;
    t->acct_cgroup_system = 0;
  }
}

void sched_cputime_reset_locked(struct cpu_info *cpu) {
  cpu->stats_last_tsc = rdtsc();
}

void sched_cputime_sync_current(void) {
  hal_irq_state_t flags = hal_irq_save();
  struct cpu_info *cpu = cpu_get_current();
  if (cpu && cpu->current_thread && !cpu->current_thread->is_idle)
    cputime_charge(cpu, CPUTIME_SWITCH);
  hal_irq_restore(flags);
}

static bool group_cycles_locked(uint32_t tgid, uint64_t *user,
                                uint64_t *system) {
  bool found = false;
  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    if ((t->tgid ? t->tgid : t->tid) != tgid)
      continue;
    found = true;
    *user += __atomic_load_n(&t->utime_cycles, __ATOMIC_RELAXED) +
             t->reaped_utime_cycles;
    *system += __atomic_load_n(&t->stime_cycles, __ATOMIC_RELAXED) +
               t->reaped_stime_cycles;
  }
  return found;
}

bool sched_cputime_ns(uint32_t id, bool group, uint64_t *user_ns,
                      uint64_t *system_ns) {
  bool found = false;
  uint64_t user = 0, system = 0;
  sched_cputime_sync_current();
  spinlock_acquire(&tid_lock);
  if (group) {
    found = group_cycles_locked(id, &user, &system);
  } else {
    /* Per-thread clocks are read in loops (G1 polls its own CPU clock); a
     * table lookup keeps that O(1) instead of a walk of every thread. */
    struct thread *t = find_thread_by_tid_locked(id);
    if (t && t->state != THREAD_DEAD && t->state != THREAD_ZOMBIE) {
      found = true;
      user = __atomic_load_n(&t->utime_cycles, __ATOMIC_RELAXED);
      system = __atomic_load_n(&t->stime_cycles, __ATOMIC_RELAXED);
    }
  }
  spinlock_release(&tid_lock);
  if (user_ns)
    *user_ns = sched_cputime_to_ns(user);
  if (system_ns)
    *system_ns = sched_cputime_to_ns(system);
  return found;
}

void sched_cputime_group_ns(struct thread *t, bool tid_locked,
                            uint64_t *user_ns, uint64_t *system_ns) {
  uint64_t user = 0, system = 0;
  if (!tid_locked)
    spinlock_acquire(&tid_lock);
  group_cycles_locked(t->tgid ? t->tgid : t->tid, &user, &system);
  if (!tid_locked)
    spinlock_release(&tid_lock);
  *user_ns = sched_cputime_to_ns(user);
  *system_ns = sched_cputime_to_ns(system);
}

void sched_cputime_children_ns(uint64_t *user_ns, uint64_t *system_ns) {
  struct thread *self = sched_get_current();
  uint64_t user = 0, system = 0;
  spinlock_acquire(&tid_lock);
  for (struct thread *t = global_thread_list; self && t; t = t->global_next)
    if (t->tgid == self->tgid) {
      user += t->children_utime_cycles;
      system += t->children_stime_cycles;
    }
  spinlock_release(&tid_lock);
  *user_ns = sched_cputime_to_ns(user);
  *system_ns = sched_cputime_to_ns(system);
}

/* A waited-for child brings its own children's time along, as on Linux. */
void sched_cputime_add_child(struct thread *parent, struct thread *child) {
  uint64_t user = 0, system = 0;
  uint32_t tgid = child->tgid ? child->tgid : child->tid;
  spinlock_acquire(&tid_lock);
  group_cycles_locked(tgid, &user, &system);
  for (struct thread *t = global_thread_list; t; t = t->global_next)
    if ((t->tgid ? t->tgid : t->tid) == tgid) {
      user += t->children_utime_cycles;
      system += t->children_stime_cycles;
    }
  parent->children_utime_cycles += user;
  parent->children_stime_cycles += system;
  spinlock_release(&tid_lock);
}
