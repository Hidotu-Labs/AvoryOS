#include "hibernate_internal.h"

typedef void (*hibernate_trampoline_fn)(uint64_t first_ops_phys,
                                        uint64_t unused, uint64_t hhdm,
                                        uint64_t saved_cr3, uint64_t saved_rsp,
                                        uint64_t saved_rip,
                                        uint64_t switch_stub);

static void *hibernate_alloc_disjoint_pages(size_t num_pages,
                                            const struct hibernate_extent *ext,
                                            size_t ext_count);

static bool hibernate_cmdline_has_flag(const char *flag) {
  if (!kernel_boot_cmdline || !flag)
    return false;
  size_t flen = strlen(flag);
  const char *p = kernel_boot_cmdline;
  while (*p) {
    while (*p == ' ' || *p == '\t')
      p++;
    if (!*p)
      break;
    const char *start = p;
    while (*p && *p != ' ' && *p != '\t')
      p++;
    if ((size_t)(p - start) == flen && strncmp(start, flag, flen) == 0)
      return true;
  }
  return false;
}

static bool hibernate_phys_in_extents(uint64_t phys,
                                      const struct hibernate_extent *extents,
                                      size_t extent_count) {
  size_t lo = 0;
  size_t hi = extent_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    uint64_t start = extents[mid].phys_addr;
    uint64_t end = start + extents[mid].page_count * HIBERNATE_PAGE_SIZE;
    if (phys < start) {
      hi = mid;
    } else if (phys >= end) {
      lo = mid + 1;
    } else {
      return true;
    }
  }
  return false;
}

struct hibernate_ops_list {
  uint64_t head_phys;
  uint64_t tail_phys;
  struct hibernate_ops_page *tail_virt;
  uint64_t hhdm;
  const struct hibernate_extent *extents;
  size_t extent_count;
};

static bool hibernate_emit_op(struct hibernate_ops_list *list, uint64_t src_phys,
                              uint64_t dst_phys) {
  if (!list->tail_virt || list->tail_virt->count >= HIBERNATE_OPS_PER_PAGE) {
    void *page_phys =
        hibernate_alloc_disjoint_pages(1, list->extents, list->extent_count);
    if (!page_phys)
      return false;

    struct hibernate_ops_page *page_virt =
        (struct hibernate_ops_page *)((uint64_t)page_phys + list->hhdm);
    page_virt->count = 0;
    page_virt->pad = 0;
    page_virt->next_phys = 0;

    if (list->tail_virt)
      list->tail_virt->next_phys = (uint64_t)page_phys;
    else
      list->head_phys = (uint64_t)page_phys;

    list->tail_phys = (uint64_t)page_phys;
    list->tail_virt = page_virt;
  }

  uint32_t idx = list->tail_virt->count++;
  list->tail_virt->entries[idx].src_phys = src_phys;
  list->tail_virt->entries[idx].dst_phys = dst_phys;
  return true;
}

static void hibernate_free_ops_list(uint64_t head_phys, uint64_t hhdm) {
  uint64_t cur = head_phys;
  while (cur) {
    struct hibernate_ops_page *p = (struct hibernate_ops_page *)(cur + hhdm);
    uint64_t next = p->next_phys;
    pmm_free_page((void *)cur);
    cur = next;
  }
}
/* Allocate `num_pages` contiguous physical pages that do not overlap any
 * destination page in `extents`. Holds colliding allocations temporarily
 * and releases them once a disjoint block is found. */
static void *hibernate_alloc_disjoint_pages(size_t num_pages,
                                            const struct hibernate_extent *ext,
                                            size_t ext_count) {
  void *held[64];
  size_t held_count = 0;
  void *found = NULL;

  for (int attempt = 0; attempt < 256; attempt++) {
    void *cand = pmm_alloc_pages(num_pages);
    if (!cand)
      break;

    bool overlaps = false;
    for (size_t p = 0; p < num_pages; p++) {
      uint64_t pa = (uint64_t)cand + p * HIBERNATE_PAGE_SIZE;
      if (hibernate_phys_in_extents(pa, ext, ext_count)) {
        overlaps = true;
        break;
      }
    }

    if (!overlaps) {
      found = cand;
      break;
    }

    if (held_count < 64) {
      held[held_count++] = cand;
    } else {
      pmm_free_pages(cand, num_pages);
      break;
    }
  }

  for (size_t i = 0; i < held_count; i++)
    pmm_free_pages(held[i], num_pages);

  return found;
}

struct hibernate_src_slot {
  uint64_t phys;
  uint32_t idx;
  uint32_t used;
};

