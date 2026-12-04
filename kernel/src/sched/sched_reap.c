#include "sched.h"
#define TSC_PROBES_ENABLE
#include "../lib/tsc.h"
#include "sched_internal.h"
#include "namespace.h"
#include "seccomp.h"
#include "pid_namespace.h"
#include "net_namespace.h"
#include "user_namespace.h"
#include "../fs/mount_namespace.h"
#include "../lib/string.h"
#include "wait.h"
#include "hal/hal.h"
#include "../apic/lapic.h"
#include "../apic/lapic_timer.h"
#include "../console/klog.h"
#include "../cpu/fpu.h"
#include "../fs/procfs.h"
#include "../fs/vfs.h"
#include "../socket/epoll.h"
#include "../lock/spinlock.h"
#include "../mm/heap.h"
#include "../mm/pcid.h"
#include "../mm/pmm.h"
#include "../mm/vmm.h"
#include "../smp/cpu.h"

// Futex waiter records are stack-resident and must be detached before a
// forced-exit thread stack is released.
bool futex_remove_thread_waiters(struct thread *thread);

// Wakes poll()/waitid(P_PIDFD) waiters; see sys_process.c.
void pidfd_wake_waiters(void);

// Threads in a CLONE_THREAD group are not wait4() children. Queue them for
// destruction after they have switched off their kernel stacks.
static struct thread *reap_queue = NULL;
static struct thread *reap_queue_tail = NULL;
static spinlock_t reap_queue_lock = SPINLOCK_INIT;
static spinlock_t reap_worker_lock = SPINLOCK_INIT;

/* Caller holds reap_queue_lock. Keep an in-flight victim visible for a later
 * pass without taking a runqueue lock inside the global reap-queue critical
 * section. */
static void sched_reap_append_locked(struct thread *t) {
  t->reap_next = NULL;
  if (!reap_queue) {
    reap_queue = reap_queue_tail = t;
    return;
  }
  reap_queue_tail->reap_next = t;
  reap_queue_tail = t;
}

void sched_queue_reap(struct thread *t) {
  if (!t || t->is_idle)
    return;

  spinlock_acquire(&reap_queue_lock);
  /* Exit, remote termination, and group teardown can all converge on the
   * same thread. A duplicate queue link becomes a dangling pointer after the
   * first reaper frees the thread and can corrupt unrelated scheduler lists. */
  if (__atomic_load_n(&t->reap_queued, __ATOMIC_RELAXED)) {
    spinlock_release(&reap_queue_lock);
    return;
  }
  __atomic_store_n(&t->reap_queued, true, __ATOMIC_RELAXED);
  t->reap_next = reap_queue;
  reap_queue = t;
  if (!reap_queue_tail)
    reap_queue_tail = t;
  spinlock_release(&reap_queue_lock);
}

void sched_queue_reap_and_wait(struct thread *t) {
  if (!t || t->is_idle)
    return;

  sched_queue_reap(t);

  for (;;) {
    sched_yield();

    spinlock_acquire(&reap_worker_lock);
    spinlock_acquire(&reap_queue_lock);
    bool pending = false;
    for (struct thread *it = reap_queue; it; it = it->reap_next) {
      if (it == t) {
        pending = true;
        break;
      }
    }
    spinlock_release(&reap_queue_lock);
    spinlock_release(&reap_worker_lock);

    if (!pending)
      return;
  }
}

