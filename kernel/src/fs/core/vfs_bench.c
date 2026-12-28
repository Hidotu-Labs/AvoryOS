#include "vfs_internal.h"

#define VFS_BENCH_NODES 64u
#define VFS_BENCH_PATHS 4096u
#define VFS_BENCH_ITERS 128u

static inline vfs_node_t *vfs_dentry_lookup(vfs_node_t *parent, const char *name,
                                            bool *negative) {
  if (!name) {
    *negative = false;
    return NULL;
  }
  uint16_t len = 0;
  uint64_t name_prefix = 0;
  uint32_t comp_hash = vfs_component_hash(name, &len, &name_prefix);
  uint32_t hash = vfs_dentry_hash_combine(parent, comp_hash);
  return vfs_dentry_lookup_fast(parent, name, len, hash, comp_hash, name_prefix, negative);
}

static void vfs_dentry_insert(vfs_node_t *parent, const char *name,
                              vfs_node_t *child) {
  if (!parent || !name)
    return;
  uint16_t len = 0;
  uint64_t name_prefix = 0;
  uint32_t comp_hash = vfs_component_hash(name, &len, &name_prefix);
  uint32_t hash = vfs_dentry_hash_combine(parent, comp_hash);
  vfs_node_t *winner =
      vfs_dentry_insert_fast(parent, name, len, hash, comp_hash, name_prefix, child,
                             true, vfs_dentry_bucket_seq(hash));
  if (winner)
    vfs_close(winner);
}

static void vfs_bench_make_path(char *buf, uint32_t index) {
  uint32_t pos = 0;
  const char prefix[] = "/vfsbench/d";
  for (uint32_t i = 0; i < sizeof(prefix) - 1; i++)
    buf[pos++] = prefix[i];
  pos = vfs_probe_append_uint(buf, pos, index);
  buf[pos++] = '/';
  buf[pos++] = 'f';
  pos = vfs_probe_append_uint(buf, pos, index);
  buf[pos] = '\0';
}

/* `vfs_selftest=1`: the lockless lookup paths and the deferred reclamation
 * they depend on.  Every lookup that has two forms is run once lockless and
 * once with the pre-RCU locked path forced; both must agree. */
