#include "drivers/storage/block.h"
#include "lib/string.h"
#include "lock/spinlock.h"
#include "lz4.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/zram.h>

struct packed_page {
  void *phys;
  struct packed_page *prev, *next;
  uint64_t free_mask;
  uint16_t size, bin;
};
/* 64-byte size classes, 64..2048 bytes: a compressed page is rounded up by
 * at most 63 bytes instead of up to 2x. */
#define PACKED_CLASSES 32
static struct packed_page *partial[PACKED_CLASSES];
#define PACKED_CHARGE (4096 + 64)      /* frame plus descriptor slab object */
struct slot {
  /* Compressed data lives inside one pool frame, so a byte offset is
   * enough to locate it. A zero length instead selects the repeated word. */
  union {
    struct packed_page *pool;
    uint64_t same;
  };
  uint32_t refs;
  union {
    uint32_t next;
    struct {
      uint16_t length;
      uint16_t offset;
    };
  };
};
_Static_assert(sizeof(struct slot) == 16, "zram slot footprint");
#define ZRAM_SLOT_CHUNK_SHIFT 8u
#define ZRAM_SLOT_CHUNK_SIZE (1u << ZRAM_SLOT_CHUNK_SHIFT) /* 256 slots = 4 KiB */
#define ZRAM_SLOT_CHUNK_MASK (ZRAM_SLOT_CHUNK_SIZE - 1u)
#define ZRAM_SLOT_MAX_CHUNKS ((524288u >> ZRAM_SLOT_CHUNK_SHIFT) + 1u)
static struct slot *slot_chunks[ZRAM_SLOT_MAX_CHUNKS];
static uint32_t allocated_chunks;
static uint32_t count, free_head;

static inline struct slot *slot_ptr(uint32_t id) {
  if (!id || id > count)
    return NULL;
  struct slot *chunk =
      __atomic_load_n(&slot_chunks[id >> ZRAM_SLOT_CHUNK_SHIFT], __ATOMIC_ACQUIRE);
  return chunk ? &chunk[id & ZRAM_SLOT_CHUNK_MASK] : NULL;
}
static spinlock_t lock = SPINLOCK_INIT;
static struct zram_stats stats;
static uint64_t rejected;

/* A stopping area still serves the slots it holds but accepts no new pages;
 * swapoff keeps it in that state while it reads them back. */
enum { AREA_OFF, AREA_ON, AREA_STOPPING };
#define ZRAM_DEFAULT_PRIO 100
#define DISK_DEFAULT_PRIO (-2)
static uint32_t zram_state;              /* writes hold lock */
static uint32_t zram_busy;               /* slots off the free list; lock */
static int zram_prio = ZRAM_DEFAULT_PRIO;

/* Disk-backed swap partition (slot IDs have DISK_SWAP_BIT set). */
#define DISK_SWAP_BIT 0x80000000U
#define DISK_SWAP_MAX_PAGES 1048576U /* up to 4 GiB per swap partition */
static struct block_device *disk_dev;
static uint32_t disk_pages;
static uint32_t disk_used;
static uint32_t disk_spp; /* sectors per 4 KiB page */
static uint32_t disk_hint;
static uint32_t *disk_refs;
static uint64_t *disk_bitmap;
static spinlock_t disk_lock = SPINLOCK_INIT;
static uint32_t disk_state; /* writes hold disk_lock */
static int disk_prio = DISK_DEFAULT_PRIO;

