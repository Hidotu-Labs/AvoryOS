#include "procfs_global_internal.h"

uint32_t procfs_vmstat_read(vfs_node_t *node, uint32_t offset,
                                   uint32_t size, uint8_t *buffer) {
  char buf[512];
  struct vfs_pc_stats s;
  vfs_pc_stats_read(&s);
  struct zram_stats z;
  zram_get_stats(&z);
  uint64_t file_sweeps, file_unmapped;
  vmm_file_reclaim_stats(&file_sweeps, &file_unmapped);
  int len = snprintf(buf, sizeof(buf),
      "file_unmap_sweeps %llu\n"
      "file_unmapped_pages %llu\n"
      "kswapd_passes %llu\n"
      "kswapd_reclaimed_pages %llu\n"
      "idle_trim_reclaimed_pages %llu\n"
      "writeback_nodes %llu\n"
      "writeback_pages %llu\n"
      "pswpin %llu\n"
      "pswpout %llu\n",
      (unsigned long long)file_sweeps, (unsigned long long)file_unmapped,
      (unsigned long long)s.kswapd_passes,
      (unsigned long long)s.kswapd_reclaimed,
      (unsigned long long)s.idle_reclaimed,
      (unsigned long long)s.writeback_nodes,
      (unsigned long long)s.writeback_pages,
      (unsigned long long)z.swapins, (unsigned long long)z.swapouts);

  node->length = (uint32_t)len;
  if (offset >= (uint32_t)len)
    return 0;
  if (offset + size > (uint32_t)len)
    size = (uint32_t)len - offset;
  memcpy(buffer, buf + offset, size);
  return size;
}

