#include "zram_internal.h"

/* Find the first entry of `area` at or above *va. Empty page-table levels are
 * skipped whole, so sparse multi-terabyte reservations cost nothing. The mm
 * lock masks interrupts, so it is dropped after every few leaf tables. */
#define UNUSE_TABLES_PER_LOCK 16
static bool reclaim_ready;
static struct block_device device;
static bool next_area_entry(struct mm_struct *mm, uint64_t cr3, int area,
                            uint64_t *va) {
  while (*va <= USER_SPACE_LIMIT) {
    bool found = false;
    spinlock_acquire(&mm->lock);
    for (unsigned n = 0;
         n < UNUSE_TABLES_PER_LOCK && !found && *va <= USER_SPACE_LIMIT; n++) {
      uint64_t cur = *va;
      vmm_lock_acquire_for((uint64_t *)cr3, cur);
      uint64_t *table = PHYS_TO_VIRT(cr3 & PAGE_MASK);
      unsigned shift = 39;
      while (shift > 12) {
        uint64_t e = table[(cur >> shift) & 511];
        if (!(e & PAGE_FLAG_PRESENT) || (shift < 39 && (e & PAGE_FLAG_PS)))
          break;
        table = PHYS_TO_VIRT(e & PAGE_MASK);
        shift -= 9;
      }
      if (shift > 12)
        *va = ((cur >> shift) + 1) << shift;
      else {
        unsigned i = (cur >> 12) & 511;
        for (; i < 512; i++) {
          uint32_t slot = zram_pte_slot(table[i]);
          if (slot && zram_slot_area(slot) == area)
            break;
        }
        found = i < 512;
        *va = (cur & ~((1ULL << 21) - 1)) + ((uint64_t)i << 12);
      }
      vmm_lock_release();
    }
    spinlock_release(&mm->lock);
    if (found)
      return true;
    sched_yield();
  }
  return false;
}

/* swapoff must not consume the last free frames: refill from the page cache
 * and from any other swap area, and give up rather than starve the system. */
static bool unuse_has_memory(void) {
  if (pmm_get_free_pages_including_pcp() >= min_pages)
    return true;
  mm_file_cache_reclaim(256);
  if (pmm_get_free_pages_including_pcp() < min_pages)
    zram_reclaim(256);
  return pmm_get_free_pages_including_pcp() >= min_pages / 2;
}

static int unuse_mm(struct mm_struct *mm, uint64_t cr3, int area) {
  uint64_t va = 0;
  for (unsigned n = 1; next_area_entry(mm, cr3, area, &va); n++) {
    if (thread_has_pending_signal(sched_get_current()))
      return -4; /* EINTR */
    if (!unuse_has_memory())
      return -12; /* ENOMEM */
    int ret = swap_in_page(mm, cr3, va, false, false, true);
    if (ret == -12 || ret == -5)
      return ret;
    va += PAGE_SIZE;
    if (n % 64 == 0)
      sched_yield();
  }
  return 0;
}

/* Pin the live mm with the lowest address above `after`. Going by address
 * visits each mm once however many threads share it. */
static struct mm_struct *next_live_mm(struct mm_struct *after, uint64_t *cr3) {
  extern struct thread *global_thread_list;
  extern spinlock_t tid_lock;
  struct mm_struct *best = NULL;
  spinlock_acquire(&tid_lock);
  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    if (!t->mm || !t->cr3 || (uintptr_t)t->mm <= (uintptr_t)after ||
        (best && (uintptr_t)t->mm >= (uintptr_t)best))
      continue;
    best = t->mm;
    *cr3 = t->cr3;
  }
  if (best)
    __atomic_add_fetch(&best->ref_count, 1, __ATOMIC_ACQ_REL);
  spinlock_release(&tid_lock);
  return best;
}

/* Read every page of a stopping area back into memory. One pass can miss
 * entries: a fork copies them into a child that is not listed yet, a store
 * that began before the stop publishes late, and an exiting mm drops its slots
 * from a deferred queue. Repeat until the area is empty. */
