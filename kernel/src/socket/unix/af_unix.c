// AF_UNIX Socket Family – lifecycle, ops vector, and registration
//
// I/O         → af_unix_io.c
// Bind        → af_unix_bind.c
// Connect     → af_unix_connect.c
// Socket opts → af_unix_sockopt.c
// Address reg → af_unix_addr.c

#include <ascension/socket/af_unix_internal.h>
#include "../../apic/lapic_timer.h"

// ── Forward declarations from sub-modules ────────────────────────────────────

// af_unix_bind.c
int unix_bind_impl(socket_t *sock, struct sockaddr *addr, int addrlen);

// af_unix_connect.c
int unix_listen_impl(socket_t *sock, int backlog);
int unix_connect_impl(socket_t *sock, struct sockaddr *addr, int addrlen);
int unix_accept_impl(socket_t *sock, socket_t **newsock);

// af_unix_io.c
ssize_t unix_send_impl(socket_t *sock, const void *buf, size_t len, int flags);
ssize_t unix_recv_impl(socket_t *sock, void *buf, size_t len, int flags);
ssize_t unix_sendto_impl(socket_t *sock, const void *buf, size_t len,
                         int flags, struct sockaddr *dest_addr, int addrlen);
ssize_t unix_recvfrom_impl(socket_t *sock, void *buf, size_t len, int flags,
                           struct sockaddr *src_addr, int *addrlen);
ssize_t unix_sendmsg_impl(socket_t *sock, struct msghdr *msg, int flags);
ssize_t unix_recvmsg_impl(socket_t *sock, struct msghdr *msg, int flags);

// af_unix_sockopt.c
int unix_getsockopt_impl(socket_t *sock, int level, int optname,
                         void *optval, int *optlen);
int unix_setsockopt_impl(socket_t *sock, int level, int optname,
                         const void *optval, int optlen);
int unix_getsockname_impl(socket_t *sock, struct sockaddr *addr, int *addrlen);
int unix_getpeername_impl(socket_t *sock, struct sockaddr *addr, int *addrlen);

// ── Local types (SO_PEERCRED / SO_RCVTIMEO helpers not needed here) ──────────

// ── Shutdown ─────────────────────────────────────────────────────────────────

static int unix_shutdown(socket_t *sock, int how) {
  if (!sock || !sock->sk)
    return -22; // EINVAL

  unix_sock_t *usk = (unix_sock_t *)sock->sk;

  // Only sockets that were ever connected can be shut down.
  // was_connected is set when SS_CONNECTED is first reached and never cleared,
  // so it survives peer teardown (which resets state -> SS_UNCONNECTED and
  // peer -> NULL). A listening socket or a freshly-created socket that never
  // completed a connect gets ENOTCONN; a socket whose peer already called
  // close() succeeds as a no-op (matching Linux behaviour).
  if (!usk->was_connected) {
    kprintf("%s", ("[WARN] unix_shutdown: socket not connected\n"));
    return -107; // ENOTCONN
  }

  if (how != SHUT_RD && how != SHUT_WR && how != SHUT_RDWR) {
    kprintf("%s", ("[WARN] unix_shutdown: invalid how="));
    kprintf("%llu", (unsigned long long)(how));
    kprintf("%s", ("\n"));
    return -22; // EINVAL
  }

  socket_t *peer_sock = NULL;
  spinlock_acquire(&sock->lock);
  unix_sock_t *peer = usk->peer; // may be NULL if peer already closed
  if (peer && peer->parent && socket_try_get(peer->parent))
    peer_sock = peer->parent;

  switch (how) {
  case SHUT_RD:
    usk->read_shutdown = true;
    break;

  case SHUT_WR:
    usk->write_shutdown = true;
    break;

  case SHUT_RDWR:
    usk->read_shutdown  = true;
    usk->write_shutdown = true;
    break;
  }
  spinlock_release(&sock->lock);

  if (how == SHUT_RD || how == SHUT_RDWR) {
    if (usk->wait)
      wait_queue_wake_all(usk->wait);
    if (sock->node)
      epoll_notify_event(sock->node, EPOLLIN | EPOLLHUP | EPOLLRDHUP);
  }

  if (peer_sock) {
    peer = (unix_sock_t *)peer_sock->sk;
    if (peer) {
      /* Serialize with peer->recv_lock so a concurrent reader/writer checking
       * shutdown under recv_lock before wait_queue_add/recheck cannot park
       * after this wakeup fires. */
      spinlock_acquire(&peer->recv_lock);
      spinlock_release(&peer->recv_lock);
      if (peer->wait)
        wait_queue_wake_all(peer->wait);
    }
    if (peer_sock->node)
      epoll_notify_event(peer_sock->node, EPOLLIN | EPOLLHUP | EPOLLRDHUP);
    socket_put(peer_sock);
  }

  return 0;
}

