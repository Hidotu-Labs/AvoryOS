#include "af_unix_io_internal.h"
struct cmsghdr *unix_cmsg_next(struct msghdr *m, struct cmsghdr *c) {
  size_t offset = (uint8_t *)c - (uint8_t *)m->msg_control;
  size_t length = unix_cmsg_len(c), header = unix_cmsg_size();
  if (length < header || offset > m->msg_controllen ||
      length > m->msg_controllen - offset) return NULL;
  size_t step = unix_cmsg_align(length);
  if (step > m->msg_controllen - offset ||
      m->msg_controllen - offset - step < header) return NULL;
  return (void *)((uint8_t *)c + step);
}
#undef CMSG_ALIGN
#undef CMSG_DATA
#undef CMSG_SPACE
#undef CMSG_LEN
#undef CMSG_FIRSTHDR
#undef CMSG_NXTHDR

/* Pin and snapshot under the sender's file-table lock. A CLONE_FILES
 * sibling can close/reuse the descriptor while sendmsg is in progress. */
bool unix_scm_capture_fd(struct thread *sender, int fd,
                                unix_scm_fd_t *saved) {
  if (!sender || !sender->files || fd < 0 || !FD_IN_RANGE(sender, (uint32_t)fd))
    return false;
  spinlock_acquire(&sender->files->lock);
  vfs_node_t *node = sender->files->fds[fd];
  if (!fd_is_valid_node(node)) {
    spinlock_release(&sender->files->lock);
    return false;
  }
  vfs_node_ref(node);
  saved->node = node;
  saved->description_id = fd_description_id_locked(sender, fd);
  saved->offset = sender->files->fd_offsets[fd];
  saved->flags = sender->files->fd_flags[fd] & ~(uint64_t)FD_FLAGS_CLOEXEC_BIT;
  const char *path = fd_path_value(sender, fd);
  saved->path[0] = '\0';
  if (path) {
    strncpy(saved->path, path, sizeof(saved->path) - 1);
    saved->path[sizeof(saved->path) - 1] = '\0';
  }
  spinlock_release(&sender->files->lock);
  vfs_open(node); /* queued message owns this open reference */
  vfs_close(node); /* release the snapshot's temporary pin */
  return true;
}

// Called with peer->recv_lock held. Linux attaches the credentials of the
// sending process to data received on an SO_PASSCRED socket, including data
// sent through write(2)/send(2), not only explicit sendmsg(2) control data.
void unix_record_sender_credentials(unix_sock_t *peer,
                                           struct thread *sender) {
  if (!peer->passcred || !sender)
    return;

  peer->scm_cred_pid = (int)sender->tgid;
  peer->scm_cred_uid = (int)sender->uid;
  peer->scm_cred_gid = (int)sender->gid;
  peer->scm_cred_pending = true;
}

socket_t *unix_get_live_peer(socket_t *sock, unix_sock_t **peer_out) {
  if (peer_out)
    *peer_out = NULL;
  if (!sock || !peer_out)
    return NULL;

  spinlock_acquire(&sock->lock);
  unix_sock_t *usk = (unix_sock_t *)sock->sk;
  unix_sock_t *peer = usk ? usk->peer : NULL;
  socket_t *peer_sock = peer ? peer->parent : NULL;

  if (!peer_sock || !socket_try_get(peer_sock)) {
    spinlock_release(&sock->lock);
    return NULL;
  }

  if (peer_sock->closing || !peer_sock->sk) {
    spinlock_release(&sock->lock);
    socket_put(peer_sock);
    return NULL;
  }

  *peer_out = (unix_sock_t *)peer_sock->sk;
  spinlock_release(&sock->lock);
  return peer_sock;
}

