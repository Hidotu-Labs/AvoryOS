#include <ascension/sched/capability.h>
extern bool ptrace_ever_used;
// Process syscall implementation.
#include "../../acpi/acpi.h"
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/arch/x86_64/gdt.h>
#include <ascension/cpu/fpu.h>
#include <ascension/cpu/msr.h>
#include "../../drivers/storage/nvme.h"
#include "../../drivers/net/e1000.h"
#include "../../drivers/timer/rtc.h"
#include "../../hal/hal.h"
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/numa.h>
#include <ascension/mm/pcid.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vma.h>
#include <ascension/mm/vmm.h>

#include <ascension/sched/cputime.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/jobctl.h>
#include <ascension/sched/namespace.h>
#include <ascension/sched/pid_namespace.h>
#include <ascension/sched/seccomp.h>
#include <ascension/sched/net_namespace.h>
#include "../../include/arch/uaccess.h"
#include <ascension/fs/mount_namespace.h>
#include <ascension/sched/wait.h>
#include "../../smp/smp.h"
#include <ascension/syscalls/sys_io_shared.h>
#include <ascension/syscalls/syscall.h>
#include <ascension/syscalls/sysdiag.h>
#define TSC_PROBES_ENABLE
#include "../../lib/tsc.h"
#include <stdint.h>
#include <stddef.h>
#ifdef LINUXKPI_LINUX_IMPORTED
#include <linuxkpi/native_pci.h>
#endif

#include <ascension/syscalls/sys_process_internal.h>

extern spinlock_t tid_lock;
extern struct thread *global_thread_list;

#define WNOHANG 1
#define WUNTRACED 2
#define WCONTINUED 8
#define __WNOTHREAD 0x20000000