// ── Poll ─────────────────────────────────────────────────────────────────────

static int unix_poll(socket_t *sock, int events) {
  if (!sock || !sock->sk)
    return 0;

  unix_sock_t *usk = (unix_sock_t *)sock->sk;
  int revents = 0;

  if (sock->error)
    revents |= 0x008; // POLLERR

  bool has_data = false;
  spinlock_acquire(&usk->recv_lock);
  if (sock->type == SOCK_SEQPACKET || sock->type == SOCK_DGRAM) {
    has_data = (usk->packet_queue_head != NULL);
  } else {
    has_data = (usk->recv_buf_count > 0);
    // Zero-payload SCM_RIGHTS still makes recvmsg readable.
    if (!has_data && usk->scm_queue_head != NULL &&
        usk->bytes_read >= usk->scm_queue_head->stream_offset)
      has_data = true;
  }
  spinlock_release(&usk->recv_lock);

  bool has_peer = false;
  bool peer_write_shutdown = false;
  spinlock_acquire(&sock->lock);
  unix_sock_t *peer = usk->peer;
  if (peer) {
    has_peer = true;
    peer_write_shutdown = peer->write_shutdown;
  }
  spinlock_release(&sock->lock);

  if (has_data) {
    revents |= 0x001; // POLLIN
    revents |= 0x040; // POLLRDNORM
  }

  if (sock->state == SS_DISCONNECTING ||
      (usk->was_connected && (!has_peer || (usk->read_shutdown && usk->write_shutdown)))) {
    revents |= 0x010;  // POLLHUP
    revents |= 0x2000; // EPOLLRDHUP
    revents |= 0x001;  // POLLIN (EOF)
  }

  if (has_peer && peer_write_shutdown) {
    revents |= 0x2000; // EPOLLRDHUP
    if (!has_data) {
      revents |= 0x001;  // POLLIN (EOF)
      revents |= 0x040;  // POLLRDNORM
    }
  }

  if (sock->type == SOCK_DGRAM && !usk->write_shutdown) {
    revents |= 0x004; // POLLOUT
    revents |= 0x100; // POLLWRNORM
  } else if (sock->state == SS_CONNECTED && has_peer && !usk->write_shutdown) {
    // Level-triggered epoll re-reports POLLOUT forever; lying when the peer
    // ring is full turns any EPOLLOUT watch (PipeWire/wireplumber main loop)
    // into a 100% CPU spin. Gate on actual peer space (try-lock only: poll
    // must never block). No recv_buf yet means empty -> writable.
    bool peer_has_space = true;
    socket_t *peer_sock = NULL;
    unix_sock_t *peer_usk = NULL;
    spinlock_acquire(&sock->lock);
    {
      unix_sock_t *p = usk->peer;
      if (p && p->parent && socket_try_get(p->parent)) {
        peer_sock = p->parent;
        peer_usk = p;
      }
    }
    spinlock_release(&sock->lock);
    if (peer_sock && peer_usk) {
      if (sock->type == SOCK_SEQPACKET || sock->type == SOCK_DGRAM) {
        if (spinlock_try_acquire(&peer_usk->recv_lock)) {
          peer_has_space =
              (peer_usk->packet_queue_bytes < 4 * 1024 * 1024);
          spinlock_release(&peer_usk->recv_lock);
        }
      } else {
        if (spinlock_try_acquire(&peer_usk->recv_lock)) {
          if (peer_usk->recv_buf && peer_usk->recv_buf_size > 0) {
            peer_has_space = (peer_usk->recv_buf_count < peer_usk->recv_buf_size);
          } else {
            peer_has_space = true;
          }
          spinlock_release(&peer_usk->recv_lock);
        }
      }
      socket_put(peer_sock);
    }
    if (peer_has_space) {
      revents |= 0x004; // POLLOUT
      revents |= 0x100; // POLLWRNORM
    }
  }

  if (usk->is_listener && usk->accept_next)
    revents |= 0x001; // POLLIN

  // POLLERR/POLLHUP must be reported even when not asked for (pipes do this);
  // otherwise a POLLIN-only waiter never learns the peer closed and spins or
  // sleeps depending on the notify cache.
  return revents & (events | 0x008 | 0x010 | 0x020 | 0x2000);
}