static bool vfs_lockless_selftest(void) {
  if (!fs_root)
    return false;

  uint32_t failures_before = vfs_selftest_failures;
  vfs_selftest_expect(vfs_rcu_ready(),
                      "deferred node reclamation engine is active");

  vfs_node_t *parent = vfs_probe_node_create("vfsrcu_parent");
  vfs_node_t *child = vfs_probe_node_create("vfsrcu_child");
  if (!parent || !child) {
    vfs_close(parent);
    vfs_close(child);
    return false;
  }
  parent->flags = FS_DIRECTORY;

  static const char name[] = "vfsrcu_entry";

  /* Positive hit: both forms must find the child. */
  vfs_dentry_insert(parent, name, child);
  for (uint32_t mode = 0; mode < 2; mode++) {
    vfs_dentry_lookup_force_locked = mode != 0;
    bool negative = false;
    vfs_node_t *hit = vfs_dentry_lookup(parent, name, &negative);
    vfs_selftest_expect(hit == child && !negative,
                        mode ? "locked dentry lookup hits"
                             : "lockless dentry lookup hits");
    if (hit)
      vfs_close(hit);
  }
  vfs_dentry_lookup_force_locked = false;

  /* Stable miss, then a cached negative entry, then invalidation. */
  bool negative = false;
  vfs_node_t *hit = vfs_dentry_lookup(parent, "vfsrcu_absent", &negative);
  vfs_selftest_expect(!hit && !negative,
                      "lockless dentry miss is not negative");

  vfs_dentry_insert(parent, "vfsrcu_absent", NULL);
  negative = false;
  hit = vfs_dentry_lookup(parent, "vfsrcu_absent", &negative);
  vfs_selftest_expect(!hit && negative, "lockless dentry negative entry");

  vfs_dentry_invalidate(parent, name);
  negative = false;
  hit = vfs_dentry_lookup(parent, name, &negative);
  vfs_selftest_expect(!hit && !negative,
                      "lockless dentry invalidate drops the entry");
  if (hit)
    vfs_close(hit);

  /* Names of full length: kept apart by their last byte, and one that is too
   * long never matches the entry it starts with. */
  char *longest = kmalloc(VFS_NAME_MAX + 2);
  if (longest) {
    memset(longest, 'n', VFS_NAME_MAX + 1);
    longest[VFS_NAME_MAX + 1] = '\0';
    char last = longest[VFS_NAME_MAX];
    longest[VFS_NAME_MAX] = '\0';
    vfs_dentry_insert(parent, longest, child);
    hit = vfs_dentry_lookup(parent, longest, &negative);
    vfs_selftest_expect(hit == child, "dentry with the longest name hits");
    if (hit)
      vfs_close(hit);
    longest[VFS_NAME_MAX - 1] = 'm';
    hit = vfs_dentry_lookup(parent, longest, &negative);
    vfs_selftest_expect(!hit && !negative, "long names differ in the last byte");
    if (hit)
      vfs_close(hit);
    longest[VFS_NAME_MAX - 1] = 'n';
    longest[VFS_NAME_MAX] = last;
    hit = vfs_dentry_lookup(parent, longest, &negative);
    vfs_selftest_expect(!hit && !negative, "overlong name misses its prefix");
    if (hit)
      vfs_close(hit);
    longest[VFS_NAME_MAX] = '\0';
    vfs_dentry_invalidate(parent, longest);
    kfree(longest);
  }

  /* Full-path cache: the same agreement, plus generation invalidation. */
  static const char path[] = "/vfsrcu_selftest";
  vfs_path_cache_insert(fs_root, path, child);
  for (uint32_t mode = 0; mode < 2; mode++) {
    vfs_path_lookup_force_locked = mode != 0;
    vfs_node_t *phit = vfs_path_cache_lookup(fs_root, path);
    vfs_selftest_expect(phit == child, mode ? "locked path lookup hits"
                                            : "lockless path lookup hits");
    if (phit)
      vfs_close(phit);
  }
  vfs_path_lookup_force_locked = false;

  vfs_path_invalidate_record("vfsrcu_selftest");
  hit = vfs_path_cache_lookup(fs_root, path);
  vfs_selftest_expect(!hit, "lockless path lookup drops invalidated entry");
  if (hit)
    vfs_close(hit);
  vfs_path_cache_drop(fs_root, path);

  /* Deferred free: every victim is inserted, invalidated and closed, so the
   * last close enqueues it; the nodes must only be reclaimed after a grace
   * period, exactly once each. */
  uint64_t freed_before = vfs_rcu_freed_count();
  const uint32_t freed_cycles = 64;
  for (uint32_t i = 0; i < freed_cycles; i++) {
    vfs_node_t *victim = vfs_probe_node_create("vfsrcu_victim");
    if (!victim)
      break;
    vfs_dentry_insert(parent, "vfsrcu_victim", victim);
    vfs_dentry_invalidate(parent, "vfsrcu_victim");
    vfs_close(victim);
  }
  vfs_rcu_synchronize();
  uint64_t freed_after = vfs_rcu_freed_count();
  vfs_selftest_expect(freed_after >= freed_before + freed_cycles,
                      "deferred frees reclaim after a grace period");
  vfs_selftest_expect(vfs_rcu_queued_count() == 0,
                      "deferred free queue drains");

  /* Targeted regression test for the worker-vs-synchronize race:
   * yield mid-batch so vfs_rcu_worker wakes and enters accumulate/reclaim,
   * then call vfs_rcu_synchronize() and verify all callbacks ran exactly once. */
  bool race_ok = true;
  for (uint32_t r = 0; r < 32 && race_ok; r++) {
    struct vfs_rcu_race_item items[4];
    volatile uint32_t round_total = 0;
    uint64_t r_before = vfs_rcu_freed_count();
    for (uint32_t i = 0; i < 4; i++) {
      memset(&items[i], 0, sizeof(items[i]));
      items[i].round_total = &round_total;
      vfs_rcu_defer(&items[i].head, vfs_rcu_race_reclaim);
      if (i == 1)
        sched_yield();
    }
    vfs_rcu_synchronize();
    uint64_t r_after = vfs_rcu_freed_count();
    if (__atomic_load_n(&round_total, __ATOMIC_ACQUIRE) != 4 ||
        r_after < r_before + 4 || vfs_rcu_queued_count() != 0) {
      race_ok = false;
      break;
    }
    for (uint32_t i = 0; i < 4; i++) {
      if (__atomic_load_n(&items[i].calls, __ATOMIC_RELAXED) != 1) {
        race_ok = false;
        break;
      }
    }
  }
  vfs_selftest_expect(race_ok,
                      "rcu synchronize waits for in-flight worker batches");

  vfs_dentry_invalidate(parent, "vfsrcu_absent");
  vfs_close(child);
  vfs_close(parent);
  return vfs_selftest_failures == failures_before;
}

