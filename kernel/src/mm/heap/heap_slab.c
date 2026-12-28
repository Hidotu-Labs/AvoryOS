#include "mm/heap/heap_internal.h"
#include "console/klog.h"
#include "lib/string.h"
#include <ascension/mm/pmm.h>
#include "hal/hal.h"

struct slab_cache heap_caches[CACHE_COUNT] = {
    {32,   SPINLOCK_INIT, NULL, NULL, NULL},
    {56,   SPINLOCK_INIT, NULL, NULL, NULL},
    {64,   SPINLOCK_INIT, NULL, NULL, NULL},
    {128,  SPINLOCK_INIT, NULL, NULL, NULL},
    {256,  SPINLOCK_INIT, NULL, NULL, NULL},
    {512,  SPINLOCK_INIT, NULL, NULL, NULL},
    {576,  SPINLOCK_INIT, NULL, NULL, NULL},
    {768,  SPINLOCK_INIT, NULL, NULL, NULL},
    {800,  SPINLOCK_INIT, NULL, NULL, NULL},
    {960,  SPINLOCK_INIT, NULL, NULL, NULL},
    {1024, SPINLOCK_INIT, NULL, NULL, NULL},
    {1344, SPINLOCK_INIT, NULL, NULL, NULL},
    {HEAP_SLAB_MAX_SIZE, SPINLOCK_INIT, NULL, NULL, NULL},
};

struct heap_pcpu_cache heap_pcpu_caches[MAX_CPUS][HEAP_PCPU_CLASSES];
static struct heap_slab_dbg heap_slab_dbg[CACHE_COUNT];
volatile int heap_slab_dbg_on;

#define HEAP_SITE_SLOTS 256
struct heap_site_entry {
  uint64_t caller;
  uint64_t count64;
  uint64_t count1024;
};
static struct heap_site_entry heap_sites[HEAP_SITE_SLOTS];
static spinlock_t heap_site_lock = SPINLOCK_INIT;

static void heap_site_record(int cache_idx, void *caller_ptr) {
  if ((heap_caches[cache_idx].obj_size != 64 &&
       heap_caches[cache_idx].obj_size != 1024) || !caller_ptr)
    return;
  uint64_t caller = (uint64_t)(uintptr_t)caller_ptr;
  size_t idx = (size_t)((caller >> 4) ^ (caller >> 16)) & (HEAP_SITE_SLOTS - 1);
  hal_irq_state_t flags = hal_irq_save();
  spinlock_acquire(&heap_site_lock);
  for (size_t probe = 0; probe < HEAP_SITE_SLOTS; probe++) {
    struct heap_site_entry *e = &heap_sites[(idx + probe) & (HEAP_SITE_SLOTS - 1)];
    if (e->caller == caller || e->caller == 0) {
      e->caller = caller;
      if (cache_idx == 2)
        e->count64++;
      else
        e->count1024++;
      break;
    }
  }
  spinlock_release(&heap_site_lock);
  hal_irq_restore(flags);
}

static void heap_u64_to_hex(uint64_t val, char *buf) {
  static const char hex[] = "0123456789ABCDEF";
  buf[0] = '0';
  buf[1] = 'x';
  for (int i = 0; i < 16; i++) {
    buf[2 + i] = hex[(val >> ((15 - i) * 4)) & 0xF];
  }
  buf[18] = '\0';
}

void heap_pcpu_flush_all(void);

/* The 800-byte class fits five VFS nodes after the slab header.
 * Its stride gives 32-byte alignment, like the smallest heap class. */
static inline int heap_cache_index(size_t size) {
  if (__builtin_expect(size <= 32, 0))
    return 0;
  if (__builtin_expect(size > HEAP_SLAB_MAX_SIZE, 0))
    return -1;
  /* Exact size only, so other requests keep their original alignment. */
  if (size == 56)
    return 1;
  if (size <= 512)
    return (31 - __builtin_clz((uint32_t)(size - 1))) - 3;
  if (size <= 576)
    return 6;
  if (size <= 768)
    return 7;
  if (size <= 800)
    return 8;
  if (size <= 960)
    return 9;
  if (size <= 1024)
    return 10;
  if (size <= 1344)
    return 11;
  return 12;
}

