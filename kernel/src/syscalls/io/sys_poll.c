// Poll/Select Syscalls: poll, ppoll, select, pselect6
#include "../../apic/lapic_timer.h"
#include "../../include/arch/uaccess.h"
#include "../../console/klog.h"
#include <ascension/fs/vfs.h>
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include <ascension/syscalls/sys_io_shared.h>
#include <ascension/syscalls/syscall.h>
#include <stdint.h>

/* Safety-net rescan for a blocking poll(): wait queues drive normal wakeups,
 * this only bounds how long a producer that never signals one can go
 * unnoticed.  Was 10 ticks, i.e. a full re-scan of every fd roughly every
 * 10 ms (~100/s) for every blocked poll(). */
#define POLL_SAFETY_NET_MS 1000

struct pollfd {
  int fd;
  short events;
  short revents;
};

/* Larger sets use the heap. Also bounds how long files->lock, which masks
 * interrupts, is held at a time. */
#define POLL_STACK_FDS 64

/* Caller holds files->lock, or the table is not shared. */
static inline vfs_node_t *poll_fd_node(struct fd_table *files, int fd) {
  if (!files || fd < 0 || (uint64_t)fd >= files->capacity)
    return NULL;
  vfs_node_t *node = files->fds[fd];
  return fd_is_valid_node(node) ? node : NULL;
}

/* Resolve the set once for all passes of a poll. Another thread can close a
 * descriptor of a shared table at any time, so those nodes are referenced. */
static void poll_get_nodes(struct fd_table *files, bool shared,
                           const struct pollfd *fds, vfs_node_t **nodes,
                           uint64_t nfds) {
  for (uint64_t i = 0; i < nfds;) {
    uint64_t end = nfds - i > POLL_STACK_FDS ? i + POLL_STACK_FDS : nfds;
    if (shared)
      spinlock_acquire(&files->lock);
    for (; i < end; i++) {
      nodes[i] = poll_fd_node(files, fds[i].fd);
      if (shared && nodes[i])
        vfs_node_ref(nodes[i]);
    }
    if (shared)
      spinlock_release(&files->lock);
  }
}

static void poll_put_nodes(bool shared, vfs_node_t **nodes, uint64_t nfds) {
  if (!shared)
    return;
  for (uint64_t i = 0; i < nfds; i++)
    if (nodes[i])
      vfs_close(nodes[i]);
}

/* Follow descriptors closed or replaced during a sleep. Keeping the old
 * reference would delay the last close until the poll returns. */
static void poll_refresh_nodes(struct fd_table *files, bool shared,
                               const struct pollfd *fds, vfs_node_t **nodes,
                               uint64_t nfds) {
  if (!shared)
    return;
  bool changed = false;
  for (uint64_t i = 0; i < nfds && !changed;) {
    uint64_t end = nfds - i > POLL_STACK_FDS ? i + POLL_STACK_FDS : nfds;
    spinlock_acquire(&files->lock);
    for (; i < end && !changed; i++)
      changed = poll_fd_node(files, fds[i].fd) != nodes[i];
    spinlock_release(&files->lock);
  }
  if (changed) {
    poll_put_nodes(shared, nodes, nfds);
    poll_get_nodes(files, shared, fds, nodes, nfds);
  }
}

/* Check all fds for readiness, return count of ready fds. */
static int poll_check_fds(struct pollfd *fds, vfs_node_t **nodes,
                          uint64_t nfds) {
  int ready = 0;
  for (uint64_t i = 0; i < nfds; i++) {
    fds[i].revents = 0;
    if (fds[i].fd < 0)
      continue;
    if (!nodes[i]) {
      fds[i].revents = POLLNVAL;
      ready++;
      continue;
    }
    int ret = vfs_poll(nodes[i], fds[i].events);
    /* poll handlers may describe every currently ready direction. Only
     * ERR/HUP/NVAL bypass the caller's interest mask. */
    if (ret > 0)
      ret &= (unsigned short)fds[i].events | POLLERR | POLLHUP | POLLNVAL;
    if (ret < 0) {
      fds[i].revents = POLLNVAL;
      ready++;
    } else if (ret > 0) {
      fds[i].revents = (short)ret;
      ready++;
    }
  }
  return ready;
}

/* Copy a path into a /proc snapshot slot, truncated to fit. Runs for up to
 * eight names on every poll, so it goes a word at a time. */
