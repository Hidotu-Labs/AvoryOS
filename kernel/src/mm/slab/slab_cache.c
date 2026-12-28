//  Named Object Slab Cache Allocator — Implementation
//
//  Each kmem_cache manages slabs (single 4KB pages) containing fixed-size
//  objects. Objects within a slab are tracked by a 128-bit bitmap. Slabs
//  transition between three lists:
//
//     free ──▶ partial ──▶ full
//           ◀──         ◀──
//
//  On alloc: pop from this CPU's magazine, else pick from partial (O(1) bitmap
//            scan), fallback to free, then allocate a new slab page from PMM.
//  On free:  push to this CPU's magazine; a full one drains to the slabs.
//
//  Lock order: slab_global_lock (registry) → cache lock (slab lists, totals).
//  A magazine lock may nest in the former and is dropped before the latter.

#include <ascension/mm/slab_cache.h>
#include "../console/console.h"
#include "../console/klog.h"
#include "../lib/string.h"
#include "../lock/spinlock.h"
#include "../smp/smp.h"
#include <ascension/mm/pmm.h>

#define PHYS_TO_VIRT(p) ((void *)((uint64_t)(p) + pmm_get_hhdm_offset()))

#define BITMAP_SET(bmp, i) ((bmp)[(i) / 32] |= (1U << ((i) % 32)))
#define BITMAP_CLEAR(bmp, i) ((bmp)[(i) / 32] &= ~(1U << ((i) % 32)))
#define BITMAP_TEST(bmp, i) (((bmp)[(i) / 32] & (1U << ((i) % 32))) != 0)

// Global State

static spinlock_t slab_global_lock = SPINLOCK_INIT;

static kmem_cache_t cache_pool[SLAB_CACHE_MAX_CACHES];
static bool cache_used[SLAB_CACHE_MAX_CACHES];
static int cache_count = 0;
static spinlock_t cache_locks[SLAB_CACHE_MAX_CACHES] = {
    [0 ... SLAB_CACHE_MAX_CACHES - 1] = SPINLOCK_INIT};

#define SLAB_MAGAZINE_CAPACITY 8
#define MAGAZINE_BATCH 4 // Objects returned to the slabs when one is full

// A magazine needs a reservation while it may hold objects, which bounds the
// pages that parked objects can pin. Enough for every cache on four CPUs, so
// caches made early at boot cannot leave the GPU drivers without any.
#define SLAB_MAGAZINE_BUDGET (4 * SLAB_CACHE_MAX_CACHES)

// Same protocol as heap_pcpu_cache: the owning CPU sets `active` with
// interrupts masked; a flusher on any CPU takes `lock` and waits for !active.
struct slab_magazine {
  uintptr_t refs[SLAB_MAGAZINE_CAPACITY]; // slab page address | slot
  uint64_t allocs; // Not yet added to the cache totals; flushes are rare
  uint64_t frees;
  uint32_t count;
  bool reserved;
  volatile uint32_t active;
  spinlock_t lock;
} __attribute__((aligned(64)));

static struct slab_magazine magazines[MAX_CPUS][SLAB_CACHE_MAX_CACHES];
static uint32_t magazines_reserved;

// Pre-built Kernel Object Caches

kmem_cache_t *thread_cache = NULL;
kmem_cache_t *vfs_node_cache = NULL;
kmem_cache_t *vma_cache = NULL;

// Unlink a slab from a doubly-linked list
static void slab_unlink(struct slab_page **head, struct slab_page *s) {
  if (s->prev)
    s->prev->next = s->next;
  else
    *head = s->next;
  if (s->next)
    s->next->prev = s->prev;
  s->next = NULL;
  s->prev = NULL;
}

// Push a slab to the front of a list
static void slab_push(struct slab_page **head, struct slab_page *s) {
  s->next = *head;
  s->prev = NULL;
  if (*head)
    (*head)->prev = s;
  *head = s;
}

static inline spinlock_t *cache_lock(kmem_cache_t *cache) {
  return &cache_locks[cache - cache_pool];
}

static inline void *slab_object(kmem_cache_t *cache, struct slab_page *s,
                                uint32_t idx) {
  return (uint8_t *)s + cache->object_offset + idx * cache->obj_aligned;
}