static inline bool slab_slot_aligned(uint64_t offset, size_t size) {
  if (size == 56)
    return offset % 56 == 0;
  if (size == 576)
    return offset % 576 == 0;
  if (size == 768)
    return offset % 768 == 0;
  if (size == 800)
    return offset % 800 == 0;
  if (size == 960)
    return offset % 960 == 0;
  if (size == 1344)
    return offset % 1344 == 0;
  if (size == HEAP_SLAB_MAX_SIZE)
    return offset % HEAP_SLAB_MAX_SIZE == 0;
  return (offset & (size - 1)) == 0;
}

void heap_slab_init(void) {
  for (size_t cpu = 0; cpu < MAX_CPUS; cpu++) {
    for (size_t ci = 0; ci < HEAP_PCPU_CLASSES; ci++) {
      struct heap_pcpu_cache *pcpu = &heap_pcpu_caches[cpu][ci];
      pcpu->count = 0;
      pcpu->active = 0;
      spinlock_init(&pcpu->lock);
    }
  }
  for (size_t i = 0; i < CACHE_COUNT; i++) {
    spinlock_init(&heap_caches[i].lock);
  }
  for (size_t s = 1; s <= HEAP_SLAB_MAX_SIZE; s++) {
    int idx = heap_cache_index(s);
    bool skip_exact_class = idx == 2 && s != 56;
    if (idx < 0 || (size_t)idx >= CACHE_COUNT || s > heap_caches[idx].obj_size ||
        (s == 56 && idx != 1) ||
        (idx > 0 && s <= heap_caches[idx - (skip_exact_class ? 2 : 1)].obj_size)) {
      kprintf("[FATAL] heap_cache_index error for size %zu: got %d\n", s, idx);
    }
  }
}

static inline size_t heap_dbg_idx(const struct slab_cache *c) {
  return (size_t)(c - heap_caches);
}

void heap_slab_dbg_reset(void) {
  heap_pcpu_flush_all();
  memset(heap_slab_dbg, 0, sizeof(heap_slab_dbg));
}

void heap_slab_dbg_dump(const char *tag) {
  kprintf("[INFO] heap slab dbg (%s)\n", tag);
  kprintf("%s", ("[INFO]  size | a_pcpu a_slab a_new | f_park f_slab |  new_pg  "
            "|  part full free | net live\n"));
  for (size_t i = 0; i < CACHE_COUNT; i++) {
    struct slab_cache *c = &heap_caches[i];
    struct heap_slab_dbg *d = &heap_slab_dbg[i];
    unsigned long allocs = d->alloc_pcpu + d->alloc_slab + d->alloc_new;
    unsigned long frees = d->free_park + d->free_slab;
    size_t n_partial = 0, n_full = 0, n_free = 0;

    spinlock_acquire(&c->lock);
    for (struct slab *s = c->partial; s; s = s->next) n_partial++;
    for (struct slab *s = c->full; s; s = s->next) n_full++;
    for (struct slab *s = c->free; s; s = s->next) n_free++;
    spinlock_release(&c->lock);

    kprintf("[INFO]  %4zu | %6lu %6lu %5lu | %6lu %6lu | %8lu | %5zu %4zu "
          "%4zu | %+ld\n",
          c->obj_size, d->alloc_pcpu, d->alloc_slab, d->alloc_new,
          d->free_park, d->free_slab, d->new_slabs, n_partial, n_full,
          n_free, (long)allocs - (long)frees);
  }
}

static struct slab *allocate_new_slab(struct slab_cache *c) {
  void *frame = pmm_alloc_page();
  if (!frame)
    return NULL;

  uint64_t vaddr = (uint64_t)frame + pmm_get_hhdm_offset();
  struct slab *s = (struct slab *)vaddr;
  memset(s, 0, PAGE_SIZE);

