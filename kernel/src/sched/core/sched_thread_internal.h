/* Shared by sched_thread.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SCHED_CORE_SCHED_THREAD_INTERNAL_H
#define SRC_SCHED_CORE_SCHED_THREAD_INTERNAL_H

#include <ascension/fs/mount_namespace.h>
#include <ascension/sched/user_namespace.h>
#include <ascension/sched/pid_namespace.h>
#include <ascension/sched/net_namespace.h>
#include <ascension/sched/capability.h>
#include <ascension/sched/seccomp.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/sched_internal.h>
#include <ascension/sched/cputime.h>
#include "lib/tsc.h"
#include <ascension/sched/namespace.h>
#include "hal/hal.h"
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/fs/procfs.h>
#include <ascension/fs/vfs.h>
#include <ascension/fs/mount_namespace.h>
#include "../../lib/csprng.h"
#include "../../lib/string.h"
#include "lock/spinlock.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pcid.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/fault/fault.h>
#include <ascension/cpu/fpu.h>
#include "smp/smp.h"
#include <ascension/syscalls/syscall.h>

/* --- O(1) Hierarchical PID / TID Bitmap Allocator ---
 * Uses hardware tzcnt/bsfl (__builtin_ctzll) to provide instant O(1) PID
 * allocation and recycling without linear scans.
 */
#define PID_MAX_LIMIT 65536

extern void thread_stub(void); // Defined in switch.asm
extern void signal_send(struct thread *t, int sig);
extern void signal_notify_thread(struct thread *t, int sig);

extern spinlock_t tid_lock;
extern struct thread *global_thread_list;
extern uint32_t global_thread_count;
extern uint64_t pid_bitmap[PID_MAX_LIMIT / 64];
extern uint64_t pid_summary[PID_MAX_LIMIT / 64 / 64];
extern uint64_t pid_top_summary;
extern struct thread *tid_map[PID_MAX_LIMIT];
struct thread *sched_create_thread_ex(void (*entry)(void),
                                             struct cpu_info *explicit_cpu,
                                             bool enqueue, size_t stack_size,
                                             bool alloc_mm, bool init_fpu);
struct thread *sched_create_kernel_thread_sized(void (*entry)(void),
                                                struct cpu_info *explicit_cpu,
                                                bool enqueue,
                                                size_t stack_size);

static inline void pid_set_bit(uint32_t pid) {
  if (__builtin_expect(pid >= PID_MAX_LIMIT, 0)) return;
  uint32_t word = pid / 64;
  uint32_t bit = pid % 64;
  pid_bitmap[word] |= (1ULL << bit);
  if (__builtin_expect(pid_bitmap[word] == ~0ULL, 0)) {
    uint32_t sword = word / 64;
    uint32_t sbit = word % 64;
    pid_summary[sword] |= (1ULL << sbit);
    if (__builtin_expect(pid_summary[sword] == ~0ULL, 0)) {
      pid_top_summary |= (1ULL << sword);
    }
  }
}

static inline void pid_clear_bit(uint32_t pid) {
  if (__builtin_expect(pid >= PID_MAX_LIMIT, 0)) return;
  uint32_t word = pid / 64;
  uint32_t bit = pid % 64;
  pid_bitmap[word] &= ~(1ULL << bit);
  uint32_t sword = word / 64;
  uint32_t sbit = word % 64;
  pid_summary[sword] &= ~(1ULL << sbit);
  pid_top_summary &= ~(1ULL << sword);
}

#endif
