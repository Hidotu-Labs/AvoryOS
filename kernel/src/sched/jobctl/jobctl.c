/*
 * POSIX job control.
 *
 * Stop state is kept per thread (job_stop_signal) but always applied to a
 * whole thread group: the thread that takes a stop signal marks every
 * sibling, kicks them out of user mode / blocking syscalls, and each one
 * parks in jobctl_park() on its way back to user space.  SIGCONT clears the
 * marks under tid_lock and wakes the group afterwards (wakeups take
 * runqueue locks, so they never run with tid_lock held).
 */

#include <ascension/sched/jobctl.h>

#include "../../console/klog.h"
#include "../../fb/framebuffer.h"
#include "../../drivers/pty.h"
#include <ascension/fs/mount_namespace.h>
#include <ascension/mm/heap.h>
#include <ascension/sched/pid_namespace.h>
#include <ascension/sched/sched.h>

extern spinlock_t tid_lock;
extern struct thread *global_thread_list;
static bool job_stop_ever_used = false;

void signal_send_pgid(uint32_t pgid, int sig);
void signal_notify_thread(struct thread *t, int sig);
void signal_notify_parent_jobctl(struct thread *child, int code, int status);

#define JOBCTL_STOP_MASK                                                       \
  ((1ULL << (SIGSTOP - 1)) | (1ULL << (SIGTSTP - 1)) |                         \
   (1ULL << (SIGTTIN - 1)) | (1ULL << (SIGTTOU - 1)))
#define JOBCTL_CONT_BIT (1ULL << (SIGCONT - 1))
#define JOBCTL_KILL_BIT (1ULL << (SIGKILL - 1))

static inline bool jobctl_thread_live(const struct thread *t) {
  return t->state != THREAD_ZOMBIE && t->state != THREAD_DEAD;
}

bool jobctl_pgrp_orphaned_locked(uint32_t pgid, uint32_t ignore_tgid) {
  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    if (t->pgid != pgid || !jobctl_thread_live(t) ||
        (ignore_tgid && t->tgid == ignore_tgid))
      continue;
    struct thread *p = t->parent;
    if (!p || (ignore_tgid && p->tgid == ignore_tgid) || !jobctl_thread_live(p))
      continue;
    if (p->pgid != pgid && p->sid == t->sid)
      return false;
  }
  return true;
}

bool jobctl_pgrp_in_session_locked(uint32_t pgid, uint32_t sid) {
  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    if (t->pgid == pgid && t->sid == sid && jobctl_thread_live(t))
      return true;
  }
  return false;
}

bool jobctl_signal_prepare_locked(struct thread *t, int sig) {
  if (!t)
    return false;
  if (jobctl_is_stop_signal(sig)) {
    for (struct thread *g = global_thread_list; g; g = g->global_next) {
      if (g->tgid == t->tgid) {
        __atomic_and_fetch(&g->pending_signals, ~JOBCTL_CONT_BIT, __ATOMIC_SEQ_CST);
        g->thread_directed_signals &= ~JOBCTL_CONT_BIT;
      }
    }
    return false;
  }
  if (sig != SIGCONT)
    return false;

  bool resumed = false;
  struct thread *notify = NULL;
  for (struct thread *g = global_thread_list; g; g = g->global_next) {
    if (g->tgid != t->tgid)
      continue;
    __atomic_and_fetch(&g->pending_signals, ~JOBCTL_STOP_MASK, __ATOMIC_SEQ_CST);
    g->thread_directed_signals &= ~JOBCTL_STOP_MASK;
    if (g->job_stop_signal) {
      g->job_stop_signal = 0;
      g->job_resume_wake = true;
      resumed = true;
      if (!notify || g->tid == g->tgid)
        notify = g;
    }
  }
  if (!resumed)
    return false;
  for (struct thread *g = global_thread_list; g; g = g->global_next) {
    if (g->tgid == t->tgid) {
      g->job_continued = true;
      g->job_stop_reported = false;
    }
  }
  notify->job_cont_notify = true;
  return true;
}