// ── ioctl ────────────────────────────────────────────────────────────────────

static int unix_ioctl(socket_t *sock, uint32_t request, uint64_t arg) {
  if (!sock || !sock->sk)
    return -22;

  unix_sock_t *usk = (unix_sock_t *)sock->sk;

  switch (request) {
  case 0x541B: { // FIONREAD
    if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(int)))
      return -14; // EFAULT
    int unread = 0;
    spinlock_acquire(&usk->recv_lock);
    if (sock->type == SOCK_SEQPACKET || sock->type == SOCK_DGRAM) {
      unread = usk->packet_queue_head ? (int)usk->packet_queue_head->data_len : 0;
    } else {
      unread = (int)usk->recv_buf_count;
    }
    spinlock_release(&usk->recv_lock);
    if (copy_to_user((void *)arg, &unread, sizeof(int)) != 0)
      return -14;
    return 0;
  }
  case 0x5411: { // SIOCOUTQ / TIOCOUTQ
    /* Linux reports bytes this socket sent that the peer has not read yet.
     * A connected peer's receive queue holds only our data, so its fill level
     * is that count. dbus-broker treats ENOTTY here as fatal (-ENOTRECOVERABLE)
     * and takes the system bus down with it. Unconnected sockets report 0. */
    if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(int)))
      return -14; // EFAULT
    int queued = 0;
    socket_t *peer_sock = NULL;
    unix_sock_t *peer_usk = NULL;
    spinlock_acquire(&sock->lock);
    {
      unix_sock_t *p = usk->peer;
      if (p && p->parent && socket_try_get(p->parent)) {
        peer_sock = p->parent;
        peer_usk = p;
      }
    }
    spinlock_release(&sock->lock);
    if (peer_sock && peer_usk) {
      spinlock_acquire(&peer_usk->recv_lock);
      if (sock->type == SOCK_SEQPACKET || sock->type == SOCK_DGRAM)
        queued = (int)peer_usk->packet_queue_bytes;
      else
        queued = (int)peer_usk->recv_buf_count;
      spinlock_release(&peer_usk->recv_lock);
      socket_put(peer_sock);
    }
    if (copy_to_user((void *)arg, &queued, sizeof(int)) != 0)
      return -14;
    return 0;
  }
  case 0x5421: { // FIONBIO
    int *val = (int *)arg;
    if (!val)
      return -14;
    if (*val)
      sock->flags |= SOCK_NONBLOCK;
    else
      sock->flags &= ~SOCK_NONBLOCK;
    return 0;
  }
  default:
    return -25; // ENOTTY
  }
}

// ── Operations vector ────────────────────────────────────────────────────────

static sock_ops_t unix_ops = {
    .bind        = unix_bind_impl,
    .connect     = unix_connect_impl,
    .listen      = unix_listen_impl,
    .accept      = unix_accept_impl,
    .send        = unix_send_impl,
    .recv        = unix_recv_impl,
    .sendto      = unix_sendto_impl,
    .recvfrom    = unix_recvfrom_impl,
    .sendmsg     = unix_sendmsg_impl,
    .recvmsg     = unix_recvmsg_impl,
    .getsockopt  = unix_getsockopt_impl,
    .setsockopt  = unix_setsockopt_impl,
    .getsockname = unix_getsockname_impl,
    .getpeername = unix_getpeername_impl,
    .shutdown    = unix_shutdown,
    .poll        = unix_poll,
    .ioctl       = unix_ioctl,
    .destroy     = unix_destroy,
};

// ── Family structure ─────────────────────────────────────────────────────────

