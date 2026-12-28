#include "hibernate_internal.h"
#define HIBERNATE_IO_CHUNK_PAGES  128u

static struct block_device *s4_active_target;
static void *s4_extents_phys;
static size_t s4_extents_alloc_pages;
static void *s4_bounce_phys;

uint32_t hibernate_crc32_update(uint32_t crc, const void *data, size_t len) {
  const uint8_t *p = (const uint8_t *)data;
  for (size_t i = 0; i < len; i++) {
    crc ^= p[i];
    for (int b = 0; b < 8; b++) {
      uint32_t mask = (uint32_t)(-(int32_t)(crc & 1u));
      crc = (crc >> 1) ^ (0xEDB88320u & mask);
    }
  }
  return crc;
}

uint32_t hibernate_crc32(const void *data, size_t len) {
  return ~hibernate_crc32_update(0xFFFFFFFFu, data, len);
}

static bool hibernate_extract_resume_arg(char *out, size_t out_cap) {
  if (!kernel_boot_cmdline || !out || out_cap == 0)
    return false;

  const char *p = kernel_boot_cmdline;
  while (*p) {
    while (*p == ' ' || *p == '\t')
      p++;
    if (!*p)
      break;

    const char *start = p;
    while (*p && *p != ' ' && *p != '\t')
      p++;

    size_t tok_len = (size_t)(p - start);
    if (tok_len > 7 && strncmp(start, "resume=", 7) == 0) {
      size_t val_len = tok_len - 7;
      if (val_len >= out_cap)
        val_len = out_cap - 1;
      memcpy(out, start + 7, val_len);
      out[val_len] = '\0';
      return val_len > 0;
    }
  }
  return false;
}

/* Returns a block reference that the S4 paths never drop: the image target
 * stays pinned, which matters only if it is a removable disk (its struct then
 * outlives an unplug instead of being freed under a resume in progress). */
struct block_device *hibernate_find_target(void) {
  char spec[128];
  if (hibernate_extract_resume_arg(spec, sizeof(spec))) {
    if (strncmp(spec, "PARTUUID=", 9) == 0 || strncmp(spec, "partuuid:", 9) == 0)
      return block_find_by_partuuid(spec + 9);
    if (strncmp(spec, "PARTLABEL=", 10) == 0 ||
        strncmp(spec, "partlabel:", 10) == 0)
      return block_find_by_partlabel(spec + 10);
    return block_get_by_name(spec);
  }

  return block_find_by_type(PART_TYPE_LINUX_SWAP);
}

static uint32_t hibernate_header_crc(const struct hibernate_header *hdr) {
  struct hibernate_header copy = *hdr;
  copy.header_crc32 = 0;
  return hibernate_crc32(&copy, sizeof(copy));
}

bool hibernate_header_valid(const struct hibernate_header *hdr,
                            uint64_t dev_total_sectors, uint32_t sector_size) {
  if (!hdr || sector_size < sizeof(*hdr) ||
      sector_size > HIBERNATE_MAX_SECTOR_SIZE ||
      (sector_size & (sector_size - 1)) != 0)
    return false;
  if (hdr->magic != HIBERNATE_MAGIC || hdr->version != HIBERNATE_VERSION)
    return false;
  if (hdr->page_size != HIBERNATE_PAGE_SIZE)
    return false;
  if (hdr->header_crc32 != hibernate_header_crc(hdr))
    return false;
  if (hdr->total_pages == 0 || hdr->extent_count == 0)
    return false;
  if (hdr->extent_table_sector == 0 || hdr->extent_table_sectors == 0)
    return false;
  if (hdr->extent_table_sector >= dev_total_sectors ||
      hdr->extent_table_sectors > dev_total_sectors - hdr->extent_table_sector)
    return false;

  uint64_t pages_sectors =
      (hdr->total_pages * (uint64_t)hdr->page_size + sector_size - 1) /
      sector_size;
  uint64_t needed = hdr->extent_table_sector + hdr->extent_table_sectors;
  if (pages_sectors > dev_total_sectors ||
      needed > dev_total_sectors - pages_sectors)
    return false;

  return true;
}

