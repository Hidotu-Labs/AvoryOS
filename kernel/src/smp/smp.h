#ifndef SMP_SMP_H
#define SMP_SMP_H

#include "../lock/spinlock.h"
#include <ascension/sched/sched_policy.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Forward declaration
struct thread;

// Limits
#define MAX_CPUS 16
#define CPU_STACK_SIZE (65536) // 64 KiB kernel/interrupt stack per CPU

// CPU Status
#define CPU_STATUS_OFFLINE 0
#define CPU_STATUS_BSP 1
#define CPU_STATUS_ONLINE 2

// Per-CPU Data
// Every CPU gets one of these.  The BSP's is initialized at boot; each AP
// populates its own copy when it wakes up in the trampoline.
//
// At runtime the current CPU's struct is accessible via the GS segment base.
struct cpu_info {
  struct cpu_info *self; // self-pointer (GS:0 → this)
  uint32_t cpu_id;       // logical index (0 = BSP, 1..N = APs)
  uint32_t apic_id;      // the LAPIC hardware ID from the MADT
  uint8_t status;        // CPU_STATUS_*
  uint64_t stack_top;    // top of this CPU's kernel stack
  uint64_t kernel_cr3;   // page table root (shared early on)
  uint64_t ticks;        // per-CPU tick counter (for future scheduler)

  // -- Task Scheduling --
  struct thread *current_thread;
  struct thread *idle_thread;   // Permanent pointer to the idle task
  struct thread *runqueues[32]; // Heads of priority queues
  uint32_t runqueue_bitmap;     // Bit set if runqueues[i] is NOT empty
  spinlock_t queue_lock;
  uint32_t runnable_count;      // Number of READY or RUNNING threads
  uint64_t timer_deadline_ms;   // Absolute deadline currently armed in LAPIC
  uint64_t quantum_deadline_ms; // End of the current scheduler quantum
  uint64_t scratch_rsp;
  // The old task whose kernel stack switch_context is still using.  This is
  // distinct from current_thread, which is published before the assembly
  // stack handoff so interrupts observe the arriving task.
  struct thread *switching_from;
  uint64_t sigreturn_frame;
  uint64_t stack_canary;
  /* LinuxKPI preemption count, see linuxkpi/preempt_count.h. Only this CPU uses
   * it, on every driver spinlock, so it has a cache line of its own. */
  uint32_t kpi_preempt_count __attribute__((aligned(64)));
#define MAX_TIMER_HEAP_SIZE 1024

  // Timed sleepers ordered by wakeup_ticks; the cached leftmost node is the
  // earliest deadline. Protected by queue_lock.
  struct rb_root deadline_tree __attribute__((aligned(64)));
  struct rb_node *deadline_leftmost;
  struct thread *runqueue_tails[32]; // Tails; placed after assembly ABI fields
  uint64_t next_aging_scan_ms;      // Next per-thread aging pass
  struct thread *timer_heap[MAX_TIMER_HEAP_SIZE];
  uint32_t timer_heap_count;
  struct thread *fpu_owner; // Currently loaded FPU/SSE state owner on this CPU
  struct thread *fpu_loaded; // Thread whose saved state the registers still hold; compared, never dereferenced
#if defined(SCHED_POLICY_BACKEND_PULSE)
  sched_rq_t sched_rq;    // PULSE Runqueue structure
#else
  union {
    sched_rq_t sched_rq;  // Policy-neutral alias
    struct eevdf_rq eevdf; // EEVDF Runqueue structure (AArch64/legacy compat)
  };
#endif
  uint64_t active_pcids_bmp[64]; // PCID caching tracking (4096 bits)
  // CR3 value currently loaded on this CPU (base | PCID | NOFLUSH bits), or 0
  // before the first tracked load.  TLB shootdowns consult this to skip CPUs
  // that cannot hold user translations for a given address space: without
  // PCID every CR3 load flushes the previous space's non-global entries, so
  // only the base currently in CR3 can have user entries cached.  Updated by
  // every CR3 load through cpu_set_active_cr3().
  uint64_t active_cr3;

  /* Busy and idle time in TSC cycles, used by /proc/stat. Written by this CPU
   * with interrupts masked, see sched/core/sched_cputime.c. Idle time is
   * charged under queue_lock. */
  uint64_t stats_user_cycles;
  uint64_t stats_system_cycles;
  uint64_t stats_idle_cycles;
  uint64_t stats_last_tsc;