// Allocate & initialize a new slab page for a cache. The whole page is
// cleared: a caller that forgets to initialize a field must not see old data.
static struct slab_page *slab_page_alloc(kmem_cache_t *cache) {
  void *frame = pmm_alloc_page();
  if (!frame)
    return NULL;

  struct slab_page *s = (struct slab_page *)PHYS_TO_VIRT(frame);
  memset(s, 0, PAGE_SIZE);

  s->magic = SLAB_PAGE_MAGIC;
  s->cache_index = cache - cache_pool;
  s->total_count = cache->objs_per_slab;
  s->free_count = s->total_count;

  cache->total_slabs++;
  return s;
}

/* Slab frames are allocated through the direct map. Release them without
 * walking the current process's page tables. Caller holds the cache lock. */
static void slab_page_release(kmem_cache_t *cache, struct slab_page *page) {
  cache->total_slabs--;
  page->magic = 0; // kfree() trusts the magic: a late double free must miss
  pmm_free_page((void *)((uint64_t)page - pmm_get_hhdm_offset()));
}

static int slab_find_free_slot(const struct slab_page *s) {
  for (int w = 0; w < 4; w++) {
    if (s->bitmap[w] != 0xFFFFFFFFU) {
      int idx = w * 32 + __builtin_ctz(~s->bitmap[w]);
      return idx < s->total_count ? idx : -1;
    }
  }
  return -1;
}

// Take one object from the slabs. Caller holds the cache lock.
static void *slab_take(kmem_cache_t *cache) {
  struct slab_page *s;
  int idx = -1;

  // Skip a full or corrupt partial slab instead of failing on it.
  for (s = cache->slabs_partial; s; s = s->next) {
    idx = slab_find_free_slot(s);
    if (idx >= 0)
      break;
  }

  if (!s) {
    s = cache->slabs_free;
    if (s)
      slab_unlink(&cache->slabs_free, s);
    else
      s = slab_page_alloc(cache);
    if (!s)
      return NULL;
    idx = slab_find_free_slot(s);
    if (idx < 0) {
      // Corrupt: park it for a later shrink, never hand out a duplicate.
      slab_push(&cache->slabs_free, s);
      return NULL;
    }
    slab_push(&cache->slabs_partial, s);
  }

  BITMAP_SET(s->bitmap, idx);
  __atomic_fetch_and(&s->freed[idx / 32], ~(1U << (idx % 32)),
                     __ATOMIC_RELAXED);
  if (--s->free_count == 0) {
    slab_unlink(&cache->slabs_partial, s);
    slab_push(&cache->slabs_full, s);
  }
  return slab_object(cache, s, idx);
}

// Give one slot back to its slab. Caller holds the cache lock.
static void slab_put(kmem_cache_t *cache, uintptr_t ref) {
  struct slab_page *s = (struct slab_page *)(ref & ~0xFFFULL);
  uint32_t idx = ref & 0xFFF;

  BITMAP_CLEAR(s->bitmap, idx);
  if (++s->free_count == 1) {
    slab_unlink(&cache->slabs_full, s);
    slab_push(&cache->slabs_partial, s);
  }
  if (s->free_count == s->total_count) {
    // Return the frame right away: parked empty slabs would look like drift
    // to any workload measured between clean states.
    slab_unlink(&cache->slabs_partial, s);
    slab_page_release(cache, s);
  }
}

// Per-CPU magazines

static void slab_magazine_release(void) {
  __atomic_fetch_sub(&magazines_reserved, 1, __ATOMIC_RELAXED);
}

static bool slab_magazine_reserve(void) {
  // Plain check first: once the budget is used up, every free comes here.
  if (__atomic_load_n(&magazines_reserved, __ATOMIC_RELAXED) >=
      SLAB_MAGAZINE_BUDGET)
    return false;
  if (__atomic_fetch_add(&magazines_reserved, 1, __ATOMIC_RELAXED) <
      SLAB_MAGAZINE_BUDGET)
    return true;
  slab_magazine_release();
  return false;
}

