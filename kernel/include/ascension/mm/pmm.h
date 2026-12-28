#ifndef PMM_H
#define PMM_H

#include <limine.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PAGE_SIZE 4096

// Initialize basic PMM state (hhdm offset) so early components can function.
void pmm_init_early(uint64_t hhdm_offset);

// Initialize the full physical memory manager using the memory map and HHDM
// offset.
void pmm_init(struct limine_memmap_response *memmap, uint64_t hhdm_offset);

// Rebuild buddy free lists from pmm_bitmap/pmm_managed_bitmap (used on S4 resume).
void pmm_rebuild_free_lists_from_bitmap(void);

// Initialize Per-CPU Page Frame Allocator (PCP) caches after SMP/CPU is initialized
void pmm_pcp_init(void);
void pmm_pcp_drain_local(void);
void pmm_pcp_drain_all(void);
size_t pmm_pcp_total_cached(void);

// Pre-zeroed page pool (pmm_pcp.c): idle CPUs zero frames in the background;
// fault paths pop an already-zeroed frame (refcount 1) with no memset.
// NULL when empty — callers must fall back to alloc+zero inline. Only for
// pages that are actually wanted zeroed and carry no NUMA bind policy.
void *pmm_alloc_zeroed_page(void);
bool pmm_zero_pool_needs_refill(void);
void pmm_zero_pool_refill(uint32_t max_pages);
void pmm_zero_pool_drain_all(void);
size_t pmm_zero_pool_total_cached(void);
void pmm_zero_pool_stats(uint64_t *hits, uint64_t *misses, uint64_t *refilled,
                         size_t *cached);

// New Buddy Allocator API
void *pmm_alloc_page(void); // Allocate single page
void *pmm_pcp_steal_page(void); // From any CPU's cache, when all else is empty
bool pmm_memory_low(void); // Below the mark that wakes kswapd
void *pmm_alloc_pages(
    size_t count); // Allocate multiple (will allocate ceil(log2(count)))
void *pmm_alloc_pages_constrained(size_t count, uint64_t max_phys_addr);
void *pmm_alloc_pages_range(size_t count, uint64_t min_phys_addr,
                            uint64_t max_phys_addr);
// Allocate a 2 MB huge page (512 contiguous 4 KB frames, 2 MB-aligned).
// The buddy allocator at order-9 guarantees 2 MB alignment by construction.
// Returns the physical address, or NULL on OOM.
void *pmm_alloc_huge_page(void);
void pmm_free_page(void *ptr);                // Free single page
/* Take / drop one reference on every frame of a contiguous run. Both return
 * false, having changed nothing, if any frame is not managed RAM. */
bool pmm_incref_range(uint64_t phys, size_t count);
bool pmm_free_range(uint64_t phys, size_t count);
void pmm_free_pages(void *ptr, size_t count); // Free multiple pages

// NUMA-directed allocation API
void *pmm_alloc_page_node(int node_id);
void *pmm_alloc_pages_node(size_t count, int node_id);
void *pmm_alloc_huge_page_node(int node_id);


// Refcounting (for CoW)
void pmm_incref(void *ptr);      // Increment reference count
void pmm_decref(void *ptr);      // Decrement reference count (frees if 0)
void pmm_pin_forever(void *ptr); // Never free this frame, however often it is released
uint16_t pmm_get_ref(void *ptr); // Get current reference count
bool pmm_is_managed(
    uint64_t phys); // Check if page is managed by PMM (RAM vs MMIO)

/* Requires a page-aligned range inside a saved bootloader-reserved entry. */
bool pmm_is_firmware_reserved_range(uint64_t base, uint64_t length);

// User-anonymous frame tagging, for AnonPages in /proc/meminfo.  Call
// pmm_mark_anon() on frames just allocated for private anonymous memory (or
// fresh copies of it); the tag is dropped automatically when the frame's last
// reference is released.  Frames never tagged are not counted as anonymous.
void pmm_mark_anon(void *ptr, size_t count);
bool pmm_is_anon(void *ptr);
uint64_t pmm_get_anon_pages(void); // Number of frames currently tagged anon