// A socket's epoll watchers register on its VFS node, so notifying the node
// reaches every epoll instance watching this fd.  The by-fd fallback is only
// needed for a socket that somehow has no node.
void unix_notify_epoll(socket_t *s, uint32_t events) {
  if (!s)
    return;
  vfs_node_t *node = NULL;
  int fd = -1;
  spinlock_acquire(&s->lock);
  if (!s->closing && s->node && vfs_node_tryref(s->node))
    node = s->node;
  else if (!s->closing && !s->node && s->fd >= 0)
    fd = s->fd;
  spinlock_release(&s->lock);
  if (node) {
    epoll_notify_event(node, events);
    vfs_close(node);
  } else if (fd >= 0) {
    epoll_notify_socket(fd, events);
  }
}

// usk->wait is initialised from the socket's own wait queue, so the second
// wake in the old code walked the same list again.  Keep both calls but skip
// the duplicate queue.
void unix_wake_recv_waiters(unix_sock_t *peer) {
  if (!peer)
    return;
  wait_queue_t *sock_wq =
      peer->parent ? (wait_queue_t *)peer->parent->wait_queue : NULL;
  if (peer->wait && __builtin_expect(peer->wait->head != NULL, 0))
    wait_queue_wake_all(peer->wait);
  if (sock_wq && sock_wq != peer->wait && __builtin_expect(sock_wq->head != NULL, 0))
    wait_queue_wake_all(sock_wq);
}

bool unix_ensure_recv_buf(unix_sock_t *usk, size_t needed) {
  if (!usk) return false;
  size_t count = usk->recv_buf_count;
  size_t limit = (usk->parent && usk->parent->rcvbuf > 0)
      ? (size_t)usk->parent->rcvbuf : SOCKET_DEFAULT_RCVBUF;
  /* A single large send can still grow the ring beyond the requested
   * limit. Smaller writes grow it only as queued data fills the ring. */
  size_t target = needed;
  if (count < limit && needed < limit - count)
    target = count + needed;
  else if (needed < limit)
    target = limit;
  size_t size = unix_round_pow2(target);
  if (size <= usk->recv_buf_size)
    return true;

  uint8_t *new_buf = kmalloc_fallback(size);
  while (!new_buf && !usk->recv_buf && size > UNIX_RECV_BUF_MIN) {
    size >>= 1;
    new_buf = kmalloc_fallback(size);
  }
  if (!new_buf)
    return usk->recv_buf != NULL;
  if (count)
    unix_ring_consume(usk->recv_buf, usk->recv_buf_size, usk->recv_buf_head,
                      new_buf, count);
  kfree(usk->recv_buf);
  usk->recv_buf = new_buf;
  usk->recv_buf_size = size;
  usk->recv_buf_mask = size - 1;
  usk->recv_buf_head = 0;
  usk->recv_buf_tail = count;
  return true;
}

/* The ring grows with the largest message and is allocated again by the next
 * one, so a quiet socket need not keep it. All users look at it only under
 * recv_lock, and take a missing ring as an empty one. */
size_t unix_trim_idle_buffers(void) {
  size_t freed = 0;
  for (int i = 0; i < SOCKET_MAX_COUNT; i++) {
    if (!__atomic_load_n(&socket_table[i], __ATOMIC_RELAXED))
      continue;
    socket_t *sock = NULL;
    spinlock_acquire(&socket_table_lock);
    socket_t *s = socket_table[i];
    /* No sk yet: still being created, and not reference counted if that
     * fails. sk is set last. */
    if (s && s->domain == AF_UNIX &&
        __atomic_load_n(&s->sk, __ATOMIC_ACQUIRE) && socket_try_get(s))
      sock = s;
    spinlock_release(&socket_table_lock);
    if (!sock)
      continue;

    unix_sock_t *usk = (unix_sock_t *)sock->sk;
    uint8_t *old = NULL;
    spinlock_acquire(&usk->recv_lock);
    if (usk->recv_buf && usk->recv_buf_count == 0) {
      if (usk->trim_mark == usk->bytes_written) {
        old = usk->recv_buf;
        freed += usk->recv_buf_size;
        usk->recv_buf = NULL;
        usk->recv_buf_size = 0;
        usk->recv_buf_mask = 0;
        usk->recv_buf_head = 0;
        usk->recv_buf_tail = 0;
      }
      usk->trim_mark = usk->bytes_written;
    }
    spinlock_release(&usk->recv_lock);
    kfree(old);
    socket_put(sock);
  }
  return freed;
}

