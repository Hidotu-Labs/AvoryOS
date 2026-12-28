#include "mm/pmm/pmm_internal.h"
#include <ascension/mm/numa.h>
#include "console/klog.h"
#include "hal/hal.h"
#include "lib/string.h"

extern void vmm_protect_active_tables(void);

bool pmm_is_reclaimable(uint64_t phys) {
  if (!pmm_internal_memmap)
    return false;
  for (uint64_t i = 0; i < pmm_internal_memmap->entry_count; i++) {
    struct limine_memmap_entry *entry = pmm_internal_memmap->entries[i];
    if (entry->type == LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE) {
      if (phys >= entry->base && phys < (entry->base + entry->length)) {
        return true;
      }
    }
  }
  return false;
}

void pmm_protect_reclaimable_range(uint64_t phys, size_t page_count) {
  if (!pmm_internal_memmap || !page_count)
    return;

  uint64_t end = phys + (uint64_t)page_count * PAGE_SIZE;
  for (uint64_t i = 0; i < pmm_internal_memmap->entry_count; i++) {
    const struct limine_memmap_entry *entry = pmm_internal_memmap->entries[i];
    if (entry->type != LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE)
      continue;
    uint64_t start = entry->base > phys ? entry->base : phys;
    uint64_t limit = entry->base + entry->length;
    if (limit > end)
      limit = end;
    /* Match pmm_is_reclaimable()'s page-start membership test, including
     * partially aligned memory-map entries. Ordinary RAM is never marked. */
    start = (start + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    for (uint64_t page = start; page < limit; page += PAGE_SIZE)
      pmm_mark_used((void *)page, 1);
  }
}

void pmm_reclaim_bootloader(uint64_t kernel_phys_base) {
  if (!pmm_internal_memmap)
    return;

  // STEP 0: Buffer the memory map locally.
  // The original memmap structure is in Bootloader Reclaimable memory!
  static struct limine_memmap_entry static_entries[128];
  uint64_t entry_count = pmm_internal_memmap->entry_count;
  if (entry_count > 128)
    entry_count = 128;

  for (uint64_t i = 0; i < entry_count; i++) {
    static_entries[i] = *pmm_internal_memmap->entries[i];
  }

  kprintf("%s", ("[PMM] Analyzing buffered memory map for reclamation...\n"));

  // Allocate a temporary bitmap to track which pages are reclaimable.
  size_t temp_count = (pmm_bitmap_size + PAGE_SIZE - 1) / PAGE_SIZE;
  uint8_t *temp_bitmap_phys = pmm_alloc_pages(temp_count);
  if (!temp_bitmap_phys) {
    kprintf("%s", ("[PMM] ERROR: Failed to allocate temp bitmap for reclaim.\n"));
    return;
  }
  uint8_t *temp_bitmap =
      (uint8_t *)((uint64_t)temp_bitmap_phys + pmm_physical_memory_offset);
  memset(temp_bitmap, 0, pmm_bitmap_size);

  // Step 1: Mark all reclaimable regions (excluding ACPI until fully parsed)
  for (uint64_t i = 0; i < entry_count; i++) {
    struct limine_memmap_entry *entry = &static_entries[i];

    bool reclaim = false;
    if (entry->type == LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE) {
      reclaim = true;
    } else if (entry->type == LIMINE_MEMMAP_EXECUTABLE_AND_MODULES) {
      (void)kernel_phys_base;
    }

    if (reclaim) {
      uint64_t start = entry->base;
      uint64_t len = entry->length;
      if (start < 0x100000) {
        uint64_t diff = 0x100000 - start;
        if (diff >= len)
          continue;
        start = 0x100000;
        len -= diff;
      }
      size_t pfn_start = start / PAGE_SIZE;
      size_t pfn_count = len / PAGE_SIZE;
      pmm_bitmap_set_range(temp_bitmap, pfn_start, pfn_count);
    }
  }

  // Step 1b: Exclude already-managed pages and kernel/metadata ranges, and
  // clear pmm_bitmap for the remaining reclaimable candidates so that
  // vmm_protect_active_tables() can mark only pages still in use.
  for (size_t b = 0; b < pmm_bitmap_size; b++) {
    if (!temp_bitmap[b])
      continue;
    for (int i = 0; i < 8; i++) {
      if (!(temp_bitmap[b] & (1 << i)))
        continue;
      uint64_t pfn = (uint64_t)b * 8 + i + pmm_lowest_page;
      if (pfn >= pmm_highest_page) {
        temp_bitmap[b] &= ~(1 << i);
        continue;
      }
      uint64_t phys = pfn * PAGE_SIZE;
      bool skip = pmm_bitmap_test(pmm_managed_bitmap, pfn - pmm_lowest_page);
      if (!skip) {
        for (size_t r = 0; r < pmm_kernel_range_count; r++) {
          uint64_t rbase = pmm_kernel_ranges[r].base;
          uint64_t rend = rbase + pmm_kernel_ranges[r].length;
          if (phys >= rbase && phys < rend) {
            skip = true;
            break;
          }
        }
      }
      if (skip) {
        temp_bitmap[b] &= ~(1 << i);
      } else {
        pmm_bitmap_clear_range(pmm_bitmap, pfn, 1);
      }
    }
  }

  // Step 2: VMM marks active page tables as used in main bitmap
  vmm_protect_active_tables();

  // Step 3: Safety check: If a page is marked for reclaim but VMM says it's
  // used, don't reclaim.
  for (size_t b = 0; b < pmm_bitmap_size; b++) {
    if (temp_bitmap[b]) {
      for (int i = 0; i < 8; i++) {
        if (temp_bitmap[b] & (1 << i)) {
          uint64_t pfn = b * 8 + i + pmm_lowest_page;
          if (pmm_bitmap_test(pmm_bitmap, pfn - pmm_lowest_page)) {
            temp_bitmap[b] &= ~(1 << i);
          }
        }
      }
    }
  }

  // Step 4: Safely perform the reclamation
  kprintf("%s", ("[PMM] Reclaiming unprotected bootloader pages...\n"));

  hal_irq_state_t flags = hal_irq_save();

  for (size_t b = 0; b < pmm_bitmap_size; b++) {
    if (temp_bitmap[b]) {
      for (int i = 0; i < 8; i++) {
        if (temp_bitmap[b] & (1 << i)) {
          uint64_t start_pfn = (uint64_t)b * 8 + i + pmm_lowest_page;
          size_t count = 0;
          uint64_t curr_pfn = start_pfn;

          while (curr_pfn < pmm_highest_page) {
            size_t curr_idx = curr_pfn - pmm_lowest_page;
            if (temp_bitmap[curr_idx / 8] & (1 << (curr_idx % 8))) {
              count++;
              temp_bitmap[curr_idx / 8] &= ~(1 << (curr_idx % 8));
              curr_pfn++;
            } else
              break;
          }

          uint64_t p = 0;
          while (p < count) {
            uint64_t phys = (start_pfn + p) * PAGE_SIZE;
            size_t remaining = count - p;
            size_t order = 0;
            while (order < MAX_ORDER - 1) {
              uint64_t n_pages = 1ULL << (order + 1);
              if (n_pages > remaining || (phys % (n_pages * PAGE_SIZE)) != 0)
                break;
              if (numa_phys_to_node(phys) !=
                  numa_phys_to_node(phys + n_pages * PAGE_SIZE - 1))
                break;
              order++;
            }

            uint64_t p_count = 1ULL << order;
            uint64_t base_pfn = phys / PAGE_SIZE;
            pmm_bitmap_set_range(pmm_managed_bitmap, base_pfn, p_count);
            memset(&pmm_refcounts[base_pfn - pmm_lowest_page], 0,
                   p_count * sizeof(uint16_t));
            struct numa_node *node = numa_get_node(numa_phys_to_node(phys));
            pmm_zone_lock(&node->zone.lock);
            buddy_free_internal(&node->zone, phys, order);
            node->usable_memory += p_count * PAGE_SIZE;
            pmm_zone_unlock(&node->zone.lock);
            pmm_usable_memory += p_count * PAGE_SIZE;
            p += p_count;
          }
        }
      }
    }
  }

  pmm_internal_memmap = NULL;
  hal_irq_restore(flags);

  kprintf("%s", ("[PMM] Bootloader memory reclaimed. Usable RAM now: "));
  kprintf("%llu", (unsigned long long)(pmm_usable_memory / 1024 / 1024));
  kprintf("%s", (" MB\n"));

  pmm_free_pages(temp_bitmap_phys, temp_count);
}

uint64_t pmm_reclaim_region(uint64_t phys_start, uint64_t len) {
  if (!len || !pmm_managed_bitmap || !pmm_bitmap)
    return 0;

  uint64_t end_raw = (len > UINT64_MAX - phys_start) ? UINT64_MAX : (phys_start + len);
  uint64_t start = (phys_start > UINT64_MAX - (PAGE_SIZE - 1))
                       ? (UINT64_MAX & ~(uint64_t)(PAGE_SIZE - 1))
                       : ((phys_start + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1));
  uint64_t end = end_raw & ~(uint64_t)(PAGE_SIZE - 1);
  if (start < 0x100000ULL)
    start = 0x100000ULL;
  if (start >= end)
    return 0;

  uint64_t start_pfn = start / PAGE_SIZE;
  uint64_t end_pfn = end / PAGE_SIZE;
  if (start_pfn < pmm_lowest_page)
    start_pfn = pmm_lowest_page;
  if (end_pfn > pmm_highest_page)
    end_pfn = pmm_highest_page;
  if (start_pfn >= end_pfn)
    return 0;

  uint64_t reclaimed = 0;
  hal_irq_state_t flags = hal_irq_save();

  for (uint64_t pfn = start_pfn; pfn < end_pfn;) {
    size_t idx = (size_t)(pfn - pmm_lowest_page);
    if (pmm_bitmap_test(pmm_managed_bitmap, idx) ||
        !pmm_bitmap_test(pmm_bitmap, idx)) {
      pfn++;
      continue;
    }

    uint64_t curr = pfn + 1;
    while (curr < end_pfn) {
      size_t cidx = (size_t)(curr - pmm_lowest_page);
      if (pmm_bitmap_test(pmm_managed_bitmap, cidx) ||
          !pmm_bitmap_test(pmm_bitmap, cidx))
        break;
      curr++;
    }

    uint64_t count = curr - pfn;
    uint64_t p = 0;
    while (p < count) {
      uint64_t phys = (pfn + p) * PAGE_SIZE;
      size_t remaining = (size_t)(count - p);
      size_t order = 0;
      while (order < MAX_ORDER - 1) {
        uint64_t n_pages = 1ULL << (order + 1);
        if (n_pages > remaining || (phys % (n_pages * PAGE_SIZE)) != 0)
          break;
        if (numa_phys_to_node(phys) !=
            numa_phys_to_node(phys + n_pages * PAGE_SIZE - 1))
          break;
        order++;
      }

      uint64_t p_count = 1ULL << order;
      uint64_t base_pfn = phys / PAGE_SIZE;
      /* pmm_bitmap_set_range() subtracts pmm_lowest_page internally. */
      pmm_bitmap_set_range(pmm_managed_bitmap, base_pfn, p_count);
      memset(&pmm_refcounts[base_pfn - pmm_lowest_page], 0,
             p_count * sizeof(uint16_t));
      struct numa_node *node = numa_get_node(numa_phys_to_node(phys));
      pmm_zone_lock(&node->zone.lock);
      buddy_free_internal(&node->zone, phys, order);
      node->usable_memory += p_count * PAGE_SIZE;
      pmm_zone_unlock(&node->zone.lock);
      pmm_usable_memory += p_count * PAGE_SIZE;
      reclaimed += p_count * PAGE_SIZE;
      p += p_count;
    }
    pfn = curr;
  }

  hal_irq_restore(flags);
  return reclaimed;
}

uint64_t pmm_release_boot_range(uint64_t phys_start, uint64_t len) {
  if (!len || phys_start > UINT64_MAX - PAGE_SIZE ||
      len > UINT64_MAX - PAGE_SIZE - phys_start)
    return 0;
  uint64_t start = (phys_start + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
  uint64_t end = (phys_start + len) & ~(uint64_t)(PAGE_SIZE - 1);
  if (start >= end)
    return 0;

  /* Hibernation saves every kernel range and every used page, so a freed page
   * must not stay in a kernel range. */
  for (size_t i = 0; i < pmm_kernel_range_count; i++) {
    struct pmm_phys_range *r = &pmm_kernel_ranges[i];
    uint64_t rbase = r->base, rend = r->base + r->length;
    if (end <= rbase || start >= rend)
      continue;
    if (start > rbase && end < rend) {
      if (pmm_kernel_range_count == PMM_MAX_KERNEL_RANGES)
        return 0;
      pmm_kernel_ranges[pmm_kernel_range_count++] =
          (struct pmm_phys_range){.base = end, .length = rend - end};
      r->length = start - rbase;
    } else if (start > rbase) {
      r->length = start - rbase;
    } else if (end < rend) {
      r->base = end;
      r->length = rend - end;
    } else {
      r->length = 0;
    }
  }
  return pmm_reclaim_region(start, end - start);
}
