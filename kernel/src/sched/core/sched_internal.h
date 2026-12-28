/* Shared by sched.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SCHED_CORE_SCHED_INTERNAL_H
#define SRC_SCHED_CORE_SCHED_INTERNAL_H

#include <ascension/sched/sched.h>
#include <ascension/sched/eevdf_math.h>
#include <ascension/fs/cgroupfs.h>
#include <ascension/sched/sched_internal.h>
#include <ascension/sched/cputime.h>
#include "hal/hal.h"
#include "../../apic/lapic.h"
#include "../../apic/lapic_timer.h"
#include "../../console/console.h"
#include "../../console/klog.h"
#include <ascension/cpu/features.h>
#include <ascension/arch/x86_64/gdt.h>
#include <ascension/cpu/fpu.h>
#include <ascension/arch/x86_64/idt.h>
#include <ascension/cpu/msr.h>
#include <ascension/fs/procfs.h>
#include <ascension/fs/vfs.h>
#include "../../lib/string.h"
#include "../../lib/tsc.h"
#include "lock/spinlock.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pcid.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/mm/numa.h>
#include "smp/smp.h"

extern void switch_context(struct thread *old_t, struct thread *new_t);
extern void tss_set_rsp0(uint64_t rsp0);
extern void signal_send(struct thread *, int);
extern void signal_notify_thread(struct thread *t, int sig);

static bool sched_cpu_accepting_work(struct cpu_info *cpu);
static bool sched_core_quiet(struct cpu_info *cpu);

extern uint64_t sched_steal_donor_mask __attribute__((aligned(64)));
extern uint32_t sched_steal_overload_seq __attribute__((aligned(64)));
void ipi_reschedule_handler(struct registers *regs);
void sched_deadline_remove_locked(struct cpu_info *cpu,
                                  struct thread *t);
void sched_deadline_insert_locked(struct cpu_info *cpu,
                                  struct thread *t);
void sched_deadline_expire_locked(struct cpu_info *cpu, uint64_t now,
                                  uint64_t now_ns);
void sched_arm_next_deadline(struct cpu_info *cpu,
                             struct thread *next_t);
bool sched_affinity_must_evict(struct thread *t, struct cpu_info *cpu);
uint32_t sched_cpu_load(struct cpu_info *cpu);
struct cpu_info *sched_find_quiet_core(uint64_t affinity);
struct cpu_info *sched_least_loaded_cpu(uint64_t affinity,
                                                int preferred_node,
                                                uint32_t *load_out);
bool sched_smt_move_due(struct cpu_info *cpu, struct thread *curr,
                               uint64_t now_ms);
bool sched_steal_one_task(struct cpu_info *dst_cpu, bool balance);
void sched_drain_affinity_evictions(struct cpu_info *src);
bool sched_idle_poll_wake_locked(struct cpu_info *cpu);
void sched_notify_runnable(struct cpu_info *target);
__attribute__((optimize("O3"))) void sched_enqueue_thread(struct thread *t, struct cpu_info *explicit_cpu);
__attribute__((optimize("O3"))) void sched_schedule(bool voluntary_yield);
__attribute__((optimize("O3"))) void sched_yield(void);
__attribute__((optimize("O3"))) void sched_check_resched(bool to_user);
void sched_rearm_signal_timers(void);

static inline void sched_sync_cgroup_weight(struct thread *t) {
  if (!t || t->is_idle)
    return;
  int effective = sched_pol_se_critical_depth(&t->se) ? -20 : t->se.nice_value;
  uint32_t base_w = nice_to_weight(effective);
  uint32_t eff_w = cgroupfs_effective_cpu_weight(t, base_w);
  sched_pol_sync_weight(&t->se, eff_w, base_w, effective);
}

static inline bool sched_task_migratable_from(struct thread *t,
                                              uint32_t cpu_id) {
  if (!t || cpu_id >= 64)
    return false;
  uint64_t aff = __atomic_load_n(&t->cpu_affinity, __ATOMIC_RELAXED);
  return !aff || (aff & ~(1ULL << cpu_id)) != 0;
}

static inline void sched_announce_overload_locked(struct cpu_info *cpu) {
  if (__atomic_load_n(&cpu->runnable_count, __ATOMIC_RELAXED) >= 2 &&
      cpu->steal_has_migratable && cpu->cpu_id < 64) {
    if (!cpu->steal_overload_announced) {
      cpu->steal_overload_announced = true;
      __atomic_fetch_or(&sched_steal_donor_mask, 1ULL << cpu->cpu_id,
                        __ATOMIC_RELEASE);
    }
    __atomic_add_fetch(&sched_steal_overload_seq, 1, __ATOMIC_RELEASE);
  }
}

static inline void sched_inc_runnable_locked(struct cpu_info *cpu,
                                             struct thread *t) {
  if (!cpu)
    return;
  if (sched_task_migratable_from(t, cpu->cpu_id))
    cpu->steal_has_migratable = true;
  __atomic_add_fetch(&cpu->runnable_count, 1, __ATOMIC_RELEASE);
  sched_announce_overload_locked(cpu);
}

static inline void sched_dec_runnable_locked(struct cpu_info *cpu) {
  if (!cpu)
    return;
  if (__atomic_load_n(&cpu->runnable_count, __ATOMIC_RELAXED)) {
    uint32_t rem =
        __atomic_sub_fetch(&cpu->runnable_count, 1, __ATOMIC_RELEASE);
    if (rem == 0)
      cpu->steal_has_migratable = false;
    if (rem < 2 && cpu->steal_overload_announced && cpu->cpu_id < 64) {
      cpu->steal_overload_announced = false;
      __atomic_fetch_and(&sched_steal_donor_mask, ~(1ULL << cpu->cpu_id),
                         __ATOMIC_RELEASE);
    }
  }
}

static inline uint32_t sched_runnable_snapshot(struct cpu_info *cpu) {
  return cpu ? __atomic_load_n(&cpu->runnable_count, __ATOMIC_ACQUIRE)
             : UINT32_MAX;
}

static inline bool sched_cpu_accepting_work(struct cpu_info *cpu) {
  if (!cpu)
    return false;
  uint8_t status = __atomic_load_n(&cpu->status, __ATOMIC_ACQUIRE);
  return status == CPU_STATUS_BSP || status == CPU_STATUS_ONLINE;
}

static inline bool sched_should_try_steal(struct cpu_info *cpu,
                                          uint64_t now_ms) {
  if (!sched_cpu_accepting_work(cpu) || cpu_get_count() <= 1)
    return false;
  uint32_t seq = __atomic_load_n(&sched_steal_overload_seq, __ATOMIC_ACQUIRE);
  if (seq != cpu->steal_seen_seq) {
    cpu->steal_seen_seq = seq;
    cpu->steal_backoff_ms = 0;
    cpu->steal_next_ms = 0;
    return true;
  }
  if (cpu->steal_next_ms && now_ms < cpu->steal_next_ms) {
    __atomic_add_fetch(&cpu->steal_skipped_backoff, 1, __ATOMIC_RELAXED);
    return false;
  }
  return true;
}

/* True when no other hardware thread of cpu's core has work, so a thread put
 * on cpu gets the core to itself. Always true without SMT. */
