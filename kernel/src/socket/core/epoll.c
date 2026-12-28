// Epoll Implementation

// Implements the epoll API for event multiplexing

#include "epoll_internal.h"
/* TEMP: find producers that skip epoll_notify_event before dropping the
 * rescan.  Remove with the rescan. */
#define EPOLL_DEBUG_MISSED_WAKE 0

static int epoll_ctl_add_locked(eventpoll_t *ep, int fd,
                                struct epoll_event *event, vfs_node_t *node,
                                vfs_node_t *source);

// Global Epoll Instance Table
eventpoll_t *epoll_table[EPOLL_MAX_INSTANCES];
uint64_t epoll_free_bitmap[EPOLL_BITMAP_WORDS]; // 1 = free
spinlock_t epoll_table_lock = SPINLOCK_INIT;
volatile uint16_t epoll_fd_watchers[EPOLL_MAX_WATCHED];

/* Fallback full rescan of the watched set.  Event discovery is driven by
 * epoll_notify_event(); the rescan is only a safety net for producers that
 * never notify (audio, FUSE, nested epoll) and for lost wakeups.  It is rate-limited to at most one O(watched-fd) pass per interval
 * per epoll instance, instead of one pass every time epoll_wait() parks with
 * an empty ready list.  Raised from 100 ms, which cost a full wakeup + scan
 * ten times per second per idle epoll_wait. */
/* Fallback rescan period for producers that miss epoll_notify_event(). At
 * 1000 ms a single missed wake stalled wineserver long enough (330 ms seen)
 * for a game's anti-debug timing check to trip and plant a crash. */
#define EPOLL_RESCAN_INTERVAL_MS 10
/* An instance whose sources all announce their events, or never have any,
 * backs off to this gap, so it does not wake the CPU 100 times a second. Events
 * do not end the back-off: a program that wakes for every audio period would
 * otherwise wake a second time in between, only to look at all its files. */
#define EPOLL_RESCAN_IDLE_MS 100
/* After this many repaired notifications the instance stops backing off.
 * A rescan can also run between a change and its notification, which looks the
 * same, so a few misses are forgotten after enough clean rescans. */
#define EPOLL_RESCAN_MAX_MISSES 4
#define EPOLL_RESCAN_FORGIVE 64

static int epoll_table_alloc(void) {
  spinlock_acquire(&epoll_table_lock);
  for (unsigned word = 0; word < EPOLL_BITMAP_WORDS; word++) {
    uint64_t free = epoll_free_bitmap[word];
    if (!free)
      continue;
    int bit = __builtin_ctzll(free);
    int idx = (int)(word * 64) + bit;
    if (idx >= EPOLL_MAX_INSTANCES)
      break;
    epoll_free_bitmap[word] &= ~(1ULL << bit);
    spinlock_release(&epoll_table_lock);
    return idx;
  }
  spinlock_release(&epoll_table_lock);
  return -1; // Table full
}

static void epoll_table_free(int idx) {
  if (idx < 0 || idx >= EPOLL_MAX_INSTANCES)
    return;

  spinlock_acquire(&epoll_table_lock);
  epoll_table[idx] = NULL;
  epoll_free_bitmap[idx / 64] |= (1ULL << (idx % 64));
  spinlock_release(&epoll_table_lock);
}

// Epoll Item Management

static epitem_t *epitem_alloc(void) {
  epitem_t *epi = kmalloc(sizeof(epitem_t));
  if (!epi)
    return NULL;

  memset(epi, 0, sizeof(epitem_t));
  INIT_LIST_HEAD(&epi->rdllink);
  INIT_LIST_HEAD(&epi->fllink);
  INIT_LIST_HEAD(&epi->ep_node_link);
  spinlock_init(&epi->lock);
  epi->refcount = 1;
  return epi;
}

void epoll_release_thread(struct thread *t) {
  if (!t) return;
  for (unsigned i = 0; i < 64; i++) {
    epitem_t *epi = t->active_epoll_items[i];
    t->active_epoll_items[i] = NULL;
    epitem_free(epi);
  }
  vfs_node_t *node = t->active_epoll_node;
  t->active_epoll_node = NULL;
  vfs_close(node);
}

// Epoll Instance Creation/Destruction

