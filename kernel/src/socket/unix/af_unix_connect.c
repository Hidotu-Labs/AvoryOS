// AF_UNIX – Listen / connect / accept

#include <ascension/socket/af_unix_internal.h>
#include "../../apic/lapic_timer.h"
#include "../../lock/lockdiag.h"

static volatile uint32_t unix_missing_destination_logs;
static uint32_t unix_stall_dumped;

int unix_listen_impl(socket_t *sock, int backlog) {
  if (!sock)
    return -22; // EINVAL

  unix_sock_t *usk = (unix_sock_t *)sock->sk;
  if (!usk)
    return -22;

  spinlock_acquire(&sock->lock);

  if (sock->state == SS_CONNECTED) {
    spinlock_release(&sock->lock);
    return -22;
  }
  /* listen() may update a live listener's backlog. Its pending sockets
   * remain owned by the accept queue and must still be accepted/destroyed. */
  if (!usk->is_listener) {
    usk->accept_queue_len = 0;
    usk->accept_next = NULL;
  }
  usk->is_listener = true;
  usk->backlog = (backlog > 0) ? backlog : 128;
  sock->state = SS_LISTENING;
  /* A larger backlog can make room for blocked connect() callers. */
  wait_queue_wake_all(usk->wait);

  spinlock_release(&sock->lock);

  klog_debug_puts("[OK] unix_listen: socket is now listening (backlog=");
  klog_debug_uint64(usk->backlog);
  klog_debug_puts(")\n");
  return 0;
}

