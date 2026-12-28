#include "af_unix_io_internal.h"

/* bytes_read names the next unread byte. Reaching the first byte carrying
 * SCM does not consume it; only a read past that byte discards its rights. */
static void unix_discard_consumed_scm(unix_sock_t *usk) {
  while (usk->scm_queue_head &&
         usk->bytes_read > usk->scm_queue_head->stream_offset) {
    unix_scm_msg_t *discard = usk->scm_queue_head;
    for (int i = 0; i < discard->count; i++) {
      if (discard->fds[i].node)
        vfs_close(discard->fds[i].node);
    }
    usk->scm_queue_head = discard->next;
    if (!usk->scm_queue_head)
      usk->scm_queue_tail = NULL;
    kfree(discard);
  }
}

ssize_t unix_recv_impl(socket_t *sock, void *buf, size_t len, int flags) {
  if (!sock || !sock->sk)
    return -9; // EBADF

  unix_sock_t *usk = (unix_sock_t *)sock->sk;

  uint64_t rcvtimeo_deadline = 0;
  if (usk->rcvtimeo_ms > 0)
    rcvtimeo_deadline = lapic_timer_get_ticks() + (uint64_t)usk->rcvtimeo_ms;

  if (sock->type == SOCK_SEQPACKET || sock->type == SOCK_DGRAM) {
    while (1) {
      spinlock_acquire(&usk->recv_lock);
      if (usk->packet_queue_head != NULL)
        break;

      if (sock->closing || usk->read_shutdown) {
        spinlock_release(&usk->recv_lock);
        return 0; // EOF
      }

      /* SEQPACKET is connection-oriented; DGRAM is connectionless! */
      if (sock->type == SOCK_SEQPACKET && sock->state != SS_CONNECTED) {
        spinlock_release(&usk->recv_lock);
        return usk->was_connected ? 0 : -107; // ENOTCONN
      }

      bool peer_shut = false;
      if (sock->type == SOCK_SEQPACKET) {
        spinlock_acquire(&sock->lock);
        if (usk->peer && usk->peer->write_shutdown)
          peer_shut = true;
        spinlock_release(&sock->lock);

        if (peer_shut) {
          spinlock_release(&usk->recv_lock);
          return 0; // EOF
        }
      }

      if ((sock->flags & SOCK_NONBLOCK) || (flags & 0x40)) { // MSG_DONTWAIT
        spinlock_release(&usk->recv_lock);
        return -11; // EAGAIN
      }

      struct thread *current = sched_get_current();
      if (thread_has_pending_signal(current)) {
        spinlock_release(&usk->recv_lock);
        return -4; // EINTR
      }

      wait_queue_entry_t entry = {.thread = current, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
      current->state = THREAD_BLOCKED;
      wait_queue_add(usk->wait, &entry);
      if (rcvtimeo_deadline != 0)
        current->wakeup_ticks = rcvtimeo_deadline;
      /* Recheck under recv_lock: packet may have arrived between the
       * first empty check and the add (wake lost, sees RUNNING). */
      if (usk->packet_queue_head != NULL || sock->closing || usk->read_shutdown || sock->error ||
          thread_has_pending_signal(current)) {
        current->state = THREAD_RUNNING;
        current->wakeup_ticks = 0;
        spinlock_release(&usk->recv_lock);
        wait_queue_remove(usk->wait, &entry);
        current->state = THREAD_RUNNING;
        if (rcvtimeo_deadline != 0 && lapic_timer_get_ticks() >= rcvtimeo_deadline)
          return -11; // EAGAIN
        if (sock->closing || usk->read_shutdown)
          return 0;
        if (sock->error)
          return -(int)sock->error;
        continue;
      }

      spinlock_release(&usk->recv_lock);
      sched_yield();
      wait_queue_remove(usk->wait, &entry);
      current->state = THREAD_RUNNING;
      current->wakeup_ticks = 0;

      if (thread_has_pending_signal(current))
        return -4; // EINTR

      if (rcvtimeo_deadline != 0 && lapic_timer_get_ticks() >= rcvtimeo_deadline)
        return -11; // EAGAIN

      if (sock->closing || usk->read_shutdown)
        return 0;
      if (sock->error)
        return -(int)sock->error;
    }

    unix_packet_t *pkt = usk->packet_queue_head;
    size_t to_copy = (len < pkt->data_len) ? len : pkt->data_len;
    if (to_copy > 0 && buf)
      memcpy(buf, pkt->data, to_copy);

    if (pkt->sender_addr_len > 0) {
      memcpy(&usk->last_sender_addr, &pkt->sender_addr, sizeof(struct sockaddr_un));
      usk->last_sender_addr_len = pkt->sender_addr_len;
    } else {
      usk->last_sender_addr_len = 0;
    }

    if (!(flags & 0x02)) { // MSG_PEEK
      usk->packet_queue_head = pkt->next;
      if (!usk->packet_queue_head)
        usk->packet_queue_tail = NULL;
      usk->packet_queue_bytes -= pkt->data_len;

      if (pkt->scm) {
        for (int i = 0; i < pkt->scm->count; i++) {
          if (pkt->scm->fds[i].node) vfs_close(pkt->scm->fds[i].node);
        }
        kfree(pkt->scm);
      }
      kfree(pkt);

      wait_queue_wake_all(usk->wait);
    }

    spinlock_release(&usk->recv_lock);

    unix_sock_t *notify_peer = NULL;
    socket_t *notify_peer_sock = unix_get_live_peer(sock, &notify_peer);
    if (notify_peer_sock) {
      unix_notify_epoll(notify_peer_sock, EPOLLOUT | EPOLLWRNORM);
      /* poll()/ppoll() writers sleep on the sender socket's own wait queue,
       * which epoll notification does not touch; without this they only
       * notice freed space at the 1 s poll safety-net wake-up. */
      unix_wake_recv_waiters(notify_peer);
      socket_put(notify_peer_sock);
    }

    return (ssize_t)to_copy;
  }

  if ((sock->closing || usk->read_shutdown) && usk->recv_buf_count == 0)
    return 0; // EOF

  if (sock->state != SS_CONNECTED &&
      usk->recv_buf_count == 0) {
    return usk->was_connected ? 0 : -107; // ENOTCONN
  }

  uint8_t *dest     = (uint8_t *)buf;
  size_t  received  = 0;

  while (received < len) {
    spinlock_acquire(&usk->recv_lock);

    size_t head      = usk->recv_buf_head;
    size_t size      = usk->recv_buf_size;
    size_t available = usk->recv_buf_count;

    if (available == 0) {
      if (sock->closing || usk->read_shutdown) {
        spinlock_release(&usk->recv_lock);
        return (ssize_t)received;
      }

      if (sock->state != SS_CONNECTED) {
        usk->accepted_orphaned = false;
        spinlock_release(&usk->recv_lock);
        if (!usk->was_connected && received == 0)
          return -107; // ENOTCONN
        return (ssize_t)received;
      }

      bool peer_shut = false;
      spinlock_acquire(&sock->lock);
      if (usk->peer && usk->peer->write_shutdown)
        peer_shut = true;
      spinlock_release(&sock->lock);

      if (peer_shut) {
        spinlock_release(&usk->recv_lock);
        return (ssize_t)received;
      }

      if (received > 0) {
        spinlock_release(&usk->recv_lock);
        break;
      }

      if ((sock->flags & SOCK_NONBLOCK) || (flags & 0x40)) { // MSG_DONTWAIT
        spinlock_release(&usk->recv_lock);
        return -11; // EAGAIN
      }

      struct thread *current = sched_get_current();
      if (thread_has_pending_signal(current)) {
        spinlock_release(&usk->recv_lock);
        return -4; // EINTR
      }
      wait_queue_entry_t entry = {.thread = current, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};

      current->state = THREAD_BLOCKED;
      wait_queue_add(usk->wait, &entry);
      if (rcvtimeo_deadline != 0)
        current->wakeup_ticks = rcvtimeo_deadline;

      /* Recheck under recv_lock before parking. */
      {
        size_t ravail = usk->recv_buf_count;
        spinlock_acquire(&sock->lock);
        bool peer_eof = (usk->was_connected && sock->state != SS_CONNECTED) ||
                        (usk->peer && usk->peer->write_shutdown);
        spinlock_release(&sock->lock);
        bool interrupted = thread_has_pending_signal(current);
        if (ravail != 0 || sock->closing || usk->read_shutdown || peer_eof ||
            interrupted || sock->error) {
          current->state = THREAD_RUNNING;
          current->wakeup_ticks = 0;
          spinlock_release(&usk->recv_lock);
          wait_queue_remove(usk->wait, &entry);
          current->state = THREAD_RUNNING;
          if (rcvtimeo_deadline != 0 && lapic_timer_get_ticks() >= rcvtimeo_deadline)
            return received > 0 ? (ssize_t)received : -11; // EAGAIN
          if (sock->closing || usk->read_shutdown)
            return (ssize_t)received; // EOF
          if (peer_eof && ravail == 0) {
            if (sock->state != SS_CONNECTED && !usk->was_connected && received == 0)
              return -107; // ENOTCONN
            return (ssize_t)received; // EOF
          }
          if (sock->error)
            return -sock->error;
          if (interrupted && ravail == 0)
            return -4; // EINTR
          continue;
        }
      }

      spinlock_release(&usk->recv_lock);
      sched_yield();
      wait_queue_remove(usk->wait, &entry);
      current->state = THREAD_RUNNING;
      current->wakeup_ticks = 0;

      if (rcvtimeo_deadline != 0 && lapic_timer_get_ticks() >= rcvtimeo_deadline)
        return received > 0 ? (ssize_t)received : -11; // EAGAIN

      if (sock->closing || usk->read_shutdown)
        return (ssize_t)received; // EOF

      spinlock_acquire(&sock->lock);
      bool peer_shut_after_wait = (usk->peer && usk->peer->write_shutdown);
      spinlock_release(&sock->lock);
      if (peer_shut_after_wait && usk->recv_buf_count == 0)
        return (ssize_t)received; // EOF

      if (sock->error)
        return -sock->error;
      continue;
    }

    if (usk->scm_queue_head != NULL &&
        usk->bytes_read < usk->scm_queue_head->stream_offset) {
      size_t before_scm = usk->scm_queue_head->stream_offset - usk->bytes_read;
      if (available > before_scm)
        available = before_scm;
    }

    size_t to_copy = (len - received < available) ? len - received : available;

    size_t next_head = unix_ring_consume(usk->recv_buf, size, head, dest + received, to_copy);

    if (!(flags & 0x02)) { // MSG_PEEK
      usk->recv_buf_head = (size > 0) ? next_head : 0;
      usk->recv_buf_count -= to_copy;
      if (usk->recv_buf_count == 0) {
        usk->recv_buf_head = 0;
        usk->recv_buf_tail = 0;
      }
      usk->bytes_read += to_copy;
      usk->scm_cred_pending = false;

      unix_discard_consumed_scm(usk);
    }

    spinlock_release(&usk->recv_lock);
    received += to_copy;

    if (sock->type == SOCK_DGRAM || !(flags & 0x100))
      break;
  }

  wait_queue_wake_all(usk->wait);

  unix_sock_t *notify_peer = NULL;
  socket_t *notify_peer_sock = unix_get_live_peer(sock, &notify_peer);
  if (notify_peer_sock) {
    unix_notify_epoll(notify_peer_sock, EPOLLOUT | EPOLLWRNORM);
    /* poll()/ppoll() writers sleep on the sender socket's own wait queue,
     * which epoll notification does not touch; without this they only
     * notice freed space at the 1 s poll safety-net wake-up. */
    unix_wake_recv_waiters(notify_peer);
    socket_put(notify_peer_sock);
  }

  return (ssize_t)received;
}

ssize_t unix_sendto_impl(socket_t *sock, const void *buf, size_t len,
                         int flags, struct sockaddr *dest_addr, int addrlen) {
  if (!dest_addr)
    return unix_send_impl(sock, buf, len, flags);

  struct iovec iov = {
    .iov_base = (void *)buf,
    .iov_len = len,
  };
  struct msghdr msg = {
    .msg_name = dest_addr,
    .msg_namelen = (uint32_t)addrlen,
    .msg_iov = &iov,
    .msg_iovlen = 1,
    .msg_control = NULL,
    .msg_controllen = 0,
    .msg_flags = 0,
  };
  return unix_sendmsg_impl(sock, &msg, flags);
}

ssize_t unix_recvfrom_impl(socket_t *sock, void *buf, size_t len, int flags,
                           struct sockaddr *src_addr, int *addrlen) {
  ssize_t ret = unix_recv_impl(sock, buf, len, flags);
  if (ret >= 0 && src_addr && addrlen) {
    unix_sock_t *usk = sock ? (unix_sock_t *)sock->sk : NULL;
    unix_sock_t *peer = NULL;
    socket_t *peer_sock = unix_get_live_peer(sock, &peer);
    if (peer_sock && peer) {
      if (peer->addr_len > 0) {
        int to_copy = peer->addr_len < *addrlen ? peer->addr_len : *addrlen;
        memcpy(src_addr, &peer->addr, (size_t)to_copy);
        *addrlen = peer->addr_len;
      } else {
        struct sockaddr_un *sun = (struct sockaddr_un *)src_addr;
        int copy = (int)sizeof(sa_family_t) < *addrlen
                       ? (int)sizeof(sa_family_t)
                       : *addrlen;
        memset(sun, 0, (size_t)copy);
        sun->sun_family = AF_UNIX;
        *addrlen = (int)sizeof(sa_family_t);
      }
      socket_put(peer_sock);
    } else if (sock && sock->type == SOCK_DGRAM && usk && usk->last_sender_addr_len > 0) {
      int to_copy = usk->last_sender_addr_len < *addrlen ? usk->last_sender_addr_len : *addrlen;
      memcpy(src_addr, &usk->last_sender_addr, (size_t)to_copy);
      *addrlen = usk->last_sender_addr_len;
    } else {
      struct sockaddr_un *sun = (struct sockaddr_un *)src_addr;
      int copy = (int)sizeof(sa_family_t) < *addrlen
                     ? (int)sizeof(sa_family_t)
                     : *addrlen;
      memset(sun, 0, (size_t)copy);
      sun->sun_family = AF_UNIX;
      *addrlen = (int)sizeof(sa_family_t);
    }
  }
  return ret;
}
