#include "mm/pmm/pmm_internal.h"
#include <ascension/mm/numa.h>
#include "console/klog.h"
#include "hal/hal.h"
#include "lib/string.h"

uint8_t *pmm_bitmap = NULL;
uint8_t *pmm_managed_bitmap = NULL;
uint16_t *pmm_refcounts = NULL;
uint8_t *pmm_anon_bitmap = NULL;
size_t pmm_bitmap_size = 0;
uint64_t pmm_lowest_page = 0xFFFFFFFFFFFFFFFF;
uint64_t pmm_highest_page = 0;
uint64_t pmm_page_count = 0;
uint64_t pmm_usable_memory = 0;
uint64_t pmm_total_memory = 0;
uint64_t pmm_physical_memory_offset = 0;
struct limine_memmap_response *pmm_internal_memmap = NULL;
struct pmm_phys_range pmm_kernel_ranges[PMM_MAX_KERNEL_RANGES];
size_t pmm_kernel_range_count = 0;
uint64_t pmm_zero_page_phys = 0;

/* The running kernel's own file copy, served via /proc/boot_kernel (see
 * kernel.c). Registered as a protected range below. */
extern uint64_t kernel_boot_image_phys;
extern uint64_t kernel_boot_image_size;

/* Limine's response can be reclaimed before PCI drivers register. Keep
 * reserved ranges by value for late firmware resource validation. */
static struct pmm_phys_range pmm_reserved_ranges[128];
static size_t pmm_reserved_range_count;

bool pmm_is_firmware_reserved_range(uint64_t base, uint64_t length) {
  if (!length || length > UINT64_MAX - base ||
      ((base | length) & (PAGE_SIZE - 1)))
    return false;

  for (size_t i = 0; i < pmm_reserved_range_count; i++) {
    const struct pmm_phys_range *range = &pmm_reserved_ranges[i];
    if (base < range->base || base - range->base >= range->length ||
        length > range->length - (base - range->base))
      continue;

    for (uint64_t offset = 0; offset < length; offset += PAGE_SIZE)
      if (pmm_is_managed(base + offset))
        return false;
    return true;
  }
  return false;
}

void pmm_init_early(uint64_t hhdm_offset) {
  pmm_physical_memory_offset = hhdm_offset;
}