uint32_t procfs_meminfo_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer) {
  char buf[1280];

  uint64_t total_kb = pmm_get_usable_memory() / 1024;
  uint64_t free_kb  = (uint64_t)pmm_get_free_pages() * 4096 / 1024;

  extern uint64_t shm_total_pages(void) __attribute__((weak));
  extern uint64_t tmpfs_total_pages(void) __attribute__((weak));
  uint64_t shm_pages = shm_total_pages ? shm_total_pages() : 0;
  uint64_t tmpfs_pages = tmpfs_total_pages ? tmpfs_total_pages() : 0;
  uint64_t shmem_kb = (shm_pages + tmpfs_pages) * 4;

  uint64_t file_cached_kb = (uint64_t)vfs_cache_page_count() * 4096 / 1024;
  uint64_t cached_kb = file_cached_kb + shmem_kb;

  extern uint32_t global_thread_count;
  extern size_t kstack_cache_total_cached(void) __attribute__((weak));
  uint64_t kstack_kb = (uint64_t)global_thread_count * 16;
  if (kstack_cache_total_cached)
    kstack_kb += (uint64_t)kstack_cache_total_cached() * 16;

  extern uint64_t slab_total_pages(void) __attribute__((weak));
  extern uint64_t slab_reclaimable_pages(void) __attribute__((weak));
  extern uint64_t heap_big_total_pages(void) __attribute__((weak));
  static uint64_t meminfo_slow_ms;
  static uint64_t cached_slab_pages, cached_sreclaim_pages;
  static uint64_t cached_big_pages, cached_pt_pages, cached_huge_pages;
  uint64_t now_ms = lapic_timer_get_ms();
  if (!meminfo_slow_ms || now_ms - meminfo_slow_ms >= 500) {
    cached_slab_pages = slab_total_pages ? slab_total_pages() : 0;
    cached_sreclaim_pages =
        slab_reclaimable_pages ? slab_reclaimable_pages() : 0;
    cached_big_pages = heap_big_total_pages ? heap_big_total_pages() : 0;
    uint64_t hp = 0;
    cached_pt_pages = vmm_count_user_pt_pages(&hp);
    cached_huge_pages = hp;
    meminfo_slow_ms = now_ms ? now_ms : 1;
  }
  uint64_t slab_kb = cached_slab_pages * 4;
  uint64_t sreclaimable_kb = cached_sreclaim_pages * 4;
  uint64_t sunreclaim_kb = (slab_kb >= sreclaimable_kb) ? (slab_kb - sreclaimable_kb) : 0;

  extern size_t ext2_buffer_cache_total_kb(void) __attribute__((weak));
  uint64_t buffers_kb = ext2_buffer_cache_total_kb ? (uint64_t)ext2_buffer_cache_total_kb() : 0;

  uint64_t available_kb = free_kb + file_cached_kb + sreclaimable_kb + buffers_kb;
  if (available_kb > total_kb)
    available_kb = total_kb;

  /* AnonPages counts only frames the fault, CoW, copy and swap-in paths tagged
   * with pmm_mark_anon(). The kernel does not track LRU state, so all anonymous
   * and shmem memory counts as active: systemd-logind compares Active(anon)
   * with the free swap and refuses to hibernate without the line. */
  uint64_t anon_kb = pmm_get_anon_pages() * 4;

  struct ksm_stats kst;
  ksm_get_stats(&kst);
  uint64_t ksm_shared_kb = kst.pages_shared * 4;
  uint64_t ksm_sharing_kb = (kst.pages_sharing + kst.zero_pages_merged) * 4;

  uint64_t big_alloc_kb = cached_big_pages * 4;

  extern uint64_t ascentdrm_live_gem_bytes __attribute__((weak));
  uint64_t drm_gem_kb =
      &ascentdrm_live_gem_bytes
          ? __atomic_load_n(&ascentdrm_live_gem_bytes, __ATOMIC_RELAXED) / 1024
          : 0;

  uint64_t huge_pages = cached_huge_pages;
  uint64_t pagetables_kb = cached_pt_pages * 4;

  extern uint64_t dma_total_pages(void) __attribute__((weak));
  uint64_t dma_alloc_kb = dma_total_pages ? dma_total_pages() * 4 : 0;

  uint64_t swap_total, swap_free;
  zram_swap_totals(&swap_total, &swap_free);
  int len = snprintf(buf, sizeof(buf),
      "MemTotal:       %llu kB\n"
      "MemFree:        %llu kB\n"
      "MemAvailable:   %llu kB\n"
      "Buffers:        %llu kB\n"
      "Cached:         %llu kB\n"
      "SwapCached:            0 kB\n"
      "Active(anon):   %llu kB\n"
      "Inactive(anon):        0 kB\n"
      "Unevictable:           0 kB\n"
      "Mlocked:               0 kB\n"
      "SwapTotal:      %llu kB\n"
      "SwapFree:       %llu kB\n"
      "Dirty:                 0 kB\n"
      "Writeback:             0 kB\n"
      "AnonPages:      %llu kB\n"
      "AnonHugePages:  %llu kB\n"
      "Shmem:          %llu kB\n"
      "KReclaimable:   %llu kB\n"
      "Slab:           %llu kB\n"
      "SReclaimable:   %llu kB\n"
      "SUnreclaim:     %llu kB\n"
      "BigAlloc:       %llu kB\n"
      "DrmGem:         %llu kB\n"
      "DmaAlloc:       %llu kB\n"
      "PageTables:     %llu kB\n"
      "KernelStack:    %llu kB\n"
      "KsmShared:      %llu kB\n"
      "KsmSharing:     %llu kB\n"
      "MemUsable:      %llu kB\n",
      (unsigned long long)total_kb,
      (unsigned long long)free_kb,
      (unsigned long long)available_kb,
      (unsigned long long)buffers_kb,
      (unsigned long long)cached_kb,
      (unsigned long long)(anon_kb + shmem_kb),
      (unsigned long long)(swap_total * 4),
      (unsigned long long)(swap_free * 4),
      (unsigned long long)anon_kb,
      (unsigned long long)(huge_pages * 2048),
      (unsigned long long)shmem_kb,
      (unsigned long long)sreclaimable_kb,
      (unsigned long long)slab_kb,
      (unsigned long long)sreclaimable_kb,
      (unsigned long long)sunreclaim_kb,
      (unsigned long long)big_alloc_kb,
      (unsigned long long)drm_gem_kb,
      (unsigned long long)dma_alloc_kb,
      (unsigned long long)pagetables_kb,
      (unsigned long long)kstack_kb,
      (unsigned long long)ksm_shared_kb,
      (unsigned long long)ksm_sharing_kb,
      (unsigned long long)total_kb);

  node->length = (uint32_t)len;
  if (offset >= (uint32_t)len)
    return 0;
  if (offset + size > (uint32_t)len)
    size = (uint32_t)len - offset;
  memcpy(buffer, buf + offset, size);
  return size;
}

