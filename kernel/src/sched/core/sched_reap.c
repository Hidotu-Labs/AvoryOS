#include <ascension/sched/sched.h>
#define TSC_PROBES_ENABLE
#include "../../lib/tsc.h"
#include <ascension/sched/sched_internal.h>
#include <ascension/sched/namespace.h>
#include <ascension/sched/seccomp.h>
#include <ascension/sched/pid_namespace.h>
#include <ascension/sched/net_namespace.h>
#include <ascension/sched/user_namespace.h>
#include <ascension/fs/mount_namespace.h>
#include "../../lib/string.h"
#include <ascension/sched/wait.h>
#include "hal/hal.h"
#include "../../apic/lapic.h"
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/cpu/fpu.h>
#include "../../drivers/storage/ahci.h"
#include <ascension/fs/procfs.h>
#include <ascension/fs/vfs.h>
#include <ascension/socket/epoll.h>
#include "lock/spinlock.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pcid.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include "smp/smp.h"

// Futex waiter records are stack-resident and must be detached before a
// forced-exit thread stack is released.
bool futex_remove_thread_waiters(struct thread *thread);

// Wakes poll()/waitid(P_PIDFD) waiters; see sys_process.c.
void pidfd_wake_waiters(void);
void pidfd_notify_exit(uint32_t pid);
void signal_notify_parent_exit(struct thread *child);

// Threads in a CLONE_THREAD group are not wait4() children. Queue them for
// destruction after they have switched off their kernel stacks.
static struct thread *reap_queue = NULL;
static struct thread *reap_queue_tail = NULL;
static spinlock_t reap_queue_lock = SPINLOCK_INIT;
static struct thread *reap_worker;
/* Protected by reap_queue_lock. The address remains a completion key even
 * after sched_reap_thread() has freed the task. Never dereference it. */
static uintptr_t reap_inflight;
static wait_queue_t reap_completed;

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
  sched_reap_append_locked(t);
  spinlock_release(&reap_queue_lock);
}

/* Call after dropping tid_lock, since waking takes scheduler locks. */
void sched_kick_reaper(void) {
  struct thread *worker = __atomic_load_n(&reap_worker, __ATOMIC_ACQUIRE);
  if (worker)
    sched_wakeup(worker);
}

void sched_queue_reap_and_wait(struct thread *t) {
  if (!t || t->is_idle)
    return;

  uintptr_t key = (uintptr_t)t;
  struct thread *self = sched_get_current();

  /* Fast path: the waiter reaps the zombie itself. Handing every child to
   * the single reaper thread cost a wake-up on another CPU and a wake-up
   * back per wait4() (~75 us), serialized across the parent's children and
   * across every exiting process in the system. sched_prepare_thread_reap()
   * makes the same off-CPU check the reaper relies on, under the child's
   * runqueue lock, so this is safe from any blocking-capable context. Claim
   * the thread first so neither the reaper nor another path queues it. */
  spinlock_acquire(&reap_queue_lock);
  bool claimed = !__atomic_load_n(&t->reap_queued, __ATOMIC_RELAXED);
  if (claimed)
    __atomic_store_n(&t->reap_queued, true, __ATOMIC_RELAXED);
  spinlock_release(&reap_queue_lock);
  if (claimed) {
    if (sched_prepare_thread_reap(t) && sched_reap_thread(t))
      return; /* t is freed */
    /* Still crossing stacks (or pinned): let the reaper retry it. */
    spinlock_acquire(&reap_queue_lock);
    sched_reap_append_locked(t);
    spinlock_release(&reap_queue_lock);
  }
  sched_kick_reaper();

  for (;;) {
    spinlock_acquire(&reap_queue_lock);
    bool pending = reap_inflight == key;
    for (struct thread *it = reap_queue; it && !pending; it = it->reap_next)
      pending = (uintptr_t)it == key;
    if (!pending) {
      spinlock_release(&reap_queue_lock);
      return;
    }

    wait_queue_entry_t entry = {.thread = self};
    self->state = THREAD_BLOCKED;
    wait_queue_add(&reap_completed, &entry);
    spinlock_release(&reap_queue_lock);
    sched_yield();
    wait_queue_remove(&reap_completed, &entry);
  }
}