static bool epoll_expand_items_locked(eventpoll_t *ep, uint32_t needed_fd) {
  if (needed_fd >= EPOLL_MAX_WATCHED)
    return false;
  uint32_t new_cap = ep->items_capacity ? ep->items_capacity * 2 : EPOLL_INITIAL_CAPACITY;
  while (new_cap <= needed_fd && new_cap < EPOLL_MAX_WATCHED)
    new_cap *= 2;
  if (new_cap > EPOLL_MAX_WATCHED)
    new_cap = EPOLL_MAX_WATCHED;
  if (needed_fd >= new_cap || new_cap <= ep->items_capacity)
    return false;

  size_t old_bytes = ep->items_capacity * sizeof(epitem_t *);
  size_t new_bytes = new_cap * sizeof(epitem_t *);
  epitem_t **new_items = kmalloc_fallback(new_bytes);
  if (!new_items)
    return false;
  memset(new_items, 0, new_bytes);
  if (ep->items && ep->items_capacity > 0) {
    memcpy(new_items, ep->items, old_bytes);
    kfree(ep->items);
  }
  ep->items = new_items;
  ep->items_capacity = new_cap;
  return true;
}

eventpoll_t *epoll_create(void) {
  int idx = epoll_table_alloc();
  if (idx < 0) {
    kprintf("%s", ("[ERR] epoll: epoll table full\n"));
    return NULL;
  }

  eventpoll_t *ep = kmalloc(sizeof(eventpoll_t));
  if (!ep) {
    epoll_table_free(idx);
    return NULL;
  }
  memset(ep, 0, sizeof(eventpoll_t));

  ep->items = kmalloc(EPOLL_INITIAL_CAPACITY * sizeof(epitem_t *));
  if (!ep->items) {
    epoll_table_free(idx);
    kfree(ep);
    return NULL;
  }
  memset(ep->items, 0, EPOLL_INITIAL_CAPACITY * sizeof(epitem_t *));
  ep->items_capacity = EPOLL_INITIAL_CAPACITY;

  // Fast targeted field initialization
  ep->fd = -1;
  ep->vfs_node = NULL;
  ep->item_count = 0;
  ep->items_high = 0;
  ep->next_scan_ticks = 0; // due immediately: first wait does a full scan
  INIT_LIST_HEAD(&ep->rdllist);
  ep->rdllist_count = 0;
  ep->generation = 1;
  wait_queue_init(&ep->wq);
  spinlock_init(&ep->lock);
  ep->refcount = 1;
  ep->table_index = idx;

  spinlock_acquire(&epoll_table_lock);
  epoll_table[idx] = ep;
  spinlock_release(&epoll_table_lock);

  return ep;
}

void epoll_destroy(eventpoll_t *ep) {
  if (!ep) {
    kprintf("%s", ("[WARN] epoll_destroy: NULL instance\n"));
    return;
  }

  /* A thread can be parked in epoll_wait_impl() on ep->wq.  Wake it and detach
   * its entry before the pool slot is reused, so the stale entry cannot be
   * attached to whatever instance reuses this slot next. */
  wait_queue_wake_all(&ep->wq);

  // Free all watched items and release the VFS references acquired by
  // EPOLL_CTL_ADD.
  if (ep->items) {
    int hi = ep->items_high;
    if (hi > (int)ep->items_capacity)
      hi = (int)ep->items_capacity;
    for (int i = 0; i < hi; i++) {
      epitem_t *epi = ep->items[i];
      if (epi) {
        vfs_node_t *source = vfs_backing_node(epi->node);
        spinlock_acquire(&source->ep_lock);
        spinlock_acquire(&ep->lock);
        __atomic_store_n(&epi->removed, true, __ATOMIC_RELEASE);
        if (__atomic_load_n(&epi->on_ready_list, __ATOMIC_ACQUIRE)) {
          list_del(&epi->rdllink);
          if (!__atomic_load_n(&epi->in_scan, __ATOMIC_ACQUIRE) &&
              ep->rdllist_count > 0)
            ep->rdllist_count--;
          __atomic_store_n(&epi->on_ready_list, false, __ATOMIC_RELEASE);
          __atomic_store_n(&epi->in_scan, false, __ATOMIC_RELEASE);
        }
        list_del(&epi->ep_node_link);
        ep->items[i] = NULL;
        if (i < EPOLL_MAX_WATCHED && epoll_fd_watchers[i] > 0)
          __atomic_sub_fetch(&epoll_fd_watchers[i], 1, __ATOMIC_RELEASE);
        spinlock_release(&ep->lock);
        spinlock_release(&source->ep_lock);
        epitem_free(epi);
      }
    }
    ep->item_count = 0;
    ep->items_high = 0;
    kfree(ep->items);
    ep->items = NULL;
    ep->items_capacity = 0;
  }

  int idx = ep->table_index;
  if (idx >= 0 && idx < EPOLL_MAX_INSTANCES) {
    epoll_table_free(idx);
  }
  kfree(ep);
}