static uint32_t disk_store_page(const void *page) {
  if (__atomic_load_n(&disk_state, __ATOMIC_ACQUIRE) != AREA_ON)
    return 0;
  spinlock_acquire(&disk_lock);
  if (disk_state != AREA_ON) {
    spinlock_release(&disk_lock);
    return 0;
  }
  uint32_t words = (disk_pages + 64) / 64;
  uint32_t found = 0;
  for (uint32_t pass = 0; pass < words && !found; pass++) {
    uint32_t w = (disk_hint + pass) % words;
    uint64_t free_bits = ~disk_bitmap[w];
    if (!free_bits)
      continue;
    while (free_bits) {
      unsigned bit = (unsigned)__builtin_ctzll(free_bits);
      uint32_t idx = w * 64 + bit;
      if (idx >= 1 && idx <= disk_pages) {
        disk_bitmap[w] |= (1ull << bit);
        disk_hint = w;
        disk_used++;
        __atomic_store_n(&disk_refs[idx], 1, __ATOMIC_RELEASE);
        found = idx;
        break;
      }
      free_bits &= ~(1ull << bit);
    }
  }
  struct block_device *dev = disk_dev;
  uint32_t spp = disk_spp;
  spinlock_release(&disk_lock);

  if (!found)
    return 0;

  if (dev->write_sectors(dev, (uint64_t)found * spp, spp, page) != 0) {
    spinlock_acquire(&disk_lock);
    __atomic_store_n(&disk_refs[found], 0, __ATOMIC_RELEASE);
    disk_bitmap[found / 64] &= ~(1ull << (found % 64));
    if (disk_used > 0)
      disk_used--;
    spinlock_release(&disk_lock);
    return 0;
  }
  /* The fault handler looks for swap entries only while this is nonzero. */
  __atomic_add_fetch(&zram_stored_pages_hint, 1, __ATOMIC_RELAXED);
  return DISK_SWAP_BIT | found;
}

static int disk_activate(struct block_device *dev, int prio) {
  if (!dev->read_sectors || !dev->write_sectors || dev->sector_size == 0)
    return -22; /* EINVAL */
  if (4096 % dev->sector_size != 0)
    return -22; /* EINVAL */
  if (__atomic_load_n(&disk_state, __ATOMIC_ACQUIRE) != AREA_OFF)
    return -16; /* EBUSY: one disk area at a time */

  uint32_t spp = 4096 / dev->sector_size;
  if (dev->total_sectors < (uint64_t)spp * 2)
    return -22; /* EINVAL */

  uint8_t *hdr = kmalloc(4096);
  if (!hdr)
    return -12; /* ENOMEM */
  if (dev->read_sectors(dev, 0, spp, hdr) != 0) {
    kfree(hdr);
    return -5; /* EIO */
  }

  /* Linux swap v1 header: "SWAPSPACE2" at 4086, version=1 at 1024, last_page at 1028 */
  if (memcmp(hdr + 4086, "SWAPSPACE2", 10) != 0) {
    kfree(hdr);
    return -22; /* EINVAL */
  }
  uint32_t version = 0, last_page = 0;
  memcpy(&version, hdr + 1024, 4);
  memcpy(&last_page, hdr + 1028, 4);
  kfree(hdr);

  if (version != 1 || last_page < 1)
    return -22; /* EINVAL */

  uint64_t max_dev_pages = (dev->total_sectors / spp) - 1;
  uint32_t pages = (last_page > max_dev_pages) ? (uint32_t)max_dev_pages : last_page;
  if (pages > DISK_SWAP_MAX_PAGES)
    pages = DISK_SWAP_MAX_PAGES;

  uint32_t *refs = kmalloc(((size_t)pages + 1) * sizeof(uint32_t));
  uint32_t words = (pages + 64) / 64;
  uint64_t *bmap = kmalloc((size_t)words * sizeof(uint64_t));
  if (!refs || !bmap) {
    if (refs) kfree(refs);
    if (bmap) kfree(bmap);
    return -12; /* ENOMEM */
  }
  memset(refs, 0, ((size_t)pages + 1) * sizeof(uint32_t));
  memset(bmap, 0, (size_t)words * sizeof(uint64_t));
  bmap[0] |= 1ull; /* slot 0 is reserved */

  spinlock_acquire(&disk_lock);
  if (disk_state != AREA_OFF) {
    spinlock_release(&disk_lock);
    kfree(refs);
    kfree(bmap);
    return -16; /* EBUSY */
  }
  disk_refs = refs;
  disk_bitmap = bmap;
  disk_pages = pages;
  disk_used = 0;
  disk_spp = spp;
  disk_hint = 0;
  disk_prio = prio;
  disk_dev = block_ref(dev);
  __atomic_store_n(&disk_state, AREA_ON, __ATOMIC_RELEASE);
  spinlock_release(&disk_lock);
  return 0;
}