ssize_t unix_send_impl(socket_t *sock, const void *buf, size_t len, int flags) {
  KTRACK(KSUBSYS_AF_UNIX);
  (void)flags;
  if (!sock || !sock->sk) {
    KTRACK_ERR(KSUBSYS_AF_UNIX, -9);
    return -9; // EBADF
  }

  unix_sock_t *usk = (unix_sock_t *)sock->sk;

  if (sock->closing || usk->write_shutdown) {
    KTRACK_ERR(KSUBSYS_AF_UNIX, -32);
    return -32; // EPIPE
  }

  if (sock->state != SS_CONNECTED && sock->state != SS_CONNECTING) {
    KTRACK_ERR(KSUBSYS_AF_UNIX, -107);
    if (usk->was_connected)
      return -32; // EPIPE
    return -107; // ENOTCONN
  }

  // If still CONNECTING, block until peer is set by accept()
  while (usk->peer == NULL && sock->state == SS_CONNECTING) {
    if (sock->closing)
      return -32; // EPIPE
    if (usk->listener == NULL || usk->orphaned)
      return -107; // ENOTCONN

    struct thread *current = sched_get_current();
    wait_queue_entry_t entry = {.thread = current, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};

    current->state = THREAD_BLOCKED;
    wait_queue_add(usk->wait, &entry);

    if (usk->peer != NULL || sock->state != SS_CONNECTING) {
      current->state = THREAD_RUNNING;
    } else {
      sched_yield();
    }

    wait_queue_remove(usk->wait, &entry);
    current->state = THREAD_RUNNING;
  }

  unix_sock_t *peer = NULL;
  socket_t *peer_sock = unix_get_live_peer(sock, &peer);
  if (!peer_sock || !peer) {
    if (usk->was_connected)
      return -32; // EPIPE
    return -107; // ENOTCONN
  }

  uint64_t sndtimeo_deadline = 0;
  if (usk->sndtimeo_ms > 0)
    sndtimeo_deadline = lapic_timer_get_ticks() + (uint64_t)usk->sndtimeo_ms;

  if (peer && peer->is_syslog_sink) {
    socket_put(peer_sock);
    return (ssize_t)len;
  }

  if (sock->type == SOCK_SEQPACKET || sock->type == SOCK_DGRAM) {
    while (1) {
      if (sock->closing || peer_sock->closing || peer->read_shutdown) {
        socket_put(peer_sock);
        return -32; // EPIPE
      }

      spinlock_acquire(&peer->recv_lock);
      if (peer->packet_queue_bytes + len > 4 * 1024 * 1024 && peer->packet_queue_bytes > 0) {
        if ((sock->flags & SOCK_NONBLOCK) || (flags & 0x40)) {
          spinlock_release(&peer->recv_lock);
          socket_put(peer_sock);
          return -11; // EAGAIN
        }

        struct thread *current = sched_get_current();
        wait_queue_entry_t entry = {.thread = current, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
        current->state = THREAD_BLOCKED;
        wait_queue_add(peer->wait, &entry);
        if (sndtimeo_deadline != 0)
          current->wakeup_ticks = sndtimeo_deadline;
        /* Recheck under recv_lock: a consume+wake between the first check
         * and the add would otherwise be lost (wake sees RUNNING). */
        if (!(peer->packet_queue_bytes + len > 4 * 1024 * 1024 && peer->packet_queue_bytes > 0)) {
          current->state = THREAD_RUNNING;
          current->wakeup_ticks = 0;
          spinlock_release(&peer->recv_lock);
          wait_queue_remove(peer->wait, &entry);
          current->state = THREAD_RUNNING;
          if (sndtimeo_deadline != 0 && lapic_timer_get_ticks() >= sndtimeo_deadline) {
            socket_put(peer_sock);
            return -11; // EAGAIN
          }
          continue;
        }

        spinlock_release(&peer->recv_lock);
        sched_yield();
        wait_queue_remove(peer->wait, &entry);
        current->state = THREAD_RUNNING;
        current->wakeup_ticks = 0;
        if (sndtimeo_deadline != 0 && lapic_timer_get_ticks() >= sndtimeo_deadline) {
          socket_put(peer_sock);
          return -11; // EAGAIN
        }
        continue;
      }
      break;
    }

    unix_packet_t *pkt = kmalloc_fallback(sizeof(unix_packet_t) + len);
    if (!pkt) {
      spinlock_release(&peer->recv_lock);
      socket_put(peer_sock);
      return -12; // ENOMEM
    }

    pkt->next = NULL;
    pkt->data_len = len;
    pkt->scm = NULL;
    pkt->cred_pending = false;
    if (usk->addr_len > 0) {
      memcpy(&pkt->sender_addr, &usk->addr, sizeof(struct sockaddr_un));
      pkt->sender_addr_len = usk->addr_len;
    } else {
      pkt->sender_addr_len = 0;
    }
    if (len > 0 && buf)
      memcpy(pkt->data, buf, len);

    if (peer->passcred) {
      struct thread *sender = sched_get_current();
      if (sender) {
        pkt->cred_pending = true;
        pkt->cred_pid = (int)sender->tgid;
        pkt->cred_uid = (int)sender->uid;
        pkt->cred_gid = (int)sender->gid;
      }
    }

    if (!peer->packet_queue_tail) {
      peer->packet_queue_head = pkt;
      peer->packet_queue_tail = pkt;
    } else {
      peer->packet_queue_tail->next = pkt;
      peer->packet_queue_tail = pkt;
    }
    peer->packet_queue_bytes += len;

    spinlock_release(&peer->recv_lock);

    unix_wake_recv_waiters(peer);
    unix_notify_epoll(peer->parent, EPOLLIN | EPOLLRDNORM);

    socket_put(peer_sock);
    return (ssize_t)len;
  }

  size_t sent = 0, announced = 0; /* bytes the reader was woken for */
  const uint8_t *src = (const uint8_t *)buf;

  while (sent < len) {
    if (sock->closing || peer_sock->closing || usk->write_shutdown ||
        peer->read_shutdown || sock->state != SS_CONNECTED ||
        peer_sock->state != SS_CONNECTED)
      break;

    spinlock_acquire(&peer->recv_lock);

    if (!unix_ensure_recv_buf(peer, len)) {
      spinlock_release(&peer->recv_lock);
      if (sent > 0) break;
      socket_put(peer_sock);
      return -12; // ENOMEM
    }

    size_t size  = peer->recv_buf_size;
    size_t count = peer->recv_buf_count;
    size_t space = (size > count) ? (size - count) : 0;

    if (space == 0) {
      if ((sock->flags & SOCK_NONBLOCK) || (flags & 0x40)) { // MSG_DONTWAIT
        spinlock_release(&peer->recv_lock);
        if (sent > 0) break;
        socket_put(peer_sock);
        return -11; // EAGAIN
      }

      /* Only the reader can make room: wake it before waiting for it. */
      if (announced != sent) {
        spinlock_release(&peer->recv_lock);
        announced = sent;
        unix_wake_recv_waiters(peer);
        unix_notify_epoll(peer->parent, EPOLLIN | EPOLLRDNORM);
        continue;
      }

      struct thread *current = sched_get_current();
      if (thread_has_pending_signal(current)) {
        spinlock_release(&peer->recv_lock);
        socket_put(peer_sock);
        return sent > 0 ? (ssize_t)sent : -4; // EINTR
      }
      wait_queue_entry_t entry = {.thread = current, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};

      current->state = THREAD_BLOCKED;
      wait_queue_add(peer->wait, &entry);
      if (sndtimeo_deadline != 0)
        current->wakeup_ticks = sndtimeo_deadline;
      /* Recheck space and disconnect/shutdown under recv_lock before parking. */
      {
        size_t rs = peer->recv_buf_size;
        size_t rc = peer->recv_buf_count;
        size_t rspace = (rs > rc) ? (rs - rc) : 0;
        bool peer_dead = sock->closing || peer_sock->closing ||
                         usk->write_shutdown || peer->read_shutdown ||
                         sock->state != SS_CONNECTED ||
                         peer_sock->state != SS_CONNECTED;
        bool interrupted = thread_has_pending_signal(current);
        if (rspace != 0 || peer_dead || interrupted || sock->error) {
          current->state = THREAD_RUNNING;
          current->wakeup_ticks = 0;
          spinlock_release(&peer->recv_lock);
          wait_queue_remove(peer->wait, &entry);
          current->state = THREAD_RUNNING;
          if (sndtimeo_deadline != 0 && lapic_timer_get_ticks() >= sndtimeo_deadline) {
            socket_put(peer_sock);
            return sent > 0 ? (ssize_t)sent : -11; // EAGAIN
          }
          if (peer_dead) {
            socket_put(peer_sock);
            return sent > 0 ? (ssize_t)sent : -32; // EPIPE
          }
          if (sock->error) {
            int err = sock->error;
            socket_put(peer_sock);
            return sent > 0 ? (ssize_t)sent : -err;
          }
          if (interrupted) {
            socket_put(peer_sock);
            return sent > 0 ? (ssize_t)sent : -4; // EINTR
          }
          continue;
        }
      }

      spinlock_release(&peer->recv_lock);
      sched_yield();
      wait_queue_remove(peer->wait, &entry);
      current->state = THREAD_RUNNING;
      current->wakeup_ticks = 0;

      if (sndtimeo_deadline != 0 && lapic_timer_get_ticks() >= sndtimeo_deadline) {
        socket_put(peer_sock);
        return sent > 0 ? (ssize_t)sent : -11; // EAGAIN
      }

      if (sock->closing || peer_sock->closing || usk->write_shutdown ||
          peer->read_shutdown || sock->state != SS_CONNECTED ||
          peer_sock->state != SS_CONNECTED) {
        socket_put(peer_sock);
        return sent > 0 ? (ssize_t)sent : -32; // EPIPE
      }

      if (sock->error) {
        int err = sock->error;
        socket_put(peer_sock);
        return sent > 0 ? (ssize_t)sent : -err;
      }

      if (thread_has_pending_signal(current)) {
        socket_put(peer_sock);
        return sent > 0 ? (ssize_t)sent : -4; // EINTR
      }
      continue;
    }

    size_t to_copy = (len - sent < space) ? len - sent : space;

    size_t tail = peer->recv_buf_tail;
    tail = unix_ring_append(peer->recv_buf, size, tail, src + sent, to_copy);
    peer->recv_buf_tail = tail;
    peer->recv_buf_count += to_copy;
    sent += to_copy;
    peer->bytes_written += to_copy;
    unix_record_sender_credentials(peer, sched_get_current());

    spinlock_release(&peer->recv_lock);
  }

  if (sent > announced) {
    unix_wake_recv_waiters(peer);
    unix_notify_epoll(peer->parent, EPOLLIN | EPOLLRDNORM);
  }

  bool closed = sock->closing || peer_sock->closing || usk->write_shutdown ||
                peer->read_shutdown || sock->state != SS_CONNECTED ||
                peer_sock->state != SS_CONNECTED;
  socket_put(peer_sock);
  if (sent == 0 && closed) {
    return -32; // EPIPE
  }
  return (ssize_t)sent;
}