#define UNUSE_IDLE_PASSES 500
static int unuse_area(int area) {
  uint32_t used = zram_area_used(area);
  unsigned idle = 0;
  while (used) {
    uint64_t cr3 = 0;
    struct mm_struct *mm = NULL;
    while ((mm = next_live_mm(mm, &cr3))) {
      int ret = unuse_mm(mm, cr3, area);
      mm_put(mm, cr3); /* the address stays valid as a cursor */
      if (ret)
        return ret;
    }
    uint32_t left = zram_area_used(area);
    if (!left)
      break;
    idle = left < used ? 0 : idle + 1;
    used = left;
    struct thread *self = sched_get_current();
    if (thread_has_pending_signal(self))
      return -4; /* EINTR */
    if (idle >= UNUSE_IDLE_PASSES)
      return -16; /* EBUSY: something still pins the last pages */
    sched_prepare_sleep(self, lapic_timer_get_ticks() + 5);
    sched_yield();
    self->wakeup_ticks = 0;
    self->state = THREAD_RUNNING;
  }
  return 0;
}

int zram_swapoff(const char *path) {
  int area = zram_area_stop(path);
  if (area < 0)
    return area;
  /* Refuse early when the pages cannot fit in memory plus the other area. */
  uint64_t total, room;
  zram_swap_totals(&total, &room);
  room += pmm_get_free_pages_including_pcp() + vfs_cache_page_count();
  int ret = zram_area_used(area) > room ? -12 : unuse_area(area);
  if (ret)
    zram_area_resume(area);
  else
    zram_area_release(area);
  return ret;
}
int zram_copy_swapped(uint64_t *pml4, uint64_t va, void *page) {
  uint64_t *pte = vmm_get_pte_ptr(pml4, va);
  uint32_t slot = pte ? zram_pte_slot(*pte) : 0;
  if (!slot)
    return 0;
  if (!zram_slot_get(slot))
    return -1;
  int ret = zram_slot_read(slot, page);
  zram_slot_put(slot);
  return ret ? -1 : 1;
}
bool zram_is_enabled(void) {
  return __atomic_load_n(&reclaim_ready, __ATOMIC_ACQUIRE) &&
         zram_store_accepting();
}
void zram_get_stats(struct zram_stats *out) {
  zram_store_stats(out);
  out->swapouts = __atomic_load_n(&zram_swapouts, __ATOMIC_RELAXED);
  out->swapins = __atomic_load_n(&zram_swapins, __ATOMIC_RELAXED);
  out->scans = __atomic_load_n(&zram_scans, __ATOMIC_RELAXED);
  out->pressure_yields = __atomic_load_n(&pressure_yields, __ATOMIC_RELAXED);
}
static int read_blocks(struct block_device *dev, uint64_t lba, uint32_t n,
                       void *buf) {
  if (!buf || !n || lba >= dev->total_sectors || n > dev->total_sectors - lba)
    return -1;
  for (unsigned i = 0; i < n; i++) {
    /* Page 0 is the swap header and page N is slot N, as in any swap area. */
    uint32_t slot = (uint32_t)(lba + i);
    uint8_t *page = (uint8_t *)buf + i * PAGE_SIZE;
    if (!slot) {
      uint32_t version = 1, last_page = (uint32_t)dev->total_sectors - 1;
      memset(page, 0, PAGE_SIZE);
      memcpy(page + 1024, &version, 4);
      memcpy(page + 1028, &last_page, 4);
      memcpy(page + 1052, "zram0", 5); /* volume label */
      memcpy(page + PAGE_SIZE - 10, "SWAPSPACE2", 10);
    } else if (!zram_slot_get(slot))
      memset(page, 0, PAGE_SIZE);
    else {
      int r = zram_slot_read(slot, page);
      zram_slot_put(slot);
      if (r)
        return -1;
    }
  }
  block_stat_read(dev, n);
  return 0;
}
static void worker(void) {
  struct thread *self = sched_get_current();
  for (;;) {
    __atomic_store_n(&reclaim_wanted, 0, __ATOMIC_RELEASE);
    /* Refill to the high watermark in one pass once memory drops below low. */
    if (zram_under_pressure()) {
      while (zram_is_enabled() &&
             pmm_get_free_pages_including_pcp() < high_pages) {
        if (!zram_reclaim(256))
          break;
      }
    }
    bool pressure = zram_under_pressure();
    sched_prepare_sleep(self, lapic_timer_get_ticks() + (pressure ? 5 : 250));
    sched_yield();
    self->wakeup_ticks = 0;
    self->state = THREAD_RUNNING;
  }
}
static uint64_t option(const char *key, uint64_t fallback) {
  extern const char *kernel_boot_cmdline;
  const char *s = kernel_boot_cmdline;
  if (!s)
    return fallback;
  size_t n = strlen(key);
  while ((s = strstr(s, key))) {
    if (s != kernel_boot_cmdline && s[-1] != ' ') {
      s += n;
      continue;
    }
    s += n;
    uint64_t v = 0;
    if (*s < '0' || *s > '9')
      return fallback;
    while (*s >= '0' && *s <= '9') {
      if (v > (UINT64_MAX - 9) / 10)
        return fallback;
      v = v * 10 + (*s++ - '0');
    }
    return (*s && *s != ' ') ? fallback : v;
  }
  return fallback;
}
/* Watermarks and the reclaim daemon, shared by zram and disk swap. Started by
 * whichever becomes active first, so zram=0 with no swapon runs neither. */