void vfs_selftest_maybe_run(void) {
  if (!kernel_boot_cmdline || !strstr(kernel_boot_cmdline, "vfs_selftest"))
    return;

  vfs_selftest_failures = 0;
  kprintf("%s", ("[VFS-SELFTEST] path cache invalidation + page cache refs\n"));
  bool path_ok = vfs_path_cache_selftest();
  bool page_ok = vfs_cache_ref_selftest();
  bool page_lockless_ok = vfs_cache_lockless_selftest();
  bool dir_ok = vfs_dirindex_selftest();
  bool lockless_ok = vfs_lockless_selftest();
  bool prefix_ok = vfs_prefix_resume_selftest();
  bool rave_ok = rave_tree_selftest();
  kprintf("%s", ("[VFS-SELFTEST] path cache: "));
  kprintf("%s", (path_ok ? "PASS" : "FAIL"));
  kprintf("%s", (", page cache refs: "));
  kprintf("%s", (page_ok ? "PASS" : "FAIL"));
  kprintf("%s", (", page lockless: "));
  kprintf("%s", (page_lockless_ok ? "PASS" : "FAIL"));
  kprintf("%s", (", dirindex: "));
  kprintf("%s", (dir_ok ? "PASS" : "FAIL"));
  kprintf("%s", (", lockless lookups: "));
  kprintf("%s", (lockless_ok ? "PASS" : "FAIL"));
  kprintf("%s", (", prefix resume: "));
  kprintf("%s", (prefix_ok ? "PASS" : "FAIL"));
  kprintf("%s", (", rave tree: "));
  kprintf("%s", (rave_ok ? "PASS" : "FAIL"));
  kprintf("%c", ('\n'));
}

/* ── `vfs_selftest` for /proc resolutions ───────────────────────────────────
 *
 * Called from kmain() after procfs_init(): the checks above need the mounted
 * root, this one needs a mounted /proc.  Same `vfs_selftest` token.
 *
 * /proc nodes are generated per lookup and die with their task, and
 * /proc/self resolves differently for every caller, so no resolution under
 * /proc may be entered into the full-path cache.  When one was, the first
 * process to open "/proc/self/statm" pinned its own <tid>/statm node for
 * every later opener: once that task was reaped the node read as EOF
 * forever, so open()+pread() never delivered three parseable fields again
 * (Roblox logs "[FLog::Output] Failed to scan size, resident, and shared"
 * on every memory poll). */
void vfs_procfs_selftest(void) {
  if (!kernel_boot_cmdline || !strstr(kernel_boot_cmdline, "vfs_selftest"))
    return;

  vfs_selftest_failures = 0;

  vfs_node_t *node = vfs_resolve_path("/proc/self/statm");
  vfs_selftest_expect(node != NULL, "/proc/self/statm resolves");
  if (node) {
    uint8_t buf[64];
    vfs_selftest_expect(vfs_read(node, 0, sizeof(buf) - 1, buf) > 0,
                        "/proc/self/statm read returns data");
    vfs_close(node);
  }

  vfs_node_t *cached = vfs_path_cache_lookup(fs_root, "/proc/self/statm");
  vfs_selftest_expect(!cached,
                      "/proc/self/statm has no full-path cache entry");
  if (cached)
    vfs_close(cached);

  struct thread *self = sched_get_current();
  if (self) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%u/statm", self->tid);

    vfs_node_t *pid_node = vfs_resolve_path(path);
    vfs_selftest_expect(pid_node != NULL,
                        "explicit /proc/<tid>/statm resolves");
    if (pid_node) {
      uint8_t buf[64];
      vfs_selftest_expect(vfs_read(pid_node, 0, sizeof(buf) - 1, buf) > 0,
                          "explicit /proc/<tid>/statm read returns data");
      vfs_close(pid_node);
    }

    cached = vfs_path_cache_lookup(fs_root, path);
    vfs_selftest_expect(
        !cached, "explicit /proc/<tid>/statm has no full-path cache entry");
    if (cached)
      vfs_close(cached);
  }

  kprintf("%s", ("[VFS-SELFTEST] procfs paths: "));
  kprintf("%s", (vfs_selftest_failures == 0 ? "PASS" : "FAIL"));
  kprintf("%c", ('\n'));
}

