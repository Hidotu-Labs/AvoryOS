#include "pty_internal.h"

/* TIOCINQ/FIONREAD: how many bytes a read() would return.  kpty asks this on
 * every read notification and skips the read entirely if the ioctl fails, which
 * is how a Konsole tab ends up showing nothing while bash is alive and running
 * commands.  A canonical slave only ever yields whole lines, and packet mode
 * costs the master one status byte per read.  Caller holds pty->lock. */
uint32_t pty_bytes_pending(pty_pair_t *pty, bool to_master) {
  if (to_master) {
    if (!pty->slave_to_master || ring_empty(pty->s2m_head, pty->s2m_tail))
      return 0;
    uint32_t used = ring_used(pty->s2m_head, pty->s2m_tail);
    if (pty->packet_mode)
      used += 1; // the packet header read() prepends
    return used;
  } else {
    if (!pty->master_to_slave || ring_empty(pty->m2s_head, pty->m2s_tail))
      return 0;
    uint32_t used = ring_used(pty->m2s_head, pty->m2s_tail);
    if (pty->termios.c_lflag & ICANON) {
      if (pty->m2s_newline_count == 0)
        return 0;
      for (uint32_t i = 0; i < used; i++) {
        uint32_t at = (pty->m2s_tail + i) % PTY_BUFFER_SIZE;
        if (pty->master_to_slave[at] == '\n') {
          used = i + 1;
          break;
        }
      }
    }
    return used;
  }
}

// Rescan buffer for newlines (used when switching to canonical mode)
static void pty_rescan_newlines(pty_pair_t *pty) {
  pty->m2s_newline_count = 0;
  if (!pty->master_to_slave)
    return;
  uint32_t curr = pty->m2s_tail;
  while (curr != pty->m2s_head) {
    if (pty->master_to_slave[curr] == '\n') {
      pty->m2s_newline_count++;
    }
    curr = (curr + 1) % PTY_BUFFER_SIZE;
  }
}

/* Modern glibc uses termios2 even for tcgetattr/tcsetattr. Handle these
 * requests on the pair itself: returning ENOTTY here would let sys_ioctl's
 * console fallback change console_termios while leaving the PTY canonical. */
int pty_get_termios(pty_pair_t *pty, uint32_t request, uint64_t arg) {
  bool extended = request == TCGETS2;
  size_t size = extended ? sizeof(struct termios2) : sizeof(struct kernel_termios);
  if (!arg || !vmm_is_user_addr_range_valid(arg, size))
    return -14;

  struct termios2 value = {0};
  value.c_iflag = pty->termios.c_iflag;
  value.c_oflag = pty->termios.c_oflag;
  value.c_cflag = pty->termios.c_cflag;
  value.c_lflag = pty->termios.c_lflag;
  value.c_line = pty->termios.c_line;
  memcpy(value.c_cc, pty->termios.c_cc, KERNEL_NCCS);
  value.c_ispeed = pty->termios.__c_ispeed;
  value.c_ospeed = pty->termios.__c_ospeed;
  return copy_to_user((void *)arg, &value, size) ? -14 : 0;
}

int pty_set_termios(pty_pair_t *pty, uint32_t request, uint64_t arg) {
  bool extended = request == TCSETS2 || request == TCSETSW2 || request == TCSETSF2;
  size_t size = extended ? sizeof(struct termios2) : sizeof(struct kernel_termios);
  if (!arg || !vmm_is_user_addr_range_valid(arg, size))
    return -14;

  struct termios2 value = {0};
  if (copy_from_user(&value, (const void *)arg, size))
    return -14;
  bool old_icanon = (pty->termios.c_lflag & ICANON) != 0;
  pty->termios.c_iflag = value.c_iflag;
  pty->termios.c_oflag = value.c_oflag;
  pty->termios.c_cflag = value.c_cflag;
  pty->termios.c_lflag = value.c_lflag;
  pty->termios.c_line = value.c_line;
  memcpy(pty->termios.c_cc, value.c_cc, KERNEL_NCCS);
  if (extended) {
    pty->termios.__c_ispeed = value.c_ispeed;
    pty->termios.__c_ospeed = value.c_ospeed;
  }
  if (!old_icanon && (pty->termios.c_lflag & ICANON))
    pty_rescan_newlines(pty);
  return 0;
}

