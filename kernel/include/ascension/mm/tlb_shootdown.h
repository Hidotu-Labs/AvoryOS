#ifndef MM_TLB_SHOOTDOWN_H
#define MM_TLB_SHOOTDOWN_H

#include <stdint.h>
#include <stdbool.h>

/* Shootdowns must pass ordinary device IRQs in the LAPIC priority scheme.
 * Device vectors are allocated only through 0xDF, leaving 0xF0 for this
 * high-priority, lock-free invalidation IPI. */
#define IPI_VECTOR_TLB_SHOOTDOWN 0xF0

#define TLB_SHOOTDOWN_ALL UINT64_MAX
#define TLB_SHOOTDOWN_CONTEXT (UINT64_MAX - 1)

void tlb_shootdown_init(void);

void tlb_shootdown_page(uint64_t addr);

/*
 * Same as tlb_shootdown_page(), but for an address inside a specific address
 * space.  Without the address space there is no way to tell which PCID the
 * stale translations are tagged with, and the handler has to fall back to
 * flushing everything on every CPU.  Pass the pml4 you are modifying whenever
 * you have one.
 */
void tlb_shootdown_page_for(uint64_t addr, uint64_t pml4);
/* Same operation when the caller already knows the address space's PCID.
 * This avoids a conservative all-PCID flush when reclaim runs in another mm. */
void tlb_shootdown_page_for_pcid(uint64_t addr, uint64_t pml4, uint16_t pcid);
/* Invalidate every non-global translation for one address space. */
void tlb_shootdown_context_for(uint64_t pml4);
/* Same operation when the caller already knows the address space's PCID,
 * avoiding a conservative all-PCID flush on foreign-mm reclaim. */
void tlb_shootdown_context_for_pcid(uint64_t pml4, uint16_t pcid);

void tlb_shootdown_all(void);

struct registers;
void tlb_shootdown_handle_ipi_regs(struct registers *regs);
void tlb_shootdown_handle_ipi(void);
/* Service a pending local invalidation from an IRQ-masked lock wait. */
void tlb_shootdown_poll(void);

/* Cost counters, exported for /proc/tlb_stats.
 *
 * These exist to answer one question with numbers instead of guesses: how much
 * time does the system spend paying for TLB invalidation, and how much of it is
 * the single-address path escalating into a full flush of every other CPU's
 * TLB? handler_full_flushes is the number to watch - every one of those is a
 * single page invalidation that destroyed all remote non-global translations. */
typedef struct {
  uint64_t shootdowns;         /* shootdowns that had to IPI somebody          */
  uint64_t ipis_sent;          /* individual IPIs sent                         */
  uint64_t broadcast_all;      /* tlb_shootdown_all() calls                    */
  uint64_t handler_full_flushes; /* remote full TLB flushes for a single page  */
  uint64_t ack_wait_ns;        /* total time spin-waiting for acknowledgements */
  uint64_t max_ack_wait_ns;    /* worst single wait, in ns                     */
} tlb_shootdown_stats_t;

void tlb_shootdown_get_stats(tlb_shootdown_stats_t *out);

/* Per-call-site shootdown accounting, read by the lockdiag report. Fills slot
 * `slot` and returns 0 once past the end of the recorded callers. `ip` is the
 * instruction that asked for the flush; `under_vmm_lock` counts the ones issued
 * while the initiator held vmm_lock, which is the shape that deadlocks. */
uint64_t tlb_shootdown_caller_info(int slot, uint64_t *ip, uint64_t *total,
                                   uint64_t *under_vmm_lock);

/* Request an invalidation without waiting for remote CPUs, and drain the
 * requests recorded so far on this CPU.
 *
 * The two are split because waiting for acknowledgements while holding a lock
 * that the targets also take is how the machine stops: a target inside its page
 * fault handler has interrupts masked (interrupt gates) and so cannot answer the
 * shootdown IPI, while the initiator holds the lock it is spinning on. Code that
 * modifies page tables therefore records its flushes under the lock and drains
 * them after dropping it - see vmm_lock_release() in mm/vmm_map.c.
 *
 * Draining more often than necessary is safe; never drain while holding such a
 * lock. Requests collapse into a single full invalidation once too many distinct
 * addresses accumulate, so a large range costs one broadcast rather than one per
 * page. */
void tlb_flush_deferred(uint64_t addr, uint64_t pml4);
void tlb_flush_deferred_context(uint64_t pml4);
void tlb_flush_deferred_all(void);

/* For a page of the address space loaded here, after its entry was changed and
 * with interrupts masked: flush it and return true when no other CPU can hold
 * a translation of it. Never waits, so it may be called with locks held.
 * Returns false, with nothing flushed, when a shootdown is needed. */
bool tlb_flush_page_if_local(uint64_t addr);

/* Perform the queued invalidations and wait for the remote CPUs to
 * acknowledge.  Must only be called from a context that can take an IPI
 * (interrupts enabled): a masked caller cannot answer another CPU's
 * shootdown, and it cannot wait for one either, so instead the local
 * invalidations are done and the requests stay queued.  Returns true when
 * the queue was fully drained (remote acks included), false when it was only
 * locally invalidated and the caller must keep any emptied page-table frames
 * parked - a remote CPU may still be walking them. */
bool tlb_flush_deferred_drain(void);

/* True when no flush queued on this CPU is still outstanding, so frames parked
 * on it may be freed. Call with interrupts masked. */
bool tlb_flush_deferred_idle(void);

/* Finish the drain a dead thread was killed in. */
struct thread;
void tlb_flush_deferred_abandoned(struct thread *t);
void tlb_shootdown_reset_stats(void);

/* `tlb_bench=1` on the kernel command line: measure the single-page shootdown
 * path once the APs are online.  No-op without the flag. */
void tlb_bench_maybe_run(void);

#endif // MM_TLB_SHOOTDOWN_H