  s->magic = SLAB_MAGIC;
  s->cache = c;
  s->total_count = (PAGE_SIZE - sizeof(struct slab)) / c->obj_size;
  if (s->total_count > 128)
    s->total_count = 128; // Limit by bitmap capacity
  s->free_count = s->total_count;

  if (heap_slab_dbg_on)
    __atomic_add_fetch(
        &heap_slab_dbg[heap_dbg_idx(c)].new_slabs, 1, __ATOMIC_RELAXED);

  return s;
}

// OOM reclaim: named object caches may hold completely empty slabs while
// this size class needs a fresh page. Provided by slab_cache.c.
extern void kmem_cache_shrink_all(void) __attribute__((weak));
// Optional file-cache hook: fs can provide a global "free up to target
// clean pages" helper. mm must not hard-depend on fs, so weak.
extern size_t mm_file_cache_reclaim(size_t target) __attribute__((weak));
extern size_t thread_stack_cache_reclaim(size_t max_reclaim) __attribute__((weak));
extern size_t ext2_buffer_cache_shrink(size_t max_buffers) __attribute__((weak));
extern size_t pty_shrink_unused_buffers(void) __attribute__((weak));

/* Fully-empty slabs are returned to PMM the moment they empty (in
 * slab_free_to_cache_locked), so c->free never parks pages and the
 * allocator's arena stays matched to live demand: a balanced workload
 * leaves the PMM free count exactly where it started.  heap_shrink_empty
 * remains for the OOM unwind path and any foreign empty-slabs. */

// Return every completely empty generic slab to PMM. Caller must NOT hold
// any heap_caches[].lock (we take each one in turn). Returns pages freed.
size_t heap_shrink_empty(void) {
  heap_pcpu_flush_all();
  size_t freed = 0;
  uint64_t hhdm = pmm_get_hhdm_offset();
  for (size_t i = 0; i < CACHE_COUNT; i++) {
    struct slab_cache *c = &heap_caches[i];
    spinlock_acquire(&c->lock);
    while (c->free) {
      struct slab *s = c->free;
      c->free = s->next;
      if (c->free)
        c->free->prev = NULL;
      uint64_t phys = (uint64_t)s - hhdm;
      pmm_free_page((void *)phys);
      freed++;
    }
    spinlock_release(&c->lock);
  }
  return freed;
}

// Single bounded reclaim pass run after a first PMM failure, before one
// retry. Never loops: caller retries exactly once.
extern size_t ramdisk_reclaim_pages(size_t target_pages) __attribute__((weak));

void heap_oom_reclaim(void) {
  /* Clean decoded live-root chunks are the cheapest memory to give back:
   * no I/O, no filesystem re-entry, decoded again on demand. */
  if (ramdisk_reclaim_pages)
    ramdisk_reclaim_pages(8192); /* up to 32 MiB */
  if (kmem_cache_shrink_all)
    kmem_cache_shrink_all();
  heap_shrink_empty();
  if (thread_stack_cache_reclaim)
    thread_stack_cache_reclaim(16);
  if (ext2_buffer_cache_shrink)
    ext2_buffer_cache_shrink(32);
  if (pty_shrink_unused_buffers)
    pty_shrink_unused_buffers();
  if (mm_file_cache_reclaim)
    mm_file_cache_reclaim(32);
}

static inline int slab_find_first_free_idx(const struct slab *s) {
  for (int w = 0; w < 4; w++) {
    uint32_t word = s->bitmap[w];
    if (word != 0xFFFFFFFFU) {
      int bit = __builtin_ctz(~word);
      int idx = (w << 5) | bit;
      if (idx < (int)s->total_count)
        return idx;
      return -1;
    }
  }
  return -1;
}