// Caller has masked interrupts and keeps them masked until magazine_leave().
static inline struct slab_magazine *magazine_enter(kmem_cache_t *cache) {
  struct cpu_info *cpu = cpu_get_current();
  if (!cpu || cpu->cpu_id >= MAX_CPUS)
    return NULL;

  struct slab_magazine *m = &magazines[cpu->cpu_id][cache - cache_pool];
  __atomic_store_n(&m->active, 1, __ATOMIC_SEQ_CST);
  if (__builtin_expect(!spinlock_is_locked(&m->lock), 1))
    return m;
  __atomic_store_n(&m->active, 0, __ATOMIC_RELEASE);
  return NULL;
}

static inline void magazine_leave(struct slab_magazine *m) {
  __atomic_store_n(&m->active, 0, __ATOMIC_RELEASE);
}

static void *magazine_pop(kmem_cache_t *cache) {
  void *obj = NULL;
  hal_irq_state_t flags = hal_irq_save();
  struct slab_magazine *m = magazine_enter(cache);
  if (m) {
    if (m->count) {
      uintptr_t ref = m->refs[--m->count];
      struct slab_page *s = (struct slab_page *)(ref & ~0xFFFULL);
      uint32_t idx = ref & 0xFFF;
      __atomic_fetch_and(&s->freed[idx / 32], ~(1U << (idx % 32)),
                         __ATOMIC_RELAXED);
      m->allocs++;
      obj = slab_object(cache, s, idx);
    }
    magazine_leave(m);
  }
  hal_irq_restore(flags);
  return obj;
}

static bool magazine_push(kmem_cache_t *cache, uintptr_t ref) {
  uintptr_t drain[MAGAZINE_BATCH];
  bool pushed = false, full = false;
  hal_irq_state_t flags = hal_irq_save();
  struct slab_magazine *m = magazine_enter(cache);
  if (m) {
    if (!m->reserved)
      m->reserved = slab_magazine_reserve();
    if (m->reserved) {
      full = m->count == SLAB_MAGAZINE_CAPACITY;
      if (full) {
        // Drain the oldest objects; the newest are still in this CPU's cache.
        m->count -= MAGAZINE_BATCH;
        for (uint32_t i = 0; i < MAGAZINE_BATCH; i++)
          drain[i] = m->refs[i];
        for (uint32_t i = 0; i < m->count; i++)
          m->refs[i] = m->refs[i + MAGAZINE_BATCH];
      }
      m->refs[m->count++] = ref;
      m->frees++;
      pushed = true;
    }
    magazine_leave(m);
  }
  hal_irq_restore(flags);

  if (full) {
    spinlock_acquire(cache_lock(cache));
    for (uint32_t i = 0; i < MAGAZINE_BATCH; i++)
      slab_put(cache, drain[i]);
    spinlock_release(cache_lock(cache));
  }
  return pushed;
}

// Empty the cache's magazines on every CPU and bring its totals up to date.
// Caller holds no magazine or cache lock.
static void magazine_flush(kmem_cache_t *cache) {
  for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
    struct slab_magazine *m = &magazines[cpu][cache - cache_pool];
    uintptr_t refs[SLAB_MAGAZINE_CAPACITY];

    // Without a reservation there are neither objects nor counts.
    if (!__atomic_load_n(&m->reserved, __ATOMIC_ACQUIRE))
      continue;

    spinlock_acquire(&m->lock);
    while (__atomic_load_n(&m->active, __ATOMIC_ACQUIRE))
      spinlock_relax();
    uint32_t count = m->count;
    uint64_t allocs = m->allocs, frees = m->frees;
    for (uint32_t i = 0; i < count; i++)
      refs[i] = m->refs[i];
    m->count = m->allocs = m->frees = 0;
    if (m->reserved)
      slab_magazine_release();
    m->reserved = false;
    spinlock_release(&m->lock);

    spinlock_acquire(cache_lock(cache));
    cache->total_allocs += allocs;
    cache->total_frees += frees;
    cache->active_objects += allocs - frees;
    for (uint32_t i = 0; i < count; i++)
      slab_put(cache, refs[i]);
    spinlock_release(cache_lock(cache));
  }
}

// Public API

