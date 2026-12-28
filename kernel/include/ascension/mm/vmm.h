#ifndef VMM_H
#define VMM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <ascension/mm/pcid.h>

#define PAGE_FLAG_PRESENT ((uint64_t)1 << 0)
#define PAGE_FLAG_RW ((uint64_t)1 << 1)
#define PAGE_FLAG_RW ((uint64_t)1 << 1)
#define PAGE_FLAG_USER ((uint64_t)1 << 2)
#define PAGE_FLAG_PWT ((uint64_t)1 << 3)
#define PAGE_FLAG_PCD ((uint64_t)1 << 4)
#define PAGE_FLAG_A ((uint64_t)1 << 5)
#define PAGE_FLAG_D ((uint64_t)1 << 6)
#define PAGE_FLAG_PAT ((uint64_t)1 << 7)
#define PAGE_FLAG_PS ((uint64_t)1 << 7)
#define PAGE_FLAG_COW ((uint64_t)1 << 9)
/* Software PTE state: page is resident and must not be reclaimed to zram. */
#define PAGE_FLAG_MLOCKED ((uint64_t)1 << 52)
/* Native fault-path provenance: an unmodified, full file-cache page that a
 * fork child may reconstruct from its VMA. Clear on any private write/copy.
 * This is not the hardware dirty bit (private copies can be clean again). */
#define PAGE_FLAG_REFAULT ((uint64_t)1 << 10)
#define PAGE_FLAG_PKEY_SHIFT 59
#define PAGE_FLAG_PKEY_MASK (0xFULL << PAGE_FLAG_PKEY_SHIFT)
static inline uint64_t page_flag_pkey(uint8_t pkey) {
  return ((uint64_t)(pkey & 0xFU)) << PAGE_FLAG_PKEY_SHIFT;
}
#define PAGE_FLAG_NX ((uint64_t)1 << 63)

// Mask to extract the physical address from a page table entry.
// Strips both the low 12 flag bits AND the high bits (NX, available).
// Using ~0xFFFULL instead of this will preserve the NX bit and cause
// HHDM address overflow → GPF!
#define PAGE_MASK 0x000FFFFFFFFFF000ULL
/* Non-present anonymous compressed swap entry; address bits hold slot ID. */
#define PAGE_FLAG_SWAP ((uint64_t)1 << 11)
static inline uint32_t zram_pte_slot(uint64_t pte) {
  return !(pte & PAGE_FLAG_PRESENT) && (pte & PAGE_FLAG_SWAP) ? (uint32_t)((pte & PAGE_MASK) >> 12) : 0;
}
static inline uint64_t zram_pte(uint32_t slot) { return ((uint64_t)slot << 12) | PAGE_FLAG_SWAP; }

// Virtual Memory Layout Definitions
#define USER_SPACE_BASE 0x0000000000000000ULL
#define USER_SPACE_LIMIT 0x00007FFFFFFFFFFFULL
#define KERNEL_SPACE_BASE 0xFFFF800000000000ULL
#define HHDM_BASE 0xFFFF800000000000ULL
#define VMAP_BASE 0xFFFFC00000000000ULL
#define KERNEL_HEAP_BASE 0xFFFFE00000000000ULL
#define KSTACK_VMAP_BASE 0xFFFFF00000000000ULL

extern bool vmm_initialized;

// To retrieve the active top-level page directory from CR3
uint64_t *vmm_get_active_pml4(void);

// Given the active PML4 and a virtual address, map it to a physical frame
// Returns true on success, false on failure (OOM allocating intermediate page
// tables)
bool vmm_map_page(uint64_t *pml4, uint64_t virtual_addr, uint64_t physical_addr,
                  uint64_t flags);

// Internal batch variant. The caller must already hold vmm_lock; deferred TLB
// invalidations are queued and must be drained after releasing the lock.
bool vmm_map_page_locked(uint64_t *pml4, uint64_t virtual_addr,
                         uint64_t physical_addr, uint64_t flags,
                         bool *changed);

// Install up to 64 fresh user pages with one walk per page-table window.
// Caller holds the owning mm and VMM locks. Occupied entries are preserved;
// consumed frames are set to NULL, and NULL frames are skipped. True means the first slot is handled.
bool vmm_map_fresh_pages_locked(uint64_t *pml4, uint64_t virtual_addr,
                                void **frames, size_t count, uint64_t flags);

