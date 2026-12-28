#ifndef LINUXKPI_NATIVE_MM_H
#define LINUXKPI_NATIVE_MM_H

/* Native memory bridge for LinuxKPI implementation files.
 *
 * Native functions are declared under a distinct C name with an
 * __asm__("native_symbol") alias: the implementation can then call
 * asc_kmalloc() without colliding with the Linux kmalloc() API it is
 * implementing.  Types use compiler builtins (__SIZE_TYPE__) instead of
 * <stddef.h>/<stdint.h> so this header cannot conflict with Linux headers.
 */

extern void *asc_kmalloc(__SIZE_TYPE__ size) __asm__("kmalloc");
/* Contiguous if one try finds it, else single pages mapped side by side. */
/* One attempt without reclaim. */
extern void *asc_kmalloc_try(__SIZE_TYPE__ size) __asm__("kmalloc_try");
extern void *asc_kmalloc_fallback(__SIZE_TYPE__ size)
    __asm__("kmalloc_fallback");
extern void asc_kfree(void *ptr) __asm__("kfree");
extern void *asc_kcalloc(__SIZE_TYPE__ num, __SIZE_TYPE__ size)
    __asm__("kcalloc");
extern void *asc_krealloc(void *ptr, __SIZE_TYPE__ new_size)
    __asm__("krealloc");
extern __SIZE_TYPE__ asc_heap_ksize(const void *ptr) __asm__("heap_ksize");

/* Native named object caches (kernel/src/mm/slab_cache.{c,h}).
 * kmem_cache_create(name, obj_size, alignment, ctor, dtor). */
extern void *asc_kmem_cache_create(const char *name, __SIZE_TYPE__ obj_size,
                                   __SIZE_TYPE__ alignment,
                                   void (*ctor)(void *),
                                   void (*dtor)(void *))
    __asm__("kmem_cache_create");
extern void *asc_kmem_cache_alloc(void *cache) __asm__("kmem_cache_alloc");
extern void asc_kmem_cache_free(void *cache, void *obj)
    __asm__("kmem_cache_free");
extern void asc_kmem_cache_destroy(void *cache) __asm__("kmem_cache_destroy");
extern void asc_kmem_cache_shrink(void *cache) __asm__("kmem_cache_shrink");

/* ── Physical page allocator (kernel/src/mm/pmm.c) ─────────────────────── */

extern void *asc_pmm_alloc_pages(__SIZE_TYPE__ count) __asm__("pmm_alloc_pages");
extern void *asc_pmm_alloc_pages_range(__SIZE_TYPE__ count,
                                       __UINT64_TYPE__ min_phys,
                                       __UINT64_TYPE__ max_phys)
    __asm__("pmm_alloc_pages_range");
extern void asc_pmm_free_pages(void *ptr, __SIZE_TYPE__ count)
    __asm__("pmm_free_pages");
extern __SIZE_TYPE__ asc_pmm_get_free_pages(void) __asm__("pmm_get_free_pages");
extern __SIZE_TYPE__ asc_pmm_get_free_pages_total(void)
    __asm__("pmm_get_free_pages_including_pcp");
extern __UINT64_TYPE__ asc_pmm_get_hhdm_offset(void)
    __asm__("pmm_get_hhdm_offset");
extern __UINT64_TYPE__ asc_pmm_get_total_memory(void)
    __asm__("pmm_get_total_memory");
extern __UINT64_TYPE__ asc_pmm_get_managed_memory_end(void)
    __asm__("pmm_get_managed_memory_end");
extern _Bool asc_pmm_is_firmware_reserved_range(__UINT64_TYPE__ base,
                                                 __UINT64_TYPE__ length)
    __asm__("pmm_is_firmware_reserved_range");
extern _Bool asc_pmm_is_managed(__UINT64_TYPE__ phys) __asm__("pmm_is_managed");
extern __UINT64_TYPE__ asc_pmm_get_zero_page_phys(void)
    __asm__("pmm_get_zero_page_phys");

/* ── Virtual memory manager (kernel/src/mm/vmm*.c) ─────────────────────── */

/* All PML4 handles are *physical* addresses, as used by the native API. */
extern __UINT64_TYPE__ *asc_vmm_get_kernel_pml4(void)
    __asm__("vmm_get_kernel_pml4");
extern __UINT64_TYPE__ *asc_vmm_get_active_pml4(void)
    __asm__("vmm_get_active_pml4");
extern _Bool asc_vmm_map_page(__UINT64_TYPE__ *pml4,
                              __UINT64_TYPE__ virtual_addr,
                              __UINT64_TYPE__ physical_addr,
                              __UINT64_TYPE__ flags) __asm__("vmm_map_page");
