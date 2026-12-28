// PTY (Pseudoterminal) Driver
// Implements POSIX-style PTY multiplexor (/dev/ptmx) and slave devices
// (/dev/pts/N) for terminal emulators and shell support.

#include "pty_internal.h"

// Dynamic PTY pair table
static pty_pair_t **pty_table = NULL;
static int pty_table_capacity = 0;
static int pty_table_count = 0;
static int pty_next_index = 0;
static spinlock_t pty_table_lock = SPINLOCK_INIT;

// On-demand ring buffer allocation helpers
static inline bool pty_ensure_m2s_buffer(pty_pair_t *pty) {
  if (pty->master_to_slave)
    return true;
  pty->master_to_slave = kmalloc_fallback(PTY_BUFFER_SIZE);
  if (!pty->master_to_slave)
    return false;
  pty->m2s_head = 0;
  pty->m2s_tail = 0;
  pty->m2s_newline_count = 0;
  return true;
}

uint32_t ring_write(uint8_t *buffer, uint32_t *head, uint32_t tail,
                           const uint8_t *data, uint32_t len) {
  if (!buffer)
    return 0;

  uint32_t free_space = ring_free(*head, tail);
  if (free_space == 0)
    return 0;

  uint32_t to_write = (len < free_space) ? len : free_space;
  uint32_t first_part = PTY_BUFFER_SIZE - *head;

  if (first_part > to_write)
    first_part = to_write;

  if (is_user_ptr((uint64_t)data)) {
    unsigned long u1 = copy_from_user(buffer + *head, data, first_part);
    if (u1 > 0) {
      uint32_t written = first_part - (uint32_t)u1;
      *head = (*head + written) % PTY_BUFFER_SIZE;
      return written;
    }
    if (to_write > first_part) {
      unsigned long u2 = copy_from_user(buffer, data + first_part, to_write - first_part);
      if (u2 > 0) {
        uint32_t written = (to_write - first_part) - (uint32_t)u2;
        *head = (*head + first_part + written) % PTY_BUFFER_SIZE;
        return first_part + written;
      }
    }
  } else {
    memcpy(buffer + *head, data, first_part);
    if (to_write > first_part) {
      memcpy(buffer, data + first_part, to_write - first_part);
    }
  }

  *head = (*head + to_write) % PTY_BUFFER_SIZE;
  return to_write;
}

// Read from ring buffer, returns bytes read
uint32_t ring_read(uint8_t *buffer, uint32_t head, uint32_t *tail,
                          uint8_t *data, uint32_t len) {
  if (!buffer)
    return 0;

  uint32_t used = ring_used(head, *tail);
  if (used == 0)
    return 0;

  uint32_t to_read = (len < used) ? len : used;
  uint32_t first_part = PTY_BUFFER_SIZE - *tail;

  if (first_part > to_read)
    first_part = to_read;

  if (data) {
    if (is_user_ptr((uint64_t)data)) {
      unsigned long u1 = copy_to_user(data, buffer + *tail, first_part);
      if (u1 > 0) {
        uint32_t read_bytes = first_part - (uint32_t)u1;
        *tail = (*tail + read_bytes) % PTY_BUFFER_SIZE;
        return read_bytes;
      }
      if (to_read > first_part) {
        unsigned long u2 = copy_to_user(data + first_part, buffer, to_read - first_part);
        if (u2 > 0) {
          uint32_t read_bytes = (to_read - first_part) - (uint32_t)u2;
          *tail = (*tail + first_part + read_bytes) % PTY_BUFFER_SIZE;
          return first_part + read_bytes;
        }
      }
    } else {
      memcpy(data, buffer + *tail, first_part);
      if (to_read > first_part) {
        memcpy(data + first_part, buffer, to_read - first_part);
      }
    }
  }

  *tail = (*tail + to_read) % PTY_BUFFER_SIZE;
  return to_read;
}

// PTY subsystem initialization

void pty_init(void) {
  static bool pty_initialized = false;
  if (pty_initialized)
    return;
  pty_initialized = true;

  spinlock_acquire(&pty_table_lock);
  if (!pty_table) {
    pty_table_capacity = PTY_DEFAULT_CAPACITY;
    pty_table = kmalloc(sizeof(pty_pair_t *) * pty_table_capacity);
    if (pty_table) {
      memset(pty_table, 0, sizeof(pty_pair_t *) * pty_table_capacity);
    } else {
      pty_table_capacity = 0;
    }
  }
  spinlock_release(&pty_table_lock);
}