void slab_cache_init(void) {
  memset(cache_pool, 0, sizeof(cache_pool));
  memset(cache_used, 0, sizeof(cache_used));
  cache_count = 0;

  // Forward-declare sizes — we need the actual struct sizes.
  // We use extern sizeof helpers that each subsystem provides,
  // but for bootstrap we use conservative estimates that get
  // overridden when the subsystem calls kmem_cache_create.

  kprintf("%s", ("[SLAB] Named object slab cache subsystem initialized.\n"));
}

kmem_cache_t *kmem_cache_create(const char *name, size_t obj_size,
                                size_t alignment, void (*ctor)(void *),
                                void (*dtor)(void *)) {
  if (!name || obj_size == 0)
    return NULL;
  if (alignment == 0)
    alignment = 8;
  if ((alignment & (alignment - 1)) || alignment > PAGE_SIZE ||
      obj_size > SIZE_MAX - (alignment - 1))
    return NULL;
  // Round obj_size up to alignment
  size_t aligned_size = (obj_size + alignment - 1) & ~(alignment - 1);
  // Minimum 16 bytes per object
  if (aligned_size < 16)
    aligned_size = 16;
  size_t object_offset =
      (sizeof(struct slab_page) + alignment - 1) & ~(alignment - 1);
  if (object_offset >= PAGE_SIZE || aligned_size > PAGE_SIZE - object_offset)
    return NULL;

  spinlock_acquire(&slab_global_lock);

  // Find a free slot
  int slot = -1;
  for (int i = 0; i < SLAB_CACHE_MAX_CACHES; i++) {
    if (!cache_used[i]) {
      slot = i;
      break;
    }
  }

  if (slot == -1) {
    spinlock_release(&slab_global_lock);
    kprintf("%s", ("[SLAB] ERROR: Cache registry full!\n"));
    return NULL;
  }

  kmem_cache_t *c = &cache_pool[slot];
  memset(c, 0, sizeof(*c));

  // Copy name
  int i = 0;
  while (name[i] && i < SLAB_CACHE_NAME_MAX - 1) {
    c->name[i] = name[i];
    i++;
  }
  c->name[i] = '\0';

  c->obj_size = obj_size;
  c->obj_aligned = aligned_size;
  c->alignment = alignment;
  c->object_offset = object_offset;
  c->ctor = ctor;
  c->dtor = dtor;

  // Calculate objects per slab
  size_t usable = PAGE_SIZE - object_offset;
  c->objs_per_slab = usable / aligned_size;
  if (c->objs_per_slab > 128)
    c->objs_per_slab = 128;
  if (c->objs_per_slab == 0) {
    spinlock_release(&slab_global_lock);
    kprintf("%s", ("[SLAB] ERROR: Object too large for single-page slab: "));
    kprintf("%s", (name));
    kprintf("%s", ("\n"));
    return NULL;
  }

  cache_used[slot] = true;
  cache_count++;

  spinlock_release(&slab_global_lock);

  kprintf("%s", ("[SLAB] Created cache '"));
  kprintf("%s", (c->name));
  kprintf("%s", ("': obj_size="));
  kprintf("%llu", (unsigned long long)(obj_size));
  kprintf("%s", (" aligned="));
  kprintf("%llu", (unsigned long long)(aligned_size));
  kprintf("%s", (" per_slab="));
  kprintf("%llu", (unsigned long long)(c->objs_per_slab));
  kprintf("%s", ("\n"));

  return c;
}

static void slab_release_empty(kmem_cache_t *cache) {
  magazine_flush(cache);
  spinlock_acquire(cache_lock(cache));
  while (cache->slabs_free) {
    struct slab_page *page = cache->slabs_free;
    slab_unlink(&cache->slabs_free, page);
    slab_page_release(cache, page);
  }
  spinlock_release(cache_lock(cache));
}

void kmem_cache_destroy(kmem_cache_t *cache) {
  if (!cache)
    return;

  spinlock_acquire(&slab_global_lock);
  magazine_flush(cache); // Parked objects are not active

  if (cache->active_objects > 0) {
    kprintf("%s", ("[SLAB] WARNING: Destroying cache '"));
    kprintf("%s", (cache->name));
    kprintf("%s", ("' with "));
    kprintf("%llu", (unsigned long long)(cache->active_objects));
    kprintf("%s", (" active objects!\n"));
  }

  // Find slot and release its empty frames before recycling it.
  for (int i = 0; i < SLAB_CACHE_MAX_CACHES; i++) {
    if (&cache_pool[i] == cache && cache_used[i]) {
      slab_release_empty(cache);
      if (cache->active_objects)
        break;
      cache_used[i] = false;
      cache_count--;
      break;
    }
  }

  spinlock_release(&slab_global_lock);
}