// Maps a virtual page only if no present mapping already exists.
// Returns true on successful mapping, false if already mapped or on OOM.
bool vmm_map_page_if_unmapped(uint64_t *pml4, uint64_t virtual_addr,
                             uint64_t physical_addr, uint64_t flags);

// Maps a contiguous range of pages
bool vmm_map_range(uint64_t *pml4, uint64_t virtual_addr,
                   uint64_t physical_addr, size_t pages, uint64_t flags);

// Maps a huge page (2MB) by setting the PS flag on the Page Directory entry
bool vmm_map_huge_page(uint64_t *pml4, uint64_t virtual_addr,
                       uint64_t physical_addr, uint64_t flags);

// Pre-allocates empty PDPT tables in `pml4` for a range of PML4 slots.
bool vmm_prepopulate_pml4(uint64_t *pml4, uint64_t start_va, size_t count,
                          uint64_t stride, uint64_t flags);

// Unmap a virtual page
void vmm_unmap_page(uint64_t *pml4, uint64_t virtual_addr);
void vmm_unmap_kernel_range(uint64_t *pml4, uint64_t start_va, size_t pages);
/* Like vmm_unmap_page() for each page of [start_va, end_va), with one TLB flush
 * per page table. The frames are not released. Do not hold mm->lock. */
void vmm_unmap_user_range(uint64_t *pml4, uint64_t start_va, uint64_t end_va);
/* Batch unmap primitives for teardown_range(): the caller must hold mm->lock
 * and vmm_lock. vmm_unmap_page_locked() clears one 4 KB PTE (queuing the
 * invalidation) and reports the frame; 2 MB PDEs are reported as
 * VMM_UNMAP_HUGE without being cleared. vmm_unmap_huge_locked() clears a
 * whole 2 MB PDE (whole-block owned case) and reports the block base. The
 * caller drains once per batch and frees/reports frames afterwards. */
typedef enum {
  VMM_UNMAP_HOLE = 0,
  VMM_UNMAP_4K = 1,
  VMM_UNMAP_HUGE = 2,
} vmm_unmap_kind_t;
/* First address in [va, end) whose 4 KB PTE is present or holds a swap slot,
 * or whose 2 MB PDE is a huge leaf; end if there is none. Missing PML4/PDPT/PD
 * entries (and 1 GB leaves, which vmm_unmap_page_locked() also reports as
 * holes) are skipped a whole span at a time. Caller holds the vmm lock. */
uint64_t vmm_next_populated_locked(uint64_t *pml4, uint64_t va, uint64_t end);
vmm_unmap_kind_t vmm_unmap_page_locked(uint64_t *pml4, uint64_t virtual_addr,
                                       uint64_t *frame_out);
void vmm_unmap_huge_locked(uint64_t *pml4, uint64_t virtual_addr,
                           uint64_t *base_out);

/* Move every private page and swap entry of [from, from + len) to the empty
 * range at `to`, with the access rights of `prot`. False, with nothing moved,
 * if a page table cannot be had or a 2 MB page is in the way. Caller holds
 * mm->lock and the vmm lock, and has made the old range inaccessible with its
 * TLB flush complete. Drain the deferred work afterwards. */
bool vmm_move_pages_locked(uint64_t *pml4, uint64_t from, uint64_t to,
                           uint64_t len, uint64_t prot);
/* Create the page tables down to the PTE of a user address. */
bool vmm_ensure_table_locked(uint64_t *pml4, uint64_t virtual_addr);

/* Gathered unmap for large ranges; see vmm_map.c. */
struct vmm_gather;
struct vmm_gather *vmm_gather_begin(uint64_t *pml4);
uint64_t vmm_gather_unmap_locked(struct vmm_gather *g, uint64_t va,
                                 uint64_t end, bool owns_huge,
                                 uint32_t *budget, bool *slow);
bool vmm_gather_needs_flush(const struct vmm_gather *g);
void vmm_gather_flush(struct vmm_gather *g);
void vmm_gather_end(struct vmm_gather *g);
/* Caller holds vmm_lock. True when any present leaf (4 KB or huge) covers
 * the address; allocates no page-table levels. */