int ptmx_ioctl(struct vfs_node *node, uint32_t request, uint64_t arg) {
  pty_pair_t *pty = (pty_pair_t *)node->device;
  if (!pty)
    return -9; // EBADF

  /* tcgetpgrp(master) names the slave's foreground job, as on Linux; 0 when
   * none has been set. Terminals (VTE, velocitty) use it for the title and
   * for "processes still running" on close. Returning ENOTTY sent the call
   * to sys_ioctl's console fallback, which answered with the caller's own
   * process group -- the terminal then believed its launcher
   * (cinnamon-session) ran inside it, and closing the window signalled that
   * group and took the desktop session down. */
  if (request == TIOCGPGRP) {
    if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(int)))
      return -14;
    uint32_t fg = __atomic_load_n(&pty->pgid, __ATOMIC_RELAXED);
    int pgrp = fg ? (int)pid_namespace_visible(sched_get_current(), fg) : 0;
    return copy_to_user((void *)arg, &pgrp, sizeof(pgrp)) ? -14 : 0;
  }

  uint32_t pgid_to_signal = 0;
  int signal_to_send = 0;
  int ret = -25; // Default: ENOTTY

  spinlock_acquire(&pty->lock);

  switch (request) {
  case TCGETS:
  case TCGETS2:
    ret = pty_get_termios(pty, request, arg);
    break;

  case TCSETS:
  case TCSETSW:
  case TCSETSF:
  case TCSETS2:
  case TCSETSW2:
  case TCSETSF2:
    ret = pty_set_termios(pty, request, arg);
    break;

  case TIOCPKT: {
    const int *enabled = (const int *)arg;
    if (!enabled || !vmm_is_user_addr_range_valid(arg, sizeof(*enabled))) {
      ret = -14;
    } else {
      pty->packet_mode = (*enabled != 0);
      ret = 0;
    }
    break;
  }

  case TIOCINQ: /* same request number as FIONREAD */
  {
    int *pending = (int *)arg;
    if (!pending || !vmm_is_user_addr_range_valid(arg, sizeof(int))) {
      ret = -14; // EFAULT
    } else {
      *pending = (int)pty_bytes_pending(pty, true);
      ret = 0;
    }
    break;
  }

  case TIOCGPTN: {
    // Get PTY number
    int *ptn = (int *)arg;
    if (!ptn || !vmm_is_user_addr_range_valid(arg, sizeof(int))) {
      ret = -14; // EFAULT
    } else {
      *ptn = pty->index;
      ret = 0;
    }
    break;
  }

  case TIOCSPTLCK: {
    // Lock/unlock PTY
    int *lock = (int *)arg;
    if (!lock || !vmm_is_user_addr_range_valid(arg, sizeof(int))) {
      ret = -14;
    } else {
      pty->locked = (*lock != 0);
      ret = 0;
    }
    break;
  }

  case TIOCGPTLCK: {
    // Get lock state
    int *lock = (int *)arg;
    if (!lock || !vmm_is_user_addr_range_valid(arg, sizeof(int))) {
      ret = -14;
    } else {
      *lock = pty->locked ? 1 : 0;
      ret = 0;
    }
    break;
  }

  case TIOCSIG: {
    // Send signal to slave's foreground process group
    int sig = (int)arg;
    if (sig <= 0 || sig > 64) {
      ret = -22; // EINVAL
    } else {
      if (pty->pgid != 0) {
        pgid_to_signal = pty->pgid;
        signal_to_send = sig;
      }
      ret = 0;
    }
    break;
  }

  case TIOCGWINSZ: {
    struct winsize *ws = (struct winsize *)arg;
    if (!ws || !vmm_is_user_addr_range_valid(arg, sizeof(struct winsize))) {
      ret = -14;
    } else {
      *ws = pty->winsize;
      ret = 0;
    }
    break;
  }

  case TIOCSWINSZ: {
    const struct winsize *ws = (const struct winsize *)arg;
    if (!ws || !vmm_is_user_addr_range_valid(arg, sizeof(struct winsize))) {
      ret = -14;
    } else {
      pty->winsize = *ws;
      if (pty->pgid != 0) {
        pgid_to_signal = pty->pgid;
        signal_to_send = 28; // SIGWINCH
      }
      ret = 0;
    }
    break;
  }

  case TCFLSH: {
    /* arg is a queue selector by value: TCIFLUSH (0), TCOFLUSH (1),
     * TCIOFLUSH (2). The master's input queue is the slave->master ring;
     * output has no queue on a pty, so TCOFLUSH is a no-op success. */
    if (arg > TCIOFLUSH) {
      ret = -22; // EINVAL
    } else {
      if (arg == TCIFLUSH || arg == TCIOFLUSH) {
        pty->s2m_tail = pty->s2m_head;
        if (pty->slave_to_master) {
          kfree(pty->slave_to_master);
          pty->slave_to_master = NULL;
          pty->s2m_head = 0;
          pty->s2m_tail = 0;
        }
        wait_queue_wake_all((wait_queue_t *)pty->slave_write_waitq);
        pty_notify_slaves_locked(pty, EPOLLOUT | EPOLLWRNORM);
        if (pty->slave_open_count == 0 && pty->slave_ever_opened)
          pty_notify_master_locked(pty, EPOLLHUP);
      }
      ret = 0;
    }
    break;
  }

  case 0x5422: { // TIOCNOTTY — detach controlling terminal
    struct thread *t = sched_get_current();
    if (t)
      t->ctty = NULL;
    ret = 0;
    break;
  }

  default:
    ret = -25; // ENOTTY
    break;
  }

  spinlock_release(&pty->lock);

  // Deliver signals outside the device lock
  if (pgid_to_signal != 0) {
    extern void signal_send_pgid(uint32_t pgid, int sig);
    signal_send_pgid(pgid_to_signal, signal_to_send);
  }

  return ret;
}