// Allocate a single object from a slab cache (caller must hold c->lock)
static void *slab_alloc_from_cache_locked(struct slab_cache *c) {
  size_t di = heap_dbg_idx(c);

  for (struct slab *s = c->partial; s; s = s->next) {
    int free_idx = slab_find_first_free_idx(s);
    if (free_idx == -1)
      continue;

    BITMAP_SET(s->bitmap, free_idx);
    if (s->free_count > 0)
      s->free_count--;

    if (s->free_count == 0) {
      if (s->prev)
        s->prev->next = s->next;
      else
        c->partial = s->next;
      if (s->next)
        s->next->prev = s->prev;

      s->next = c->full;
      s->prev = NULL;
      if (c->full)
        c->full->prev = s;
      c->full = s;
    }

    if (heap_slab_dbg_on)
      __atomic_add_fetch(
          &heap_slab_dbg[di].alloc_slab, 1, __ATOMIC_RELAXED);

    uint8_t *obj_base = (uint8_t *)s + sizeof(struct slab);
    return (void *)(obj_base + (free_idx * c->obj_size));
  }

  struct slab *s = NULL;
  bool fresh_slab = false;
  if (c->free) {
    s = c->free;
    c->free = s->next;
    if (c->free)
      c->free->prev = NULL;
    s->next = NULL;
    s->prev = NULL;
  } else {
    s = allocate_new_slab(c);
    fresh_slab = true;
    if (!s)
      return NULL;
  }

  s->next = c->partial;
  s->prev = NULL;
  if (c->partial)
    c->partial->prev = s;
  c->partial = s;

  int free_idx = slab_find_first_free_idx(s);
  if (free_idx == -1) {
    if (s->prev)
      s->prev->next = s->next;
    else
      c->partial = s->next;
    if (s->next)
      s->next->prev = s->prev;
    s->next = c->free;
    s->prev = NULL;
    if (c->free)
      c->free->prev = s;
    c->free = s;
    return NULL;
  }

  BITMAP_SET(s->bitmap, free_idx);
  if (s->free_count > 0)
    s->free_count--;

  if (s->free_count == 0) {
    if (s->prev)
      s->prev->next = s->next;
    else
      c->partial = s->next;
    if (s->next)
      s->next->prev = s->prev;

    s->next = c->full;
    s->prev = NULL;
    if (c->full)
      c->full->prev = s;
    c->full = s;
  }

  if (heap_slab_dbg_on)
    __atomic_add_fetch(fresh_slab ? &heap_slab_dbg[di].alloc_new
                                  : &heap_slab_dbg[di].alloc_slab,
                       1, __ATOMIC_RELAXED);

  uint8_t *obj_base = (uint8_t *)s + sizeof(struct slab);
  return (void *)(obj_base + (free_idx * c->obj_size));
}

static void slab_free_to_cache_locked(struct slab_cache *c, struct slab *s, void *ptr) {
  uint64_t page_base = (uint64_t)s;
  uint64_t object_base = page_base + sizeof(struct slab);
  if ((uint64_t)ptr < object_base) {
    kprintf("[WARN] kfree: pointer inside slab metadata ptr=0x%016llX\n",
          (unsigned long long)(uintptr_t)ptr);
    return;
  }
  uint64_t offset = (uint64_t)ptr - object_base;
  if (!slab_slot_aligned(offset, c->obj_size)) {
    kprintf("[WARN] kfree: pointer is not slab-object aligned ptr=0x%016llX\n",
          (unsigned long long)(uintptr_t)ptr);
    return;
  }
  uint32_t idx = (uint32_t)offset / (uint32_t)c->obj_size;
  if (idx >= s->total_count) {
    kprintf("[WARN] kfree: slab object index out of range ptr=0x%016llX\n",
          (unsigned long long)(uintptr_t)ptr);
    return;
  }

  if (!BITMAP_TEST(s->bitmap, idx)) {
    heap_trace_warn_double("inside Slab!", ptr);
    return;
  }

  BITMAP_CLEAR(s->bitmap, idx);
  s->free_count++;

  if (heap_slab_dbg_on)
    __atomic_add_fetch(
        &heap_slab_dbg[heap_dbg_idx(c)].free_slab, 1, __ATOMIC_RELAXED);

  if (s->free_count == s->total_count) {
    /* The slab's last live slot was just released: unlink it from the
     * class lists and hand the frame straight back to PMM instead of
     * parking it on an empty-slab list behind the OOM-only shrink.  A
     * balanced workload therefore returns every page its bursts pulled,
     * within the same burst. */
    if (s->prev)
      s->prev->next = s->next;
    else
      c->partial = s->next;
    if (s->next)
      s->next->prev = s->prev;

    pmm_free_page((void *)((uint64_t)s - pmm_get_hhdm_offset()));
  } else if (s->free_count == 1) {
    if (s->prev)
      s->prev->next = s->next;
    else
      c->full = s->next;
    if (s->next)
      s->next->prev = s->prev;

    s->next = c->partial;
    s->prev = NULL;
    if (c->partial)
      c->partial->prev = s;
    c->partial = s;
  }
}

