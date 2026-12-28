#include "sched_reap_internal.h"

/* Make a thread die. One inside a hold keeps running until it has given back
 * what it owns; it then dies on its own and the reaper, which retries it every
 * tick, collects it. See sched_hold_enter() for the ordering. */
static void sched_mark_killed(struct thread *t) {
  t->killed_ms = lapic_timer_get_ms();
  __atomic_store_n(&t->killed, true, __ATOMIC_SEQ_CST);
  if (!sched_thread_held(t))
    __atomic_store_n(&t->state, THREAD_DEAD, __ATOMIC_RELEASE);
  __atomic_store_n(&t->need_resched, true, __ATOMIC_RELEASE);

  struct cpu_info *cpu = cpu_get_info(t->cpu_index);
  if (cpu && cpu->status != CPU_STATUS_OFFLINE &&
      __atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE) == t)
    lapic_send_ipi(cpu->apic_id, IPI_VECTOR_RESCHEDULE);
}

/* A leader is published as a zombie, which its parent may leave unreaped for
 * any length of time, so it has to be out of its hold first. Called and
 * returns with tid_lock held, but drops it to sleep. False means someone else
 * took over the end of this process meanwhile: the leader exits or execs on
 * its own, or another exit_group() got here first. */
#define LEADER_HOLD_TIMEOUT_MS 180000u
static bool sched_wait_leader_hold(struct thread *current,
                                   struct thread *leader) {
  uint64_t start = lapic_timer_get_ms();
  bool ours = true;
  /* Keeps the leader's memory valid while tid_lock is dropped. */
  __atomic_add_fetch(&leader->futex_wake_claims, 1, __ATOMIC_ACQ_REL);
  for (;;) {
    if (__atomic_load_n(&current->killed, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&leader->killed, __ATOMIC_ACQUIRE)) {
      ours = false;
      break;
    }
    __atomic_store_n(&leader->hold_stop, true, __ATOMIC_SEQ_CST);
    if (!sched_thread_held(leader))
      break;
    uint64_t waited = lapic_timer_get_ms() - start;
    if (waited >= FILE_HOLD_LIMIT_MS)
      __atomic_store_n(&leader->file_hold_expired, true, __ATOMIC_SEQ_CST);
    if (waited >= LEADER_HOLD_TIMEOUT_MS) {
      kprintf("[EXIT] tid=%u still inside a storage hold after %u s, "
              "killing it there\n", leader->tid,
              LEADER_HOLD_TIMEOUT_MS / 1000);
      break;
    }
    uint8_t state = __atomic_load_n(&leader->state, __ATOMIC_ACQUIRE);
    bool wake = !leader->kernel_hold &&
                (state == THREAD_BLOCKED || state == THREAD_SLEEPING);
    spinlock_release(&tid_lock);
    if (wake)
      sched_wakeup(leader); /* interrupt its sleep */
    sched_nap_tick(current);
    spinlock_acquire(&tid_lock);
  }
  if (!ours) {
    __atomic_store_n(&leader->hold_stop, false, __ATOMIC_SEQ_CST);
    __atomic_store_n(&leader->file_hold_expired, false, __ATOMIC_SEQ_CST);
  }
  __atomic_sub_fetch(&leader->futex_wake_claims, 1, __ATOMIC_RELEASE);
  return ours;
}

bool sched_terminate_thread(uint32_t tid) {
  struct thread *t = sched_get_thread_by_tid(tid);
  if (!t || t->is_idle || t->state == THREAD_DEAD ||
      t->state == THREAD_ZOMBIE)
    return false;
  sched_mark_killed(t);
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
    sched_mark_killed(t);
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

  /* Not to be killed half way by a sibling that exits at the same time. */
  sched_hold_enter();
  spinlock_acquire(&tid_lock);
  if (__atomic_load_n(&current->killed, __ATOMIC_ACQUIRE)) {
    /* The sibling was first and ends the group; the caller just dies. */
    spinlock_release(&tid_lock);
    sched_hold_exit();
    return;
  }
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
    sched_mark_killed(t);
    sched_queue_reap(t);
    killed++;
  }

  // If leader was found and is not current, preserve leader as ZOMBIE or auto-reap
  if (leader && sched_wait_leader_hold(current, leader)) {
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
        if (sched_init_drops_child(parent, leader)) {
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
      leader->zombie_published = true;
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
  sched_hold_exit();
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

  bool queued = false, memory = false;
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
        if (sched_init_drops_child(parent, t)) {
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
      t->zombie_published = false;
      t->state = THREAD_DEAD;
      t->sibling_next = NULL;
      /* Claim the victim before dropping tid_lock. A temporary sibling
       * chain outside this lock can be overwritten by another idle CPU's
       * orphan scan, or freed by a reaper before we consume its next link.
       * The reaper takes tid_lock before unlinking/freeing a queued task. */
      sched_queue_reap(t);
      queued = true;
    } else if (t->mm && t->cr3 &&
               __atomic_load_n(&t->mm->ref_count, __ATOMIC_RELAXED) == 1) {
      memory = true;
    }
  }
  spinlock_release(&tid_lock);
  if (memory)
    sched_request_zombie_memory();
  else if (queued)
    sched_kick_reaper();
}