/* Swap paths name a registered block device under /dev. */
static int area_device(const char *path, struct block_device **out) {
  if (!path || strncmp(path, "/dev/", 5) != 0)
    return -2; /* ENOENT */
  *out = block_get_by_name(path + 5);
  if (*out)
    return 0;
  return strcmp(path, "/dev/null") == 0 ? -22 : -2; /* EINVAL or ENOENT */
}

#define SWAP_FLAG_PRIO_MASK 0x7fffU
#define SWAP_FLAG_PREFER 0x8000U
/* The discard flags are hints, as on Linux for a device without TRIM. */
#define SWAP_FLAGS_VALID 0x7ffffU

int zram_store_swapon(const char *path, uint64_t flags) {
  if (flags & ~(uint64_t)SWAP_FLAGS_VALID)
    return -22; /* EINVAL */
  struct block_device *dev = NULL;
  int ret = area_device(path, &dev);
  if (ret)
    return ret;
  bool prefer = flags & SWAP_FLAG_PREFER;
  int prio = (int)(flags & SWAP_FLAG_PRIO_MASK);
  if (strcmp(dev->name, "zram0") == 0) {
    spinlock_acquire(&lock);
    if (!count)
      ret = -22; /* EINVAL */
    else if (zram_state != AREA_OFF)
      ret = -16; /* EBUSY */
    else {
      zram_prio = prefer ? prio : ZRAM_DEFAULT_PRIO;
      __atomic_store_n(&zram_state, AREA_ON, __ATOMIC_RELEASE);
    }
    spinlock_release(&lock);
  } else
    ret = disk_activate(dev, prefer ? prio : DISK_DEFAULT_PRIO);
  block_put(dev);
  return ret;
}

/* Stop accepting pages. Returns the area (ZRAM_AREA_*) or a negative errno. */
int zram_area_stop(const char *path) {
  struct block_device *dev = NULL;
  int ret = area_device(path, &dev);
  if (ret)
    return ret;
  ret = -22; /* EINVAL: not an active swap area */
  if (strcmp(dev->name, "zram0") == 0) {
    spinlock_acquire(&lock);
    if (zram_state == AREA_ON) {
      __atomic_store_n(&zram_state, AREA_STOPPING, __ATOMIC_RELEASE);
      ret = ZRAM_AREA_ZRAM;
    }
    spinlock_release(&lock);
  } else {
    spinlock_acquire(&disk_lock);
    if (disk_state == AREA_ON && disk_dev == dev) {
      __atomic_store_n(&disk_state, AREA_STOPPING, __ATOMIC_RELEASE);
      ret = ZRAM_AREA_DISK;
    }
    spinlock_release(&disk_lock);
  }
  block_put(dev);
  return ret;
}

/* swapoff failed part way: the area keeps its remaining pages. */
void zram_area_resume(int area) {
  spinlock_t *l = area == ZRAM_AREA_DISK ? &disk_lock : &lock;
  spinlock_acquire(l);
  __atomic_store_n(area == ZRAM_AREA_DISK ? &disk_state : &zram_state, AREA_ON,
                   __ATOMIC_RELEASE);
  spinlock_release(l);
}

/* Slots in use, including one a store has reserved but not published yet. */
uint32_t zram_area_used(int area) {
  spinlock_t *l = area == ZRAM_AREA_DISK ? &disk_lock : &lock;
  spinlock_acquire(l);
  uint32_t used = area == ZRAM_AREA_DISK ? disk_used : zram_busy;
  spinlock_release(l);
  return used;
}

/* Finish a swapoff. The area must be stopping and hold no slot, so no PTE,
 * reader or writer can still refer to it. The zram table stays allocated for
 * a later swapon, since /dev/zram0 stays registered. */
