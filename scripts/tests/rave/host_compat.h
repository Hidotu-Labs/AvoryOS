#ifndef RAVE_HOST_COMPAT_H
#define RAVE_HOST_COMPAT_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
  volatile uint32_t locked;
} spinlock_t;

#define SPINLOCK_INIT { .locked = 0 }

static inline void spinlock_init(spinlock_t *lock) {
  __atomic_store_n(&lock->locked, 0, __ATOMIC_RELAXED);
}

static inline void spinlock_acquire(spinlock_t *lock) {
  for (;;) {
    if (__atomic_exchange_n(&lock->locked, 1u, __ATOMIC_ACQUIRE) == 0u)
      return;
    while (__atomic_load_n(&lock->locked, __ATOMIC_RELAXED)) {
#if defined(__x86_64__) || defined(__i386__)
      __asm__ volatile("pause");
#endif
    }
  }
}

static inline void spinlock_release(spinlock_t *lock) {
  __atomic_store_n(&lock->locked, 0u, __ATOMIC_RELEASE);
}

void *host_kmalloc(size_t size);
void host_kfree(void *ptr);

/* Exact slab-accounting allocator for tests and benchmarks. */
struct host_slab_stats {
  uint64_t alloc_calls;
  uint64_t free_calls;
  uint64_t live_requested;
  uint64_t live_charged;
  uint64_t peak_charged;
  uint64_t live_objects;
  uint64_t reserved_pages;
  uint64_t deferred_pending;
};

void host_slab_reset(bool kmem_cache_mode);
void host_slab_get_stats(struct host_slab_stats *out);
void *host_slab_alloc(size_t size, void *ctx);
void host_slab_free(void *ptr, void *ctx);
size_t host_slab_charge_for(size_t size, bool kmem_cache_mode);

/* Host QSBR / deferred-free engine for SMP and RCU tests. */
void host_rcu_defer(void *node, void *ctx);
void host_rcu_drain_all(void (*free_fn)(void *ptr, void *ctx), void *ctx);
uint64_t host_rcu_pending_count(void);

#endif
