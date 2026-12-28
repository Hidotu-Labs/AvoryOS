#include "sys_signal_internal.h"

/* tid_lock held. Queue a process-directed signal on a thread group, matching
 * Linux's complete_signal() semantics:
 * - SIGKILL / SIGSTOP apply to every live thread in the group.
 * - Otherwise, deliver to a single thread that does not mask the signal,
 *   preferring the thread-group leader (tid == tgid) so worker threads don't
 *   steal process signals like SIGINT/SIGTERM from the main thread.
 * - If every thread masks the signal, mark all live threads pending so
 *   sigwait()/sigpending()/signalfd() on any thread can observe it. */
static uint32_t signal_queue_tgid_locked(uint32_t tgid, int sig,
                                         uint32_t sender_pid, int32_t code,
                                         bool claim_wake,
                                         struct thread **notify,
                                         uint32_t notify_count,
                                         uint32_t capacity) {
  extern struct thread *global_thread_list;
  uint64_t bit = 1ULL << (sig - 1);
  bool broadcast = (sig == SIGKILL || sig == SIGSTOP);
  struct thread *leader = NULL;
  struct thread *fallback = NULL;

  if (!broadcast) {
    for (struct thread *t = global_thread_list; t; t = t->global_next) {
      if (t->tgid != tgid || t->state == THREAD_DEAD ||
          t->state == THREAD_ZOMBIE)
        continue;
      if (!(t->signal_mask & bit)) {
        if (t->tid == tgid) {
          leader = t;
          break;
        }
        if (!fallback)
          fallback = t;
      }
    }
  }

  struct thread *target = leader ? leader : fallback;
  if (target) {
    __atomic_or_fetch(&target->pending_signals, bit, __ATOMIC_SEQ_CST);
    target->signal_sender_pid[sig - 1] = sender_pid;
    target->signal_sender_code[sig - 1] = code;
    if (notify_count < capacity) {
      if (claim_wake)
        __atomic_add_fetch(&target->futex_wake_claims, 1, __ATOMIC_ACQ_REL);
      notify[notify_count++] = target;
    }
    return notify_count;
  }

  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    if (t->tgid != tgid || t->state == THREAD_DEAD ||
        t->state == THREAD_ZOMBIE)
      continue;
    __atomic_or_fetch(&t->pending_signals, bit, __ATOMIC_SEQ_CST);
    t->signal_sender_pid[sig - 1] = sender_pid;
    t->signal_sender_code[sig - 1] = code;
    if (notify_count < capacity) {
      if (claim_wake)
        __atomic_add_fetch(&t->futex_wake_claims, 1, __ATOMIC_ACQ_REL);
      notify[notify_count++] = t;
    }
  }
  return notify_count;
}

static bool signal_tgid_in_notify(struct thread *const *notify,
                                  uint32_t notify_count, uint32_t tgid) {
  for (uint32_t i = 0; i < notify_count; i++) {
    if (notify[i]->tgid == tgid)
      return true;
  }
  return false;
}

// Send signal to all processes in a process group
void signal_send_pgid(uint32_t pgid, int sig) {
  if (sig <= 0 || sig > 64)
    return;

  extern struct thread *global_thread_list;
  extern spinlock_t tid_lock;
  uint32_t capacity = __atomic_load_n(&global_thread_count, __ATOMIC_ACQUIRE);
  struct thread **notify = capacity ? kmalloc_fallback(capacity * sizeof(*notify)) : NULL;
  if (capacity && !notify)
    return;
  uint32_t notify_count = 0;
  spinlock_acquire(&tid_lock);

  struct thread *sender = sched_get_current();
  uint32_t sender_pid = sender ? (sender->tgid ? sender->tgid : sender->tid) : 0;

  bool resumed = false;
  struct thread *t = global_thread_list;
  while (t) {
    if (t->pgid == pgid && t->state != THREAD_ZOMBIE && t->state != THREAD_DEAD &&
        (!sender || sender->euid == 0 || sender->uid == t->uid ||
         sender->euid == t->uid || (sig == SIGCONT && sender->sid == t->sid)) &&
        !signal_tgid_in_notify(notify, notify_count, t->tgid)) {
      resumed |= jobctl_signal_prepare_locked(t, sig);
      notify_count = signal_queue_tgid_locked(
          t->tgid, sig, sender_pid, 0 /* SI_USER */, true, notify,
          notify_count, capacity);
    }
    t = t->global_next;
  }
  spinlock_release(&tid_lock);
  if (resumed)
    jobctl_flush_continued();
  for (uint32_t i = 0; i < notify_count; i++) {
    signal_notify_thread(notify[i], sig);
    __atomic_sub_fetch(&notify[i]->futex_wake_claims, 1, __ATOMIC_RELEASE);
  }
  kfree(notify);
}