void epoll_get(eventpoll_t *ep) {
  if (!ep)
    return;
  __atomic_fetch_add(&ep->refcount, 1, __ATOMIC_ACQ_REL);
}

void epoll_put(eventpoll_t *ep) {
  if (!ep)
    return;

  if (__atomic_fetch_sub(&ep->refcount, 1, __ATOMIC_ACQ_REL) == 1) {
    epoll_destroy(ep);
  }
}

static uint32_t ep_check_events(epitem_t *epi) {
  if (!epi || !epi->node)
    return 0;

  if (__atomic_load_n(&epi->removed, __ATOMIC_ACQUIRE) ||
      __atomic_load_n(&epi->oneshot_disabled, __ATOMIC_ACQUIRE))
    return 0;

  // Get the registered events without acquiring parent ep->lock
  uint32_t reg = __atomic_load_n(&epi->registered_events, __ATOMIC_ACQUIRE);
  uint32_t watch_mask =
      reg & ~(EPOLLET | EPOLLONESHOT | EPOLLEXCLUSIVE | EPOLLWAKEUP);

  return ep_check_events_mask(epi, watch_mask);
}

/* Another epoll instance watches this one. */
static inline bool ep_is_watched(eventpoll_t *ep) {
  vfs_node_t *node = __atomic_load_n(&ep->vfs_node, __ATOMIC_ACQUIRE);
  return node && __atomic_load_n(&node->ep_watchers.next, __ATOMIC_ACQUIRE) &&
         node->ep_watchers.next != &node->ep_watchers;
}

// Helper: Add item to ready list
void ep_add_to_ready_list(eventpoll_t *ep, epitem_t *epi) {
  /* Advance before the fast path so a concurrent unlocked readiness poll can
   * detect this notification even if the item still appears queued. */
  __atomic_fetch_add(&epi->notify_seq, 1, __ATOMIC_SEQ_CST);

  // An in-flight item is not on the shared ready list and cannot be skipped.
  // Check !in_scan before on_ready_list so TSO load ordering pairs with
  // epoll_wait_impl() clearing on_ready_list before clearing in_scan.
  if (!__atomic_load_n(&epi->in_scan, __ATOMIC_ACQUIRE) &&
      __atomic_load_n(&epi->on_ready_list, __ATOMIC_ACQUIRE) &&
      __atomic_load_n(&ep->wq.head, __ATOMIC_ACQUIRE) == NULL &&
      !ep_is_watched(ep)) {
    return;
  }

  spinlock_acquire(&ep->lock);

  if (__atomic_load_n(&epi->removed, __ATOMIC_ACQUIRE) ||
      __atomic_load_n(&epi->oneshot_disabled, __ATOMIC_ACQUIRE)) {
    spinlock_release(&ep->lock);
    return;
  }
  if (!__atomic_load_n(&epi->on_ready_list, __ATOMIC_ACQUIRE)) {
    list_add_tail(&epi->rdllink, &ep->rdllist);
    __atomic_store_n(&epi->on_ready_list, true, __ATOMIC_RELEASE);
    __atomic_store_n(&epi->in_scan, false, __ATOMIC_RELEASE);
    ep->rdllist_count++;
    __atomic_fetch_add(&ep->generation, 1, __ATOMIC_RELEASE);
  }

  // Wake up waiters while still holding ep->lock.
  // This closes the race: epoll_wait_impl sets THREAD_BLOCKED while holding
  // ep->lock, so if we wake here (also under ep->lock) we are guaranteed to
  // see the correct blocked state and the thread won't miss the wakeup.
  ep_wake_one_locked(ep);

  spinlock_release(&ep->lock);

  /* Tell the epoll instances that watch this one about every event, as Linux
   * does, not only when the ready list was empty: an edge-triggered outer
   * watch would miss an event that arrives while an earlier one is queued.
   * FS_POLL_NOTIFIES on epoll nodes depends on this. */
  if (ep->vfs_node) {
    epoll_notify_event(ep->vfs_node, EPOLLIN);
  }
}

