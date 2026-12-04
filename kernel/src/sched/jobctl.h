#ifndef SCHED_JOBCTL_H
#define SCHED_JOBCTL_H

/*
 * POSIX job control: group stop/continue, orphaned process groups, and the
 * controlling-terminal access checks (SIGTTIN / SIGTTOU).
 *
 * Process-group and session membership live on every struct thread (pgid,
 * sid); a "process" is a thread group (tgid).  All *_locked helpers expect
 * tid_lock to be held.
 */

#include <stdbool.h>
#include <stdint.h>

struct thread;
struct vfs_node;

#define CLD_STOPPED 5
#define CLD_CONTINUED 6
#define SA_NOCLDSTOP 0x00000001

static inline bool jobctl_is_stop_signal(int sig) {
  return sig == 19 /* SIGSTOP */ || sig == 20 /* SIGTSTP */ ||
         sig == 21 /* SIGTTIN */ || sig == 22 /* SIGTTOU */;
}

/* True when no member of pgid has a parent in a different process group of
 * the same session.  Members of thread group ignore_tgid (an exiting
 * process) are treated as already gone; pass 0 to ignore nothing. */
bool jobctl_pgrp_orphaned_locked(uint32_t pgid, uint32_t ignore_tgid);

/* True when some live process in session sid has process group pgid. */
bool jobctl_pgrp_in_session_locked(uint32_t pgid, uint32_t sid);

/* Side effects of queueing sig on t's process: stop signals discard a
 * pending SIGCONT, and SIGCONT discards pending stop signals and resumes a
 * stopped group.  Returns true when it resumed a group; the caller must then
 * call jobctl_flush_continued() after releasing tid_lock. */
bool jobctl_signal_prepare_locked(struct thread *t, int sig);

/* Wakes the threads resumed by jobctl_signal_prepare_locked() and sends the
 * CLD_CONTINUED notifications.  Must be called without tid_lock. */
void jobctl_flush_continued(void);

/* Default action of a stop signal for the current thread: enters a group
 * stop, notifies the parent and parks until SIGCONT or SIGKILL.  Returns
 * false if the stop was discarded (orphaned process group). */
bool jobctl_do_stop(struct thread *current, int sig);

/* Parks the current thread while its group is stopped.  Called at every
 * return to user mode; returns immediately when no stop is in effect. */
void jobctl_park(struct thread *current);

/* Called by an exiting process before its children are reparented: process
 * groups it leaves orphaned that contain stopped members get SIGHUP and
 * SIGCONT, as POSIX requires. */
void jobctl_exit_orphan_check(struct thread *exiting);

/* Terminal access check for the current thread against the terminal of
 * node, whose foreground process group is fg_pgid (0 = none).  sig is
 * SIGTTIN for reads and SIGTTOU for writes / terminal-changing ioctls.
 * Returns 0 to proceed, -EIO, or -ERESTARTSYS after signalling the caller's
 * process group. */
int jobctl_tty_check(struct vfs_node *node, uint32_t fg_pgid, int sig);

/* Validates TIOCSPGRP: user_pgrp (as seen in the caller's PID namespace)
 * must name a process group in the caller's session.  On success stores the
 * global pgid in *out and returns 0, else -EINVAL / -EPERM. */
int jobctl_tty_validate_pgrp(int user_pgrp, uint32_t *out);

#endif