/* Process-directed signal to one thread group, with kill(2)'s delivery rules
 * (signal_queue_tgid_locked): SIGKILL/SIGSTOP reach every thread, anything
 * else a thread that does not block it. pidfd_send_signal uses this; it used
 * to set the bit on whichever group thread it found first, so systemd's stop
 * SIGTERM sat forever on a worker that blocks all signals (Xorg InputThread,
 * libfuse workers) and every such unit ran into its stop timeout. The caller
 * has done permission checks. Returns -ESRCH when the group is gone. */
int signal_send_tgid(uint32_t tgid, int sig, uint32_t sender_pid) {
  if (sig <= 0 || sig > 64)
    return -22;
  extern struct thread *global_thread_list;
  extern spinlock_t tid_lock;
  extern uint32_t global_thread_count;
  uint32_t capacity = __atomic_load_n(&global_thread_count, __ATOMIC_ACQUIRE);
  struct thread **notify = capacity ? kmalloc_fallback(capacity * sizeof(*notify)) : NULL;
  if (capacity && !notify)
    return -12;
  uint32_t count = 0;
  bool found = false, resumed = false;
  spinlock_acquire(&tid_lock);
  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    if (t->tgid != tgid || t->state == THREAD_DEAD || t->state == THREAD_ZOMBIE)
      continue;
    found = true;
    resumed = jobctl_signal_prepare_locked(t, sig);
    count = signal_queue_tgid_locked(tgid, sig, sender_pid, 0, true, notify,
                                     count, capacity);
    break;
  }
  spinlock_release(&tid_lock);
  if (resumed)
    jobctl_flush_continued();
  for (uint32_t i = 0; i < count; i++) {
    signal_notify_thread(notify[i], sig);
    __atomic_sub_fetch(&notify[i]->futex_wake_claims, 1, __ATOMIC_RELEASE);
  }
  kfree(notify);
  return found ? 0 : -3;
}

/* Shutdown triage: SIGKILL from another process means a stop timed out
 * (systemd's final-sigterm/stop-sigterm). Log what every thread of the
 * victim is blocked in first, so the serial log alone names the hang. */
void signal_dump_stuck_tgid(uint32_t tgid, int sig) {
  struct thread *current = sched_get_current();
  if (sig != 9 || !tgid || (current && current->tgid == tgid))
    return;
  struct stuck_row {
    uint32_t tid;
    int state;
    bool in_syscall;
    uint64_t nr, a0, a1, a2;
    char comm[16];
  };
  enum { STUCK_MAX = 32 };
  struct stuck_row *rows = kmalloc(STUCK_MAX * sizeof(*rows));
  if (!rows)
    return;
  extern struct thread *global_thread_list;
  extern spinlock_t tid_lock;
  uint32_t n = 0, total = 0;
  spinlock_acquire(&tid_lock);
  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    if (t->tgid != tgid || t->state == THREAD_DEAD || t->state == THREAD_ZOMBIE)
      continue;
    total++;
    if (n >= STUCK_MAX)
      continue;
    struct stuck_row *r = &rows[n++];
    r->tid = t->tid;
    r->state = (int)t->state;
    r->in_syscall = __atomic_load_n(&t->in_syscall, __ATOMIC_RELAXED);
    r->nr = t->last_syscall_num;
    r->a0 = t->last_syscall_args[0];
    r->a1 = t->last_syscall_args[1];
    r->a2 = t->last_syscall_args[2];
    memcpy(r->comm, t->comm, sizeof(r->comm));
    r->comm[15] = '\0';
  }
  spinlock_release(&tid_lock);
  /* Only a real hang: some thread asleep in a syscall. systemd SIGKILLs
   * short-lived helpers (sd-mkuserns) on every boot; those stay quiet. */
  bool blocked = false;
  for (uint32_t i = 0; i < n; i++)
    blocked |= rows[i].in_syscall && rows[i].state == THREAD_BLOCKED;
  if (!blocked)
    total = 0;
  if (total)
    kprintf("[STUCK] SIGKILL to tgid=%u from %s (%u threads):\n", tgid,
            current ? current->comm : "?", total);
  for (uint32_t i = 0; total && i < n; i++)
    kprintf("[STUCK]   tid=%u comm=%s state=%c in_syscall=%d nr=%llu "
            "args=(0x%llx, 0x%llx, 0x%llx)\n",
            rows[i].tid, rows[i].comm,
            rows[i].state >= 0 && rows[i].state < 6 ? "RQBSDZ"[rows[i].state] : '?',
            rows[i].in_syscall,
            (unsigned long long)rows[i].nr, (unsigned long long)rows[i].a0,
            (unsigned long long)rows[i].a1, (unsigned long long)rows[i].a2);
  kfree(rows);
}