static void vfs_bench_report(const char *name, uint64_t ops, uint64_t cycles) {
  uint64_t ns = tsc_cycles_to_ns(cycles);
  kprintf("%s", ("[VFS-BENCH] "));
  kprintf("%s", (name));
  kprintf("%s", (": "));
  kprintf("%llu", (unsigned long long)(ops));
  kprintf("%s", (" ops, "));
  kprintf("%llu", (unsigned long long)(ops ? cycles / ops : 0));
  kprintf("%s", (" cycles/op"));
  if (ns) {
    kprintf("%s", (", "));
    kprintf("%llu", (unsigned long long)(ops ? ns / ops : 0));
    kprintf("%s", (" ns/op"));
  }
  kprintf("%c", ('\n'));
}

/* Fill the path cache with VFS_BENCH_PATHS synthetic entries backed by a pool
 * of probe nodes.  Returns the number of nodes created (0 on allocation
 * failure); the caller owns them and must flush the cache before closing. */
static uint32_t vfs_bench_fill_cache(vfs_node_t *pool[VFS_BENCH_NODES]) {
  uint32_t created = 0;

  for (uint32_t i = 0; i < VFS_BENCH_NODES; i++) {
    pool[i] = vfs_probe_node_create("vfsbench");
    if (!pool[i])
      break;
    created++;
  }
  if (!created)
    return 0;

  char path[64];
  for (uint32_t i = 0; i < VFS_BENCH_PATHS; i++) {
    vfs_bench_make_path(path, i);
    vfs_path_cache_insert(fs_root, path, pool[i % created]);
  }
  return created;
}

static void vfs_path_cache_bench(void) {
  vfs_node_t *pool[VFS_BENCH_NODES];
  uint32_t created = vfs_bench_fill_cache(pool);
  if (!created)
    return;

  /* Old form: every removal walks all 1024 buckets and runs strstr() on each
   * valid entry.  The probe name matches nothing, so all iterations pay the
   * same full cost the old unlink path paid. */
  uint64_t t0 = rdtsc_fence();
  for (uint32_t i = 0; i < VFS_BENCH_ITERS; i++)
    vfs_path_cache_invalidate_name_scan(fs_root, "z_no_such_component_xyz");
  vfs_bench_report("path-inval old-scan", VFS_BENCH_ITERS,
                   rdtsc_fence() - t0);

  /* New form: one generation-stamped log append, no bucket touched. */
  t0 = rdtsc_fence();
  for (uint32_t i = 0; i < VFS_BENCH_ITERS; i++)
    vfs_path_invalidate_record("z_no_such_component_xyz");
  vfs_bench_report("path-inval log-append", VFS_BENCH_ITERS,
                   rdtsc_fence() - t0);

  /* Lookup A/B: identical warm entries, once with the bucket lock forced and
   * once through the lockless seqlock path.  The delta is the lock. */
  const uint32_t hit_iters = VFS_BENCH_ITERS * 16;
  uint64_t locked_cycles;
  uint64_t lockless_cycles;
  uint64_t hits = 0;

  vfs_path_lookup_force_locked = true;
  uint64_t t_hit = rdtsc_fence();
  for (uint32_t i = 0; i < hit_iters; i++) {
    char pbuf[64];
    vfs_bench_make_path(pbuf, i % VFS_BENCH_PATHS);
    vfs_node_t *h = vfs_path_cache_lookup(fs_root, pbuf);
    if (h) {
      hits++;
      vfs_close(h);
    }
  }
  locked_cycles = rdtsc_fence() - t_hit;

  vfs_path_lookup_force_locked = false;
  t_hit = rdtsc_fence();
  for (uint32_t i = 0; i < hit_iters; i++) {
    char pbuf[64];
    vfs_bench_make_path(pbuf, i % VFS_BENCH_PATHS);
    vfs_node_t *h = vfs_path_cache_lookup(fs_root, pbuf);
    if (h) {
      hits++;
      vfs_close(h);
    }
  }
  lockless_cycles = rdtsc_fence() - t_hit;

  vfs_bench_report("cached dcache-hit locked  ", hit_iters, locked_cycles);
  vfs_bench_report("cached dcache-hit lockless", hit_iters, lockless_cycles);
  if (locked_cycles > lockless_cycles)
    vfs_bench_report("cached dcache-hit saved   ", hit_iters,
                     locked_cycles - lockless_cycles);
  if (!hits)
    kprintf("%s", ("[VFS-BENCH] path-cache A/B found no entries\n"));

  vfs_path_cache_invalidate();
  vfs_exec_profile_invalidate();
  elf_meta_invalidate();
  for (uint32_t i = 0; i < created; i++)
    vfs_close(pool[i]);
}