static inline bool sched_core_quiet(struct cpu_info *cpu) {
  for (uint64_t m = cpu->smt_siblings; m; m &= m - 1)
    if (sched_cpu_load(cpu_get_info((uint32_t)__builtin_ctzll(m))))
      return false;
  return true;
}

/* Lock two runqueues in deterministic cpu_id order to prevent AB-BA deadlocks
 * across concurrent wakeup migrations, work-stealing, and affinity changes. */
static inline void sched_lock_two_rq(struct cpu_info *a, struct cpu_info *b) {
  if (a == b) {
    if (a)
      spinlock_acquire(&a->queue_lock);
    return;
  }
  if (!a) {
    spinlock_acquire(&b->queue_lock);
    return;
  }
  if (!b) {
    spinlock_acquire(&a->queue_lock);
    return;
  }
  if (a->cpu_id < b->cpu_id) {
    spinlock_acquire(&a->queue_lock);
    spinlock_acquire(&b->queue_lock);
  } else {
    spinlock_acquire(&b->queue_lock);
    spinlock_acquire(&a->queue_lock);
  }
}

static inline void sched_unlock_two_rq(struct cpu_info *a, struct cpu_info *b) {
  if (a == b) {
    if (a)
      spinlock_release(&a->queue_lock);
    return;
  }
  if (a)
    spinlock_release(&a->queue_lock);
  if (b)
    spinlock_release(&b->queue_lock);
}

#endif