  /* Per-CPU work-stealing telemetry and backoff state (written by this CPU,
   * read atomically by /proc/sched_debug; placed after fixed-offset ABI fields). */
  uint64_t steal_scans;
  uint64_t steal_skipped_backoff;
  uint64_t steal_no_donor;
  uint64_t steal_failed_candidate;
  uint64_t steal_candidates_checked;
  uint64_t steal_successes;
  uint64_t steal_scan_cycles;
  uint64_t steal_next_ms;
  uint32_t steal_backoff_ms;
  uint32_t steal_scan_cursor;
  uint32_t steal_seen_seq;
  bool steal_overload_announced;
  bool steal_has_migratable;
  /* Set under queue_lock when the pick loop set aside a queued thread whose
   * affinity excludes this CPU; cleared by sched_drain_affinity_evictions. */
  bool affinity_evict_pending;
  /* Exact form of timer_deadline_ms (which holds its ceiling); written with
   * it by every LAPIC arm and cleared by the timer ISR. */
  uint64_t timer_deadline_ns;
  /* User context whose branches this CPU's predictors last saw; see
   * sched_branch_barrier(). Written only by this CPU while switching. */
  uint64_t branch_root;
  uint64_t branch_ids;
  bool branch_strict;
  /* Idle polling, see sched_idle_poll(). idle_ended_ns is how long the last
   * idle period lasted before a wakeup, written under queue_lock. */
  bool idle_polling;
  bool idle_poll_expired;
  uint32_t idle_poll_ns;
  uint64_t idle_since_ns;
  uint64_t idle_ended_ns;
  /* Balancing between busy CPUs, see sched_balance_due(). Only this CPU
   * touches these, from its own tick. */
  uint64_t balance_next_ms;
  bool balance_pending;
  /* CPUs (by cpu_id) that are other hardware threads of this CPU's core, 0
   * when it has none or with sched_smt=off. Fixed after cpu_init(). */
  uint64_t smt_siblings;
  /* Moving a running thread off a shared core, see sched_smt_move_due().
   * smt_move_thread is only ever compared, never dereferenced; it is written
   * under queue_lock. The others are touched by this CPU's own tick only. */
  struct thread *smt_move_thread;
  uint64_t smt_next_ms;
  bool smt_pending;
  /* One-shot timer bookkeeping, see lapic_timer_arm_sched_ns(). */
  bool timer_postponed;
  uint64_t timer_requested_ns;
  /* Bit 0 is set by KVM when the interrupt in service needs no EOI write, see
   * lapic_send_eoi(). The host writes here by physical address. */
  uint32_t pv_eoi;
} __attribute__((aligned(64)));



extern bool cpu_smt_aware;

_Static_assert(offsetof(struct cpu_info, self) == 0,
               "cpu_info self offset");
_Static_assert(offsetof(struct cpu_info, current_thread) == 48,
               "cpu_info current_thread offset");
_Static_assert(offsetof(struct cpu_info, scratch_rsp) == 368,
               "update syscall_entry.asm scratch_rsp offset");
_Static_assert(offsetof(struct cpu_info, switching_from) == 376,
               "update switch.asm switching_from offset");
_Static_assert(offsetof(struct cpu_info, sigreturn_frame) == 384,
               "update syscall_entry.asm sigreturn offset");
_Static_assert(offsetof(struct cpu_info, stack_canary) == 392,
               "update GNUmakefile and switch.asm stack_canary offset");

// Public API
__attribute__((no_stack_protector)) void cpu_early_init_bsp_canary(uint64_t canary);

// Initialize the per-CPU subsystem.  Must be called after pmm_init() and
// acpi_init() so that physical memory can be allocated and APIC IDs are known.
void cpu_init(void);

// Wakes up all Application Processors (APs) discovered during cpu_init.
// Must be called after lapic_timer_init() so that APs can calibrate their
// timers.
void cpu_init_aps(void);

/* Prepare the relocated low-memory trampoline and FACS S3 wake vector. The
 * caller supplies a kernel stack and resume landing pad; S3 entry stays gated
 * until the power coordinator and restore path are complete. */
bool cpu_prepare_s3_wake(uint64_t resume_rsp, uint64_t resume_rip);
void cpu_save_s3_context(void);
void cpu_restore_s3_context(void);
void cpu_cancel_s3_wake(void);
uint32_t cpu_s3_wake_vector(void);
bool cpu_quiesce_aps(uint32_t timeout_ms);
void cpu_release_aps(void);
void cpu_resume_aps(void);

extern volatile bool cpu_gs_installed;
struct cpu_info *cpu_get_current_slow(void);

// Returns a pointer to the calling CPU's cpu_info (read from GS base).
static inline struct cpu_info *cpu_get_current(void) {
#if defined(__x86_64__)
  if (__builtin_expect(cpu_gs_installed, 1)) {
    struct cpu_info *info;
    __asm__ volatile("movq %%gs:%c1, %0" : "=r"(info)
                     : "i"(offsetof(struct cpu_info, self)));
    return info;
  }
#endif
  return cpu_get_current_slow();
}

// Returns the current thread running on this CPU directly from GS base.
static inline struct thread *cpu_get_current_thread(void) {
#if defined(__x86_64__)
  if (__builtin_expect(cpu_gs_installed, 1)) {
    struct thread *t;
    __asm__ volatile("movq %%gs:%c1, %0" : "=r"(t)
                     : "i"(offsetof(struct cpu_info, current_thread)));
    return t;
  }
#endif
  struct cpu_info *c = cpu_get_current_slow();
  return c ? c->current_thread : NULL;
}

// Returns the total number of CPUs discovered in the MADT.
uint32_t cpu_get_count(void);

// Returns the cpu_info for a given logical CPU index.
struct cpu_info *cpu_get_info(uint32_t cpu_id);

// Returns the BSP's cpu_info.
struct cpu_info *cpu_get_bsp(void);

/* Record the CR3 value that this CPU is about to load.  Call it immediately
 * before the instruction that writes CR3, and make it a full barrier: a
 * concurrent shootdown may decide to skip this CPU based on the value it
 * reads, and it relies on the publish being visible (in one order or the
 * other) relative to its own page-table store and to the page walks that
 * follow this CR3 load.  The exchange is a locked operation on x86, so the
 * walk cannot start before the publish is globally visible, and the caller
 * releases the page-table lock before it reads this value - together that is
 * the same store/load discipline switch_mm + mm_cpumask use on Linux. */
static inline void cpu_set_active_cr3(uint64_t cr3) {
  struct cpu_info *c = cpu_get_current();
  if (c)
    __atomic_exchange_n(&c->active_cr3, cr3, __ATOMIC_ACQ_REL);
}

#endif