void sched_process_reap_queue(struct thread *prev) {
  if (__atomic_load_n(&reap_queue, __ATOMIC_RELAXED) != NULL &&
      spinlock_try_acquire(&reap_worker_lock)) {
    /* Bound this pass to the queue snapshot. Producers may enqueue more work
     * concurrently, but that work can be handled by the next scheduler pass. */
    size_t budget = 0;
    spinlock_acquire(&reap_queue_lock);
    for (struct thread *it = reap_queue; it; it = it->reap_next)
      budget++;
    spinlock_release(&reap_queue_lock);

    while (budget--) {
      struct thread *victim = NULL;
      spinlock_acquire(&reap_queue_lock);
      struct thread **link = &reap_queue;
      struct thread *previous = NULL;
      while (*link) {
        if (*link != prev) {
          victim = *link;
          *link = victim->reap_next;
          if (reap_queue_tail == victim)
            reap_queue_tail = previous;
          victim->reap_next = NULL;
          break;
        }
        previous = *link;
        link = &(*link)->reap_next;
      }
      spinlock_release(&reap_queue_lock);

      if (!victim)
        break;

      /* sched_prepare_thread_reap() takes the owning CPU's runqueue lock.
       * Never wait for it while holding reap_queue_lock: idle orphan scans
       * enqueue while holding tid_lock, and this nesting can pin every CPU in
       * a tid_lock -> reap_queue_lock -> runqueue_lock chain. */
      if (!sched_prepare_thread_reap(victim)) {
        spinlock_acquire(&reap_queue_lock);
        sched_reap_append_locked(victim);
        spinlock_release(&reap_queue_lock);
        continue;
      }

      if (!sched_reap_thread(victim)) {
        /* Keep the in-flight queue flag set, but put this victim back for a
         * later scheduler pass. The wake-claim owner must get CPU time before
         * its target can be released. */
        spinlock_acquire(&reap_queue_lock);
        sched_reap_append_locked(victim);
        spinlock_release(&reap_queue_lock);
        break;
      }
    }
    spinlock_release(&reap_worker_lock);
  }

  /* The deferred-mm backlog safety net used to run here, but this runs inside
   * sched_schedule() with interrupts masked: tearing down a multi-GiB address
   * space took ~3 s with IF=0, so the CPU never acked TLB shootdown IPIs and
   * the initiator spun with shootdown_lock held (desktop froze, "cpu 0 stopped
   * taking timer ticks", TLB SLOW ack wait=3255ms).  It now lives in
   * sched_drain_defer_backlog(), called from the yield path with IF=1. */
  (void)0;
}

/* Backlog safety net for the deferred mm teardown: normally the idle CPUs
 * drain faster than producers queue.  If every core is busy, drain a few nodes
 * from a voluntary yield of a still-runnable thread, with interrupts enabled
 * so this CPU keeps answering shootdown/probe IPIs and timer ticks.  One CPU
 * at a time; the >64 threshold keeps wait4's reap loop from paying for a
 * teardown it queued microseconds ago. */