static void sched_reap_worker(void) {
  struct thread *self = sched_get_current();
  strcpy(self->comm, "reaper");

  for (;;) {
    spinlock_acquire(&reap_queue_lock);
    if (!reap_queue) {
      self->state = THREAD_BLOCKED;
      spinlock_release(&reap_queue_lock);
      sched_yield();
      continue;
    }

    struct thread *victim = reap_queue;
    reap_queue = victim->reap_next;
    if (!reap_queue)
      reap_queue_tail = NULL;
    victim->reap_next = NULL;
    reap_inflight = (uintptr_t)victim;
    spinlock_release(&reap_queue_lock);

    /* Closing the last file reference can enter JBD2 and wait for storage.
     * There must be no scheduler or queue lock held across this cleanup. */
    bool reaped = sched_prepare_thread_reap(victim) && sched_reap_thread(victim);
    spinlock_acquire(&reap_queue_lock);
    reap_inflight = 0;
    if (!reaped) {
      sched_reap_append_locked(victim);
      /* The victim may still be on a CPU, or pinned by a signal wake. */
      self->wakeup_ticks = lapic_timer_get_ticks() + 1;
      self->state = THREAD_SLEEPING;
    }
    spinlock_release(&reap_queue_lock);

    if (reaped)
      wait_queue_wake_all(&reap_completed);
    else
      sched_yield();
  }
}

bool sched_start_reaper(void) {
  wait_queue_init(&reap_completed);
  struct thread *worker = sched_create_kernel_thread(sched_reap_worker, NULL, false);
  if (!worker)
    return false;
  __atomic_store_n(&reap_worker, worker, __ATOMIC_RELEASE);
  sched_enqueue_thread(worker, NULL);
  return true;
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
  // surviving child's back-pointer before the thread object is freed.
  struct thread *child = t->children;
  while (child) {
    struct thread *next_child = child->sibling_next;
    if (child->parent == t)
      child->parent = NULL;
    child->sibling_next = NULL;
    child = next_child;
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
  ahci_release_thread_grants(t);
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
       * function. The parent already has everything needed by wait4(), so
       * queue address-space teardown for an idle CPU. */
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
  __atomic_store_n(&t->killed, true, __ATOMIC_RELEASE);
  __atomic_store_n(&t->state, THREAD_DEAD, __ATOMIC_RELEASE);
  __atomic_store_n(&t->need_resched, true, __ATOMIC_RELEASE);
  struct cpu_info *cpu = cpu_get_info(t->cpu_index);
  if (cpu && cpu->status != CPU_STATUS_OFFLINE &&
      __atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE) == t)
    lapic_send_ipi(cpu->apic_id, IPI_VECTOR_RESCHEDULE);
  sched_queue_reap(t);
  sched_kick_reaper();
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
    __atomic_store_n(&t->killed, true, __ATOMIC_RELEASE);
    __atomic_store_n(&t->state, THREAD_DEAD, __ATOMIC_RELEASE);
    __atomic_store_n(&t->need_resched, true, __ATOMIC_RELEASE);

    struct cpu_info *cpu = cpu_get_info(t->cpu_index);
    if (cpu && cpu->status != CPU_STATUS_OFFLINE &&
        __atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE) == t)
      lapic_send_ipi(cpu->apic_id, IPI_VECTOR_RESCHEDULE);

    sched_queue_reap(t);
    killed++;
  }
  spinlock_release(&tid_lock);
  if (killed)
    sched_kick_reaper();
  return killed;
}

/* tid_lock held.  Collect every thread of `parent`'s group that is blocked in
 * wait4/waitid, pinning each so it stays valid until the unlocked wake.  Linux
 * wakes all of them (__wake_up_parent); waking only the first could hand the
 * wake to a thread waiting on a different child and strand the right one.
 * A single-threaded parent (the common case) skips the global walk. */
