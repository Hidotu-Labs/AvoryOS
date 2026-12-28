#include "epoll_internal.h"

/* Forward a wake to the next waiter when ready items remain. */
static void ep_chain_wake(eventpoll_t *ep) {
  if (__atomic_load_n(&ep->rdllist_count, __ATOMIC_ACQUIRE) == 0 ||
      __atomic_load_n(&ep->wq.head, __ATOMIC_RELAXED) == NULL)
    return;
  spinlock_acquire(&ep->lock);
  if (ep->rdllist_count > 0)
    ep_wake_one_locked(ep);
  spinlock_release(&ep->lock);
}

// epoll_wait Implementation

int epoll_wait_impl(eventpoll_t *ep, struct epoll_event *events, int maxevents,
                    int64_t timeout_ms) {
  if (!ep || !events || maxevents <= 0)
    return -22; // EINVAL

  // Lockless fast path: if non-blocking poll and ready list is empty, return immediately
  if (timeout_ms == 0 && __atomic_load_n(&ep->rdllist_count, __ATOMIC_ACQUIRE) == 0) {
    return 0;
  }

  int returned = 0;
  struct thread *current = sched_get_current();

  /* The wait entry is registered for each individual park, not for the whole
   * call: wakers unlink entries when they wake them (see sched/wait.c), so an
   * entry left linked across loop iterations would be gone after the first
   * wake and later events would never wake this thread again. */
  wait_queue_entry_t entry;
  entry.thread = current;
  entry.next = NULL;

  uint64_t deadline_ticks = 0;
  if (timeout_ms > 0 && timeout_ms != -1) {
    uint64_t now = lapic_timer_get_ticks();
    deadline_ticks = (uint64_t)timeout_ms > UINT64_MAX - now
                         ? UINT64_MAX : now + (uint64_t)timeout_ms;
  }

  while (returned == 0) {
    if (thread_has_pending_signal(current)) {
      returned = -4; // -EINTR
      break;
    }

    // Detach a bounded batch under ep->lock, then poll it without the lock.
    // Items remain marked on_ready_list while in_scan is true, so producers
    // know they are pending but cannot mistake them for entries on rdllist.
    int cand_count = 0;
    epitem_t *candidates[64];
    uint32_t watch_masks[64];
    uint64_t scan_sequences[64];
    int scan_limit = maxevents < 64 ? maxevents : 64;

    spinlock_acquire(&ep->lock);
    while (cand_count < scan_limit && !list_empty(&ep->rdllist)) {
      epitem_t *epi = list_first_entry(&ep->rdllist, epitem_t, rdllink);
      list_del(&epi->rdllink);
      INIT_LIST_HEAD(&epi->rdllink);
      if (ep->rdllist_count > 0)
        ep->rdllist_count--;
      __atomic_store_n(&epi->in_scan, true, __ATOMIC_RELEASE);
      __atomic_store_n(&epi->on_ready_list, true, __ATOMIC_RELEASE);
      epitem_pin(epi, (unsigned)cand_count);
      watch_masks[cand_count] =
          __atomic_load_n(&epi->registered_events, __ATOMIC_ACQUIRE) &
          ~(EPOLLET | EPOLLONESHOT | EPOLLEXCLUSIVE | EPOLLWAKEUP);
      scan_sequences[cand_count] =
          __atomic_load_n(&epi->notify_seq, __ATOMIC_ACQUIRE);
      candidates[cand_count++] = epi;
    }
    if (cand_count > 0) {
      __atomic_fetch_add(&ep->generation, 1, __ATOMIC_RELEASE);
    }
    spinlock_release(&ep->lock);

    // Poll candidates outside ep->lock to avoid lock contention and deadlocks.
    uint32_t polled_events[64];
    for (int i = 0; i < cand_count; i++) {
      polled_events[i] = ep_check_events_mask(candidates[i], watch_masks[i]);
    }

    /* Reserve the events while copying. A bad output buffer must not
     * consume an edge or disarm a one-shot watch. Copying can fault and
     * sleep, so leave the candidates in_scan and drop ep->lock. */
    struct epoll_event event_batch[64];
    uint64_t delivery_mask = 0;
    uint64_t ctl_sequences[64];
    int batch_count = 0;
    if (cand_count > 0) {
      spinlock_acquire(&ep->lock);
      for (int i = 0; i < cand_count; i++) {
        epitem_t *epi = candidates[i];
        __atomic_store_n(&epi->last_events, polled_events[i], __ATOMIC_RELEASE);
        uint32_t ready = polled_events[i] &
                          (watch_masks[i] | EPOLLERR | EPOLLHUP);
        if (!ready || epi->removed || !epi->in_scan || epi->oneshot_disabled)
          continue;
        delivery_mask |= 1ULL << i;
        ctl_sequences[i] = epi->ctl_seq;
        event_batch[batch_count] = epi->event;
        event_batch[batch_count++].events = ready;
      }
      spinlock_release(&ep->lock);
    }

    bool copy_failed = batch_count > 0 &&
        copy_to_user(&events[returned], event_batch,
                     batch_count * sizeof(struct epoll_event));

    if (cand_count > 0) {
      bool was_empty = false;
      bool notify_vfs = false;
      bool any_keep_ready = false;
      vfs_node_t *ep_vnode = NULL;

      spinlock_acquire(&ep->lock);
      was_empty = (ep->rdllist_count == 0);
      ep_vnode = ep->vfs_node;

      for (int i = 0; i < cand_count; i++) {
        epitem_t *epi = candidates[i];
        if (!__atomic_load_n(&epi->in_scan, __ATOMIC_ACQUIRE) ||
            !__atomic_load_n(&epi->on_ready_list, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&epi->removed, __ATOMIC_ACQUIRE)) {
          // EPOLL_CTL_DEL may have detached and retired this pinned item.
          continue;
        }

        bool selected = (delivery_mask & (1ULL << i)) != 0;
        bool delivered = selected && !copy_failed &&
                         ctl_sequences[i] == epi->ctl_seq;
        bool keep_ready = (selected && !delivered) ||
            scan_sequences[i] != __atomic_load_n(&epi->notify_seq, __ATOMIC_ACQUIRE);

        if (delivered && epi->oneshot) {
          __atomic_store_n(&epi->oneshot_disabled, true, __ATOMIC_RELEASE);
          __atomic_store_n(&epi->registered_events, 0, __ATOMIC_RELEASE);
          keep_ready = false;
        } else if (delivered) {
          keep_ready |= !(epi->event.events & EPOLLET);
        }

        if (keep_ready) {
          list_add_tail(&epi->rdllink, &ep->rdllist);
          ep->rdllist_count++;
          __atomic_store_n(&epi->in_scan, false, __ATOMIC_RELEASE);
        } else {
          __atomic_store_n(&epi->on_ready_list, false, __ATOMIC_RELEASE);
          INIT_LIST_HEAD(&epi->rdllink);
          __atomic_store_n(&epi->in_scan, false, __ATOMIC_RELEASE);
        }

        if (keep_ready) {
          any_keep_ready = true;
          if (was_empty && ep_vnode)
            notify_vfs = true;
        }
      }

      if (any_keep_ready) {
        ep_wake_one_locked(ep);
        ep->generation++;
      }
      spinlock_release(&ep->lock);

      if (notify_vfs && ep_vnode) {
        epoll_notify_event(ep_vnode, EPOLLIN);
      }
    }

    for (int i = 0; i < cand_count; i++) {
      epitem_unpin(i);
    }

    returned = copy_failed ? -14 : returned + batch_count;
    if (returned != 0)
      break;

    // 6. Immediate return on non-blocking poll
    if (timeout_ms == 0)
      break;

    // 7. Rate-limited fallback rescan of every watched item, outside ep->lock.
    ep_rescan_items(ep);

    // 8. Prepare to block under ep->lock
    spinlock_acquire(&ep->lock);

    // If ready list is non-empty, loop back immediately
    if (ep->rdllist_count > 0 || !list_empty(&ep->rdllist)) {
      spinlock_release(&ep->lock);
      continue;
    }

    current->state = THREAD_BLOCKED;
    uint64_t scan_at = __atomic_load_n(&ep->next_scan_ticks, __ATOMIC_RELAXED);
    if (timeout_ms > 0 && timeout_ms != -1) {
      current->wakeup_ticks =
          (deadline_ticks < scan_at) ? deadline_ticks : scan_at;
    } else if (timeout_ms == -1) {
      current->wakeup_ticks = scan_at;
    } else {
      current->wakeup_ticks = 0;
    }

    // Re-check ready list and pending signals one last time before releasing lock
    bool list_ready = ep->rdllist_count > 0 || !list_empty(&ep->rdllist);
    bool sig_pending = !list_ready && thread_has_pending_signal(current);
    if (list_ready || sig_pending) {
      current->state = THREAD_RUNNING;
      current->wakeup_ticks = 0;
      spinlock_release(&ep->lock);
      if (sig_pending) {
        returned = -4; // -EINTR
        break;
      }
      continue;
    }

    wait_queue_add(&ep->wq, &entry);
    spinlock_release(&ep->lock);

    // 9. Yield execution
    sched_yield();

    wait_queue_remove(&ep->wq, &entry);
    current->state = THREAD_RUNNING;
    current->wakeup_ticks = 0;

    if (thread_has_pending_signal(current)) {
      returned = -4; // -EINTR
      break;
    }

    // Check timeout
    if (timeout_ms > 0 && timeout_ms != -1) {
      if (deadline_ticks != 0 && lapic_timer_get_ticks() >= deadline_ticks) {
        break;
      }
    }
  }

  current->state = THREAD_RUNNING;
  current->wakeup_ticks = 0;

  /* Items still queued (maxevents cap, level-triggered requeue) or a wake we
   * did not consume (EINTR/timeout) must reach another waiter. */
  ep_chain_wake(ep);

  return returned;
}