static uint64_t sys_wait4(uint64_t pid, uint64_t wstatus_ptr, uint64_t options,
                          uint64_t rusage, uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  struct thread *current = sched_get_current();
  if (!current)
    return (uint64_t)-10; // ECHILD

  if (wstatus_ptr != 0 && !is_user_range((const void *)wstatus_ptr, sizeof(int)))
    return (uint64_t)-14;
  if (rusage != 0 && !is_user_range((const void *)rusage, sizeof(struct rusage)))
    return (uint64_t)-14;

  int target_pid = (int)pid;

  while (1) {
    bool has_matching_children = false;
    struct thread *zombie = NULL;
    struct thread *zombie_owner = NULL;
    struct thread *tracee_parent_wake = NULL;
    struct rusage kru;
    uint32_t stopped_tid = 0;
    int stopped_status = 0;
    uint32_t exited_tid = 0;
    int exited_status = 0;
    bool should_block = false;

    spinlock_acquire(&tid_lock);
    /* Clear the flag now that we hold the lock and are about to rescan.
     * This prevents a spurious re-block if a wakeup arrived between our
     * last sched_yield() return and this spinlock_acquire(). */
    current->waiting_for_child = false;
    struct thread *owner = (options & __WNOTHREAD) ? current : global_thread_list;
    while (owner) {
      if (owner->tgid != current->tgid) {
        owner = owner->global_next;
        continue;
      }

      struct thread *t = owner->children;
      while (t) {
        bool matches = false;
        if (target_pid == -1) {
          matches = true;
        } else if (target_pid > 0) {
          if (pid_namespace_tid(current, t) == (uint32_t)target_pid)
            matches = true;
        } else if (target_pid == 0) {
          if (t->pgid == current->pgid)
            matches = true;
        } else { // target_pid < -1
          if (pid_namespace_visible_locked(current, t->pgid) == (uint32_t)(-target_pid))
            matches = true;
        }

        if (matches) {
          has_matching_children = true;
          /* Job-control state changes are reported once each, without
           * reaping: WIFSTOPPED (sig << 8 | 0x7f), WIFCONTINUED (0xffff). */
          bool live = !sched_thread_is_zombie(t) && t->state != THREAD_DEAD;
          if ((options & WUNTRACED) && live && t->job_stop_signal &&
              !t->job_stop_reported) {
            stopped_tid = pid_namespace_tid(current, t);
            stopped_status = (t->job_stop_signal << 8) | 0x7f;
            t->job_stop_reported = true;
            if (rusage != 0)
              process_fill_thread_rusage(t, &kru, false);
            break;
          }
          if ((options & WCONTINUED) && live && t->job_continued) {
            stopped_tid = pid_namespace_tid(current, t);
            stopped_status = 0xffff;
            t->job_continued = false;
            if (rusage != 0)
              process_fill_thread_rusage(t, &kru, false);
            break;
          }
          if (sched_thread_is_zombie(t) &&
              (!t->tracer_tid || t->tracer_tid == current->tid)) {
            zombie = t;
            zombie_owner = owner;

            // Unlink from its owning thread list while holding the lock.
            if (zombie_owner->children == zombie) {
              zombie_owner->children = zombie->sibling_next;
            } else {
              struct thread *p = zombie_owner->children;
              while (p && p->sibling_next != zombie)
                p = p->sibling_next;
              if (p)
                p->sibling_next = zombie->sibling_next;
            }
            break;
          }
        }
        t = t->sibling_next;
      }

      if (zombie || stopped_tid || (options & __WNOTHREAD))
        break;
      owner = owner->global_next;
    }
    /* A ptrace tracer may wait for a tracee that is not its child. These
     * reports are stop events: they never unlink or reap the target. */
    if (!zombie && !stopped_tid &&
        __atomic_load_n(&ptrace_ever_used, __ATOMIC_ACQUIRE)) {
      for (struct thread *t = global_thread_list; t; t = t->global_next) {
        if (t->tracer_tid != current->tid)
          continue;
        uint32_t visible = pid_namespace_tid(current, t);
        bool matches = target_pid == -1 ||
                       (target_pid > 0 && visible == (uint32_t)target_pid) ||
                       (target_pid == 0 && t->pgid == current->pgid) ||
                       (target_pid < -1 &&
                        pid_namespace_visible_locked(current, t->pgid) ==
                            (uint32_t)(-target_pid));
        if (!matches)
          continue;
        has_matching_children = true;
        if ((t->state == THREAD_ZOMBIE || t->state == THREAD_DEAD) &&
            !t->ptrace_exit_waited) {
          exited_tid = visible;
          exited_status = t->termination_signal ? t->termination_signal :
                          (t->exit_status & 0xFF) << 8;
          t->ptrace_exit_waited = true;
          t->tracer_tid = 0;
          tracee_parent_wake = t->parent;
          if (rusage != 0)
            process_fill_thread_rusage(t, &kru, false);
          break;
        }
        if (t->ptrace_stopped && !t->ptrace_stop_waited) {
          int sig = t->ptrace_stop_signal;
          if (t->ptrace_stop_event == 0 && t->ptrace_syscall_trace &&
              (t->ptrace_options & 1ULL))
            sig |= 0x80;
          stopped_status = ((t->ptrace_stop_event & 0xffff) << 16) |
                           ((sig & 0xff) << 8) | 0x7f;
          stopped_tid = visible;
          t->ptrace_stop_waited = true;
          if (rusage != 0)
            process_fill_thread_rusage(t, &kru, false);
          break;
        }
      }
    }
    /* Publish BLOCKED while child exit is excluded from publishing ZOMBIE.
     * Keep waiting_for_child set until we re-check under the lock so we
     * cannot miss a wakeup that fires between sched_yield() returning and
     * the next spinlock_acquire at the top of the loop. */
    bool interrupted = thread_has_pending_signal(current);
    if (!zombie && !stopped_tid && !exited_tid && has_matching_children &&
        !(options & WNOHANG) && !interrupted) {
      current->waiting_for_child = true;
      current->state = THREAD_BLOCKED;
      should_block = true;
    }
    spinlock_release(&tid_lock);

    if (zombie) {
      if (wstatus_ptr != 0) {
        int status = zombie->termination_signal ? zombie->termination_signal :
                     (zombie->exit_status & 0xFF) << 8;
        if (copy_to_user((void *)wstatus_ptr, &status, sizeof(status)) != 0) {
          spinlock_acquire(&tid_lock);
          zombie->sibling_next = current->children;
          current->children = zombie;
          spinlock_release(&tid_lock);
          current->waiting_for_child = false;
          return (uint64_t)-14;
        }
      }
      if (rusage != 0) {
        process_fill_thread_rusage(zombie, &kru, true);
        if (copy_to_user((void *)rusage, &kru, sizeof(kru)) != 0) {
          spinlock_acquire(&tid_lock);
          zombie->sibling_next = current->children;
          current->children = zombie;
          spinlock_release(&tid_lock);
          current->waiting_for_child = false;
          return (uint64_t)-14;
        }
      }
      uint32_t reaped_pid = pid_namespace_tid(current, zombie);

      // Destruction must wait until the exiting child has switched off its
      // kernel stack.  On SMP the awakened parent can run concurrently with
      // process_do_exit(), so direct reaping here would free a live stack.
      TSC_BEGIN(wait4_reap);
      sched_cputime_add_child(current, zombie);
      sched_queue_reap_and_wait(zombie);
      TSC_END(wait4_reap);

      current->waiting_for_child = false;
      return (uint64_t)reaped_pid;
    }

    if (stopped_tid) {
      if (wstatus_ptr != 0 &&
          copy_to_user((void *)wstatus_ptr, &stopped_status, sizeof(stopped_status)) != 0) {
        current->waiting_for_child = false;
        return (uint64_t)-14;
      }
      if (rusage != 0 &&
          copy_to_user((void *)rusage, &kru, sizeof(kru)) != 0) {
        current->waiting_for_child = false;
        return (uint64_t)-14;
      }
      current->waiting_for_child = false;
      return (uint64_t)stopped_tid;
    }

    if (exited_tid) {
      if (tracee_parent_wake && tracee_parent_wake->waiting_for_child)
        sched_wakeup(tracee_parent_wake);
      if (wstatus_ptr != 0 &&
          copy_to_user((void *)wstatus_ptr, &exited_status, sizeof(exited_status)) != 0) {
        current->waiting_for_child = false;
        return (uint64_t)-14;
      }
      if (rusage != 0 &&
          copy_to_user((void *)rusage, &kru, sizeof(kru)) != 0) {
        current->waiting_for_child = false;
        return (uint64_t)-14;
      }
      current->waiting_for_child = false;
      return (uint64_t)exited_tid;
    }

    if (!has_matching_children) {
      current->waiting_for_child = false;
      return (uint64_t)-10; // ECHILD
    }

    // WNOHANG: return 0 immediately if no zombie found
    if (options & WNOHANG) {
      current->waiting_for_child = false;
      return 0;
    }

    /* PTRACE_ATTACH queues SIGSTOP rather than ptrace_stop_pending. A tracer
     * can itself be the child we're waiting for. Deliver the pending stop
     * at syscall return before parking again. */
    if (interrupted)
      return (uint64_t)-512; // ERESTARTSYS

    // Block and wait for a child to exit.
    // Note: waiting_for_child stays true across sched_yield() so that a
    // wakeup arriving while we are off-CPU is not lost.  It is cleared only
    // at the top of the next iteration once we hold tid_lock again and can
    // safely inspect the child list.
    if (should_block) {
      /* No timed rescan: every child state change wakes a waiter decided
       * under tid_lock, the same lock BLOCKED was published under.  The old
       * 20 ms poll covered exiting tasks that were preempted after publishing
       * their zombie and never ran their parent wake (fixed with
       * exit_finishing in process_do_exit). */
      sched_yield();
      /* waiting_for_child is cleared at the top of the next loop iteration
       * after we reacquire tid_lock and rescan — do NOT clear it here. */
    }
  }
}