static inline void poll_copy_path(char dst[48], const char *src) {
  const uint64_t ones = 0x0101010101010101ULL;
  for (uint64_t j = 0; j < 48; j += 8) {
    const char *p = src + j;
    uint64_t w = 0;
    /* The word may reach past the string's allocation, but must not reach
     * into the next page, which may be unmapped. */
    if (((uint64_t)p & 4095) <= 4096 - 8)
      __builtin_memcpy(&w, p, 8);
    else
      for (uint64_t k = 0; k < 8 && p[k]; k++)
        w |= (uint64_t)(uint8_t)p[k] << (k * 8);
    if (j == 40)
      w &= ~0ULL >> 8; /* always terminated */
    /* The lowest set bit marks the first NUL. Bytes after it are not ours
     * to expose. */
    uint64_t nul = (w - ones) & ~w & (ones << 7);
    if (nul)
      w &= nul ^ (nul - 1);
    __builtin_memcpy(dst + j, &w, 8);
    if (nul)
      break;
  }
}

static uint64_t do_poll_wait(struct pollfd *fds, uint64_t nfds,
                             uint64_t timeout_ms);

/* Every poll/ppoll/select wait goes through here, so its real sleep time, the
 * requested timeout and the fd that ended it land in the caller's poll_hist
 * (/proc/PID/task/TID/pollhist). */
static uint64_t do_poll(struct pollfd *fds, uint64_t nfds, uint64_t timeout_ms) {
  uint64_t start_ns = lapic_timer_get_ns();
  uint64_t result = do_poll_wait(fds, nfds, timeout_ms);
  struct thread *t = sched_get_current();
  if (t) {
    uint64_t end_ns = lapic_timer_get_ns();
    int16_t wake_fd = -1;
    for (uint64_t i = 0; fds && i < nfds; i++)
      if (fds[i].fd >= 0 && fds[i].revents) {
        wake_fd = (int16_t)fds[i].fd;
        break;
      }
    uint64_t slept = (end_ns - start_ns) / 1000ULL;
    uint32_t slot = t->poll_hist_next % THREAD_POLL_HIST;
    t->poll_hist[slot].end_us = end_ns / 1000ULL;
    t->poll_hist[slot].slept_us = slept > 0xFFFFFFFFULL ? 0xFFFFFFFFU : (uint32_t)slept;
    t->poll_hist[slot].timeout_ms =
        timeout_ms == (uint64_t)-1 ? -1
        : timeout_ms > 0x7FFFFFFFULL ? 0x7FFFFFFF : (int32_t)timeout_ms;
    t->poll_hist[slot].result = (int16_t)(int64_t)result;
    t->poll_hist[slot].wake_fd = wake_fd;
    __atomic_store_n(&t->poll_hist_next, t->poll_hist_next + 1, __ATOMIC_RELAXED);
  }
  return result;
}