/* Without a poll handler vfs_poll() always gives the same answer, so there is
 * nothing to announce or to look for: /proc/swaps and memory.pressure, which
 * systemd and its services watch, or the ALSA control and sequencer devices. */
static inline bool ep_source_constant(const epitem_t *epi) {
  return vfs_backing_node(epi->node)->poll == NULL;
}

static inline bool ep_source_notifies(const epitem_t *epi) {
  return (vfs_backing_node(epi->node)->flags & FS_POLL_NOTIFIES) != 0 ||
         ep_source_constant(epi);
}

#ifdef EPOLL_DEBUG_MISSED_WAKE
/* An earlier rescan found this item ready before any notification. That alone
 * is normal: the producer can be between its data and its notification. When
 * none has come by now, 10 ms or more later, the producer forgot it. Logged
 * once per poll handler, with its address for symbolization. */
static void ep_report_miss(epitem_t *epi) {
  uint64_t seq = epi->miss_seq;
  epi->miss_seq = 0;
  if (!seq || !epi->node ||
      seq != __atomic_load_n(&epi->notify_seq, __ATOMIC_ACQUIRE))
    return;
  static void *seen[64];
  static volatile uint32_t nseen;
  void *fn = (void *)epi->node->poll;
  uint32_t n = __atomic_load_n(&nseen, __ATOMIC_RELAXED);
  for (uint32_t k = 0; k < n && k < 64; k++)
    if (seen[k] == fn)
      return;
  if (n >= 64)
    return;
  seen[n] = fn;
  __atomic_store_n(&nseen, n + 1, __ATOMIC_RELAXED);
  struct thread *ct = sched_get_current();
  kprintf("[EPOLL] missed wake: poll=%p node='%s' comm='%s' events=%#x\n", fn,
          epi->node->name, ct ? ct->comm : "?",
          (unsigned)__atomic_load_n(&epi->registered_events, __ATOMIC_RELAXED));
}
#endif

/* Rate-limited fallback rescan of every watched item, outside ep->lock: the
 * safety net for producers that miss epoll_notify_event(). Uses pin slots
 * 0..31, so the caller must hold no epoll pins of its own. */