void zram_area_release(int area) {
  if (area != ZRAM_AREA_DISK) {
    spinlock_acquire(&lock);
    __atomic_store_n(&zram_state, AREA_OFF, __ATOMIC_RELEASE);
    spinlock_release(&lock);
    return;
  }
  spinlock_acquire(&disk_lock);
  struct block_device *dev = disk_dev;
  uint32_t *refs = disk_refs;
  uint64_t *bmap = disk_bitmap;
  disk_dev = NULL;
  disk_refs = NULL;
  disk_bitmap = NULL;
  disk_pages = 0;
  __atomic_store_n(&disk_state, AREA_OFF, __ATOMIC_RELEASE);
  spinlock_release(&disk_lock);
  kfree(refs);
  kfree(bmap);
  block_put(dev);
}

int zram_slot_area(uint32_t id) {
  return id & DISK_SWAP_BIT ? ZRAM_AREA_DISK : ZRAM_AREA_ZRAM;
}

bool zram_store_accepting(void) {
  return __atomic_load_n(&zram_state, __ATOMIC_ACQUIRE) == AREA_ON ||
         __atomic_load_n(&disk_state, __ATOMIC_ACQUIRE) == AREA_ON;
}

uint32_t zram_disk_swap_end(const struct block_device *dev) {
  if (__atomic_load_n(&disk_state, __ATOMIC_ACQUIRE) == AREA_OFF ||
      disk_dev != dev)
    return 0;
  for (uint32_t w = (disk_pages + 64) / 64; w-- > 0;)
    if (disk_bitmap[w])
      return w * 64 + 64 - (uint32_t)__builtin_clzll(disk_bitmap[w]);
  return 1;
}

/* Every active area together, for /proc/meminfo and sysinfo(). */
void zram_swap_totals(uint64_t *total_pages, uint64_t *free_pages) {
  uint64_t total = 0, used = 0;
  spinlock_acquire(&lock);
  if (zram_state == AREA_ON) {
    total += count;
    used += zram_busy;
  }
  spinlock_release(&lock);
  spinlock_acquire(&disk_lock);
  if (disk_state == AREA_ON) {
    total += disk_pages;
    used += disk_used;
  }
  spinlock_release(&disk_lock);
  *total_pages = total;
  *free_pages = total - used;
}

bool zram_get_disk_swap(char *name_out, size_t name_sz, uint64_t *total_kb,
                        uint64_t *used_kb, int *prio) {
  spinlock_acquire(&disk_lock);
  if (disk_state != AREA_ON) {
    spinlock_release(&disk_lock);
    return false;
  }
  if (name_out && name_sz > 0) {
    strncpy(name_out, disk_dev->name, name_sz - 1);
    name_out[name_sz - 1] = '\0';
  }
  if (total_kb)
    *total_kb = (uint64_t)disk_pages * 4ULL;
  if (used_kb)
    *used_kb = (uint64_t)disk_used * 4ULL;
  if (prio)
    *prio = disk_prio;
  spinlock_release(&disk_lock);
  return true;
}

bool zram_store_init(uint32_t capacity, uint64_t limit) {
  if (count || !capacity || capacity > 524288 || limit < 4096)
    return false;
  count = capacity;
  allocated_chunks = 0;
  free_head = 0;
  stats.capacity_pages = capacity;
  stats.memory_limit = limit;
  stats.memory_bytes = 0;
  stats.peak_bytes = 0;
  __atomic_store_n(&zram_state, AREA_ON, __ATOMIC_RELEASE);
  return true;
}