extern _Bool asc_vmm_map_range(__UINT64_TYPE__ *pml4,
                               __UINT64_TYPE__ virtual_addr,
                               __UINT64_TYPE__ physical_addr,
                               __SIZE_TYPE__ pages,
                               __UINT64_TYPE__ flags) __asm__("vmm_map_range");
extern void asc_vmm_unmap_page(__UINT64_TYPE__ *pml4,
                               __UINT64_TYPE__ virtual_addr)
    __asm__("vmm_unmap_page");
extern void asc_vmm_unmap_kernel_range(__UINT64_TYPE__ *pml4,
                                       __UINT64_TYPE__ start_va,
                                       __SIZE_TYPE__ pages)
    __asm__("vmm_unmap_kernel_range");
extern _Bool asc_vmm_prepopulate_pml4(__UINT64_TYPE__ *pml4,
                                      __UINT64_TYPE__ start_va,
                                      __SIZE_TYPE__ count,
                                      __UINT64_TYPE__ stride,
                                      __UINT64_TYPE__ flags)
    __asm__("vmm_prepopulate_pml4");
extern void asc_vmm_free_empty_tables(__UINT64_TYPE__ *pml4,
                                      __UINT64_TYPE__ virtual_addr)
    __asm__("vmm_free_empty_tables");
extern __UINT64_TYPE__ asc_vmm_virt_to_phys(__UINT64_TYPE__ *pml4,
                                            __UINT64_TYPE__ virtual_addr)
    __asm__("vmm_virt_to_phys");

/* kernel/src/mm/mapping_unmap.c: LinuxKPI unmap_mapping_range() backend.
 * Zaps bridged mappings of `mapping` covering the file range. */
extern void vma_unmap_mapping_range(void *mapping,
                                    __UINT64_TYPE__ file_begin,
                                    __UINT64_TYPE__ file_end,
                                    _Bool even_cows);

/* Page-table entry flags (kernel/src/mm/vmm.h). */
#define ASC_PAGE_PRESENT 0x001ULL
#define ASC_PAGE_RW 0x002ULL
#define ASC_PAGE_USER 0x004ULL
#define ASC_PAGE_PWT 0x008ULL
#define ASC_PAGE_PCD 0x010ULL
#define ASC_PAGE_PAT 0x080ULL /* bit 7 at the PTE level (PS on PD entries) */
#define ASC_PAGE_NX 0x8000000000000000ULL

/* Cache bits of a managed RAM page's direct mapping. TTM owns cache-mode
 * transitions; mmap/vmap aliases must use the same effective type. */
extern unsigned long linuxkpi_page_cache_flags(__UINT64_TYPE__ phys);

/* Local single-page invalidation (kernel/src/mm/pcid/pcid.c): INVPCID
 * type 0 against the loaded CR3's PCID where usable, INVLPG otherwise. */
extern void asc_pcid_flush_local_page(__UINT64_TYPE__ va)
    __asm__("pcid_flush_local_page");

static inline void asc_invlpg(__UINT64_TYPE__ va) {
  asc_pcid_flush_local_page(va);
}

/* kernel/src/mm/pmm_pcp.c: return frames parked in the per-CPU and
 * pre-zeroed pools to the buddy free lists.  LinuxKPI page allocations
 * bypass the PCP, so a KPI allocation can fail while pmm_get_free_pages()
 * still counts parked frames as free. */
extern void asc_pmm_drain_cached_frames(void) __asm__("pmm_pcp_drain_all");

/* kernel/src/fs/core/page_cache.c: drop up to `target` clean file-cache pages
 * (weak: mm/LinuxKPI layers must not hard-depend on fs being linked). */
extern __SIZE_TYPE__ asc_mm_file_cache_reclaim(__SIZE_TYPE__ target)
    __asm__("mm_file_cache_reclaim") __attribute__((weak));
/* Scans even if the last scan found little. */
extern __SIZE_TYPE__ asc_mm_file_cache_reclaim_now(__SIZE_TYPE__ target)
    __asm__("mm_file_cache_reclaim_now") __attribute__((weak));

/* kernel/src/mm/zram/zram.c: move up to `target` cold anonymous pages to swap.
 * Returns 0 with IRQs masked or while another CPU reclaims. */
extern __SIZE_TYPE__ asc_zram_reclaim(__SIZE_TYPE__ target)
    __asm__("zram_reclaim");
extern _Bool asc_zram_is_enabled(void) __asm__("zram_is_enabled");

#endif /* LINUXKPI_NATIVE_MM_H */