static uint64_t sys_kill(uint64_t pid_val, uint64_t sig, uint64_t a2,
                         uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  if (sig > 64) return (uint64_t)-22;
  int32_t pid = (int32_t)pid_val;
  if (pid > 0)
    signal_dump_stuck_tgid((uint32_t)pid, (int)sig);
  struct thread *current = sched_get_current();
  extern struct thread *global_thread_list;
  extern spinlock_t tid_lock;
  extern uint32_t global_thread_count;
  uint32_t capacity = __atomic_load_n(&global_thread_count, __ATOMIC_ACQUIRE);
  struct thread **notify = sig && capacity ? kmalloc_fallback(capacity * sizeof(*notify)) : NULL;
  if (sig && capacity && !notify) return (uint64_t)-12;
  uint32_t count = 0;
  bool found = false, allowed = false, resumed = false;
  spinlock_acquire(&tid_lock);
  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    uint32_t visible = pid_namespace_tid(current, t);
    if (!visible || t->state == THREAD_DEAD || t->state == THREAD_ZOMBIE) continue;
    if (pid == -1 && !t->is_forked_child && !t->is_main_session) continue;
    bool match = pid > 0 ? pid_namespace_visible_locked(current, t->tgid) == (uint32_t)pid :
      pid == 0 ? t->pgid == current->pgid :
      pid == -1 ? visible != 1 && t->tgid != current->tgid :
      pid_namespace_visible_locked(current, t->pgid) == (uint32_t)-(int64_t)pid;
    if (!match) continue;
    found = true;
    if (!capability_has(current, CAP_KILL) && current->uid != t->uid &&
        current->euid != t->uid && current->uid != t->suid && current->euid != t->suid &&
        !(sig == SIGCONT && current->sid == t->sid)) continue;
    allowed = true;
    if (!sig || !pid_namespace_signal_allowed(current, t, sig) ||
        signal_tgid_in_notify(notify, count, t->tgid))
      continue;
    resumed |= jobctl_signal_prepare_locked(t, (int)sig);
    count = signal_queue_tgid_locked(
        t->tgid, (int)sig, current->tgid, 0, true, notify, count, capacity);
  }
  spinlock_release(&tid_lock);
  if (resumed)
    jobctl_flush_continued();
  for (uint32_t i = 0; i < count; i++) {
    signal_notify_thread(notify[i], sig);
    __atomic_sub_fetch(&notify[i]->futex_wake_claims, 1, __ATOMIC_RELEASE);
  }
  kfree(notify);
  return allowed ? 0 : (uint64_t)(found ? -1 : -3);
}

typedef struct {
  uint64_t mask;
  wait_queue_t wq;
} signalfd_ctx_t;