bool vmm_page_present_nolock(uint64_t *pml4, uint64_t virtual_addr);
/* Caller holds vmm_lock. Returns the present 4 KB or huge-page leaf entry. */
uint64_t *vmm_get_leaf_entry_ptr(uint64_t *pml4, uint64_t virtual_addr);
/* Release a frame only after this CPU's queued TLB shootdowns are acknowledged. */
void vmm_defer_frame_free(void *phys, uint16_t pages);
/* Drain this CPU's queued TLB work and release frames parked behind it. */
void vmm_drain_deferred_work(void);

// Returns true if the address is mapped with a huge page (PS bit set on PD/PDPT)
bool vmm_is_huge_page(uint64_t *pml4, uint64_t virtual_addr);

/* Lockless hint: true when the 2 MB range holding virtual_addr has no page
 * table or huge leaf yet, so a huge page could be installed there. The install
 * (vmm_map_huge_page) still rechecks under the lock. */
bool vmm_huge_slot_free(uint64_t *pml4, uint64_t virtual_addr);

/* Transparent huge page policy for anonymous VMAs. */
enum { THP_MODE_MADVISE = 0, THP_MODE_ALWAYS = 1, THP_MODE_NEVER = 2 };
int vmm_thp_mode(void);
void vmm_set_thp_mode(int mode);

/* True when any of the 512 frames of a 2 MB block has more than one reference.
 * Parts of a block are shared or pinned on their own once another address
 * space splits its mapping, so the first frame says nothing about the rest. */
bool vmm_huge_frames_shared(uint64_t huge_phys);

/* For reclaim: true when virtual_addr lies in a 2 MB page that only this
 * address space uses and that was not touched since the last call. */
bool vmm_huge_page_test_cold(uint64_t *pml4, uint64_t virtual_addr);

// Replaces a 2 MB leaf mapping with 512 4 KB entries so that only part of it
// can be torn down.  Returns false only if the page table for the split could
// not be allocated; true also when the address was already 4 KB mapped.
bool vmm_split_huge_page(uint64_t *pml4, uint64_t virtual_addr);

// Frees empty page tables (PT, PD, PDPT) upwards if they contain no valid
// entries
void vmm_free_empty_tables(uint64_t *pml4, uint64_t virtual_addr);

// Flush the Translation Lookaside Buffer for a specific page on this CPU.
// Uses INVPCID (type 0, current CR3's PCID) where the CPU allows it and
// falls back to INVLPG otherwise - see pcid_flush_local_page().
static inline void vmm_flush_tlb(uint64_t virtual_addr) {
  pcid_flush_local_page(virtual_addr);
}

// Resolve a virtual address to its physical address using the given PML4.
// Returns 0 if the mapping does not exist.
uint64_t vmm_virt_to_phys(uint64_t *pml4, uint64_t virtual_addr);

// Resident (physical) bytes mapped in the *user* half of the address space
// rooted at `cr3` (a physical address; 0 for a kernel-only thread).  This is
// what /proc/<pid>/statm field 2 and /proc/<pid>/VmRSS must report: WebKit
// reads it as the process "footprint" and kills the web process above its
// threshold, so an estimate here is a process killed or spared at random.
// Lock free by design - see the comment at the definition.
uint64_t vmm_user_resident_bytes(uint64_t cr3, uint64_t *swap_bytes);
/* Mapped bytes in [start, end), and in *huge those in 2 MB pages. Caller holds
 * mm->lock. */
uint64_t vmm_range_resident_bytes(uint64_t cr3, uint64_t start, uint64_t end,
                                  uint64_t *huge);
/* Page tables of all processes, and in *huge their anonymous 2 MB pages; one
 * shared after a fork counts once per process. */
uint64_t vmm_count_user_pt_pages(uint64_t *huge);
/* 2 MB regions converted from 4 KB pages since boot. */
uint64_t vmm_collapsed_regions(void);

/* Out-of-memory handling, vmm_oom.c. */
struct thread;
uint64_t vmm_oom_reserve_pages(void);
void vmm_oom_make_room(struct thread *current, void (*reclaim_all)(void));
/* Before an allocation in code that can return an error: when memory is short,
 * free some without killing anything. False when there is none to free. Pass
 * true to try again after the allocation failed all the same. */
bool vmm_make_room_for_page(bool failed);
/* Wait for memory before a system call that needs a lot of it, such as fork.
 * Call with no locks held. */
void vmm_wait_for_memory(void);
bool oom_score_adj_get(uint32_t tid, int *adj);
int oom_score_adj_set(uint32_t tid, int adj);
int oom_score(uint32_t tid);