void ep_rescan_items(eventpoll_t *ep) {
  uint64_t scan_now = lapic_timer_get_ticks();
  if (__atomic_load_n(&ep->scan_soon, __ATOMIC_RELAXED) &&
      __atomic_exchange_n(&ep->scan_soon, false, __ATOMIC_ACQUIRE)) {
    __atomic_store_n(&ep->scan_interval_ms, EPOLL_RESCAN_INTERVAL_MS,
                     __ATOMIC_RELAXED);
    if (__atomic_load_n(&ep->next_scan_ticks, __ATOMIC_RELAXED) >
        scan_now + EPOLL_RESCAN_INTERVAL_MS)
      __atomic_store_n(&ep->next_scan_ticks,
                       scan_now + EPOLL_RESCAN_INTERVAL_MS, __ATOMIC_RELAXED);
  }
  if (scan_now < __atomic_load_n(&ep->next_scan_ticks, __ATOMIC_RELAXED))
    return;
  int items_high = __atomic_load_n(&ep->items_high, __ATOMIC_RELAXED);
  int _idx = 0;
  bool all_notify = true;
  uint32_t misses = __atomic_load_n(&ep->scan_misses, __ATOMIC_RELAXED);
  while (_idx < items_high) {
    epitem_t *rescan_batch[32];
    int batch_len = 0;

    spinlock_acquire(&ep->lock);
    while (_idx < items_high && batch_len < 32) {
      epitem_t *_epi = (_idx < (int)ep->items_capacity) ? ep->items[_idx] : NULL;
      _idx++;
      if (_epi && !ep_source_notifies(_epi))
        all_notify = false;
      if (!_epi || __atomic_load_n(&_epi->on_ready_list, __ATOMIC_ACQUIRE) ||
          __atomic_load_n(&_epi->oneshot_disabled, __ATOMIC_ACQUIRE) ||
          ep_source_constant(_epi)) {
        continue;
      }
      /* An always-readable source such as mountinfo signals its changes
       * explicitly. Rescanning its read readiness manufactures new edges. */
      if ((_epi->node->flags & FS_POLL_NOTIFY_EDGES) &&
          (__atomic_load_n(&_epi->registered_events, __ATOMIC_ACQUIRE) & EPOLLET))
        continue;
      epitem_pin(_epi, (unsigned)batch_len);
      rescan_batch[batch_len++] = _epi;
    }
    spinlock_release(&ep->lock);

    for (int b = 0; b < batch_len; b++) {
      epitem_t *rb = rescan_batch[b];
#ifdef EPOLL_DEBUG_MISSED_WAKE
      ep_report_miss(rb);
#endif
      uint32_t ready = ep_check_events(rb);
      if (ep_source_notifies(rb)) {
        /* Still ready is not a new edge: reporting it again woke idle
         * edge-triggered programs (dbus-broker, tokio) on every rescan. */
        uint32_t seen =
            __atomic_exchange_n(&rb->last_events, ready, __ATOMIC_ACQ_REL);
        if (__atomic_load_n(&rb->registered_events, __ATOMIC_ACQUIRE) & EPOLLET)
          ready &= ~seen;
        if (ready && !__atomic_load_n(&rb->on_ready_list, __ATOMIC_ACQUIRE))
          __atomic_fetch_add(&ep->scan_misses, 1, __ATOMIC_RELAXED);
      }
      if (ready) {
        bool early = !__atomic_load_n(&rb->on_ready_list, __ATOMIC_ACQUIRE);
        ep_add_to_ready_list(ep, rb);
        if (early)
          rb->miss_seq = __atomic_load_n(&rb->notify_seq, __ATOMIC_ACQUIRE);
      }
      epitem_unpin((unsigned)b);
    }
  }
  uint32_t missed = __atomic_load_n(&ep->scan_misses, __ATOMIC_RELAXED);
  if (missed != misses) {
    __atomic_store_n(&ep->scan_clean, 0, __ATOMIC_RELAXED);
  } else if (missed && missed < EPOLL_RESCAN_MAX_MISSES &&
             __atomic_add_fetch(&ep->scan_clean, 1, __ATOMIC_RELAXED) >=
                 EPOLL_RESCAN_FORGIVE) {
    __atomic_store_n(&ep->scan_misses, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&ep->scan_clean, 0, __ATOMIC_RELAXED);
  }
  uint32_t gap = EPOLL_RESCAN_INTERVAL_MS;
  if (all_notify && __atomic_load_n(&ep->scan_misses, __ATOMIC_RELAXED) <
                        EPOLL_RESCAN_MAX_MISSES) {
    gap = __atomic_load_n(&ep->scan_interval_ms, __ATOMIC_RELAXED) * 2;
    if (gap > EPOLL_RESCAN_IDLE_MS)
      gap = EPOLL_RESCAN_IDLE_MS;
    if (gap < EPOLL_RESCAN_INTERVAL_MS)
      gap = EPOLL_RESCAN_INTERVAL_MS;
  }
  __atomic_store_n(&ep->scan_interval_ms, gap, __ATOMIC_RELAXED);
  __atomic_store_n(&ep->next_scan_ticks, scan_now + gap, __ATOMIC_RELAXED);
}

