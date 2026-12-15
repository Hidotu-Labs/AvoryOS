#include "host_compat.h"
#include <stdlib.h>
#include <string.h>

static const size_t kmalloc_classes[] = {
    32, 56, 64, 128, 256, 512, 576, 768, 800, 960, 1024, 1344, 1984};
#define NUM_KMALLOC_CLASSES (sizeof(kmalloc_classes) / sizeof(kmalloc_classes[0]))

static const size_t kmem_classes[] = {64, 168, 568};
#define NUM_KMEM_CLASSES (sizeof(kmem_classes) / sizeof(kmem_classes[0]))

struct host_alloc_hdr {
  size_t req_size;
  size_t charged_size;
  uint32_t class_idx;
  uint32_t magic;
};

#define HOST_ALLOC_MAGIC 0x484F5354u

static spinlock_t g_alloc_lock = SPINLOCK_INIT;
static bool g_kmem_mode = false;
static struct host_slab_stats g_stats;
static uint64_t g_class_live[16];

struct host_defer_node {
  struct host_defer_node *next;
  void *reclaim;
  uint32_t queued;
  uint32_t reserved;
};

static spinlock_t g_rcu_lock = SPINLOCK_INIT;
static struct host_defer_node *g_rcu_head = NULL;
static struct host_defer_node *g_rcu_tail = NULL;
static uint64_t g_rcu_pending = 0;

static uint32_t class_index_for(size_t size, bool kmem_mode, size_t *charged) {
  if (kmem_mode) {
    for (uint32_t i = 0; i < NUM_KMEM_CLASSES; i++) {
      if (size <= kmem_classes[i]) {
        *charged = kmem_classes[i];
        return i;
      }
    }
  }
  for (uint32_t i = 0; i < NUM_KMALLOC_CLASSES; i++) {
    if (size <= kmalloc_classes[i]) {
      *charged = kmalloc_classes[i];
      return i;
    }
  }
  size_t pages = (size + 4095u) / 4096u;
  *charged = pages * 4096u;
  return 15u;
}

size_t host_slab_charge_for(size_t size, bool kmem_cache_mode) {
  size_t c = 0;
  (void)class_index_for(size, kmem_cache_mode, &c);
  return c;
}

static uint64_t compute_reserved_pages(void) {
  uint64_t pages = 0;
  if (g_kmem_mode) {
    for (uint32_t i = 0; i < NUM_KMEM_CLASSES; i++) {
      if (g_class_live[i] == 0)
        continue;
      size_t per_page = 4032u / kmem_classes[i];
      if (per_page > 128u)
        per_page = 128u;
      pages += (g_class_live[i] + per_page - 1u) / per_page;
    }
  } else {
    for (uint32_t i = 0; i < NUM_KMALLOC_CLASSES; i++) {
      if (g_class_live[i] == 0)
        continue;
      size_t per_page = 4032u / kmalloc_classes[i];
      if (per_page > 128u)
        per_page = 128u;
      pages += (g_class_live[i] + per_page - 1u) / per_page;
    }
  }
  return pages;
}

void host_slab_reset(bool kmem_cache_mode) {
  spinlock_acquire(&g_alloc_lock);
  g_kmem_mode = kmem_cache_mode;
  memset(&g_stats, 0, sizeof(g_stats));
  memset(g_class_live, 0, sizeof(g_class_live));
  spinlock_release(&g_alloc_lock);
}

void host_slab_get_stats(struct host_slab_stats *out) {
  spinlock_acquire(&g_alloc_lock);
  *out = g_stats;
  out->reserved_pages = compute_reserved_pages();
  spinlock_release(&g_alloc_lock);
  spinlock_acquire(&g_rcu_lock);
  out->deferred_pending = g_rcu_pending;
  spinlock_release(&g_rcu_lock);
}

void *host_slab_alloc(size_t size, void *ctx) {
  (void)ctx;
  if (size == 0)
    return NULL;
  struct host_alloc_hdr *hdr =
      (struct host_alloc_hdr *)malloc(sizeof(struct host_alloc_hdr) + size);
  if (!hdr)
    return NULL;
  size_t charged = 0;
  uint32_t idx = class_index_for(size, g_kmem_mode, &charged);
  hdr->req_size = size;
  hdr->charged_size = charged;
  hdr->class_idx = idx;
  hdr->magic = HOST_ALLOC_MAGIC;

  spinlock_acquire(&g_alloc_lock);
  g_stats.alloc_calls++;
  g_stats.live_objects++;
  g_stats.live_requested += size;
  g_stats.live_charged += charged;
  if (g_stats.live_charged > g_stats.peak_charged)
    g_stats.peak_charged = g_stats.live_charged;
  if (idx < 16u)
    g_class_live[idx]++;
  spinlock_release(&g_alloc_lock);

  return (void *)(hdr + 1);
}

void host_slab_free(void *ptr, void *ctx) {
  (void)ctx;
  if (!ptr)
    return;
  struct host_alloc_hdr *hdr = ((struct host_alloc_hdr *)ptr) - 1;
  if (hdr->magic != HOST_ALLOC_MAGIC)
    abort();
  hdr->magic = 0;

  spinlock_acquire(&g_alloc_lock);
  g_stats.free_calls++;
  g_stats.live_objects--;
  g_stats.live_requested -= hdr->req_size;
  g_stats.live_charged -= hdr->charged_size;
  if (hdr->class_idx < 16u && g_class_live[hdr->class_idx] > 0)
    g_class_live[hdr->class_idx]--;
  spinlock_release(&g_alloc_lock);

  free(hdr);
}

void *host_kmalloc(size_t size) { return host_slab_alloc(size, NULL); }
void host_kfree(void *ptr) { host_slab_free(ptr, NULL); }

void host_rcu_defer(void *node, void *ctx) {
  (void)ctx;
  if (!node)
    return;
  struct host_defer_node *d = (struct host_defer_node *)node;
  uint32_t expected = 0;
  if (!__atomic_compare_exchange_n(&d->queued, &expected, 1u, false,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    return;
  }
  d->next = NULL;
  spinlock_acquire(&g_rcu_lock);
  if (g_rcu_tail)
    g_rcu_tail->next = d;
  else
    g_rcu_head = d;
  g_rcu_tail = d;
  g_rcu_pending++;
  spinlock_release(&g_rcu_lock);
}

void host_rcu_drain_all(void (*free_fn)(void *ptr, void *ctx), void *ctx) {
  spinlock_acquire(&g_rcu_lock);
  struct host_defer_node *cur = g_rcu_head;
  g_rcu_head = NULL;
  g_rcu_tail = NULL;
  g_rcu_pending = 0;
  spinlock_release(&g_rcu_lock);

  while (cur) {
    struct host_defer_node *next = cur->next;
    __atomic_store_n(&cur->queued, 2u, __ATOMIC_RELEASE);
    free_fn(cur, ctx);
    cur = next;
  }
}

uint64_t host_rcu_pending_count(void) {
  spinlock_acquire(&g_rcu_lock);
  uint64_t n = g_rcu_pending;
  spinlock_release(&g_rcu_lock);
  return n;
}