// ---- Bring-up diagnostics (temporary) -----------------------------------
// Raw page-table walk that never follows a frame that is not RAM, so it is
// safe to call when the tables are suspected corrupt (unlike
// vmm_virt_to_phys, which faults on a garbage intermediate entry).  Fills up
// to four raw entries (0 for levels the walk did not reach) and returns the
// translated physical address, or 0 when the address is not mapped.
uint64_t vmm_debug_walk(uint64_t pml4_phys, uint64_t virtual_addr,
                        uint64_t entries[4]);
/* Diagnostic cache bits normalized to 4 KiB PAT encoding; UINT64_MAX when
 * unmapped. Reads under vmm_lock and never changes mappings. */
uint64_t vmm_debug_cache_flags(uint64_t *pml4, uint64_t virtual_addr);

// Prints the walk above with serial_write_sync(): no locks, safe from an
// interrupt context that may have interrupted the klog path.
void vmm_debug_dump_walk(const char *tag, uint64_t pml4_phys,
                         uint64_t virtual_addr);

// Clone all user-space page mappings (PML4 entries 0-255) from src_pml4
// into a newly allocated PML4. Kernel higher-half entries (256-511) are
// shallow-copied (shared). Each mapped user page gets a fresh physical
// frame with its content copied. Returns the *physical* address of the
// new PML4, or 0 on failure.
uint64_t vmm_clone_user_mappings(uint64_t *src_pml4_phys);

// Clone user-space page mappings with VMA awareness.
// Shared mappings (MAP_SHARED) share physical pages between parent and child.
// Private pages use CoW; unmodified full native file-cache pages are omitted
// from the child page tables and reconstructed by its ordinary fault path.
// Returns the *physical* address of the new PML4, or 0 on failure.
struct vma_list;
uint64_t vmm_clone_user_mappings_vma(uint64_t *src_pml4_phys,
                                     struct vma_list *vmas);

uint64_t vmm_clone_for_fork(uint64_t *src_pml4_phys, struct vma_list *vmas,
                            bool copy_pinned);

// Create a new blank address space (shallow copy of kernel-space only)
uint64_t *vmm_create_pml4(void);

// Initialize the base system kernel map
void vmm_init(void);

// Protect all current page table pages from being reclaimed by PMM
void vmm_protect_active_tables(void);

// Free all user-space page tables and mapped pages for a given PML4.
// The PML4 physical page itself is also freed.
// Uses PAGE_MASK to properly strip NX/available bits from PTEs.
void vmm_free_user_pages(uint64_t cr3);

// VMA-aware version: consults vmas to skip freeing physical pages
// that belong to MAP_SHARED mappings (e.g. device MMIO like framebuffer).
void vmm_free_user_pages_vma(uint64_t cr3, struct vma_list *vmas);

// Deferred teardown: queue_* takes ownership of a dead address space (cr3,
// and for queue_free_mm the whole mm_struct) and returns immediately; the
// actual page-table walk + PMM frees run later on an idle CPU or - if the
// backlog outgrows the idle drains - in sched_process_reap_queue().  Used by
// execve (old address space) and the thread reaper, which otherwise pays the
// teardown inside the parent's wait4().
struct mm_struct;
void vmm_queue_free_user_pages_vma(uint64_t cr3, struct vma_list *vmas);
void vmm_queue_free_mm(uint64_t cr3, struct mm_struct *mm);
void vmm_queue_free_vmas(uint64_t cr3, struct vma_list *vmas);
// Drains up to max_nodes deferred teardowns (all of them when max_nodes <= 0).
int vmm_defer_drain(int max_nodes);
void vmm_defer_sync(void);
// Current backlog depth - O(1), lock-free.
unsigned vmm_defer_pending(void);
// sched_process_reap_queue() drains only past this depth, so wait4's own
// yield loop never pays for a node it queued microseconds ago; idle CPUs
// (which drain unconditionally) keep the common-case depth far below it.
#define VMM_DEFER_INLINE_BACKLOG 64
#define VMM_DEFER_INLINE_NODES 8
#define VMM_DEFER_IDLE_NODES 64

struct registers;

// Demand paging fault handler. Returns 0 if handled, -1 if it's an
// unrecoverable fault.
int vmm_handle_page_fault(uint64_t cr2, uint64_t error_code,
                          struct registers *regs);