/* The microbenchmark above isolates invalidation; this one runs the same
 * create+unlink pair a real workload issues, with the same warm cache, once
 * with the old scan forced and once with the log.  The difference is the
 * per-syscall cost the change removed. */
static bool vfs_path_unlink_bench(void) {
  vfs_node_t *dir = vfs_resolve_path("/tmp");
  if (!dir || (dir->flags & FS_TYPE_MASK) != FS_DIRECTORY ||
      !VFS_OP(dir, create) || !VFS_OP(dir, unlink)) {
    vfs_close(dir);
    return false;
  }

  char name[] = "vfsbench.tmp";
  vfs_node_t *pool[VFS_BENCH_NODES];
  uint32_t created = vfs_bench_fill_cache(pool);
  if (!created) {
    vfs_close(dir);
    return false;
  }

  /* Warm the tmpfs inode/dentry paths so the timed loops measure the steady
   * state, not first-touch. */
  for (uint32_t i = 0; i < 16; i++) {
    if (vfs_create(dir, name, 0644) == 0)
      vfs_unlink(dir, name);
  }
  vfs_unlink(dir, name);

  const uint32_t iters = 512;

  vfs_path_invalidation_force_scan = true;
  uint64_t t0 = rdtsc_fence();
  for (uint32_t i = 0; i < iters; i++) {
    if (vfs_create(dir, name, 0644) == 0)
      vfs_unlink(dir, name);
  }
  uint64_t old_cycles = rdtsc_fence() - t0;

  vfs_path_invalidation_force_scan = false;
  t0 = rdtsc_fence();
  for (uint32_t i = 0; i < iters; i++) {
    if (vfs_create(dir, name, 0644) == 0)
      vfs_unlink(dir, name);
  }
  uint64_t new_cycles = rdtsc_fence() - t0;

  vfs_unlink(dir, name);
  vfs_bench_report("create+unlink old-inval", iters, old_cycles);
  vfs_bench_report("create+unlink new-inval", iters, new_cycles);
  if (old_cycles > new_cycles)
    vfs_bench_report("create+unlink saved   ", iters, old_cycles - new_cycles);

  vfs_path_cache_invalidate();
  vfs_exec_profile_invalidate();
  elf_meta_invalidate();
  for (uint32_t i = 0; i < created; i++)
    vfs_close(pool[i]);
  vfs_close(dir);
  return true;
}

/* ── Cold-leaf resolution A/B (`vfs_bench=1`) ───────────────────────────────
 *
 * The caching shape that misses both caches: the parent directories are hot
 * in the dentry cache, the leaf resolves for the first time (or right after
 * a directory write invalidated it).  The speculative walk proves the
 * prefix, then stops at the leaf; before prefix handoff the general walk
 * re-walked every parent bucket.  Both forms here resolve the same path
 * with the same warm prefix and a freshly invalidated leaf, so the delta is
 * the duplicated prefix walk.  The fixture is synthetic directories with an
 * on-demand finddir(), so no backend I/O is in the numbers. */

#define VFS_COLD_LEAF_ITERS 20000u