void heap_pcpu_flush_cpu(uint32_t cpu_id) {
  if (cpu_id >= MAX_CPUS)
    return;

  for (size_t ci = 0; ci < HEAP_PCPU_CLASSES; ci++) {
    struct slab_cache *c = &heap_caches[ci];
    struct heap_pcpu_cache *pcpu = &heap_pcpu_caches[cpu_id][ci];

    spinlock_acquire(&pcpu->lock);
    while (__atomic_load_n(&pcpu->active, __ATOMIC_ACQUIRE)) {
      __asm__ volatile("pause" ::: "memory");
    }

    uint32_t count = pcpu->count;
    if (count == 0) {
      spinlock_release(&pcpu->lock);
      continue;
    }

    void *flush_batch[HEAP_PCPU_CAPACITY];
    for (uint32_t i = 0; i < count; i++) {
      flush_batch[i] = pcpu->entries[i];
    }
    pcpu->count = 0;
    spinlock_release(&pcpu->lock);

    spinlock_acquire(&c->lock);
    for (uint32_t i = 0; i < count; i++) {
      void *ptr = flush_batch[i];
      struct slab *s = (struct slab *)((uint64_t)ptr & ~0xFFFULL);
      if (heap_slab_dbg_on)
        __atomic_sub_fetch(&heap_slab_dbg[ci].free_park, 1, __ATOMIC_RELAXED);
      slab_free_to_cache_locked(c, s, ptr);
    }
    spinlock_release(&c->lock);
  }
}

void heap_pcpu_flush_all(void) {
  for (uint32_t c = 0; c < MAX_CPUS; c++) {
    heap_pcpu_flush_cpu(c);
  }
}

void *heap_slab_alloc(size_t size) {
  return heap_slab_alloc_at(size, __builtin_return_address(0));
}

void *heap_slab_alloc_at(size_t size, void *caller) {
  int cache_idx = heap_cache_index(size);
  if (__builtin_expect(cache_idx < 0, 0))
    return NULL;

  if (__builtin_expect(heap_slab_dbg_on, 0))
    heap_site_record(cache_idx, caller);

  /* Fast path: Per-CPU local magazine for small objects (<= 256 bytes) */
  if (cache_idx < HEAP_PCPU_CLASSES && heap_initialized) {
    hal_irq_state_t flags = hal_irq_save();
    struct cpu_info *cpu = cpu_get_current();
    if (cpu && cpu->cpu_id < MAX_CPUS) {
      struct heap_pcpu_cache *pcpu = &heap_pcpu_caches[cpu->cpu_id][cache_idx];
      if (__builtin_expect(!spinlock_is_locked(&pcpu->lock), 1)) {
        __atomic_store_n(&pcpu->active, 1, __ATOMIC_SEQ_CST);
        if (__builtin_expect(!spinlock_is_locked(&pcpu->lock), 1)) {
          if (pcpu->count > 0) {
            void *obj = pcpu->entries[--pcpu->count];
            __atomic_store_n(&pcpu->active, 0, __ATOMIC_RELEASE);
            if (heap_slab_dbg_on)
              __atomic_add_fetch(
                  &heap_slab_dbg[cache_idx].alloc_pcpu, 1, __ATOMIC_RELAXED);
            hal_irq_restore(flags);
            return obj;
          }
        }
        __atomic_store_n(&pcpu->active, 0, __ATOMIC_RELEASE);
      }
    }
    hal_irq_restore(flags);
  }

  struct slab_cache *c = &heap_caches[cache_idx];

  spinlock_acquire(&c->lock);
  void *ptr = slab_alloc_from_cache_locked(c);
  spinlock_release(&c->lock);
  if (!ptr) {
    heap_oom_reclaim();
    spinlock_acquire(&c->lock);
    ptr = slab_alloc_from_cache_locked(c);
    spinlock_release(&c->lock);
    if (!ptr)
      return NULL;
  }

  return ptr;
}