// PTY allocation

int pty_alloc_pair(void) {
  pty_init();

  spinlock_acquire(&pty_table_lock);
  if (!pty_table && pty_table_capacity == 0) {
    pty_table_capacity = PTY_DEFAULT_CAPACITY;
    pty_table = kmalloc(sizeof(pty_pair_t *) * pty_table_capacity);
    if (!pty_table) {
      spinlock_release(&pty_table_lock);
      return -1;
    }
    memset(pty_table, 0, sizeof(pty_pair_t *) * pty_table_capacity);
  }

  int idx = -1;
  for (int i = 0; i < pty_table_capacity; i++) {
    int candidate = (pty_next_index + i) % pty_table_capacity;
    if (pty_table[candidate] == NULL) {
      idx = candidate;
      break;
    }
  }

  // Expand table dynamically if capacity exhausted
  if (idx == -1 && pty_table_capacity < PTY_MAX_PAIRS) {
    int new_cap = pty_table_capacity * 2;
    if (new_cap > PTY_MAX_PAIRS)
      new_cap = PTY_MAX_PAIRS;
    pty_pair_t **new_table = kmalloc(sizeof(pty_pair_t *) * new_cap);
    if (new_table) {
      memset(new_table, 0, sizeof(pty_pair_t *) * new_cap);
      memcpy(new_table, pty_table, sizeof(pty_pair_t *) * pty_table_capacity);
      idx = pty_table_capacity;
      kfree(pty_table);
      pty_table = new_table;
      pty_table_capacity = new_cap;
    }
  }

  if (idx == -1) {
    spinlock_release(&pty_table_lock);
    return -1; // ENOSPC
  }

  pty_pair_t *pty = kmalloc(sizeof(pty_pair_t));
  if (!pty) {
    spinlock_release(&pty_table_lock);
    return -1;
  }
  memset(pty, 0, sizeof(pty_pair_t));

  pty->master_waitq = kmalloc(sizeof(wait_queue_t));
  pty->slave_waitq = kmalloc(sizeof(wait_queue_t));
  pty->slave_write_waitq = kmalloc(sizeof(wait_queue_t));
  if (!pty->master_waitq || !pty->slave_waitq || !pty->slave_write_waitq) {
    if (pty->master_waitq) kfree(pty->master_waitq);
    if (pty->slave_waitq) kfree(pty->slave_waitq);
    if (pty->slave_write_waitq) kfree(pty->slave_write_waitq);
    kfree(pty);
    spinlock_release(&pty_table_lock);
    return -1;
  }

  wait_queue_init((wait_queue_t *)pty->master_waitq);
  wait_queue_init((wait_queue_t *)pty->slave_waitq);
  wait_queue_init((wait_queue_t *)pty->slave_write_waitq);
  spinlock_init(&pty->lock);

  pty->index = idx;
  pty->allocated = true;
  pty->master_open = true;
  pty->master_node = NULL;
  pty->slave_open_count = 0;
  pty->slave_ever_opened = false;
  pty->devpts_instance = NULL;
  pty->locked = false;
  pty->packet_mode = false;
  pty->pgid = 0;
  pty->shared_mmap_frame = NULL;

  // On-demand ring buffers start unallocated (NULL)
  pty->master_to_slave = NULL;
  pty->slave_to_master = NULL;
  pty->m2s_head = 0;
  pty->m2s_tail = 0;
  pty->m2s_newline_count = 0;
  pty->s2m_head = 0;
  pty->s2m_tail = 0;

  // Default terminal settings
  pty->termios.c_iflag = 0x00000100; // ICRNL
  pty->termios.c_oflag = 0x00000005; // OPOST | ONLCR
  pty->termios.c_cflag = 0;
  pty->termios.c_lflag = 0x0000000b; // ISIG | ICANON | ECHO
  pty->termios.c_line = 0;

  for (int j = 0; j < NCCS; j++)
    pty->termios.c_cc[j] = 0;
  pty->termios.c_cc[0] = 0x03; // VINTR (Ctrl-C)
  pty->termios.c_cc[1] = 0x1C; // VQUIT (Ctrl-\)
  pty->termios.c_cc[2] = 0x7F; // VERASE (Backspace)
  pty->termios.c_cc[3] = 0x15; // VKILL (Ctrl-U)
  pty->termios.c_cc[4] = 0x04; // VEOF (Ctrl-D)
  pty->termios.c_cc[VMIN] = 1; // block for input once ICANON is cleared
  pty->termios.c_cc[10] = 0x1A; // VSUSP (Ctrl-Z)

  pty->winsize.ws_row = 24;
  pty->winsize.ws_col = 80;
  pty->winsize.ws_xpixel = 80 * 8;
  pty->winsize.ws_ypixel = 24 * 16;

  pty_table[idx] = pty;
  pty_table_count++;
  pty_next_index = (idx + 1) % pty_table_capacity;

  spinlock_release(&pty_table_lock);

#if PTY_DEBUG_LOGGING
  kprintf("%s", ("[PTY] Allocated dynamic PTY pair "));
  kprintf("%llu", (unsigned long long)(idx));
  kprintf("%s", ("\n"));
#endif

  return idx;
}