struct signalfd_siginfo {
  uint32_t ssi_signo;
  int32_t ssi_errno;
  int32_t ssi_code;
  uint32_t ssi_pid;
  uint32_t ssi_uid;
  int32_t ssi_fd;
  uint32_t ssi_tid;
  uint32_t ssi_band;
  uint32_t ssi_overrun;
  uint32_t ssi_trapno;
  int32_t ssi_status;
  int32_t ssi_int;
  uint64_t ssi_ptr;
  uint64_t ssi_utime;
  uint64_t ssi_stime;
  uint64_t ssi_addr;
  uint16_t ssi_addr_lsb;
  uint8_t __pad[46];
};

static uint64_t get_pending_signals_tgid(struct thread *curr, uint64_t mask) {
  uint64_t pending = curr->pending_signals & mask;
  if (pending)
    return pending;

  /* If the process has no cloned threads sharing its VM, no other thread
   * can have pending process signals. */
  if (curr->mm && curr->mm->ref_count <= 1)
    return 0;

  extern struct thread *global_thread_list;
  extern spinlock_t tid_lock;
  spinlock_acquire(&tid_lock);
  struct thread *t = global_thread_list;
  while (t) {
    if (t->tgid == curr->tgid &&
        (t->pending_signals & ~t->thread_directed_signals & mask)) {
      pending = t->pending_signals & ~t->thread_directed_signals & mask;
      break;
    }
    t = t->global_next;
  }
  spinlock_release(&tid_lock);
  return pending;
}

static bool consume_signal_tgid(struct thread *curr, int sig, uint32_t *out_sender_pid,
                                 struct kernel_siginfo *queued_info, bool *has_info) {
  uint64_t bit = (1ULL << (sig - 1));
  uint32_t sender = 0;
  bool consumed = false;

  /* Fast-path for single-threaded process: consume without locking global_thread_list */
  if (curr->mm && curr->mm->ref_count <= 1) {
    if (curr->pending_signals & bit) {
      if (curr->thread_directed_signals & bit) {
        *has_info = signal_dequeue_locked(curr, bit, queued_info);
      } else {
        __atomic_and_fetch(&curr->pending_signals, ~bit, __ATOMIC_SEQ_CST);
        *has_info = false;
      }
      sender = curr->signal_sender_pid[sig - 1];
      curr->signal_sender_pid[sig - 1] = 0;
      consumed = true;
    }
    if (consumed && out_sender_pid)
      *out_sender_pid = sender;
    return consumed;
  }

  extern struct thread *global_thread_list;
  extern spinlock_t tid_lock;
  spinlock_acquire(&tid_lock);
  if (curr->pending_signals & curr->thread_directed_signals & bit) {
    sender = curr->signal_sender_pid[sig - 1];
    *has_info = signal_dequeue_locked(curr, bit, queued_info);
    spinlock_release(&tid_lock);
    if (out_sender_pid)
      *out_sender_pid = sender;
    return true;
  }
  struct thread *t = global_thread_list;
  while (t) {
    if (t->tgid == curr->tgid &&
        (t->pending_signals & ~t->thread_directed_signals & bit)) {
      __atomic_and_fetch(&t->pending_signals, ~bit, __ATOMIC_SEQ_CST);
      if (!sender && t->signal_sender_pid[sig - 1]) {
        sender = t->signal_sender_pid[sig - 1];
        t->signal_sender_pid[sig - 1] = 0;
      }
      consumed = true;
    }
    t = t->global_next;
  }
  spinlock_release(&tid_lock);

  if (consumed && out_sender_pid)
    *out_sender_pid = sender;
  return consumed;
}