static uint64_t do_poll_wait(struct pollfd *fds, uint64_t nfds,
                             uint64_t timeout_ms) {
  struct thread *t = sched_get_current();
  if (!t)
    return (uint64_t)-1;

  /* Snapshot the polled set for /proc/PID/syscall spin diagnosis. Runs in
   * the target's own context, so fd tables can be read directly. */
  {
    uint64_t n = nfds < 8 ? nfds : 8;
    for (uint64_t i = 0; i < 8; i++) {
      if (i < n && fds) {
        int fd = fds[i].fd;
        t->last_poll_fds[i] = fd;
        t->last_poll_events[i] = fds[i].events;
        const char *p = "?";
        if (FD_IN_RANGE(t, fd)) {
          if (t->files->fd_paths && t->files->fd_paths[fd] && t->files->fd_paths[fd]->value[0])
            p = t->files->fd_paths[fd]->value;
          else if (t->files->fds && fd_is_valid_node(t->files->fds[fd]))
            p = t->files->fds[fd]->name;
        }
        poll_copy_path(t->last_poll_paths[i], p);
      } else {
        t->last_poll_fds[i] = -1;
        t->last_poll_events[i] = 0;
        t->last_poll_paths[i][0] = '\0';
      }
    }
  }

  wait_queue_entry_t stack_entries[POLL_STACK_FDS];
  vfs_node_t *stack_nodes[POLL_STACK_FDS];
  wait_queue_entry_t *wq_entries = stack_entries;
  vfs_node_t **nodes = stack_nodes;
  if (nfds > POLL_STACK_FDS) {
    wq_entries = kmalloc_fallback(nfds * (sizeof(*wq_entries) + sizeof(*nodes)));
    if (!wq_entries)
      return (uint64_t)-12; // -ENOMEM
    nodes = (vfs_node_t **)(wq_entries + nfds);
  }

  struct fd_table *files = t->files;
  bool shared =
      files && __atomic_load_n(&files->ref_count, __ATOMIC_ACQUIRE) > 1;
  poll_get_nodes(files, shared, fds, nodes, nfds);

  /* Fast path: check immediately. */
  int ready = poll_check_fds(fds, nodes, nfds);
  if (ready > 0 || timeout_ms == 0)
    goto out;

  /* Slow path: block on wait queues while honoring the timeout. */
  uint64_t deadline = (timeout_ms != (uint64_t)-1)
                          ? lapic_timer_get_ticks() + timeout_ms
                          : (uint64_t)-1;

  while (ready == 0) {
    if (thread_has_pending_signal(t)) {
      ready = -4; // -EINTR
      break;
    }

    if (deadline != (uint64_t)-1 && lapic_timer_get_ticks() >= deadline)
      break;

    /* Keep IRQs masked across THREAD_BLOCKED, wait-queue registration, and
     * the post-registration readiness check so a timer tick cannot preempt
     * the thread while THREAD_BLOCKED is already set. */
    hal_irq_state_t irq_flags = hal_irq_save();
    if (sched_thread_killed(t)) {
      hal_irq_restore(irq_flags);
      ready = -4; // -EINTR
      break;
    }
    uint64_t safety_at = lapic_timer_get_ticks() + POLL_SAFETY_NET_MS;
    t->wakeup_ticks = deadline < safety_at ? deadline : safety_at;
    t->state = THREAD_BLOCKED;
    size_t wq_count = 0;
    for (uint64_t i = 0; i < nfds; i++) {
      if (!nodes[i] || !nodes[i]->wait_queue)
        continue;
      wq_entries[wq_count++].wq = (wait_queue_t *)nodes[i]->wait_queue;
    }
    wait_queue_add_batch(t, wq_entries, wq_count);

    ready = poll_check_fds(fds, nodes, nfds);
    bool sig_pending = (ready == 0) &&
                       (thread_has_pending_signal(t) || sched_thread_killed(t));
    if (ready > 0 || sig_pending) {
      if (!sched_thread_killed(t))
        t->state = THREAD_RUNNING;
      t->wakeup_ticks = 0;
      hal_irq_restore(irq_flags);
      wait_queue_remove_batch(t, wq_entries, wq_count);
      if (sig_pending && ready == 0)
        ready = -4; // -EINTR
      break;
    }

    hal_irq_restore(irq_flags);

    sched_yield();

    if (!sched_thread_killed(t))
      t->state = THREAD_RUNNING;
    t->wakeup_ticks = 0;

    wait_queue_remove_batch(t, wq_entries, wq_count);

    if (thread_has_pending_signal(t) || sched_thread_killed(t)) {
      ready = -4; // -EINTR
      break;
    }

    poll_refresh_nodes(files, shared, fds, nodes, nfds);
    ready = poll_check_fds(fds, nodes, nfds);
  }

out:
  poll_put_nodes(shared, nodes, nfds);
  if (wq_entries != stack_entries)
    kfree(wq_entries);

  return (uint64_t)ready;
}

static uint64_t sys_poll(uint64_t fds_ptr, uint64_t nfds, uint64_t timeout_ms,
                         uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;

  /* Snapshot userspace once. VMA bookkeeping is not a substitute for a
   * fault-safe access check, and user fds may change while poll sleeps. */
  if (nfds > MAX_FDS)
    return (uint64_t)-22;
  if (nfds == 0)
    return do_poll(NULL, 0, timeout_ms);
  size_t bytes = (size_t)nfds * sizeof(struct pollfd);
  if (!is_user_range((void *)fds_ptr, bytes))
    return (uint64_t)-14;
  struct pollfd stack_fds[16];
  struct pollfd *fds = nfds <= 16 ? stack_fds : kmalloc_fallback(bytes);
  if (!fds)
    return (uint64_t)-12;
  if (copy_from_user(fds, (void *)fds_ptr, bytes)) {
    if (fds != stack_fds) kfree(fds);
    return (uint64_t)-14;
  }
  uint64_t result = do_poll(fds, nfds, timeout_ms);
  if ((int64_t)result >= 0) {
    for (size_t i = 0; i < nfds; i++) {
      void *out = (void *)(fds_ptr + i * sizeof(struct pollfd) +
                          __builtin_offsetof(struct pollfd, revents));
      if (copy_to_user(out, &fds[i].revents, sizeof(fds[i].revents))) {
        result = (uint64_t)-14;
        break;
      }
    }
  }
  if (fds != stack_fds) kfree(fds);
  return result;
}

