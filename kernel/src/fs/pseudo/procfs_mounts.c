#include "procfs_global_internal.h"

uint32_t procfs_sched_debug_read(vfs_node_t *node, uint32_t offset,
                                 uint32_t size, uint8_t *buffer) {
  const size_t buf_cap = 16384;
  char *buf = kmalloc_fallback(buf_cap);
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
  char *buf = kmalloc_fallback(8192);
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
                                uint32_t size, uint8_t *buffer) {  char *buf = kmalloc_fallback(4096);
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
  char *buf = kmalloc_fallback(4096);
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
  char *buf = kmalloc_fallback(cap);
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
  char *text = kmalloc_fallback(capacity);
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