uint32_t procfs_zram_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer) {
  struct zram_stats z; zram_get_stats(&z);
  char buf[768]; int len;
  if (!strcmp(node->name, "swaps")) {
    len = snprintf(buf, sizeof(buf), "Filename\t\t\tType\t\tSize\t\tUsed\t\tPriority\n");
    if (z.enabled) len += snprintf(buf + len, sizeof(buf) - len,
      "/dev/zram0\t\tpartition\t%llu\t\t%llu\t\t%d\n",
      (unsigned long long)(z.capacity_pages * 4), (unsigned long long)(z.stored_pages * 4),
      z.priority);
    char dname[32];
    uint64_t dtotal = 0, dused = 0;
    int dprio = 0;
    if (zram_get_disk_swap(dname, sizeof(dname), &dtotal, &dused, &dprio)) {
      len += snprintf(buf + len, sizeof(buf) - len,
        "/dev/%s\t\tpartition\t%llu\t\t%llu\t\t%d\n",
        dname, (unsigned long long)dtotal, (unsigned long long)dused, dprio);
    }
  } else {
    len = snprintf(buf, sizeof(buf),
      "enabled %u\ncapacity_pages %llu\nstored_pages %llu\ncompressed_bytes %llu\n"
      "memory_bytes %llu\nmemory_limit %llu\npeak_bytes %llu\nsame_pages %llu\n"
      "rejected_pages %llu\nallocation_failures %llu\nswapouts %llu\nswapins %llu\nscans %llu\npressure_yields %llu\n",
      z.enabled, (unsigned long long)z.capacity_pages, (unsigned long long)z.stored_pages,
      (unsigned long long)z.compressed_bytes, (unsigned long long)z.memory_bytes,
      (unsigned long long)z.memory_limit, (unsigned long long)z.peak_bytes,
      (unsigned long long)z.same_pages, (unsigned long long)z.rejected_pages,
      (unsigned long long)z.allocation_failures, (unsigned long long)z.swapouts,
      (unsigned long long)z.swapins, (unsigned long long)z.scans, (unsigned long long)z.pressure_yields);
  }
  if (offset >= (uint32_t)len) return 0;
  if (size > (uint32_t)len - offset) size = len - offset;
  memcpy(buffer, buf + offset, size); return size;
}

/* /proc/zoneinfo — memory zone watermarks and free-page counts. */
uint32_t procfs_zoneinfo_read(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer) {
  char buf[2048];
  int len = 0;
  uint32_t node_count = numa_node_count();

  for (uint32_t i = 0; i < node_count && len < (int)sizeof(buf) - 256; i++) {
    struct numa_node *n = numa_get_node(i);
    if (!n->online)
      continue;
    uint64_t free_pages = (uint64_t)buddy_zone_free_pages(&n->zone);
    uint64_t total_pages = n->usable_memory / 4096;
    if (total_pages == 0)
      total_pages = pmm_get_usable_memory() / 4096;

    len += snprintf(buf + len, sizeof(buf) - len,
        "Node %u, zone   Normal\n"
        "  pages free     %llu\n"
        "        min      0\n"
        "        low      0\n"
        "        high     0\n"
        "        spanned  %llu\n"
        "        present  %llu\n"
        "        managed  %llu\n",
        (unsigned)i,
        (unsigned long long)free_pages,
        (unsigned long long)total_pages,
        (unsigned long long)total_pages,
        (unsigned long long)total_pages);
  }

  if (len <= 0)
    return 0;

  node->length = (uint32_t)len;
  if (offset >= (uint32_t)len)
    return 0;
  if (offset + size > (uint32_t)len)
    size = (uint32_t)len - offset;
  memcpy(buffer, buf + offset, size);
  return size;
}