static uint64_t sys_ppoll(uint64_t fds_ptr, uint64_t nfds, uint64_t timeout_ptr,
                          uint64_t sigmask, uint64_t sigsetsize, uint64_t a5) {
  (void)a5;

  uint64_t timeout_ms = (uint64_t)-1;
  int64_t seconds = -1, nanoseconds = 0;
  if (timeout_ptr) {
    struct { int64_t tv_sec, tv_nsec; } ts;
    struct { int32_t tv_sec, tv_nsec; } ts32;
    struct thread *caller = sched_get_current();
    bool compat32 = caller && caller->seccomp_compat_dispatch &&
                    caller->mm && caller->mm->compat32;
    if (compat32) {
      if (!is_user_range((void *)timeout_ptr, sizeof(ts32)) ||
          copy_from_user(&ts32, (void *)timeout_ptr, sizeof(ts32)))
        return (uint64_t)-14;
      ts.tv_sec = ts32.tv_sec;
      ts.tv_nsec = ts32.tv_nsec;
    } else if (!is_user_range((void *)timeout_ptr, sizeof(ts)) ||
               copy_from_user(&ts, (void *)timeout_ptr, sizeof(ts))) {
      return (uint64_t)-14;
    }
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000)
      return (uint64_t)-22;
    seconds = ts.tv_sec;
    nanoseconds = ts.tv_nsec;
    /* Round up sub-millisecond waits and saturate long valid timeouts. */
    uint64_t fraction = ((uint64_t)nanoseconds + 999999) / 1000000;
    const uint64_t max_ms = (uint64_t)INT64_MAX;
    timeout_ms = (uint64_t)seconds > (max_ms - fraction) / 1000
                   ? max_ms : (uint64_t)seconds * 1000 + fraction;
  }

  struct thread *t = sched_get_current();
  if (t) {
    t->last_poll_sec = seconds;
    t->last_poll_nsec = nanoseconds;
    t->last_poll_nfds = nfds;
  }
  bool swapped = false;
  if (sigmask) {
    if (sigsetsize != 8)
      return (uint64_t)-22;
    uint64_t new_mask;
    if (!is_user_range((void *)sigmask, sizeof(new_mask)) ||
        copy_from_user(&new_mask, (void *)sigmask, sizeof(new_mask)))
      return (uint64_t)-14;
    new_mask &= ~((1ULL << (9 - 1)) | (1ULL << (19 - 1)));
    if (t) {
      t->saved_signal_mask = t->signal_mask;
      t->has_saved_signal_mask = true;
      t->signal_mask = new_mask;
      swapped = true;
    }
  }
  uint64_t ret = sys_poll(fds_ptr, nfds, timeout_ms, 0, 0, 0);
  if (swapped && (int64_t)ret != -4) {
    t->signal_mask = t->saved_signal_mask;
    t->has_saved_signal_mask = false;
  }
  return ret;
}