int ptmx_poll(struct vfs_node *node, int events) {
  pty_pair_t *pty = (pty_pair_t *)node->device;
  if (!pty)
    return 0;

  spinlock_acquire(&pty->lock);
  int revents = 0;

  if (events & (POLLIN | POLLRDNORM)) {
    // Master can read if slave has written anything
    if (!ring_empty(pty->s2m_head, pty->s2m_tail)) {
      revents |= (events & (POLLIN | POLLRDNORM));
    } else if (pty->slave_open_count == 0 && pty->slave_ever_opened) {
      revents |= POLLHUP;
    }
  }

  if (events & (POLLOUT | POLLWRNORM)) {
    // Master is ready to write if master->slave buffer is not full
    if (!ring_full(pty->m2s_head, pty->m2s_tail)) {
      revents |= (events & (POLLOUT | POLLWRNORM));
    }
  }

  spinlock_release(&pty->lock);
  return revents;
}

void ptmx_close(struct vfs_node *node) {
  pty_pair_t *pty = (pty_pair_t *)node->device;
  if (!pty)
    return;

  bool should_destroy = false;
  spinlock_acquire(&pty->lock);
  pty->master_node = NULL;

  // Only mark master as closed if no slaves are open
  // This prevents breaking the slave when the terminal emulator
  // accidentally closes the master fd (e.g., by reusing fd for other files)
  if (pty->slave_open_count == 0) {
    pty->master_open = false;
    pty->allocated = false;
    should_destroy = true;
#if PTY_DEBUG_LOGGING
    kprintf("%s", ("[PTY] Deallocated PTY pair "));
    kprintf("%llu", (unsigned long long)((uint64_t)pty->index));
    kprintf("%s", (" (master closed, no slaves)\n"));
#endif
  } else {
    // Keep master_open = true so slave can still write
    // The buffer will accumulate data until master is reopened
#if PTY_DEBUG_LOGGING
    kprintf("%s", (
        "[PTY] Master fd closed but slaves still open, keeping PTY alive\n"));
#endif
  }

  // Wake up anything waiting on the slave side to notify them of hangup
  if (pty->slave_waitq) {
    wait_queue_wake_all((wait_queue_t *)pty->slave_waitq);
  }
  /* A writer waiting for space in a full buffer would never wake again. */
  if (pty->slave_write_waitq)
    wait_queue_wake_all((wait_queue_t *)pty->slave_write_waitq);
  pty_notify_slaves_locked(pty, EPOLLIN | EPOLLHUP);

  if (should_destroy) {
    pty_destroy_locked(pty);
  } else {
    spinlock_release(&pty->lock);
  }
}