static uint64_t hibernate_hash_u64(uint64_t x) {
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  x ^= x >> 33;
  return x;
}

static int64_t hibernate_src_lookup(const struct hibernate_src_slot *ht,
                                    size_t ht_mask, uint64_t phys) {
  size_t pos = (size_t)hibernate_hash_u64(phys) & ht_mask;
  while (ht[pos].used) {
    if (ht[pos].phys == phys)
      return (int64_t)ht[pos].idx;
    pos = (pos + 1) & ht_mask;
  }
  return -1;
}

static int hibernate_read_bytes(struct block_device *dev, uint64_t start_sector,
                                void *buf, size_t bytes, uint32_t sector_size) {
  uint8_t *p = (uint8_t *)buf;
  uint64_t full_sectors = bytes / sector_size;
  size_t rem = bytes % sector_size;

  if (full_sectors > 0) {
    if (dev->read_sectors(dev, start_sector, (uint32_t)full_sectors, p) != 0)
      return -5;
    p += full_sectors * sector_size;
    start_sector += full_sectors;
  }

  if (rem > 0) {
    uint8_t tail[HIBERNATE_MAX_SECTOR_SIZE];
    if (dev->read_sectors(dev, start_sector, 1, tail) != 0)
      return -5;
    memcpy(p, tail, rem);
  }
  return 0;
}