void *kmem_cache_alloc(kmem_cache_t *cache) {
  if (!cache)
    return NULL;

  void *obj = magazine_pop(cache);

  // Bounded retry: first PMM failure shrinks empty slabs elsewhere, then
  // tries exactly once more. Never loops (shrink makes no progress when
  // every cache is fully used).
  for (int attempt = 0; !obj && attempt < 2; attempt++) {
    if (attempt)
      kmem_cache_shrink_all();
    spinlock_acquire(cache_lock(cache));
    obj = slab_take(cache);
    if (obj) {
      cache->total_allocs++;
      cache->active_objects++;
    }
    spinlock_release(cache_lock(cache));
  }

  // Call constructor outside the lock.
  if (obj && cache->ctor)
    cache->ctor(obj);
  return obj;
}

// Slot of an object, or -1 for a pointer that is not an object of the cache.
static int slab_object_slot(kmem_cache_t *cache, struct slab_page *s,
                            const void *obj) {
  uint32_t offset = (uint64_t)obj & 0xFFF;
  if (offset < cache->object_offset) {
    kprintf("%s", ("[SLAB] ERROR: Object points inside slab metadata!\n"));
    return -1;
  }
  offset -= cache->object_offset;
  uint32_t size = cache->obj_aligned; // 32-bit division is much cheaper
  uint32_t idx = offset / size;
  if (offset % size != 0) {
    kprintf("%s", ("[SLAB] ERROR: Object is not aligned to its cache!\n"));
    return -1;
  }
  if (idx >= s->total_count) {
    kprintf("%s", ("[SLAB] ERROR: Object index out of range!\n"));
    return -1;
  }
  return idx;
}

void kmem_cache_free(kmem_cache_t *cache, void *obj) {
  if (!cache || !obj)
    return;

  // No lock needed to validate: a live object pins its slab page.
  struct slab_page *s = (struct slab_page *)((uint64_t)obj & ~0xFFFULL);
  if (s->magic != SLAB_PAGE_MAGIC) {
    kprintf("%s", ("[SLAB] ERROR: kmem_cache_free invalid magic! ptr="));
    kprintf("%llu", (unsigned long long)((uint64_t)obj));
    kprintf("%s", ("\n"));
    return;
  }
  if (s->cache_index != cache - cache_pool) {
    kprintf("%s", ("[SLAB] ERROR: Object freed to wrong cache!\n"));
    return;
  }
  int idx = slab_object_slot(cache, s, obj);
  if (idx < 0)
    return;

  // The atomic lets only one of two racing frees through.
  uint32_t bit = 1U << (idx % 32);
  if (!(__atomic_load_n(&s->bitmap[idx / 32], __ATOMIC_RELAXED) & bit) ||
      (__atomic_fetch_or(&s->freed[idx / 32], bit, __ATOMIC_RELAXED) & bit)) {
    kprintf("%s", ("[SLAB] WARNING: Double free detected in cache '"));
    kprintf("%s", (cache->name));
    kprintf("%s", ("'!\n"));
    return;
  }

  if (cache->dtor)
    cache->dtor(obj);

  uintptr_t ref = (uintptr_t)s | idx;
  if (magazine_push(cache, ref))
    return;

  spinlock_acquire(cache_lock(cache));
  cache->total_frees++;
  cache->active_objects--;
  slab_put(cache, ref);
  spinlock_release(cache_lock(cache));
}

static kmem_cache_t *slab_page_cache(const void *obj) {
  struct slab_page *s = (struct slab_page *)((uint64_t)obj & ~0xFFFULL);
  return s->cache_index < SLAB_CACHE_MAX_CACHES ? &cache_pool[s->cache_index]
                                                : NULL;
}

void slab_kfree(void *obj) { kmem_cache_free(slab_page_cache(obj), obj); }