void sched_drain_defer_backlog(void) {
  static uint32_t busy;
  if (vmm_defer_pending() <= VMM_DEFER_INLINE_BACKLOG || !hal_irq_enabled())
    return;
  struct cpu_info *cpu = cpu_get_current();
  struct thread *cur = cpu ? cpu->current_thread : NULL;
  if (!cur || cur->is_idle || cur->state != THREAD_RUNNING)
    return;
  uint32_t expect = 0;
  if (!__atomic_compare_exchange_n(&busy, &expect, 1, false, __ATOMIC_ACQUIRE,
                                   __ATOMIC_RELAXED))
    return;
  vmm_defer_drain(VMM_DEFER_INLINE_NODES);
  __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
}
bool sched_reap_thread(struct thread *t) {
  if (!t || t->is_idle)
    return true;

  klog_debug_puts("[REAP] Reaping thread ");
  klog_debug_uint64(t->tid);
  klog_debug_puts("\n");

  if (!futex_remove_thread_waiters(t))
    return false;
  klog_debug_puts("[REAP] Step 1: remove from lists\n");
  TSC_BEGIN(reap_lists);
  uint32_t reap_tgid = t->tgid ? t->tgid : t->tid;
  spinlock_acquire(&tid_lock);

  /* Signal delivery pins use the same lifetime count and are acquired while
   * holding tid_lock. Recheck under that lock to close the race with a signal
   * sender that started after futex waiters were detached. */
  if (__atomic_load_n(&t->futex_wake_claims, __ATOMIC_ACQUIRE) != 0) {
    spinlock_release(&tid_lock);
    TSC_END(reap_lists);
    return false;
  }

  /* Keep process clocks monotonic when a joined thread leaves the list.
   * Transfer to any remaining member, since the leader can exit first. */
  for (struct thread *member = global_thread_list; member;
       member = member->global_next) {
    if (member != t && (member->tgid ? member->tgid : member->tid) == reap_tgid) {
      member->reaped_user_ms += t->reaped_user_ms +
          __atomic_load_n(&t->runtime_user_ms, __ATOMIC_RELAXED);
      member->reaped_system_ms += t->reaped_system_ms +
          __atomic_load_n(&t->runtime_system_ms, __ATOMIC_RELAXED);
      break;
    }
  }

  // 1.5 Remove from global thread list in O(1)
  if (t->global_prev) {
    t->global_prev->global_next = t->global_next;
  } else if (global_thread_list == t) {
    global_thread_list = t->global_next;
  }
  if (t->global_next) {
    t->global_next->global_prev = t->global_prev;
  }
  t->global_prev = NULL;
  t->global_next = NULL;
  __atomic_sub_fetch(&global_thread_count, 1, __ATOMIC_RELAXED);
  sched_free_tid_locked(t->tid);

  // 1.75 Remove from parent's children list
  bool parent_is_live = false;
  if (t->parent) {
    for (struct thread *it = global_thread_list; it; it = it->global_next) {
      if (it == t->parent) {
        parent_is_live = true;
        break;
      }
    }
  }
  if (parent_is_live) {
    if (t->parent->children == t) {
      t->parent->children = t->sibling_next;
    } else {
      struct thread *p = t->parent->children;
      while (p && p->sibling_next != t)
        p = p->sibling_next;
      if (p)
        p->sibling_next = t->sibling_next;
    }
  }

  // exit_group can reap related clone threads in any order. Clear every
  // surviving back-pointer before the thread object is freed.
  for (struct thread *it = global_thread_list; it; it = it->global_next) {
    if (it->parent == t) {
      it->parent = NULL;
      it->sibling_next = NULL;
    }
  }
  t->parent = NULL;
  t->children = NULL;
  t->sibling_next = NULL;
  spinlock_release(&tid_lock);
  TSC_END(reap_lists);

  /* The successful tid_lock removal above closes both signal-pin producers:
   * new senders can no longer find this thread, and existing senders drained
   * before it was unlinked. Futex waiters were detached above. It is now safe
   * to dismantle queues and resources without a concurrent wake using them. */
  wait_queue_cleanup_thread(t);
  epoll_release_thread(t);
  /* A thread killed mid-write may own a journal transaction (kill -9 of a
   * game group while a worker holds it). The wait-queue cleanup above cannot
   * release the transaction lock, so without this the mount wedges forever
   * and every later writer spins on 5 s warnings. */
  {
    extern void ext2_release_inflight_writes(uint32_t tid);
    extern void ext3_journal_release_owner(uint32_t tid);
    ext2_release_inflight_writes(t->tid);
    ext3_journal_release_owner(t->tid);
  }

  /* The reap-queue claimant checked terminal state and detached the thread
   * from its runqueue while holding the owning CPU's queue_lock. */
  remove_from_runqueue(t);
  sched_itimer_disarm(t);

  {
    extern void posix_timer_delete_process(uint32_t tgid);
    posix_timer_delete_process(reap_tgid);
  }

  /* Monitoring tools poll /proc continuously. Drop the cached PID tree
   * after the task has been removed from global lookup. */
  procfs_release_pid_dir(t->tid);

  // 3. Free fork_ctx (saved register state)
  klog_debug_puts("[REAP] Step 3: free fork_ctx\n");
  if (t->fork_ctx) {
    kfree(t->fork_ctx);
    t->fork_ctx = NULL;
  }

  // Normally released by process_do_exit(); retain this as a safety net for
  // kernel-thread and abnormal teardown paths.
  sched_release_files(t);
  uts_namespace_release(t);
  ipc_namespace_release(t);
  pid_namespace_release(t);
  net_namespace_release(t);
  user_namespace_release(t);
  vfs_namespace_release(t);
  seccomp_release_task(t);
  if (t->cwd_node) {
    vfs_close(t->cwd_node);
    t->cwd_node = NULL;
  }

  // 4. Hand user page tables (CR3) and MM to the deferred drain if last thread
  if (t->mm) {
    /* Lifetime references are independent of VMA mutations. An atomic drop
     * avoids waiting on an mm lock from scheduler/reaper context and makes
     * exactly one reaper responsible for final destruction. */
    int refs = __atomic_sub_fetch(&t->mm->ref_count, 1, __ATOMIC_ACQ_REL);
    if (refs == 0) {
      /* The page-table walk and per-page PMM frees dwarf the rest of this
       * function, and this reaper runs inside the waker's sched_schedule() -
       * for a fork+wait4 parent that is inside the measured wait4().  The PID
       * and thread struct are already gone (wait4 has everything it needs),
       * so queue the teardown for an idle CPU instead of paying it here. */
      vmm_queue_free_mm(t->cr3, t->mm);
      t->cr3 = 0;
    } else {
      klog_debug_puts("[REAP] MM still shared, skipping CR3 free\n");
      t->cr3 = 0; // Don't free for THIS thread
    }
    t->mm = NULL;
  }

  /* Backstop: a vfork child killed without going through _exit/exec (SIGKILL
   * via terminate) must still release its blocked parent. The exit/exec
   * paths already called this; repeats are harmless no-ops. */
  vfork_release_parent(t);
  /* HHDM-backed stack pages need no page-table unmap during release. */
  thread_stack_release(t->stack_base, t->stack_size, t);
  /* Clear any per-CPU fpu_owner references pointing at this thread
     before the struct is freed, to avoid stale pointer dereferences. */
  fpu_forget_thread(t);
  /* Both user and kernel threads reach this off-CPU lifetime boundary.
   * Keep the shadow through the trampoline and all native cleanup above. */
  extern void linuxkpi_thread_exiting(void *thread) __attribute__((weak));
  if (linuxkpi_thread_exiting)
    linuxkpi_thread_exiting(t);
  signal_release_queued_info(t);
  kfree(t);

  klog_debug_puts("[REAP] Done\n");
  return true;
}