int hibernate_read_header(struct block_device *dev,
                          struct hibernate_header *out) {
  if (!dev || !out || !dev->read_sectors)
    return -22;

  uint32_t ssz = dev->sector_size ? dev->sector_size : BLOCK_SECTOR_SIZE;
  if (ssz < sizeof(*out) || ssz > HIBERNATE_MAX_SECTOR_SIZE)
    return -22;

  uint8_t sector_buf[HIBERNATE_MAX_SECTOR_SIZE];
  if (dev->read_sectors(dev, 0, 1, sector_buf) != 0)
    return -5;

  memcpy(out, sector_buf, sizeof(*out));
  return 0;
}

/* Replace the 512-byte header at the start of `dev`; NULL clears it. Whatever
 * else shares the sector (a swap header, with 4 KiB sectors) is kept. */
static int hibernate_store_header(struct block_device *dev,
                                  const struct hibernate_header *hdr) {
  uint32_t ssz = dev->sector_size ? dev->sector_size : BLOCK_SECTOR_SIZE;
  if (ssz < sizeof(*hdr) || ssz > HIBERNATE_MAX_SECTOR_SIZE)
    return -22;

  uint8_t sector_buf[HIBERNATE_MAX_SECTOR_SIZE];
  if (ssz > sizeof(*hdr) && dev->read_sectors(dev, 0, 1, sector_buf) != 0)
    return -5;
  if (hdr)
    memcpy(sector_buf, hdr, sizeof(*hdr));
  else
    memset(sector_buf, 0, sizeof(*hdr));
  return block_write_fua(dev, 0, 1, sector_buf) != 0 ? -5 : 0;
}

int hibernate_write_header(struct block_device *dev,
                           struct hibernate_header *hdr) {
  if (!dev || !hdr)
    return -22;
  hdr->magic = HIBERNATE_MAGIC;
  hdr->version = HIBERNATE_VERSION;
  hdr->page_size = HIBERNATE_PAGE_SIZE;
  hdr->header_crc32 = hibernate_header_crc(hdr);
  return hibernate_store_header(dev, hdr);
}

int hibernate_invalidate_header(struct block_device *dev) {
  if (!dev)
    return -22;
  int ret = hibernate_store_header(dev, NULL);
  if (ret)
    kprintf("%s", ("[S4] Warning: failed to invalidate hibernation header.\n"));
  return ret;
}

bool hibernate_target_usable(const struct block_device *dev) {
  if (!dev || !dev->read_sectors || !dev->write_sectors || dev->read_only ||
      strncmp(dev->name, "nvme", 4) != 0 ||
      dev->partition_type == PART_TYPE_LINUX_ROOT ||
      dev->partition_type == PART_TYPE_ESP)
    return false;
  uint32_t ssz = dev->sector_size ? dev->sector_size : BLOCK_SECTOR_SIZE;
  return ssz >= sizeof(struct hibernate_header) &&
         ssz <= HIBERNATE_MAX_SECTOR_SIZE && HIBERNATE_PAGE_SIZE % ssz == 0;
}

/* The image goes after page 0, which holds this header and the swap header,
 * and after every page swapped out to the same partition. */
static uint64_t hibernate_image_start_page(const struct block_device *dev) {
  uint32_t end = zram_disk_swap_end(dev);
  return end ? end : 1;
}

/* The resuming kernel holds the whole image in memory beside its own data. */
static uint64_t hibernate_ram_limit_pages(void) {
  return pmm_get_usable_memory() / HIBERNATE_PAGE_SIZE / 8 * 7;
}