bool heap_slab_free(void *ptr, uint64_t page_base) {
  struct slab *s = (struct slab *)page_base;
  struct slab_cache *c = s->cache;
  uintptr_t cache_addr = (uintptr_t)c;
  uintptr_t cache_start = (uintptr_t)&heap_caches[0];
  uintptr_t cache_end = (uintptr_t)&heap_caches[CACHE_COUNT];

  if (cache_addr < cache_start || cache_addr >= cache_end ||
      (cache_addr - cache_start) % sizeof(heap_caches[0]) != 0) {
    kprintf("[WARN] kfree: slab points outside the generic caches ptr=0x%016llX\n",
          (unsigned long long)(uintptr_t)ptr);
    return false;
  }
  int cache_idx = (int)((cache_addr - cache_start) / sizeof(heap_caches[0]));

  /* Fast path: Per-CPU local magazine for small objects (<= 256 bytes) */
  if (cache_idx < HEAP_PCPU_CLASSES && heap_initialized) {
    uint64_t object_base = page_base + sizeof(struct slab);
    if (__builtin_expect((uint64_t)ptr < object_base, 0)) {
      kprintf("[WARN] kfree: pointer inside slab metadata ptr=0x%016llX\n",
            (unsigned long long)(uintptr_t)ptr);
      return false;
    }
    uint64_t offset = (uint64_t)ptr - object_base;
    if (__builtin_expect(!slab_slot_aligned(offset, c->obj_size), 0)) {
      kprintf("[WARN] kfree: pointer is not slab-object aligned ptr=0x%016llX\n",
            (unsigned long long)(uintptr_t)ptr);
      return false;
    }
    /* The offset is a multiple of the size, so this needs no division. */
    if (__builtin_expect(offset >= (uint64_t)s->total_count * c->obj_size, 0)) {
      kprintf("[WARN] kfree: slab object index out of range ptr=0x%016llX\n",
            (unsigned long long)(uintptr_t)ptr);
      return false;
    }

    hal_irq_state_t flags = hal_irq_save();
    struct cpu_info *cpu = cpu_get_current();
    if (cpu && cpu->cpu_id < MAX_CPUS) {
      struct heap_pcpu_cache *pcpu = &heap_pcpu_caches[cpu->cpu_id][cache_idx];
      if (__builtin_expect(!spinlock_is_locked(&pcpu->lock), 1)) {
        __atomic_store_n(&pcpu->active, 1, __ATOMIC_SEQ_CST);
        if (__builtin_expect(!spinlock_is_locked(&pcpu->lock), 1)) {
          /* Intercept immediate double-frees in local magazine if debug is enabled */
          if (__builtin_expect(heap_slab_dbg_on, 0)) {
            for (uint32_t i = 0; i < pcpu->count; i++) {
              if (pcpu->entries[i] == ptr) {
                __atomic_store_n(&pcpu->active, 0, __ATOMIC_RELEASE);
                heap_trace_warn_double("in per-CPU freelist!", ptr);
                hal_irq_restore(flags);
                return true;
              }
            }
          }

          if (pcpu->count < HEAP_PCPU_CAPACITY) {
            pcpu->entries[pcpu->count++] = ptr;
            __atomic_store_n(&pcpu->active, 0, __ATOMIC_RELEASE);
            if (heap_slab_dbg_on)
              __atomic_add_fetch(
                  &heap_slab_dbg[cache_idx].free_park, 1, __ATOMIC_RELAXED);
            hal_irq_restore(flags);
            return true;
          }

          /* Magazine is full: pop HEAP_PCPU_BATCH entries to drain */
          void *drain_batch[HEAP_PCPU_BATCH];
          for (int i = 0; i < HEAP_PCPU_BATCH; i++) {
            drain_batch[i] = pcpu->entries[--pcpu->count];
          }
          pcpu->entries[pcpu->count++] = ptr;
          __atomic_store_n(&pcpu->active, 0, __ATOMIC_RELEASE);
          if (heap_slab_dbg_on)
            __atomic_add_fetch(
                &heap_slab_dbg[cache_idx].free_park, 1, __ATOMIC_RELAXED);
          hal_irq_restore(flags);

          /* Drain batch back to slab lists under class lock */
          spinlock_acquire(&c->lock);
          for (int i = 0; i < HEAP_PCPU_BATCH; i++) {
            void *dptr = drain_batch[i];
            struct slab *ds = (struct slab *)((uint64_t)dptr & ~0xFFFULL);
            if (heap_slab_dbg_on)
              __atomic_sub_fetch(
                  &heap_slab_dbg[cache_idx].free_park, 1, __ATOMIC_RELAXED);
            slab_free_to_cache_locked(c, ds, dptr);
          }
          spinlock_release(&c->lock);
          return true;
        }
        pcpu->active = 0;
      }
    }
    hal_irq_restore(flags);
  }

  /* Fallback: direct delivery to slab under lock */
  spinlock_acquire(&c->lock);
  slab_free_to_cache_locked(c, s, ptr);
  spinlock_release(&c->lock);
  return true;
}