int unix_connect_impl(socket_t *sock, struct sockaddr *addr, int addrlen) {
  KTRACK(KSUBSYS_AF_UNIX);
  if (!sock || !addr) {
    KTRACK_ERR(KSUBSYS_AF_UNIX, -22);
    return -22; // EINVAL
  }

  unix_sock_t *usk = (unix_sock_t *)sock->sk;
  if (!usk) {
    KTRACK_ERR(KSUBSYS_AF_UNIX, -22);
    return -22;
  }

  if (sock->state == SS_CONNECTED && sock->type != SOCK_DGRAM) {
    KTRACK_ERR(KSUBSYS_AF_UNIX, -106);
    return -106; // EISCONN
  }
  if (sock->state == SS_LISTENING) {
    KTRACK_ERR(KSUBSYS_AF_UNIX, -22);
    return -22; // EINVAL
  }

  struct sockaddr_un *sun = (struct sockaddr_un *)addr;

  unix_sock_t *dusk = unix_find_socket_by_addr_ref(sock, sun, addrlen);
  if (!dusk) {
    bool is_benign = (sun->sun_path[0] != '\0') &&
      (strcmp(sun->sun_path, "/dev/log") == 0 ||
       strncmp(sun->sun_path, "/run/systemd/journal", 20) == 0 ||
       strncmp(sun->sun_path, "/var/run/nscd", 13) == 0 ||
       strncmp(sun->sun_path, "/run/nscd", 9) == 0);

    uint32_t seen = 0;
    if (!is_benign) {
      seen = __atomic_add_fetch(&unix_missing_destination_logs, 1, __ATOMIC_RELAXED);
    }
    bool log_missing = !is_benign && (seen <= 5);
    if (!is_benign && seen == 6)
      kprintf("%s", ("[WARN] repeated missing AF_UNIX destinations suppressed\n"));
    if (log_missing)
      kprintf("%s", ("[WARN] unix_connect: destination not found: \""));
    if (sun->sun_path[0] == '\0') {
      if (log_missing) {
        kprintf("%s", ("@"));
        kprintf("%s", (sun->sun_path + 1));
        kprintf("%s", ("\" count="));
        kprintf("%llu", (unsigned long long)(seen));
        kprintf("%s", ("\n"));
      }
      KTRACK_ERR(KSUBSYS_AF_UNIX, -111);
      return -111; // ECONNREFUSED
    } else {
      if (log_missing) {
        kprintf("%s", (sun->sun_path));
        kprintf("%s", ("\" count="));
        kprintf("%llu", (unsigned long long)(seen));
        kprintf("%s", ("\n"));
      }
      KTRACK_ERR(KSUBSYS_AF_UNIX, -2);
      return -2; // ENOENT
    }
  }

  socket_t *listener_sock = dusk->parent;
  if (!af_unix_sock_live(dusk, &listener_sock) || listener_sock->closing) {
    socket_put(listener_sock);
    kprintf("%s", ("[WARN] unix_connect: destination is closing or stale\n"));
    KTRACK_ERR(KSUBSYS_AF_UNIX, -111);
    return -111; // ECONNREFUSED
  }

  if (dusk->is_syslog_sink) {
    usk->peer = dusk;
    sock->state = SS_CONNECTED;
    usk->was_connected = true;
    socket_put(listener_sock);
    return 0;
  }

  /* Datagram sockets never listen: connect() just sets the default
   * destination (sd_notify connects to /run/systemd/notify this way). */
  if (sock->type == SOCK_DGRAM) {
    if (listener_sock->type != SOCK_DGRAM) {
      socket_put(listener_sock);
      KTRACK_ERR(KSUBSYS_AF_UNIX, -91);
      return -91; // EPROTOTYPE
    }
    spinlock_acquire(&sock->lock);
    socket_t *old_peer = usk->dgram_peer && usk->peer ? usk->peer->parent : NULL;
    usk->peer = dusk;
    usk->dgram_peer = true; /* keeps the reference taken by the lookup */
    sock->state = SS_CONNECTED;
    usk->was_connected = true;
    spinlock_release(&sock->lock);
    if (old_peer)
      socket_put(old_peer);
    return 0;
  }

  if (listener_sock->state != SS_LISTENING) {
    kprintf("%s", ("[WARN] unix_connect: destination is not listening\n"));
    socket_put(listener_sock);
    KTRACK_ERR(KSUBSYS_AF_UNIX, -111);
    return -111; // ECONNREFUSED
  }

  // Create the server-side socket early so the peer link is established
  // before accept() is called.
  socket_t *server_sock =
      socket_create_in_namespace(sock->domain, sock->type, sock->protocol, listener_sock->net_ns);
  if (!server_sock) {
    socket_put(listener_sock);
    KTRACK_ERR(KSUBSYS_AF_UNIX, -12);
    return -12; // ENOMEM
  }

  unix_sock_t *server_usk = (unix_sock_t *)server_sock->sk;
  server_usk->passcred = dusk->passcred;
  /* Inherit the listener's credentials until accept() reassigns ownership to
   * the accepting thread; otherwise a client calling SO_PEERCRED before
   * accept() runs sees its own connector PID instead of the server's. */
  server_usk->owner_pid = dusk->owner_pid;
  server_usk->owner_since_ms = dusk->owner_since_ms;
  server_usk->owner_uid = dusk->owner_uid;
  server_usk->owner_gid = dusk->owner_gid;
  server_usk->owner_group_count = dusk->owner_group_count;
  if (server_usk->owner_group_count > 0) {
    uint32_t max_groups = sizeof(server_usk->owner_groups) / sizeof(server_usk->owner_groups[0]);
    if (server_usk->owner_group_count > max_groups)
      server_usk->owner_group_count = max_groups;
    memcpy(server_usk->owner_groups, dusk->owner_groups,
           server_usk->owner_group_count * sizeof(uint32_t));
  }

  int connect_error = 0;
  uint64_t deadline = usk->sndtimeo_ms > 0
      ? lapic_timer_get_ticks() + (uint64_t)usk->sndtimeo_ms : 0;
  uint64_t wait_start = lapic_timer_get_ticks();
  uint64_t last_poke = wait_start;
  bool logged_stall = false;
  spinlock_acquire(&listener_sock->lock);
  for (;;) {
    if (listener_sock->closing || listener_sock->state != SS_LISTENING) {
      connect_error = -111; // ECONNREFUSED
      goto connect_failed;
    }
    /* Linux treats a unix listener as full only when more than `backlog`
     * connections are pending, so listen(fd, 1) queues two. kwin's on-demand
     * Xwayland socket listens with a backlog of 1 and several X clients
     * connect before the server exists, so being stricter by one blocks a
     * client that Linux lets through. */
    if (dusk->accept_queue_len <= dusk->backlog)
      break;

    /* Backlog full. A listener that never accepts leaves every later
     * connector asleep here forever (kded6, kaccess and plasmashell hung on
     * the session bus this way). If the daemon is alive but idle in
     * epoll_wait, the "readable" notification for its queued connections was
     * lost, so poke it again once a second while we wait; name the listener
     * once so a genuinely wedged one can be identified. The poke also wakes
     * the other blocked connectors, so it must be limited by its own clock:
     * poking on every pass made two of them wake each other without end. */
    uint64_t now = lapic_timer_get_ticks();
    if (now - last_poke >= 1000) {
      last_poke = now;
      if (listener_sock->node)
        epoll_notify_event(listener_sock->node, POLLIN);
      else if (listener_sock->fd >= 0)
        epoll_notify_socket(listener_sock->fd, POLLIN);
      if (listener_sock->wait_queue)
        wait_queue_wake_all((wait_queue_t *)listener_sock->wait_queue);
    }
    if (!logged_stall && now - wait_start >= 15000) {
      char name[48];
      const char *src = dusk->addr.sun_path[0] ? dusk->addr.sun_path
                                               : dusk->addr.sun_path + 1;
      strncpy(name, src, sizeof(name) - 1);
      name[sizeof(name) - 1] = '\0';
      kprintf("[UNIX] connect blocked >15s: listener %s'%s' owner_pid=%u "
            "queue=%d/%d connector tgid=%u\n",
            dusk->addr.sun_path[0] ? "" : "@", name, dusk->owner_pid,
            dusk->accept_queue_len, dusk->backlog,
            sched_get_current() ? sched_get_current()->tgid : 0);
      logged_stall = true;

      /* Who is asleep on this socket? Xwayland/kwin sleeping here means a
       * lost wake-up; nobody here means nothing is serving it. Also say
       * whether the connection at the head of the queue is already dead. */
      wait_queue_t *wq = dusk->wait;
      unsigned seen_waiters = 0;
      if (wq) {
        spinlock_acquire(&wq->lock);
        for (wait_queue_entry_t *w = wq->head; w && seen_waiters < 8;
             w = w->next) {
          struct thread *wt = w->thread;
          if (!wt)
            continue;
          kprintf("[UNIX]   waiter tid=%u tgid=%u comm=%s\n", wt->tid, wt->tgid,
                wt->comm);
          seen_waiters++;
        }
        spinlock_release(&wq->lock);
      }
      kprintf("[UNIX]   waiters listed=%u head-of-queue orphaned=%d\n",
            seen_waiters, dusk->accept_next ? (int)dusk->accept_next->orphaned : -1);

      /* epoll watchers on the listener's node are what a server like Xwayland
       * is woken through. None means nothing is epoll-watching this socket
       * (server not running, or registered on a different node object). */
      unsigned ep_watchers = 0;
      struct vfs_node *lnode = listener_sock->node;
      if (lnode) {
        spinlock_acquire(&lnode->ep_lock);
        struct list_head *head = &lnode->ep_watchers;
        if (head->next && (uint64_t)head->next >= 0xFFFF800000000000ULL) {
          for (struct list_head *pos = head->next; pos && pos != head &&
               (uint64_t)pos >= 0xFFFF800000000000ULL && ep_watchers < 16;
               pos = pos->next)
            ep_watchers++;
        }
        spinlock_release(&lnode->ep_lock);
      }
      kprintf("[UNIX]   listener node=%s epoll watchers=%u\n",
            lnode ? "yes" : "NONE", ep_watchers);

      /* Once per boot: the full thread/lock report, which shows what
       * the listener and connector are actually doing. It takes socket locks,
       * so drop ours first and re-check the queue afterwards. */
      if (__atomic_exchange_n(&unix_stall_dumped, 1, __ATOMIC_RELAXED) == 0) {
        char reason[128];
        snprintf(reason, sizeof(reason),
                 "AF_UNIX connect >15s: %s'%s' pid=%u q=%d/%d ep=%u",
                 dusk->addr.sun_path[0] ? "" : "@", name, dusk->owner_pid,
                 dusk->accept_queue_len, dusk->backlog, ep_watchers);
        spinlock_release(&listener_sock->lock);
        lockdiag_dump_all(reason);
        spinlock_acquire(&listener_sock->lock);
        continue;
      }
    }
    if ((sock->flags & SOCK_NONBLOCK) ||
        (deadline && lapic_timer_get_ticks() >= deadline)) {
      connect_error = -11; // EAGAIN, not a refusal by a live listener
      goto connect_failed;
    }
    struct thread *current = sched_get_current();
    if (!current || thread_has_pending_signal(current)) {
      connect_error = -4; // EINTR
      goto connect_failed;
    }

    /* On-demand Xwayland starts after the first client connects. Other
     * clients must wait while its inherited listening socket fills up.
     * Register under the listener lock so accept() cannot lose our wake. */
    wait_queue_entry_t entry = {.thread = current};
    current->state = THREAD_BLOCKED;
    wait_queue_add(dusk->wait, &entry);
    /* Wake at least once a second to re-check and re-notify (see above). */
    uint64_t next_wake = now + 1000;
    current->wakeup_ticks = (deadline && deadline < next_wake) ? deadline
                                                               : next_wake;
    bool interrupted = thread_has_pending_signal(current);
    if (interrupted) current->state = THREAD_RUNNING;
    spinlock_release(&listener_sock->lock);
    if (!interrupted) sched_yield();
    wait_queue_remove(dusk->wait, &entry);
    current->state = THREAD_RUNNING;
    current->wakeup_ticks = 0;
    spinlock_acquire(&listener_sock->lock);
    if (thread_has_pending_signal(current)) {
      connect_error = -4;
      goto connect_failed;
    }
  }

  /* Publish the connection only after reserving an accept-queue slot.
   * Failed attempts must leave the client's state and peer link untouched. */
  usk->peer        = server_usk;
  server_usk->peer = usk;

  sock->state        = SS_CONNECTED;
  server_sock->state = SS_CONNECTED;
  usk->was_connected        = true;
  server_usk->was_connected = true;
  // Preliminary peer-cred snapshot; the client side is refreshed at accept()
  // once the daemon owns the accepted socket, and both sides refresh again
  // on every successful live SO_PEERCRED query.
  usk->peer_cred_pid = server_usk->owner_pid;
  usk->peer_cred_uid = server_usk->owner_uid;
  usk->peer_cred_gid = server_usk->owner_gid;
  usk->peer_cred_valid = true;
  unix_cache_peer_groups(usk, server_usk);
  server_usk->peer_cred_pid = usk->owner_pid;
  server_usk->peer_cred_uid = usk->owner_uid;
  server_usk->peer_cred_gid = usk->owner_gid;
  server_usk->peer_cred_valid = true;
  unix_cache_peer_groups(server_usk, usk);

  // Enqueue server socket in listener's accept queue
  server_usk->accept_next = NULL;
  if (dusk->accept_next == NULL) {
    dusk->accept_next = server_usk;
  } else {
    unix_sock_t *curr = dusk->accept_next;
    while (curr->accept_next)
      curr = curr->accept_next;
    curr->accept_next = server_usk;
  }
  dusk->accept_queue_len++;

  // Notify listener.  The epitems register on the socket's VFS node, so the
  // node walk reaches every watcher; the by-fd scan is only the fallback for
  // a nodeless socket.  The old code ran BOTH unconditionally, paying the
  // 64-instance scan on every incoming connection and notifying the same
  // epitems twice.
  if (listener_sock->node) {
    epoll_notify_event(listener_sock->node, POLLIN);
  } else if (listener_sock->fd >= 0) {
    epoll_notify_socket(listener_sock->fd, POLLIN);
  }
  if (listener_sock->wait_queue) {
    wait_queue_wake_all((wait_queue_t *)listener_sock->wait_queue);
  }
  wait_queue_wake_all(dusk->wait);

  spinlock_release(&listener_sock->lock);
  socket_put(listener_sock);
  /* The client became writable; an epoll that already watches it must hear. */
  if (sock->node)
    epoll_notify_event(sock->node, EPOLLOUT | EPOLLWRNORM);
  return 0;

connect_failed:
  spinlock_release(&listener_sock->lock);
  socket_put(server_sock);
  socket_put(listener_sock);
  return connect_error;
}