size_t slab_ksize(const void *obj) {
  kmem_cache_t *cache = slab_page_cache(obj);
  return cache ? cache->obj_size : 0;
}

void kmem_cache_shrink(kmem_cache_t *cache) {
  if (!cache)
    return;

  slab_release_empty(cache);
}

// OOM reclaim: release empty slabs from every cache. Used as the single
// bounded retry step by kmem_cache_alloc() (and, via weak symbol, by the
// generic heap in heap.c). Caller must NOT hold any slab lock.
void kmem_cache_shrink_all(void) {
  spinlock_acquire(&slab_global_lock);
  for (int i = 0; i < SLAB_CACHE_MAX_CACHES; i++) {
    if (!cache_used[i])
      continue;
    slab_release_empty(&cache_pool[i]);
  }
  spinlock_release(&slab_global_lock);
}

void kmem_cache_print_all(void) {
  spinlock_acquire(&slab_global_lock);

  kprintf("%s", ("\n═══ Kernel Object Slab Cache Registry ═══\n"));
  kprintf("%s", (
      "Name                  ObjSize  Active   Allocs   Frees    Slabs\n"));
  kprintf("%s", (
      "────────────────────  ───────  ───────  ───────  ───────  ─────\n"));

  for (int i = 0; i < SLAB_CACHE_MAX_CACHES; i++) {
    if (!cache_used[i])
      continue;
    kmem_cache_t *c = &cache_pool[i];
    magazine_flush(c);

    kprintf("%s", (c->name));
    // Pad name to 22 chars
    int nlen = 0;
    while (c->name[nlen])
      nlen++;
    for (int p = nlen; p < 22; p++)
      kprintf("%s", (" "));

    kprintf("%llu", (unsigned long long)(c->obj_size));
    kprintf("%s", ("      "));
    kprintf("%llu", (unsigned long long)(c->active_objects));
    kprintf("%s", ("      "));
    kprintf("%llu", (unsigned long long)(c->total_allocs));
    kprintf("%s", ("      "));
    kprintf("%llu", (unsigned long long)(c->total_frees));
    kprintf("%s", ("      "));
    kprintf("%llu", (unsigned long long)(c->total_slabs));
    kprintf("%s", ("\n"));
  }
  kprintf("%s", ("═══════════════════════════════════════════\n\n"));

  spinlock_release(&slab_global_lock);
}

uint64_t kmem_cache_total_active(void) {
  uint64_t total = 0;
  spinlock_acquire(&slab_global_lock);
  for (int i = 0; i < SLAB_CACHE_MAX_CACHES; i++) {
    if (cache_used[i]) {
      magazine_flush(&cache_pool[i]);
      total += cache_pool[i].active_objects;
    }
  }
  spinlock_release(&slab_global_lock);
  return total;
}

uint64_t kmem_cache_total_slabs(void) {
  uint64_t total = 0;
  spinlock_acquire(&slab_global_lock);
  for (int i = 0; i < SLAB_CACHE_MAX_CACHES; i++) {
    if (cache_used[i]) {
      total += cache_pool[i].total_slabs;
    }
  }
  spinlock_release(&slab_global_lock);
  return total;
}

uint64_t kmem_cache_free_slabs(void) {
  uint64_t total = 0;
  spinlock_acquire(&slab_global_lock);
  for (int i = 0; i < SLAB_CACHE_MAX_CACHES; i++) {
    if (cache_used[i]) {
      spinlock_acquire(&cache_locks[i]);
      for (struct slab_page *s = cache_pool[i].slabs_free; s; s = s->next)
        total++;
      spinlock_release(&cache_locks[i]);
    }
  }
  spinlock_release(&slab_global_lock);
  return total;
}

uint64_t slab_total_pages(void) {
  extern uint64_t heap_slab_total_slabs(void) __attribute__((weak));
  uint64_t total = kmem_cache_total_slabs();
  if (heap_slab_total_slabs)
    total += heap_slab_total_slabs();
  return total;
}

uint64_t slab_reclaimable_pages(void) {
  extern uint64_t heap_slab_free_slabs(void) __attribute__((weak));
  uint64_t total = kmem_cache_free_slabs();
  if (heap_slab_free_slabs)
    total += heap_slab_free_slabs();
  return total;
}