// True when `ptr` is a kernel virtual address inside the HHDM window whose
// backing physical page is currently managed by the buddy allocator.  Data
// structures that cache raw kernel pointers (radix tree nodes, page cache
// entries, VMA file nodes) can be corrupted by a use-after-free or an
// out-of-bounds write; callers use this to reject a wild address before
// dereferencing it.  Note that a stale-but-still-mapped pointer can pass this
// check; it only rules out addresses that would page-fault in ring 0.
bool pmm_kernel_ptr_is_managed(const void *ptr);

// Compatibility aliases for existing code
#define pmm_alloc pmm_alloc_page
#define pmm_alloc_blocks pmm_alloc_pages
#define pmm_free pmm_free_page
#define pmm_free_blocks pmm_free_pages

// Reserve pages so the buddy allocator never hands them out.  Pages that are
// currently free and linked in the buddy free lists are ignored (with a
// warning): setting their allocation bit while the list still points at them
// would desynchronize the allocator.  Only reserved/MMIO pages or pages that
// are already allocated may be marked.
void pmm_mark_used(void *ptr, size_t count);

// Reclaims the memory occupied by the Limine bootloader after boot structures
// are no longer needed
void pmm_reclaim_bootloader(uint64_t kernel_phys_base);
/* Reclaims page-aligned whole pages within [phys_start, phys_start + len)
 * that sit in managed bounds and are not yet marked managed (e.g. a
 * compressed boot module after its payload has been unpacked). Returns the
 * number of bytes returned to the buddy allocator. */
uint64_t pmm_reclaim_region(uint64_t phys_start, uint64_t len);
/* Same for memory in the boot-time kernel/module ranges, which it leaves. */
uint64_t pmm_release_boot_range(uint64_t phys_start, uint64_t len);
bool pmm_is_reclaimable(uint64_t phys);
/* Protect only reclaimable pages within a page-aligned mapped range. */
void pmm_protect_reclaimable_range(uint64_t phys, size_t page_count);

// Return usable memory in bytes
uint64_t pmm_get_usable_memory(void);

// Return total generic memory in bytes
uint64_t pmm_get_total_memory(void);
/* True while this CPU holds a buddy zone lock. Code reachable from inside
 * that section (kprintf -> console) must not allocate: any page allocation
 * would spin on the zone lock this CPU already owns. */
bool pmm_zone_lock_held_here(void);
// Exclusive physical bound of managed RAM, including holes in its address map.
uint64_t pmm_get_managed_memory_end(void);

// Expose the HHDM base
uint64_t pmm_get_hhdm_offset(void);

// Statistics
size_t pmm_get_free_pages(void);

// Free pages including those parked in the per-CPU (PCP) caches.  The plain
// pmm_get_free_pages() intentionally reports only buddy lists, so it drops by
// up to PCP_CAPACITY*MAX_CPUS pages after heavy churn even though those pages
// are still free; soak/leak checks want this total.
size_t pmm_get_free_pages_including_pcp(void);

// kswapd: when a buddy allocation leaves fewer than `pages` free, call `hook`.
// Passing a NULL hook disables the check.
void pmm_set_low_watermark(size_t pages, void (*hook)(void));

// Bounded per-caller alloc/free attribution used by kernel-side leak tests
// (two separate tables keyed by the exact return address).
void pmm_site_record_alloc(size_t pages, void *caller);
void pmm_site_record_free(size_t pages, void *caller);
void pmm_sites_reset(void);
void pmm_sites_stop(void);
void pmm_sites_dump(const char *tag);

// Shared zero page — a single physically-allocated page whose contents are
// always zero.  Used by the demand-pager for anonymous read faults so that
// physical frames are not allocated until the process actually writes.
// Returns the physical address of the zero page, or 0 if not yet ready.
uint64_t pmm_get_zero_page_phys(void);

#endif