uint32_t sched_collect_child_waiters_locked(struct thread *parent,
                                            struct thread **out,
                                            uint32_t cap) {
  extern struct thread *global_thread_list;
  uint32_t n = 0;
  if (!parent || !cap)
    return 0;
  if (parent->waiting_for_child && parent->state == THREAD_BLOCKED) {
    __atomic_add_fetch(&parent->futex_wake_claims, 1, __ATOMIC_ACQ_REL);
    out[n++] = parent;
  }
  if (parent->mm && parent->mm->ref_count <= 1)
    return n;
  for (struct thread *w = global_thread_list; w && n < cap; w = w->global_next) {
    if (w == parent || w->tgid != parent->tgid || !w->waiting_for_child ||
        w->state != THREAD_BLOCKED)
      continue;
    __atomic_add_fetch(&w->futex_wake_claims, 1, __ATOMIC_ACQ_REL);
    out[n++] = w;
  }
  return n;
}

/* Wake and unpin what sched_collect_child_waiters_locked() returned. Call
 * without tid_lock. */
void sched_wake_child_waiters(struct thread **waiters, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    sched_wakeup(waiters[i]);
    __atomic_sub_fetch(&waiters[i]->futex_wake_claims, 1, __ATOMIC_RELEASE);
  }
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
    __atomic_store_n(&t->killed, true, __ATOMIC_RELEASE);
    __atomic_store_n(&t->state, THREAD_DEAD, __ATOMIC_RELEASE);
    __atomic_store_n(&t->need_resched, true, __ATOMIC_RELEASE);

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
      __atomic_store_n(&leader->killed, true, __ATOMIC_RELEASE);
      __atomic_store_n(&leader->state, THREAD_DEAD, __ATOMIC_RELEASE);
      __atomic_store_n(&leader->need_resched, true, __ATOMIC_RELEASE);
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
      __atomic_store_n(&leader->killed, true, __ATOMIC_RELEASE);
      __atomic_store_n(&leader->state, THREAD_ZOMBIE, __ATOMIC_RELEASE);
      __atomic_store_n(&leader->need_resched, true, __ATOMIC_RELEASE);
      struct cpu_info *leader_cpu = cpu_get_info(leader->cpu_index);
      if (leader_cpu && leader_cpu->status != CPU_STATUS_OFFLINE &&
          (__atomic_load_n(&leader_cpu->current_thread, __ATOMIC_ACQUIRE) ==
               leader ||
           __atomic_load_n(&leader_cpu->switching_from, __ATOMIC_ACQUIRE) ==
               leader))
        lapic_send_ipi(leader_cpu->apic_id, IPI_VECTOR_RESCHEDULE);

      struct thread *waiters[16];
      uint32_t nr_waiters =
          sched_collect_child_waiters_locked(leader->parent, waiters, 16);
      /* Pin the leader across the unlocked notification below: once it is
       * a zombie its parent may reap it at any moment, and the reaper backs
       * off while a wake claim is held. */
      __atomic_add_fetch(&leader->futex_wake_claims, 1, __ATOMIC_ACQ_REL);
      spinlock_release(&tid_lock);
      /* exit_group from a non-leader thread publishes the leader's zombie
       * here, and the caller then exits as a plain CLONE_THREAD member, so
       * neither path sent SIGCHLD.  Parents that reap from a SIGCHLD
       * handler (sudo's pty monitor, any event loop) never collected the
       * child and hung forever after the command finished.  Notify exactly
       * as process_do_exit() does for a leader that exits itself. */
      pidfd_notify_exit(leader->tid);
      signal_notify_parent_exit(leader);
      sched_wake_child_waiters(waiters, nr_waiters);
      __atomic_sub_fetch(&leader->futex_wake_claims, 1, __ATOMIC_RELEASE);
    }
  } else {
    spinlock_release(&tid_lock);
  }

  /* The leader is now a zombie and the siblings are DEAD: tell anyone waiting
   * on a pidfd for this process group. */
  pidfd_wake_waiters();

  if (killed) {
    sched_kick_reaper();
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

  bool queued = false;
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
      queued = true;
    }
  }
  spinlock_release(&tid_lock);
  if (queued)
    sched_kick_reaper();
}
