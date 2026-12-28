#include "sys_signal_internal.h"
#define MAX_QUEUED_SIGINFO 64

uint64_t sys_tgkill(uint64_t tgid, uint64_t tid, uint64_t sig,
                           uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;

  // Validate signal number (0-64 are valid; 0 is existence check)
  if (sig > 64)
    return (uint64_t)-22; // EINVAL

  // tgid and tid must both be positive
  if ((int64_t)tgid <= 0 || (int64_t)tid <= 0)
    return (uint64_t)-22; // EINVAL

  extern struct thread *global_thread_list;
  extern spinlock_t tid_lock;
  struct thread *sender = sched_get_current();
  uint32_t sender_pid = sender ? (sender->tgid ? sender->tgid : sender->tid) : 0;
  uint32_t sender_tid = sender ? sender->tid : 0;

  /* Lookup + queue under tid_lock, wake after releasing it. The old code used
   * sched_get_thread_by_tid() (lock, unlock, then dereference) and queued
   * without any lock: the target could be reaped in between (UAF) and a
   * concurrent delivery could lose the bit. */
  spinlock_acquire(&tid_lock);
  uint32_t global_tid = pid_namespace_global_locked(sender, (uint32_t)tid);
  struct thread *target = global_tid ? find_thread_by_tid_locked(global_tid) : NULL;
  if (!target) {
    spinlock_release(&tid_lock);
    return (uint64_t)-3; // ESRCH — no such thread
  }

  // Validate that the target thread belongs to the specified thread group
  if (pid_namespace_visible_locked(sender, target->tgid) != (uint32_t)tgid) {
    spinlock_release(&tid_lock);
    return (uint64_t)-3; // ESRCH — tid exists but not in this tgid
  }

  if (!capability_has(sender, CAP_KILL) && sender->uid != target->uid &&
      sender->euid != target->uid && sender->uid != target->suid &&
      sender->euid != target->suid) {
    spinlock_release(&tid_lock); return (uint64_t)-1;
  }
  // Signal 0 is used for existence check only — don't deliver
  if (sig == 0) {
    spinlock_release(&tid_lock);
    return 0;
  }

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

  /* Log without tid_lock held (see sys_kill). */

  if (sig == SIGKILL) {
    kprintf("%s", ("[SIGNAL] tgkill sender="));
    kprintf("%llu", (unsigned long long)(sender_tid));
    kprintf("%s", (" target="));
    kprintf("%llu", (unsigned long long)((uint32_t)tid));
    kprintf("%s", (" tgid="));
    kprintf("%llu", (unsigned long long)((uint32_t)tgid));
    kprintf("%s", ("\n"));
  }
  signal_notify_thread(target, (int)sig);

  return 0;
}

/* Linux rt_tgsigqueueinfo(2), x86-64 syscall 297. A positive si_code is
 * allowed only for a rethrow to the calling thread, as used by Crashpad. */