static uint32_t signalfd_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                              uint8_t *buffer) {
  (void)offset;
  if (size < sizeof(struct signalfd_siginfo)) {
    kprintf("[SIGNALFD] size too small: %u node=0x%016llX\n", size,
          (unsigned long long)(uintptr_t)node);
    return (uint32_t)-22; // EINVAL
  }

  signalfd_ctx_t *ctx = (signalfd_ctx_t *)node->device;
  struct thread *t = sched_get_current();

  while (1) {
    uint64_t pending = get_pending_signals_tgid(t, ctx->mask);
    if (pending) {
      int sig = __builtin_ctzll(pending) + 1;
      uint32_t sender_pid = 0;
      struct kernel_siginfo queued_info;
      bool has_info = false;
      if (sig && consume_signal_tgid(t, sig, &sender_pid, &queued_info, &has_info)) {
        if (KLOG_RATELIMITED("SIGNALFD read"))
          kprintf("[SIGNALFD] read sig=%d from sender_pid=%u\n", sig,
              sender_pid);
        struct signalfd_siginfo info;
        memset(&info, 0, sizeof(info));
        info.ssi_signo = sig;
        info.ssi_pid = pid_namespace_visible(t, sender_pid);
        if (has_info) {
          info.ssi_errno = queued_info.si_errno;
          info.ssi_code = queued_info.si_code;
          info.ssi_pid = queued_info._kill.si_pid;
          info.ssi_uid = queued_info._kill.si_uid;
          memcpy(&info.ssi_ptr, queued_info.data + 8, sizeof(info.ssi_ptr));
          info.ssi_int = (int32_t)info.ssi_ptr;
          info.ssi_addr = queued_info._sigfault.si_addr;
        }
        memcpy(buffer, &info, sizeof(info));
        return sizeof(info);
      }
    }

    // No signals: honour O_NONBLOCK like eventfd/timerfd do.
    int sig_fd = -1;
    if (t) {
      for (uint32_t i = 0; i < thread_fd_capacity(t); i++) {
        if (t->files->fds[i] == node) {
          sig_fd = i;
          break;
        }
      }
    }
    if (sig_fd != -1 && t && (t->files->fd_flags[sig_fd] & 0x800))
      return (uint32_t)-11; // EAGAIN
    wait_queue_entry_t entry = {.thread = t, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
    t->state = THREAD_BLOCKED;
    wait_queue_add(&ctx->wq, &entry);

    if (get_pending_signals_tgid(t, ctx->mask)) {
      t->state = THREAD_RUNNING;
      wait_queue_remove(&ctx->wq, &entry);
      continue;
    }

    sched_yield();
    t->state = THREAD_RUNNING;
    wait_queue_remove(&ctx->wq, &entry);
  }
}

static int signalfd_poll(vfs_node_t *node, int events) {
  signalfd_ctx_t *ctx = (signalfd_ctx_t *)node->device;
  struct thread *t = sched_get_current();
  int revents = 0;

  if (get_pending_signals_tgid(t, ctx->mask))
    revents |= POLLIN;

  return revents & events;
}

static void signalfd_close(vfs_node_t *node) {
  if (node->device) {
    signalfd_ctx_t *ctx = (signalfd_ctx_t *)node->device;
    /* Wake and detach waiters before freeing the context that owns the queue. */
    wait_queue_wake_all(&ctx->wq);
    kfree(ctx);
    node->device = NULL;
  }
}

// signal_notify_signalfds/signal_notify_thread must be defined AFTER
// signalfd_ctx_t and signalfd_read.
void signal_notify_signalfds(struct thread *t, int sig) {
  if (!t || sig <= 0 || sig > 64)
    return;

  extern spinlock_t tid_lock;
  /* Pin matching nodes while both table attachment and descriptor slots are
   * stable. Exit detaches under tid_lock, and close/dup mutate under files->lock.
   * Wake outside those locks: epoll and wait queues have their own lock order. */
  uint32_t next = 0;
  while (t->files && next < t->files->capacity) {
    vfs_node_t *notify[16];
    unsigned count = 0;
    spinlock_acquire(&tid_lock);
    struct fd_table *files = t->files;
    if (!files) {
      spinlock_release(&tid_lock);
      return;
    }
    spinlock_acquire(&files->lock);
    for (; next < files->capacity && count < 16; next++) {
      vfs_node_t *node = files->fds[next];
      if (fd_is_valid_node(node) && node->read == signalfd_read) {
        signalfd_ctx_t *ctx = (signalfd_ctx_t *)node->device;
        if (ctx && (ctx->mask & (1ULL << (sig - 1)))) {
          vfs_node_ref(node);
          notify[count++] = node;
        }
      }
    }
    spinlock_release(&files->lock);
    spinlock_release(&tid_lock);
    for (unsigned i = 0; i < count; i++) {
      vfs_node_t *node = notify[i];
      signalfd_ctx_t *ctx = (signalfd_ctx_t *)node->device;
      wait_queue_wake_all(&ctx->wq);
      epoll_notify_event(node, POLLIN);
      vfs_close(node);
    }
  }
}

void signal_notify_thread(struct thread *t, int sig) {
  if (!t || sig <= 0 || sig > 64)
    return;

  /* Pairs with the fence in rt_sigsuspend/pause: the caller's pending-bit
   * store must be visible before we read the target's state, or a thread
   * that just went BLOCKED after seeing no bit is never woken. */
  __atomic_thread_fence(__ATOMIC_SEQ_CST);

  // Wake up thread if it's sleeping/blocked (or closing a LinuxKPI wait race)
  extern void linuxkpi_wake_thread(void *thread) __attribute__((weak));
  if (linuxkpi_wake_thread &&
      (__atomic_load_n(&t->kpi_wait_prepared, __ATOMIC_ACQUIRE) ||
       __atomic_load_n(&t->kpi_timeout_active, __ATOMIC_ACQUIRE))) {
    linuxkpi_wake_thread(t);
  } else if (t->state == THREAD_SLEEPING || t->state == THREAD_BLOCKED) {
    sched_wakeup(t);
  } else if (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) && lapic_is_ready()) {
    /* Running on another CPU: like Linux's kick_process(), interrupt it so
     * the signal is taken at its next return to user mode now, not whenever
     * that CPU next happens to enter the kernel. Wine's SuspendThread is a
     * SIGUSR1; without this a busy target stayed unsuspended for up to
     * hundreds of ms, which a game's watchdog read as a debugger. */
    struct cpu_info *self = cpu_get_current();
    struct cpu_info *where =
        cpu_get_info(__atomic_load_n(&t->cpu_index, __ATOMIC_ACQUIRE));
    if (where && where != self && where->current_thread == t)
      lapic_send_ipi(where->apic_id, IPI_VECTOR_RESCHEDULE);
  }

  signal_notify_signalfds(t, sig);
}

