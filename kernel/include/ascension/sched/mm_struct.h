/* Address space shared by the threads of a process. */
#ifndef SCHED_MM_STRUCT_H
#define SCHED_MM_STRUCT_H

#include <ascension/cpu/features.h>
#include <ascension/cpu/isr.h>
#include <ascension/fs/vfs.h>
#include "lib/rbtree.h"
#include <ascension/mm/vma.h>
#include <ascension/mm/mempolicy.h>
#include "smp/smp.h"
#include <ascension/sched/sched_policy.h>
#include <stddef.h>
#include <stdint.h>
#include "lock/spinlock.h"

// Shared memory management structure for 1:1 threads
struct mm_struct {
  struct vma_list vmas;    // Virtual memory areas
  uint64_t brk_base;       // Base of the heap
  uint64_t brk_current;    // Current end of the heap
  uint64_t mmap_next_addr; // Bump-pointer for anonymous mmap
  bool compat32;          // Address space uses the Linux i386 ABI
  /* prctl(PR_SET_DUMPABLE, 0), inverted so that zeroed state is dumpable. All
   * threads share it, fork copies it and exec starts again without it. */
  bool nondumpable;
  bool mlockall_future;   // Conservatively keep this address space out of zram reclaim
  uint64_t mlocked_bytes; // Tracked locked memory bytes for unprivileged mlock limits
  uint16_t pkey_alloc_mask; // Bitmask of allocated PKU keys (bit 0 reserved)
  int ref_count;           // Reference count for sharing across threads
  uint16_t pcid;           // Hardware PCID tag (0 = kernel/unassigned)
  spinlock_t lock;         // Lock for thread-safe MM state updates
  uint64_t saved_auxv[64]; // Auxiliary vector (type, val pairs)
  uint32_t auxv_count;     // Number of uint64_t entries
  /*
   * argv snapshot for /proc/<pid>/cmdline, stored exactly as Linux stores it:
   * the argument strings back to back, each NUL terminated.  Userspace matches
   * command lines against this blob (busybox/procps `pgrep -f`, `pkill -f`,
   * `ps`, jps, and every "already running?" guard in the desktop scripts), so
   * substituting comm here silently breaks any pattern that contains a path -
   * e.g. Alpine's pipewire-launcher waits for `pgrep -f /usr/bin/pipewire`,
   * which can never match the 15-character name "pipewire" and therefore spins
   * exec'ing sleep+pgrep once per second forever.
   *
   * Bounded copy: a caller with a megabyte of argv must not be able to grow
   * per-process kernel memory, and no reader needs more than the invocation.
   * arg_start/arg_end are the user VA bounds of the real blob (what Linux
   * reports so setproctitle() can be supported later).
   */
  char     saved_cmdline[512];
  uint32_t cmdline_len; // Valid bytes in saved_cmdline (0 = unknown/kernel thread)
  uint64_t arg_start;   // User VA of argv[0] string
  uint64_t arg_end;     // User VA just past the last argv string
  uint64_t zram_scan_cursor;
  uint64_t ksm_scan_cursor; // Next VA for a bounded background scan; mm->lock
  /* Page-fault accounting since this address space was created by fork or
   * reset by execve (atomic, no lock).  Reported as minflt/majflt in
   * /proc/<pid>/stat and getrusage(), and as "Faults:" in /proc/<pid>/status
   * so process startup cost can be measured per launch. */
  uint64_t nr_faults;    // every fault handled against this mm
  uint64_t maj_flt;      // faults that had to read the file (cold page cache)
  uint64_t fault_cycles; // TSC cycles spent inside vmm_handle_page_fault()
  /* Split by error code: [0] not-present read/exec, [1] not-present write,
   * [2] present write (copy-on-write). */
  uint64_t fault_class_count[3];
  uint64_t fault_class_cycles[3];
  /* Syscalls entered by this image and TSC cycles spent inside them (wall
   * time, so blocking calls such as poll and futex wait count in full). */
  uint64_t nr_syscalls;
  uint64_t syscall_cycles;
  /* Forks, swap-outs and page merges that made pages copy-on-write but have
   * not yet flushed the other threads' writable translations. Copy-on-write
   * faults wait for zero: until the flush a sibling still writes to the old
   * frame, and replacing it would lose those writes. Raised under mm->lock. */
  uint32_t cow_flushes;
  /* Single pages in the same state; vmm_fault.c knows which. Next to
   * cow_flushes, so that a fault reads one cache line when both are zero. */
  uint32_t cow_pages;
  /* Pages swapped out whose old frame other CPUs may still read. Swap-in then
   * flushes a page before it installs the new frame. Raised under mm->lock. */
  uint32_t swap_flushes;
  /* For vmm_collapse.c: anonymous write faults so far, the count before which
   * a failed region is not tried again, whether the process is large, and the
   * next older region to look at (mm->lock). */
  uint32_t collapse_faults, collapse_retry;
  bool collapse_large;
  uint64_t collapse_cursor;
  /* MEMBARRIER_CMD_REGISTER_* commands used so far. Fork copies it and exec
   * starts again without it. */
  uint32_t membarrier_registered;
  /* Last sizes counted for /proc/<pid>/stat, and when (0 = never). */
  uint64_t usage_ms, usage_virt, usage_resident;
};

/*
 * Drop one lifetime reference on an mm (the reference is taken with an atomic
 * ref_count++ while holding tid_lock, exactly as vma_unmap_mapping_range()
 * does).  The last one frees the page tables at `cr3` and then the mm itself,
 * so a caller that borrowed a reference from a thread lookup has to hand it
 * back through here rather than simply decrementing.
 */
void mm_put(struct mm_struct *mm, uint64_t cr3);

#endif