static uint64_t queue_siginfo(uint64_t tgid_arg, uint64_t tid_arg,
                              uint64_t sig_arg, uint64_t info_ptr,
                              bool process_directed) {
  int32_t tgid = (int32_t)tgid_arg, tid = (int32_t)tid_arg;
  int32_t sig = (int32_t)sig_arg;
  if (tgid <= 0 || tid <= 0 || sig < 0 || sig > 64)
    return (uint64_t)-22;
  struct kernel_siginfo info;
  if (copy_from_user(&info, (const void *)info_ptr, sizeof(info)))
    return (uint64_t)-14;
  struct thread *sender = sched_get_current();
  if (!sender) return (uint64_t)-3;
  if ((info.si_code >= 0 || info.si_code == -6 /* SI_TKILL */) &&
      (process_directed || tid != (int32_t)pid_namespace_tid(sender, sender)))
    return (uint64_t)-1;
  info.si_signo = sig;
  struct queued_siginfo *entry = sig ? kmalloc(sizeof(*entry)) : NULL;
  if (sig && !entry) return (uint64_t)-11; /* EAGAIN */
  if (entry) { entry->next = NULL; entry->info = info; }

  extern struct thread *global_thread_list;
  extern spinlock_t tid_lock;
  spinlock_acquire(&tid_lock);
  struct thread *target = global_thread_list;
  while (target && pid_namespace_tid(sender, target) != (uint32_t)tid) target = target->global_next;
  if (process_directed) {
    target = NULL;
    uint64_t bit = sig ? 1ULL << (sig - 1) : 0;
    for (struct thread *member = global_thread_list; member; member = member->global_next) {
      if (pid_namespace_visible_locked(sender, member->tgid ? member->tgid : member->tid) != (uint32_t)tgid ||
          member->state == THREAD_DEAD || member->state == THREAD_ZOMBIE) continue;
      if (!target) target = member;
      if (!(member->signal_mask & bit)) { target = member; break; }
    }
  }
  int error = 0;
  if (!target || pid_namespace_visible_locked(sender, target->tgid ? target->tgid : target->tid) != (uint32_t)tgid ||
      target->state == THREAD_DEAD || target->state == THREAD_ZOMBIE)
    error = -3;
  else if (pid_namespace_visible_locked(sender, sender->tgid ? sender->tgid : sender->tid) != (uint32_t)tgid &&
           !capability_has(sender, CAP_KILL) && sender->uid != target->uid &&
           sender->uid != target->suid && sender->euid != target->uid &&
           sender->euid != target->suid &&
           !(sig == SIGCONT && sender->sid == target->sid))
    error = -1;
  if (error || !sig) {
    spinlock_release(&tid_lock);
    kfree(entry);
    return (uint64_t)(int64_t)error;
  }
  if (!pid_namespace_signal_allowed(sender, target, sig)) {
    spinlock_release(&tid_lock); kfree(entry); return 0;
  }
  uint64_t bit = 1ULL << (sig - 1);
  bool resumed = jobctl_signal_prepare_locked(target, sig);
  if (target->signal_handlers[sig - 1].sa_handler == (void *)SIG_IGN &&
      !(target->signal_mask & bit)) {
    spinlock_release(&tid_lock);
    kfree(entry);
    if (resumed)
      jobctl_flush_continued();
    return 0;
  }
  /* Standard signals coalesce and retain the first payload. */
  if (sig < 32 && (target->pending_signals & bit)) {
    spinlock_release(&tid_lock);
    kfree(entry);
    if (resumed)
      jobctl_flush_continued();
    return 0;
  }
  unsigned count = 0;
  struct queued_siginfo **tail = &target->queued_siginfo;
  while (*tail) { count++; tail = &(*tail)->next; }
  if (count >= MAX_QUEUED_SIGINFO) {
    spinlock_release(&tid_lock);
    kfree(entry);
    if (resumed)
      jobctl_flush_continued();
    return (uint64_t)-11;
  }
  *tail = entry;
  __atomic_or_fetch(&target->pending_signals, bit, __ATOMIC_SEQ_CST);
  if (!process_directed) target->thread_directed_signals |= bit;
  target->signal_sender_pid[sig - 1] = info._kill.si_pid;
  target->signal_sender_code[sig - 1] = info.si_code;
  spinlock_release(&tid_lock);
  if (resumed)
    jobctl_flush_continued();
  signal_notify_thread(target, sig);
  return 0;
}

uint64_t sys_rt_tgsigqueueinfo(uint64_t tgid, uint64_t tid,
                                     uint64_t sig, uint64_t info,
                                     uint64_t a4, uint64_t a5) {
  (void)a4; (void)a5;
  return queue_siginfo(tgid, tid, sig, info, false);
}

uint64_t sys_rt_sigqueueinfo(uint64_t pid, uint64_t sig, uint64_t info,
                                   uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  return queue_siginfo(pid, pid, sig, info, true);
}

#define MINSIGSTKSZ 2048

typedef struct {
  uint64_t ss_sp;
  uint32_t ss_flags;
  uint32_t __pad;
  uint64_t ss_size;
} stack_t;

uint64_t sys_sigaltstack(uint64_t ss_ptr, uint64_t old_ss_ptr,
                                uint64_t a2, uint64_t a3, uint64_t a4,
                                uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  struct thread *current = sched_get_current();
  if (!current)
    return (uint64_t)-1;

  bool compat = current->seccomp_compat_dispatch;
  // Return the current alternate signal stack to userspace
  if (old_ss_ptr) {
    stack_t old = {.ss_sp=current->ss_sp, .ss_size=current->ss_size,
                   .ss_flags=current->ss_flags};
    if (compat) {
      struct compat_signal_stack narrow = {old.ss_sp, old.ss_flags, old.ss_size};
      if (copy_to_user((void *)old_ss_ptr, &narrow, sizeof(narrow))) return (uint64_t)-14;
    } else if (copy_to_user((void *)old_ss_ptr, &old, sizeof(old))) return (uint64_t)-14;
    // If we're currently executing on the alt stack, report SS_ONSTACK
    // We can't easily know for sure here, so check the saved RSP if available
  }

  // Set a new alternate signal stack
  if (ss_ptr) {
    stack_t staged = {0};
    if (compat) {
      struct compat_signal_stack narrow;
      if (copy_from_user(&narrow, (void *)ss_ptr, sizeof(narrow))) return (uint64_t)-14;
      staged = (stack_t){.ss_sp=narrow.sp, .ss_flags=narrow.flags, .ss_size=narrow.size};
      if (staged.ss_sp + staged.ss_size > ELF32_USER_LIMIT) return (uint64_t)-22;
    } else if (copy_from_user(&staged, (void *)ss_ptr, sizeof(staged))) return (uint64_t)-14;
    stack_t *ss = &staged;

    // Can't change the alt stack while executing on it
    // (We approximate this — a real kernel would check current RSP)

    if (ss->ss_flags & SS_DISABLE) {
      // Disabling the alternate signal stack
      current->ss_sp = 0;
      current->ss_size = 0;
      current->ss_flags = SS_DISABLE;
    } else if (ss->ss_flags & ~(SS_AUTODISARM)) {
      // Only SS_DISABLE and SS_AUTODISARM are valid flags
      return (uint64_t)-22; // EINVAL
    } else {
      // Validate minimum stack size
      if (ss->ss_size < MINSIGSTKSZ)
        return (uint64_t)-12; // ENOMEM
      current->ss_sp = ss->ss_sp;
      current->ss_size = ss->ss_size;
      current->ss_flags =
          ss->ss_flags & SS_AUTODISARM; // Store valid flags, clear SS_DISABLE
    }
  }
  return 0;
}