uint32_t procfs_numainfo_read(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer) {
  char buf[2048];
  int len = 0;
  uint32_t node_count = numa_node_count();

  len += snprintf(buf + len, sizeof(buf) - len,
                  "NUMA nodes: %u\nAvailable: %s\n\n",
                  node_count, numa_is_available() ? "yes" : "no (UMA fallback)");

  for (uint32_t i = 0; i < node_count && len < (int)sizeof(buf) - 256; i++) {
    struct numa_node *n = numa_get_node(i);
    if (!n->online)
      continue;
    uint64_t free_kb = (uint64_t)buddy_zone_free_pages(&n->zone) * 4;
    uint64_t total_kb = n->usable_memory / 1024;
    len += snprintf(buf + len, sizeof(buf) - len,
                    "Node %u MemTotal: %llu kB\n"
                    "Node %u MemFree:  %llu kB\n"
                    "Node %u CPUs:     %u\n"
                    "Node %u CPU Mask: 0x%llx\n",
                    i, (unsigned long long)total_kb,
                    i, (unsigned long long)free_kb,
                    i, (unsigned)n->cpu_count,
                    i, (unsigned long long)n->cpu_mask);
  }

  len += snprintf(buf + len, sizeof(buf) - len, "\nNode Distances:\nnode");
  for (uint32_t i = 0; i < node_count; i++)
    len += snprintf(buf + len, sizeof(buf) - len, " %3u", i);
  len += snprintf(buf + len, sizeof(buf) - len, "\n");

  for (uint32_t i = 0; i < node_count && len < (int)sizeof(buf) - 64; i++) {
    len += snprintf(buf + len, sizeof(buf) - len, "%3u: ", i);
    for (uint32_t j = 0; j < node_count; j++) {
      len += snprintf(buf + len, sizeof(buf) - len, " %3u", (unsigned)numa_distance(i, j));
    }
    len += snprintf(buf + len, sizeof(buf) - len, "\n");
  }

  node->length = (uint32_t)len;
  if (offset >= (uint32_t)len)
    return 0;
  if (offset + size > (uint32_t)len)
    size = (uint32_t)len - offset;
  memcpy(buffer, buf + offset, size);
  return size;
}

/* /proc/virglstats - per-ioctl cost of the virgl DRM ABI. A high gate_avg_us
 * means clients are queued behind each other's synchronous host commands. */
uint32_t procfs_virglstats_read(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer) {
  char buf[1536];
  int len = virtio_gpu_virgl_stats_format(buf, (int)sizeof(buf));
  node->length = (uint32_t)len;
  if (offset >= (uint32_t)len)
    return 0;
  if (offset + size > (uint32_t)len)
    size = (uint32_t)len - offset;
  memcpy(buffer, buf + offset, size);
  return size;
}

/* /proc/drmstalls - recent frame hitches and what the compositor was doing. */
uint32_t procfs_drmstalls_read(vfs_node_t *node, uint32_t offset,
                                      uint32_t size, uint8_t *buffer) {
  char buf[4096];
  int len = virtio_gpu_stall_format(buf, (int)sizeof(buf));
  node->length = (uint32_t)len;
  if (offset >= (uint32_t)len)
    return 0;
  if (offset + size > (uint32_t)len)
    size = (uint32_t)len - offset;
  memcpy(buffer, buf + offset, size);
  return size;
}