// Membership changes use node->ep_lock -> ep->lock, matching notifiers.
int epoll_ctl_del(eventpoll_t *ep, int fd) {
  if (!ep) return -22;
  if (fd < 0 || fd >= EPOLL_MAX_WATCHED) return -9;
  spinlock_acquire(&ep->lock);
  epitem_t *epi = ((uint32_t)fd < ep->items_capacity) ? ep->items[fd] : NULL;
  if (epi) epitem_pin(epi, 0);
  spinlock_release(&ep->lock);
  if (!epi) return -2;
  vfs_node_t *source = vfs_backing_node(epi->node);
  spinlock_acquire(&source->ep_lock);
  spinlock_acquire(&ep->lock);
  bool owned = ((uint32_t)fd < ep->items_capacity && ep->items[fd] == epi) &&
      !__atomic_load_n(&epi->removed, __ATOMIC_ACQUIRE);
  if (owned) {
    __atomic_store_n(&epi->removed, true, __ATOMIC_RELEASE);
    ep->items[fd] = NULL;
    ep->item_count--;
    while (ep->items_high > 0 && !ep->items[ep->items_high - 1])
      ep->items_high--;
    if (fd < EPOLL_MAX_WATCHED && epoll_fd_watchers[fd] > 0)
      __atomic_sub_fetch(&epoll_fd_watchers[fd], 1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&ep->generation, 1, __ATOMIC_RELEASE);
    if (__atomic_load_n(&epi->on_ready_list, __ATOMIC_ACQUIRE)) {
      list_del(&epi->rdllink);
      if (!__atomic_load_n(&epi->in_scan, __ATOMIC_ACQUIRE) &&
          ep->rdllist_count > 0)
        ep->rdllist_count--;
      __atomic_store_n(&epi->on_ready_list, false, __ATOMIC_RELEASE);
      __atomic_store_n(&epi->in_scan, false, __ATOMIC_RELEASE);
    }
    list_del(&epi->ep_node_link);
  }
  spinlock_release(&ep->lock);
  spinlock_release(&source->ep_lock);
  if (owned) epitem_free(epi); // drop table ownership, then our snapshot
  epitem_unpin(0);
  return owned ? 0 : -2;
}

/* Notifications travel from an inner epoll to the outer ones that watch it, so
 * a cycle of watches would recurse for ever with the node locks held. Refuse it
 * with ELOOP like Linux, and also an inner epoll that already has a deep chain
 * below it. ep_nest_lock keeps the graph
 * still between this check and the insertion, so the nested ep->locks are
 * always taken along an acyclic graph. */
#define EP_MAX_NESTS 4
static spinlock_t ep_nest_lock = SPINLOCK_INIT;

static bool ep_reaches(eventpoll_t *from, eventpoll_t *target, int depth) {
  if (from == target || depth > EP_MAX_NESTS)
    return true;
  bool found = false;
  spinlock_acquire(&from->lock);
  for (int i = 0; !found && i < from->items_high &&
                  i < (int)from->items_capacity; i++) {
    epitem_t *epi = from->items[i];
    vfs_node_t *n = epi ? vfs_backing_node(epi->node) : NULL;
    if (n && (n->flags & FS_TYPE_MASK) == FS_EPOLL && n->device)
      found = ep_reaches((eventpoll_t *)n->device, target, depth + 1);
  }
  spinlock_release(&from->lock);
  return found;
}

int epoll_ctl_add(eventpoll_t *ep, int fd, struct epoll_event *event) {
  if (!ep || !event) return -22;
  struct thread *t = sched_get_current();
  if (!t || fd < 0 || fd >= MAX_FDS || fd >= EPOLL_MAX_WATCHED) return -9;
  spinlock_acquire(&t->files->lock);
  if ((uint32_t)fd >= t->files->capacity) {
    spinlock_release(&t->files->lock);
    return -9;
  }
  vfs_node_t *node = t->files->fds[fd];
  if (node && node != (vfs_node_t *)-1) vfs_node_ref(node);
  else node = NULL;
  spinlock_release(&t->files->lock);
  if (!node) return -9;
  /* A mount view retains the opened file, but drivers signal readiness on
   * its backing node. Watch that same source without losing fd identity. */
  vfs_node_t *source = vfs_backing_node(node);
  if (source == ep->vfs_node) { vfs_close(node); return -22; }
  // Preserve the existing array's fd-reuse replacement behavior.
  spinlock_acquire(&ep->lock);
  bool stale = ((uint32_t)fd < ep->items_capacity && ep->items[fd]) && ep->items[fd]->node != node;
  spinlock_release(&ep->lock);
  if (stale) epoll_ctl_del(ep, fd);

  if ((source->flags & FS_TYPE_MASK) != FS_EPOLL || !source->device)
    return epoll_ctl_add_locked(ep, fd, event, node, source);

  spinlock_acquire(&ep_nest_lock);
  int ret = -40; // ELOOP
  bool loop = ep_reaches((eventpoll_t *)source->device, ep, 1);
  if (!loop)
    ret = epoll_ctl_add_locked(ep, fd, event, node, source);
  spinlock_release(&ep_nest_lock);
  if (loop)
    vfs_close(node);
  return ret;
}

