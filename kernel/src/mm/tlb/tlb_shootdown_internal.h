/* Shared by tlb_shootdown.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_MM_TLB_TLB_SHOOTDOWN_INTERNAL_H
#define SRC_MM_TLB_TLB_SHOOTDOWN_INTERNAL_H

#include <ascension/mm/tlb_shootdown.h>
#include "hal/hal.h"
#include "../apic/lapic.h"
#include "../console/klog.h"
#include <ascension/cpu/isr.h>
#include <ascension/sched/sched.h>
#include "../smp/smp.h"
#include <ascension/mm/pcid.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include "../lock/spinlock.h"
#include "../lock/lockdiag.h"
#include <ascension/cpu/features.h>
#include <ascension/fault/kpf_dump.h>
#include "../drivers/serial.h"
#include "../lib/string.h"
#include "../lib/tsc.h"
#include <ascension/fs/vfs_rcu.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Per-CPU pending virtual address (written by initiator, read by target). */
#define MAX_CPUS 64

/* --- who is issuing shootdowns ------------------------------------------
 * 2079 shootdowns at boot, every one of them started while holding vmm_lock,
 * is only actionable if the report says which call sites they came from.
 * Fixed table, no allocation, one linear probe per shootdown. */
#define SHOOTDOWN_CALLER_SLOTS 8
typedef struct {
    uint64_t ip;
    volatile uint64_t total;
    volatile uint64_t under_vmm_lock;
} sd_caller_t;

/* --- deferred (non-blocking) invalidation requests ----------------------
 *
 * A shootdown that waits for acknowledgements must never be issued while the
 * initiator holds a lock that its targets also take: every remote core reaches
 * its page fault handler through vmm_lock, and a fault handler cannot take an
 * IPI (the IDT uses interrupt gates), so a target that faults while we wait
 * cannot acknowledge and both cores spin forever.  mm/vmm_map.c therefore
 * *requests* invalidations while it holds vmm_lock and drains them from
 * vmm_lock_release(), once the lock is gone.
 *
 * Requests are per-CPU and need no lock: only their own CPU appends or drains
 * them.  The IRQ guard covers the case where a fault on this same CPU re-enters
 * the paging engine and drains the list underneath us; draining early is always
 * safe, losing an append never is.  A full list of user mappings for one root
 * collapses into a context invalidation; mixed roots or kernel mappings retain
 * the conservative global fallback. */
#define TLB_DEFER_SLOTS 32
#define TLB_MAX_CPUS MAX_CPUS

typedef struct {
  uint64_t addr;
  uint64_t pml4;
} tlb_pending_t;

extern volatile uint64_t cpu_shootdown_addr[MAX_CPUS];
extern volatile uint8_t  cpu_shootdown_ack[MAX_CPUS];
extern volatile uint16_t cpu_shootdown_pcid[MAX_CPUS];
extern volatile uint64_t cpu_shootdown_sent_tsc[MAX_CPUS];
extern volatile uint64_t cpu_shootdown_issued_tsc[MAX_CPUS];
extern volatile uint64_t cpu_shootdown_entry_tsc[MAX_CPUS];
extern volatile uint64_t cpu_shootdown_ack_tsc[MAX_CPUS];
extern volatile uint64_t cpu_shootdown_seen_cr3[MAX_CPUS];
extern volatile uint64_t cpu_shootdown_seen_tid[MAX_CPUS];
extern volatile uint64_t cpu_shootdown_seen_tgid[MAX_CPUS];
extern volatile uint64_t cpu_shootdown_interrupted_rip[MAX_CPUS];
extern volatile uint64_t cpu_shootdown_interrupted_cs[MAX_CPUS];
extern volatile uint64_t cpu_shootdown_interrupted_rflags[MAX_CPUS];
extern volatile uint64_t cpu_shootdown_interrupted_rsp[MAX_CPUS];
extern volatile uint64_t cpu_shootdown_kernel_stack[MAX_CPUS][4];
extern char cpu_shootdown_seen_comm[MAX_CPUS][16];
extern tlb_shootdown_stats_t tlb_stats;
void tlb_shootdown_get_stats(tlb_shootdown_stats_t *out);
void tlb_shootdown_reset_stats(void);
bool cpu_needs_shootdown(struct cpu_info *cpu, struct cpu_info *self,
                                uint64_t addr, uint64_t pcid,
                                uint64_t pml4_base);
void sd_note(const char *s);
void sd_dec(uint64_t v);
void sd_hex(uint64_t v);
void shootdown_stuck(struct cpu_info *self, struct cpu_info *victim,
                            uint64_t addr);
uint16_t pcid_for_pml4(uint64_t pml4);

/* -------------------------------------------------------------------------
 * Per-CPU TLB shootdown state
 * ------------------------------------------------------------------------- */
void local_flush(uint64_t addr, uint16_t pcid);
extern sd_caller_t sd_callers[SHOOTDOWN_CALLER_SLOTS];
void do_shootdown(uint64_t addr, uint16_t pcid, uint64_t pml4_base,
                        uint64_t caller_ip);
void tlb_shootdown_page_for(uint64_t addr, uint64_t pml4);
void tlb_shootdown_context_for(uint64_t pml4);
void tlb_shootdown_all(void);

static inline void tlb_stat_add(uint64_t *field, uint64_t n) {
    __atomic_add_fetch(field, n, __ATOMIC_RELAXED);
}

#endif