static bool slot_grow_locked(void) {
  uint32_t max_chunks = (count + ZRAM_SLOT_CHUNK_SIZE) >> ZRAM_SLOT_CHUNK_SHIFT;
  if (allocated_chunks >= max_chunks || allocated_chunks >= ZRAM_SLOT_MAX_CHUNKS)
    return false;
  if (stats.memory_bytes > stats.memory_limit ||
      4096 > stats.memory_limit - stats.memory_bytes)
    return false;
  uint32_t c = allocated_chunks;
  stats.memory_bytes += 4096;
  spinlock_release(&lock);
  void *phys = pmm_alloc();
  if (!phys) {
    spinlock_acquire(&lock);
    stats.memory_bytes -= 4096;
    return false;
  }
  struct slot *chunk = (struct slot *)((uint64_t)phys + pmm_get_hhdm_offset());
  memset(chunk, 0, 4096);
  spinlock_acquire(&lock);
  if (allocated_chunks != c || slot_chunks[c]) {
    stats.memory_bytes -= 4096;
    spinlock_release(&lock);
    pmm_free_page(phys);
    spinlock_acquire(&lock);
    return free_head != 0;
  }
  uint32_t base = c << ZRAM_SLOT_CHUNK_SHIFT;
  uint32_t first = c == 0 ? 1u : 0u;
  uint32_t last = ZRAM_SLOT_CHUNK_SIZE - 1u;
  if (base + last > count)
    last = count - base;
  if (first > last) {
    stats.memory_bytes -= 4096;
    spinlock_release(&lock);
    pmm_free_page(phys);
    spinlock_acquire(&lock);
    return false;
  }
  for (uint32_t i = first; i <= last; i++)
    chunk[i].next = (i == last) ? free_head : (base + i + 1u);
  free_head = base + first;
  __atomic_store_n(&slot_chunks[c], chunk, __ATOMIC_RELEASE);
  allocated_chunks = c + 1u;
  if (stats.memory_bytes > stats.peak_bytes)
    stats.peak_bytes = stats.memory_bytes;
  return true;
}
static void link_partial(struct packed_page *p) {
  p->prev = NULL;
  p->next = partial[p->bin];
  if (p->next)
    p->next->prev = p;
  partial[p->bin] = p;
}
static void unlink_partial(struct packed_page *p) {
  if (p->prev)
    p->prev->next = p->next;
  else
    partial[p->bin] = p->next;
  if (p->next)
    p->next->prev = p->prev;
  p->prev = p->next = NULL;
}
static void *packed_alloc(size_t n, struct packed_page **pool) {
  unsigned bin = n ? (unsigned)((n + 63) / 64) - 1 : 0;
  unsigned size = (bin + 1) * 64;
  spinlock_acquire(&lock);
  struct packed_page *p = partial[bin];
  if (p) {
    unsigned i = (unsigned)__builtin_ctzll(p->free_mask);
    p->free_mask &= ~(1ull << i);
    if (!p->free_mask)
      unlink_partial(p);
    *pool = p;
    void *data = (void *)((uint64_t)p->phys + pmm_get_hhdm_offset() + i * size);
    spinlock_release(&lock);
    return data;
  }
  if (stats.memory_bytes > stats.memory_limit ||
      PACKED_CHARGE > stats.memory_limit - stats.memory_bytes) {
    spinlock_release(&lock);
    return NULL;
  }
  stats.memory_bytes += PACKED_CHARGE; /* reserve before allocating off-lock */
  spinlock_release(&lock);
  p = kmalloc(sizeof(*p));
  void *phys = p ? pmm_alloc() : NULL;
  if (!phys) {
    if (p)
      kfree(p);
    spinlock_acquire(&lock);
    stats.memory_bytes -= PACKED_CHARGE;
    spinlock_release(&lock);
    return NULL;
  }
  memset(p, 0, sizeof(*p));
  p->phys = phys;
  p->size = size;
  p->bin = bin;
  unsigned objects = 4096 / size;
  p->free_mask = objects == 64 ? ~0ull : (1ull << objects) - 1;
  p->free_mask &= ~1ull;
  spinlock_acquire(&lock);
  link_partial(p);
  spinlock_release(&lock);
  *pool = p;
  return (void *)((uint64_t)phys + pmm_get_hhdm_offset());
}
/* Returns 0 when the page does not compress (setting *incompressible) or
 * zram is off or full. */
