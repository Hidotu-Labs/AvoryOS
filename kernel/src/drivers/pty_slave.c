#include "pty_internal.h"

int pty_slave_ioctl(struct vfs_node *node, uint32_t request, uint64_t arg) {
  pty_pair_t *pty = (pty_pair_t *)node->device;
  if (!pty)
    return -9; // EBADF

  /* Terminal-changing requests from a background job raise SIGTTOU, as
   * Linux's tty_check_change(). Signalling takes tid_lock and wakes threads,
   * so it runs before pty->lock is taken. */
  switch (request) {
  case TCSETS: case TCSETSW: case TCSETSF:
  case TCSETS2: case TCSETSW2: case TCSETSF2:
  case TIOCSPGRP: case TCFLSH: case 0x540A /* TCXONC */: {
    int job_access = jobctl_tty_check(
        node, __atomic_load_n(&pty->pgid, __ATOMIC_RELAXED), SIGTTOU);
    if (job_access)
      return job_access;
    break;
  }
  default:
    break;
  }
  uint32_t new_foreground = 0;
  if (request == TIOCSPGRP) {
    int requested;
    if (!arg || copy_from_user(&requested, (const void *)arg, sizeof(requested)))
      return -14;
    int valid = jobctl_tty_validate_pgrp(requested, &new_foreground);
    if (valid)
      return valid;
  }
  int visible_foreground = 0;
  if (request == TIOCGPGRP) {
    uint32_t fg = __atomic_load_n(&pty->pgid, __ATOMIC_RELAXED);
    visible_foreground = fg ? (int)pid_namespace_visible(sched_get_current(), fg) : 0;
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

  case TIOCINQ: /* same request number as FIONREAD */
  {
    int *pending = (int *)arg;
    if (!pending || !vmm_is_user_addr_range_valid(arg, sizeof(int))) {
      ret = -14; // EFAULT
    } else {
      *pending = (int)pty_bytes_pending(pty, false);
      ret = 0;
    }
    break;
  }

  case TIOCGPGRP: {
    int *pgrp = (int *)arg;
    if (!pgrp || !vmm_is_user_addr_range_valid(arg, sizeof(int))) {
      ret = -14;
    } else {
      *pgrp = visible_foreground;
      ret = 0;
    }
    break;
  }

  case TIOCSPGRP:
    // Foreground process group, validated against the caller's session above
    pty->pgid = new_foreground;
    ret = 0;
    break;

  case 0x540A: { // TCXONC — terminal start/stop flow control
    ret = 0;
    break;
  }

  case 0x540E: { // TIOCSCTTY — make this PTY the controlling terminal
    struct thread *t = sched_get_current();
    if (t) {
      t->ctty = node;
      // Also set the PTY's foreground pgid to the caller's pgid if not set
      if (pty->pgid == 0)
        pty->pgid = t->pgid;
#if PTY_DEBUG_LOGGING
      kprintf("%s", ("[PTY] TIOCSCTTY: set ctty for tid="));
      kprintf("%llu", (unsigned long long)(t->tid));
      kprintf("%s", ("\n"));
#endif
    }
    ret = 0;
    break;
  }

  case 0x5422: { // TIOCNOTTY — detach controlling terminal
    struct thread *t = sched_get_current();
    if (t)
      t->ctty = NULL;
    ret = 0;
    break;
  }

  case 0x541D: { // TIOCCONS — redirect console output to this terminal
    ret = 0;
    break;
  }

  case TCFLSH: {
    /* arg is a queue selector by value: TCIFLUSH (0), TCOFLUSH (1),
     * TCIOFLUSH (2). The slave's input queue is the master->slave ring;
     * output has no queue on a pty, so TCOFLUSH is a no-op success. */
    if (arg > TCIOFLUSH) {
      ret = -22; // EINVAL
    } else {
      if (arg == TCIFLUSH || arg == TCIOFLUSH) {
        pty->m2s_tail = pty->m2s_head;
        pty->m2s_newline_count = 0;
        if (pty->master_to_slave) {
          kfree(pty->master_to_slave);
          pty->master_to_slave = NULL;
          pty->m2s_head = 0;
          pty->m2s_tail = 0;
        }
        pty_notify_master_locked(pty, EPOLLOUT | EPOLLWRNORM);
      }
      ret = 0;
    }
    break;
  }

  default:
    ret = -25; // ENOTTY
    break;
  }

  spinlock_release(&pty->lock);

  if (pgid_to_signal != 0) {
    extern void signal_send_pgid(uint32_t pgid, int sig);
    signal_send_pgid(pgid_to_signal, signal_to_send);
  }

  return ret;
}

int pty_slave_poll(struct vfs_node *node, int events) {
  pty_pair_t *pty = (pty_pair_t *)node->device;
  if (!pty)
    return 0;

  spinlock_acquire(&pty->lock);
  int revents = 0;

  if (events & (POLLIN | POLLRDNORM)) {
    // Slave can read if master has written anything
    if (!ring_empty(pty->m2s_head, pty->m2s_tail)) {
      revents |= (events & (POLLIN | POLLRDNORM));
    } else if (!pty->master_open) {
      revents |= POLLHUP;
    }
  }

  if (events & (POLLOUT | POLLWRNORM)) {
    // Slave is ready to write if any character fits in slave->master
    if (ring_free(pty->s2m_head, pty->s2m_tail) >= PTY_SLAVE_WRITE_ROOM) {
      revents |= (events & (POLLOUT | POLLWRNORM));
    }
  }

  spinlock_release(&pty->lock);
  return revents;
}