// Epoll FD Management

int epoll_alloc_fd(eventpoll_t *ep, uint64_t flags) {
  struct thread *t = sched_get_current();
  if (!t)
    return -1;

  int fd = alloc_fd(t);
  if (fd < 0)
    return -24; // EMFILE

  /* vfs_close still accesses the node after its close callback returns the
   * epoll slot to the pool. Give each incarnation its own node. */
  vfs_node_t *node = kmalloc(sizeof(*node));
  if (!node) {
    fd_release_reserved(t, fd);
    return -12;
  }
  vfs_node_init(node);
  node->flags = FS_EPOLL | FS_POLL_NOTIFIES;
  node->inode = (uint32_t)(uint64_t)ep;
  node->device = ep;
  node->wait_queue = &ep->wq;

  // Set epoll VFS operations
  node->read = epoll_vfs_read;
  node->write = epoll_vfs_write;
  /* One epoll reference belongs to the node. dup/fork share VFS refs;
   * adding an epoll ref on each open leaks it at the last VFS close. */
  node->close = epoll_vfs_close;
  node->poll = epoll_vfs_poll;

  ep->fd = fd;
  ep->vfs_node = node; // Store for nested epoll propagation
  spinlock_acquire(&t->files->lock);
  t->files->fd_offsets[fd] = 0;
  t->files->fd_flags[fd] = (flags & EPOLL_CLOEXEC) ? (1ULL << 24) : 0;
  t->files->fds[fd] = node;
  fd_path_set(t, fd, "anon_inode:[eventpoll]");
  spinlock_release(&t->files->lock);

  return fd;
}