size_t heap_slab_ksize(const void *ptr, uint64_t page_base) {
  struct slab *s = (struct slab *)page_base;
  uint64_t object_base = page_base + sizeof(struct slab);
  if ((uint64_t)ptr < object_base)
    return 0;
  uint64_t offset = (uint64_t)ptr - object_base;
  if (!slab_slot_aligned(offset, s->cache->obj_size))
    return 0;
  uint32_t idx = offset / s->cache->obj_size;
  if (idx >= s->total_count)
    return 0;
  return s->cache->obj_size;
}

static void heap_u64_to_str(uint64_t val, char *buf) {
  if (val == 0) {
    buf[0] = '0';
    buf[1] = '\0';
    return;
  }
  char temp[32];
  int i = 0;
  while (val > 0) {
    temp[i++] = (val % 10) + '0';
    val /= 10;
  }
  int j = 0;
  while (i > 0) {
    buf[j++] = temp[--i];
  }
  buf[j] = '\0';
}

/* Bounded append for heap info strings: the caller supplies the real
 * buffer size, so a new slab class or report row can never push the
 * output past the caller's allocation (the old strcat() form had no
 * bound at all, and the tail snprintf used 4096-end, which underflows
 * if end ever passes 4096). */
static void heap_info_append(char *buf, size_t buf_size, const char *s) {
  size_t len = strlen(buf);
  if (len + 1 >= buf_size)
    return;
  strncat(buf, s, buf_size - len - 1);
}