pty_pair_t *pty_get_pair(int index) {
  if (index < 0)
    return NULL;
  spinlock_acquire(&pty_table_lock);
  if (index >= pty_table_capacity || !pty_table) {
    spinlock_release(&pty_table_lock);
    return NULL;
  }
  pty_pair_t *pty = pty_table[index];
  if (pty && !pty->allocated)
    pty = NULL;
  spinlock_release(&pty_table_lock);
  return pty;
}

int pty_get_table_capacity(void) {
  spinlock_acquire(&pty_table_lock);
  int cap = pty_table_capacity;
  spinlock_release(&pty_table_lock);
  return cap;
}

bool pty_is_instance_match(int index, void *devpts_instance) {
  bool match = false;
  spinlock_acquire(&pty_table_lock);
  if (index >= 0 && index < pty_table_capacity && pty_table && pty_table[index]) {
    if (pty_table[index]->allocated && pty_table[index]->devpts_instance == devpts_instance) {
      match = true;
    }
  }
  spinlock_release(&pty_table_lock);
  return match;
}

void pty_destroy_locked(pty_pair_t *pty) {
  int idx = pty->index;

  // Unlink from global table
  spinlock_acquire(&pty_table_lock);
  if (idx >= 0 && idx < pty_table_capacity && pty_table && pty_table[idx] == pty) {
    pty_table[idx] = NULL;
    pty_table_count--;
  }
  spinlock_release(&pty_table_lock);

  // Free on-demand ring buffers
  if (pty->master_to_slave) {
    kfree(pty->master_to_slave);
    pty->master_to_slave = NULL;
  }
  if (pty->slave_to_master) {
    kfree(pty->slave_to_master);
    pty->slave_to_master = NULL;
  }

  // Free shared mmap frame
  if (pty->shared_mmap_frame) {
    pmm_free_page(pty->shared_mmap_frame);
    pty->shared_mmap_frame = NULL;
  }

  // Free wait queues
  void *mwq = pty->master_waitq;
  void *swq = pty->slave_waitq;
  void *swwq = pty->slave_write_waitq;
  pty->master_waitq = NULL;
  pty->slave_waitq = NULL;
  pty->slave_write_waitq = NULL;

  if (mwq) kfree(mwq);
  if (swq) kfree(swq);
  if (swwq) kfree(swwq);

  spinlock_release(&pty->lock);
  kfree(pty);
}

size_t pty_shrink_unused_buffers(void) {
  size_t reclaimed_bytes = 0;
  spinlock_acquire(&pty_table_lock);
  if (!pty_table) {
    spinlock_release(&pty_table_lock);
    return 0;
  }

  for (int i = 0; i < pty_table_capacity; i++) {
    pty_pair_t *pty = pty_table[i];
    if (!pty || !pty->allocated)
      continue;

    if (spinlock_try_acquire(&pty->lock)) {
      if (pty->master_to_slave && ring_empty(pty->m2s_head, pty->m2s_tail)) {
        kfree(pty->master_to_slave);
        pty->master_to_slave = NULL;
        pty->m2s_head = 0;
        pty->m2s_tail = 0;
        pty->m2s_newline_count = 0;
        reclaimed_bytes += PTY_BUFFER_SIZE;
      }
      if (pty->slave_to_master && ring_empty(pty->s2m_head, pty->s2m_tail)) {
        kfree(pty->slave_to_master);
        pty->slave_to_master = NULL;
        pty->s2m_head = 0;
        pty->s2m_tail = 0;
        reclaimed_bytes += PTY_BUFFER_SIZE;
      }
      spinlock_release(&pty->lock);
    }
  }

  spinlock_release(&pty_table_lock);
  return reclaimed_bytes;
}