static net_family_t unix_family = {
    .family = AF_UNIX,
    .create = unix_create,
    .next   = NULL,
};

// ── Creation ─────────────────────────────────────────────────────────────────

int unix_create(socket_t *sock, int protocol) {
  if (!sock)
    return -22; // EINVAL

  if (protocol != 0) {
    kprintf("%s", ("[WARN] unix_create: protocol must be 0 for AF_UNIX (got "));
    kprintf("%llu", (unsigned long long)(protocol));
    kprintf("%s", (")\n"));
    return -EPROTONOSUPPORT;
  }

  if (sock->type != SOCK_STREAM && sock->type != SOCK_DGRAM &&
      sock->type != SOCK_SEQPACKET) {
    kprintf("%s", ("[WARN] unix_create: unsupported socket type "));
    kprintf("%llu", (unsigned long long)(sock->type));
    kprintf("%s", (" for AF_UNIX\n"));
    return -EPROTONOSUPPORT;
  }

  unix_sock_t *usk = kmalloc(sizeof(unix_sock_t));
  if (!usk) {
    kprintf("%s", ("[ERR] unix_create: failed to allocate unix_sock_t\n"));
    return -12; // ENOMEM
  }

  memset(usk, 0, sizeof(unix_sock_t));

  struct thread *owner = sched_get_current();
  if (owner) {
    _Static_assert(MAX_SUPPLEMENTARY_GROUPS <= 32, "Unix credential group storage");
    usk->owner_pid = owner->tgid;
    usk->owner_since_ms = lapic_timer_get_ms();
    usk->owner_uid = owner->euid;
    usk->owner_gid = owner->egid;
    usk->owner_group_count = owner->supplementary_group_count;
    memcpy(usk->owner_groups, owner->supplementary_groups,
           usk->owner_group_count * sizeof(uint32_t));
  }

  usk->parent           = sock;
  usk->peer             = NULL;
  usk->dgram_peer       = false;
  usk->listener         = NULL;
  usk->backlog          = 0;
  usk->accept_queue_len = 0;
  usk->accept_next      = NULL;
  usk->is_listener      = false;
  usk->is_accepted      = false;
  usk->is_abstract      = false;
  usk->read_shutdown    = false;
  usk->write_shutdown   = false;
  usk->orphaned         = false;
  usk->accepted_orphaned = false;
  usk->was_connected    = false;
  usk->passcred         = false;
  usk->rcvtimeo_ms      = 0;
  usk->sndtimeo_ms      = 0;

  usk->addr.sun_family  = AF_UNIX;
  usk->addr.sun_path[0] = '\0';
  usk->addr_len         = 0;

  usk->wait = (wait_queue_t *)sock->wait_queue;

  INIT_LIST_HEAD(&usk->bind_node);

  // Receive buffer (lazy allocation on demand)
  usk->recv_buf = NULL;
  usk->recv_buf_size = 0;
  usk->recv_buf_head = 0;
  usk->recv_buf_tail = 0;
  usk->recv_buf_count = 0;
  usk->recv_buf_mask = 0;
  spinlock_init(&usk->recv_lock);

  // Send buffer (lazy allocation on demand)
  usk->send_buf = NULL;
  usk->send_buf_size = 0;
  usk->send_buf_head = 0;
  usk->send_buf_tail = 0;
  spinlock_init(&usk->send_lock);

  sock->sk  = usk;
  sock->ops = &unix_ops;

  return 0;
}

// ── Destruction ──────────────────────────────────────────────────────────────