/* ── waitid (syscall 247) ──────────────────────────────────────────────────
 * int waitid(idtype_t idtype, id_t id, siginfo_t *infop, int options,
 * idtype values (POSIX / Linux):
 *   P_ALL   = 0  – wait for any child
 *   P_PID   = 1  – wait for specific pid
 *   P_PGID  = 2  – wait for any child in process group `id`
 *   P_PIDFD = 3  – wait for process referred to by pidfd
 *
 * We fill a minimal siginfo_t sufficient for glibc/musl to function.
 */
#define P_ALL   0
#define P_PID   1
#define P_PGID  2
#define P_PIDFD 3

#define WEXITED   4
#define WSTOPPED  2
#define WNOWAIT   0x01000000

/* siginfo_t layout – only the fields we need */
struct k_siginfo_child {
  int      si_signo;   /* always SIGCHLD = 17 */
  int      si_errno;
  int      si_code;    /* CLD_EXITED=1, CLD_KILLED=2 */
  int      _pad0;
  uint32_t si_pid;
  uint32_t si_uid;
  int      si_status;  /* exit code or signal */
  int      _pad1;
};
/* i386 siginfo has no padding before si_pid: pack the fields for compat. */
static int waitid_copy_siginfo(uint64_t ptr, const struct k_siginfo_child *si) {
  struct thread *t = sched_get_current();
  if (t && t->seccomp_compat_dispatch) {
    int32_t c[6] = {si->si_signo, si->si_errno, si->si_code,
                    (int32_t)si->si_pid, (int32_t)si->si_uid, si->si_status};
    return copy_to_user((void *)ptr, c, sizeof(c));
  }
  return copy_to_user((void *)ptr, si, sizeof(*si));
}
#define CLD_EXITED 1
#define CLD_KILLED 2
#define CLD_TRAPPED 4