uint32_t procfs_drmstats_read(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer) {
  char buf[4096];
  struct drm_stats stats;
  struct virtio_gpu_stats gpu_stats;
  ascentdrm_stats_snapshot(&stats);
  virtio_gpu_get_stats(&gpu_stats);

  uint64_t average_cycles = stats.copy_batches
                                ? stats.copy_cycles / stats.copy_batches : 0;
  int len = snprintf(buf, sizeof(buf),
      "commits: %llu\n"
      "full_commits: %llu\n"
      "damage_commits: %llu\n"
      "direct_scanout_commits: %llu\n"
      "empty_commits: %llu\n"
      "copy_batches: %llu\n"
      "bytes_copied: %llu\n"
      "copy_cycles: %llu\n"
      "average_copy_cycles: %llu\n"
      "max_copy_cycles: %llu\n"
      "damage_clips: %llu\n"
      "bbox_bytes: %llu\n"
      "tsc_khz: %llu\n"
      "virtio_commands_submitted: %llu\n"
      "virtio_commands_completed: %llu\n"
      "virtio_present_batches: %llu\n"
      "virtio_frames_presented: %llu\n"
      "virtio_damage_pixels: %llu\n"
      "virtio_scanout_pixels: %llu\n"
      "virtio_compared_pixels: %llu\n"
      "virtio_unchanged_frames: %llu\n"
      "virtio_present_wait_ms: %llu\n"
      "virtio_max_present_wait_ms: %llu\n"
      "virtio_present_failures: %llu\n"
      "virtio_interrupt_mode: %llu\n"
      "virtio_interrupts: %llu\n"
      "virtio_msix_interrupts: %llu\n"
      "virtio_intx_interrupts: %llu\n"
      "virtio_control_interrupts: %llu\n"
      "virtio_cursor_interrupts: %llu\n"
      "virtio_config_interrupts: %llu\n"
      "virtio_watchdog_polls: %llu\n"
      "virtio_completions_per_interrupt_x1000: %llu\n"
      "virtio_async_submitted: %llu\n"
      "virtio_async_completed: %llu\n"
      "virtio_async_dropped: %llu\n"
      "virtio_cursor_commands: %llu\n"
      "virtio_cursor_completions: %llu\n"
      "virtio_cursor_moves: %llu\n"
      "virtio_cursor_updates: %llu\n"
      "virtio_cursor_hides: %llu\n"
      "virtio_cursor_coalesced: %llu\n"
      "virtio_cursor_failures: %llu\n"
      "virtio_cursor_max_in_flight: %llu\n"
      "virtio_cursor_runtime_ms: %llu\n"
      "virtio_frames_in_flight: %llu\n"
      "virtio_max_frames_in_flight: %llu\n"
      "virtio_config_events: %llu\n"
      "virtio_display_refreshes: %llu\n"
      "virtio_hotplug_events: %llu\n"
      "virtio_edid_reads: %llu\n"
      "virtio_edid_failures: %llu\n"
      "virtio_edid_modes: %llu\n",
      (unsigned long long)stats.commits,
      (unsigned long long)stats.full_commits,
      (unsigned long long)stats.damage_commits,
      (unsigned long long)stats.direct_scanout_commits,
      (unsigned long long)stats.empty_commits,
      (unsigned long long)stats.copy_batches,
      (unsigned long long)stats.bytes_copied,
      (unsigned long long)stats.copy_cycles,
      (unsigned long long)average_cycles,
      (unsigned long long)stats.max_copy_cycles,
      (unsigned long long)stats.damage_clips,
      (unsigned long long)stats.bbox_bytes,
      (unsigned long long)tsc_get_freq_khz(),
      (unsigned long long)gpu_stats.commands_submitted,
      (unsigned long long)gpu_stats.commands_completed,
      (unsigned long long)gpu_stats.present_batches,
      (unsigned long long)gpu_stats.frames_presented,
      (unsigned long long)gpu_stats.damage_pixels,
      (unsigned long long)gpu_stats.scanout_pixels,
      (unsigned long long)gpu_stats.compared_pixels,
      (unsigned long long)gpu_stats.unchanged_frames,
      (unsigned long long)gpu_stats.present_wait_ms,
      (unsigned long long)gpu_stats.max_present_wait_ms,
      (unsigned long long)gpu_stats.present_failures,
      (unsigned long long)gpu_stats.interrupt_mode,
      (unsigned long long)gpu_stats.interrupts,
      (unsigned long long)gpu_stats.msix_interrupts,
      (unsigned long long)gpu_stats.intx_interrupts,
      (unsigned long long)gpu_stats.control_interrupts,
      (unsigned long long)gpu_stats.cursor_interrupts,
      (unsigned long long)gpu_stats.config_interrupts,
      (unsigned long long)gpu_stats.watchdog_polls,
      (unsigned long long)(gpu_stats.interrupts ?
          gpu_stats.commands_completed * 1000ULL / gpu_stats.interrupts : 0),
      (unsigned long long)gpu_stats.async_submitted,
      (unsigned long long)gpu_stats.async_completed,
      (unsigned long long)gpu_stats.async_dropped,
      (unsigned long long)gpu_stats.cursor_commands,
      (unsigned long long)gpu_stats.cursor_completions,
      (unsigned long long)gpu_stats.cursor_moves,
      (unsigned long long)gpu_stats.cursor_updates,
      (unsigned long long)gpu_stats.cursor_hides,
      (unsigned long long)gpu_stats.cursor_coalesced,
      (unsigned long long)gpu_stats.cursor_failures,
      (unsigned long long)gpu_stats.cursor_max_in_flight,
      (unsigned long long)gpu_stats.cursor_runtime_ms,
      (unsigned long long)gpu_stats.frames_in_flight,
      (unsigned long long)gpu_stats.max_frames_in_flight,
      (unsigned long long)gpu_stats.config_events,
      (unsigned long long)gpu_stats.display_refreshes,
      (unsigned long long)gpu_stats.hotplug_events,
      (unsigned long long)gpu_stats.edid_reads,
      (unsigned long long)gpu_stats.edid_failures,
      (unsigned long long)gpu_stats.edid_modes);
  if (len > 0 && len < (int)sizeof(buf))
    len += snprintf(buf + len, sizeof(buf) - len,
      "virgl_presents: %llu\nvirgl_render_wait_ns: %llu\nvirgl_render_wait_max_ns: %llu\n"
      "virgl_selects: %llu\nvirgl_select_ns: %llu\nvirgl_select_max_ns: %llu\n"
      "virgl_flushes: %llu\nvirgl_flush_ns: %llu\nvirgl_flush_max_ns: %llu\n"
      "flip_events: %llu\nflip_latency_ns: %llu\nflip_latency_max_ns: %llu\n"
      "flip_vblank_wait_ns: %llu\nflip_interval_ns: %llu\nflip_interval_slow: %llu\n"
      "flip_busy: %llu\natomic_vblank_elapsed: %llu\n",
      (unsigned long long)gpu_stats.virgl_presents,
      (unsigned long long)gpu_stats.virgl_render_wait_ns,
      (unsigned long long)gpu_stats.virgl_render_wait_max_ns,
      (unsigned long long)gpu_stats.virgl_selects,
      (unsigned long long)gpu_stats.virgl_select_ns,
      (unsigned long long)gpu_stats.virgl_select_max_ns,
      (unsigned long long)gpu_stats.virgl_flushes,
      (unsigned long long)gpu_stats.virgl_flush_ns,
      (unsigned long long)gpu_stats.virgl_flush_max_ns,
      (unsigned long long)gpu_stats.flip_events,
      (unsigned long long)gpu_stats.flip_latency_ns,
      (unsigned long long)gpu_stats.flip_latency_max_ns,
      (unsigned long long)gpu_stats.flip_vblank_wait_ns,
      (unsigned long long)gpu_stats.flip_interval_ns,
      (unsigned long long)gpu_stats.flip_interval_slow,
      (unsigned long long)gpu_stats.flip_busy,
      (unsigned long long)gpu_stats.atomic_vblank_elapsed);
  if (len >= (int)sizeof(buf))
    len = (int)sizeof(buf) - 1;

  node->length = (uint32_t)len;
  if (offset >= (uint32_t)len)
    return 0;
  if (offset + size > (uint32_t)len)
    size = (uint32_t)len - offset;
  memcpy(buffer, buf + offset, size);
  return size;
}

