#include "af_unix_io_internal.h"

struct unix_ucred {
  int pid;
  int uid;
  int gid;
};
static void unix_cmsg_set(struct cmsghdr *c, int field, size_t value) {
  if (unix_cmsg_compat()) {
    struct unix_cmsg32 *n = (void *)c;
    if (!field) n->length = value;
    else if (field == 1) n->level = value;
    else n->type = value;
  } else {
    if (!field) c->cmsg_len = value;
    else if (field == 1) c->cmsg_level = value;
    else c->cmsg_type = value;
  }
}

static int unix_scm_install_fd(struct thread *receiver,
                               unix_scm_fd_t *saved, int flags) {
  int fd = alloc_fd(receiver);
  if (fd < 0)
    return fd;
  spinlock_acquire(&receiver->files->lock);
  /* Authoritative arrays only: the per-thread cached pointers (fd_offsets,
   * fd_flags, fds) may alias the freed buffer of a concurrent sibling-table
   * expansion (fd_table_expand_locked); writing through them corrupts the
   * recycled allocation and fd_path_set then reads garbage on the next
   * install (observed: fd_path_put on 0x552). */
  receiver->files->fd_offsets[fd] = saved->offset;
  receiver->files->fd_flags[fd] = saved->flags |
      ((flags & MSG_CMSG_CLOEXEC) ? FD_FLAGS_CLOEXEC_BIT : 0);
  if (!fd_path_set(receiver, fd, saved->path)) {
    spinlock_release(&receiver->files->lock);
    fd_release_reserved(receiver, fd);
    return -12;
  }
  fd_description_set_locked(receiver, fd, saved->description_id);
  receiver->files->fds[fd] = saved->node; /* publish after all metadata */
  spinlock_release(&receiver->files->lock);
  return fd;
}

static bool unix_user_range_valid(uint64_t addr, size_t len) {
  if (!addr)
    return false;
  if (addr >= 0xFFFF800000000000ULL)
    return true;
  return is_user_range((const void *)addr, len);
}

static void unix_fill_msg_name(socket_t *sock, struct msghdr *msg) {
  if (!msg || !msg->msg_name || msg->msg_namelen == 0)
    return;

  if (!unix_user_range_valid((uint64_t)(uintptr_t)msg->msg_name,
                             msg->msg_namelen)) {
    msg->msg_namelen = 0;
    return;
  }

  unix_sock_t *usk = (unix_sock_t *)sock->sk;
  if (!usk) {
    msg->msg_namelen = 0;
    return;
  }

  spinlock_acquire(&sock->lock);
  unix_sock_t *peer = usk->peer;
  if (!peer) {
    if (sock->type == SOCK_DGRAM && usk->last_sender_addr_len > 0) {
      uint32_t cap = msg->msg_namelen;
      uint32_t copy = (uint32_t)usk->last_sender_addr_len < cap ? (uint32_t)usk->last_sender_addr_len : cap;
      memcpy(msg->msg_name, &usk->last_sender_addr, copy);
      msg->msg_namelen = (uint32_t)usk->last_sender_addr_len;
      spinlock_release(&sock->lock);
      return;
    }
    spinlock_release(&sock->lock);
    msg->msg_namelen = 0;
    return;
  }

  if (peer->addr_len > 0) {
    uint32_t cap = msg->msg_namelen;
    uint32_t copy =
        (uint32_t)peer->addr_len < cap ? (uint32_t)peer->addr_len : cap;
    memcpy(msg->msg_name, &peer->addr, copy);
    msg->msg_namelen = (uint32_t)peer->addr_len;
  } else {
    struct sockaddr_un *sun = (struct sockaddr_un *)msg->msg_name;
    uint32_t cap = msg->msg_namelen;
    uint32_t copy = (uint32_t)sizeof(sa_family_t) < cap
                        ? (uint32_t)sizeof(sa_family_t)
                        : cap;
    memset(sun, 0, copy);
    sun->sun_family = AF_UNIX;
    msg->msg_namelen = (uint32_t)sizeof(sa_family_t);
  }

  spinlock_release(&sock->lock);
}