static bool hibernate_fits(const struct block_device *dev, uint64_t pages) {
  uint32_t ssz = dev->sector_size ? dev->sector_size : BLOCK_SECTOR_SIZE;
  uint64_t capacity = dev->total_sectors / (HIBERNATE_PAGE_SIZE / ssz);
  /* 1/64 more for the extent table and what the shutdown path allocates. */
  return pages <= hibernate_ram_limit_pages() &&
         hibernate_image_start_page(dev) + pages + pages / 64 <= capacity;
}

static uint64_t hibernate_used_pages(void) {
  uint64_t total = pmm_get_usable_memory() / HIBERNATE_PAGE_SIZE;
  uint64_t free = pmm_get_free_pages_including_pcp();
  return total > free ? total - free : 0;
}

bool hibernate_available(void) {
  struct block_device *dev = hibernate_find_target();
  if (!dev)
    return false;
  uint64_t used = hibernate_used_pages(), cache = vfs_cache_page_count();
  bool ok = hibernate_target_usable(dev) &&
            hibernate_fits(dev, used > cache ? used - cache : 0);
  block_put(dev);
  return ok;
}

bool hibernate_target_devnum(uint32_t *major, uint32_t *minor) {
  struct block_device *dev = hibernate_find_target();
  if (!dev)
    return false;
  *major = dev->linux_major;
  *minor = dev->linux_minor;
  block_put(dev);
  return true;
}

void hibernate_prepare(void) {
  extern size_t mm_file_cache_reclaim(size_t target);
  struct block_device *dev = hibernate_find_target();
  if (!dev)
    return;
  if (hibernate_target_usable(dev) &&
      !hibernate_fits(dev, hibernate_used_pages())) {
    /* Dirty pages are never reclaimed, so write them back first. */
    sys_sync_all_open_files();
    (void)mm_file_cache_reclaim((size_t)-1);
  }
  block_put(dev);
}

static bool hibernate_mode_shutdown;

bool hibernate_mode_is_platform(void) {
  return acpi_s4_supported() && !hibernate_mode_shutdown;
}

int hibernate_set_mode_platform(bool platform) {
  if (platform && !acpi_s4_supported())
    return -22;
  hibernate_mode_shutdown = !platform;
  return 0;
}

static void hibernate_sort_extents(struct hibernate_extent *extents,
                                   size_t count) {
  for (size_t i = 1; i < count; i++) {
    struct hibernate_extent key = extents[i];
    size_t j = i;
    while (j > 0 && extents[j - 1].phys_addr > key.phys_addr) {
      extents[j] = extents[j - 1];
      j--;
    }
    extents[j] = key;
  }
}

static size_t hibernate_scan_pmm_extents(struct hibernate_extent *out,
                                         size_t cap, uint64_t *out_total_pages) {
  size_t count = 0;
  uint64_t total = 0;

  /* Include kernel/module memory (LIMINE_MEMMAP_EXECUTABLE_AND_MODULES), which
   * holds .data/.bss globals and is outside pmm_managed_bitmap. */
  for (size_t i = 0; i < pmm_kernel_range_count; i++) {
    uint64_t base = pmm_kernel_ranges[i].base;
    uint64_t len = pmm_kernel_ranges[i].length;
    if (len == 0)
      continue;
    uint64_t start = base & ~(uint64_t)(HIBERNATE_PAGE_SIZE - 1);
    uint64_t end = (base + len + HIBERNATE_PAGE_SIZE - 1) &
                   ~(uint64_t)(HIBERNATE_PAGE_SIZE - 1);
    uint64_t pages = (end - start) / HIBERNATE_PAGE_SIZE;
    if (pages == 0)
      continue;
    if (out && count < cap) {
      out[count].phys_addr = start;
      out[count].page_count = pages;
      out[count].disk_sector = 0;
    }
    count++;
    total += pages;
  }

  bool in_run = false;
  uint64_t run_start_pfn = 0;
  uint64_t run_pages = 0;

  for (uint64_t pfn = pmm_lowest_page; pfn < pmm_highest_page; pfn++) {
    size_t bit = (size_t)(pfn - pmm_lowest_page);
    bool used = pmm_bitmap_test(pmm_managed_bitmap, bit) &&
                pmm_bitmap_test(pmm_bitmap, bit);
    if (used) {
      if (!in_run) {
        in_run = true;
        run_start_pfn = pfn;
        run_pages = 1;
      } else {
        run_pages++;
      }
      total++;
    } else if (in_run) {
      if (out && count < cap) {
        out[count].phys_addr = run_start_pfn * HIBERNATE_PAGE_SIZE;
        out[count].page_count = run_pages;
        out[count].disk_sector = 0;
      }
      count++;
      in_run = false;
    }
  }

  if (in_run) {
    if (out && count < cap) {
      out[count].phys_addr = run_start_pfn * HIBERNATE_PAGE_SIZE;
      out[count].page_count = run_pages;
      out[count].disk_sector = 0;
    }
    count++;
  }

  if (out && count <= cap)
    hibernate_sort_extents(out, count);

  if (out_total_pages)
    *out_total_pages = total;
  return count;
}