// /dev/pts/N (slave) VFS operations

uint32_t pty_slave_read(struct vfs_node *node, uint32_t offset, uint32_t size,
                        uint8_t *buffer) {
  (void)offset;

  pty_pair_t *pty = (pty_pair_t *)node->device;
  if (!pty)
    return 0;

  /* A background job reading its controlling terminal is stopped. */
  int job_access = jobctl_tty_check(node, __atomic_load_n(&pty->pgid, __ATOMIC_RELAXED),
                                    SIGTTIN);
  if (job_access)
    return (uint32_t)job_access;

#if PTY_DEBUG_LOGGING
  kprintf("%s", ("[PTY] slave_read: size="));
  kprintf("%llu", (unsigned long long)(size));
  kprintf("%s", ("\n"));
#endif

  uint64_t read_start_ms = lapic_timer_get_ms();

  spinlock_acquire(&pty->lock);
  // Slave reads from master→slave buffer
  while (1) {
    bool can_read = false;
    bool empty = !pty->master_to_slave || ring_empty(pty->m2s_head, pty->m2s_tail);
#if PTY_DEBUG_LOGGING
    kprintf("%s", ("[PTY] slave_read: ring_empty="));
    kprintf("%llu", (unsigned long long)(empty ? 1 : 0));
    kprintf("%s", (" m2s_newline_count="));
    kprintf("%llu", (unsigned long long)(pty->m2s_newline_count));
    kprintf("%s", (" ICANON="));
    kprintf("%llu", (unsigned long long)(pty->termios.c_lflag & ICANON ? 1 : 0));
    kprintf("%s", ("\n"));
#endif

    if (!empty) {
      if (pty->termios.c_lflag & ICANON) {
        // In canonical mode, only allow reading if there's a newline
        if (pty->m2s_newline_count > 0) {
          can_read = true;
        }
      } else {
        can_read = true;
      }
    }

    if (can_read)
      break;

    if (!pty->master_open) {
      spinlock_release(&pty->lock);
#if PTY_DEBUG_LOGGING
      kprintf("%s", ("[PTY] slave_read: master closed, EOF\n"));
#endif
      return 0; // EOF: Master closed
    }

    /* Non-canonical VMIN=0: return 0 once VTIME has passed without input, or
     * at once when VTIME is 0. btop drains its input this way, reading until
     * it gets 0, so blocking here froze it until the next key press. This
     * takes precedence over O_NONBLOCK's EAGAIN when VTIME is 0. */
    uint64_t wake_at_ms = 0;
    if (!(pty->termios.c_lflag & ICANON) && pty->termios.c_cc[VMIN] == 0) {
      wake_at_ms =
          read_start_ms + (uint64_t)pty->termios.c_cc[VTIME] * VTIME_UNIT_MS;
      if (lapic_timer_get_ms() >= wake_at_ms) {
        spinlock_release(&pty->lock);
        return 0;
      }
    }

    struct thread *current = sched_get_current();
    bool is_nonblock = (node->flags & FS_NONBLOCK) != 0;
    if (!is_nonblock && current) {
      for (uint32_t fd = 0; fd < thread_fd_capacity(current); fd++) {
        if (current->files->fds[fd] == node && (current->files->fd_flags[fd] & 0x800)) {
          is_nonblock = true;
          break;
        }
      }
    }
    if (is_nonblock) {
      spinlock_release(&pty->lock);
      return (uint32_t)-11; /* EAGAIN */
    }

    // Wait for data
#if PTY_DEBUG_LOGGING
    kprintf("%s", ("[PTY] slave_read: blocking on waitq\n"));
#endif
    wait_queue_entry_t entry = {0};
    entry.thread = sched_get_current();
    entry.thread->wakeup_ticks = wake_at_ms; // 0 = no timeout
    entry.thread->state = THREAD_BLOCKED;
    wait_queue_add((wait_queue_t *)pty->slave_waitq, &entry);

    // Check availability again while BLOCKED
    bool recheck_can_read = false;
    if (pty->master_to_slave && !ring_empty(pty->m2s_head, pty->m2s_tail)) {
      if (!(pty->termios.c_lflag & ICANON) || pty->m2s_newline_count > 0) {
        recheck_can_read = true;
      }
    }

    if (recheck_can_read || !pty->master_open) {
      entry.thread->state = THREAD_RUNNING;
      spinlock_release(&pty->lock);
    } else {
      spinlock_release(&pty->lock);
      sched_yield();
    }

    spinlock_acquire(&pty->lock);
    wait_queue_remove((wait_queue_t *)pty->slave_waitq, &entry);
    entry.thread->state = THREAD_RUNNING;
    entry.thread->wakeup_ticks = 0;
#if PTY_DEBUG_LOGGING
    kprintf("%s", ("[PTY] slave_read: woke up\n"));
#endif
  }

  uint32_t read = 0;
  bool master_blocked = ring_full(pty->m2s_head, pty->m2s_tail);
  if (pty->master_to_slave) {
    if (pty->termios.c_lflag & ICANON) {
      // Read up to newline or size
      while (read < size && !ring_empty(pty->m2s_head, pty->m2s_tail)) {
        uint8_t c = pty->master_to_slave[pty->m2s_tail];
        buffer[read++] = c;
        pty->m2s_tail = (pty->m2s_tail + 1) % PTY_BUFFER_SIZE;
        if (c == '\n') {
          pty->m2s_newline_count--;
          break;
        }
      }
    } else {
      read = ring_read(pty->master_to_slave, pty->m2s_head, &pty->m2s_tail,
                       buffer, size);
    }
  }
  if (master_blocked && !ring_full(pty->m2s_head, pty->m2s_tail))
    pty_notify_master_locked(pty, EPOLLOUT | EPOLLWRNORM);

  spinlock_release(&pty->lock);

  if (read > 0) {
    /*
        kprintf("[PTY] Slave read count=%llu\n", (unsigned long long)read);
    */
  }

  return read;
}