/* /proc/tlb_stats - what TLB invalidation is costing the system.
 *
 * Compare handler_full_flushes against shootdowns: every single-page
 * invalidation currently makes every other core throw away all of its
 * non-global translations, so the second number is a per-page multiplier on
 * cache-miss cost elsewhere in the system. ack_wait_ns is time spent holding
 * the global vmm_lock's neighbour (shootdown_lock) while spinning for peers. */
uint32_t procfs_tlbstats_read(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer) {
  char buf[512];
  tlb_shootdown_stats_t s;
  tlb_shootdown_get_stats(&s);

  uint64_t avg_ns = s.shootdowns ? s.ack_wait_ns / s.shootdowns : 0;
  int len = snprintf(buf, sizeof(buf),
      "shootdowns: %llu\n"
      "ipis_sent: %llu\n"
      "broadcast_all: %llu\n"
      "handler_full_flushes: %llu\n"
      "ack_wait_ms: %llu\n"
      "average_ack_wait_us: %llu\n"
      "max_ack_wait_us: %llu\n",
      (unsigned long long)s.shootdowns,
      (unsigned long long)s.ipis_sent,
      (unsigned long long)s.broadcast_all,
      (unsigned long long)s.handler_full_flushes,
      (unsigned long long)(s.ack_wait_ns / 1000000ULL),
      (unsigned long long)(avg_ns / 1000ULL),
      (unsigned long long)(s.max_ack_wait_ns / 1000ULL));

  node->length = (uint32_t)len;
  if (offset >= (uint32_t)len)
    return 0;
  if (offset + size > (uint32_t)len)
    size = (uint32_t)len - offset;
  memcpy(buffer, buf + offset, size);
  return size;
}

