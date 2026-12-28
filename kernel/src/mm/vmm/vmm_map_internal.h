/* Shared by vmm_map.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_MM_VMM_VMM_MAP_INTERNAL_H
#define SRC_MM_VMM_VMM_MAP_INTERNAL_H

#include <ascension/mm/devframe.h>
#include <ascension/mm/zram.h>
#include <ascension/mm/vmm.h>
#include "vmm_internal.h"
#include "../apic/lapic.h"
#include "../console/klog.h"
#include "../drivers/serial.h"
#include "../lib/tsc.h"
#include "../lock/lockdiag.h"
#include "../lock/spinlock.h"
#include <ascension/mm/pmm.h>
#include <ascension/mm/tlb_shootdown.h>
#include "../smp/smp.h"
#include <stddef.h>
#include <stdint.h>

/* --------------------------------------------------------------------------
 * Deferred work that a vmm_lock critical section cannot do itself
 *
 * Two things must happen after a page-table change but cannot happen inside the
 * lock: waiting for remote TLB acknowledgements (a target core reaches its page
 * fault handler through vmm_lock, so waiting here while holding it is a
 * deadlock), and handing emptied page-table frames back to the allocator (they
 * must not be reused until the invalidations have landed).  Both are parked here
 * and performed from vmm_lock_release(), off the lock.
 * -------------------------------------------------------------------------- */
#define VMM_PENDING_TABLES 256

/* ---- Gathered unmap --------------------------------------------------------
 *
 * A large munmap clears its PTEs in short lock sections but needs only one TLB
 * flush and one release pass for all of them. The gather is owned by the caller
 * and remembers what may be reused once the flush is acknowledged: frames and
 * emptied page tables, as contiguous runs packed into (address | page count).
 * Nothing in it is freed before vmm_gather_flush() has flushed. */
#define VMM_GATHER_RUNS 509

struct vmm_gather {
  uint64_t *pml4;
  uint64_t flush;
  uint64_t count;
  uint64_t runs[VMM_GATHER_RUNS];
};

/* --------------------------------------------------------------------------
 * vmm_lock acquisition wrappers
 *
 * User-space page tables (virtual_addr <= USER_SPACE_LIMIT on a process PML4)
 * are completely disjoint between distinct PML4 roots, so they are protected
 * by 64 cacheline-aligned per-PML4 spinlock shards. Shared kernel-space page
 * tables (virtual_addr > USER_SPACE_LIMIT or kernel_pml4) use the global
 * vmm_lock.
 *
 * Masking interrupts while a shard is held makes the holder non-preemptible;
 * a waiter that had interrupts enabled still opens them while spinning, so it
 * can answer a TLB shootdown IPI.
 * -------------------------------------------------------------------------- */
static int vmm_pending_slot(void);

extern void *vmm_pending_tables[MAX_CPUS][VMM_PENDING_TABLES];
extern uint32_t vmm_pending_table_count[MAX_CPUS];
void vmm_defer_frame_free(void *phys, uint16_t pages);
void vmm_lock_release(void);
uint64_t *get_next_level(uint64_t *current_level, size_t index,
                                bool allocate, unsigned level);

static inline int vmm_pending_slot(void) {
  struct cpu_info *c = cpu_get_current();
  if (!c || c->cpu_id >= MAX_CPUS)
    return -1;
  return (int)c->cpu_id;
}

#endif