void heap_slab_get_info(char *buf, size_t buf_size) {
  char num_buf[32];
  heap_info_append(buf, buf_size, "Slab Statistics:\n");
  heap_info_append(buf, buf_size, "  Size | Total Slabs | Total Objs | Free Objs\n");
  heap_info_append(buf, buf_size, "-------|-------------|------------|-----------\n");

  for (size_t i = 0; i < CACHE_COUNT; i++) {
    struct slab_cache *c = &heap_caches[i];
    spinlock_acquire(&c->lock);
    uint32_t total_slabs = 0;
    uint32_t total_objs = 0;
    uint32_t free_objs = 0;

    for (struct slab *s = c->partial; s; s = s->next) {
      total_slabs++;
      total_objs += s->total_count;
      free_objs += s->free_count;
    }
    for (struct slab *s = c->full; s; s = s->next) {
      total_slabs++;
      total_objs += s->total_count;
      free_objs += s->free_count;
    }
    for (struct slab *s = c->free; s; s = s->next) {
      total_slabs++;
      total_objs += s->total_count;
      free_objs += s->free_count;
    }

    heap_info_append(buf, buf_size, "  ");
    heap_u64_to_str(c->obj_size, num_buf);
    heap_info_append(buf, buf_size, num_buf);
    int pad = 5 - (int)strlen(num_buf);
    while (pad-- > 0)
      heap_info_append(buf, buf_size, " ");
    heap_info_append(buf, buf_size, "| ");

    heap_u64_to_str(total_slabs, num_buf);
    heap_info_append(buf, buf_size, num_buf);
    pad = 12 - (int)strlen(num_buf);
    while (pad-- > 0)
      heap_info_append(buf, buf_size, " ");
    heap_info_append(buf, buf_size, "| ");

    heap_u64_to_str(total_objs, num_buf);
    heap_info_append(buf, buf_size, num_buf);
    pad = 11 - (int)strlen(num_buf);
    while (pad-- > 0)
      heap_info_append(buf, buf_size, " ");
    heap_info_append(buf, buf_size, "| ");

    heap_u64_to_str(free_objs, num_buf);
    heap_info_append(buf, buf_size, num_buf);
    heap_info_append(buf, buf_size, "\n");
    spinlock_release(&c->lock);
  }

  struct heap_site_entry snap[HEAP_SITE_SLOTS];
  hal_irq_state_t flags = hal_irq_save();
  spinlock_acquire(&heap_site_lock);
  memcpy(snap, heap_sites, sizeof(snap));
  spinlock_release(&heap_site_lock);
  hal_irq_restore(flags);

  for (int pass = 0; pass < 2; pass++) {
    heap_info_append(buf, buf_size, pass == 0 ? "\nTop 64B Callers:\n" : "\nTop 1024B Callers:\n");
    for (int top = 0; top < 8; top++) {
      int best = -1;
      uint64_t best_cnt = 0;
      for (int i = 0; i < HEAP_SITE_SLOTS; i++) {
        uint64_t cnt = pass == 0 ? snap[i].count64 : snap[i].count1024;
        if (snap[i].caller && cnt > best_cnt) {
          best = i;
          best_cnt = cnt;
        }
      }
      if (best < 0)
        break;
      char hex_buf[24];
      heap_u64_to_hex(snap[best].caller, hex_buf);
      heap_info_append(buf, buf_size, "  ");
      heap_info_append(buf, buf_size, hex_buf);
      heap_info_append(buf, buf_size, " count=");
      heap_u64_to_str(best_cnt, num_buf);
      heap_info_append(buf, buf_size, num_buf);
      heap_info_append(buf, buf_size, "\n");
      if (pass == 0)
        snap[best].count64 = 0;
      else
        snap[best].count1024 = 0;
    }
  }
}

uint64_t heap_slab_total_slabs(void) {
  uint64_t total = 0;
  for (size_t i = 0; i < CACHE_COUNT; i++) {
    struct slab_cache *c = &heap_caches[i];
    spinlock_acquire(&c->lock);
    for (struct slab *s = c->partial; s; s = s->next) total++;
    for (struct slab *s = c->full; s; s = s->next) total++;
    for (struct slab *s = c->free; s; s = s->next) total++;
    spinlock_release(&c->lock);
  }
  return total;
}

uint64_t heap_slab_free_slabs(void) {
  uint64_t total = 0;
  for (size_t i = 0; i < CACHE_COUNT; i++) {
    struct slab_cache *c = &heap_caches[i];
    spinlock_acquire(&c->lock);
    for (struct slab *s = c->free; s; s = s->next) total++;
    spinlock_release(&c->lock);
  }
  return total;
}