bool sched_terminate_thread(uint32_t tid) {
  struct thread *t = sched_get_thread_by_tid(tid);
  if (!t || t->is_idle || t->state == THREAD_DEAD ||
      t->state == THREAD_ZOMBIE)
    return false;
  __atomic_store_n(&t->state, THREAD_DEAD, __ATOMIC_RELEASE);
  struct cpu_info *cpu = cpu_get_info(t->cpu_index);
  if (cpu && cpu->status != CPU_STATUS_OFFLINE &&
      __atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE) == t)
    lapic_send_ipi(cpu->apic_id, IPI_VECTOR_RESCHEDULE);
  sched_queue_reap(t);
  return true;
}

/* execve() in a multi-threaded process: Linux de_thread() semantics. Every
 * sibling in the thread group dies; the group itself (tgid, parent, children)
 * carries on in the exec'ing thread. Without this the old image's threads kept
 * running on the old mm while exec closed the shared table's O_CLOEXEC fds
 * under them: GLib's gmain/gdbus then spun forever on poll()=POLLNVAL +
 * read()=EBADF of their vanished wakeup pipes. Returns the number killed.
 *
 * A non-leader exec'ing thread does not take over the leader's tid here, so
 * the leader is left alone in that case (its exit would end the process);
 * see the caller. */
uint32_t sched_exec_kill_siblings(struct thread *current) {
  if (!current)
    return 0;

  uint32_t killed = 0;
  spinlock_acquire(&tid_lock);
  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    if (t == current || t->tgid != current->tgid || t->is_idle)
      continue;
    if (t->tid == current->tgid) /* leader, and not us */
      continue;
    if (t->state == THREAD_DEAD || t->state == THREAD_ZOMBIE)
      continue;

    t->reap_remove_runqueue = true;
    __atomic_store_n(&t->state, THREAD_DEAD, __ATOMIC_RELEASE);

    struct cpu_info *cpu = cpu_get_info(t->cpu_index);
    if (cpu && cpu->status != CPU_STATUS_OFFLINE &&
        __atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE) == t)
      lapic_send_ipi(cpu->apic_id, IPI_VECTOR_RESCHEDULE);

    sched_queue_reap(t);
    killed++;
  }
  spinlock_release(&tid_lock);
  return killed;
}