eventpoll_t *epoll_from_fd(int fd) {
  struct thread *t = sched_get_current();
  if (!t)
    return NULL;

  if (fd < 0 || fd >= MAX_FDS)
    return NULL;

  spinlock_acquire(&t->files->lock);
  if ((uint32_t)fd >= t->files->capacity) {
    spinlock_release(&t->files->lock);
    return NULL;
  }
  vfs_node_t *node = t->files->fds[fd];
  if (!node || node == (vfs_node_t *)-1 ||
      (node->flags & FS_TYPE_MASK) != FS_EPOLL) {
    spinlock_release(&t->files->lock);
    return NULL;
  }
  vfs_node_ref(node);
  t->active_epoll_node = node;
  spinlock_release(&t->files->lock);
  return (eventpoll_t *)node->device;
}

int epoll_close_fd(int fd) {
  struct thread *t = sched_get_current();
  if (!t || !t->files)
    return -9; // EBADF

  if (fd < 0 || fd >= MAX_FDS)
    return -9; // EBADF

  spinlock_acquire(&t->files->lock);
  if ((uint32_t)fd >= t->files->capacity) {
    spinlock_release(&t->files->lock);
    return -9; // EBADF
  }
  vfs_node_t *node = t->files->fds[fd];
  if (!node || node == (vfs_node_t *)-1) { /* an allocation reservation */
    spinlock_release(&t->files->lock);
    return -9; // EBADF
  }

  if ((node->flags & FS_TYPE_MASK) != FS_EPOLL) {
    spinlock_release(&t->files->lock);
    return -22; // EINVAL
  }

  // Clear FD
  t->files->fds[fd] = NULL;
  t->files->fd_offsets[fd] = 0;
  t->files->fd_flags[fd] = 0;
  fd_path_clear(t, fd);
  if ((uint32_t)fd < t->files->next_fd)
    t->files->next_fd = (uint32_t)fd;
  spinlock_release(&t->files->lock);

  // Release epoll reference through VFS close
  if (node) {
    vfs_close(node);
  }

  return 0;
}