int unix_accept_impl(socket_t *sock, socket_t **newsock) {
  if (!sock || !newsock)
    return -22; // EINVAL

  unix_sock_t *usk = (unix_sock_t *)sock->sk;
  if (!usk || !usk->is_listener)
    return -22; // EINVAL

  uint64_t deadline = 0; /* SO_RCVTIMEO also limits accept(), see socket(7) */
  if (usk->rcvtimeo_ms > 0)
    deadline = lapic_timer_get_ticks() + (uint64_t)usk->rcvtimeo_ms;

  spinlock_acquire(&sock->lock);

  while (usk->accept_next == NULL) {
    struct thread *current = sched_get_current();
    if ((sock->flags & SOCK_NONBLOCK) ||
        (deadline && lapic_timer_get_ticks() >= deadline)) {
      spinlock_release(&sock->lock);
      return -11; // EAGAIN
    }
    /* Without this not even SIGKILL ends the wait: systemd-userwork sits here
     * and held up every shutdown for minutes. */
    if (thread_has_pending_signal(current)) {
      spinlock_release(&sock->lock);
      return deadline ? -4 : -512; // EINTR : ERESTARTSYS
    }

    wait_queue_entry_t entry;
    entry.thread = current;
    entry.next   = NULL;
    entry.wq = NULL;
    entry.thread_next = NULL;
    entry.thread_prev = NULL;

    current->wakeup_ticks = deadline;
    current->state = THREAD_BLOCKED;
    wait_queue_add(usk->wait, &entry);
    /* Recheck under sock->lock: connect+wake or a signal between the first
     * check and the add would otherwise be lost. */
    if (usk->accept_next != NULL || thread_has_pending_signal(current)) {
      current->state = THREAD_RUNNING;
      current->wakeup_ticks = 0;
      spinlock_release(&sock->lock);
      wait_queue_remove(usk->wait, &entry);
      current->state = THREAD_RUNNING;
      spinlock_acquire(&sock->lock);
    } else {
      spinlock_release(&sock->lock);
      sched_yield();
      wait_queue_remove(usk->wait, &entry);
      current->state = THREAD_RUNNING;
      current->wakeup_ticks = 0;

      spinlock_acquire(&sock->lock);
    }
  }

  unix_sock_t *new_usk   = usk->accept_next;
  usk->accept_next       = new_usk->accept_next;
  usk->accept_queue_len--;
  /* connect() waiters sleep on this queue when the backlog is full. */
  wait_queue_wake_all(usk->wait);

  spinlock_release(&sock->lock);

  socket_t *new_sock    = new_usk->parent;
  new_usk->is_accepted  = true;

  struct thread *current_thread = sched_get_current();
  if (current_thread) {
    new_usk->owner_pid = current_thread->tgid;
    new_usk->owner_since_ms = lapic_timer_get_ms();
    new_usk->owner_uid = current_thread->euid;
    new_usk->owner_gid = current_thread->egid;
    new_usk->owner_group_count = current_thread->supplementary_group_count;
    memcpy(new_usk->owner_groups, current_thread->supplementary_groups,
           new_usk->owner_group_count * sizeof(uint32_t));
  }
  // Refresh the client side's disconnect cache now that the daemon owns the
  // accepted socket (at connect time its owner was still the connector).
  {
    unix_sock_t *client_usk = new_usk->peer;
    if (client_usk) {
      client_usk->peer_cred_pid = new_usk->owner_pid;
      client_usk->peer_cred_uid = new_usk->owner_uid;
      client_usk->peer_cred_gid = new_usk->owner_gid;
      client_usk->peer_cred_valid = true;
      unix_cache_peer_groups(client_usk, new_usk);
      new_usk->peer_cred_pid = client_usk->owner_pid;
      new_usk->peer_cred_uid = client_usk->owner_uid;
      new_usk->peer_cred_gid = client_usk->owner_gid;
      new_usk->peer_cred_valid = true;
      unix_cache_peer_groups(new_usk, client_usk);
    }
  }

  *newsock = new_sock;

  return 0;
}