// Refusing a fault is fatal in kernel mode, and vmm_handle_page_fault() has
// more than a dozen ways to refuse one, all of which used to look identical
// from the outside. Each bail-out records the check that gave up so the panic
// report can name it instead of guessing.
struct vmm_fault_reject {
  const char *reason; // what the check was looking at
  const char *file;   // source file of the check
  uint32_t line;      // line of the check
  uint32_t seq;       // bumped on every rejection
  uint32_t tid;       // thread whose fault was refused
  uint64_t cr2;       // fault address this rejection belongs to
  uint64_t err_code;  // CPU error code as the paging engine saw it
  uint64_t rip;       // faulting instruction, when registers were available
  uint64_t detail;    // the offending entry, VMA prot, or frame
  uint64_t detail2;   // second piece of context (VMA bounds, refcount, ...)
};

// Copies the most recent rejection into *out. False means the paging engine
// has never refused a fault, or the record was caught mid-update by a
// rejection on another CPU.
bool vmm_get_last_fault_reject(struct vmm_fault_reject *out);

// Checks if a user address range is valid (within the user address space
// and covered by one or more VMAs).
bool vmm_is_user_addr_range_valid(uint64_t addr, size_t size);
bool vmm_is_user_addr_range_writable(uint64_t addr, size_t size);

#define VDSO_USER_BASE 0x700000000000ULL

void vmm_map_signal_trampoline(uint64_t *pml4);
void vmm_init_vsyscall_page(void);
void vmm_map_vsyscall_page(uint64_t *pml4);
bool vmm_emulate_vsyscall(uint64_t fault_addr, struct registers *regs);
void vmm_update_vdso_data(void);
/* The code and clock pages of 64-bit and 32-bit programs. Every process maps
 * these frames and no mapping holds a reference: never free, copy, merge or
 * swap them. Both are 0 until vmm_init_vsyscall_page() has run. */
extern uint64_t vmm_vdso_phys, vmm_vdso32_phys;
extern uint32_t vmm_vdso32_entry; /* __kernel_vsyscall, offset in its page */
static inline bool vmm_is_vdso_frame(uint64_t phys) {
  return phys && (phys == vmm_vdso_phys || phys == vmm_vdso32_phys);
}


// ---- Internal helpers used across vmm_*.c modules -----------------------
// (not part of the public kernel API — do not call from outside mm/)

#include "../lock/spinlock.h"

// Returns a pointer to the VMM spinlock owned by vmm_map.c.
//
// Prefer vmm_lock_acquire()/vmm_lock_release() below: this is only for code
// that has to reason about the lock itself.
spinlock_t *vmm_get_lock(void);

// Instrumented acquisition of vmm_lock.  vmm_lock is the lock the page fault
// handler also needs, so a holder that blocks while holding it stops every
// core that faults — which makes "who holds it, since when, and from where"
// the first question any hang report has to answer.  Acquire through these
// wrappers so lockdiag can answer it.
void vmm_lock_acquire_at(uint64_t caller_ip);
void vmm_lock_acquire_at_for(uint64_t *pml4, uint64_t virtual_addr,
                             uint64_t caller_ip);
void vmm_lock_release(void);
bool vmm_cpu_holds_lock(uint32_t cpu_id);
#define vmm_lock_acquire()                                                     \
  vmm_lock_acquire_at((uint64_t)__builtin_return_address(0))
#define vmm_lock_acquire_for(pml4, va)                                         \
  vmm_lock_acquire_at_for((pml4), (va), (uint64_t)__builtin_return_address(0))

/* Unmap private file pages that no program used for at least `min_age_ms`, so
 * that the page cache can release about `target` of them. Returns how many it
 * can release. */
size_t vmm_unmap_cold_file_pages(size_t target, uint32_t min_age_ms);
struct vfs_node;
struct tmpfs_page;
/* Unmap pages just removed from a shmem file, sorted by index, from every
 * program. Call without locks. */
void vmm_unmap_shmem_pages(struct vfs_node *node, struct tmpfs_page **pages,
                           size_t count);
void vmm_file_reclaim_stats(uint64_t *out_sweeps, uint64_t *out_unmapped);

// Returns the physical address of the permanent kernel PML4.
uint64_t *vmm_get_kernel_pml4(void);

// Sets the permanent kernel PML4 (called once from vmm_init).
void vmm_set_kernel_pml4(uint64_t *pml4_phys);

#endif