// Epoll VFS Operations

uint32_t epoll_vfs_read(struct vfs_node *node, uint32_t offset, uint32_t size,
                        uint8_t *buffer) {
  (void)node;
  (void)offset;
  (void)size;
  (void)buffer;
  // epoll instances are not readable via read()
  return 0;
}

uint32_t epoll_vfs_write(struct vfs_node *node, uint32_t offset, uint32_t size,
                         uint8_t *buffer) {
  (void)node;
  (void)offset;
  (void)size;
  (void)buffer;
  // epoll instances are not writable via write()
  return 0;
}

void epoll_vfs_close(struct vfs_node *node) {
  if (!node)
    return;
  eventpoll_t *ep = (eventpoll_t *)node->device;
  node->device = NULL;
  node->wait_queue = NULL;
  if (ep) {
    ep->vfs_node = NULL;
    epoll_put(ep);
  }
}

int epoll_vfs_poll(struct vfs_node *node, int events) {
  if (!node)
    return POLLNVAL;

  eventpoll_t *ep = (eventpoll_t *)node->device;
  if (!ep)
    return POLLNVAL;

  int revents = 0;

  /* poll/ppoll/select on an epoll fd never reach epoll_wait's rescan, so a
   * missed producer notification would leave the fd unreadable forever
   * (KWin's libinput thread ppolls its epoll fd: a lost evdev notify froze
   * all input). Run the same rate-limited rescan here, but only from a plain
   * poll: inside epoll_wait (nested epoll) this thread's pin slots are busy
   * and the outer epoll_wait rescans on its own. */
  if ((events & POLLIN) &&
      __atomic_load_n(&ep->rdllist_count, __ATOMIC_ACQUIRE) == 0 &&
      hal_irq_enabled()) {
    struct thread *t = sched_get_current();
    bool pins_free = t != NULL;
    for (unsigned i = 0; pins_free && i < 64; i++)
      pins_free = t->active_epoll_items[i] == NULL;
    if (pins_free)
      ep_rescan_items(ep);
  }

  // Lockless check: ready list count and head pointer
  if (__atomic_load_n(&ep->rdllist_count, __ATOMIC_ACQUIRE) > 0) {
    if (events & POLLIN)
      revents |= POLLIN;
  }
  // Always writable (for poll purposes)
  if (events & POLLOUT)
    revents |= POLLOUT;

  return revents;
}

// Event Notification