void sched_terminate_thread_group(struct thread *current) {
  if (!current)
    return;
  uname_policy_gather_group(current);

  uint32_t killed = 0;
  struct thread *leader = NULL;

  spinlock_acquire(&tid_lock);
  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    if (t == current || t->tgid != current->tgid || t->is_idle)
      continue;

    // Identify the thread-group leader
    if (t->tid == current->tgid) {
      leader = t;
      continue;
    }

    if (t->state == THREAD_DEAD || t->state == THREAD_ZOMBIE)
      continue;

    /* exit_group is process-wide. Mark siblings unschedulable before making
     * them visible to the asynchronous reaper. The reaper waits until a
     * running sibling is off-CPU before touching any of its resources. */
    t->reap_remove_runqueue = true;
    __atomic_store_n(&t->state, THREAD_DEAD, __ATOMIC_RELEASE);

    struct cpu_info *cpu = cpu_get_info(t->cpu_index);
    if (cpu && cpu->status != CPU_STATUS_OFFLINE &&
        __atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE) == t)
      lapic_send_ipi(cpu->apic_id, IPI_VECTOR_RESCHEDULE);

    sched_queue_reap(t);
    killed++;
  }

  // If leader was found and is not current, preserve leader as ZOMBIE or auto-reap
  if (leader && leader != current) {
    leader->reap_remove_runqueue = true;
    leader->exit_status = current->exit_status ? current->exit_status : 0;
    leader->termination_signal = current->termination_signal;

    struct thread *parent = leader->parent;
    int exit_signal = (int)(leader->clone_flags & 0xff);
    bool auto_reap = false;
    if (parent && exit_signal == SIGCHLD) {
      struct k_sigaction *chld_action =
          &parent->signal_handlers[SIGCHLD - 1];
      auto_reap = chld_action->sa_handler == (void *)SIG_IGN ||
                  (chld_action->sa_flags & SA_NOCLDWAIT) != 0;
      if (!auto_reap &&
          (chld_action->sa_handler == (void *)SIG_DFL || chld_action->sa_handler == NULL) &&
          !parent->waiting_for_child) {
        if ((parent->tgid == 1 || parent->tid == 1) &&
            !sched_init_collects_children(parent)) {
          auto_reap = true;
        }
      }
    }

    if (auto_reap) {
      __atomic_store_n(&leader->state, THREAD_DEAD, __ATOMIC_RELEASE);
      if (parent) {
        if (parent->children == leader) {
          parent->children = leader->sibling_next;
        } else {
          for (struct thread *c = parent->children; c; c = c->sibling_next) {
            if (c->sibling_next == leader) {
              c->sibling_next = leader->sibling_next;
              break;
            }
          }
        }
        leader->parent = NULL;
      }
      struct cpu_info *leader_cpu = cpu_get_info(leader->cpu_index);
      if (leader_cpu && leader_cpu->status != CPU_STATUS_OFFLINE &&
          (__atomic_load_n(&leader_cpu->current_thread, __ATOMIC_ACQUIRE) ==
               leader ||
           __atomic_load_n(&leader_cpu->switching_from, __ATOMIC_ACQUIRE) ==
               leader))
        lapic_send_ipi(leader_cpu->apic_id, IPI_VECTOR_RESCHEDULE);

      sched_queue_reap(leader);
      killed++;
      spinlock_release(&tid_lock);
    } else {
      __atomic_store_n(&leader->state, THREAD_ZOMBIE, __ATOMIC_RELEASE);
      struct cpu_info *leader_cpu = cpu_get_info(leader->cpu_index);
      if (leader_cpu && leader_cpu->status != CPU_STATUS_OFFLINE &&
          (__atomic_load_n(&leader_cpu->current_thread, __ATOMIC_ACQUIRE) ==
               leader ||
           __atomic_load_n(&leader_cpu->switching_from, __ATOMIC_ACQUIRE) ==
               leader))
        lapic_send_ipi(leader_cpu->apic_id, IPI_VECTOR_RESCHEDULE);

      struct thread *parent_to_wake = NULL;
      if (leader->parent) {
        uint32_t parent_tgid = leader->parent->tgid;
        /* O(1) fast path, same rationale as process_do_exit(). */
        if (leader->parent->tgid == parent_tgid &&
            leader->parent->waiting_for_child &&
            leader->parent->state == THREAD_BLOCKED) {
          parent_to_wake = leader->parent;
        } else {
          for (struct thread *waiter = global_thread_list; waiter;
               waiter = waiter->global_next) {
            if (waiter->tgid == parent_tgid && waiter->waiting_for_child &&
                waiter->state == THREAD_BLOCKED) {
              parent_to_wake = waiter;
              break;
            }
          }
        }
      }
      spinlock_release(&tid_lock);
      if (parent_to_wake)
        sched_wakeup(parent_to_wake);
    }
  } else {
    spinlock_release(&tid_lock);
  }

  /* The leader is now a zombie and the siblings are DEAD: tell anyone waiting
   * on a pidfd for this process group. */
  pidfd_wake_waiters();

  if (killed) {
    klog_debug_puts("[EXIT_GROUP] queued sibling threads: ");
    klog_debug_uint64(killed);
    klog_debug_puts("\n");
  }
}