static uint32_t compress_page(const void *page, bool *incompressible) {
  if (__atomic_load_n(&zram_state, __ATOMIC_ACQUIRE) != AREA_ON)
    return 0;
  const uint8_t *bytes = page;
  uint64_t pattern;
  memcpy(&pattern, page, 8);
  bool same = true;
  for (unsigned i = 8; i < 4096; i += 8) {
    uint64_t value;
    memcpy(&value, bytes + i, 8);
    if (value != pattern) {
      same = false;
      break;
    }
  }
  uint8_t compressed[2048];
  size_t n =
      same ? 0 : zram_lz4_compress(page, 4096, compressed, sizeof(compressed));
  if (!same && !n) {
    *incompressible = true;
    return 0;
  }
  spinlock_acquire(&lock);
  if (zram_state != AREA_ON) {
    spinlock_release(&lock);
    return 0;
  }
  uint32_t id = free_head;
  while (!id) {
    if (!slot_grow_locked() || zram_state != AREA_ON) {
      stats.allocation_failures++;
      spinlock_release(&lock);
      return 0;
    }
    id = free_head;
  }
  struct slot *s = slot_ptr(id);
  free_head = s->next;
  zram_busy++;
  spinlock_release(&lock);
  struct packed_page *pool = NULL;
  void *data = n ? packed_alloc(n, &pool) : NULL;
  if (n && !data) {
    spinlock_acquire(&lock);
    stats.allocation_failures++;
    s->next = free_head;
    free_head = id;
    zram_busy--;
    spinlock_release(&lock);
    return 0;
  }
  if (n)
    memcpy(data, compressed, n);
  spinlock_acquire(&lock);
  if (same)
    s->same = pattern;
  else {
    s->pool = pool;
    s->offset =
        (uintptr_t)data - ((uintptr_t)pool->phys + pmm_get_hhdm_offset());
  }
  s->length = n;
  /* Publish only initialized data: the release pairs with the acquire in
   * zram_slot_get() and zram_slot_read(). */
  __atomic_store_n(&s->refs, 1, __ATOMIC_RELEASE);
  stats.stored_pages++;
  __atomic_add_fetch(&zram_stored_pages_hint, 1, __ATOMIC_RELAXED);
  stats.compressed_bytes += n;
  if (same)
    stats.same_pages++;
  if (stats.memory_bytes > stats.peak_bytes)
    stats.peak_bytes = stats.memory_bytes;
  spinlock_release(&lock);
  return id;
}

/* Fill the higher-priority area first and fall back to the other. */
uint32_t zram_store_page(const void *page) {
  if (!page)
    return 0;
  bool incompressible = false;
  bool disk_first = __atomic_load_n(&disk_prio, __ATOMIC_RELAXED) >
                    __atomic_load_n(&zram_prio, __ATOMIC_RELAXED);
  uint32_t slot = disk_first ? disk_store_page(page) : 0;
  if (!slot)
    slot = compress_page(page, &incompressible);
  if (!slot && !disk_first)
    slot = disk_store_page(page);
  if (!slot && incompressible)
    __atomic_add_fetch(&rejected, 1, __ATOMIC_RELAXED);
  return slot;
}
/* Per-slot refcounts. A slot's data and metadata are written before its refs
 * are published, and never change while refs > 0, so readers holding a pin
 * need no lock. The global lock now guards only the free list, the packed
 * pools and statistics. A count can reach zero only in zram_slot_put(), and
 * after that no get can succeed, so the final put frees the slot exclusively. */