static void vfs_cold_leaf_bench(void) {
  vfs_node_t *base = vfs_mock_add("coldbase", FS_DIRECTORY, 0755);
  vfs_node_t *c1 = vfs_mock_add("c1", FS_DIRECTORY, 0755);
  vfs_node_t *c2 = vfs_mock_add("c2", FS_DIRECTORY, 0755);
  vfs_node_t *c3 = vfs_mock_add("c3", FS_DIRECTORY, 0755);
  vfs_node_t *leaf = vfs_mock_add("leaf", FS_FILE, 0644);
  if (!base || !c1 || !c2 || !c3 || !leaf) {
    vfs_mock_release_all();
    return;
  }
  vfs_mock_link(base, "c1", c1);
  vfs_mock_link(c1, "c2", c2);
  vfs_mock_link(c2, "c3", c3);
  vfs_mock_link(c3, "leaf", leaf);

  const char path[] = "c1/c2/c3/leaf";
  vfs_node_t *warm = vfs_resolve_path_at(base, path);
  if (warm)
    vfs_close(warm);
  if (warm != leaf) {
    kprintf("%s", ("[VFS-BENCH] cold-leaf fixture failed to resolve\n"));
    vfs_mock_release(base);
    return;
  }

  uint64_t hits = 0;
  uint64_t t0 = rdtsc_fence();
  for (uint32_t i = 0; i < VFS_COLD_LEAF_ITERS; i++) {
    vfs_dentry_invalidate(c3, "leaf");
    vfs_node_t *hit = vfs_resolve_path_at(base, path);
    if (hit) {
      hits++;
      vfs_close(hit);
    }
  }
  uint64_t resume_cycles = rdtsc_fence() - t0;

  vfs_resolve_force_restart = true;
  t0 = rdtsc_fence();
  for (uint32_t i = 0; i < VFS_COLD_LEAF_ITERS; i++) {
    vfs_dentry_invalidate(c3, "leaf");
    vfs_node_t *hit = vfs_resolve_path_at(base, path);
    if (hit) {
      hits++;
      vfs_close(hit);
    }
  }
  uint64_t restart_cycles = rdtsc_fence() - t0;
  vfs_resolve_force_restart = false;

  if (hits != (uint64_t)VFS_COLD_LEAF_ITERS * 2)
    kprintf("%s", ("[VFS-BENCH] cold-leaf: resolutions failed, numbers not "
              "comparable\n"));

  vfs_bench_report("cold-leaf resume-prefix", VFS_COLD_LEAF_ITERS,
                   resume_cycles);
  vfs_bench_report("cold-leaf restart      ", VFS_COLD_LEAF_ITERS,
                   restart_cycles);
  if (restart_cycles > resume_cycles)
    vfs_bench_report("cold-leaf saved        ", VFS_COLD_LEAF_ITERS,
                     restart_cycles - resume_cycles);

  vfs_mock_release(base);
}

/* ── Lockless dentry lookup A/B (`vfs_bench=1`) ────────────────────────────
 *
 * The dentry cache serves every path component; the change these numbers
 * measure removed its per-bucket lock from the read side.  The single-CPU
 * rounds show the lock's own cost on a warm hit.  The multi-CPU phase has
 * every worker hammer the same bucket - the shared-library case - which is
 * also where the lock bounced the bucket cacheline between cores; the
 * stress phase churns that entry (insert/invalidate/free) under the workers
 * so the deferred-reclamation path runs at full tilt.  Both forms read the
 * same warm entry, so the delta is the lookup code, not the working set. */

#define VFS_DENTRY_BENCH_ITERS 200000u
#define VFS_DENTRY_BENCH_THREADS 3u
#define VFS_DENTRY_BENCH_STRESS_ITERS 200000u
#define VFS_DENTRY_BENCH_MUTATIONS 2000u

static vfs_node_t *vfs_dentry_bench_parent;
static vfs_node_t *vfs_dentry_bench_child;
static const char vfs_dentry_bench_name[] = "vfsbench_lookup";
static uint32_t vfs_dentry_bench_iters;
static volatile uint32_t vfs_dentry_bench_go;
static volatile uint32_t vfs_dentry_bench_done;
static volatile uint32_t vfs_dentry_bench_hits;
static volatile uint32_t vfs_dentry_bench_bad;

static void vfs_dentry_bench_worker(void) {
  while (!__atomic_load_n(&vfs_dentry_bench_go, __ATOMIC_ACQUIRE))
    sched_yield();
  uint32_t hits = 0;
  uint32_t bad = 0;
  for (uint32_t i = 0; i < vfs_dentry_bench_iters; i++) {
    bool negative = false;
    vfs_node_t *hit = vfs_dentry_lookup(
        vfs_dentry_bench_parent, vfs_dentry_bench_name, &negative);
    if (hit) {
      hits++;
      /* A returned reference must name a live node; a clobbered marker means
       * the reclamation protocol handed out a freed node. */
      if (hit->magic != VFS_NODE_MAGIC)
        bad++;
      vfs_close(hit);
    }
  }
  __atomic_add_fetch(&vfs_dentry_bench_hits, hits, __ATOMIC_RELAXED);
  __atomic_add_fetch(&vfs_dentry_bench_bad, bad, __ATOMIC_RELAXED);
  __atomic_add_fetch(&vfs_dentry_bench_done, 1, __ATOMIC_ACQ_REL);
}

static void vfs_dentry_bench_worker0(void) { vfs_dentry_bench_worker(); }
static void vfs_dentry_bench_worker1(void) { vfs_dentry_bench_worker(); }
static void vfs_dentry_bench_worker2(void) { vfs_dentry_bench_worker(); }