void unix_destroy(socket_t *sock) {
  if (!sock)
    return;

  unix_sock_t *usk = (unix_sock_t *)sock->sk;
  if (!usk)
    return;

  // Remove from bound list.  New lookups cannot find this socket after this.
  spinlock_acquire(&unix_bound_lock);
  if (!list_empty(&usk->bind_node))
    list_del(&usk->bind_node);
  spinlock_release(&unix_bound_lock);

  if (usk->bound_vnode) {
    vfs_node_t *bound = usk->bound_vnode;
    usk->bound_vnode = NULL;
    bound->device = NULL;
    vfs_close(bound); // release the reference transferred at bind time
  }

  // Detach the peer before freeing buffers so concurrent I/O stops seeing us.
  spinlock_acquire(&sock->lock);
  unix_sock_t *peer = usk->peer;
  bool is_dgram_peer = usk->dgram_peer;
  socket_t *peer_parent = (peer && peer->parent) ? peer->parent : NULL;
  bool peer_pinned = false;
  if (peer_parent && !is_dgram_peer)
    peer_pinned = socket_try_get(peer_parent);
  usk->peer = NULL;
  usk->dgram_peer = false;
  spinlock_release(&sock->lock);

  if (peer && is_dgram_peer) {
    /* One-way datagram destination: only drop the pinning reference. */
    if (peer_parent)
      socket_put(peer_parent);
  } else if (peer && peer_pinned) {
    /* Acquire peer->recv_lock before peer_parent->lock (matching af_unix_io.c
     * recv_lock -> parent->lock order) so concurrent readers/writers checking
     * state under recv_lock cannot miss SS_UNCONNECTED before parking. */
    spinlock_acquire(&peer->recv_lock);
    spinlock_acquire(&peer_parent->lock);
    if (peer->peer == usk)
      peer->peer = NULL;
    peer_parent->state = SS_UNCONNECTED;
    spinlock_release(&peer_parent->lock);
    spinlock_release(&peer->recv_lock);

    if (peer_parent->wait_queue)
      wait_queue_wake_all((wait_queue_t *)peer_parent->wait_queue);
    if (peer_parent->node)
      epoll_notify_event(peer_parent->node, EPOLLIN | EPOLLHUP | EPOLLRDHUP);
    if (peer->wait)
      wait_queue_wake_all(peer->wait);

    socket_put(peer_parent);
  }

  // Destroy pending accept-queue entries.
  if (usk->is_listener) {
    unix_sock_t *curr = usk->accept_next;
    while (curr) {
      unix_sock_t *next = curr->accept_next;
      socket_put(curr->parent);
      curr = next;
    }
    usk->accept_next = NULL;
  }

  unix_scm_msg_t *scm_msg = usk->scm_queue_head;
  while (scm_msg) {
    unix_scm_msg_t *next = scm_msg->next;
    for (int i = 0; i < scm_msg->count; i++) {
      if (scm_msg->fds[i].node) {
        vfs_close(scm_msg->fds[i].node);
        scm_msg->fds[i].node = NULL;
      }
    }
    kfree(scm_msg);
    scm_msg = next;
  }
  usk->scm_queue_head = NULL;
  usk->scm_queue_tail = NULL;

  unix_packet_t *pkt = usk->packet_queue_head;
  while (pkt) {
    unix_packet_t *next = pkt->next;
    if (pkt->scm) {
      for (int i = 0; i < pkt->scm->count; i++) {
        if (pkt->scm->fds[i].node) {
          vfs_close(pkt->scm->fds[i].node);
          pkt->scm->fds[i].node = NULL;
        }
      }
      kfree(pkt->scm);
      pkt->scm = NULL;
    }
    kfree(pkt);
    pkt = next;
  }
  usk->packet_queue_head = NULL;
  usk->packet_queue_tail = NULL;
  usk->packet_queue_bytes = 0;

  if (usk->recv_buf) {
    kfree(usk->recv_buf);
    usk->recv_buf = NULL;
    usk->recv_buf_size = 0;
    usk->recv_buf_head = 0;
    usk->recv_buf_tail = 0;
    usk->recv_buf_count = 0;
    usk->recv_buf_mask = 0;
  }

  if (usk->send_buf) {
    kfree(usk->send_buf);
    usk->send_buf = NULL;
  }

  wait_queue_wake_all(usk->wait);

  if (sock->wait_queue)
    wait_queue_wake_all((wait_queue_t *)sock->wait_queue);

  // If still in a listener's queue, mark as orphaned and let accept() free it
  if (usk->listener) {
    usk->orphaned = true;
    usk->parent   = NULL;
    sock->sk      = NULL;
    return;
  }

  kfree(usk);
  sock->sk = NULL;
}

// ── Public accessors ─────────────────────────────────────────────────────────

net_family_t *unix_get_family(void) { return &unix_family; }
sock_ops_t   *unix_get_ops(void)    { return &unix_ops; }