void jobctl_flush_continued(void) {
  uint32_t capacity = __atomic_load_n(&global_thread_count, __ATOMIC_ACQUIRE);
  if (!capacity)
    return;
  struct thread **wake = kmalloc_fallback(capacity * sizeof(*wake));
  bool *notify = kmalloc_fallback(capacity * sizeof(*notify));
  uint32_t count = 0;

  spinlock_acquire(&tid_lock);
  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    if (!t->job_resume_wake && !t->job_cont_notify)
      continue;
    if (wake && notify && count < capacity) {
      wake[count] = t;
      notify[count] = t->job_cont_notify;
      count++;
    }
    t->job_resume_wake = false;
    t->job_cont_notify = false;
  }
  spinlock_release(&tid_lock);

  for (uint32_t i = 0; i < count; i++)
    signal_notify_thread(wake[i], SIGCONT);
  for (uint32_t i = 0; i < count; i++) {
    if (notify[i])
      signal_notify_parent_jobctl(wake[i], CLD_CONTINUED, SIGCONT);
  }
  kfree(wake);
  kfree(notify);
}

void jobctl_park(struct thread *current) {
  if (!current || !__atomic_load_n(&current->job_stop_signal, __ATOMIC_ACQUIRE))
    return;
  spinlock_acquire(&tid_lock);
  while (current->job_stop_signal &&
         !(current->pending_signals & JOBCTL_KILL_BIT)) {
    current->state = THREAD_BLOCKED;
    spinlock_release(&tid_lock);
    sched_yield();
    spinlock_acquire(&tid_lock);
  }
  /* SIGKILL ends the stop for this thread; the kill path terminates the
   * whole group, so siblings never need their marks cleared here. */
  current->job_stop_signal = 0;
  spinlock_release(&tid_lock);
}

bool jobctl_do_stop(struct thread *current, int sig) {
  uint32_t capacity = __atomic_load_n(&global_thread_count, __ATOMIC_ACQUIRE);
  struct thread **kick = capacity ? kmalloc_fallback(capacity * sizeof(*kick)) : NULL;
  uint32_t count = 0;

  spinlock_acquire(&tid_lock);
  /* POSIX: terminal-generated stops are discarded for an orphaned process
   * group, which has nobody left to continue it. SIGSTOP always stops. A
   * SIGCONT/SIGKILL that raced in ahead of us wins. */
  if ((sig != SIGSTOP && jobctl_pgrp_orphaned_locked(current->pgid, 0)) ||
      (current->pending_signals & (JOBCTL_CONT_BIT | JOBCTL_KILL_BIT))) {
    spinlock_release(&tid_lock);
    kfree(kick);
    return false;
  }
  struct thread *leader = current;
  for (struct thread *g = global_thread_list; g; g = g->global_next) {
    if (g->tgid != current->tgid || !jobctl_thread_live(g))
      continue;
    g->job_stop_signal = (uint8_t)sig;
    __atomic_store_n(&job_stop_ever_used, true, __ATOMIC_RELEASE);
    g->job_stop_reported = false;
    g->job_continued = false;
    if (g->tid == g->tgid)
      leader = g;
    if (g != current && kick && count < capacity)
      kick[count++] = g;
  }
  spinlock_release(&tid_lock);

  for (uint32_t i = 0; i < count; i++)
    signal_notify_thread(kick[i], sig);
  kfree(kick);

  signal_notify_parent_jobctl(leader, CLD_STOPPED, sig);
  jobctl_park(current);
  return true;
}

