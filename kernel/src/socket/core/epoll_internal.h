/* Shared by epoll.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SOCKET_CORE_EPOLL_INTERNAL_H
#define SRC_SOCKET_CORE_EPOLL_INTERNAL_H

#include <ascension/socket/epoll.h>
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/vfs.h>
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include "../../hal/hal.h"
#include <ascension/socket/socket.h>
#include "arch/uaccess.h"
#include <stdint.h>
#define EPOLL_BITMAP_WORDS ((EPOLL_MAX_INSTANCES + 63) / 64)

extern eventpoll_t *epoll_table[EPOLL_MAX_INSTANCES];
extern uint64_t epoll_free_bitmap[EPOLL_BITMAP_WORDS];
extern spinlock_t epoll_table_lock;
extern volatile uint16_t epoll_fd_watchers[EPOLL_MAX_WATCHED];
void epoll_put(eventpoll_t *ep);
void ep_add_to_ready_list(eventpoll_t *ep, epitem_t *epi);
void ep_rescan_items(eventpoll_t *ep);
void epoll_notify_event(struct vfs_node *node, uint32_t events);

static inline void epitem_free(epitem_t *epi) {
  if (!epi)
    return;
  if (__atomic_sub_fetch(&epi->refcount, 1, __ATOMIC_ACQ_REL) == 0) {
    vfs_close(epi->node);
    kfree(epi);
  }
}

/* Snapshot pins survive dropping ep->lock for driver polling. The reaper
 * releases them too if a killed thread never returns from its syscall. */
static inline void epitem_pin(epitem_t *epi, unsigned slot) {
  struct thread *t = sched_get_current();
  __atomic_add_fetch(&epi->refcount, 1, __ATOMIC_RELAXED);
  t->active_epoll_items[slot] = epi;
}

static inline void epitem_unpin(unsigned slot) {
  struct thread *t = sched_get_current();
  epitem_t *epi = t->active_epoll_items[slot];
  t->active_epoll_items[slot] = NULL;
  epitem_free(epi);
}

// Helper: Check if FD has events

static inline uint32_t ep_check_events_mask(epitem_t *epi, uint32_t watch_mask) {
  if (!epi || !epi->node ||
      __atomic_load_n(&epi->removed, __ATOMIC_ACQUIRE) ||
      __atomic_load_n(&epi->oneshot_disabled, __ATOMIC_ACQUIRE))
    return 0;

  uint32_t valid = watch_mask | EPOLLERR | EPOLLHUP;
  __atomic_exchange_n(&epi->ready_events, 0, __ATOMIC_ACQUIRE);
  int revents = vfs_poll(epi->node, watch_mask);
  return (uint32_t)revents & valid;
}

/* Waiters on ep->wq are interchangeable consumers of ep->rdllist, so one
 * wake per queued event is enough.  Waking every parked thread made N-thread
 * workers on a shared epfd all run (and re-park) for each event.  Whoever
 * leaves ready items behind, or leaves without consuming its wake (signal,
 * timeout), passes the baton on with this helper.  Caller holds ep->lock. */
static inline void ep_wake_one_locked(eventpoll_t *ep) {
  if (__atomic_load_n(&ep->wq.head, __ATOMIC_RELAXED) != NULL)
    wait_queue_wake_one(&ep->wq);
}

#endif