// ── Initialisation ───────────────────────────────────────────────────────────

static void af_unix_create_sink(const char *path) {
  socket_t *sock = kmalloc(sizeof(socket_t));
  unix_sock_t *usk = kmalloc(sizeof(unix_sock_t));
  if (!sock || !usk) {
    if (sock) kfree(sock);
    if (usk) kfree(usk);
    return;
  }
  memset(sock, 0, sizeof(socket_t));
  memset(usk, 0, sizeof(unix_sock_t));

  sock->domain = AF_UNIX;
  sock->type = SOCK_DGRAM;
  sock->state = SS_UNCONNECTED;
  sock->ops = &unix_ops;
  sock->sk = usk;
  sock->refcount = 1000000;
  sock->table_index = -1;
  spinlock_init(&sock->lock);
  socket_wait_queue_init(sock);

  usk->parent = sock;
  usk->addr.sun_family = AF_UNIX;
  strncpy(usk->addr.sun_path, path, UNIX_PATH_MAX - 1);
  usk->addr_len = sizeof(struct sockaddr_un);
  usk->is_syslog_sink = true;
  usk->wait = (wait_queue_t *)sock->wait_queue;
  INIT_LIST_HEAD(&usk->bind_node);
  spinlock_init(&usk->recv_lock);
  spinlock_init(&usk->send_lock);

  spinlock_acquire(&unix_bound_lock);
  list_add_tail(&usk->bind_node, &unix_bound_list);
  spinlock_release(&unix_bound_lock);
}

void unix_diag_describe(socket_t *sock, char *out, size_t outsz) {
  if (!sock || !sock->sk || !out || outsz < 2)
    return;
  unix_sock_t *usk = (unix_sock_t *)sock->sk;

  size_t rb = 0, br = 0, scm_off = 0;
  bool scm = false, dgram = false;
  spinlock_acquire(&usk->recv_lock);
  rb = usk->recv_buf_count;
  br = usk->bytes_read;
  scm = usk->scm_queue_head != NULL;
  if (usk->scm_queue_head)
    scm_off = usk->scm_queue_head->stream_offset;
  dgram = usk->packet_queue_head != NULL;
  spinlock_release(&usk->recv_lock);

  bool peer = false, pw = false, rd = false, wr = false;
  bool wc = false, lst = false, orphan = false, acc_orphan = false;
  int pst = -1;
  spinlock_acquire(&sock->lock);
  peer = usk->peer != NULL;
  if (usk->peer) {
    pw = usk->peer->write_shutdown;
    if (usk->peer->parent)
      pst = usk->peer->parent->state;
  }
  spinlock_release(&sock->lock);
  rd = usk->read_shutdown;
  wr = usk->write_shutdown;
  wc = usk->was_connected;
  lst = usk->is_listener;
  orphan = usk->orphaned;
  acc_orphan = usk->accepted_orphaned;

  snprintf(out, outsz,
           " u:rb=%lu br=%lu scm=%d off=%lu dgram=%d peer=%d pw=%d pst=%d "
           "rd=%d wr=%d wc=%d lst=%d orph=%d aorph=%d",
           (unsigned long)rb, (unsigned long)br, scm ? 1 : 0,
           (unsigned long)scm_off, dgram ? 1 : 0, peer ? 1 : 0, pw ? 1 : 0,
           pst, rd ? 1 : 0, wr ? 1 : 0, wc ? 1 : 0, lst ? 1 : 0,
           orphan ? 1 : 0, acc_orphan ? 1 : 0);
}

void af_unix_init(void) {
  INIT_LIST_HEAD(&unix_bound_list);
  spinlock_init(&unix_bound_lock);
  sock_register_family(&unix_family);

  // Register in-kernel sinks for syslog and systemd journal.
  // This allows glibc/GLib/Qt to connect and write logs without failing
  // or entering 100% CPU spin loops when no external syslogd runs.
  af_unix_create_sink("/dev/log");
  af_unix_create_sink("/run/systemd/journal/socket");
  af_unix_create_sink("/run/systemd/journal/stdout");

  kprintf("%s", ("[OK] AF_UNIX socket family registered (with /dev/log sink)\n"));
}