static void reclaim_start(void) {
  static uint32_t started;
  if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL))
    return;
  /* Just above kswapd's low mark, so files and programs shrink together. */
  low_pages = pmm_get_total_memory() / (64 * PAGE_SIZE);
  if (low_pages < 4096)
    low_pages = 4096;
  if (low_pages > 32768)
    low_pages = 32768;
  min_pages = low_pages / 2;
  if (min_pages < 512)
    min_pages = 512;
  high_pages = low_pages + low_pages / 4;
  if (high_pages < low_pages + 512)
    high_pages = low_pages + 512;
  __atomic_store_n(&reclaim_ready, true, __ATOMIC_RELEASE);
  struct thread *daemon = sched_create_kernel_thread(worker, NULL, true);
  if (daemon) {
    strcpy(daemon->comm, "zramd");
    /* Background nice 19 starved this thread behind the game, so reclaim ran
     * late and faults paid for it. Run slightly elevated so it stays ahead of
     * worker floods. */
    sched_set_priority(daemon, SCHED_PRIORITY_DEFAULT, -5);
    __atomic_store_n(&daemon_thread, daemon, __ATOMIC_RELEASE);
  }
}

int zram_swapon(const char *path, uint64_t flags) {
  int ret = zram_store_swapon(path, flags);
  if (!ret)
    reclaim_start();
  return ret;
}

void zram_init(void) {
  if (device.total_sectors || !option("zram=", 1))
    return;
  uint64_t ram = pmm_get_total_memory();
  uint64_t mb = option("zram_mb=", ram / (2 * 1024 * 1024));
  if (!mb)
    return;
  if (mb > 2048)
    mb = 2048;
  uint64_t limit_mb = option("zram_limit_mb=", ram / (4 * 1024 * 1024));
  if (limit_mb > ram / (2 * 1024 * 1024))
    limit_mb = ram / (2 * 1024 * 1024);
  if (!zram_store_init((uint32_t)(mb * 256), limit_mb * 1024 * 1024)) {
    kprintf("%s", ("[ZRAM] Unable to initialize compressed swap\n"));
    return;
  }
  strcpy(device.name, "zram0");
  device.sector_size = PAGE_SIZE;
  device.total_sectors = mb * 256 + 1; /* header page */
  device.read_sectors = read_blocks;
  /* Auto-active swap is intentionally read-only through raw block I/O:
   * userspace must never overwrite an object referenced by a process PTE. */
  block_register(&device);
  reclaim_start();
  kprintf("[ZRAM] Automatic LZ4 swap: %llu MiB logical, %llu MiB storage limit\n",
        (unsigned long long)mb, (unsigned long long)limit_mb);
}