uint32_t pty_slave_write(struct vfs_node *node, uint32_t offset, uint32_t size,
                         uint8_t *buffer) {
  (void)offset;

  pty_pair_t *pty = (pty_pair_t *)node->device;
  if (!pty) {
#if PTY_DEBUG_LOGGING
    kprintf("%s", ("[PTY] slave_write: no pty\n"));
#endif
    return 0;
  }

  /* With TOSTOP, background jobs are stopped instead of writing. */
  if (__atomic_load_n(&pty->termios.c_lflag, __ATOMIC_RELAXED) & TOSTOP) {
    int job_access = jobctl_tty_check(
        node, __atomic_load_n(&pty->pgid, __ATOMIC_RELAXED), SIGTTOU);
    if (job_access)
      return (uint32_t)job_access;
  }

#if PTY_DEBUG_LOGGING
  kprintf("%s", ("[PTY] slave_write: size="));
  kprintf("%llu", (unsigned long long)(size));
  kprintf("%s", ("\n"));
#endif

  uint32_t total_written = 0;

  // Check if output processing is needed
  bool do_opost = (pty->termios.c_oflag & OPOST) != 0;
  bool do_onlcr = (pty->termios.c_oflag & ONLCR) != 0;

  while (total_written < size) {
    spinlock_acquire(&pty->lock);

    if (!pty->master_open) {
#if PTY_DEBUG_LOGGING
      kprintf("%s", ("[PTY] slave_write: master not open\n"));
#endif
      spinlock_release(&pty->lock);
      break; // Master gone - return what we've written so far
    }

    // Check if there's space in the buffer. "\r\n" needs two bytes: going on
    // with one spun here until the master read something.
    uint32_t free_space = ring_free(pty->s2m_head, pty->s2m_tail);
    uint32_t need =
        do_opost && do_onlcr && buffer[total_written] == '\n' ? 2 : 1;

    if (free_space < need) {
      struct thread *current = sched_get_current();
      bool is_nonblock = (node->flags & FS_NONBLOCK) != 0;
      if (!is_nonblock && current) {
        for (uint32_t fd = 0; fd < thread_fd_capacity(current); fd++) {
          if (current->files->fds[fd] == node && (current->files->fd_flags[fd] & 0x800)) {
            is_nonblock = true;
            break;
          }
        }
      }
      if (is_nonblock) {
        spinlock_release(&pty->lock);
        return total_written > 0 ? total_written : (uint32_t)-11; /* EAGAIN */
      }

      // Buffer full - block until master reads
      // Wake up master in case it's waiting
      if (pty->master_waitq &&
          ((wait_queue_t *)pty->master_waitq)->head != NULL) {
        wait_queue_wake_all(pty->master_waitq);
      }

      // Wait for space
      wait_queue_entry_t entry = {0};
      entry.thread = sched_get_current();
      entry.thread->state = THREAD_BLOCKED;
      wait_queue_add((wait_queue_t *)pty->slave_write_waitq, &entry);

      // Re-check space while BLOCKED
      if (ring_free(pty->s2m_head, pty->s2m_tail) >= need ||
          !pty->master_open) {
        entry.thread->state = THREAD_RUNNING;
        spinlock_release(&pty->lock);
      } else {
        spinlock_release(&pty->lock);
        sched_yield();
      }

      spinlock_acquire(&pty->lock);
      wait_queue_remove((wait_queue_t *)pty->slave_write_waitq, &entry);
      entry.thread->state = THREAD_RUNNING;

      // Re-check master status after waking
      if (!pty->master_open) {
        spinlock_release(&pty->lock);
        break;
      }

      free_space = ring_free(pty->s2m_head, pty->s2m_tail);
      if (free_space < need) {
        // Still no space - try again
        spinlock_release(&pty->lock);
        continue;
      }
    }

    if (!pty_ensure_s2m_buffer(pty)) {
      spinlock_release(&pty->lock);
      return total_written > 0 ? total_written : (uint32_t)-12; /* ENOMEM */
    }

    if (do_opost && do_onlcr) {
      // Output processing: convert \n to \r\n
      while (total_written < size) {
        free_space = ring_free(pty->s2m_head, pty->s2m_tail);
        if (free_space == 0)
          break;

        uint8_t c = buffer[total_written];
        if (c == '\n') {
          // Need at least 2 bytes of space for \r\n
          if (free_space < 2)
            break;
          uint8_t crlf[2] = {'\r', '\n'};
          ring_write(pty->slave_to_master, &pty->s2m_head, pty->s2m_tail, crlf,
                     2);
        } else {
          ring_write(pty->slave_to_master, &pty->s2m_head, pty->s2m_tail, &c,
                     1);
        }
        total_written++;
      }
    } else {
      // No output processing - fast path
      uint32_t to_write = size - total_written;
      if (to_write > free_space)
        to_write = free_space;
      uint32_t written_now =
          ring_write(pty->slave_to_master, &pty->s2m_head, pty->s2m_tail,
                     buffer + total_written, to_write);
      total_written += written_now;
    }

    // Wake epoll watchers and ordinary readers if we wrote something.
    if (total_written > 0)
      pty_notify_master_locked(pty, EPOLLIN | EPOLLRDNORM);
    spinlock_release(&pty->lock);

    if (pty->master_waitq &&
        ((wait_queue_t *)pty->master_waitq)->head != NULL) {
      wait_queue_wake_all(pty->master_waitq);
    }
  }

#if PTY_DEBUG_LOGGING
  kprintf("%s", ("[PTY] slave_write: total_written="));
  kprintf("%llu", (unsigned long long)(total_written));
  kprintf("%s", ("\n"));
#endif
  if (total_written == 0 && size != 0)
    return (uint32_t)-5; // EIO: master gone, never return 0 for len != 0
  return total_written;
}