void epoll_notify_event(struct vfs_node *node, uint32_t events) {
  if (!node || (uint64_t)node < 0xFFFF800000000000ULL)
    return;

  node = vfs_backing_node(node);

  // Lazy-init check for node notification list
  if (node->ep_watchers.next == NULL || (uint64_t)node->ep_watchers.next < 0xFFFF800000000000ULL ||
      node->ep_watchers.next == &node->ep_watchers)
    return;

  spinlock_acquire(&node->ep_lock);
  if (node->ep_watchers.next == NULL || (uint64_t)node->ep_watchers.next < 0xFFFF800000000000ULL ||
      node->ep_watchers.next == &node->ep_watchers) {
    spinlock_release(&node->ep_lock);
    return;
  }
  struct list_head *pos, *n;
  list_for_each_safe(pos, n, &node->ep_watchers) {
    if ((uint64_t)pos < 0xFFFF800000000000ULL)
      break;
    epitem_t *epi = list_entry(pos, epitem_t, ep_node_link);
    if ((uint64_t)epi < 0xFFFF800000000000ULL)
      continue;
    eventpoll_t *ep = epi->ep;
    if (!ep || (uint64_t)ep < 0xFFFF800000000000ULL)
      continue;

    // Skip disabled oneshot items
    if (__atomic_load_n(&epi->oneshot, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&epi->oneshot_disabled, __ATOMIC_ACQUIRE))
      continue;

    uint32_t mask =
        events & (__atomic_load_n(&epi->registered_events, __ATOMIC_ACQUIRE) |
                  EPOLLERR | EPOLLHUP);
    if (!mask)
      continue;

    /* Record the notification and queue a candidate.  The waiter polls the
     * fd again before delivery because readiness may change meanwhile. */
    __atomic_fetch_or(&epi->ready_events, mask, __ATOMIC_RELAXED);

    // ep_add_to_ready_list now handles both adding to the ready list AND
    // waking up waiters atomically under ep->lock, eliminating the
    // missed-wakeup race.
    ep_add_to_ready_list(ep, epi);

    // EPOLLEXCLUSIVE: stop after waking the first matching watcher so only
    // one epoll instance is woken per event (prevents thundering herd).
    if (__atomic_load_n(&epi->exclusive, __ATOMIC_ACQUIRE))
      break;
  }
  spinlock_release(&node->ep_lock);
}

// Notify epoll by socket FD (for abstract sockets without VFS node)
void epoll_notify_socket(int fd, uint32_t events) {
  if (fd < 0 || fd >= EPOLL_MAX_WATCHED)
    return;

  /* Fast path: if no epoll instance is watching this socket descriptor, return
   * immediately in 1 cycle without scanning epoll_table or acquiring locks. */
  if (__atomic_load_n(&epoll_fd_watchers[fd], __ATOMIC_ACQUIRE) == 0)
    return;

  /* Walk only live instances: the free-bitmap marks in-use slots (1 = free),
   * so a system with a handful of epoll instances open does a handful of
   * iterations instead of probing every slot.  The bitmap and
   * epoll_table[] are read racily, exactly as the old loop did - a slot
   * missed in this instant is covered by epoll_wait's rate-limited rescan. */
  for (unsigned word = 0; word < EPOLL_BITMAP_WORDS; word++) {
    uint64_t live = ~__atomic_load_n(&epoll_free_bitmap[word], __ATOMIC_RELAXED);
    while (live) {
      int i = (int)(word * 64) + __builtin_ctzll(live);
      live &= live - 1;
      if (i >= EPOLL_MAX_INSTANCES)
        continue;
      spinlock_acquire(&epoll_table_lock);
      eventpoll_t *ep = epoll_table[i];
      uint64_t refs = ep ? __atomic_load_n(&ep->refcount, __ATOMIC_RELAXED) : 0;
      while (refs && !__atomic_compare_exchange_n(&ep->refcount, &refs, refs + 1,
                 false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {}
      spinlock_release(&epoll_table_lock);
      if (!refs) continue; // destruction already owns this slot
      spinlock_acquire(&ep->lock);
      epitem_t *epi = ((uint32_t)fd < ep->items_capacity) ? ep->items[fd] : NULL;
      if (epi) __atomic_add_fetch(&epi->refcount, 1, __ATOMIC_RELAXED);
      spinlock_release(&ep->lock);
      if (epi) {
        __atomic_fetch_or(&epi->ready_events, events, __ATOMIC_RELAXED);
        ep_add_to_ready_list(ep, epi);
        epitem_free(epi);
      }
      epoll_put(ep);
    }
  }
}

// Epoll Subsystem Initialization

void epoll_init(void) {
  memset(epoll_table, 0, sizeof(epoll_table));
  memset(epoll_free_bitmap, 0xff, sizeof(epoll_free_bitmap));
  memset((void *)epoll_fd_watchers, 0, sizeof(epoll_fd_watchers));
  spinlock_init(&epoll_table_lock);

  kprintf("%s", ("[OK] Epoll subsystem initialized (max instances: "));
  kprintf("%llu", (unsigned long long)(EPOLL_MAX_INSTANCES));
  kprintf("%s", (", max watched FDs: "));
  kprintf("%llu", (unsigned long long)(EPOLL_MAX_WATCHED));
  kprintf("%s", (")\n"));
}
