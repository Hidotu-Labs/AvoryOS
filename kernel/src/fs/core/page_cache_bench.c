#include "page_cache_internal.h"

static void vfs_cache_bench_report(const char *name, uint64_t ops,
                                   uint64_t cycles) {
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

/* ── Multi-CPU lookup+put scaling ───────────────────────────────────────────
 * The single-CPU pair above cannot attribute contention: several CPUs on the
 * same file can serialize on pages_lock, on the page's refcount line, or not
 * at all.  Run the same fan-out in three shapes and compare each with the
 * single-CPU cycles/op reported above:
 *
 *   same page   - all workers on one page: worst case for both lines
 *   spread page - one page per worker on one node: isolates pages_lock
 *   per node    - one node per worker: the no-sharing baseline
 *
 * `sched_create_kernel_thread` takes no argument, so each worker reads its
 * context from the shared array. */
#define VFS_PC_BENCH_THREADS 3
#define VFS_PC_BENCH_CPUS (VFS_PC_BENCH_THREADS + 1)
#define VFS_PC_BENCH_ITERS 200000

struct vfs_pc_bench_ctx {
  vfs_node_t *node;
  uint32_t offset;
  uint64_t iters;
};

static struct vfs_pc_bench_ctx vfs_pc_bench_ctxs[VFS_PC_BENCH_THREADS];
static volatile uint32_t vfs_pc_bench_go;
static volatile uint32_t vfs_pc_bench_done;

static void vfs_pc_bench_worker(struct vfs_pc_bench_ctx *ctx) {
  while (!__atomic_load_n(&vfs_pc_bench_go, __ATOMIC_ACQUIRE))
    sched_yield();
  for (uint64_t i = 0; i < ctx->iters; i++) {
    vfs_page_t *page = vfs_cache_lookup(ctx->node, ctx->offset);
    if (page)
      vfs_cache_put(ctx->node, page);
  }
  __atomic_add_fetch(&vfs_pc_bench_done, 1, __ATOMIC_ACQ_REL);
}

static void vfs_pc_bench_worker0(void) {
  vfs_pc_bench_worker(&vfs_pc_bench_ctxs[0]);
}
static void vfs_pc_bench_worker1(void) {
  vfs_pc_bench_worker(&vfs_pc_bench_ctxs[1]);
}
static void vfs_pc_bench_worker2(void) {
  vfs_pc_bench_worker(&vfs_pc_bench_ctxs[2]);
}

static uint32_t vfs_readahead_bench_read(vfs_node_t *node, uint32_t offset,
                                         uint32_t size, uint8_t *buffer) {
  (void)node;
  (void)offset;
  memset(buffer, 0x5a, size);
  return size;
}

/* Readahead pair: a 256 KiB window (the 64-page cap) read from a synthetic
 * node, once with the frames taken as PMM runs and filled directly, once with
 * the staging path forced.  The difference is the per-page bounce copy the
 * direct path removed. */
static void vfs_cache_readahead_bench(void) {
  const uint32_t file_bytes = 256u * 1024u;
  const uint32_t rounds = 32;

  kprintf("%s", ("[VFS-BENCH] readahead "));
  kprintf("%llu", (unsigned long long)(file_bytes / 1024));
  kprintf("%s", (" KiB x "));
  kprintf("%llu", (unsigned long long)(rounds));
  kprintf("%s", (" rounds\n"));

  for (uint32_t mode = 0; mode < 2; mode++) {
    vfs_readahead_force_scratch = (mode == 1);

    vfs_node_t node;
    vfs_node_init(&node);
    node.flags = FS_FILE | FS_PAGE_CACHE;
    node.length = file_bytes;
    node.read = vfs_readahead_bench_read;

    uint64_t t0 = rdtsc_fence();
    for (uint32_t round = 0; round < rounds; round++) {
      vfs_cache_readahead(&node, 0, file_bytes);
      vfs_cache_clear(&node);
    }
    uint64_t cycles = rdtsc_fence() - t0;
    vfs_cache_bench_report(mode ? "readahead staged" : "readahead direct",
                           rounds, cycles);
    vfs_cache_clear(&node);
  }

  vfs_readahead_force_scratch = false;
}

static void vfs_pc_bench_print_x100(uint64_t x100) {
  kprintf("%llu", (unsigned long long)(x100 / 100));
  kprintf("%c", ('.'));
  uint64_t frac = x100 % 100;
  if (frac < 10)
    kprintf("%c", ('0'));
  kprintf("%llu", (unsigned long long)(frac));
}

static void vfs_pc_bench_run_phase(const char *name, bool force_locked,
                                   vfs_node_t *const nodes[VFS_PC_BENCH_CPUS],
                                   const uint32_t offsets[VFS_PC_BENCH_CPUS],
                                   uint64_t single_cycles) {
  static void (*const entries[VFS_PC_BENCH_THREADS])(void) = {
      vfs_pc_bench_worker0, vfs_pc_bench_worker1, vfs_pc_bench_worker2};
  uint32_t started = 0;

  vfs_cache_lookup_force_locked = force_locked;
  __atomic_store_n(&vfs_pc_bench_go, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&vfs_pc_bench_done, 0, __ATOMIC_RELEASE);

  for (uint32_t i = 0; i < VFS_PC_BENCH_THREADS; i++) {
    /* Pin one worker per AP: a NULL explicit CPU would put them all on the
     * BSP, which is exactly the serialization the test exists to expose. */
    struct cpu_info *target = cpu_get_info(i + 1);
    if (!target || target->status == CPU_STATUS_OFFLINE)
      break;
    vfs_pc_bench_ctxs[i].node = nodes[i + 1];
    vfs_pc_bench_ctxs[i].offset = offsets[i + 1];
    vfs_pc_bench_ctxs[i].iters = VFS_PC_BENCH_ITERS;
    if (!sched_create_kernel_thread(entries[i], target, true))
      break;
    started++;
  }
  if (!started) {
    vfs_cache_lookup_force_locked = false;
    return;
  }

  __atomic_store_n(&vfs_pc_bench_go, 1, __ATOMIC_RELEASE);

  uint64_t ops = 0;
  uint64_t t0 = rdtsc_fence();
  for (uint64_t i = 0; i < VFS_PC_BENCH_ITERS; i++) {
    vfs_page_t *page = vfs_cache_lookup(nodes[0], offsets[0]);
    if (!page)
      break;
    vfs_cache_put(nodes[0], page);
    ops++;
  }

  /* Bounded wait: a worker that never gets scheduled must not wedge boot. */
  uint64_t deadline = tsc_get_freq_khz() * 500;
  while (__atomic_load_n(&vfs_pc_bench_done, __ATOMIC_ACQUIRE) < started) {
    if (deadline && rdtsc_fence() - t0 > deadline)
      break;
    sched_yield();
  }
  uint64_t cycles = rdtsc_fence() - t0;

  ops += (uint64_t)started * VFS_PC_BENCH_ITERS;
  uint64_t per_op = ops ? cycles / ops : 0;
  vfs_cache_lookup_force_locked = false;
  kprintf("%s", ("[VFS-BENCH] "));
  kprintf("%s", (force_locked ? "locked   " : "lockless "));
  kprintf("%s", (name));
  kprintf("%s", (": "));
  kprintf("%llu", (unsigned long long)(ops));
  kprintf("%s", (" ops, "));
  kprintf("%llu", (unsigned long long)(per_op));
  kprintf("%s", (" cycles/op, "));
  if (per_op) {
    vfs_pc_bench_print_x100(single_cycles * 100 / per_op);
    kprintf("%s", ("x 1cpu\n"));
  } else {
    kprintf("%s", ("n/a\n"));
  }
}

static void vfs_pc_bench_scaling(uint64_t single_cycles,
                                 uint64_t single_locked_cycles) {
  if (cpu_get_count() < 2) {
    kprintf("%s", ("[VFS-BENCH] multi-cpu lookup+put skipped: single CPU\n"));
    return;
  }

  vfs_node_t shared;
  vfs_node_t separate[VFS_PC_BENCH_CPUS];
  bool shared_ready = false;
  uint32_t separate_ready = 0;

  vfs_node_init(&shared);
  shared.flags = FS_FILE | FS_PAGE_CACHE;
  shared.length = VFS_PC_BENCH_CPUS * PAGE_SIZE;
  shared_ready = true;
  for (uint32_t i = 0; i < VFS_PC_BENCH_CPUS; i++) {
    void *frame = pmm_alloc_page();
    if (!frame)
      goto cleanup;
    vfs_page_t *page = vfs_cache_insert(&shared, i * PAGE_SIZE, (uint64_t)frame);
    if (!page) {
      pmm_free_page(frame);
      goto cleanup;
    }
    vfs_cache_put(&shared, page);
  }

  for (uint32_t i = 0; i < VFS_PC_BENCH_CPUS; i++) {
    vfs_node_init(&separate[i]);
    separate[i].flags = FS_FILE | FS_PAGE_CACHE;
    separate[i].length = PAGE_SIZE;
    separate_ready++;
    void *frame = pmm_alloc_page();
    if (!frame)
      goto cleanup;
    vfs_page_t *page = vfs_cache_insert(&separate[i], 0, (uint64_t)frame);
    if (!page) {
      pmm_free_page(frame);
      goto cleanup;
    }
    vfs_cache_put(&separate[i], page);
  }

  vfs_node_t *same_page[VFS_PC_BENCH_CPUS] = {&shared, &shared, &shared, &shared};
  uint32_t same_page_off[VFS_PC_BENCH_CPUS] = {0, 0, 0, 0};
  vfs_node_t *spread[VFS_PC_BENCH_CPUS];
  uint32_t spread_off[VFS_PC_BENCH_CPUS];
  vfs_node_t *per_node[VFS_PC_BENCH_CPUS];
  uint32_t per_node_off[VFS_PC_BENCH_CPUS];
  for (uint32_t i = 0; i < VFS_PC_BENCH_CPUS; i++) {
    spread[i] = &shared;
    spread_off[i] = i * PAGE_SIZE;
    per_node[i] = &separate[i];
    per_node_off[i] = 0;
  }

  kprintf("%s", ("[VFS-BENCH] multi-cpu lookup+put (single-cpu "));
  kprintf("%llu", (unsigned long long)(single_cycles));
  kprintf("%s", (" lockless / "));
  kprintf("%llu", (unsigned long long)(single_locked_cycles));
  kprintf("%s", (" locked cycles/op)\n"));
  vfs_pc_bench_run_phase("4cpu same page  ", false, same_page, same_page_off,
                         single_cycles);
  vfs_pc_bench_run_phase("4cpu same page  ", true, same_page, same_page_off,
                         single_locked_cycles);
  vfs_pc_bench_run_phase("4cpu spread page", false, spread, spread_off,
                         single_cycles);
  vfs_pc_bench_run_phase("4cpu spread page", true, spread, spread_off,
                         single_locked_cycles);
  vfs_pc_bench_run_phase("4cpu per node  ", false, per_node, per_node_off,
                         single_cycles);
  vfs_pc_bench_run_phase("4cpu per node  ", true, per_node, per_node_off,
                         single_locked_cycles);

cleanup:
  if (shared_ready)
    vfs_cache_clear(&shared);
  for (uint32_t i = 0; i < separate_ready; i++)
    vfs_cache_clear(&separate[i]);
}

/* ── Boot-time fill-integrity check (runs unconditionally once) ──────────
 *
 * Why this exists and why it runs on every boot: userspace shells die with
 * ld.so reporting an "undefined symbol" inside libc.so.6 while the file on
 * disk verifies byte-identical to a known-good copy. The kernel maps the
 * binary and its interpreter and never resolves versions itself, so the
 * only in-kernel explanation left is the fill path serving different bytes
 * than the disk holds (stale/zero-filled bulk windows, short reads marked
 * uptodate). This test compares, page by page over libc's first 128 KB
 * (ELF headers, .dynsym, version definitions - the exact area the loader
 * chokes on), three reads of the same bytes:
 *
 *   1. direct backend reads (node->read), which never touch the page cache;
 *   2. a bulk vfs_cache_readahead() window snapshotted exactly the way the
 *      demand-fault path snapshots it (lookup + loading/uptodate check,
 *      get_or_create() fallback).
 *
 * A mismatch prints the first differing file offset and both bytes: proof
 * with a location. A pass prints the byte count. Either way it costs one
 * 128 KB pass over one file, once per boot. */
#define VFS_FILLTEST_BYTES (128u * 1024u)

void vfs_cache_fill_selftest(void) {
  static const char *candidates[] = {
      "/usr/lib/libc.so.6",
      "/usr/lib/musl/lib/libc.so",
      NULL,
  };
  vfs_node_t *node = NULL;
  for (int i = 0; candidates[i] && !node; i++)
    node = vfs_resolve_path(candidates[i]);
  if (!node) {
    kprintf("%s", ("[VFS-FILLTEST] skipped: no libc candidate found\n"));
    return;
  }

  bool is_file = (node->flags & FS_TYPE_MASK) == FS_FILE;
  uint32_t want = node->length & ~(uint32_t)(PAGE_SIZE - 1);
  if (want > VFS_FILLTEST_BYTES)
    want = VFS_FILLTEST_BYTES;
  if (!is_file || !node->read || want < 2u * PAGE_SIZE) {
    kprintf("%s", ("[VFS-FILLTEST] skipped: unsuitable target\n"));
    vfs_close(node);
    return;
  }

  uint8_t *direct = kmalloc(PAGE_SIZE);
  uint8_t *cached = kmalloc(PAGE_SIZE);
  if (!direct || !cached) {
    kprintf("%s", ("[VFS-FILLTEST] skipped: out of memory\n"));
    if (direct)
      kfree(direct);
    if (cached)
      kfree(cached);
    vfs_close(node);
    return;
  }

  kprintf("%s", ("[VFS-FILLTEST] checking "));
  kprintf("%llu", (unsigned long long)(want));
  kprintf("%s", (" bytes of "));
  kprintf("%s", (node->name[0] ? node->name : "?"));
  kprintf("%s", (" (direct backend reads vs readahead window)\n"));

  /* Publish the whole window through the bulk path first, mirroring what
   * demand faults observe for a freshly exec'd library. */
  vfs_cache_invalidate_range(node, 0, want);
  vfs_cache_readahead(node, 0, want);

  uint32_t checked = 0;
  bool fail = false;
  for (uint32_t off = 0; off < want && !fail; off += PAGE_SIZE) {
    /* Backend truth for this page: bypasses the cache entirely. */
    if (vfs_read(node, off, PAGE_SIZE, direct) != PAGE_SIZE) {
      kprintf("%s", ("[VFS-FILLTEST] FAIL: short direct read at file offset "));
      kprintf("%llu", (unsigned long long)(off));
      kprintf("%s", (" (backend or size problem, not the cache)\n"));
      fail = true;
      break;
    }

    /* Bulk-path snapshot, exactly like vmm_fault's shared-mapping fast
     * path: lockless lookup, readiness recheck under the lock, and only
     * then get_or_create() (which waits out a concurrent fill). */
    vfs_page_t *page = vfs_cache_lookup(node, off);
    if (page) {
      bool ready = false;
      spinlock_acquire(&node->pages_lock);
      if (!page->loading && page->uptodate && page->frame_phys)
        ready = true;
      spinlock_release(&node->pages_lock);
      if (!ready) {
        vfs_cache_put(node, page);
        page = NULL;
      }
    }
    if (!page)
      page = vfs_cache_get_or_create(node, off);
    if (!page) {
      kprintf("%s", ("[VFS-FILLTEST] FAIL: no page for file offset "));
      kprintf("%llu", (unsigned long long)(off));
      kprintf("%s", (" (fill never completed)\n"));
      fail = true;
      break;
    }
    memcpy(cached, PHYS_TO_VIRT(page->frame_phys), PAGE_SIZE);
    vfs_cache_put(node, page);

    for (uint32_t i = 0; i < PAGE_SIZE; i++) {
      if (cached[i] != direct[i]) {
        kprintf("%s", ("[VFS-FILLTEST] FAIL: first diff at file offset "));
        kprintf("%llu", (unsigned long long)(off + i));
        kprintf("%s", (" (page "));
        kprintf("%llu", (unsigned long long)(off / PAGE_SIZE));
        kprintf("%s", ("): direct="));
        kprintf("0x%016llX", (unsigned long long)(direct[i]));
        kprintf("%s", (" cached="));
        kprintf("0x%016llX", (unsigned long long)(cached[i]));
        kprintf("%s", ("\n"));
        fail = true;
        break;
      }
    }
    if (!fail)
      checked += PAGE_SIZE;
  }

  if (!fail) {
    kprintf("%s", ("[VFS-FILLTEST] PASS "));
    kprintf("%llu", (unsigned long long)(checked));
    kprintf("%s", (" bytes identical\n"));
  }

  kfree(direct);
  kfree(cached);
  vfs_close(node);
}

void vfs_cache_bench(void) {
  const uint64_t iters = 200000;
  vfs_node_t node;
  vfs_node_init(&node);
  node.flags = FS_FILE | FS_PAGE_CACHE;
  node.length = PAGE_SIZE;

  void *frame = pmm_alloc_page();
  if (!frame) {
    vfs_cache_clear(&node);
    return;
  }
  vfs_page_t *page = vfs_cache_insert(&node, 0, (uint64_t)frame);
  if (!page) {
    pmm_free_page(frame);
    vfs_cache_clear(&node);
    return;
  }
  vfs_cache_put(&node, page);

  /* New form: the lookup validates a seqlock and tryrefs without touching
   * pages_lock; the put stays the lock-free packed drop. */
  uint64_t ops = 0;
  uint64_t t0 = rdtsc_fence();
  for (uint64_t i = 0; i < iters; i++) {
    vfs_page_t *p = vfs_cache_lookup(&node, 0);
    if (!p)
      break;
    vfs_cache_put(&node, p);
    ops++;
  }
  uint64_t lockless_cycles = rdtsc_fence() - t0;
  vfs_cache_bench_report("lookup+put lockless", ops, lockless_cycles);
  uint64_t single_cycles = ops ? lockless_cycles / ops : 0;

  /* Old form: every lookup took the node's page lock with interrupts
   * masked, for the same working set. */
  vfs_cache_lookup_force_locked = true;
  ops = 0;
  t0 = rdtsc_fence();
  for (uint64_t i = 0; i < iters; i++) {
    vfs_page_t *p = vfs_cache_lookup(&node, 0);
    if (!p)
      break;
    vfs_cache_put(&node, p);
    ops++;
  }
  uint64_t locked_cycles = rdtsc_fence() - t0;
  vfs_cache_lookup_force_locked = false;
  vfs_cache_bench_report("lookup+put locked  ", ops, locked_cycles);
  uint64_t single_locked_cycles = ops ? locked_cycles / ops : 0;

  vfs_cache_readahead_bench();

  vfs_pc_bench_scaling(single_cycles, single_locked_cycles);

  vfs_cache_clear(&node);
}