static uint64_t sys_signalfd4(uint64_t fd, uint64_t mask_ptr, uint64_t sizemask,
                              uint64_t flags, uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  (void)sizemask;
#ifndef SFD_NONBLOCK
#define SFD_NONBLOCK 04000
#endif
#ifndef SFD_CLOEXEC
#define SFD_CLOEXEC  02000000
#endif
  /* Same encodings the descriptor layer uses: bit 24 carries FD_CLOEXEC
   * (FD_FLAGS_CLOEXEC_BIT in sys_io_shared.h), O_NONBLOCK is a status flag. */
#define SIGNALFD_O_NONBLOCK 0x800
#define SIGNALFD_FD_FLAGS_CLOEXEC_BIT (1u << 24)
  if (flags & ~(uint64_t)(SFD_CLOEXEC | SFD_NONBLOCK))
    return (uint64_t)-22; // EINVAL

  struct thread *t = sched_get_current();
  if (!t)
    return (uint64_t)-1;

  uint64_t mask = 0;
  if (mask_ptr) {
    if (!is_user_range((const void *)mask_ptr, sizeof(mask)) ||
        copy_from_user(&mask, (const void *)mask_ptr, sizeof(mask)) != 0)
      return (uint64_t)-14;
  }

  // If fd != -1, update existing signalfd
  if (FD_IN_RANGE(t, fd) && fd_is_valid_node(t->files->fds[fd])) {
    vfs_node_t *node = t->files->fds[fd];
    if (node->read == signalfd_read) {
      signalfd_ctx_t *ctx = (signalfd_ctx_t *)node->device;
      ctx->mask = mask;
      return fd;
    }
  }

  // Allocate a new fd
  int new_fd = alloc_fd(t);
  if (new_fd < 0)
    return (uint64_t)-24; // EMFILE

  signalfd_ctx_t *ctx = kmalloc(sizeof(signalfd_ctx_t));
  if (!ctx)
    return (uint64_t)-12;
  ctx->mask = mask;
  wait_queue_init(&ctx->wq);

  vfs_node_t *node = kmalloc(sizeof(vfs_node_t));
  if (!node) {
    kfree(ctx);
    return (uint64_t)-12; // ENOMEM
  }
  vfs_node_init(node);

  /* CHARDEV avoids the default POLLIN/OUT. */
  node->flags = FS_CHARDEV | FS_POLL_NOTIFIES;
  node->mask = 0600;
  node->length = 0;
  node->device = ctx;
  node->read = signalfd_read;
  node->poll = signalfd_poll;
  node->close = signalfd_close;
  node->wait_queue = &ctx->wq;

  t->files->fds[new_fd] = node;
  t->files->fd_offsets[new_fd] = 0;
  /* Explicit descriptor flags: the slot may have been reused.  Bit 24 is the
   * FD_CLOEXEC bit the descriptor layer uses (FD_FLAGS_CLOEXEC_BIT). */
  t->files->fd_flags[new_fd] =
      (flags & SFD_NONBLOCK ? SIGNALFD_O_NONBLOCK : 0) |
      (flags & SFD_CLOEXEC ? SIGNALFD_FD_FLAGS_CLOEXEC_BIT : 0);

  return (uint64_t)new_fd;
}