static uint64_t do_pselect6(uint64_t nfds, uint64_t readfds, uint64_t writefds,
                            uint64_t exceptfds, uint64_t timeout_ms) {
  size_t set_size = (nfds + 7) / 8;
  /* select(0, NULL, NULL, NULL, &tv) is the classic precise sleep: Wine's
   * non-alertable NtDelayExecution uses it for Sleep(). Returning at once made
   * every Sleep() a no-op, so Dark Souls' speed-hack detector saw time run
   * wrong and planted its tamper crash. Sleep like poll() with no fds. */
  if (nfds == 0)
    return do_poll(NULL, 0, timeout_ms);
  if (nfds > MAX_FDS)
    nfds = MAX_FDS;
  struct pollfd stack_pfds[16];
  struct pollfd *pfds = nfds <= 16 ? stack_pfds : kmalloc_fallback(nfds * sizeof(*pfds));
  if (!pfds)
    return (uint64_t)-12; // ENOMEM
  uint64_t p_count = 0;
  for (int fd = 0; fd < (int)nfds && p_count < MAX_FDS; fd++) {
    short events = 0;
    if (readfds && (((uint64_t *)readfds)[fd / 64] & (1ULL << (fd % 64))))
      events |= 0x0001;
    if (writefds && (((uint64_t *)writefds)[fd / 64] & (1ULL << (fd % 64))))
      events |= 0x0004;
    if (events) {
      pfds[p_count].fd = fd;
      pfds[p_count].events = events;
      pfds[p_count].revents = 0;
      p_count++;
    }
  }

  if (p_count == 0) {
    /* No fds selected: a pure timed sleep. A single yield ended early on any
     * unrelated wakeup and an infinite timeout never blocked; do_poll() loops
     * to the real deadline and returns -EINTR on a signal, like Linux. */
    uint64_t slept = do_poll(NULL, 0, timeout_ms);
    if ((int64_t)slept < 0) {
      if (pfds != stack_pfds) kfree(pfds);
      return slept;
    }
    if (readfds)
      memset((void *)readfds, 0, set_size);
    if (writefds)
      memset((void *)writefds, 0, set_size);
    if (exceptfds)
      memset((void *)exceptfds, 0, set_size);
    if (pfds != stack_pfds) kfree(pfds);
    return 0;
  }

  uint64_t ready = do_poll(pfds, p_count, timeout_ms);
  if ((int64_t)ready < 0) {
    if (pfds != stack_pfds) kfree(pfds);
    return ready;
  }

  for (uint64_t i = 0; i < p_count; i++) {
    if (pfds[i].revents & POLLNVAL) {
      if (pfds != stack_pfds) kfree(pfds);
      return (uint64_t)-9; // EBADF: a selected descriptor is not open
    }
  }

  if (readfds)
    memset((void *)readfds, 0, set_size);
  if (writefds)
    memset((void *)writefds, 0, set_size);
  if (exceptfds)
    memset((void *)exceptfds, 0, set_size);

  uint64_t res_count = 0;
  for (uint64_t i = 0; i < p_count; i++) {
    if (pfds[i].revents == 0)
      continue;
    int fd = pfds[i].fd;
    /* Report only what the caller asked for: a count without a bit makes
     * programs loop. Errors and hang-ups wake both directions. */
    if ((pfds[i].events & POLLIN) && readfds &&
        (pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) {
      ((uint64_t *)readfds)[fd / 64] |= (1ULL << (fd % 64));
      res_count++;
    }
    if ((pfds[i].events & POLLOUT) && writefds &&
        (pfds[i].revents & (POLLOUT | POLLHUP | POLLERR))) {
      ((uint64_t *)writefds)[fd / 64] |= (1ULL << (fd % 64));
      res_count++;
    }
  }
  if (pfds != stack_pfds) kfree(pfds);
  return res_count;
}

static uint64_t sys_pselect6(uint64_t nfds, uint64_t readfds, uint64_t writefds,
                             uint64_t exceptfds, uint64_t timeout,
                             uint64_t sigmask) {
  if (nfds > 1024) return (uint64_t)-22;
  struct thread *t = sched_get_current();
  bool compat = t && t->seccomp_compat_dispatch;
  size_t word = compat ? 4 : 8;
  size_t bytes = ((nfds + word * 8 - 1) / (word * 8)) * word;
  uint64_t sets[3][16] = {{0}};
  uint64_t ptrs[3] = {readfds, writefds, exceptfds};
  for (int i=0; i<3; i++)
    if (ptrs[i] && copy_from_user(sets[i], (void *)ptrs[i], bytes)) return (uint64_t)-14;
  uint64_t timeout_ms = (uint64_t)-1;
  if (timeout) {
    int64_t sec, ns;
    if (compat) {
      int32_t ts[2];
      if (copy_from_user(ts, (void *)timeout, sizeof(ts))) return (uint64_t)-14;
      sec=ts[0]; ns=ts[1];
    } else {
      int64_t ts[2];
      if (copy_from_user(ts, (void *)timeout, sizeof(ts))) return (uint64_t)-14;
      sec=ts[0]; ns=ts[1];
    }
    if (sec<0 || ns<0 || ns>=1000000000) return (uint64_t)-22;
    timeout_ms = sec > INT64_MAX/1000 ? INT64_MAX : (uint64_t)sec*1000+(ns+999999)/1000000;
  }
  bool swapped=false;
  if (sigmask) {
    uint64_t maskptr, len;
    if (compat) {
      uint32_t pair[2];
      if (copy_from_user(pair, (void *)sigmask, sizeof(pair))) return (uint64_t)-14;
      maskptr=pair[0]; len=pair[1];
    } else {
      uint64_t pair[2];
      if (copy_from_user(pair, (void *)sigmask, sizeof(pair))) return (uint64_t)-14;
      maskptr=pair[0]; len=pair[1];
    }
    if (maskptr) {
      uint64_t mask;
      if (len!=8) return (uint64_t)-22;
      if (copy_from_user(&mask, (void *)maskptr, 8)) return (uint64_t)-14;
      if (t) {
        t->saved_signal_mask = t->signal_mask;
        t->has_saved_signal_mask = true;
        t->signal_mask = mask & ~((1ULL<<8)|(1ULL<<18));
        swapped = true;
      }
    }
  }
  uint64_t ret=do_pselect6(nfds, readfds ? (uint64_t)sets[0] : 0,
      writefds ? (uint64_t)sets[1] : 0, exceptfds ? (uint64_t)sets[2] : 0, timeout_ms);
  if (swapped && (int64_t)ret != -4) {
    t->signal_mask = t->saved_signal_mask;
    t->has_saved_signal_mask = false;
  }
  if ((int64_t)ret>=0)
    for (int i=0; i<3; i++)
      if (ptrs[i] && copy_to_user((void *)ptrs[i], sets[i], bytes)) return (uint64_t)-14;
  return ret;
}

static uint64_t sys_select(uint64_t nfds, uint64_t readfds, uint64_t writefds,
                           uint64_t exceptfds, uint64_t timeout, uint64_t a5) {
  (void)a5;
  if (nfds > 1024)
    return (uint64_t)-22;

  size_t bytes = ((nfds + 63) / 64) * sizeof(uint64_t);
  uint64_t sets[3][16] = {{0}};
  uint64_t ptrs[3] = {readfds, writefds, exceptfds};
  if (bytes) {
    for (int i = 0; i < 3; i++) {
      if (ptrs[i] && copy_from_user(sets[i], (void *)ptrs[i], bytes))
        return (uint64_t)-14;
    }
  }

  uint64_t timeout_ms = (uint64_t)-1;
  if (timeout) {
    struct {
      int64_t tv_sec;
      int64_t tv_usec;
    } tv;
    if (!is_user_ptr(timeout) ||
        !vmm_is_user_addr_range_valid(timeout, sizeof(tv)) ||
        copy_from_user(&tv, (void *)timeout, sizeof(tv)))
      return (uint64_t)-14;
    if (tv.tv_sec < 0 || tv.tv_usec < 0 || tv.tv_usec >= 1000000)
      return (uint64_t)-22;

    /* Convert to the millisecond resolution used by do_pselect6(), rounding
     * up sub-millisecond waits and saturating large valid timeouts. */
    uint64_t seconds = (uint64_t)tv.tv_sec;
    uint64_t fraction_ms = ((uint64_t)tv.tv_usec + 999) / 1000;
    const uint64_t max_ms = (uint64_t)INT64_MAX;
    timeout_ms = seconds > (max_ms - fraction_ms) / 1000
                     ? max_ms
                     : seconds * 1000 + fraction_ms;
  }

  uint64_t ret = do_pselect6(nfds, readfds ? (uint64_t)sets[0] : 0,
                             writefds ? (uint64_t)sets[1] : 0,
                             exceptfds ? (uint64_t)sets[2] : 0, timeout_ms);
  if ((int64_t)ret >= 0 && bytes) {
    for (int i = 0; i < 3; i++) {
      if (ptrs[i] && copy_to_user((void *)ptrs[i], sets[i], bytes))
        return (uint64_t)-14;
    }
  }
  return ret;
}

// Register poll/select syscalls
void syscall_register_poll(void) {
  syscall_register(SYS_POLL, sys_poll);
  syscall_register(SYS_PPOLL, sys_ppoll);
  syscall_register(SYS_PSELECT6, sys_pselect6);
  syscall_register(SYS_SELECT, sys_select);

  kprintf("%s", ("[OK] Poll/Select syscalls registered\n"));
}