// Data availability checks

bool pty_master_can_read(pty_pair_t *pty) {
  if (!pty || !pty->slave_to_master)
    return false;
  return !ring_empty(pty->s2m_head, pty->s2m_tail);
}

bool pty_slave_can_read(pty_pair_t *pty) {
  if (!pty || !pty->master_to_slave)
    return false;
  if (ring_empty(pty->m2s_head, pty->m2s_tail)) {
    return false;
  }

  if (pty->termios.c_lflag & ICANON) {
    // In canonical mode, data is only available if there's a newline
    return pty->m2s_newline_count > 0;
  }

  return true;
}

// /dev/ptmx (master) VFS operations

uint32_t ptmx_read(struct vfs_node *node, uint32_t offset, uint32_t size,
                   uint8_t *buffer) {
  (void)offset;

  pty_pair_t *pty = (pty_pair_t *)node->device;
  if (!pty)
    return 0;

  spinlock_acquire(&pty->lock);
  // Master reads from slave→master buffer
  while (!pty->slave_to_master || ring_empty(pty->s2m_head, pty->s2m_tail)) {
    if (pty->slave_open_count == 0 && pty->slave_ever_opened) {
      spinlock_release(&pty->lock);
      return (uint32_t)-5; // EIO: Linux PTY master returns EIO once all slaves close
    }
    // Before the first slave open there is no hangup yet: fall through to
    // the blocking / EAGAIN path instead of returning EOF.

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

    // Wait for data from slave
    wait_queue_entry_t entry = {0};
    entry.thread = sched_get_current();
    entry.thread->state = THREAD_BLOCKED;
    wait_queue_add((wait_queue_t *)pty->master_waitq, &entry);

    // Last second check while BLOCKED
    if ((pty->slave_to_master && !ring_empty(pty->s2m_head, pty->s2m_tail)) ||
        (pty->slave_open_count == 0 && pty->slave_ever_opened)) {
      entry.thread->state = THREAD_RUNNING;
      spinlock_release(&pty->lock);
    } else {
      spinlock_release(&pty->lock);
      sched_yield();
    }

    spinlock_acquire(&pty->lock);
    wait_queue_remove((wait_queue_t *)pty->master_waitq, &entry);
    entry.thread->state = THREAD_RUNNING;
  }

  uint32_t read = 0;
  bool slave_blocked =
      ring_free(pty->s2m_head, pty->s2m_tail) < PTY_SLAVE_WRITE_ROOM;
  if (pty->slave_to_master) {
    if (pty->packet_mode && size > 0) {
      buffer[0] = 0; /* TIOCPKT_DATA */
      read = 1 + ring_read(pty->slave_to_master, pty->s2m_head,
                           &pty->s2m_tail, buffer + 1, size - 1);
    } else {
      read = ring_read(pty->slave_to_master, pty->s2m_head, &pty->s2m_tail,
                       buffer, size);
    }
  }

  // Wake up any writers waiting for buffer space
  if (read > 0 && pty->slave_write_waitq &&
      ((wait_queue_t *)pty->slave_write_waitq)->head != NULL) {
    wait_queue_wake_all(pty->slave_write_waitq);
  }
  if (slave_blocked &&
      ring_free(pty->s2m_head, pty->s2m_tail) >= PTY_SLAVE_WRITE_ROOM)
    pty_notify_slaves_locked(pty, EPOLLOUT | EPOLLWRNORM);
  /* The hang-up is reported once the last output has been read. */
  if (read > 0 && ring_empty(pty->s2m_head, pty->s2m_tail) &&
      pty->slave_open_count == 0 && pty->slave_ever_opened)
    pty_notify_master_locked(pty, EPOLLHUP);

  spinlock_release(&pty->lock);
  return read;
}

