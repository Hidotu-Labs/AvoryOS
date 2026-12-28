/* Shared by page_cache.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_CORE_PAGE_CACHE_INTERNAL_H
#define SRC_FS_CORE_PAGE_CACHE_INTERNAL_H

#include <ascension/fs/vfs.h>
#include "apic/lapic_timer.h"
#include "console/klog.h"
#include <ascension/cpu/tsc.h>
#include "lib/string.h"
#include "lib/tsc.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/page_ops.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include "smp/smp.h"
#include "arch/uaccess.h"

#define PHYS_TO_VIRT(p) ((void *)((uint64_t)(p) + pmm_get_hhdm_offset()))
#define CACHE_BATCH 64u

/* Idle trim: a node none of whose pages was touched for this long gives back
 * its clean, unmapped pages. Dirty and mapped pages are never released. The
 * worker runs every VFS_PC_TRIM_PERIOD_MS. */
#define VFS_PC_IDLE_MS 30000u

#define VFS_PAGE_LOAD_WQ_BUCKETS 64

/* What a registry walk does to each node it visits. */
enum vfs_pc_walk_mode {
  VFS_PC_WALK_CLEAN,     /* release clean pages, any age (pressure, OOM) */
  VFS_PC_WALK_QUICK,     /* the same, leaving out files that had none lately */
  VFS_PC_WALK_IDLE,      /* release clean pages of nodes idle for VFS_PC_IDLE_MS */
  VFS_PC_WALK_WRITEBACK, /* write back dirty pages; nothing is released */
};

extern void kmem_cache_shrink_all(void) __attribute__((weak));
extern size_t heap_shrink_empty(void) __attribute__((weak));
extern size_t ramdisk_reclaim_pages(size_t target_pages) __attribute__((weak));
extern unsigned long linuxkpi_shrink_background(unsigned long needed)
    __attribute__((weak));

extern bool vfs_readahead_force_scratch;
extern uint64_t vfs_cached_pages;
bool page_value_valid(const void *value);
void cache_report_invalid_value(const void *value);
size_t vfs_cache_page_count(void);
extern struct list_head vfs_pc_nodes;
extern uint32_t vfs_pc_node_count;
extern spinlock_t vfs_pc_nodes_lock;
extern uint64_t vfs_pc_stat_idle_reclaimed;
extern uint64_t vfs_pc_stat_writeback_nodes;
void cache_register_locked(vfs_node_t *node);
void cache_unregister_locked(vfs_node_t *node);
void cache_page_release(vfs_page_t *page);
void cache_drop_invalid_locked(vfs_node_t *node, uint32_t offset,
                                      const void *value);
extern bool vfs_cache_lookup_force_locked;
vfs_page_t *vfs_cache_lookup(vfs_node_t *node, uint32_t offset);
uint32_t vfs_cache_lookup_batch(vfs_node_t *node, uint32_t offset,
                                       vfs_page_t **out, uint32_t max_pages);
void vfs_cache_put(vfs_node_t *node, vfs_page_t *page);
vfs_page_t *vfs_cache_insert(vfs_node_t *node, uint32_t offset,
                             uint64_t frame);
extern wait_queue_t vfs_page_load_wq[VFS_PAGE_LOAD_WQ_BUCKETS];
vfs_page_t *vfs_cache_get_or_create(vfs_node_t *node, uint32_t offset);
uint32_t vfs_cache_readahead(vfs_node_t *node, uint32_t offset, uint32_t max_bytes);
void vfs_cache_prefetch_async(vfs_node_t *node, uint32_t offset,
                              uint32_t length);
extern size_t kswapd_low_pages;
void vfs_cache_invalidate_fill(vfs_node_t *node, vfs_page_t *page,
                                      uint32_t offset);
void vfs_cache_invalidate(vfs_node_t *node, uint32_t offset);
void vfs_cache_invalidate_range(vfs_node_t *node, uint32_t offset,
                                uint32_t length);
void vfs_cache_clear(vfs_node_t *node);
size_t vfs_cache_reclaim(vfs_node_t *node, size_t target);
size_t vfs_pc_walk(size_t target, enum vfs_pc_walk_mode mode);
void vfs_cache_mark_dirty(vfs_node_t *node, uint32_t offset);
void vfs_cache_sync(vfs_node_t *node);

/* Keep early failures visible and continue reporting recurring failures at
 * exponentially wider intervals. A first-eight-only cap hides regressions
 * after the initial boot noise. */
static inline bool vfs_should_log_failure(uint32_t count) {
  return count <= 8 || (count && (count & (count - 1)) == 0);
}

static inline uint64_t cache_key(uint32_t offset) { return (uint64_t)(offset >> 12); }

static inline void cache_touch(vfs_node_t *node) {
  uint64_t now = lapic_timer_get_ms();
  if (node->pc_last_ms != now)
    node->pc_last_ms = now;
}

static inline wait_queue_t *vfs_page_load_wq_for(const vfs_page_t *page) {
  return &vfs_page_load_wq[((uintptr_t)page >> 6) &
                           (VFS_PAGE_LOAD_WQ_BUCKETS - 1)];
}

static inline void vfs_page_load_wake(const vfs_page_t *page) {
  wait_queue_wake_all(vfs_page_load_wq_for(page));
}

#endif
