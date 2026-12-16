// PTY (Pseudoterminal) Driver
// Implements POSIX-style PTY multiplexor (/dev/ptmx) and slave devices
// (/dev/pts/N) for terminal emulators and shell support.

#include "pty.h"
#include "../console/klog.h"
#include "../fb/framebuffer.h"
#include <ascension/fs/vfs.h>
#include "../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/jobctl.h>
#include <ascension/sched/pid_namespace.h>
#include <ascension/sched/wait.h>
#include <ascension/socket/epoll.h>
#include <ascension/syscalls/syscall.h>
#include "arch/uaccess.h"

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
  pty->master_to_slave = kmalloc(PTY_BUFFER_SIZE);
  if (!pty->master_to_slave)
    return false;
  pty->m2s_head = 0;
  pty->m2s_tail = 0;
  pty->m2s_newline_count = 0;
  return true;
}

static inline bool pty_ensure_s2m_buffer(pty_pair_t *pty) {
  if (pty->slave_to_master)
    return true;
  pty->slave_to_master = kmalloc(PTY_BUFFER_SIZE);
  if (!pty->slave_to_master)
    return false;
  pty->s2m_head = 0;
  pty->s2m_tail = 0;
  return true;
}

// Ring buffer helpers

static inline uint32_t ring_used(uint32_t head, uint32_t tail) {
  return (head >= tail) ? (head - tail) : (PTY_BUFFER_SIZE - tail + head);
}

static inline uint32_t ring_free(uint32_t head, uint32_t tail) {
  return PTY_BUFFER_SIZE - ring_used(head, tail) - 1;
}

static inline bool ring_empty(uint32_t head, uint32_t tail) {
  return head == tail;
}

// Write to ring buffer, returns bytes written
static inline bool ring_full(uint32_t head, uint32_t tail) {
  return ((head + 1) % PTY_BUFFER_SIZE) == tail;
}

static uint32_t ring_write(uint8_t *buffer, uint32_t *head, uint32_t tail,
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
static uint32_t ring_read(uint8_t *buffer, uint32_t head, uint32_t *tail,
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

static void pty_destroy_locked(pty_pair_t *pty) {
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
      return 0; // EOF: slaves opened then all closed (hangup)
    }
    // Before the first slave open there is no hangup yet: fall through to
    // the blocking / EAGAIN path instead of returning EOF.

    struct thread *current = sched_get_current();
    bool is_nonblock = (node->flags & FS_NONBLOCK) != 0;
    if (!is_nonblock && current) {
      for (uint32_t fd = 0; fd < current->fd_capacity; fd++) {
        if (current->fds[fd] == node && (current->fd_flags[fd] & 0x800)) {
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
    if (written > 0)
      wake_slave = true;
    spinlock_release(&pty->lock);
  } else {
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
        spinlock_release(&pty->lock);
#if PTY_DEBUG_LOGGING
        kprintf("%s", ("[PTY] ISIG: sending signal "));
        kprintf("%llu", (unsigned long long)((uint64_t)isig));
        kprintf("%s", (" to pgid="));
        kprintf("%llu", (unsigned long long)(pgid));
        kprintf("%s", ("\n"));
#endif
        extern void signal_send_pgid(uint32_t pgid, int sig);
        signal_send_pgid(pgid, isig);
        return (uint32_t)(i + 1); // consumed up to and including this char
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
    spinlock_release(&pty->lock);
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

/* TIOCINQ/FIONREAD: how many bytes a read() would return.  kpty asks this on
 * every read notification and skips the read entirely if the ioctl fails, which
 * is how a Konsole tab ends up showing nothing while bash is alive and running
 * commands.  A canonical slave only ever yields whole lines, and packet mode
 * costs the master one status byte per read.  Caller holds pty->lock. */
static uint32_t pty_bytes_pending(pty_pair_t *pty, bool to_master) {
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
static int pty_get_termios(pty_pair_t *pty, uint32_t request, uint64_t arg) {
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

static int pty_set_termios(pty_pair_t *pty, uint32_t request, uint64_t arg) {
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

    struct thread *current = sched_get_current();
    bool is_nonblock = (node->flags & FS_NONBLOCK) != 0;
    if (!is_nonblock && current) {
      for (uint32_t fd = 0; fd < current->fd_capacity; fd++) {
        if (current->fds[fd] == node && (current->fd_flags[fd] & 0x800)) {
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
#if PTY_DEBUG_LOGGING
    kprintf("%s", ("[PTY] slave_read: woke up\n"));
#endif
  }

  uint32_t read = 0;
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

    // Check if there's space in the buffer
    uint32_t free_space = ring_free(pty->s2m_head, pty->s2m_tail);

    if (free_space == 0) {
      struct thread *current = sched_get_current();
      bool is_nonblock = (node->flags & FS_NONBLOCK) != 0;
      if (!is_nonblock && current) {
        for (uint32_t fd = 0; fd < current->fd_capacity; fd++) {
          if (current->fds[fd] == node && (current->fd_flags[fd] & 0x800)) {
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
      if (ring_free(pty->s2m_head, pty->s2m_tail) > 0 || !pty->master_open) {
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
      if (free_space == 0) {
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

    spinlock_release(&pty->lock);

    // Wake ordinary readers and epoll watchers if we wrote something.
    if (total_written > 0 && pty->master_node)
      epoll_notify_event(pty->master_node, EPOLLIN);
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
    // Slave is ready to write if slave->master buffer is not full
    if (!ring_full(pty->s2m_head, pty->s2m_tail)) {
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

  spinlock_acquire(&pty->lock);
  // vfs_open() is also used for dup() and inherited descriptors, while the
  // VFS close hook runs only when this node's final reference is released.
  // Remember how many slave references this particular node contributed so
  // the final close can remove all of them from the pair-wide count.
  node->impl++;
  pty->slave_open_count++;
  pty->slave_ever_opened = true;
  spinlock_release(&pty->lock);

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
