#include "sched_reap_internal.h"
#define TSC_PROBES_ENABLE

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
static bool zombie_memory_wanted; /* protected by reap_queue_lock */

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
    t->reap_requested = true;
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
  else
    t->reap_requested = true;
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

/* Free the pages of one exited process that nobody has waited for yet. False
 * when there is none after *last_tid.
 *
 * A zombie used to keep all its memory until its parent collected it. Killing
 * the largest process then freed nothing while the parent itself needed memory
 * to get there, and the machine stayed out of memory for good.
 *
 * Only the page tables and mappings go. The mm_struct stays until the thread is
 * reaped, because wait4() reads its counters without a lock. */
static bool sched_free_zombie_memory(uint32_t *last_tid) {
  extern struct thread *global_thread_list;
  extern spinlock_t tid_lock;

  struct thread *z = NULL;
  spinlock_acquire(&tid_lock);
  for (struct thread *t = global_thread_list; t; t = t->global_next)
    if (t->state == THREAD_ZOMBIE && t->mm && t->cr3 && t->tid > *last_tid &&
        (!z || t->tid < z->tid) &&
        !__atomic_load_n(&t->reap_queued, __ATOMIC_RELAXED))
      z = t;
  if (!z) {
    spinlock_release(&tid_lock);
    return false;
  }
  *last_tid = z->tid;
  /* Claim it like a reaper does, so that nobody frees the thread meanwhile. */
  spinlock_acquire(&reap_queue_lock);
  bool claimed = !__atomic_load_n(&z->reap_queued, __ATOMIC_RELAXED);
  if (claimed) {
    __atomic_store_n(&z->reap_queued, true, __ATOMIC_RELAXED);
    z->reap_requested = false;
    reap_inflight = (uintptr_t)z;
  }
  spinlock_release(&reap_queue_lock);
  spinlock_release(&tid_lock);
  if (!claimed)
    return true;

  /* Off its CPU, and nothing left that refers to its memory? Otherwise the
   * next request tries again. */
  if (sched_prepare_thread_reap(z) && futex_remove_thread_waiters(z)) {
    tlb_flush_deferred_abandoned(z);
    ahci_release_thread_grants(z);
    uint64_t cr3 = 0;
    struct mm_struct *mm = z->mm;
    spinlock_acquire(&tid_lock);
    /* Every other user takes its reference under tid_lock, with the CR3. */
    if (__atomic_load_n(&mm->ref_count, __ATOMIC_ACQUIRE) == 1) {
      cr3 = z->cr3;
      z->cr3 = 0;
    }
    spinlock_release(&tid_lock);
    if (cr3) {
      struct vma_list vmas;
      spinlock_acquire(&mm->lock);
      vmas = mm->vmas;
      vma_list_init(&mm->vmas);
      spinlock_release(&mm->lock);
      vmm_queue_free_vmas(cr3, &vmas);
    }
  }

  spinlock_acquire(&reap_queue_lock);
  reap_inflight = 0;
  if (z->reap_requested)
    sched_reap_append_locked(z); /* its parent came for it meanwhile */
  else
    __atomic_store_n(&z->reap_queued, false, __ATOMIC_RELAXED);
  spinlock_release(&reap_queue_lock);
  wait_queue_wake_all(&reap_completed);
  return true;
}

/* Have the reaper free the memory of exited processes. */
void sched_request_zombie_memory(void) {
  spinlock_acquire(&reap_queue_lock);
  zombie_memory_wanted = true;
  spinlock_release(&reap_queue_lock);
  sched_kick_reaper();
}

static void sched_reap_worker(void) {
  struct thread *self = sched_get_current();
  strcpy(self->comm, "reaper");

  for (;;) {
    spinlock_acquire(&reap_queue_lock);
    if (zombie_memory_wanted) {
      zombie_memory_wanted = false;
      spinlock_release(&reap_queue_lock);
      uint32_t last_tid = 0;
      while (sched_free_zombie_memory(&last_tid))
        ;
      continue;
    }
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
      member->reaped_utime_cycles += t->reaped_utime_cycles +
          __atomic_load_n(&t->utime_cycles, __ATOMIC_RELAXED);
      member->reaped_stime_cycles += t->reaped_stime_cycles +
          __atomic_load_n(&t->stime_cycles, __ATOMIC_RELAXED);
      member->children_utime_cycles += t->children_utime_cycles;
      member->children_stime_cycles += t->children_stime_cycles;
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
  tlb_flush_deferred_abandoned(t);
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