/* Every idle CPU calls this on each wake-up, and each call walks the whole
 * thread list under tid_lock. With thousands of threads on the list that scan
 * ran on all cores several times a second, even with the game idle. Only one
 * CPU scans per interval; orphans are still reaped within 100 ms. */
#define ORPHAN_SCAN_INTERVAL_MS 100
static uint64_t orphan_scan_next_ms;

void sched_reap_orphaned_zombies(void) {
  extern struct thread *global_thread_list;
  extern spinlock_t tid_lock;

  uint64_t now = lapic_timer_get_ms();
  uint64_t next = __atomic_load_n(&orphan_scan_next_ms, __ATOMIC_RELAXED);
  if (now < next)
    return;
  if (!__atomic_compare_exchange_n(&orphan_scan_next_ms, &next,
                                   now + ORPHAN_SCAN_INTERVAL_MS, false,
                                   __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
    return;

  spinlock_acquire(&tid_lock);
  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    if (t->state != THREAD_ZOMBIE && t->state != THREAD_DEAD)
      continue;
    if (t->is_idle)
      continue;
    if (__atomic_load_n(&t->reap_queued, __ATOMIC_RELAXED))
      continue;

    struct thread *parent = t->parent;
    bool can_reap = false;
    if (!parent || t->state == THREAD_DEAD) {
      /* DEAD is auto-reap: exit marked it as not waitable. A live,
       * non-waiting parent used to keep it on the list forever, so exited
       * JVM threads piled up (5000+ entries) and every walk of the list
       * under tid_lock slowed the whole machine. */
      can_reap = true;
    } else {
      if (parent->state == THREAD_DEAD || parent->state == THREAD_ZOMBIE) {
        can_reap = true;
      } else if (!parent->waiting_for_child) {
        if ((parent->tgid == 1 || parent->tid == 1) &&
            !sched_init_collects_children(parent)) {
          struct k_sigaction *chld_action = &parent->signal_handlers[SIGCHLD - 1];
          if (chld_action->sa_handler == (void *)SIG_DFL ||
              chld_action->sa_handler == NULL ||
              chld_action->sa_handler == (void *)SIG_IGN ||
              (chld_action->sa_flags & SA_NOCLDWAIT) != 0) {
            can_reap = true;
          }
        }
      }
    }

    if (can_reap) {
      if (parent) {
        if (parent->children == t) {
          parent->children = t->sibling_next;
        } else {
          for (struct thread *c = parent->children; c; c = c->sibling_next) {
            if (c->sibling_next == t) {
              c->sibling_next = t->sibling_next;
              break;
            }
          }
        }
        t->parent = NULL;
      }
      t->state = THREAD_DEAD;
      t->sibling_next = NULL;
      /* Claim the victim before dropping tid_lock. A temporary sibling
       * chain outside this lock can be overwritten by another idle CPU's
       * orphan scan, or freed by a reaper before we consume its next link.
       * The reaper takes tid_lock before unlinking/freeing a queued task. */
      sched_queue_reap(t);
    }
  }
  spinlock_release(&tid_lock);

}