static int hibernate_write_bytes(struct block_device *dev, uint64_t start_sector,
                                 const void *buf, size_t bytes,
                                 uint32_t sector_size) {
  const uint8_t *p = (const uint8_t *)buf;
  uint64_t full_sectors = bytes / sector_size;
  size_t rem = bytes % sector_size;

  if (full_sectors > 0) {
    if (dev->write_sectors(dev, start_sector, (uint32_t)full_sectors, p) != 0)
      return -5;
    p += full_sectors * sector_size;
    start_sector += full_sectors;
  }

  if (rem > 0) {
    uint8_t tail[HIBERNATE_MAX_SECTOR_SIZE];
    memset(tail, 0, sector_size);
    memcpy(tail, p, rem);
    if (dev->write_sectors(dev, start_sector, 1, tail) != 0)
      return -5;
  }
  return 0;
}

static void hibernate_capture_cpu_state(struct hibernate_cpu_state *cpu,
                                        uint64_t resume_rsp,
                                        uint64_t resume_rip) {
  const uint64_t *stack = (const uint64_t *)resume_rsp;
  uint64_t cr3 = 0;
  __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));

  cpu->cr3 = cr3;
  cpu->rsp = resume_rsp;
  cpu->rip = resume_rip;
  cpu->r15 = stack[0];
  cpu->r14 = stack[1];
  cpu->r13 = stack[2];
  cpu->r12 = stack[3];
  cpu->rbp = stack[4];
  cpu->rbx = stack[5];
  cpu->rflags = stack[6];
}