void power_s4_try_resume(void) {
  struct block_device *dev = hibernate_find_target();
  if (!dev || !dev->read_sectors)
    return;

  uint32_t ssz = dev->sector_size ? dev->sector_size : BLOCK_SECTOR_SIZE;
  if (ssz < sizeof(struct hibernate_header) || ssz > HIBERNATE_MAX_SECTOR_SIZE ||
      (HIBERNATE_PAGE_SIZE % ssz) != 0)
    return;

  struct hibernate_header hdr;
  if (hibernate_read_header(dev, &hdr) != 0)
    return;
  if (!hibernate_header_valid(&hdr, dev->total_sectors, ssz))
    return;

  /* An image is used once. If this resume fails, the system boots normally and
   * changes the disks, and replaying the old memory over them later would
   * corrupt the filesystems. */
  if (hibernate_invalidate_header(dev) != 0)
    return;
  if (hibernate_cmdline_has_flag("noresume")) {
    kprintf("%s", ("[S4] 'noresume' set; hibernation image discarded.\n"));
    return;
  }

  kprintf("%s", ("[S4] Valid hibernation image detected; loading...\n"));

  uint64_t hhdm = pmm_get_hhdm_offset();
  uint32_t sectors_per_page = HIBERNATE_PAGE_SIZE / ssz;

  size_t ext_bytes = (size_t)hdr.extent_count * sizeof(struct hibernate_extent);
  size_t ext_alloc_pages =
      (ext_bytes + HIBERNATE_PAGE_SIZE - 1) / HIBERNATE_PAGE_SIZE;
  void *ext_phys = pmm_alloc_pages(ext_alloc_pages);
  if (!ext_phys)
    return;
  struct hibernate_extent *extents =
      (struct hibernate_extent *)((uint64_t)ext_phys + hhdm);

  if (hibernate_read_bytes(dev, hdr.extent_table_sector, extents, ext_bytes,
                           ssz) != 0) {
    kprintf("%s", ("[S4] Failed to read extent table.\n"));
    pmm_free_pages(ext_phys, ext_alloc_pages);
    return;
  }

  size_t n = (size_t)hdr.total_pages;
  size_t src_arr_pages =
      (n * sizeof(uint64_t) + HIBERNATE_PAGE_SIZE - 1) / HIBERNATE_PAGE_SIZE;
  size_t dst_arr_pages = src_arr_pages;
  void *src_arr_phys = pmm_alloc_pages(src_arr_pages);
  void *dst_arr_phys = pmm_alloc_pages(dst_arr_pages);
  if (!src_arr_phys || !dst_arr_phys) {
    if (src_arr_phys)
      pmm_free_pages(src_arr_phys, src_arr_pages);
    if (dst_arr_phys)
      pmm_free_pages(dst_arr_phys, dst_arr_pages);
    pmm_free_pages(ext_phys, ext_alloc_pages);
    return;
  }

  uint64_t *src_pages = (uint64_t *)((uint64_t)src_arr_phys + hhdm);
  uint64_t *dst_pages = (uint64_t *)((uint64_t)dst_arr_phys + hhdm);

  uint32_t data_crc = 0xFFFFFFFFu;
  data_crc = hibernate_crc32_update(data_crc, extents, ext_bytes);

  size_t loaded = 0;
  bool read_ok = true;
  for (uint32_t i = 0; i < hdr.extent_count && read_ok; i++) {
    uint64_t phys = extents[i].phys_addr;
    uint64_t lba = extents[i].disk_sector;
    for (uint64_t p = 0; p < extents[i].page_count; p++) {
      if (loaded >= n) {
        read_ok = false;
        break;
      }
      void *tmp_phys = pmm_alloc_page();
      if (!tmp_phys) {
        read_ok = false;
        break;
      }
      void *tmp_virt = (void *)((uint64_t)tmp_phys + hhdm);
      if (dev->read_sectors(dev, lba, sectors_per_page, tmp_virt) != 0) {
        pmm_free_page(tmp_phys);
        read_ok = false;
        break;
      }
      data_crc =
          hibernate_crc32_update(data_crc, tmp_virt, HIBERNATE_PAGE_SIZE);
      src_pages[loaded] = (uint64_t)tmp_phys;
      dst_pages[loaded] = phys;
      loaded++;
      phys += HIBERNATE_PAGE_SIZE;
      lba += sectors_per_page;
    }
  }

  if (!read_ok || loaded != n || (~data_crc) != hdr.data_crc32) {
    if (!read_ok)
      kprintf("%s", ("[S4] Image read failed; aborting resume.\n"));
    else if (loaded != n)
      kprintf("%s", ("[S4] Image page count mismatch; aborting resume.\n"));
    else
      kprintf("%s", ("[S4] Image CRC32 verification failed; aborting resume.\n"));
    for (size_t i = 0; i < loaded; i++)
      pmm_free_page((void *)src_pages[i]);
    pmm_free_pages(dst_arr_phys, dst_arr_pages);
    pmm_free_pages(src_arr_phys, src_arr_pages);
    pmm_free_pages(ext_phys, ext_alloc_pages);
    return;
  }

  /* Build conflict-free relocation plan in disjoint 1-page blocks. */
  size_t ht_cap = 16;
  while (ht_cap < n * 2)
    ht_cap <<= 1;
  size_t ht_pages = (ht_cap * sizeof(struct hibernate_src_slot) +
                     HIBERNATE_PAGE_SIZE - 1) /
                    HIBERNATE_PAGE_SIZE;
  size_t state_pages = (n + HIBERNATE_PAGE_SIZE - 1) / HIBERNATE_PAGE_SIZE;
  size_t chain_pages =
      (n * sizeof(uint32_t) + HIBERNATE_PAGE_SIZE - 1) / HIBERNATE_PAGE_SIZE;

  void *ht_phys = pmm_alloc_pages(ht_pages);
  void *state_phys = pmm_alloc_pages(state_pages);
  void *chain_phys = pmm_alloc_pages(chain_pages);
  void *scratch_phys =
      hibernate_alloc_disjoint_pages(1, extents, hdr.extent_count);
  void *tramp_phys =
      hibernate_alloc_disjoint_pages(1, extents, hdr.extent_count);

  if (!ht_phys || !state_phys || !chain_phys || !scratch_phys || !tramp_phys) {
    kprintf("%s", ("[S4] Failed to allocate relocation buffers; aborting resume.\n"));
    if (ht_phys)
      pmm_free_pages(ht_phys, ht_pages);
    if (state_phys)
      pmm_free_pages(state_phys, state_pages);
    if (chain_phys)
      pmm_free_pages(chain_phys, chain_pages);
    if (scratch_phys)
      pmm_free_page(scratch_phys);
    if (tramp_phys)
      pmm_free_page(tramp_phys);
    for (size_t i = 0; i < loaded; i++)
      pmm_free_page((void *)src_pages[i]);
    pmm_free_pages(dst_arr_phys, dst_arr_pages);
    pmm_free_pages(src_arr_phys, src_arr_pages);
    pmm_free_pages(ext_phys, ext_alloc_pages);
    return;
  }

  struct hibernate_src_slot *ht =
      (struct hibernate_src_slot *)((uint64_t)ht_phys + hhdm);
  memset(ht, 0, ht_cap * sizeof(*ht));
  size_t ht_mask = ht_cap - 1;
  for (size_t i = 0; i < n; i++) {
    size_t pos = (size_t)hibernate_hash_u64(src_pages[i]) & ht_mask;
    while (ht[pos].used)
      pos = (pos + 1) & ht_mask;
    ht[pos].phys = src_pages[i];
    ht[pos].idx = (uint32_t)i;
    ht[pos].used = 1;
  }

  uint8_t *state = (uint8_t *)((uint64_t)state_phys + hhdm);
  memset(state, 0, n);
  uint32_t *chain = (uint32_t *)((uint64_t)chain_phys + hhdm);

  struct hibernate_ops_list ops_list = {
      .head_phys = 0,
      .tail_phys = 0,
      .tail_virt = NULL,
      .hhdm = hhdm,
      .extents = extents,
      .extent_count = hdr.extent_count,
  };
  bool ops_ok = true;

  for (size_t i = 0; i < n && ops_ok; i++) {
    if (state[i] != 0)
      continue;
    if (src_pages[i] == dst_pages[i]) {
      state[i] = 2;
      continue;
    }

    size_t chain_len = 0;
    uint32_t cur = (uint32_t)i;
    bool is_cycle = false;
    size_t cycle_start = 0;
    for (;;) {
      state[cur] = 1;
      chain[chain_len++] = cur;
      int64_t next = hibernate_src_lookup(ht, ht_mask, dst_pages[cur]);
      if (next < 0 || state[next] == 2)
        break;
      if (state[next] == 1) {
        is_cycle = true;
        for (size_t c = 0; c < chain_len; c++) {
          if (chain[c] == (uint32_t)next) {
            cycle_start = c;
            break;
          }
        }
        break;
      }
      cur = (uint32_t)next;
    }

    if (!is_cycle) {
      for (size_t k = chain_len; k > 0 && ops_ok; k--) {
        uint32_t idx = chain[k - 1];
        ops_ok = hibernate_emit_op(&ops_list, src_pages[idx], dst_pages[idx]);
        state[idx] = 2;
      }
    } else {
      /* chain[cycle_start .. chain_len-1] is a cycle; chain[0 .. cycle_start-1]
       * (if cycle_start > 0) is a tail leading into chain[cycle_start]. Break
       * the cycle first so src[chain[cycle_start]] is free before the tail
       * writes to dst[chain[cycle_start - 1]] == src[chain[cycle_start]]. */
      uint32_t cyc_head = chain[cycle_start];
      ops_ok = hibernate_emit_op(&ops_list, src_pages[cyc_head],
                                 (uint64_t)scratch_phys);
      for (size_t k = chain_len; k > cycle_start + 1 && ops_ok; k--) {
        uint32_t idx = chain[k - 1];
        ops_ok = hibernate_emit_op(&ops_list, src_pages[idx], dst_pages[idx]);
      }
      if (ops_ok) {
        ops_ok = hibernate_emit_op(&ops_list, (uint64_t)scratch_phys,
                                   dst_pages[cyc_head]);
      }
      for (size_t k = cycle_start; k > 0 && ops_ok; k--) {
        uint32_t idx = chain[k - 1];
        ops_ok = hibernate_emit_op(&ops_list, src_pages[idx], dst_pages[idx]);
      }
      for (size_t k = 0; k < chain_len; k++)
        state[chain[k]] = 2;
    }
  }

  if (!ops_ok) {
    kprintf("%s", ("[S4] Failed to allocate ops page; aborting resume.\n"));
    hibernate_free_ops_list(ops_list.head_phys, hhdm);
    pmm_free_pages(ht_phys, ht_pages);
    pmm_free_pages(state_phys, state_pages);
    pmm_free_pages(chain_phys, chain_pages);
    pmm_free_page(scratch_phys);
    pmm_free_page(tramp_phys);
    for (size_t i = 0; i < loaded; i++)
      pmm_free_page((void *)src_pages[i]);
    pmm_free_pages(dst_arr_phys, dst_arr_pages);
    pmm_free_pages(src_arr_phys, src_arr_pages);
    pmm_free_pages(ext_phys, ext_alloc_pages);
    return;
  }

  /* Build a 6-page disjoint temporary PML4 so the copy loop cannot overwrite
   * its own active page tables while copying destination pages. */
  void *pml4_tmp_phys =
      hibernate_alloc_disjoint_pages(1, extents, hdr.extent_count);
  void *pdpt_lo_phys =
      hibernate_alloc_disjoint_pages(1, extents, hdr.extent_count);
  void *pdpt_hhdm_phys =
      hibernate_alloc_disjoint_pages(1, extents, hdr.extent_count);
  void *pdpt_hi_phys =
      hibernate_alloc_disjoint_pages(1, extents, hdr.extent_count);
  void *pd_hi_phys =
      hibernate_alloc_disjoint_pages(1, extents, hdr.extent_count);
  void *pt_hi_phys =
      hibernate_alloc_disjoint_pages(1, extents, hdr.extent_count);

  if (!pml4_tmp_phys || !pdpt_lo_phys || !pdpt_hhdm_phys || !pdpt_hi_phys ||
      !pd_hi_phys || !pt_hi_phys) {
    kprintf("%s", ("[S4] Failed to allocate disjoint page tables; aborting resume.\n"));
    return;
  }

  uint64_t stub_va = (uint64_t)hibernate_switch_ctx_stub;
  uint64_t stub_page_va = stub_va & ~0xFFFULL;
  uint64_t stub_page_pa =
      vmm_virt_to_phys(vmm_get_active_pml4(), stub_page_va);
  if (!stub_page_pa) {
    kprintf("%s", ("[S4] Failed to resolve switch stub physical address.\n"));
    return;
  }

  uint64_t *pml4_tmp = (uint64_t *)((uint64_t)pml4_tmp_phys + hhdm);
  uint64_t *pdpt_lo = (uint64_t *)((uint64_t)pdpt_lo_phys + hhdm);
  uint64_t *pdpt_hhdm = (uint64_t *)((uint64_t)pdpt_hhdm_phys + hhdm);
  uint64_t *pdpt_hi = (uint64_t *)((uint64_t)pdpt_hi_phys + hhdm);
  uint64_t *pd_hi = (uint64_t *)((uint64_t)pd_hi_phys + hhdm);
  uint64_t *pt_hi = (uint64_t *)((uint64_t)pt_hi_phys + hhdm);

  memset(pml4_tmp, 0, HIBERNATE_PAGE_SIZE);
  memset(pdpt_hi, 0, HIBERNATE_PAGE_SIZE);
  memset(pd_hi, 0, HIBERNATE_PAGE_SIZE);
  memset(pt_hi, 0, HIBERNATE_PAGE_SIZE);

  for (uint64_t i = 0; i < 512; i++) {
    uint64_t entry =
        (i << 30) | PAGE_FLAG_PRESENT | PAGE_FLAG_RW | PAGE_FLAG_PS;
    pdpt_lo[i] = entry;
    pdpt_hhdm[i] = entry;
  }

  pml4_tmp[0] = (uint64_t)pdpt_lo_phys | PAGE_FLAG_PRESENT | PAGE_FLAG_RW;
  pml4_tmp[(hhdm >> 39) & 0x1FF] =
      (uint64_t)pdpt_hhdm_phys | PAGE_FLAG_PRESENT | PAGE_FLAG_RW;

  uint64_t pml4_idx = (stub_page_va >> 39) & 0x1FF;
  uint64_t pdpt_idx = (stub_page_va >> 30) & 0x1FF;
  uint64_t pd_idx = (stub_page_va >> 21) & 0x1FF;
  uint64_t pt_idx = (stub_page_va >> 12) & 0x1FF;

  pml4_tmp[pml4_idx] = (uint64_t)pdpt_hi_phys | PAGE_FLAG_PRESENT | PAGE_FLAG_RW;
  pdpt_hi[pdpt_idx] = (uint64_t)pd_hi_phys | PAGE_FLAG_PRESENT | PAGE_FLAG_RW;
  pd_hi[pd_idx] = (uint64_t)pt_hi_phys | PAGE_FLAG_PRESENT | PAGE_FLAG_RW;
  pt_hi[pt_idx] = (stub_page_pa & PAGE_MASK) | PAGE_FLAG_PRESENT | PAGE_FLAG_RW;

  /* Copy trampoline machine code to the disjoint page and identity-map it
   * in the active PML4 so the call into tramp_phys can switch CR3 to
   * pml4_tmp_phys safely. */
  size_t tramp_size = (size_t)(hibernate_reloc_trampoline_end -
                               hibernate_reloc_trampoline_start);
  memcpy((void *)((uint64_t)tramp_phys + hhdm),
         hibernate_reloc_trampoline_start, tramp_size);
  (void)vmm_map_page(vmm_get_active_pml4(), (uint64_t)tramp_phys,
                     (uint64_t)tramp_phys, PAGE_FLAG_PRESENT | PAGE_FLAG_RW);

  kprintf("%s", ("[S4] Quiescing APs, relocating memory, and jumping to saved context...\n"));
  if (!cpu_quiesce_aps(HIBERNATE_AP_TIMEOUT_MS)) {
    kprintf("%s", ("[S4] Failed to quiesce APs; aborting resume.\n"));
    return;
  }
  hal_irq_disable();
  /* The image replaces the memory that the hypervisor writes to. */
  lapic_pv_eoi_stop();
  hibernate_trampoline_fn tramp =
      (hibernate_trampoline_fn)(uint64_t)tramp_phys;
  tramp(ops_list.head_phys, (uint64_t)pml4_tmp_phys, hhdm, hdr.cpu.cr3,
        hdr.cpu.rsp, hdr.cpu.rip, (uint64_t)hibernate_switch_ctx_stub);
}