/* i386 sigprocmask (126): old_sigset_t covers signals 1-32 only; the upper
 * half of the native mask is preserved, as on Linux. */
uint64_t sys_compat_sigprocmask(uint64_t how, uint64_t set_ptr,
                                uint64_t oldset_ptr) {
  struct thread *current = sched_get_current();
  if (!current)
    return (uint64_t)-1;
  if (oldset_ptr) {
    uint32_t old = (uint32_t)current->signal_mask;
    if (copy_to_user((void *)oldset_ptr, &old, sizeof(old)) != 0)
      return (uint64_t)-14;
  }
  if (set_ptr) {
    uint32_t set32;
    if (copy_from_user(&set32, (const void *)set_ptr, sizeof(set32)) != 0)
      return (uint64_t)-14;
    uint64_t newset = set32 & ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
    switch (how) {
    case SIG_BLOCK: current->signal_mask |= newset; break;
    case SIG_UNBLOCK: current->signal_mask &= ~newset; break;
    case SIG_SETMASK:
      current->signal_mask = (current->signal_mask & ~0xFFFFFFFFULL) | newset;
      break;
    default: return (uint64_t)-22;
    }
  }
  return 0;
}

// Send a signal to a specific thread
void signal_send(struct thread *t, int sig) {
  if (!t || sig <= 0 || sig > 64)
    return;
  extern struct thread *global_thread_list;
  extern spinlock_t tid_lock;
  struct thread *sender = sched_get_current();
  uint32_t sender_pid = sender ? (sender->tgid ? sender->tgid : sender->tid) : 0;
  /* Queue under tid_lock after verifying the target is still linked, then
   * wake after releasing it (same order as sys_kill/pidfd_send_signal). */
  spinlock_acquire(&tid_lock);
  bool linked = false;
  for (struct thread *it = global_thread_list; it; it = it->global_next) {
    if (it == t) {
      linked = true;
      break;
    }
  }
  if (!linked) {
    spinlock_release(&tid_lock);
    return;
  }
  bool resumed = jobctl_signal_prepare_locked(t, sig);
  __atomic_or_fetch(&t->pending_signals, (1ULL << (sig - 1)), __ATOMIC_SEQ_CST);
  t->thread_directed_signals |= (1ULL << (sig - 1));
  t->signal_sender_pid[sig - 1] = sender_pid;
  t->signal_sender_code[sig - 1] = 0; /* SI_USER */
  spinlock_release(&tid_lock);
  if (resumed)
    jobctl_flush_continued();
  signal_notify_thread(t, sig);
}

/* Report a child's death to its parent, as Linux's do_notify_parent() does: the
 * exit signal recorded at clone time (SIGCHLD for fork() and clone(SIGCHLD)) is
 * queued on every thread of the parent's thread group - a signal is a process
 * property, and this kernel keeps pending sets per thread and clears them
 * group-wide on delivery - and the threads that can take it are woken.
 *
 * This is what Qt's forkfd "fork fallback" is built on, and QProcess takes that
 * path for every spawn that installs a childProcessModifier, which is every
 * KPtyProcess/kpty spawn and therefore every Konsole session.  There is no pidfd
 * on that path at all: the parent blocks on a pipe that only the SIGCHLD handler
 * ever writes after reaping the child, and QProcess::waitForFinished() waits on
 * it with an infinite timeout.  Without SIGCHLD the pipe stays empty forever, so
 * Konsole's shell child used to park inside KPty::login() - which runs the
 * utempter helper through exactly such a nested QProcess - and never got as far
 * as execve("/bin/bash"), leaving the tab on "Could not start program".
 */