static uint64_t vfs_dentry_bench_single(bool force_locked) {
  vfs_dentry_lookup_force_locked = force_locked;
  uint64_t t0 = rdtsc_fence();
  for (uint32_t i = 0; i < VFS_DENTRY_BENCH_ITERS; i++) {
    bool negative = false;
    vfs_node_t *hit = vfs_dentry_lookup(
        vfs_dentry_bench_parent, vfs_dentry_bench_name, &negative);
    if (hit)
      vfs_close(hit);
  }
  uint64_t cycles = rdtsc_fence() - t0;
  vfs_dentry_lookup_force_locked = false;
  return cycles;
}

static void vfs_dentry_bench_report(const char *name, uint64_t ops,
                                    uint64_t cycles, uint64_t single_cycles) {
  kprintf("%s", ("[VFS-BENCH] "));
  kprintf("%s", (name));
  kprintf("%s", (": "));
  kprintf("%llu", (unsigned long long)(ops));
  kprintf("%s", (" ops, "));
  uint64_t per_op = ops ? cycles / ops : 0;
  kprintf("%llu", (unsigned long long)(per_op));
  kprintf("%s", (" cycles/op"));
  if (single_cycles && per_op) {
    kprintf("%s", (", "));
    kprintf("%llu", (unsigned long long)(per_op * 100 / single_cycles));
    kprintf("%s", ("% of 1cpu"));
  }
  kprintf("%c", ('\n'));
}

/* Start the workers and return how many came up. */
static uint32_t vfs_dentry_bench_start_workers(uint32_t iters) {
  static void (*const entries[VFS_DENTRY_BENCH_THREADS])(void) = {
      vfs_dentry_bench_worker0, vfs_dentry_bench_worker1,
      vfs_dentry_bench_worker2};

  __atomic_store_n(&vfs_dentry_bench_hits, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&vfs_dentry_bench_bad, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&vfs_dentry_bench_done, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&vfs_dentry_bench_go, 0, __ATOMIC_RELEASE);
  vfs_dentry_bench_iters = iters;

  uint32_t started = 0;
  for (uint32_t i = 0; i < VFS_DENTRY_BENCH_THREADS; i++) {
    /* One worker per AP: a NULL explicit CPU would put them all on the BSP,
     * which is exactly the serialization these phases exist to expose. */
    struct cpu_info *target = cpu_get_info(i + 1);
    if (!target || target->status == CPU_STATUS_OFFLINE)
      break;
    if (!sched_create_kernel_thread(entries[i], target, true))
      break;
    started++;
  }
  if (started)
    __atomic_store_n(&vfs_dentry_bench_go, 1, __ATOMIC_RELEASE);
  return started;
}

static void vfs_dentry_bench_wait_workers(uint32_t started, uint64_t t0) {
  uint64_t deadline = tsc_get_freq_khz() * 500;
  while (__atomic_load_n(&vfs_dentry_bench_done, __ATOMIC_ACQUIRE) < started) {
    if (deadline && rdtsc_fence() - t0 > deadline)
      break;
    sched_yield();
  }
}

static void vfs_dentry_bench_run_phase(const char *name, bool force_locked,
                                       uint64_t single_cycles) {
  vfs_dentry_lookup_force_locked = force_locked;
  uint32_t started = vfs_dentry_bench_start_workers(VFS_DENTRY_BENCH_ITERS);
  if (!started) {
    vfs_dentry_lookup_force_locked = false;
    return;
  }

  uint64_t ops = 0;
  uint64_t t0 = rdtsc_fence();
  for (uint32_t i = 0; i < VFS_DENTRY_BENCH_ITERS; i++) {
    bool negative = false;
    vfs_node_t *hit = vfs_dentry_lookup(
        vfs_dentry_bench_parent, vfs_dentry_bench_name, &negative);
    if (hit)
      vfs_close(hit);
    ops++;
  }
  vfs_dentry_bench_wait_workers(started, t0);
  uint64_t cycles = rdtsc_fence() - t0;
  vfs_dentry_lookup_force_locked = false;

  ops += (uint64_t)started * VFS_DENTRY_BENCH_ITERS;
  vfs_dentry_bench_report(name, ops, cycles, single_cycles);
}

/* Churn the benchmark entry - fresh node, insert, invalidate, last close -
 * while the workers read it.  Every hit must name a live node; the deferred
 * free path is what keeps that true. */