void pmm_init(struct limine_memmap_response *memmap, uint64_t hhdm_offset) {
  pmm_physical_memory_offset = hhdm_offset;
  pmm_internal_memmap = memmap;
  pmm_reserved_range_count = 0;
  pmm_highest_page = 0;
  pmm_lowest_page = 0xFFFFFFFFFFFFFFFF;

  for (uint64_t i = 0; i < memmap->entry_count; i++) {
    struct limine_memmap_entry *entry = memmap->entries[i];
    if (entry->type == LIMINE_MEMMAP_RESERVED && entry->length &&
        entry->length <= UINT64_MAX - entry->base &&
        pmm_reserved_range_count < sizeof(pmm_reserved_ranges) /
                                       sizeof(pmm_reserved_ranges[0])) {
      pmm_reserved_ranges[pmm_reserved_range_count++] =
          (struct pmm_phys_range){.base = entry->base, .length = entry->length};
    }

    if (entry->type == LIMINE_MEMMAP_USABLE ||
        entry->type == LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE ||
        entry->type == LIMINE_MEMMAP_EXECUTABLE_AND_MODULES ||
        entry->type == LIMINE_MEMMAP_ACPI_RECLAIMABLE ||
        entry->type == LIMINE_MEMMAP_ACPI_NVS ||
        entry->type == LIMINE_MEMMAP_FRAMEBUFFER) {
      pmm_total_memory += entry->length;
    }

    if (entry->type == LIMINE_MEMMAP_EXECUTABLE_AND_MODULES &&
        entry->length > 0 && pmm_kernel_range_count < PMM_MAX_KERNEL_RANGES) {
      pmm_kernel_ranges[pmm_kernel_range_count].base = entry->base;
      pmm_kernel_ranges[pmm_kernel_range_count].length = entry->length;
      pmm_kernel_range_count++;
    }

    uint64_t top = entry->base + entry->length;

    // Only managed memory bounds determine metadata overhead
    if (entry->type == LIMINE_MEMMAP_USABLE ||
        entry->type == LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE) {
      if (entry->base / PAGE_SIZE < pmm_lowest_page) {
        pmm_lowest_page = entry->base / PAGE_SIZE;
      }
      if ((top + PAGE_SIZE - 1) / PAGE_SIZE > pmm_highest_page) {
        pmm_highest_page = (top + PAGE_SIZE - 1) / PAGE_SIZE;
      }
    }
  }

  /* Protect the executable-file copy served as /proc/boot_kernel. Limine
   * may place it in BOOTLOADER_RECLAIMABLE memory; without this the
   * reclaim below frees its pages and the installer copies garbage to
   * the target ESP. Skip ranges already covered by an EXECUTABLE_AND_
   * MODULES entry collected above. */
  if (kernel_boot_image_size && kernel_boot_image_phys &&
      pmm_kernel_range_count < PMM_MAX_KERNEL_RANGES) {
    uint64_t img_base = kernel_boot_image_phys;
    uint64_t img_end = img_base + kernel_boot_image_size;
    bool covered = false;
    for (size_t r = 0; r < pmm_kernel_range_count; r++) {
      uint64_t rbase = pmm_kernel_ranges[r].base;
      uint64_t rend = rbase + pmm_kernel_ranges[r].length;
      if (img_base >= rbase && img_end <= rend) {
        covered = true;
        break;
      }
    }
    if (!covered) {
      pmm_kernel_ranges[pmm_kernel_range_count].base = img_base;
      pmm_kernel_ranges[pmm_kernel_range_count].length =
          kernel_boot_image_size;
      pmm_kernel_range_count++;
    }
  }

  if (pmm_highest_page > pmm_lowest_page) {
    pmm_page_count = pmm_highest_page - pmm_lowest_page;
  } else {
    pmm_page_count = 0;
  }

  pmm_bitmap_size = pmm_page_count / 8;
  if (pmm_page_count % 8 != 0)
    pmm_bitmap_size++;

  size_t refcount_table_size = pmm_page_count * sizeof(uint16_t);
  size_t total_metadata_size = pmm_bitmap_size * 3 + refcount_table_size;
  total_metadata_size = (total_metadata_size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

  kprintf("%s", ("[PMM] Required Metadata Size: "));
  kprintf("%llu", (unsigned long long)(total_metadata_size / 1024));
  kprintf("%s", (" KB\n"));

  for (uint64_t i = 0; i < memmap->entry_count; i++) {
    struct limine_memmap_entry *entry = memmap->entries[i];
    if (entry->type != LIMINE_MEMMAP_USABLE)
      continue;
    uint64_t base = entry->base;
    uint64_t end = base + entry->length;
    if (end <= 0x100000ULL)
      continue;
    if (base < 0x100000ULL)
      base = 0x100000ULL;
    if (end - base >= total_metadata_size) {
      pmm_bitmap = (uint8_t *)(base + hhdm_offset);
      pmm_managed_bitmap = pmm_bitmap + pmm_bitmap_size;
      pmm_refcounts = (uint16_t *)((uint64_t)pmm_managed_bitmap + pmm_bitmap_size);
      pmm_anon_bitmap = (uint8_t *)pmm_refcounts + refcount_table_size;

      memset(pmm_bitmap, 0xFF, pmm_bitmap_size);
      memset(pmm_managed_bitmap, 0, pmm_bitmap_size);
      memset(pmm_anon_bitmap, 0, pmm_bitmap_size);
      break;
    }
  }

  if (pmm_bitmap == NULL) {
    kprintf("%s", ("[PMM] FATAL: Could not find a large enough usable memory region "
              "for PMM metadata!\n"));
    while (1)
      hal_cpu_halt();
  }

  buddy_zone_init(&b_zone);

  uint64_t bitmap_phys_base = (uint64_t)pmm_bitmap - hhdm_offset;
  if (pmm_kernel_range_count < PMM_MAX_KERNEL_RANGES) {
    pmm_kernel_ranges[pmm_kernel_range_count].base = bitmap_phys_base;
    pmm_kernel_ranges[pmm_kernel_range_count].length = total_metadata_size;
    pmm_kernel_range_count++;
  }

  kprintf("%s", ("[PMM] Identified Physical Memory: "));
  kprintf("%llu", (unsigned long long)(pmm_total_memory / 1024 / 1024));
  kprintf("%s", (" MB\n"));
  kprintf("%s", ("[PMM] Metadata overhead (Bitmaps + Refcounts): "));
  kprintf("%llu", (unsigned long long)(total_metadata_size / 1024));
  kprintf("%s", (" KB\n"));

  for (uint64_t i = 0; i < memmap->entry_count; i++) {
    struct limine_memmap_entry *entry = memmap->entries[i];
    if (entry->type == LIMINE_MEMMAP_USABLE) {
      uint64_t entry_phys_base = entry->base;
      uint64_t entry_length = entry->length;

      uint64_t p = 0;
      while (p < entry_length) {
        uint64_t phys = entry_phys_base + p;
        uint64_t pfn = phys / PAGE_SIZE;

        // Skip first 1MB
        if (phys < 0x100000) {
          p += (0x100000 - phys);
          continue;
        }

        // Skip full metadata region
        if (phys >= bitmap_phys_base &&
            phys < bitmap_phys_base + total_metadata_size) {
          p += (bitmap_phys_base + total_metadata_size - phys);
          continue;
        }

        size_t order = 0;
        while (order < MAX_ORDER - 1) {
          uint64_t next_order_pages = 1ULL << (order + 1);
          uint64_t next_order_size = next_order_pages * PAGE_SIZE;

          if (p + next_order_size > entry_length)
            break;
          if ((phys % next_order_size) != 0)
            break;

          uint64_t phys_end = phys + next_order_size;
          if (!(phys_end <= bitmap_phys_base ||
                phys >= bitmap_phys_base + total_metadata_size)) {
            break;
          }

          order++;
        }

        pmm_bitmap_set_range(pmm_managed_bitmap, pfn, (1ULL << order));
        pmm_bitmap_clear_range(pmm_bitmap, pfn, (1ULL << order));

        memset(&pmm_refcounts[pfn - pmm_lowest_page], 0,
               (1ULL << order) * sizeof(uint16_t));

        int node = numa_phys_to_node(phys);
        struct numa_node *n = numa_get_node(node);

        buddy_zone_seed_block(&n->zone, phys, order);

        n->usable_memory += (1ULL << order) * PAGE_SIZE;
        pmm_usable_memory += (1ULL << order) * PAGE_SIZE;
        p += (1ULL << order) * PAGE_SIZE;
      }
    }
  }

  kprintf("%s", ("[PMM] Initialized. Usable memory: "));
  kprintf("%llu", (unsigned long long)(pmm_usable_memory / 1024 / 1024));
  kprintf("%s", (" MB\n"));

  // Allocate and permanently pin the shared zero page
  void *zp = pmm_alloc_page();
  if (zp) {
    pmm_zero_page_phys = (uint64_t)zp;
    memset((void *)(pmm_zero_page_phys + hhdm_offset), 0, PAGE_SIZE);
    uint64_t pfn = pmm_zero_page_phys / PAGE_SIZE;
    pmm_refcounts[pfn - pmm_lowest_page] = 0xFFFF; // Permanently pinned
  }
}

void pmm_rebuild_free_lists_from_bitmap(void) {
  int nodes = numa_node_count();
  if (nodes <= 0)
    nodes = 1;
  for (int nid = 0; nid < nodes; nid++) {
    struct numa_node *n = numa_get_node(nid);
    if (n)
      buddy_zone_init(&n->zone);
  }

  uint64_t pfn = pmm_lowest_page;
  while (pfn < pmm_highest_page) {
    size_t bit = (size_t)(pfn - pmm_lowest_page);
    if (!pmm_bitmap_test(pmm_managed_bitmap, bit) ||
        pmm_bitmap_test(pmm_bitmap, bit)) {
      pfn++;
      continue;
    }

    uint64_t phys = pfn * PAGE_SIZE;
    int node = numa_phys_to_node(phys);
    struct numa_node *n = numa_get_node(node);
    struct buddy_zone *zone = n ? &n->zone : &b_zone;

    size_t order = MAX_ORDER - 1;
    while (order > 0) {
      uint64_t blk_pages = 1ULL << order;
      if ((pfn & (blk_pages - 1)) != 0 || pfn + blk_pages > pmm_highest_page) {
        order--;
        continue;
      }
      bool all_free = true;
      for (uint64_t k = 0; k < blk_pages; k++) {
        size_t b = (size_t)(pfn + k - pmm_lowest_page);
        if (!pmm_bitmap_test(pmm_managed_bitmap, b) ||
            pmm_bitmap_test(pmm_bitmap, b) ||
            numa_phys_to_node((pfn + k) * PAGE_SIZE) != node) {
          all_free = false;
          break;
        }
      }
      if (all_free)
        break;
      order--;
    }

    buddy_zone_seed_block(zone, phys, order);
    pfn += (1ULL << order);
  }
}