/* Queues sig from child_pid on every thread of parent's group (tid_lock is
 * taken here) and wakes those that can take it. With wake_waiters, threads
 * parked in wait4/waitid are woken as well, since a default-ignored SIGCHLD
 * never wakes them by itself. */
static void signal_queue_parent_group(struct thread *parent, int sig,
                                      uint32_t child_pid, int32_t code,
                                      bool queue, bool wake_waiters) {
  extern struct thread *global_thread_list;
  extern spinlock_t tid_lock;
  uint64_t bit = 1ULL << (sig - 1);
  struct k_sigaction *pa = &parent->signal_handlers[sig - 1];

  /* Waking signalfd and scheduler waiters can acquire wait-queue/runqueue
   * locks. Snapshot the group under tid_lock, then perform wakeups after
   * releasing it to avoid inverting the scheduler's lock order. */
  uint32_t capacity = __atomic_load_n(&global_thread_count, __ATOMIC_ACQUIRE);
  struct thread **notify = capacity ? kmalloc_fallback(capacity * sizeof(*notify)) : NULL;
  bool *waiter = capacity ? kmalloc_fallback(capacity * sizeof(*waiter)) : NULL;
  if (capacity && (!notify || !waiter)) {
    kfree(notify);
    kfree(waiter);
    return;
  }
  uint32_t notify_count = 0;

  spinlock_acquire(&tid_lock);
  bool default_ignore =
      pa->sa_handler == (void *)SIG_DFL && signal_default_is_ignore(sig);
  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    if (t->tgid != parent->tgid)
      continue;
    if (queue) {
      __atomic_or_fetch(&t->pending_signals, bit, __ATOMIC_SEQ_CST);
      /* Delivered as SI_USER-style info from the child, which is what a
       * SIGCHLD handler expects to see in si_pid. */
      t->signal_sender_pid[sig - 1] = child_pid;
      t->signal_sender_code[sig - 1] = code;
    }
    if (notify_count < capacity) {
      waiter[notify_count] = wake_waiters && t->waiting_for_child;
      notify[notify_count++] = t;
    }
  }
  spinlock_release(&tid_lock);

  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  for (uint32_t i = 0; i < notify_count; i++) {
    struct thread *t = notify[i];
    if (queue) {
      bool sigwait =
          __atomic_load_n(&t->sigwait_mask, __ATOMIC_SEQ_CST) & bit;
      if (!sigwait && ((t->signal_mask & bit) || default_ignore))
        signal_notify_signalfds(t, sig);
      else
        signal_notify_thread(t, sig);
    }
    if (waiter[i] && (t->state == THREAD_BLOCKED || t->state == THREAD_SLEEPING))
      sched_wakeup(t);
  }
  kfree(notify);
  kfree(waiter);
}

void signal_notify_parent_exit(struct thread *child) {
  if (!child || !child->parent)
    return;

  /* Threads of a thread group are not waitable children and are never reported
   * to the parent; Linux notifies for the group leader only. */
  if (child->clone_flags & CLONE_THREAD)
    return;

  int sig = (int)(child->clone_flags & 0xff); // CSIGNAL
  if (sig <= 0 || sig > 64)
    return;

  struct thread *parent = child->parent;

  /* An explicitly ignored SIGCHLD never becomes pending, as on Linux.  SIG_DFL
   * is different: its default action is "ignore", but Linux still queues the
   * signal, which is what signalfd consumers (bwrap and every glib spawn that
   * reaps through a signalfd) block it for.  signal_deliver() consumes a
   * default-ignore bit without delivering anything, so leaving it pending is
   * safe. */
  if (parent->signal_handlers[sig - 1].sa_handler == (void *)SIG_IGN)
    return;

  uint32_t child_pid = child->tgid ? child->tgid : child->tid;
  signal_queue_parent_group(parent, sig, child_pid, 0, true, false);
}

/* Job-control counterpart of signal_notify_parent_exit (Linux's
 * do_notify_parent_cldstop): SIGCHLD with CLD_STOPPED / CLD_CONTINUED, which
 * a parent opts out of with SA_NOCLDSTOP. Its waiters are woken either way so
 * that wait4(WUNTRACED) / waitid(WCONTINUED) see the state change. */
void signal_notify_parent_jobctl(struct thread *child, int code, int status) {
  (void)status;
  if (!child || !child->parent || (child->clone_flags & CLONE_THREAD))
    return;
  struct thread *parent = child->parent;
  struct k_sigaction *pa = &parent->signal_handlers[SIGCHLD - 1];
  bool queue = pa->sa_handler != (void *)SIG_IGN &&
               !(pa->sa_flags & SA_NOCLDSTOP);
  uint32_t child_pid = child->tgid ? child->tgid : child->tid;
  signal_queue_parent_group(parent, SIGCHLD, child_pid, code, queue, true);
}