ssize_t unix_recvmsg_impl(socket_t *sock, struct msghdr *msg, int flags) {
  if (!sock || !msg)
    return -22; // EINVAL
  unix_sock_t *usk = (unix_sock_t *)sock->sk;
  if (!usk)
    return -22;
  if (sock->closing)
    goto no_data;

  uint64_t rcvtimeo_deadline = 0;
  if (usk->rcvtimeo_ms > 0)
    rcvtimeo_deadline = lapic_timer_get_ticks() + (uint64_t)usk->rcvtimeo_ms;

  struct thread *current = sched_get_current();
  bool is_peek = (flags & 0x02) != 0; // MSG_PEEK

  if (sock->type == SOCK_SEQPACKET || sock->type == SOCK_DGRAM) {
    while (1) {
      spinlock_acquire(&usk->recv_lock);
      if (usk->packet_queue_head != NULL)
        break;

      if (sock->closing || usk->read_shutdown) {
        spinlock_release(&usk->recv_lock);
        goto no_data;
      }

      /* SEQPACKET is connection-oriented; DGRAM is connectionless! */
      if (sock->type == SOCK_SEQPACKET && sock->state != SS_CONNECTED) {
        spinlock_release(&usk->recv_lock);
        if (!usk->was_connected) return -107; // ENOTCONN
        goto no_data;
      }

      bool peer_shut = false;
      if (sock->type == SOCK_SEQPACKET) {
        spinlock_acquire(&sock->lock);
        if (usk->peer && usk->peer->write_shutdown)
          peer_shut = true;
        spinlock_release(&sock->lock);

        if (peer_shut) {
          spinlock_release(&usk->recv_lock);
          goto no_data;
        }
      }

      if ((sock->flags & SOCK_NONBLOCK) || (flags & 0x40)) {
        spinlock_release(&usk->recv_lock);
        return -11; // EAGAIN
      }

      struct thread *ct = sched_get_current();
      if (thread_has_pending_signal(ct)) {
        spinlock_release(&usk->recv_lock);
        return -4; // EINTR
      }

      wait_queue_entry_t entry = {.thread = ct, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
      ct->state = THREAD_BLOCKED;
      wait_queue_add(usk->wait, &entry);
      if (rcvtimeo_deadline != 0)
        ct->wakeup_ticks = rcvtimeo_deadline;
      /* Recheck under recv_lock before parking. */
      if (usk->packet_queue_head != NULL || sock->closing || usk->read_shutdown || sock->error ||
          thread_has_pending_signal(ct)) {
        ct->state = THREAD_RUNNING;
        ct->wakeup_ticks = 0;
        spinlock_release(&usk->recv_lock);
        wait_queue_remove(usk->wait, &entry);
        ct->state = THREAD_RUNNING;
        if (rcvtimeo_deadline != 0 && lapic_timer_get_ticks() >= rcvtimeo_deadline)
          return -11; // EAGAIN
        if (sock->closing || usk->read_shutdown)
          goto no_data;
        if (sock->error)
          return -(int)sock->error;
        continue;
      }

      spinlock_release(&usk->recv_lock);
      sched_yield();
      wait_queue_remove(usk->wait, &entry);
      ct->state = THREAD_RUNNING;
      ct->wakeup_ticks = 0;

      if (thread_has_pending_signal(ct))
        return -4; // EINTR

      if (rcvtimeo_deadline != 0 && lapic_timer_get_ticks() >= rcvtimeo_deadline)
        return -11; // EAGAIN

      if (sock->closing || usk->read_shutdown)
        goto no_data;
      if (sock->error)
        return -(int)sock->error;
    }

    unix_packet_t *pkt = usk->packet_queue_head;
    if (pkt->sender_addr_len > 0) {
      memcpy(&usk->last_sender_addr, &pkt->sender_addr, sizeof(struct sockaddr_un));
      usk->last_sender_addr_len = pkt->sender_addr_len;
    } else {
      usk->last_sender_addr_len = 0;
    }

    size_t control_capacity = msg->msg_controllen;
    size_t control_used = 0;
    bool have_control = msg->msg_control && control_capacity > 0;

    if (have_control &&
        !unix_user_range_valid((uint64_t)(uintptr_t)msg->msg_control,
                               control_capacity)) {
      spinlock_release(&usk->recv_lock);
      return -14; // EFAULT
    }

    if (pkt->cred_pending && have_control) {
      size_t needed = CMSG_SPACE(sizeof(struct unix_ucred));
      if (control_capacity - control_used >= needed) {
        struct cmsghdr *cmsg = (struct cmsghdr *)
            ((uint8_t *)msg->msg_control + control_used);
        unix_cmsg_set(cmsg, 0, CMSG_LEN(sizeof(struct unix_ucred)));
        unix_cmsg_set(cmsg, 1, SOL_SOCKET);
        unix_cmsg_set(cmsg, 2, SCM_CREDENTIALS);

        struct unix_ucred *cred = (struct unix_ucred *)CMSG_DATA(cmsg);
        cred->pid = pkt->cred_pid;
        cred->uid = pkt->cred_uid;
        cred->gid = pkt->cred_gid;
        control_used += needed;
      } else {
        msg->msg_flags |= MSG_CTRUNC;
      }
    }

    if (pkt->scm != NULL && !is_peek) {
      unix_scm_msg_t *head = pkt->scm;
      if (have_control && control_capacity - control_used >= unix_cmsg_size()) {
        struct cmsghdr *cmsg = (struct cmsghdr *)
            ((uint8_t *)msg->msg_control + control_used);
        unix_cmsg_set(cmsg, 1, SOL_SOCKET);
        unix_cmsg_set(cmsg, 2, SCM_RIGHTS);

        int *fds = (int *)CMSG_DATA(cmsg);
        size_t max_bytes_for_fds = 0;
        if (control_capacity - control_used > CMSG_ALIGN(unix_cmsg_size()))
          max_bytes_for_fds = control_capacity - control_used - CMSG_ALIGN(unix_cmsg_size());
        int max_fds = (int)(max_bytes_for_fds / sizeof(int));
        while (max_fds > 0 &&
               CMSG_SPACE((size_t)max_fds * sizeof(int)) >
                   control_capacity - control_used) {
          max_fds--;
        }
        if (max_fds > head->count)
          max_fds = head->count;

        int actual_count = 0;
        for (int i = 0; i < max_fds; i++) {
          vfs_node_t *node = head->fds[i].node;
          if (!node)
            continue;
          int new_fd = unix_scm_install_fd(current, &head->fds[i], flags);
          if (new_fd >= 0) {
            fds[actual_count++] = new_fd;
          } else {
            vfs_close(node);
          }
          head->fds[i].node = NULL;
        }

        unix_cmsg_set(cmsg, 0, CMSG_LEN(actual_count * sizeof(int)));
        control_used += CMSG_SPACE(actual_count * sizeof(int));

        if (actual_count < head->count) {
          msg->msg_flags |= MSG_CTRUNC;
          for (int i = actual_count; i < head->count; i++) {
            if (head->fds[i].node) {
              vfs_close(head->fds[i].node);
              head->fds[i].node = NULL;
            }
          }
        }
      } else if (have_control) {
        msg->msg_flags |= MSG_CTRUNC;
        for (int i = 0; i < head->count; i++) {
          if (head->fds[i].node) {
            vfs_close(head->fds[i].node);
            head->fds[i].node = NULL;
          }
        }
      }
    }

    msg->msg_controllen = control_used;

    size_t copied = 0;
    for (size_t i = 0; i < msg->msg_iovlen && copied < pkt->data_len; i++) {
      uint8_t *dest = (uint8_t *)msg->msg_iov[i].iov_base;
      size_t want = msg->msg_iov[i].iov_len;
      size_t avail = pkt->data_len - copied;
      size_t chunk = (want < avail) ? want : avail;
      if (chunk > 0 && dest) {
        memcpy(dest, pkt->data + copied, chunk);
        copied += chunk;
      }
    }

    if (pkt->data_len > copied)
      msg->msg_flags |= MSG_TRUNC;

    if (!(flags & 0x02)) { // MSG_PEEK
      usk->packet_queue_head = pkt->next;
      if (!usk->packet_queue_head)
        usk->packet_queue_tail = NULL;
      usk->packet_queue_bytes -= pkt->data_len;

      if (pkt->scm) {
        for (int i = 0; i < pkt->scm->count; i++) {
          if (pkt->scm->fds[i].node) {
            vfs_close(pkt->scm->fds[i].node);
            pkt->scm->fds[i].node = NULL;
          }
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

    unix_fill_msg_name(sock, msg);
    return (ssize_t)copied;
  }

  // Block until data is available; keep recv_lock held on exit from loop
  // An SCM_RIGHTS message with zero payload still makes recvmsg readable:
  // break when an SCM sits at the current stream position even with no bytes.
  while (1) {
    spinlock_acquire(&usk->recv_lock);

    size_t available = usk->recv_buf_count;

    if (available > 0)
      break; // Data ready – recv_lock stays held
    if (usk->scm_queue_head != NULL &&
        usk->bytes_read >= usk->scm_queue_head->stream_offset)
      break; // Zero-data SCM ready – deliver control without data

    if (sock->closing || usk->read_shutdown ||
        (sock->state != SS_CONNECTED && usk->was_connected)) {
      spinlock_release(&usk->recv_lock);
      goto no_data;
    }
    if (sock->state != SS_CONNECTED && !usk->was_connected) {
      spinlock_release(&usk->recv_lock);
      return -107; // ENOTCONN
    }

    /* shutdown(SHUT_WR) leaves the peer connected. Once its queued data
     * has drained, recvmsg must report EOF just like read/recv, rather than
     * returning EAGAIN or sleeping forever on a Wayland socket. */
    spinlock_acquire(&sock->lock);
    bool peer_shut = usk->peer && usk->peer->write_shutdown;
    spinlock_release(&sock->lock);
    if (peer_shut) {
      spinlock_release(&usk->recv_lock);
      goto no_data;
    }

    if (sock->error) {
      spinlock_release(&usk->recv_lock);
      return -(int)sock->error;
    }
    if ((sock->flags & SOCK_NONBLOCK) || (flags & 0x40) ||
        (rcvtimeo_deadline && lapic_timer_get_ticks() >= rcvtimeo_deadline)) {
      spinlock_release(&usk->recv_lock);
      return -11; // EAGAIN
    }

    struct thread *ct = sched_get_current();
    if (thread_has_pending_signal(ct)) {
      spinlock_release(&usk->recv_lock);
      return -4; // EINTR
    }
    wait_queue_entry_t entry = {.thread = ct, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
    ct->state = THREAD_BLOCKED;
    wait_queue_add(usk->wait, &entry);
    if (rcvtimeo_deadline != 0) {
      ct->wakeup_ticks = rcvtimeo_deadline;
    }
    /* Recheck under recv_lock before parking. */
    {
      size_t ravail = usk->recv_buf_count;
      bool scm_ready = usk->scm_queue_head != NULL &&
                       usk->bytes_read >= usk->scm_queue_head->stream_offset;
      spinlock_acquire(&sock->lock);
      bool eof = usk->read_shutdown ||
          (usk->was_connected && sock->state != SS_CONNECTED) ||
          (usk->peer && usk->peer->write_shutdown);
      spinlock_release(&sock->lock);
      bool interrupted = thread_has_pending_signal(ct);
      if (ravail > 0 || scm_ready || eof || interrupted ||
          sock->closing || sock->error) {
        ct->state = THREAD_RUNNING;
        ct->wakeup_ticks = 0;
        spinlock_release(&usk->recv_lock);
        wait_queue_remove(usk->wait, &entry);
        ct->state = THREAD_RUNNING;
        /* Re-evaluate data and EOF under the locks at the top. In
         * particular, a shutdown must not discard bytes already queued. */
        continue;
      }
    }

    spinlock_release(&usk->recv_lock);
    sched_yield();
    wait_queue_remove(usk->wait, &entry);
    ct->state = THREAD_RUNNING;
    ct->wakeup_ticks = 0;

    /* Recheck data, EOF, errors, timeout and signals under the locks. */
  }

  // recv_lock held; also acquire sock->lock to dequeue SCM nodes atomically.
  // Lock order: recv_lock → parent->lock  (same as sendmsg)
  spinlock_acquire(&sock->lock);

  size_t control_capacity = msg->msg_controllen;
  size_t control_used = 0;
  bool have_control = msg->msg_control && control_capacity > 0;

  if (have_control &&
      !unix_user_range_valid((uint64_t)(uintptr_t)msg->msg_control,
                             control_capacity)) {
    spinlock_release(&sock->lock);
    spinlock_release(&usk->recv_lock);
    return -14; // EFAULT
  }

  if (usk->scm_cred_pending) {
    size_t needed = CMSG_SPACE(sizeof(struct unix_ucred));
    if (have_control) {
      if (control_capacity - control_used >= needed) {
        struct cmsghdr *cmsg = (struct cmsghdr *)
            ((uint8_t *)msg->msg_control + control_used);
        unix_cmsg_set(cmsg, 0, CMSG_LEN(sizeof(struct unix_ucred)));
        unix_cmsg_set(cmsg, 1, SOL_SOCKET);
        unix_cmsg_set(cmsg, 2, SCM_CREDENTIALS);

        struct unix_ucred *cred = (struct unix_ucred *)CMSG_DATA(cmsg);
        cred->pid = usk->scm_cred_pid;
        cred->uid = usk->scm_cred_uid;
        cred->gid = usk->scm_cred_gid;
        control_used += needed;
      } else {
        msg->msg_flags |= MSG_CTRUNC;
      }
      if (!(flags & 0x02)) // MSG_PEEK
        usk->scm_cred_pending = false;
    }
  }

  size_t max_stream_bytes = (size_t)-1;
  if (usk->scm_queue_head != NULL && !is_peek) {
    unix_scm_msg_t *head = usk->scm_queue_head;
    if (usk->bytes_read < head->stream_offset) {
      // SCM belongs to future bytes in the stream.
      // Do not deliver SCM on this call, and cap data read at stream_offset.
      max_stream_bytes = head->stream_offset - usk->bytes_read;
    } else {
      // Stream position is at SCM boundary: deliver SCM!
      // Without a control buffer the fds are discarded (Linux: MSG_CTRUNC).
      if (!have_control) {
        msg->msg_flags |= MSG_CTRUNC;
        for (int i = 0; i < head->count; i++) {
          if (head->fds[i].node) {
            vfs_close(head->fds[i].node);
            head->fds[i].node = NULL;
          }
        }
        usk->scm_queue_head = head->next;
        if (!usk->scm_queue_head)
          usk->scm_queue_tail = NULL;
        kfree(head);
      } else if (control_capacity - control_used >= unix_cmsg_size()) {
        struct cmsghdr *cmsg = (struct cmsghdr *)
            ((uint8_t *)msg->msg_control + control_used);
        unix_cmsg_set(cmsg, 1, SOL_SOCKET);
        unix_cmsg_set(cmsg, 2, SCM_RIGHTS);

        int *fds = (int *)CMSG_DATA(cmsg);
        size_t max_bytes_for_fds = 0;
        if (control_capacity - control_used > CMSG_ALIGN(unix_cmsg_size()))
          max_bytes_for_fds = control_capacity - control_used - CMSG_ALIGN(unix_cmsg_size());
        int max_fds = (int)(max_bytes_for_fds / sizeof(int));
        while (max_fds > 0 &&
               CMSG_SPACE((size_t)max_fds * sizeof(int)) >
                   control_capacity - control_used) {
          max_fds--;
        }
        if (max_fds > head->count)
          max_fds = head->count;

        int actual_count = 0;
        for (int i = 0; i < max_fds; i++) {
          vfs_node_t *node = head->fds[i].node;
          if (!node)
            continue;
          int new_fd = unix_scm_install_fd(current, &head->fds[i], flags);
          if (new_fd >= 0) {
            fds[actual_count++] = new_fd;
          } else {
            vfs_close(node);
          }
          head->fds[i].node = NULL;
        }

        unix_cmsg_set(cmsg, 0, CMSG_LEN(actual_count * sizeof(int)));
        control_used += CMSG_SPACE(actual_count * sizeof(int));

        if (actual_count < head->count) {
          msg->msg_flags |= MSG_CTRUNC;
          for (int i = actual_count; i < head->count; i++) {
            if (head->fds[i].node) {
              vfs_close(head->fds[i].node);
              head->fds[i].node = NULL;
            }
          }
        }

        usk->scm_queue_head = head->next;
        if (!usk->scm_queue_head)
          usk->scm_queue_tail = NULL;
        kfree(head);
      } else {
        msg->msg_flags |= MSG_CTRUNC;
        for (int i = 0; i < head->count; i++) {
          if (head->fds[i].node) {
            vfs_close(head->fds[i].node);
            head->fds[i].node = NULL;
          }
        }
        usk->scm_queue_head = head->next;
        if (!usk->scm_queue_head)
          usk->scm_queue_tail = NULL;
        kfree(head);
      }

      // If another SCM is queued after this one, cap read to that SCM's boundary
      if (usk->scm_queue_head && usk->scm_queue_head->stream_offset > usk->bytes_read) {
        max_stream_bytes = usk->scm_queue_head->stream_offset - usk->bytes_read;
      }
    }
  } else if (usk->scm_queue_head != NULL && is_peek) {
    // MSG_PEEK must not consume or install SCM fds: leave queued and cap
    // the data peek at the SCM boundary so fd/message association is kept.
    // At the boundary itself, peek the message data without consuming the SCM;
    // the real recv will deliver both together.
    unix_scm_msg_t *head = usk->scm_queue_head;
    if (usk->bytes_read < head->stream_offset) {
      max_stream_bytes = head->stream_offset - usk->bytes_read;
    } else if (head->next && head->next->stream_offset > usk->bytes_read) {
      max_stream_bytes = head->next->stream_offset - usk->bytes_read;
    }
  }

  msg->msg_controllen = control_used;

  spinlock_release(&sock->lock);

  // Read data from ring buffer (recv_lock still held)
  ssize_t total_received = 0;
  for (size_t i = 0; i < msg->msg_iovlen; i++) {
    uint8_t *dest = (uint8_t *)msg->msg_iov[i].iov_base;
    size_t   want = msg->msg_iov[i].iov_len;

    /* Empty vectors do not end a scatter/gather read. Wayland uses two
     * vectors for its receive ring; one can be empty at the wrap boundary.
     * Returning zero there falsely reports EOF and loses delivered rights. */
    if (want == 0) {
      continue;
    }

    size_t head      = usk->recv_buf_head;
    size_t size      = usk->recv_buf_size;
    size_t available = usk->recv_buf_count;

    if (available == 0 || max_stream_bytes == 0)
      break;

    size_t to_copy = (want < available) ? want : available;
    if (to_copy > max_stream_bytes)
      to_copy = max_stream_bytes;

    if (to_copy == 0)
      break;

    size_t next_head = unix_ring_consume(usk->recv_buf, size, head, dest, to_copy);

    if (!(flags & 0x02)) { // MSG_PEEK
      usk->recv_buf_head = (size > 0) ? next_head : 0;
      usk->recv_buf_count -= to_copy;
      if (usk->recv_buf_count == 0) {
        usk->recv_buf_head = 0;
        usk->recv_buf_tail = 0;
      }
      usk->bytes_read += to_copy;
    }

    total_received += (ssize_t)to_copy;
    if (max_stream_bytes != (size_t)-1)
      max_stream_bytes -= to_copy;
  }

  spinlock_release(&usk->recv_lock);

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

  msg->msg_flags &= ~MSG_TRUNC;
  unix_fill_msg_name(sock, msg);
  return total_received;

no_data:
  msg->msg_controllen = 0;
  msg->msg_flags      = 0;
  unix_fill_msg_name(sock, msg);
  return 0;
}