void jobctl_exit_orphan_check(struct thread *exiting) {
  if (!exiting)
    return;
  if (!__atomic_load_n(&job_stop_ever_used, __ATOMIC_ACQUIRE))
    return;
  enum { MAX_GROUPS = 16 };
  uint32_t groups[MAX_GROUPS];
  uint32_t candidates[MAX_GROUPS + 1];
  unsigned ncand = 0, ngroups = 0;

  spinlock_acquire(&tid_lock);
  /* Only a group that this very exit orphans is hung up. Its own group counts
   * only if this process was the link to the rest of the session: the group
   * of a session leader, which a whole desktop runs in, is orphaned from the
   * start, and one crashed program must not take the others with it. */
  struct thread *parent = exiting->parent;
  if (parent && jobctl_thread_live(parent) && parent->pgid != exiting->pgid &&
      parent->sid == exiting->sid)
    candidates[ncand++] = exiting->pgid;
  for (struct thread *owner = global_thread_list; owner; owner = owner->global_next) {
    if (owner->tgid != exiting->tgid)
      continue;
    for (struct thread *c = owner->children; c && ncand <= MAX_GROUPS;
         c = c->sibling_next) {
      /* Likewise for a child: this process linked it to the session only from
       * another group of the same session. */
      if (c->pgid == exiting->pgid || c->sid != exiting->sid)
        continue;
      bool seen = false;
      for (unsigned i = 0; i < ncand; i++)
        seen |= candidates[i] == c->pgid;
      if (!seen)
        candidates[ncand++] = c->pgid;
    }
  }
  for (unsigned i = 0; i < ncand && ngroups < MAX_GROUPS; i++) {
    uint32_t pgid = candidates[i];
    if (!pgid)
      continue;
    bool stopped = false;
    for (struct thread *t = global_thread_list; t; t = t->global_next) {
      if (t->pgid == pgid && t->tgid != exiting->tgid && t->job_stop_signal &&
          jobctl_thread_live(t)) {
        stopped = true;
        break;
      }
    }
    if (stopped && jobctl_pgrp_orphaned_locked(pgid, exiting->tgid))
      groups[ngroups++] = pgid;
  }
  spinlock_release(&tid_lock);

  for (unsigned i = 0; i < ngroups; i++) {
    kprintf("[JOBCTL] exit of pid %u orphaned stopped group %u: SIGHUP\n",
            exiting->tgid, groups[i]);
    signal_send_pgid(groups[i], SIGHUP);
    signal_send_pgid(groups[i], SIGCONT);
  }
}

/* One identity per terminal: the pty pair for a PTY slave, and a single
 * sentinel for every kernel console node (console, tty0, tty), which all
 * share console_termios. */
static const char jobctl_console_identity;

static const void *jobctl_tty_identity(struct vfs_node *node) {
  node = vfs_backing_node(node);
  if (!node)
    return NULL;
  if (fb_is_console_node(node))
    return &jobctl_console_identity;
  if (node->ioctl == pty_slave_ioctl)
    return node->device;
  return NULL;
}

int jobctl_tty_check(struct vfs_node *node, uint32_t fg_pgid, int sig) {
  struct thread *t = sched_get_current();
  if (!t || !t->ctty || !fg_pgid || t->pgid == fg_pgid ||
      !vfs_node_is_alive(t->ctty))
    return 0;
  const void *id = jobctl_tty_identity(node);
  if (!id || id != jobctl_tty_identity(t->ctty))
    return 0;

  uint64_t bit = 1ULL << (sig - 1);
  spinlock_acquire(&tid_lock);
  bool ignored = t->signal_handlers[sig - 1].sa_handler == (void *)SIG_IGN ||
                 (t->signal_mask & bit);
  bool orphaned = jobctl_pgrp_orphaned_locked(t->pgid, 0);
  uint32_t pgid = t->pgid;
  spinlock_release(&tid_lock);

  /* A background writer that ignores or blocks SIGTTOU may write; this is
   * how a shell takes the terminal back with tcsetpgrp() after a job stops.
   * A background reader that cannot be stopped gets EIO instead. */
  if (ignored)
    return sig == SIGTTIN ? -5 : 0;
  if (orphaned)
    return -5; // EIO
  signal_send_pgid(pgid, sig);
  return -512; // ERESTARTSYS: retried once the job is continued
}

int jobctl_tty_validate_pgrp(int user_pgrp, uint32_t *out) {
  struct thread *t = sched_get_current();
  if (!t)
    return -3;
  if (user_pgrp <= 0)
    return -22; // EINVAL
  uint32_t pgid = pid_namespace_global(t, (uint32_t)user_pgrp);
  if (!pgid)
    return -1; // EPERM: not visible here
  spinlock_acquire(&tid_lock);
  bool ok = jobctl_pgrp_in_session_locked(pgid, t->sid);
  spinlock_release(&tid_lock);
  if (!ok)
    return -1; // EPERM
  *out = pgid;
  return 0;
}
