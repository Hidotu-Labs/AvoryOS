#include "af_unix_io_internal.h"
static int unix_cmsg_level(const struct cmsghdr *c) {
  return unix_cmsg_compat() ? ((const struct unix_cmsg32 *)c)->level : c->cmsg_level;
}
static int unix_cmsg_type(const struct cmsghdr *c) {
  return unix_cmsg_compat() ? ((const struct unix_cmsg32 *)c)->type : c->cmsg_type;
}

static void unix_scm_free_msg(unix_scm_msg_t *msg) {
  for (int i = 0; i < msg->count; i++) {
    if (msg->fds[i].node)
      vfs_close(msg->fds[i].node);
  }
  kfree(msg);
}

ssize_t unix_sendmsg_impl(socket_t *sock, struct msghdr *msg, int flags) {
  if (!sock || !msg)
    return -22; // EINVAL
  for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(msg); cmsg;
       cmsg = CMSG_NXTHDR(msg, cmsg)) {
    size_t offset = (uint8_t *)cmsg - (uint8_t *)msg->msg_control;
    size_t length = unix_cmsg_len(cmsg);
    if (length < unix_cmsg_size() || length > msg->msg_controllen - offset)
      return -22; // EINVAL
  }
  unix_sock_t *usk = (unix_sock_t *)sock->sk;
  if (!usk)
    return -22;
  if (sock->closing)
    return -32; // EPIPE

  unix_sock_t *peer = NULL;
  socket_t *peer_sock = unix_get_live_peer(sock, &peer);
  if (!peer_sock || !peer) {
    if (msg->msg_name && msg->msg_namelen >= sizeof(sa_family_t)) {
      struct sockaddr_un *sun = (struct sockaddr_un *)msg->msg_name;
      unix_sock_t *dusk = unix_find_socket_by_addr_ref(sock, sun, msg->msg_namelen);
      if (dusk) {
        if (dusk->is_syslog_sink) {
          if (dusk->parent)
            socket_put(dusk->parent);
          size_t tlen = 0;
          for (size_t i = 0; i < msg->msg_iovlen; i++)
            tlen += msg->msg_iov[i].iov_len;
          return (ssize_t)tlen;
        }
        socket_t *dsock = dusk->parent;
        if (dsock && af_unix_sock_live(dusk, &dsock)) {
          peer = dusk;
          peer_sock = dsock;
        } else if (dsock) {
          socket_put(dsock);
        }
      }
    }
    if (!peer_sock || !peer) {
      if (usk->was_connected)
        return -32; // EPIPE
      return -107; // ENOTCONN
    }
  }

  size_t total_len = 0;
  for (size_t i = 0; i < msg->msg_iovlen; i++)
    total_len += msg->msg_iov[i].iov_len;

  if (peer && peer->is_syslog_sink) {
    socket_put(peer_sock);
    return (ssize_t)total_len;
  }

  struct thread *current = sched_get_current();

  if (sock->type == SOCK_SEQPACKET || sock->type == SOCK_DGRAM) {
    while (1) {
      if (sock->closing || peer_sock->closing || peer->read_shutdown) {
        socket_put(peer_sock);
        return -32; // EPIPE
      }

      spinlock_acquire(&peer->recv_lock);
      if (peer->packet_queue_bytes + total_len > 4 * 1024 * 1024 && peer->packet_queue_bytes > 0) {
        if ((sock->flags & SOCK_NONBLOCK) || (flags & 0x40)) {
          spinlock_release(&peer->recv_lock);
          socket_put(peer_sock);
          return -11; // EAGAIN
        }

        struct thread *ct = sched_get_current();
        wait_queue_entry_t entry = {.thread = ct, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
        ct->state = THREAD_BLOCKED;
        wait_queue_add(peer->wait, &entry);
        /* Recheck under recv_lock before parking. */
        if (!(peer->packet_queue_bytes + total_len > 4 * 1024 * 1024 && peer->packet_queue_bytes > 0)) {
          ct->state = THREAD_RUNNING;
          spinlock_release(&peer->recv_lock);
          wait_queue_remove(peer->wait, &entry);
          ct->state = THREAD_RUNNING;
          continue;
        }

        spinlock_release(&peer->recv_lock);
        sched_yield();
        wait_queue_remove(peer->wait, &entry);
        ct->state = THREAD_RUNNING;
        continue;
      }
      break;
    }

    unix_scm_msg_t *scm_item = NULL;
    int total_fds = 0;
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(msg);
    while (cmsg) {
      if (unix_cmsg_len(cmsg) < unix_cmsg_size())
        break;
      if (unix_cmsg_len(cmsg) >= unix_cmsg_size() &&
          unix_cmsg_level(cmsg) == SOL_SOCKET && unix_cmsg_type(cmsg) == SCM_RIGHTS) {
        int count = (int)((unix_cmsg_len(cmsg) - CMSG_ALIGN(unix_cmsg_size())) / sizeof(int));
        if (count > 0) total_fds += count;
      }
      cmsg = CMSG_NXTHDR(msg, cmsg);
    }

    if (total_fds > 0) {
      scm_item = kmalloc(sizeof(unix_scm_msg_t) + total_fds * sizeof(unix_scm_fd_t));
      if (!scm_item) {
        spinlock_release(&peer->recv_lock);
        socket_put(peer_sock);
        return -12;
      }
      if (scm_item) {
        scm_item->next = NULL;
        scm_item->stream_offset = 0;
        scm_item->count = 0;

        cmsg = CMSG_FIRSTHDR(msg);
        while (cmsg) {
          if (unix_cmsg_len(cmsg) < unix_cmsg_size())
            break;
          if (unix_cmsg_len(cmsg) >= unix_cmsg_size() &&
              unix_cmsg_level(cmsg) == SOL_SOCKET && unix_cmsg_type(cmsg) == SCM_RIGHTS) {
            int *fds = (int *)CMSG_DATA(cmsg);
            int count = (int)((unix_cmsg_len(cmsg) - CMSG_ALIGN(unix_cmsg_size())) / sizeof(int));
            for (int i = 0; i < count; i++) {
              if (scm_item->count >= total_fds)
                break;
              int fd = fds[i];
              if (!unix_scm_capture_fd(current, fd, &scm_item->fds[scm_item->count])) {
                spinlock_release(&peer->recv_lock);
                unix_scm_free_msg(scm_item);
                socket_put(peer_sock);
                return -9;
              }
              scm_item->count++;
            }
          }
          cmsg = CMSG_NXTHDR(msg, cmsg);
        }

        if (scm_item->count == 0) {
          kfree(scm_item);
          scm_item = NULL;
        }
      }
    }

    unix_packet_t *pkt = kmalloc_fallback(sizeof(unix_packet_t) + total_len);
    if (!pkt) {
      if (scm_item) {
        for (int i = 0; i < scm_item->count; i++) {
          if (scm_item->fds[i].node) vfs_close(scm_item->fds[i].node);
        }
        kfree(scm_item);
      }
      spinlock_release(&peer->recv_lock);
      socket_put(peer_sock);
      return -12; // ENOMEM
    }

    pkt->next = NULL;
    pkt->data_len = total_len;
    pkt->scm = scm_item;
    pkt->cred_pending = false;
    if (usk->addr_len > 0) {
      memcpy(&pkt->sender_addr, &usk->addr, sizeof(struct sockaddr_un));
      pkt->sender_addr_len = usk->addr_len;
    } else {
      pkt->sender_addr_len = 0;
    }

    size_t offset = 0;
    for (size_t i = 0; i < msg->msg_iovlen; i++) {
      if (msg->msg_iov[i].iov_base && msg->msg_iov[i].iov_len > 0) {
        memcpy(pkt->data + offset, msg->msg_iov[i].iov_base, msg->msg_iov[i].iov_len);
        offset += msg->msg_iov[i].iov_len;
      }
    }

    if (peer->passcred) {
      pkt->cred_pending = true;
      pkt->cred_pid = (int)current->tgid;
      pkt->cred_uid = (int)current->uid;
      pkt->cred_gid = (int)current->gid;
    }

    if (!peer->packet_queue_tail) {
      peer->packet_queue_head = pkt;
      peer->packet_queue_tail = pkt;
    } else {
      peer->packet_queue_tail->next = pkt;
      peer->packet_queue_tail = pkt;
    }
    peer->packet_queue_bytes += total_len;

    spinlock_release(&peer->recv_lock);

    unix_wake_recv_waiters(peer);
    unix_notify_epoll(peer->parent, EPOLLIN | EPOLLRDNORM);

    socket_put(peer_sock);
    return (ssize_t)total_len;
  }

  uint64_t deadline = usk->sndtimeo_ms > 0
      ? lapic_timer_get_ticks() + (uint64_t)usk->sndtimeo_ms : 0;

  // Hold peer->recv_lock from here to the first bytes so SCM delivery is atomic.
  spinlock_acquire(&peer->recv_lock);

  if (sock->closing || peer_sock->closing || usk->write_shutdown ||
      peer->read_shutdown || sock->state != SS_CONNECTED ||
      peer_sock->state != SS_CONNECTED) {
    spinlock_release(&peer->recv_lock);
    socket_put(peer_sock);
    return -32; // EPIPE
  }

  if (!unix_ensure_recv_buf(peer, total_len)) {
    spinlock_release(&peer->recv_lock);
    socket_put(peer_sock);
    return -12; // ENOMEM
  }

  while (total_len > 0) {
    if (sock->closing || peer_sock->closing || usk->write_shutdown ||
        peer->read_shutdown || sock->state != SS_CONNECTED ||
        peer_sock->state != SS_CONNECTED) {
      spinlock_release(&peer->recv_lock);
      socket_put(peer_sock);
      return -32; // EPIPE
    }

    size_t size  = peer->recv_buf_size;
    size_t count = peer->recv_buf_count;
    size_t space = (size > count) ? (size - count) : 0;

    if (space >= total_len)
      break;

    if (space == 0) {
      if ((sock->flags & SOCK_NONBLOCK) || (flags & 0x40) ||
          (deadline && lapic_timer_get_ticks() >= deadline)) {
        spinlock_release(&peer->recv_lock);
        socket_put(peer_sock);
        return -11; // EAGAIN
      }

      struct thread *ct = sched_get_current();
      if (thread_has_pending_signal(ct)) {
        spinlock_release(&peer->recv_lock);
        socket_put(peer_sock);
        return -4; // EINTR
      }
      wait_queue_entry_t entry = {.thread = ct, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
      ct->state = THREAD_BLOCKED;
      wait_queue_add(peer->wait, &entry);
      if (deadline)
        ct->wakeup_ticks = deadline;
      /* Recheck under recv_lock: space may have freed or peer disconnected
       * between the first check and the add. */
      {
        size_t rs = peer->recv_buf_size;
        size_t rc = peer->recv_buf_count;
        size_t rspace = (rs > rc) ? (rs - rc) : 0;
        bool peer_dead = sock->closing || peer_sock->closing ||
                         usk->write_shutdown || peer->read_shutdown ||
                         sock->state != SS_CONNECTED ||
                         peer_sock->state != SS_CONNECTED;
        bool interrupted = thread_has_pending_signal(ct);
        if (rspace != 0 || peer_dead || interrupted) {
          ct->state = THREAD_RUNNING;
          ct->wakeup_ticks = 0;
          spinlock_release(&peer->recv_lock);
          wait_queue_remove(peer->wait, &entry);
          ct->state = THREAD_RUNNING;
          if (peer_dead) {
            socket_put(peer_sock);
            return -32; // EPIPE
          }
          if (interrupted && rspace == 0) {
            socket_put(peer_sock);
            return -4; // EINTR
          }
          spinlock_acquire(&peer->recv_lock);
          continue;
        }
      }

      spinlock_release(&peer->recv_lock);
      sched_yield();
      wait_queue_remove(peer->wait, &entry);
      ct->state = THREAD_RUNNING;
      ct->wakeup_ticks = 0;

      if (sock->closing || peer_sock->closing || usk->write_shutdown ||
          peer->read_shutdown || sock->state != SS_CONNECTED ||
          peer_sock->state != SS_CONNECTED) {
        socket_put(peer_sock);
        return -32; // EPIPE
      }

      if (thread_has_pending_signal(ct)) {
        socket_put(peer_sock);
        return -4; // EINTR
      }

      spinlock_acquire(&peer->recv_lock);
      /* The ring may have been drained and trimmed meanwhile. */
      if (!unix_ensure_recv_buf(peer, total_len)) {
        spinlock_release(&peer->recv_lock);
        socket_put(peer_sock);
        return -12; // ENOMEM
      }
      continue;
    }
    break; // Partial space – write what fits
  }

  // Deliver SCM_RIGHTS nodes atomically (lock order: recv_lock → parent->lock)
  spinlock_acquire(&peer_sock->lock);

  int total_fds = 0;
  struct cmsghdr *cmsg = CMSG_FIRSTHDR(msg);
  while (cmsg) {
    if (unix_cmsg_len(cmsg) < unix_cmsg_size())
      break;
    if (unix_cmsg_len(cmsg) >= unix_cmsg_size() &&
        unix_cmsg_level(cmsg) == SOL_SOCKET && unix_cmsg_type(cmsg) == SCM_RIGHTS) {
      int count = (int)((unix_cmsg_len(cmsg) - CMSG_ALIGN(unix_cmsg_size())) /
                        sizeof(int));
      if (count > 0)
        total_fds += count;
    }
    cmsg = CMSG_NXTHDR(msg, cmsg);
  }

  if (total_fds > 0) {
    unix_scm_msg_t *scm_item = kmalloc(sizeof(unix_scm_msg_t) + total_fds * sizeof(unix_scm_fd_t));
    if (!scm_item) {
      spinlock_release(&peer_sock->lock);
      spinlock_release(&peer->recv_lock);
      socket_put(peer_sock);
      return -12;
    }
    if (scm_item) {
      scm_item->next = NULL;
      scm_item->stream_offset = peer->bytes_written;
      scm_item->count = 0;

      cmsg = CMSG_FIRSTHDR(msg);
      while (cmsg) {
        if (unix_cmsg_len(cmsg) < unix_cmsg_size())
          break;
        if (unix_cmsg_len(cmsg) >= unix_cmsg_size() &&
            unix_cmsg_level(cmsg) == SOL_SOCKET && unix_cmsg_type(cmsg) == SCM_RIGHTS) {
          int *fds = (int *)CMSG_DATA(cmsg);
          int count = (int)((unix_cmsg_len(cmsg) - CMSG_ALIGN(unix_cmsg_size())) /
                            sizeof(int));
          for (int i = 0; i < count; i++) {
            if (scm_item->count >= total_fds)
              break;
            int fd = fds[i];
            if (!unix_scm_capture_fd(current, fd, &scm_item->fds[scm_item->count])) {
              spinlock_release(&peer_sock->lock);
              spinlock_release(&peer->recv_lock);
              unix_scm_free_msg(scm_item);
              socket_put(peer_sock);
              return -9;
            }
            scm_item->count++;
          }
        }
        cmsg = CMSG_NXTHDR(msg, cmsg);
      }

      /* Validate the rights even for an empty send (bad fds still yield
       * EBADF), but never queue them without a stream data byte. */
      if (total_len == 0) {
        spinlock_release(&peer_sock->lock);
        spinlock_release(&peer->recv_lock);
        unix_scm_free_msg(scm_item);
        socket_put(peer_sock);
        return 0;
      }
      if (scm_item->count > 0) {
        if (!peer->scm_queue_tail) {
          peer->scm_queue_head = scm_item;
          peer->scm_queue_tail = scm_item;
        } else {
          peer->scm_queue_tail->next = scm_item;
          peer->scm_queue_tail = scm_item;
        }
      } else {
        kfree(scm_item);
      }
    }
  }

  spinlock_release(&peer_sock->lock);

  // Write iovec data into peer's ring buffer
  ssize_t total_sent = 0;
  for (size_t i = 0; i < msg->msg_iovlen; i++) {
    const uint8_t *src = (const uint8_t *)msg->msg_iov[i].iov_base;
    size_t len  = msg->msg_iov[i].iov_len;
    size_t sent = 0;

    while (sent < len) {
      size_t size  = peer->recv_buf_size;
      size_t count = peer->recv_buf_count;
      size_t space = (size > count) ? (size - count) : 0;

      if (space == 0)
        break;

      size_t to_copy = (len - sent < space) ? len - sent : space;
      size_t tail = peer->recv_buf_tail;
      tail = unix_ring_append(peer->recv_buf, size, tail, src + sent, to_copy);
      peer->recv_buf_tail = tail;
      peer->recv_buf_count += to_copy;
      sent += to_copy;
    }
    total_sent += (ssize_t)sent;
  }

  if (total_sent > 0) {
    peer->bytes_written += (size_t)total_sent;
    unix_record_sender_credentials(peer, current);
  }

  spinlock_release(&peer->recv_lock);

  // Wake receiver
  unix_wake_recv_waiters(peer);
  unix_notify_epoll(peer->parent, EPOLLIN | EPOLLRDNORM);

  socket_put(peer_sock);

  /* The ancillary data went with the first byte: the rest is a plain send,
   * which waits for room unless the socket is non-blocking. */
  size_t skip = (size_t)total_sent;
  for (size_t i = 0; i < msg->msg_iovlen; i++) {
    size_t len = msg->msg_iov[i].iov_len, off = skip < len ? skip : len;
    skip -= off;
    if (off == len)
      continue;
    ssize_t ret = unix_send_impl(
        sock, (const uint8_t *)msg->msg_iov[i].iov_base + off, len - off, flags);
    if (ret > 0)
      total_sent += ret;
    if (ret != (ssize_t)(len - off))
      break;
  }
  return total_sent;
}