int power_s4_snapshot_and_sleep(uint64_t resume_rsp, uint64_t resume_rip) {
  if (!resume_rsp || !resume_rip)
    return -22;

  struct block_device *dev = hibernate_find_target();
  if (!dev) {
    kprintf("%s", ("[S4] Refusing hibernate: no swap partition or resume= target.\n"));
    return -19;
  }
  if (!hibernate_target_usable(dev)) {
    kprintf("[S4] Refusing hibernate: %s cannot hold the image (it must be an "
            "NVMe partition other than root and the ESP).\n", dev->name);
    block_put(dev);
    return -19;
  }

  uint32_t ssz = dev->sector_size ? dev->sector_size : BLOCK_SECTOR_SIZE;

  sys_sync_all_open_files();

  if (!cpu_quiesce_aps(HIBERNATE_AP_TIMEOUT_MS)) {
    kprintf("%s", ("[S4] Refusing hibernate: an application processor is busy.\n"));
    return -16;
  }

  if (!sched_power_freeze_current()) {
    cpu_release_aps();
    return -16;
  }

  pmm_pcp_drain_all();
  pmm_zero_pool_drain_all();
  cpu_save_s3_context();
  pci_save_platform_s3_state();
  lapic_timer_save_s4_state();

  /* Keep NVMe active for the image write while recording pm_suspended=true
   * in the saved image; dm_suspend_devices() suspends all other devices. */
  nvme_s4_pre_snapshot();
  int dev_res = dm_suspend_devices();
  if (dev_res != 0) {
    sched_power_thaw_current();
    cpu_release_aps();
    return dev_res;
  }

  /* Quiesce BSP interrupts and LAPIC timer before scanning/snapshotting memory
   * so timer ticks (sched_tick / eevdf) cannot mutate pages mid-snapshot. */
  hal_irq_disable();
  lapic_timer_suspend_for_s3();

  /* Allocate extent table and bounce buffer BEFORE scanning PMM so no PMM
   * allocations/frees occur after hibernate_scan_pmm_extents(). */
  size_t est_extents = hibernate_scan_pmm_extents(NULL, 0, NULL);
  size_t ext_cap = est_extents + 16;
  size_t ext_bytes = ext_cap * sizeof(struct hibernate_extent);
  size_t ext_alloc_pages =
      (ext_bytes + HIBERNATE_PAGE_SIZE - 1) / HIBERNATE_PAGE_SIZE;
  if (ext_alloc_pages == 0)
    ext_alloc_pages = 1;

  void *ext_phys = pmm_alloc_pages(ext_alloc_pages);
  void *bounce_phys = pmm_alloc_pages(HIBERNATE_IO_CHUNK_PAGES);
  if (!ext_phys || !bounce_phys) {
    if (ext_phys)
      pmm_free_pages(ext_phys, ext_alloc_pages);
    if (bounce_phys)
      pmm_free_pages(bounce_phys, HIBERNATE_IO_CHUNK_PAGES);
    lapic_timer_resume_from_s3(false);
    hal_irq_enable();
    (void)dm_resume_devices();
    sched_power_thaw_current();
    cpu_release_aps();
    return -12;
  }

  s4_active_target = dev;
  s4_extents_phys = ext_phys;
  s4_extents_alloc_pages = ext_alloc_pages;
  s4_bounce_phys = bounce_phys;

  uint64_t hhdm = pmm_get_hhdm_offset();
  struct hibernate_extent *extents =
      (struct hibernate_extent *)((uint64_t)ext_phys + hhdm);
  void *bounce_virt = (void *)((uint64_t)bounce_phys + hhdm);

  uint64_t total_pages = 0;
  size_t extent_count = hibernate_scan_pmm_extents(extents, ext_cap, &total_pages);
  int fail_rc = -12;
  if (extent_count == 0 || extent_count > ext_cap)
    goto fail_resume;

  uint64_t extent_table_bytes =
      (uint64_t)extent_count * sizeof(struct hibernate_extent);
  uint64_t extent_table_sectors = (extent_table_bytes + ssz - 1) / ssz;
  uint32_t sectors_per_page = HIBERNATE_PAGE_SIZE / ssz;
  uint64_t data_sectors = total_pages * sectors_per_page;
  uint64_t image_sector = hibernate_image_start_page(dev) * sectors_per_page;
  uint64_t total_sectors_needed =
      image_sector + extent_table_sectors + data_sectors;

  if (total_sectors_needed > dev->total_sectors ||
      total_pages > hibernate_ram_limit_pages()) {
    kprintf("[S4] Refusing hibernate: %llu MiB in use do not fit on %s.\n",
            (unsigned long long)(total_pages / 256), dev->name);
    fail_rc = -28;
    goto fail_resume;
  }

  uint64_t cur_sector = image_sector + extent_table_sectors;
  for (size_t i = 0; i < extent_count; i++) {
    extents[i].disk_sector = cur_sector;
    cur_sector += extents[i].page_count * sectors_per_page;
  }

  /* Write extent table and page payload, accumulating data CRC32. */
  uint32_t data_crc = 0xFFFFFFFFu;
  data_crc = hibernate_crc32_update(data_crc, extents, extent_table_bytes);
  if (hibernate_write_bytes(dev, image_sector, extents, extent_table_bytes, ssz) != 0) {
    fail_rc = -5;
    goto fail_resume;
  }

  for (size_t i = 0; i < extent_count; i++) {
    uint64_t remaining = extents[i].page_count;
    uint64_t phys = extents[i].phys_addr;
    uint64_t lba = extents[i].disk_sector;

    while (remaining > 0) {
      uint64_t chunk =
          remaining > HIBERNATE_IO_CHUNK_PAGES ? HIBERNATE_IO_CHUNK_PAGES
                                               : remaining;
      const void *src = (const void *)(phys + hhdm);
      size_t chunk_bytes = (size_t)(chunk * HIBERNATE_PAGE_SIZE);
      memcpy(bounce_virt, src, chunk_bytes);
      data_crc = hibernate_crc32_update(data_crc, bounce_virt, chunk_bytes);

      if (dev->write_sectors(dev, lba, (uint32_t)(chunk * sectors_per_page),
                             bounce_virt) != 0) {
        fail_rc = -5;
        goto fail_resume;
      }

      phys += chunk * HIBERNATE_PAGE_SIZE;
      lba += chunk * sectors_per_page;
      remaining -= chunk;
    }
  }

  struct hibernate_header hdr;
  memset(&hdr, 0, sizeof(hdr));
  hdr.extent_count = (uint32_t)extent_count;
  hdr.total_pages = total_pages;
  hdr.extent_table_sector = image_sector;
  hdr.extent_table_sectors = extent_table_sectors;
  hdr.data_crc32 = ~data_crc;
  hibernate_capture_cpu_state(&hdr.cpu, resume_rsp, resume_rip);

  if (hibernate_write_header(dev, &hdr) != 0) {
    (void)hibernate_invalidate_header(dev);
    fail_rc = -5;
    goto fail_resume;
  }

  (void)block_flush(dev);
  nvme_s4_post_snapshot_quiesce();

  if (hibernate_mode_is_platform()) {
    (void)acpi_enter_s4();
  } else {
    kprintf("%s", ("[S4] Image written; powering off (S5).\n"));
    acpi_poweroff();
  }

  /* Only reached if SLP_EN failed without powering off. */
  (void)hibernate_invalidate_header(dev);
  fail_rc = -5;

fail_resume:
  s4_active_target = NULL;
  s4_extents_phys = NULL;
  s4_extents_alloc_pages = 0;
  s4_bounce_phys = NULL;
  lapic_timer_resume_from_s3(false);
  hal_irq_enable();
  (void)dm_resume_devices();
  cpu_release_aps();
  sched_power_thaw_current();
  pmm_free_pages(bounce_phys, HIBERNATE_IO_CHUNK_PAGES);
  pmm_free_pages(ext_phys, ext_alloc_pages);
  return fail_rc;
}

int power_s4_resume(void) {
  power_s3_restore_bsp_early();
  pmm_rebuild_free_lists_from_bitmap();
  hal_irq_enable();
  cpu_resume_aps();
  sched_resume_from_s3();

  int result = dm_resume_devices();
  if (s4_active_target) {
    (void)hibernate_invalidate_header(s4_active_target);
    s4_active_target = NULL;
  }
  if (s4_bounce_phys) {
    pmm_free_pages(s4_bounce_phys, HIBERNATE_IO_CHUNK_PAGES);
    s4_bounce_phys = NULL;
  }
  if (s4_extents_phys) {
    pmm_free_pages(s4_extents_phys, s4_extents_alloc_pages);
    s4_extents_phys = NULL;
    s4_extents_alloc_pages = 0;
  }
  sched_power_thaw_current();
  console_clear();
  return result;
}

int power_s4_enter(void) { return power_s4_enter_arch(); }

_Static_assert(sizeof(struct hibernate_ops_page) == 4096,
               "hibernate_ops_page must be 4096 bytes");