static uint64_t sys_waitid(uint64_t idtype_val, uint64_t id_val,
                           uint64_t infop_ptr, uint64_t options,
                           uint64_t rusage, uint64_t a5) {
  (void)a5;

  struct thread *current = sched_get_current();
  if (!current)
    return (uint64_t)-10; // ECHILD

  if (rusage != 0 && !is_user_range((const void *)rusage, sizeof(struct rusage)))
    return (uint64_t)-14;

  int idtype = (int)idtype_val;
  uint32_t id = (uint32_t)id_val;
  uint32_t target_pid = id;

  if (idtype == P_PIDFD) {
    if (process_pidfd_target(current, id, &target_pid) < 0)
      return (uint64_t)-9; // EBADF
  }

  /* At least one of WEXITED/WSTOPPED/WCONTINUED must be requested */
  if (!(options & (WEXITED | WSTOPPED | WCONTINUED)))
    return (uint64_t)-22; // EINVAL

  while (1) {
    bool has_matching_children = false;
    struct thread *zombie = NULL;
    struct thread *zombie_owner = NULL;
    struct thread *ptrace_stopped = NULL;
    struct thread *tracee_parent_wake = NULL;
    struct rusage kru;
    uint32_t job_pid = 0, job_uid = 0;
    int job_code = 0, job_status = 0;
    uint32_t ptrace_pid = 0, ptrace_uid = 0;
    int ptrace_signal = 0;
    bool ptrace_exited = false;
    uint32_t ptrace_exit_pid = 0, ptrace_exit_uid = 0;
    int ptrace_exit_status = 0, ptrace_exit_code = 0;
    bool should_block = false;

    spinlock_acquire(&tid_lock);
    /* Clear here under the lock so a wakeup between yield-return and this
     * acquire is not missed — same pattern as sys_wait4. */
    current->waiting_for_child = false;

    /* Search every thread in this process's thread group for matching children */
    for (struct thread *owner = global_thread_list; owner;
         owner = owner->global_next) {
      if (owner->tgid != current->tgid)
        continue;

      for (struct thread *t = owner->children; t; t = t->sibling_next) {
        if (t->tgid == current->tgid)
          continue; /* Threads in this group are not waitable children. */
        bool matches = false;
        switch (idtype) {
        case P_ALL:   matches = true; break;
        case P_PID:   matches = (pid_namespace_tid(current, t) == id); break;
        case P_PGID:  matches = (id ? pid_namespace_visible_locked(current, t->pgid) == id : t->pgid == current->pgid); break;
        case P_PIDFD: matches = (t->tid == target_pid || t->tgid == target_pid); break;
        default:
          spinlock_release(&tid_lock);
          return (uint64_t)-22; // EINVAL
        }

        if (!matches)
          continue;

        has_matching_children = true;

        bool live = !sched_thread_is_zombie(t) && t->state != THREAD_DEAD;
        if ((options & WSTOPPED) && live && t->job_stop_signal &&
            !t->job_stop_reported) {
          job_code = CLD_STOPPED;
          job_status = t->job_stop_signal;
        } else if ((options & WCONTINUED) && live && t->job_continued) {
          job_code = CLD_CONTINUED;
          job_status = SIGCONT;
        }
        if (job_code) {
          job_pid = pid_namespace_tid(current, t);
          job_uid = t->uid;
          if (rusage != 0)
            process_fill_thread_rusage(t, &kru, false);
          if (!(options & WNOWAIT)) {
            if (job_code == CLD_STOPPED)
              t->job_stop_reported = true;
            else
              t->job_continued = false;
          }
          break;
        }

        if ((options & WEXITED) && sched_thread_is_zombie(t) &&
            (!t->tracer_tid || t->tracer_tid == current->tid)) {
          zombie = t;
          zombie_owner = owner;

          /* Unlink from parent's children list while still holding tid_lock */
          if (!(options & WNOWAIT)) {
            if (zombie_owner->children == zombie) {
              zombie_owner->children = zombie->sibling_next;
            } else {
              struct thread *p = zombie_owner->children;
              while (p && p->sibling_next != zombie)
                p = p->sibling_next;
              if (p)
                p->sibling_next = zombie->sibling_next;
            }
          }
          break;
        }
      }
      if (zombie || job_code)
        break;
    }

    if ((options & WSTOPPED) && !job_code &&
        __atomic_load_n(&ptrace_ever_used, __ATOMIC_ACQUIRE)) {
      for (struct thread *t = global_thread_list; t; t = t->global_next) {
        if (t->tracer_tid != current->tid)
          continue;
        uint32_t visible = pid_namespace_tid(current, t);
        bool matches = false;
        switch (idtype) {
        case P_ALL: matches = true; break;
        case P_PID: matches = visible == id; break;
        case P_PGID:
          matches = id ? pid_namespace_visible_locked(current, t->pgid) == id
                       : t->pgid == current->pgid;
          break;
        case P_PIDFD: matches = t->tid == target_pid || t->tgid == target_pid; break;
        default: break;
        }
        if (!matches)
          continue;
        has_matching_children = true;
        if (t->ptrace_stopped && !t->ptrace_stop_waited) {
          ptrace_stopped = t;
          ptrace_pid = visible;
          ptrace_uid = t->uid;
          ptrace_signal = t->ptrace_stop_signal;
          if (rusage != 0)
            process_fill_thread_rusage(t, &kru, false);
          if (!(options & WNOWAIT))
            t->ptrace_stop_waited = true;
          break;
        }
      }
    }

    if ((options & WEXITED) && !ptrace_stopped && !job_code &&
        __atomic_load_n(&ptrace_ever_used, __ATOMIC_ACQUIRE)) {
      for (struct thread *t = global_thread_list; t; t = t->global_next) {
        if (t->tracer_tid != current->tid || t->ptrace_exit_waited ||
            (t->state != THREAD_ZOMBIE && t->state != THREAD_DEAD))
          continue;
        uint32_t visible = pid_namespace_tid(current, t);
        bool matches = false;
        switch (idtype) {
        case P_ALL: matches = true; break;
        case P_PID: matches = visible == id; break;
        case P_PGID:
          matches = id ? pid_namespace_visible_locked(current, t->pgid) == id
                       : t->pgid == current->pgid;
          break;
        case P_PIDFD: matches = t->tid == target_pid || t->tgid == target_pid; break;
        default: break;
        }
        if (!matches)
          continue;
        has_matching_children = true;
        ptrace_exited = true;
        ptrace_exit_pid = visible;
        ptrace_exit_uid = t->uid;
        ptrace_exit_status = t->termination_signal ? t->termination_signal :
                             (t->exit_status & 0xff);
        ptrace_exit_code = t->termination_signal ? CLD_KILLED : CLD_EXITED;
        if (rusage != 0)
          process_fill_thread_rusage(t, &kru, false);
        if (!(options & WNOWAIT)) {
          t->ptrace_exit_waited = true;
          t->tracer_tid = 0;
          tracee_parent_wake = t->parent;
        }
        break;
      }
    }

    bool interrupted = thread_has_pending_signal(current);
    if (!zombie && !ptrace_stopped && !ptrace_exited && !job_code &&
        has_matching_children && !(options & WNOHANG) && !interrupted) {
      current->waiting_for_child = true;
      current->state = THREAD_BLOCKED;
      should_block = true;
    }

    spinlock_release(&tid_lock);

    if (zombie) {
      /* Fill in the siginfo_t if the caller supplied a buffer */
      if (infop_ptr) {
        struct k_siginfo_child si;
        memset(&si, 0, sizeof(si));
        si.si_signo  = 17; /* SIGCHLD */
        si.si_errno  = 0;
        si.si_code   = zombie->termination_signal ? 2 /* CLD_KILLED */ : CLD_EXITED;
        si.si_pid    = pid_namespace_tid(current, zombie);
        si.si_uid    = (uint32_t)zombie->uid;
        si.si_status = zombie->termination_signal ? zombie->termination_signal :
                        zombie->exit_status & 0xFF;
        if (waitid_copy_siginfo(infop_ptr, &si) != 0) {
          if (!(options & WNOWAIT)) {
            spinlock_acquire(&tid_lock);
            zombie->sibling_next = current->children;
            current->children = zombie;
            spinlock_release(&tid_lock);
          }
          current->waiting_for_child = false;
          return (uint64_t)-14;
        }
      }
      if (rusage != 0) {
        process_fill_thread_rusage(zombie, &kru, true);
        if (copy_to_user((void *)rusage, &kru, sizeof(kru)) != 0) {
          if (!(options & WNOWAIT)) {
            spinlock_acquire(&tid_lock);
            zombie->sibling_next = current->children;
            current->children = zombie;
            spinlock_release(&tid_lock);
          }
          current->waiting_for_child = false;
          return (uint64_t)-14;
        }
      }

      if (!(options & WNOWAIT) && zombie_owner && zombie_owner->tgid == current->tgid) {
        /* Consume the zombie – wait until child is truly off-CPU first */
        sched_cputime_add_child(current, zombie);
        sched_queue_reap_and_wait(zombie);
      }

      current->waiting_for_child = false;
      return 0; /* waitid returns 0 on success, not the pid */
    }

    if (job_code) {
      if (infop_ptr) {
        struct k_siginfo_child si;
        memset(&si, 0, sizeof(si));
        si.si_signo = SIGCHLD;
        si.si_code = job_code;
        si.si_pid = job_pid;
        si.si_uid = job_uid;
        si.si_status = job_status;
        if (waitid_copy_siginfo(infop_ptr, &si) != 0) {
          current->waiting_for_child = false;
          return (uint64_t)-14;
        }
      }
      if (rusage != 0 &&
          copy_to_user((void *)rusage, &kru, sizeof(kru)) != 0) {
        current->waiting_for_child = false;
        return (uint64_t)-14;
      }
      current->waiting_for_child = false;
      return 0;
    }

    if (ptrace_stopped) {
      if (infop_ptr) {
        struct k_siginfo_child si;
        memset(&si, 0, sizeof(si));
        si.si_signo = 17;
        si.si_code = CLD_TRAPPED;
        si.si_pid = ptrace_pid;
        si.si_uid = ptrace_uid;
        si.si_status = ptrace_signal;
        if (waitid_copy_siginfo(infop_ptr, &si) != 0) {
          current->waiting_for_child = false;
          return (uint64_t)-14;
        }
      }
      if (rusage != 0 &&
          copy_to_user((void *)rusage, &kru, sizeof(kru)) != 0) {
        current->waiting_for_child = false;
        return (uint64_t)-14;
      }
      current->waiting_for_child = false;
      return 0;
    }

    if (ptrace_exited) {
      if (infop_ptr) {
        struct k_siginfo_child si;
        memset(&si, 0, sizeof(si));
        si.si_signo = 17;
        si.si_code = ptrace_exit_code;
        si.si_pid = ptrace_exit_pid;
        si.si_uid = ptrace_exit_uid;
        si.si_status = ptrace_exit_status;
        if (waitid_copy_siginfo(infop_ptr, &si) != 0) {
          current->waiting_for_child = false;
          return (uint64_t)-14;
        }
      }
      if (rusage != 0 &&
          copy_to_user((void *)rusage, &kru, sizeof(kru)) != 0) {
        current->waiting_for_child = false;
        return (uint64_t)-14;
      }
      if (tracee_parent_wake && tracee_parent_wake->waiting_for_child)
        sched_wakeup(tracee_parent_wake);
      current->waiting_for_child = false;
      return 0;
    }

    if (!has_matching_children) {
      current->waiting_for_child = false;
      return (uint64_t)-10; // ECHILD
    }

    if (options & WNOHANG) {
      /* No zombie yet; zero out siginfo_t per POSIX/Linux specification */
      if (infop_ptr) {
        struct k_siginfo_child si;
        memset(&si, 0, sizeof(si));
        if (waitid_copy_siginfo(infop_ptr, &si) != 0) {
          current->waiting_for_child = false;
          return (uint64_t)-14;
        }
      }
      current->waiting_for_child = false;
      return 0;
    }

    if (interrupted)
      return (uint64_t)-512; // ERESTARTSYS

    if (should_block) {
      /* BLOCKED and waiting_for_child were published under tid_lock, so the
       * child's exit wakes us even before this entry is queued.  Do not store
       * BLOCKED again here: that overwrote a wake landing in between. */
      wait_queue_entry_t pidfd_entry;
      pidfd_entry.thread = current;
      pidfd_entry.next = NULL;
      pidfd_entry.wq = NULL;
      pidfd_entry.thread_next = NULL;
      pidfd_entry.thread_prev = NULL;
      bool on_pidfd_wq = false;

      if (idtype == P_PIDFD) {
        wait_queue_add(process_pidfd_wait_queue(), &pidfd_entry);
        on_pidfd_wq = true;
      }

      sched_yield();

      if (on_pidfd_wq) {
        wait_queue_remove(process_pidfd_wait_queue(), &pidfd_entry);
        if (current->state == THREAD_BLOCKED)
          current->state = THREAD_RUNNING;
      }
      /* waiting_for_child stays set — cleared at top of next iteration
       * after we reacquire tid_lock, same as sys_wait4. */
    }
  }
}


void syscall_register_process_wait(void) {
  syscall_register(SYS_WAIT4, sys_wait4);
  syscall_register(SYS_WAITID, sys_waitid);
}