/* ISIG: the signal a typed character generates (VINTR, VQUIT, VSUSP), or 0.
 * A zero c_cc entry is _POSIX_VDISABLE and never matches. */
static int pty_isig_signal(const pty_pair_t *pty, uint8_t c) {
  if (!(pty->termios.c_lflag & ISIG) || !c || pty->pgid == 0)
    return 0;
  if (c == pty->termios.c_cc[0])
    return SIGINT;
  if (c == pty->termios.c_cc[1])
    return SIGQUIT;
  if (c == pty->termios.c_cc[10])
    return SIGTSTP;
  return 0;
}

uint32_t ptmx_write(struct vfs_node *node, uint32_t offset, uint32_t size,
                    uint8_t *buffer) {
  (void)offset;

  pty_pair_t *pty = (pty_pair_t *)node->device;
  if (!pty)
    return (uint32_t)-9; // EBADF

#if PTY_DEBUG_LOGGING
  kprintf("%s", ("[PTY] ptmx_write: size="));
  kprintf("%llu", (unsigned long long)(size));
  kprintf("%s", (" first_byte="));
  kprintf("0x%016llX", (unsigned long long)(buffer[0]));
  kprintf("%s", ("\n"));
#endif

  bool wake_slave = false;
  bool wake_master = false;
  uint32_t written = 0;

  spinlock_acquire(&pty->lock);
#if PTY_DEBUG_LOGGING
  kprintf("%s", ("[PTY] ptmx_write: slave_open_count="));
  kprintf("%llu", (unsigned long long)(pty->slave_open_count));
  kprintf("%s", (" ICANON="));
  kprintf("%llu", (unsigned long long)(pty->termios.c_lflag & ICANON ? 1 : 0));
  kprintf("%s", (" ECHO="));
  kprintf("%llu", (unsigned long long)(pty->termios.c_lflag & ECHO ? 1 : 0));
  kprintf("%s", ("\n"));
#endif

  if (pty->slave_open_count == 0 && pty->slave_ever_opened) {
    spinlock_release(&pty->lock);
#if PTY_DEBUG_LOGGING
    kprintf("%s", ("[PTY] ptmx_write: slave hung up, returning EIO\n"));
#endif
    return (uint32_t)-5; // EIO: slave side closed after being opened
  }
  // No slave yet (child hasn't opened /dev/pts/N): buffer the data for the
  // slave instead of dropping it with a zero return.

  // Fast path for raw mode (no input/output processing, no echo)
  // Even in raw mode we must still check ISIG control characters.
  if (!(pty->termios.c_lflag & (ICANON | ECHO)) &&
      !(pty->termios.c_iflag & ICRNL)) {
    if (pty->termios.c_lflag & ISIG) {
      // Scan for signal characters before bulk-writing
      for (uint32_t i = 0; i < size; i++) {
        int sig = pty_isig_signal(pty, buffer[i]);
        if (sig) {
          uint32_t pgid = pty->pgid;
          spinlock_release(&pty->lock);
          extern void signal_send_pgid(uint32_t pgid, int sig);
          signal_send_pgid(pgid, sig);
          return (uint32_t)size; // consumed
        }
      }
    }
    if (!pty_ensure_m2s_buffer(pty)) {
      spinlock_release(&pty->lock);
      return 0;
    }
    written = ring_write(pty->master_to_slave, &pty->m2s_head, pty->m2s_tail,
                         buffer, size);
    if (written > 0) {
      wake_slave = true;
      pty_notify_slaves_locked(pty, EPOLLIN | EPOLLRDNORM);
    }
    spinlock_release(&pty->lock);
  } else {
    int signal = 0;
    uint32_t signal_pgid = 0;
    bool was_full = ring_full(pty->m2s_head, pty->m2s_tail);
    for (uint32_t i = 0; i < size; i++) {
      uint8_t c = buffer[i];

      // Input processing: ICRNL (map \r to \n)
      if (c == '\r' && (pty->termios.c_iflag & ICRNL)) {
        c = '\n';
      }

      // ISIG: check for signal-generating characters (VINTR, VQUIT, VSUSP)
      int isig = pty_isig_signal(pty, c);
      if (isig) {
        uint32_t pgid = pty->pgid;
#if PTY_DEBUG_LOGGING
        kprintf("%s", ("[PTY] ISIG: sending signal "));
        kprintf("%llu", (unsigned long long)((uint64_t)isig));
        kprintf("%s", (" to pgid="));
        kprintf("%llu", (unsigned long long)(pgid));
        kprintf("%s", ("\n"));
#endif
        /* Consumed up to and including this char. Input before it still has
         * to wake the slave, so leave through the common path. */
        signal = isig;
        signal_pgid = pgid;
        written = i + 1;
        break;
      }

      // Support for canonical mode backspace (VERASE)
      if ((pty->termios.c_lflag & ICANON) && c == pty->termios.c_cc[2]) {
        if (pty->master_to_slave && !ring_empty(pty->m2s_head, pty->m2s_tail)) {
          uint32_t prev =
              (pty->m2s_head + PTY_BUFFER_SIZE - 1) % PTY_BUFFER_SIZE;
          if (pty->master_to_slave[prev] != '\n') {
            pty->m2s_head = prev;
            written++;
            if (pty->termios.c_lflag & ECHO) {
              if (pty_ensure_s2m_buffer(pty)) {
                uint8_t bs[] = "\b \b";
                ring_write(pty->slave_to_master, &pty->s2m_head, pty->s2m_tail,
                           bs, 3);
                wake_master = true;
              }
            }
          }
        }
        continue;
      }

      if (!pty_ensure_m2s_buffer(pty))
        break;

      uint32_t n = ring_write(pty->master_to_slave, &pty->m2s_head,
                              pty->m2s_tail, &c, 1);
      if (n > 0) {
        written++;
        wake_slave = true;

        if (c == '\n') {
          pty->m2s_newline_count++;
        }

        if (pty->termios.c_lflag & ECHO) {
          if (pty_ensure_s2m_buffer(pty)) {
            if (c == '\n' && (pty->termios.c_oflag & ONLCR)) {
              uint8_t cr = '\r';
              ring_write(pty->slave_to_master, &pty->s2m_head, pty->s2m_tail, &cr,
                         1);
            }
#if PTY_DEBUG_LOGGING
            kprintf("%s", ("[PTY] ptmx_write: echoing char "));
            kprintf("0x%016llX", (unsigned long long)(c));
            kprintf("%s", (" to s2m buffer\n"));
#endif
            ring_write(pty->slave_to_master, &pty->s2m_head, pty->s2m_tail, &c,
                       1);
            wake_master = true;
          }
        }
      } else {
        break;
      }
    }
    if (wake_slave)
      pty_notify_slaves_locked(pty, EPOLLIN | EPOLLRDNORM);
    if (wake_master)
      pty_notify_master_locked(pty, EPOLLIN | EPOLLRDNORM);
    /* Erasing a character can make room again. */
    if (was_full && !ring_full(pty->m2s_head, pty->m2s_tail))
      pty_notify_master_locked(pty, EPOLLOUT | EPOLLWRNORM);
    spinlock_release(&pty->lock);
    if (signal) {
      extern void signal_send_pgid(uint32_t pgid, int sig);
      signal_send_pgid(signal_pgid, signal);
    }
  }

  if (wake_slave && pty->slave_waitq &&
      ((wait_queue_t *)pty->slave_waitq)->head != NULL) {
#if PTY_DEBUG_LOGGING
    kprintf("%s", ("[PTY] ptmx_write: waking slave waitq\n"));
#endif
    wait_queue_wake_all((wait_queue_t *)pty->slave_waitq);
  }
  if (wake_master && pty->master_waitq &&
      ((wait_queue_t *)pty->master_waitq)->head != NULL) {
#if PTY_DEBUG_LOGGING
    kprintf("%s", ("[PTY] ptmx_write: waking master waitq\n"));
#endif
    wait_queue_wake_all((wait_queue_t *)pty->master_waitq);
  }

#if PTY_DEBUG_LOGGING
  kprintf("%s", ("[PTY] ptmx_write: written="));
  kprintf("%llu", (unsigned long long)(written));
  kprintf("%s", (" m2s_newline_count="));
  kprintf("%llu", (unsigned long long)(pty->m2s_newline_count));
  kprintf("%s", ("\n"));
#endif

  return written;
}