void pty_slave_open(struct vfs_node *node) {
  pty_pair_t *pty = (pty_pair_t *)node->device;
  if (!pty)
    return;

  struct pty_slave_watch *watch = kmalloc(sizeof(*watch));

  spinlock_acquire(&pty->lock);
  /* Without a watch entry the node keeps epoll's short recheck gap. */
  if (watch && node->impl == 0) {
    watch->node = node;
    watch->next = pty->slaves;
    pty->slaves = watch;
    node->flags |= FS_POLL_NOTIFIES;
    watch = NULL;
  }
  // vfs_open() is also used for dup() and inherited descriptors, while the
  // VFS close hook runs only when this node's final reference is released.
  // Remember how many slave references this particular node contributed so
  // the final close can remove all of them from the pair-wide count.
  node->impl++;
  pty->slave_open_count++;
  pty->slave_ever_opened = true;
  spinlock_release(&pty->lock);
  kfree(watch);

  // Set this as the controlling terminal for the current process
  struct thread *t = sched_get_current();
  if (t && !t->ctty) {
    t->ctty = node;
#if PTY_DEBUG_LOGGING
    kprintf("%s", ("[PTY] Set ctty for tid="));
    kprintf("%llu", (unsigned long long)(t->tid));
    kprintf("%s", ("\n"));
#endif
  }
}

void pty_slave_close(struct vfs_node *node) {
  pty_pair_t *pty = (pty_pair_t *)node->device;
  if (!pty)
    return;

  spinlock_acquire(&pty->lock);
  int open_refs = (int)node->impl;
  if (open_refs > pty->slave_open_count)
    open_refs = pty->slave_open_count;
  pty->slave_open_count -= open_refs;
  node->impl = 0;
  for (struct pty_slave_watch **at = &pty->slaves; *at; at = &(*at)->next) {
    if ((*at)->node == node) {
      struct pty_slave_watch *gone = *at;
      *at = gone->next;
      kfree(gone);
      break;
    }
  }
  if (pty->slave_open_count == 0)
    pty_notify_master_locked(pty, EPOLLIN | EPOLLHUP);

  // Wake up anything waiting on the master side to notify them of hangup
  if (pty->master_waitq) {
    wait_queue_wake_all((wait_queue_t *)pty->master_waitq);
  }

  // If master is already closed and this was the last slave, deallocate
  bool should_destroy = false;
  if (!pty->master_open && pty->slave_open_count == 0) {
    pty->allocated = false;
    should_destroy = true;
#if PTY_DEBUG_LOGGING
    kprintf("%s", ("[PTY] Deallocated PTY pair "));
    kprintf("%llu", (unsigned long long)((uint64_t)pty->index));
    kprintf("%s", (" (last slave closed)\n"));
#endif
  }

  if (should_destroy) {
    pty_destroy_locked(pty);
  } else {
    spinlock_release(&pty->lock);
  }
}

uint64_t ptmx_mmap(struct vfs_node *node, uint64_t addr, uint64_t length,
                   uint64_t prot, uint64_t flags, uint64_t offset) {
  (void)offset;

  pty_pair_t *pty = (pty_pair_t *)node->device;
  if (!pty)
    return (uint64_t)-1;

  if (length == 0 || length > 4096)
    return (uint64_t)-1;

  if (!pty->shared_mmap_frame) {
    pty->shared_mmap_frame = pmm_alloc();
    if (!pty->shared_mmap_frame)
      return (uint64_t)-1;
    memset((void *)((uint64_t)pty->shared_mmap_frame + pmm_get_hhdm_offset()),
           0, 4096);
  }

  uint64_t vaddr = addr;
  if (!(flags & 0x10) || vaddr == 0) { // MAP_FIXED
    vaddr = mm_alloc_mmap_region(4096);
  }

  if (vaddr == 0)
    return (uint64_t)-1;

  uint64_t page_flags = PAGE_FLAG_PRESENT | PAGE_FLAG_USER;
  if (prot & 0x02) // PROT_WRITE
    page_flags |= PAGE_FLAG_RW;
  if (!(prot & 0x04)) // PROT_EXEC
    page_flags |= PAGE_FLAG_NX;

  if (!vmm_map_page(vmm_get_active_pml4(), vaddr,
                    (uint64_t)pty->shared_mmap_frame, page_flags)) {
    return (uint64_t)-1;
  }

  return vaddr;
}

uint64_t pty_slave_mmap(struct vfs_node *node, uint64_t addr, uint64_t length,
                        uint64_t prot, uint64_t flags, uint64_t offset) {
  // Master and slave share the same mmap frame logic
  return ptmx_mmap(node, addr, length, prot, flags, offset);
}

// Device registration

void pty_register_devices(void) {
  pty_init();

  // /dev/ptmx - PTY master multiplexor
  // This is a special device: each open creates a new PTY pair
  // The device pointer will be set dynamically on open
  vfs_node_t *ptmx_node = kmalloc(sizeof(vfs_node_t));
  if (!ptmx_node)
    return;

  vfs_node_init(ptmx_node);
#if PTY_DEBUG_LOGGING
  kprintf("%s", ("[PTY] pty_slave_write addr="));
  kprintf("0x%016llX", (unsigned long long)((uint64_t)pty_slave_write));
  kprintf("%s", ("\n"));
#endif
  strcpy(ptmx_node->name, "ptmx");
  ptmx_node->flags = FS_CHARDEV;
  ptmx_node->inode = (5U << 8) | 2U;
  ptmx_node->mask = 0666;
  ptmx_node->read = ptmx_read;
  ptmx_node->write = ptmx_write;
  ptmx_node->ioctl = ptmx_ioctl;
  ptmx_node->poll = ptmx_poll;
  ptmx_node->device = NULL; // Set on open

  fb_register_device_node("ptmx", ptmx_node);

#if PTY_DEBUG_LOGGING
  kprintf("%s", ("[PTY] Registered /dev/ptmx\n"));
#endif
}
