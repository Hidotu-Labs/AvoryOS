#ifndef AVORY_ZRAM_H
#define AVORY_ZRAM_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
struct mm_struct;
struct zram_stats {
  uint64_t capacity_pages, stored_pages, compressed_bytes, memory_bytes,
      memory_limit;
  uint64_t same_pages, peak_bytes, rejected_pages, allocation_failures;
  uint64_t swapouts, swapins, scans, pressure_yields;
  int priority;
  bool enabled; /* zram is an active swap area */
};
void zram_init(void);
/* True while reclaim can move pages to some swap area, zram or disk. */
bool zram_is_enabled(void);
/* Pages stored in every area, zram and disk. */
extern uint64_t zram_stored_pages_hint;
static inline bool zram_has_stored_pages(void) {
  return __atomic_load_n(&zram_stored_pages_hint, __ATOMIC_RELAXED) != 0;
}
void zram_get_stats(struct zram_stats *out);
/* Immutable compressed objects. Each PTE and in-flight reader owns a ref. */
bool zram_store_init(uint32_t capacity, uint64_t limit);
uint32_t zram_store_page(const void *page);
bool zram_slot_get(uint32_t slot);
void zram_slot_put(uint32_t slot);
int zram_slot_read(uint32_t slot, void *page);
void zram_store_stats(struct zram_stats *out);
bool zram_under_pressure(void);
void zram_balance(void);
size_t zram_reclaim(size_t target);
int zram_fault(struct mm_struct *mm, uint64_t cr3, uint64_t va, bool write,
               bool exec);
size_t zram_pageout(struct mm_struct *mm, uint64_t cr3, uint64_t start,
                    uint64_t end);
/* Caller holds mm->lock; used by mremap's copy while old VMA is stable. */
int zram_copy_swapped(uint64_t *pml4, uint64_t va, void *page);
/* swapon(2)/swapoff(2). zram0 is active from boot; one disk partition in the
 * Linux swap v1 format (SWAPSPACE2) can be active beside it. */
int zram_swapon(const char *path, uint64_t flags);
int zram_swapoff(const char *path);
bool zram_get_disk_swap(char *name_out, size_t name_sz, uint64_t *total_kb,
                        uint64_t *used_kb, int *prio);
void zram_swap_totals(uint64_t *total_pages, uint64_t *free_pages);
struct block_device;
/* First page of dev past every page the active disk swap area stores there, or
 * 0 when dev is not that area. Takes no lock: hibernation calls it with the
 * other CPUs stopped, where a held lock would never be released. */
uint32_t zram_disk_swap_end(const struct block_device *dev);

/* Swap areas, for store.c and zram.c. */
enum { ZRAM_AREA_ZRAM, ZRAM_AREA_DISK };
int zram_store_swapon(const char *path, uint64_t flags);
bool zram_store_accepting(void);
int zram_slot_area(uint32_t slot);
int zram_area_stop(const char *path);
void zram_area_resume(int area);
uint32_t zram_area_used(int area);
void zram_area_release(int area);
#endif
