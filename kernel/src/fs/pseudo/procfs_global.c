#include <ascension/drivers/cpu/cpu_drivers.h>
#include "procfs_internal.h"

uint32_t procfs_vmstat_read(vfs_node_t *node, uint32_t offset,
                                   uint32_t size, uint8_t *buffer) {
  char buf[512];
  struct vfs_pc_stats s;
  vfs_pc_stats_read(&s);
  struct zram_stats z;
  zram_get_stats(&z);
  int len = snprintf(buf, sizeof(buf),
      "kswapd_passes %llu\n"
      "kswapd_reclaimed_pages %llu\n"
      "idle_trim_reclaimed_pages %llu\n"
      "writeback_nodes %llu\n"
      "writeback_pages %llu\n"
      "pswpin %llu\n"
      "pswpout %llu\n",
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
  char buf[1024];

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
  uint64_t slab_kb = slab_total_pages ? slab_total_pages() * 4 : 0;
  uint64_t sreclaimable_kb = slab_reclaimable_pages ? slab_reclaimable_pages() * 4 : 0;
  uint64_t sunreclaim_kb = (slab_kb >= sreclaimable_kb) ? (slab_kb - sreclaimable_kb) : 0;

  extern size_t ext2_buffer_cache_total_kb(void) __attribute__((weak));
  uint64_t buffers_kb = ext2_buffer_cache_total_kb ? (uint64_t)ext2_buffer_cache_total_kb() : 0;

  uint64_t available_kb = free_kb + file_cached_kb + sreclaimable_kb + buffers_kb;
  if (available_kb > total_kb)
    available_kb = total_kb;

  /* AnonPages counts only frames the fault, CoW, copy and swap-in paths tagged
   * with pmm_mark_anon(); the kernel does not track LRU state, so there is no
   * honest Active/Inactive split and those lines are not reported. */
  uint64_t anon_kb = pmm_get_anon_pages() * 4;

  struct ksm_stats kst;
  ksm_get_stats(&kst);
  uint64_t ksm_shared_kb = kst.pages_shared * 4;
  uint64_t ksm_sharing_kb = (kst.pages_sharing + kst.zero_pages_merged) * 4;

  uint64_t swap_total, swap_free;
  zram_swap_totals(&swap_total, &swap_free);
  int len = snprintf(buf, sizeof(buf),
      "MemTotal:       %llu kB\n"
      "MemFree:        %llu kB\n"
      "MemAvailable:   %llu kB\n"
      "Buffers:        %llu kB\n"
      "Cached:         %llu kB\n"
      "SwapCached:            0 kB\n"
      "Unevictable:           0 kB\n"
      "Mlocked:               0 kB\n"
      "SwapTotal:      %llu kB\n"
      "SwapFree:       %llu kB\n"
      "Dirty:                 0 kB\n"
      "Writeback:             0 kB\n"
      "AnonPages:      %llu kB\n"
      "Shmem:          %llu kB\n"
      "KReclaimable:   %llu kB\n"
      "Slab:           %llu kB\n"
      "SReclaimable:   %llu kB\n"
      "SUnreclaim:     %llu kB\n"
      "KernelStack:    %llu kB\n"
      "KsmShared:      %llu kB\n"
      "KsmSharing:     %llu kB\n"
      "MemUsable:      %llu kB\n",
      (unsigned long long)total_kb,
      (unsigned long long)free_kb,
      (unsigned long long)available_kb,
      (unsigned long long)buffers_kb,
      (unsigned long long)cached_kb,
      (unsigned long long)(swap_total * 4),
      (unsigned long long)(swap_free * 4),
      (unsigned long long)anon_kb,
      (unsigned long long)shmem_kb,
      (unsigned long long)sreclaimable_kb,
      (unsigned long long)slab_kb,
      (unsigned long long)sreclaimable_kb,
      (unsigned long long)sunreclaim_kb,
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

uint32_t procfs_tlbstats_read(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer);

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
  char *buf = kmalloc(16384);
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

uint32_t procfs_sched_debug_read(vfs_node_t *node, uint32_t offset,
                                 uint32_t size, uint8_t *buffer) {
  const size_t buf_cap = 16384;
  char *buf = kmalloc(buf_cap);
  if (!buf)
    return 0;

  int pos = 0;
  pos += snprintf(buf + pos, buf_cap - (size_t)pos,
#if defined(SCHED_POLICY_BACKEND_PULSE) && defined(PULSE_RQ_BACKEND_BUCKET)
                  "Sched Debug: PULSE (bucket runqueue)\n"
#elif defined(SCHED_POLICY_BACKEND_PULSE) && defined(PULSE_RQ_BACKEND_VANE)
                  "Sched Debug: PULSE (VANE runqueue)\n"
#elif defined(SCHED_POLICY_BACKEND_PULSE)
                  "Sched Debug: PULSE (rbtree runqueue)\n"
#else
                  "Sched Debug: EEVDF (Earliest Eligible Virtual Deadline First)\n"
#endif
                  "============================================================\n");

  uint64_t tot_scans = 0, tot_skipped = 0, tot_no_donor = 0;
  uint64_t tot_fail_cand = 0, tot_cands = 0, tot_stolen = 0, tot_cycles = 0;
  uint32_t cpus = cpu_get_count();
  for (uint32_t i = 0; i < cpus && (size_t)pos < buf_cap - 512; i++) {
    struct cpu_info *cpu = cpu_get_info(i);
    if (!cpu || cpu->status == CPU_STATUS_OFFLINE)
      continue;

    uint64_t scans = __atomic_load_n(&cpu->steal_scans, __ATOMIC_RELAXED);
    uint64_t skipped = __atomic_load_n(&cpu->steal_skipped_backoff, __ATOMIC_RELAXED);
    uint64_t no_donor = __atomic_load_n(&cpu->steal_no_donor, __ATOMIC_RELAXED);
    uint64_t fail_cand = __atomic_load_n(&cpu->steal_failed_candidate, __ATOMIC_RELAXED);
    uint64_t cands = __atomic_load_n(&cpu->steal_candidates_checked, __ATOMIC_RELAXED);
    uint64_t stolen = __atomic_load_n(&cpu->steal_successes, __ATOMIC_RELAXED);
    uint64_t cycles = __atomic_load_n(&cpu->steal_scan_cycles, __ATOMIC_RELAXED);
    uint64_t time_us = tsc_cycles_to_ns(cycles) / 1000ULL;
    tot_scans += scans;
    tot_skipped += skipped;
    tot_no_donor += no_donor;
    tot_fail_cand += fail_cand;
    tot_cands += cands;
    tot_stolen += stolen;
    tot_cycles += cycles;

    hal_irq_state_t flags = hal_irq_save();
    spinlock_acquire(&cpu->queue_lock);

    pos += snprintf(buf + pos, buf_cap - (size_t)pos,
                    "\nCPU#%u: vtime=%llu nr_running=%u total_weight=%llu rq_valid=%d\n"
                    "  steal: scans=%llu skipped=%llu no_donor=%llu fail_cand=%llu cands=%llu stolen=%llu time_us=%llu\n"
                    "  %-6s %-6s %-6s %-8s %-12s %-12s %-6s %-10s\n",
                    cpu->cpu_id,
                    (unsigned long long)sched_pol_rq_floor(&cpu->sched_rq),
                    sched_pol_rq_nr_running(&cpu->sched_rq),
                    (unsigned long long)sched_pol_rq_total_weight(&cpu->sched_rq),
                    sched_pol_validate_rq(&cpu->sched_rq) ? 1 : 0,
                    (unsigned long long)scans,
                    (unsigned long long)skipped,
                    (unsigned long long)no_donor,
                    (unsigned long long)fail_cand,
                    (unsigned long long)cands,
                    (unsigned long long)stolen,
                    (unsigned long long)time_us,
                    "TID", "COMM", "NICE", "WEIGHT", "VRUNTIME", "DEADLINE", "STATE", "RUNTIME");
#ifdef PULSE_BISTABILITY_TRACE
    pos += snprintf(buf + pos, buf_cap - (size_t)pos,
                    "  btrace: py_svc=%llu py_win=%llu pn_mg=%llu pn_oth=%llu pk_min=%llu pk_ov=%llu pk_unb=%llu mh=%llu hgt=%llu fq=%llu bud=%lld\n",
                    (unsigned long long)cpu->sched_rq.tr_preempt_yes_svc,
                    (unsigned long long)cpu->sched_rq.tr_preempt_yes_win,
                    (unsigned long long)cpu->sched_rq.tr_preempt_no_mingran,
                    (unsigned long long)cpu->sched_rq.tr_preempt_no_other,
                    (unsigned long long)cpu->sched_rq.tr_pick_raw_min,
                    (unsigned long long)cpu->sched_rq.tr_pick_win_overtake,
                    (unsigned long long)cpu->sched_rq.tr_pick_nonmin_unboosted,
                    (unsigned long long)cpu->sched_rq.tr_bkt_multi_head,
                    (unsigned long long)cpu->sched_rq.tr_bkt_head_gt_tail,
                    (unsigned long long)cpu->sched_rq.tr_floor_quantized,
                    (long long)cpu->sched_rq.boost_budget_ns);
#endif

    if (cpu->current_thread && !cpu->current_thread->is_idle) {
      struct thread *t = cpu->current_thread;
      pos += snprintf(buf + pos, buf_cap - (size_t)pos,
                      "  %-6u %-6s %-6d %-8u %-12llu %-12llu %-6s %-10llu\n",
                      t->tid, t->comm, (int)t->nice_value, sched_pol_se_weight(&t->se),
                      (unsigned long long)(sched_pol_se_service(&t->se) / 1000000ULL),
                      (unsigned long long)(sched_pol_se_deadline(&t->se) / 1000000ULL),
                      "RUN",
                      (unsigned long long)t->runtime_total);
    }

    sched_pol_iter_t it;
    sched_entity_t *se = sched_pol_iter_begin(&cpu->sched_rq, &it);
    while (se && (size_t)pos < buf_cap - 256) {
      struct thread *t = rb_entry(se, struct thread, se);
      pos += snprintf(buf + pos, buf_cap - (size_t)pos,
                      "  %-6u %-6s %-6d %-8u %-12llu %-12llu %-6s %-10llu\n",
                      t->tid, t->comm, (int)t->nice_value, sched_pol_se_weight(se),
                      (unsigned long long)(sched_pol_se_service(se) / 1000000ULL),
                      (unsigned long long)(sched_pol_se_deadline(se) / 1000000ULL),
                      "RDY",
                      (unsigned long long)t->runtime_total);
      se = sched_pol_iter_next(&it);
    }

    spinlock_release(&cpu->queue_lock);
    hal_irq_restore(flags);
  }

  if ((size_t)pos < buf_cap - 128) {
    pos += snprintf(buf + pos, buf_cap - (size_t)pos,
                    "\nSTEAL_TOTAL: scans=%llu skipped=%llu no_donor=%llu fail_cand=%llu cands=%llu stolen=%llu time_us=%llu\n",
                    (unsigned long long)tot_scans,
                    (unsigned long long)tot_skipped,
                    (unsigned long long)tot_no_donor,
                    (unsigned long long)tot_fail_cand,
                    (unsigned long long)tot_cands,
                    (unsigned long long)tot_stolen,
                    (unsigned long long)(tsc_cycles_to_ns(tot_cycles) / 1000ULL));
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

uint32_t procfs_sysdiag_read(vfs_node_t *node, uint32_t offset,
                             uint32_t size, uint8_t *buffer) {
  (void)node;
  if (!buffer || size == 0) return 0;
  char *buf = kmalloc(8192);
  if (!buf) return 0;

  extern size_t sysdiag_format_report(char *buf, size_t max_size);
  size_t len = sysdiag_format_report(buf, 8192);

  uint32_t bytes_to_copy = 0;
  if (offset < len) {
    bytes_to_copy = (uint32_t)(len - offset);
    if (bytes_to_copy > size) bytes_to_copy = size;
    memcpy(buffer, buf + offset, bytes_to_copy);
  }
  kfree(buf);
  return bytes_to_copy;
}

uint32_t procfs_partitions_read(vfs_node_t *node, uint32_t offset,
                                uint32_t size, uint8_t *buffer) {  char *buf = kmalloc(4096);
  if (!buf)
    return 0;

  int pos = snprintf(buf, 4096, "major minor  #blocks  name\n\n");
  int count = block_count();

  for (int i = 0; i < count && pos < 4000; i++) {
    struct block_device *dev = block_get(i);
    if (!dev)
      continue;
    uint64_t blocks =
        (dev->total_sectors * (dev->sector_size ? dev->sector_size : 512)) / 1024;
    /* Major:minor must match sysfs dev, proc diskstats and
     * /proc/self/mountinfo or UDisks2 cannot map partitions to disks. */
    int written = snprintf(buf + pos, 4096 - (size_t)pos,
        "   %u     %-8u%-10llu%s\n",
        dev->linux_major, dev->linux_minor,
        (unsigned long long)blocks, dev->name);
    block_put(dev);
    if (written < 0 || written >= 4096 - pos)
      break;
    pos += written;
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

uint32_t procfs_diskstats_read(vfs_node_t *node, uint32_t offset,
                               uint32_t size, uint8_t *buffer) {
  /* ksystemstats' disk plugin, iostat, and udisksd fall back to
   * /proc/diskstats when D-Bus/Solid yields nothing. Counters come from the
   * block layer (block_stat_* in drivers/storage/block.h), updated lock-free
   * at every driver entry point. Untracked columns (merged, timing) report 0,
   * exactly like an idle Linux disk. Field layout is the full Linux 5.4+
   * 17-value set so sscanf-based parsers accept the lines. */
  char *buf = kmalloc(4096);
  if (!buf)
    return 0;

  int pos = 0;
  int count = block_count();

  for (int i = 0; i < count && pos < 3800; i++) {
    struct block_device *dev = block_get(i);
    if (!dev)
      continue;
    if (!dev->name[0]) {
      block_put(dev);
      continue;
    }
    uint64_t reads =
        __atomic_load_n(&dev->stat_reads, __ATOMIC_RELAXED);
    uint64_t read_sectors =
        __atomic_load_n(&dev->stat_read_sectors, __ATOMIC_RELAXED);
    uint64_t writes =
        __atomic_load_n(&dev->stat_writes, __ATOMIC_RELAXED);
    uint64_t write_sectors =
        __atomic_load_n(&dev->stat_write_sectors, __ATOMIC_RELAXED);
    int written = snprintf(buf + pos, 4096 - (size_t)pos,
        "   %u     %-8u%-12s %llu 0 %llu 0 %llu 0 %llu 0 0 0 0 0 0 0 0 0 0\n",
        dev->linux_major, dev->linux_minor, dev->name,
        (unsigned long long)reads, (unsigned long long)read_sectors,
        (unsigned long long)writes, (unsigned long long)write_sectors);
    block_put(dev);
    if (written < 0 || written >= 4096 - pos)
      break;
    pos += written;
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

static int procfs_latency_line(char *buf, size_t cap, const char *kind,
                                const char *device,
                                const struct storage_latency *s) {
  return scnprintf(buf, cap,
      "%s %s count=%llu total_ms=%llu max_ms=%llu errors=%llu "
      "buckets=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
      kind, device, (unsigned long long)s->count,
      (unsigned long long)s->total_ms, (unsigned long long)s->max_ms,
      (unsigned long long)s->errors,
      (unsigned long long)s->buckets[0], (unsigned long long)s->buckets[1],
      (unsigned long long)s->buckets[2], (unsigned long long)s->buckets[3],
      (unsigned long long)s->buckets[4], (unsigned long long)s->buckets[5],
      (unsigned long long)s->buckets[6], (unsigned long long)s->buckets[7]);
}

uint32_t procfs_storage_perf_read(vfs_node_t *node, uint32_t offset,
                                        uint32_t size, uint8_t *buffer) {
  const size_t cap = 32768;
  char *buf = kmalloc(cap);
  if (!buf) return 0;
  size_t pos = scnprintf(buf, cap,
      "# storage_perf v1 cumulative; latency buckets ms: <1,<2,<4,<8,<16,<32,<64,>=64\n"
      "# hw_*: NVMe submitted commands/bytes, including retries; namespace only\n");
  for (int i = 0; i < block_count() && pos < cap - 1024; i++) {
    struct block_device *dev = block_get(i);
    if (!dev) continue;
    pos += scnprintf(buf + pos, cap - pos,
        "io %s reads=%llu read_sectors=%llu writes=%llu write_sectors=%llu "
        "hw_reads=%llu hw_read_bytes=%llu hw_writes=%llu hw_write_bytes=%llu hw_errors=%llu\n",
        dev->name,
        (unsigned long long)__atomic_load_n(&dev->stat_reads, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&dev->stat_read_sectors, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&dev->stat_writes, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&dev->stat_write_sectors, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&dev->hw_reads, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&dev->hw_read_bytes, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&dev->hw_writes, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&dev->hw_write_bytes, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&dev->hw_errors, __ATOMIC_RELAXED));
    uint64_t hw_reads = __atomic_load_n(&dev->hw_reads, __ATOMIC_RELAXED);
    uint64_t timed = __atomic_load_n(&dev->hw_read_timed, __ATOMIC_RELAXED);
    if (hw_reads && timed) {
      uint64_t cyc = __atomic_load_n(&dev->hw_read_cycles, __ATOMIC_RELAXED);
      uint64_t bytes = __atomic_load_n(&dev->hw_read_bytes, __ATOMIC_RELAXED);
      pos += scnprintf(buf + pos, cap - pos,
          "nvme_read %s count=%llu avg_us=%llu max_us=%llu avg_kb=%llu\n",
          dev->name, (unsigned long long)hw_reads,
          (unsigned long long)(tsc_cycles_to_ns(cyc / timed) / 1000),
          (unsigned long long)(tsc_cycles_to_ns(__atomic_load_n(
              &dev->hw_read_max_cycles, __ATOMIC_RELAXED)) / 1000),
          (unsigned long long)(bytes / hw_reads / 1024));
    }
    struct storage_latency flush;
    storage_latency_snapshot(&dev->hw_flush, &flush);
    pos += procfs_latency_line(buf + pos, cap - pos, "nvme_flush", dev->name, &flush);
    block_put(dev);
  }
  {
    extern void ext2_buffer_cache_stats(uint64_t *, uint64_t *, uint64_t *,
                                        uint64_t *) __attribute__((weak));
    if (ext2_buffer_cache_stats) {
      uint64_t hits, misses, evictions, entries;
      ext2_buffer_cache_stats(&hits, &misses, &evictions, &entries);
      uint64_t total = hits + misses;
      pos += scnprintf(buf + pos, cap - pos,
          "ext_metadata_cache hits=%llu misses=%llu hit_pct=%llu "
          "evictions=%llu entries=%llu\n",
          (unsigned long long)hits, (unsigned long long)misses,
          (unsigned long long)(total ? hits * 100 / total : 0),
          (unsigned long long)evictions, (unsigned long long)entries);
    }
  }
  for (unsigned i = 0; i < 8 && pos < cap - 1024; i++) {
    struct block_device *dev;
    struct storage_latency wait, hold;
    if (!ext3_perf_snapshot(i, &dev, &wait, &hold)) continue;
    const char *name = dev ? dev->name : "unknown";
    pos += procfs_latency_line(buf + pos, cap - pos, "journal_wait", name, &wait);
    pos += procfs_latency_line(buf + pos, cap - pos, "journal_hold", name, &hold);
  }
  node->length = pos;
  if (offset >= pos) { kfree(buf); return 0; }
  if (size > pos - offset) size = pos - offset;
  memcpy(buffer, buf + offset, size);
  kfree(buf);
  return size;
}

#define PROCFS_MAX_MOUNTS 256
#define PROCFS_MOUNT_BUFSZ 65536
#define PROCFS_MOUNT_LINE_MAX 512

/* systemd services and UDisks repeatedly read their mount tables during
 * session startup. Size the temporary snapshot to the namespace instead
 * of asking the physical allocator for the maximum on every read. */
vfs_mount_info_t *procfs_mount_snapshot(uint32_t pid, int *count) {
  for (int capacity = 16; capacity <= PROCFS_MAX_MOUNTS; capacity *= 2) {
    vfs_mount_info_t *mounts = kmalloc_fallback(capacity * sizeof(*mounts));
    if (!mounts)
      return NULL;
    *count = pid ? sched_get_mount_snapshot(pid, mounts, capacity)
                 : vfs_get_mounts(mounts, capacity);
    if (*count < capacity || capacity == PROCFS_MAX_MOUNTS)
      return mounts;
    kfree(mounts);
  }
  return NULL;
}

size_t procfs_mount_buffer_size(int count) {
  size_t cap = ((size_t)count + 1) * PROCFS_MOUNT_LINE_MAX;
  return cap < PROCFS_MOUNT_BUFSZ ? cap : PROCFS_MOUNT_BUFSZ;
}

/* Canonicalize a mount-table source for libmount/Solid/UDisks matching.
 * Bare kernel names ("nvme0n1p1") never match UDisks' "/dev/..." Device
 * property, so the mount gets no Size/MountPoints and Plasma Disk Usage
 * stays at 0 B. Returns `src` unchanged for pseudo filesystems, otherwise
 * rewrites known block devices to their /dev/ path in `out`. */
const char *procfs_mount_src(const char *src, char *out,
                                    size_t out_sz) {
  if (!src || !src[0])
    return "none";
  if (src[0] == '/' || strcmp(src, "none") == 0 ||
      strcmp(src, "tmpfs") == 0 || strcmp(src, "proc") == 0 ||
      strcmp(src, "sysfs") == 0 || strcmp(src, "devtmpfs") == 0 ||
      strcmp(src, "devpts") == 0 || strcmp(src, "cgroup") == 0 ||
      strcmp(src, "cgroup2") == 0)
    return src;
  if (block_name_in_use(src)) {
    snprintf(out, out_sz, "/dev/%s", src);
    return out;
  }
  return src;
}

void procfs_mount_options(uint64_t flags, char options[80]) {
  snprintf(options, 80, "%s%s%s%s,relatime", flags & 1 ? "ro" : "rw",
           flags & 2 ? ",nosuid" : "", flags & 4 ? ",nodev" : "",
           flags & 8 ? ",noexec" : "");
}

uint32_t procfs_mounts_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                            uint8_t *buffer) {
  int count;
  vfs_mount_info_t *mounts = procfs_mount_snapshot(node->impl, &count);
  if (!mounts)
    return 0;
  const size_t cap = procfs_mount_buffer_size(count);
  char *buf = kmalloc_fallback(cap);
  if (!buf) {
    kfree(mounts);
    return 0;
  }
  size_t pos = 0;

  for (int i = 0; i < count; i++) {
    /* libmount/Solid/UDisks match the source string against the UDisks
     * Device property ("/dev/nvme0n1p1"). A bare "nvme0n1p1" never matches,
     * so the mount gets no Size/MountPoints and Plasma Disk Usage stays at
     * 0 B. Emit the /dev/ path whenever the name is a known block device. */
    const char *rawsrc =
        mounts[i].dev_name[0] ? mounts[i].dev_name : "none";
    char srcbuf[80];
    const char *src = procfs_mount_src(rawsrc, srcbuf, sizeof(srcbuf));
    char options[80]; procfs_mount_options(mounts[i].flags, options);
    int w = snprintf(buf + pos, cap - pos,
        "%s %s %s %s%s 0 0\n",
        src, mounts[i].mountpoint, mounts[i].fs_type, options,
        mounts[i].fs_opts);
    if (w < 0 || (size_t)w >= cap - pos)
      break;
    pos += (size_t)w;
  }

  if (count == 0 && pos < cap - 64) {
    int w = snprintf(buf + pos, cap - pos,
                     "none / ext4 rw,relatime 0 0\n");
    if (w > 0 && (size_t)w < cap - pos)
      pos += (size_t)w;
  }

  kfree(mounts);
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

uint32_t procfs_uptime_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                            uint8_t *buffer) {
  char buf[64];
  uint64_t ms  = lapic_timer_get_ms();
  uint64_t sec = ms / 1000;
  uint32_t rem = (uint32_t)((ms % 1000) / 10);

  int len = snprintf(buf, sizeof(buf), "%llu.%02u 0.00\n",
                     (unsigned long long)sec, rem);

  node->length = (uint32_t)len;
  if (offset >= (uint32_t)len)
    return 0;
  if (offset + size > (uint32_t)len)
    size = (uint32_t)len - offset;
  memcpy(buffer, buf + offset, size);
  return size;
}

uint32_t procfs_interrupts_read(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer) {
  uint32_t cpu_count = cpu_get_count();
  if (cpu_count == 0)
    cpu_count = 1;
  if (cpu_count > MAX_CPUS)
    cpu_count = MAX_CPUS;

  /* Include the legacy IRQ lines even before they have fired. Other vectors
   * are shown once they have received an interrupt. */
  bool show_vector[256] = {0};
  uint32_t row_count = 16;
  for (uint32_t vector = 32; vector < 48; vector++)
    show_vector[vector] = true;
  for (uint32_t vector = 48; vector < 256; vector++) {
    bool active = false;
    for (uint32_t cpu = 0; cpu < cpu_count; cpu++) {
      if (isr_get_vector_count(cpu, vector) != 0) {
        active = true;
        break;
      }
    }
    if (active) {
      show_vector[vector] = true;
      row_count++;
    }
  }

  /* A uint64_t field takes at most 20 digits plus a separator. Allocate from
   * the number of CPU columns and rows so even a 64-CPU system fits. */
  size_t capacity = 64 + (size_t)cpu_count * 21 +
                    (size_t)row_count * ((size_t)cpu_count * 21 + 64);
  char *text = kmalloc(capacity);
  if (!text)
    return 0;

  int pos = snprintf(text, capacity, "    ");
  for (uint32_t cpu = 0; cpu < cpu_count; cpu++) {
    char label[16];
    snprintf(label, sizeof(label), "CPU%u", cpu);
    pos += snprintf(text + pos, capacity - (size_t)pos, "%21s", label);
  }
  pos += snprintf(text + pos, capacity - (size_t)pos, "\n");

  for (uint32_t vector = 32; vector < 256; vector++) {
    if (!show_vector[vector])
      continue;

    if (vector < 48) {
      pos += snprintf(text + pos, capacity - (size_t)pos, "%3u:",
                      vector - 32);
    } else {
      pos += snprintf(text + pos, capacity - (size_t)pos, "%3u:", vector);
    }
    for (uint32_t cpu = 0; cpu < cpu_count; cpu++) {
      pos += snprintf(text + pos, capacity - (size_t)pos, " %20llu",
                      (unsigned long long)isr_get_vector_count(cpu, vector));
    }
    if (vector < 48) {
      pos += snprintf(text + pos, capacity - (size_t)pos, "  IRQ %u\n",
                      vector - 32);
    } else if (vector == LAPIC_TIMER_VECTOR) {
      pos += snprintf(text + pos, capacity - (size_t)pos, "  LAPIC timer\n");
    } else if (vector == IPI_VECTOR_RESCHEDULE) {
      pos += snprintf(text + pos, capacity - (size_t)pos, "  reschedule IPI\n");
    } else if (vector == IPI_VECTOR_TLB_SHOOTDOWN) {
      pos += snprintf(text + pos, capacity - (size_t)pos, "  TLB shootdown IPI\n");
    } else {
      pos += snprintf(text + pos, capacity - (size_t)pos, "  vector %u\n",
                      vector);
    }
  }

  node->length = (uint32_t)pos;
  if (offset >= (uint32_t)pos) {
    kfree(text);
    return 0;
  }
  if (size > (uint32_t)pos - offset)
    size = (uint32_t)pos - offset;
  memcpy(buffer, text + offset, size);
  kfree(text);
  return size;
}

uint32_t procfs_stat_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                          uint8_t *buffer) {
  char *buf = kmalloc(2048);
  if (!buf)
    return 0;

  uint32_t ncpus = cpu_get_count();
  if (ncpus == 0)
    ncpus = 1;

  /* Snapshot scheduler-accounted time per CPU. USER_HZ=100, so one jiffy is
   * 10 ms. Aggregate by summing the real CPU-local counters below. */
  uint64_t total_user_ms = 0, total_system_ms = 0, total_idle_ms = 0;
  uint64_t cpu_user_ms[MAX_CPUS] = {0};
  uint64_t cpu_system_ms[MAX_CPUS] = {0};
  uint64_t cpu_idle_ms[MAX_CPUS] = {0};
  if (ncpus > MAX_CPUS)
    ncpus = MAX_CPUS;
  for (uint32_t i = 0; i < ncpus; i++) {
    sched_get_cpu_times(i, &cpu_user_ms[i], &cpu_system_ms[i],
                        &cpu_idle_ms[i]);
    total_user_ms += cpu_user_ms[i];
    total_system_ms += cpu_system_ms[i];
    total_idle_ms += cpu_idle_ms[i];
  }

  uint64_t user_jiffies = total_user_ms / 10;
  uint64_t system_jiffies = total_system_ms / 10;
  uint64_t idle_jiffies = total_idle_ms / 10;

  /* "cpu" aggregate line: fields are user nice system idle iowait irq softirq */
  int pos = snprintf(buf, 2048,
      "cpu  %llu 0 %llu %llu 0 0 0 0 0 0\n",
      (unsigned long long)user_jiffies,
      (unsigned long long)system_jiffies,
      (unsigned long long)idle_jiffies);

  for (uint32_t i = 0; i < ncpus; i++) {
    pos += snprintf(buf + pos, 2048 - pos,
        "cpu%u %llu 0 %llu %llu 0 0 0 0 0 0\n",
        i,
        (unsigned long long)(cpu_user_ms[i] / 10),
        (unsigned long long)(cpu_system_ms[i] / 10),
        (unsigned long long)(cpu_idle_ms[i] / 10));
  }

  uint16_t nthreads = sched_get_thread_count();
  pos += snprintf(buf + pos, 2048 - pos,
      "intr 0\n"
      "ctxt 0\n"
      "btime %llu\n"
      "processes %u\n"
      "procs_running %u\n"
      "procs_blocked 0\n",
      (unsigned long long)rtc_get_boot_timestamp(),
      (unsigned int)nthreads,
      (unsigned int)sched_get_runnable_thread_count());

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


// /proc/loadavg — "load1 load5 load15 running/total last_pid\n"
uint32_t procfs_loadavg_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer) {
  char buf[128];

  uint32_t ncpus = cpu_get_count();
  if (ncpus == 0)
    ncpus = 1;
  uint16_t nthreads = sched_get_thread_count();

  uint32_t running = sched_get_runnable_thread_count();
  if (running == 0)
    running = 1;

  // load = running / ncpus expressed as X.XX
  uint64_t load_int  = running / ncpus;
  uint64_t load_frac = (running * 100 / ncpus) % 100;

  int len = snprintf(buf, sizeof(buf),
      "%llu.%02llu %llu.%02llu %llu.%02llu %u/%u 1\n",
      (unsigned long long)load_int, (unsigned long long)load_frac,
      (unsigned long long)load_int, (unsigned long long)load_frac,
      (unsigned long long)load_int, (unsigned long long)load_frac,
      running, (unsigned int)nthreads);

  node->length = (uint32_t)len;
  if (offset >= (uint32_t)len)
    return 0;
  if (offset + size > (uint32_t)len)
    size = (uint32_t)len - offset;
  memcpy(buffer, buf + offset, size);
  return size;
}

uint32_t procfs_heapinfo_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                              uint8_t *buffer) {
  // 4KB should be plenty for heap info
  char *buf = kmalloc(4096);
  if (!buf)
    return 0;

  heap_get_info(buf, 4096);

  uint32_t len = strlen(buf);
  node->length = len;

  if (offset >= len) {
    kfree(buf);
    return 0;
  }
  if (offset + size > len) {
    size = len - offset;
  }
  memcpy(buffer, buf + offset, size);
  kfree(buf);
  return size;
}

uint32_t procfs_version_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer) {
  char buf[256];
  int len = snprintf(buf, sizeof(buf),
      "%s version %s (gcc) #1 SMP %s %s\n",
      AVORY_BUILD_NAME, AVORY_BUILD_VERSION, AVORY_BUILD_TAG, avory_build_id);

  node->length = (uint32_t)len;
  if (offset >= (uint32_t)len)
    return 0;
  if (offset + size > (uint32_t)len)
    size = (uint32_t)len - offset;
  memcpy(buffer, buf + offset, size);
  return size;
}

uint32_t procfs_filesystems_read(vfs_node_t *node, uint32_t offset,
                                 uint32_t size, uint8_t *buffer) {
  // List the filesystem types the kernel supports.
  // "nodev" prefix means the fs doesn't require a block device.
  // Unified-only: advertise cgroup2, not v1. Hybrid submounts still succeed
  // if attempted (harmless), but root validity (controllers content) decides.
  // NOTE: hybrid v1 lines in pid/cgroup + /proc/cgroups cover elogind's own
  // legacy controller lookup; filesystems list stays v2-only so OpenRC
  // defaults to unified root.
  const char *fs =
      "nodev\tsysfs\n"
      "nodev\ttmpfs\n"
      "nodev\tdevtmpfs\n"
      "nodev\tproc\n"
      "nodev\tdevfs\n"
      "nodev\tramfs\n"
      "nodev\tfuse\n"
      "nodev\tcgroup\n"
      "nodev\tcgroup2\n"
      "\text2\n"
      "\text3\n"
      "\text4\n"
      "\tvfat\n"
      "\texfat\n";

  uint32_t len = (uint32_t)strlen(fs);
  node->length = len;
  if (offset >= len)
    return 0;
  if (offset + size > len)
    size = len - offset;
  memcpy(buffer, fs + offset, size);
  return size;
}

/* /proc/cgroups — v1 hierarchy table matching pid/cgroup stub lines.
 * Header + single elogind controller (hierarchy 2, enabled). */
uint32_t procfs_cgroups_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer) {
  static const char cgroups_text[] =
      "#subsys_name\thierarchy\tnum_cgroups\tenabled\n"
      "elogind\t2\t1\t1\n";
  uint32_t len = (uint32_t)(sizeof(cgroups_text) - 1);
  if (node)
    node->length = len;
  if (offset >= len)
    return 0;
  if (offset + size > len)
    size = len - offset;
  memcpy(buffer, cgroups_text + offset, size);
  return size;
}

/* /proc/klog — the persistent boot-log ring (console/klog.c).  Reading from
 * offset 0 rewinds to the oldest retained byte. */
uint32_t procfs_klog_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                          uint8_t *buffer) {
  uint32_t total = klog_ring_length();
  node->length = total;
  return klog_ring_read(offset, size, buffer);
}

/* /proc/bootlog — frozen boot-log snapshot (console/klog.c). */
uint32_t procfs_bootlog_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer) {
  uint32_t total = klog_bootlog_length();
  node->length = total;
  return klog_bootlog_read(offset, size, buffer);
}

/* /proc/boot_kernel — the kernel file this boot was loaded from (kernel.c). */
uint32_t procfs_boot_kernel_read(vfs_node_t *node, uint32_t offset,
                                 uint32_t size, uint8_t *buffer) {
  extern const uint8_t *kernel_boot_image;
  extern uint64_t kernel_boot_image_size;
  node->length = (uint32_t)kernel_boot_image_size;
  if (!kernel_boot_image || offset >= kernel_boot_image_size)
    return 0;
  if (size > kernel_boot_image_size - offset)
    size = (uint32_t)(kernel_boot_image_size - offset);
  memcpy(buffer, kernel_boot_image + offset, size);
  return size;
}

/* /proc/usb — USB controller/device/HID-driver diagnostics (drivers/usb). */
uint32_t procfs_usb_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                         uint8_t *buffer) {
  (void)node;
  return usb_diag_read(offset, size, buffer);
}

uint32_t procfs_gpu_debug_read(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer) {
  (void)node; return gpu_diag_read(offset,size,buffer);
}
uint32_t procfs_gpu_debug_write(vfs_node_t *node, uint32_t offset,
                                      uint32_t size, uint8_t *buffer) {
  (void)node; (void)offset; return gpu_diag_control(size,buffer);
}

/* /proc/usb_mouse, /proc/usb_xhci — short per-subsystem views so a single
 * `cat` on a console without scrollback shows the failing pipe. */
uint32_t procfs_usb_mouse_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                               uint8_t *buffer) {
  (void)node;
  return usb_mouse_diag_read(offset, size, buffer);
}

uint32_t procfs_usb_xhci_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                              uint8_t *buffer) {
  (void)node;
  return usb_xhci_diag_read(offset, size, buffer);
}

/* The real Limine command line (kernel/src/kernel.c), matching upstream
 * /proc/cmdline.  Session helpers parse it (drm-pick.sh looks for the
 * kpi_emu_sink boot parameter); it used to be a hard-coded "Xfbdev" string. */
extern const char *kernel_boot_cmdline;

uint32_t procfs_cmdline_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer) {
  (void)node;
  const char *cmd = kernel_boot_cmdline ? kernel_boot_cmdline : "";
  uint32_t len = (uint32_t)strlen(cmd);
  uint32_t total = len + 1; /* upstream prints the cmdline plus '\n' */

  if (offset >= total)
    return 0;
  if (offset + size > total)
    size = total - offset;
  for (uint32_t i = 0; i < size; i++) {
    uint32_t pos = offset + i;
    buffer[i] = (pos < len) ? (uint8_t)cmd[pos] : (uint8_t)'\n';
  }
  return size;
}

// Helpers shared by per-PID readers