static void vfs_dentry_bench_stress_phase(void) {
  uint32_t started =
      vfs_dentry_bench_start_workers(VFS_DENTRY_BENCH_STRESS_ITERS);
  if (!started)
    return;

  uint64_t t0 = rdtsc_fence();
  uint32_t mutations = 0;
  for (uint32_t i = 0; i < VFS_DENTRY_BENCH_MUTATIONS; i++) {
    vfs_node_t *victim = vfs_probe_node_create("vfsbench_lookup");
    if (!victim)
      break;
    vfs_dentry_insert(vfs_dentry_bench_parent, vfs_dentry_bench_name, victim);
    vfs_dentry_invalidate(vfs_dentry_bench_parent, vfs_dentry_bench_name);
    vfs_close(victim);
    mutations++;
  }
  vfs_dentry_bench_wait_workers(started, t0);
  uint64_t cycles = rdtsc_fence() - t0;

  uint64_t hits = __atomic_load_n(&vfs_dentry_bench_hits, __ATOMIC_RELAXED);
  uint64_t bad = __atomic_load_n(&vfs_dentry_bench_bad, __ATOMIC_RELAXED);
  kprintf("%s", ("[VFS-BENCH] 4cpu stress+churn: "));
  kprintf("%llu", (unsigned long long)(mutations));
  kprintf("%s", (" mutations, "));
  kprintf("%llu", (unsigned long long)(hits));
  kprintf("%s", (" hits, "));
  kprintf("%llu", (unsigned long long)(bad));
  kprintf("%s", (" dead, "));
  kprintf("%llu", (unsigned long long)(cycles));
  kprintf("%s", (" cycles\n"));
}

static void vfs_dentry_lockless_bench(void) {
  vfs_dentry_bench_parent = vfs_probe_node_create("vfsbench_parent");
  vfs_dentry_bench_child = vfs_probe_node_create("vfsbench_lookup");
  if (!vfs_dentry_bench_parent || !vfs_dentry_bench_child) {
    vfs_close(vfs_dentry_bench_parent);
    vfs_close(vfs_dentry_bench_child);
    return;
  }
  vfs_dentry_bench_parent->flags = FS_DIRECTORY;
  vfs_dentry_insert(vfs_dentry_bench_parent, vfs_dentry_bench_name,
                    vfs_dentry_bench_child);

  /* Warm the entry so both A/B rounds measure the steady state. */
  for (uint32_t i = 0; i < 64; i++) {
    bool negative = false;
    vfs_node_t *hit = vfs_dentry_lookup(
        vfs_dentry_bench_parent, vfs_dentry_bench_name, &negative);
    if (hit)
      vfs_close(hit);
  }

  uint64_t locked = vfs_dentry_bench_single(true);
  uint64_t lockless = vfs_dentry_bench_single(false);
  vfs_bench_report("dentry hit locked  ", VFS_DENTRY_BENCH_ITERS, locked);
  vfs_bench_report("dentry hit lockless", VFS_DENTRY_BENCH_ITERS, lockless);
  if (locked > lockless)
    vfs_bench_report("dentry hit saved   ", VFS_DENTRY_BENCH_ITERS,
                     locked - lockless);

  if (cpu_get_count() >= 2) {
    kprintf("%s", ("[VFS-BENCH] multi-cpu dentry lookup, same bucket\n"));
    vfs_dentry_bench_run_phase("4cpu dentry locked  ", true, locked);
    vfs_dentry_bench_run_phase("4cpu dentry lockless", false, lockless);
    vfs_dentry_bench_stress_phase();
  } else {
    kprintf("%s", ("[VFS-BENCH] multi-cpu dentry lookup skipped: single CPU\n"));
  }

  vfs_dentry_invalidate(vfs_dentry_bench_parent, vfs_dentry_bench_name);
  vfs_close(vfs_dentry_bench_child);
  vfs_close(vfs_dentry_bench_parent);
}

void vfs_bench_maybe_run(void) {
  if (!kernel_boot_cmdline || !strstr(kernel_boot_cmdline, "vfs_bench"))
    return;

  kprintf("%s", ("[VFS-BENCH] path cache + page cache operations ("));
  kprintf("%llu", (unsigned long long)(VFS_BENCH_PATHS));
  kprintf("%s", (" cached paths)\n"));
  vfs_path_cache_bench();
  vfs_dentry_lockless_bench();
  vfs_cold_leaf_bench();
  if (!vfs_path_unlink_bench())
    kprintf("%s", ("[VFS-BENCH] create+unlink pair skipped: no writable /tmp\n"));
  vfs_cache_bench();
  /* Last: the dirindex A/B creates and removes its own files under /tmp, so
   * it runs after the caches above have taken their measurements. */
  vfs_dirindex_bench();
  kprintf("%s", ("[VFS-BENCH] done\n"));
}