/* Takes over the caller's reference to node. */
static int epoll_ctl_add_locked(eventpoll_t *ep, int fd,
                                struct epoll_event *event, vfs_node_t *node,
                                vfs_node_t *source) {
  epitem_t *epi = epitem_alloc();
  if (!epi) { vfs_close(node); return -12; }
  epi->node = node;
  epi->fd = fd;
  epi->ep = ep;
  epi->event = *event;
  __atomic_store_n(&epi->oneshot, (event->events & EPOLLONESHOT) != 0, __ATOMIC_RELEASE);
  __atomic_store_n(&epi->exclusive, (event->events & EPOLLEXCLUSIVE) != 0, __ATOMIC_RELEASE);
  __atomic_store_n(&epi->registered_events, event->events, __ATOMIC_RELEASE);

  spinlock_acquire(&source->ep_lock);
  spinlock_acquire(&ep->lock);
  if ((uint32_t)fd >= ep->items_capacity) {
    if (!epoll_expand_items_locked(ep, (uint32_t)fd)) {
      spinlock_release(&ep->lock);
      spinlock_release(&source->ep_lock);
      epitem_free(epi);
      return -12; // ENOMEM
    }
  }
  if (ep->items[fd]) {
    spinlock_release(&ep->lock);
    spinlock_release(&source->ep_lock);
    epitem_free(epi);
    return -17;
  }
  ep->items[fd] = epi;
  ep->item_count++;
  if (fd >= ep->items_high) ep->items_high = fd + 1;
  if (fd < EPOLL_MAX_WATCHED)
    __atomic_add_fetch(&epoll_fd_watchers[fd], 1, __ATOMIC_RELEASE);
  __atomic_fetch_add(&ep->generation, 1, __ATOMIC_RELEASE);
  if (source->ep_watchers.next == NULL || source->ep_watchers.prev == NULL) {
    INIT_LIST_HEAD(&source->ep_watchers);
  }
  list_add_tail(&epi->ep_node_link, &source->ep_watchers);
  epitem_pin(epi, 0);
  if (!ep_source_notifies(epi)) {
    /* A thread may already be parked for the long idle gap. */
    __atomic_store_n(&ep->scan_soon, true, __ATOMIC_RELEASE);
    ep_wake_one_locked(ep);
  }
  spinlock_release(&ep->lock);
  spinlock_release(&source->ep_lock);
  if (ep_check_events(epi)) ep_add_to_ready_list(ep, epi);
  epitem_unpin(0);
  return 0;
}

int epoll_ctl_mod(eventpoll_t *ep, int fd, struct epoll_event *event) {
  if (!ep || !event) return -22;
  if (fd < 0 || fd >= EPOLL_MAX_WATCHED) return -9;
  spinlock_acquire(&ep->lock);
  epitem_t *epi = ((uint32_t)fd < ep->items_capacity) ? ep->items[fd] : NULL;
  if (!epi) { spinlock_release(&ep->lock); return -2; }
  epitem_pin(epi, 0);
  epi->event = *event;
  __atomic_store_n(&epi->ready_events, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&epi->oneshot, (event->events & EPOLLONESHOT) != 0, __ATOMIC_RELEASE);
  __atomic_store_n(&epi->exclusive, (event->events & EPOLLEXCLUSIVE) != 0, __ATOMIC_RELEASE);
  __atomic_store_n(&epi->registered_events, event->events, __ATOMIC_RELEASE);
  __atomic_store_n(&epi->oneshot_disabled, false, __ATOMIC_RELEASE);
  epi->ctl_seq++;
  __atomic_fetch_add(&epi->notify_seq, 1, __ATOMIC_ACQ_REL);
  __atomic_fetch_add(&ep->generation, 1, __ATOMIC_RELEASE);
  spinlock_release(&ep->lock);
  if (ep_check_events(epi)) ep_add_to_ready_list(ep, epi);
  epitem_unpin(0);
  return 0;
}