static uint64_t sys_signalfd(uint64_t fd, uint64_t mask_ptr, uint64_t sizemask,
                             uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  return sys_signalfd4(fd, mask_ptr, sizemask, 0, 0, 0);
}

static uint64_t sys_tkill(uint64_t tid, uint64_t sig, uint64_t a2, uint64_t a3,
                          uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  if (sig > 64)
    return (uint64_t)-22;

  extern struct thread *global_thread_list;
  extern spinlock_t tid_lock;
  struct thread *sender = sched_get_current();
  uint32_t sender_pid = sender ? (sender->tgid ? sender->tgid : sender->tid) : 0;

  spinlock_acquire(&tid_lock);
  uint32_t global_tid = pid_namespace_global_locked(sender, (uint32_t)tid);
  struct thread *target = global_tid ? find_thread_by_tid_locked(global_tid) : NULL;
  if (!target) { spinlock_release(&tid_lock); return (uint64_t)-3; }
  if (!capability_has(sender, CAP_KILL) && sender->uid != target->uid &&
      sender->euid != target->uid && sender->uid != target->suid &&
      sender->euid != target->suid) {
    spinlock_release(&tid_lock); return (uint64_t)-1;
  }
  if (!sig) { spinlock_release(&tid_lock); return 0; }
  if (!pid_namespace_signal_allowed(sender, target, sig)) {
    spinlock_release(&tid_lock); return 0;
  }
  bool resumed = jobctl_signal_prepare_locked(target, (int)sig);
  __atomic_or_fetch(&target->pending_signals, (1ULL << (sig - 1)), __ATOMIC_SEQ_CST);
  target->thread_directed_signals |= (1ULL << (sig - 1));
  target->signal_sender_pid[sig - 1] = sender_pid;
  target->signal_sender_code[sig - 1] = -6; /* SI_TKILL */
  spinlock_release(&tid_lock);
  if (resumed)
    jobctl_flush_continued();
  signal_notify_thread(target, (int)sig);
  return 0;
}

void syscall_register_signal(void) {
  syscall_register_ptrace();
  syscall_register(SYS_RT_SIGACTION, sys_rt_sigaction);
  syscall_register(SYS_RT_SIGPROCMASK, sys_rt_sigprocmask);
  syscall_register(SYS_RT_SIGPENDING, sys_rt_sigpending);
  syscall_register(SYS_RT_SIGSUSPEND, sys_rt_sigsuspend);
  syscall_register(SYS_RT_SIGTIMEDWAIT, sys_rt_sigtimedwait);
  syscall_register_raw(SYS_RT_SIGRETURN, sys_rt_sigreturn);
  syscall_register(SYS_PAUSE, sys_pause);
  syscall_register(SYS_SIGALTSTACK, sys_sigaltstack);
  syscall_register(SYS_TKILL, sys_tkill);
  syscall_register(SYS_TGKILL, sys_tgkill);
  syscall_register(SYS_RT_TGSIGQUEUEINFO, sys_rt_tgsigqueueinfo);
  syscall_register(SYS_RT_SIGQUEUEINFO, sys_rt_sigqueueinfo);
  syscall_register(SYS_KILL, sys_kill);
  syscall_register(SYS_SIGNALFD, sys_signalfd);
  syscall_register(SYS_SIGNALFD4, sys_signalfd4);
}