uint32_t procfs_cpuinfo_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer) {  // 16KB is plenty for 64 cores
  char *buf = kmalloc_fallback(16384);
  if (!buf)
    return 0;

  uint32_t cpu_count = cpu_get_count();
  int pos = 0;
  uint64_t frequency_khz = tsc_get_freq_khz();

  for (uint32_t i = 0; i < cpu_count; i++) {
    uint32_t eax, ebx, ecx, edx;

    // Vendor ID
    __asm__ volatile("cpuid"
                     : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                     : "a"(0));
    char vendor[13];
    memcpy(vendor,     &ebx, 4);
    memcpy(vendor + 4, &edx, 4);
    memcpy(vendor + 8, &ecx, 4);
    vendor[12] = '\0';

    // Family, Model, Stepping
    __asm__ volatile("cpuid"
                     : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                     : "a"(1));
    uint32_t features_ecx = ecx;
    uint32_t features_edx = edx;
    uint32_t stepping = eax & 0xF;
    uint32_t model    = (eax >> 4) & 0xF;
    uint32_t family   = (eax >> 8) & 0xF;
    if (family == 0xF)
      family += (eax >> 20) & 0xFF;
    if (family == 0x6 || family == 0xF)
      model += ((eax >> 16) & 0xF) << 4;

    pos += snprintf(buf + pos, 16384 - pos,
        "processor       : %u\n"
        "vendor_id       : %s\n"
        "cpu family      : %u\n"
        "model           : %u\n"
        "stepping        : %u\n",
        i, vendor, family, model, stepping);

    // Brand string
    uint32_t brand_eax;
    __asm__ volatile("cpuid" : "=a"(brand_eax) : "a"(0x80000000));
    if (brand_eax >= 0x80000004) {
      char model_name[49];
      uint32_t *mptr = (uint32_t *)model_name;
      for (uint32_t j = 0; j < 3; j++) {
        __asm__ volatile("cpuid"
                         : "=a"(mptr[j * 4]), "=b"(mptr[j * 4 + 1]),
                           "=c"(mptr[j * 4 + 2]), "=d"(mptr[j * 4 + 3])
                         : "a"(0x80000002 + j));
      }
      model_name[48] = '\0';
      char *trimmed = model_name;
      while (*trimmed == ' ')
        trimmed++;
      pos += snprintf(buf + pos, 16384 - pos, "model name      : %s\n", trimmed);
    }

    /* Linux applications such as GoldSrc use this field as a fallback
     * when their userspace TSC timing sample cannot determine a rate. */
    uint64_t cpu_khz = cpufreq_get_khz(i);
    if (!cpu_khz)
      cpu_khz = frequency_khz;
    if (cpu_khz)
      pos += snprintf(buf + pos, 16384 - pos, "cpu MHz         : %llu.%03llu\n",
                      (unsigned long long)(cpu_khz / 1000),
                      (unsigned long long)(cpu_khz % 1000));

    uint32_t max_leaf;
    __asm__ volatile("cpuid" : "=a"(max_leaf) : "a"(0));
    uint32_t leaf7_ebx = 0, leaf7_ecx = 0;
    if (max_leaf >= 7) {
      uint32_t unused_a, unused_d;
      __asm__ volatile("cpuid"
                       : "=a"(unused_a), "=b"(leaf7_ebx), "=c"(leaf7_ecx), "=d"(unused_d)
                       : "a"(7), "c"(0));
    }

    uint32_t ext_max = 0, ext_ecx = 0, ext_edx = 0;
    __asm__ volatile("cpuid" : "=a"(ext_max) : "a"(0x80000000));
    if (ext_max >= 0x80000001) {
      uint32_t unused_a, unused_b;
      __asm__ volatile("cpuid"
                       : "=a"(unused_a), "=b"(unused_b), "=c"(ext_ecx), "=d"(ext_edx)
                       : "a"(0x80000001));
    }

    uint32_t leafd_1_eax = 0;
    if (max_leaf >= 0xD) {
      uint32_t unused_b, unused_c, unused_d;
      __asm__ volatile("cpuid"
                       : "=a"(leafd_1_eax), "=b"(unused_b), "=c"(unused_c), "=d"(unused_d)
                       : "a"(0xD), "c"(1));
    }

    pos += snprintf(buf + pos, 16384 - pos, "flags           :");
#define CPUINFO_FLAG(bits, bit, name)                                          \
    do {                                                                        \
      if ((bits) & (1U << (bit)))                                               \
        pos += snprintf(buf + pos, 16384 - pos, " " name);                     \
    } while (0)
    CPUINFO_FLAG(features_edx, 0, "fpu");
    CPUINFO_FLAG(features_edx, 4, "tsc");
    CPUINFO_FLAG(features_edx, 5, "msr");
    CPUINFO_FLAG(features_edx, 6, "pae");
    CPUINFO_FLAG(features_edx, 8, "cx8");
    CPUINFO_FLAG(features_edx, 9, "apic");
    CPUINFO_FLAG(features_edx, 11, "sep");
    CPUINFO_FLAG(features_edx, 15, "cmov");
    CPUINFO_FLAG(features_edx, 16, "pat");
    CPUINFO_FLAG(features_edx, 19, "clflush");
    CPUINFO_FLAG(features_edx, 23, "mmx");
    CPUINFO_FLAG(features_edx, 24, "fxsr");
    CPUINFO_FLAG(features_edx, 25, "sse");
    CPUINFO_FLAG(features_edx, 26, "sse2");
    CPUINFO_FLAG(features_ecx, 0, "sse3");
    CPUINFO_FLAG(features_ecx, 1, "pclmulqdq");
    CPUINFO_FLAG(features_ecx, 9, "ssse3");
    CPUINFO_FLAG(features_ecx, 12, "fma");
    CPUINFO_FLAG(features_ecx, 13, "cx16");
    CPUINFO_FLAG(features_ecx, 19, "sse4_1");
    CPUINFO_FLAG(features_ecx, 20, "sse4_2");
    CPUINFO_FLAG(features_ecx, 22, "movbe");
    CPUINFO_FLAG(features_ecx, 23, "popcnt");
    CPUINFO_FLAG(features_ecx, 25, "aes");
    CPUINFO_FLAG(features_ecx, 26, "xsave");
    CPUINFO_FLAG(features_ecx, 27, "osxsave");
    CPUINFO_FLAG(leafd_1_eax, 0, "xsaveopt");
    CPUINFO_FLAG(features_ecx, 28, "avx");
    CPUINFO_FLAG(features_ecx, 29, "f16c");
    CPUINFO_FLAG(features_ecx, 30, "rdrand");

    CPUINFO_FLAG(ext_edx, 11, "syscall");
    CPUINFO_FLAG(ext_edx, 20, "nx");
    CPUINFO_FLAG(ext_edx, 29, "lm");
    CPUINFO_FLAG(ext_ecx, 0, "lahf_lm");

    CPUINFO_FLAG(leaf7_ebx, 0, "fsgsbase");
    CPUINFO_FLAG(leaf7_ebx, 3, "bmi1");
    CPUINFO_FLAG(leaf7_ebx, 5, "avx2");
    CPUINFO_FLAG(leaf7_ebx, 7, "smep");
    CPUINFO_FLAG(leaf7_ebx, 8, "bmi2");
    CPUINFO_FLAG(leaf7_ebx, 10, "invpcid");
    CPUINFO_FLAG(leaf7_ebx, 20, "smap");
#undef CPUINFO_FLAG
    pos += snprintf(buf + pos, 16384 - pos, "\n\n");
  }

  node->length = (uint32_t)pos;
  if (offset >= (uint32_t)pos) {
    kfree(buf);
    return 0;
  }
  if (offset + size > (uint32_t)pos)
    size = (uint32_t)pos - offset;
  memcpy(buffer, buf + offset, size);
  kfree(buf);
  return size;
}