bool zram_slot_get(uint32_t id) {
  if (id & DISK_SWAP_BIT) {
    uint32_t idx = id & ~DISK_SWAP_BIT;
    if (!disk_dev || !disk_refs || !idx || idx > disk_pages)
      return false;
    uint32_t r = __atomic_load_n(&disk_refs[idx], __ATOMIC_ACQUIRE);
    do {
      if (!r || r == UINT32_MAX)
        return false;
    } while (!__atomic_compare_exchange_n(&disk_refs[idx], &r, r + 1, false,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return true;
  }
  struct slot *s = slot_ptr(id);
  if (!s)
    return false;
  uint32_t r = __atomic_load_n(&s->refs, __ATOMIC_ACQUIRE);
  do {
    if (!r || r == UINT32_MAX)
      return false;
  } while (!__atomic_compare_exchange_n(&s->refs, &r, r + 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
  return true;
}
void zram_slot_put(uint32_t id) {
  if (id & DISK_SWAP_BIT) {
    uint32_t idx = id & ~DISK_SWAP_BIT;
    if (!disk_dev || !disk_refs || !idx || idx > disk_pages)
      return;
    uint32_t r = __atomic_load_n(&disk_refs[idx], __ATOMIC_ACQUIRE);
    do {
      if (!r || r == UINT32_MAX)
        return;
    } while (!__atomic_compare_exchange_n(&disk_refs[idx], &r, r - 1, false,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    if (r - 1)
      return;
    __atomic_sub_fetch(&zram_stored_pages_hint, 1, __ATOMIC_RELAXED);
    spinlock_acquire(&disk_lock);
    disk_bitmap[idx / 64] &= ~(1ull << (idx % 64));
    if (disk_used > 0)
      disk_used--;
    spinlock_release(&disk_lock);
    return;
  }
  struct slot *s = slot_ptr(id);
  if (!s)
    return;
  uint32_t r = __atomic_load_n(&s->refs, __ATOMIC_ACQUIRE);
  do {
    if (!r || r == UINT32_MAX)
      return;
  } while (!__atomic_compare_exchange_n(&s->refs, &r, r - 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
  if (r - 1)
    return;
  struct packed_page *release = NULL;
  spinlock_acquire(&lock);
  struct packed_page *p = s->length ? s->pool : NULL;
  if (p) {
    unsigned i = s->offset / p->size;
    bool full = !p->free_mask;
    p->free_mask |= 1ull << i;
    if (full)
      link_partial(p);
    unsigned objects = 4096 / p->size;
    uint64_t all = objects == 64 ? ~0ull : (1ull << objects) - 1;
    if (p->free_mask == all) {
      unlink_partial(p);
      stats.memory_bytes -= PACKED_CHARGE;
      release = p;
    }
  }
  stats.compressed_bytes -= s->length;
  stats.stored_pages--;
  __atomic_sub_fetch(&zram_stored_pages_hint, 1, __ATOMIC_RELAXED);
  if (!s->length)
    stats.same_pages--;
  memset(s, 0, sizeof(*s));
  s->next = free_head;
  free_head = id;
  zram_busy--;
  spinlock_release(&lock);
  if (release) {
    pmm_free_page(release->phys);
    kfree(release);
  }
}
int zram_slot_read(uint32_t id, void *page) {
  if (!page)
    return -1;
  if (id & DISK_SWAP_BIT) {
    uint32_t idx = id & ~DISK_SWAP_BIT;
    if (!disk_dev || !disk_refs || !idx || idx > disk_pages)
      return -1;
    if (!__atomic_load_n(&disk_refs[idx], __ATOMIC_ACQUIRE))
      return -1;
    return disk_dev->read_sectors(disk_dev, (uint64_t)idx * disk_spp, disk_spp, page);
  }
  struct slot *s = slot_ptr(id);
  if (!s)
    return -1;
  if (!__atomic_load_n(&s->refs, __ATOMIC_ACQUIRE))
    return -1;
  uint32_t length = s->length;
  if (!length) {
    uint64_t same = s->same;
    for (unsigned i = 0; i < 4096; i += 8)
      memcpy((uint8_t *)page + i, &same, 8);
    return 0;
  }
  const void *data =
      (const void *)((uintptr_t)s->pool->phys + pmm_get_hhdm_offset() + s->offset);
  return zram_lz4_decompress(data, length, page, 4096);
}
uint64_t zram_stored_pages_hint = 0;

void zram_store_stats(struct zram_stats *out) {
  spinlock_acquire(&lock);
  *out = stats;
  out->enabled = zram_state == AREA_ON;
  out->priority = zram_prio;
  spinlock_release(&lock);
  out->rejected_pages = __atomic_load_n(&rejected, __ATOMIC_RELAXED);
}
