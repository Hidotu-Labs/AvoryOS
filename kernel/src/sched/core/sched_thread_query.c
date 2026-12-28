#include "sched_thread_internal.h"

static bool mem_usage(uint32_t tid, uint64_t *virt_bytes,
                      uint64_t *resident_bytes, uint64_t *swap_bytes,
                      uint64_t max_age_ms);

struct thread *sched_create_clone_thread(void (*entry)(void),
                                         struct cpu_info *explicit_cpu) {
  return sched_create_thread_ex(entry, explicit_cpu, false, THREAD_STACK_SIZE,
                                false, false);
}

struct thread *sched_create_kernel_thread(void (*entry)(void),
                                          struct cpu_info *explicit_cpu,
                                          bool enqueue) {
  return sched_create_kernel_thread_sized(entry, explicit_cpu, enqueue,
                                          THREAD_STACK_SIZE);
}

struct thread *find_thread_by_tid_locked(uint32_t tid) {
  if (__builtin_expect(tid < PID_MAX_LIMIT, 1)) {
    return tid_map[tid];
  }
  // Fallback for special kernel/idle threads (tid >= 0x7FFFFFF0)
  struct thread *curr = global_thread_list;
  while (curr) {
    if (curr->tid == tid)
      return curr;
    curr = curr->global_next;
  }
  return NULL;
}

/* tid 1 belongs to userspace init, but boot-time kernel threads are allocated
 * before the init thread execs, so one of them may already hold it. Swap tids
 * with that holder so tid_map[1] - and with it /proc/1, /proc/self/fdinfo for
 * PID 1 (systemd resolves its pidfds there) and kill(1, ...) - reaches init.
 * Caller holds tid_lock. */
void sched_assume_init_tid_locked(struct thread *t) {
  uint32_t old = t->tid;
  if (old == 1 || old >= PID_MAX_LIMIT)
    return;
  struct thread *holder = tid_map[1];
  if (holder && holder != t) {
    holder->tid = old;
    if (holder->tgid == 1)
      holder->tgid = old;
    tid_map[old] = holder;
  } else {
    pid_clear_bit(old);
    tid_map[old] = NULL;
    pid_set_bit(1);
  }
  tid_map[1] = t;
  t->tid = 1;
}

struct thread *sched_get_thread_by_tid(uint32_t tid) {
  spinlock_acquire(&tid_lock);
  struct thread *curr = find_thread_by_tid_locked(tid);
  spinlock_release(&tid_lock);
  return curr;
}

struct user_namespace *user_namespace_get_by_tid(uint32_t tid) {
  /* tid_lock keeps the thread alive, namespace_lock its namespace. */
  spinlock_acquire(&tid_lock);
  struct thread *t = find_thread_by_tid_locked(tid);
  struct user_namespace *ns = NULL;
  if (t) {
    spinlock_acquire(&t->namespace_lock);
    ns = user_namespace_get(t->user_ns);
    spinlock_release(&t->namespace_lock);
  }
  spinlock_release(&tid_lock);
  return ns;
}

/* True once a vfork child no longer borrows its parent: it is gone, has
 * exited, or has dropped CLONE_VFORK (exec/_exit release).  Read under
 * tid_lock so the child cannot be freed while it is inspected. */
bool sched_vfork_child_settled(uint32_t tid) {
  spinlock_acquire(&tid_lock);
  struct thread *child = find_thread_by_tid_locked(tid);
  bool settled = !child || child->state == THREAD_ZOMBIE ||
                 child->state == THREAD_DEAD ||
                 !(child->clone_flags & 0x00004000 /* CLONE_VFORK */);
  spinlock_release(&tid_lock);
  return settled;
}

bool sched_get_thread_snapshot(uint32_t tid,
                               struct sched_thread_snapshot *snapshot) {
  if (!snapshot)
    return false;

  spinlock_acquire(&tid_lock);
  struct thread *t = find_thread_by_tid_locked(tid);
  if (!t) {
    spinlock_release(&tid_lock);
    return false;
  }

  memset(snapshot, 0, sizeof(*snapshot));
  snapshot->blocked_signals = __atomic_load_n(&t->signal_mask, __ATOMIC_RELAXED);
  snapshot->pending_signals = __atomic_load_n(&t->pending_signals, __ATOMIC_RELAXED);
  for (unsigned i = 0; i < 64; i++) {
    void *handler = __atomic_load_n(&t->signal_handlers[i].sa_handler,
                                   __ATOMIC_RELAXED);
    if (handler != (void *)SIG_DFL && handler != (void *)SIG_IGN)
      snapshot->caught_signals |= 1ULL << i;
    else if (handler == (void *)SIG_IGN)
      snapshot->ignored_signals |= 1ULL << i;
  }
  snapshot->tid = t->tid;
  snapshot->tgid = t->tgid;
  /* The parent is a process. A child started by a worker thread must not name
   * that thread: /proc does not list it, so a walk up the tree ends there and
   * Steam refuses its own steamwebhelper (startup error 0x3008). */
  snapshot->parent_pid =
      !t->parent ? 0 : t->parent->tgid ? t->parent->tgid : t->parent->tid;
  snapshot->pgid = t->pgid;
  snapshot->sid = t->sid;
  snapshot->is_kthread = t->is_kthread;
  snapshot->job_stop_signal = t->job_stop_signal;
  snapshot->state = t->state;
  snapshot->runtime_total = t->runtime_total;
  snapshot->start_time_ms = t->start_time_ms;
  for (int i = 0; i < THREAD_POLL_HIST; i++)
    snapshot->poll_hist[i] = t->poll_hist[i];
  snapshot->poll_hist_next = __atomic_load_n(&t->poll_hist_next, __ATOMIC_RELAXED);
  snapshot->on_cpu = __atomic_load_n(&t->on_cpu, __ATOMIC_RELAXED);
  snapshot->in_syscall = __atomic_load_n(&t->in_syscall, __ATOMIC_RELAXED);
  if (t->mm) {
    snapshot->nr_faults = __atomic_load_n(&t->mm->nr_faults, __ATOMIC_RELAXED);
    snapshot->maj_flt = __atomic_load_n(&t->mm->maj_flt, __ATOMIC_RELAXED);
    snapshot->fault_cycles =
        __atomic_load_n(&t->mm->fault_cycles, __ATOMIC_RELAXED);
    for (int c = 0; c < 3; c++) {
      snapshot->fault_class_count[c] =
          __atomic_load_n(&t->mm->fault_class_count[c], __ATOMIC_RELAXED);
      snapshot->fault_class_cycles[c] =
          __atomic_load_n(&t->mm->fault_class_cycles[c], __ATOMIC_RELAXED);
    }
    snapshot->nr_syscalls =
        __atomic_load_n(&t->mm->nr_syscalls, __ATOMIC_RELAXED);
    snapshot->syscall_cycles =
        __atomic_load_n(&t->mm->syscall_cycles, __ATOMIC_RELAXED);
  }
  snapshot->kheap_alloc_bytes =
      __atomic_load_n(&t->kheap_alloc_bytes, __ATOMIC_RELAXED);
  snapshot->pmm_alloc_bytes =
      __atomic_load_n(&t->pmm_alloc_bytes, __ATOMIC_RELAXED);
  snapshot->uts_namespace_id = uts_namespace_id(t);
  snapshot->ipc_namespace_id = ipc_namespace_id(t);
  snapshot->pid_namespace_id = pid_namespace_id(t);
  snapshot->net_namespace_id = net_namespace_id(t);
  snapshot->mount_namespace_id = vfs_namespace_id(t);
  (void)capability_has(t, 0);
  snapshot->cap_inheritable = t->cap_inheritable;
  snapshot->cap_permitted = t->cap_permitted;
  snapshot->cap_effective = t->cap_effective;
  snapshot->cap_bounding = t->cap_bounding;
  snapshot->cap_ambient = t->cap_ambient;
  snapshot->no_new_privs = __atomic_load_n(&t->no_new_privs, __ATOMIC_ACQUIRE);
  snapshot->seccomp_mode = seccomp_mode(t);
  snapshot->uid = t->uid;
  snapshot->nondumpable = t->mm && t->mm->nondumpable;
  snapshot->gid = t->gid;
  snapshot->euid = t->euid;
  snapshot->egid = t->egid;
  snapshot->suid = t->suid;
  snapshot->sgid = t->sgid;
  snapshot->cpu_index = t->cpu_index;
  snapshot->last_syscall_num = t->last_syscall_num;
  snapshot->last_syscall_ret = t->last_syscall_ret;
  for (int i = 0; i < 6; i++)
    snapshot->last_syscall_args[i] = t->last_syscall_args[i];
  snapshot->last_poll_sec = t->last_poll_sec;
  snapshot->last_poll_nsec = t->last_poll_nsec;
  snapshot->last_poll_nfds = t->last_poll_nfds;
  for (int i = 0; i < 8; i++) {
    snapshot->last_poll_fds[i] = t->last_poll_fds[i];
    snapshot->last_poll_events[i] = t->last_poll_events[i];
    for (int j = 0; j < 48; j++) {
      snapshot->last_poll_paths[i][j] = t->last_poll_paths[i][j];
      if (!t->last_poll_paths[i][j])
        break;
    }
  }
  memcpy(snapshot->comm, t->comm, sizeof(snapshot->comm));
  snapshot->comm[sizeof(snapshot->comm) - 1] = 0;
  memcpy(snapshot->exe_path, t->exe_path, sizeof(snapshot->exe_path));
  snapshot->exe_path[sizeof(snapshot->exe_path) - 1] = 0;
  memcpy(snapshot->cwd_path, t->cwd_path, sizeof(snapshot->cwd_path));
  snapshot->cwd_path[sizeof(snapshot->cwd_path) - 1] = 0;

  spinlock_release(&tid_lock);
  return true;
}

/*
 * Virtual + resident bytes for /proc/<pid>/{status,statm}.
 *
 * Both numbers used to be invented right here in the snapshot:
 *
 *   virt_bytes  = (brk span) + (0x800000000000 - mmap_next_addr)
 *   resident    = virt_bytes / 2
 *
 * mmap grows *upward* from MMAP_REGION_BASE, so the second term was the arena
 * still free rather than what was mapped - a fresh process claimed ~1 TiB of
 * virtual memory, and the figure *fell* as the process allocated more.  The
 * resident value was then half of that fiction: a WebKit web process reported
 * ~448 GB of RSS from /proc/self/statm, which WTF::memoryFootprint() compares
 * against its 8 GB kill threshold, so the memory monitor killed the process on
 * every poll ("Unable to shrink memory footprint ... below the kill thresold"),
 * and the webview reported web process terminated reason=memory-limit.
 *
 * Now: virtual size is the sum of the VMAs, resident size is counted from the
 * page tables.  Both walks happen after dropping tid_lock - this lock masks
 * interrupts for its holder and is taken on every scheduler lookup, so it
 * cannot be held across a page-table walk.
 *
 * The mm reference taken here is what keeps the page tables alive while the
 * lock is dropped; mm_put() hands it back and frees them if we turn out to be
 * the last holder.
 */
bool sched_get_mem_snapshot(uint32_t tid, uint64_t *virt_bytes,
                            uint64_t *resident_bytes) {
  return sched_get_mem_usage(tid, virt_bytes, resident_bytes, NULL);
}

bool sched_get_mem_recent(uint32_t tid, uint64_t *virt_bytes,
                          uint64_t *resident_bytes) {
  return mem_usage(tid, virt_bytes, resident_bytes, NULL, 1000);
}

bool sched_get_mem_usage(uint32_t tid, uint64_t *virt_bytes,
                         uint64_t *resident_bytes, uint64_t *swap_bytes) {
  return mem_usage(tid, virt_bytes, resident_bytes, swap_bytes, 0);
}

struct mm_struct *sched_pin_mm(uint32_t tid, uint64_t *cr3) {
  struct mm_struct *mm = NULL;
  spinlock_acquire(&tid_lock);
  struct thread *t = find_thread_by_tid_locked(tid);
  /* An exited process has no CR3 once its pages are freed. */
  if (t && t->mm && t->cr3) {
    /* A thread found under tid_lock is still linked, so the reaper has not
     * reached its mm drop yet - this reference is taken on a live mm. */
    mm = t->mm;
    *cr3 = t->cr3;
    __atomic_add_fetch(&mm->ref_count, 1, __ATOMIC_ACQ_REL);
  }
  spinlock_release(&tid_lock);
  return mm;
}

static bool mem_usage(uint32_t tid, uint64_t *virt_bytes,
                      uint64_t *resident_bytes, uint64_t *swap_bytes,
                      uint64_t max_age_ms) {
  if (virt_bytes)
    *virt_bytes = 0;
  if (resident_bytes)
    *resident_bytes = 0;

  uint64_t cr3 = 0;
  struct mm_struct *mm = sched_pin_mm(tid, &cr3);
  if (!mm)
    return false;

  uint64_t now = lapic_timer_get_ms();
  uint64_t virt, resident;
  spinlock_acquire(&mm->lock);
  bool recent = max_age_ms && mm->usage_ms && now - mm->usage_ms < max_age_ms;
  if (recent) {
    virt = mm->usage_virt;
    resident = mm->usage_resident;
  } else {
    virt = vma_total_bytes(&mm->vmas);
  }
  spinlock_release(&mm->lock);
  if (!recent)
    resident = vmm_user_resident_bytes(cr3, swap_bytes);

  /* A few user pages are mapped without a VMA covering them (vdso, vsyscall,
   * the signal trampoline are installed directly by the fault/exec paths), so
   * RSS can legitimately edge past VSZ by pages.  Never report that: VmSize
   * below VmRSS reads as >100% to htop and ps. */
  if (virt < resident)
    virt = resident;

  if (!recent) {
    spinlock_acquire(&mm->lock);
    mm->usage_ms = now;
    mm->usage_virt = virt;
    mm->usage_resident = resident;
    spinlock_release(&mm->lock);
  }

  if (virt_bytes)
    *virt_bytes = virt;
  if (resident_bytes)
    *resident_bytes = resident;

  mm_put(mm, cr3);
  return true;
}

size_t sched_read_thread_auxv(uint32_t tid, uint32_t offset, uint32_t size,
                              uint8_t *buffer) {
  if (!buffer || size == 0)
    return 0;

  spinlock_acquire(&tid_lock);
  struct thread *t = find_thread_by_tid_locked(tid);
  if (!t || !t->mm || t->mm->auxv_count == 0) {
    spinlock_release(&tid_lock);
    return 0;
  }

  size_t total_bytes = t->mm->auxv_count * sizeof(uint64_t);
  if (offset >= total_bytes) {
    spinlock_release(&tid_lock);
    return 0;
  }

  if (offset + size > total_bytes)
    size = total_bytes - offset;

  memcpy(buffer, ((uint8_t *)t->mm->saved_auxv) + offset, size);
  spinlock_release(&tid_lock);
  return size;
}

size_t sched_read_thread_cmdline(uint32_t tid, uint32_t offset, uint32_t size,
                                uint8_t *buffer) {
  if (!buffer || size == 0)
    return 0;

  spinlock_acquire(&tid_lock);
  struct thread *t = find_thread_by_tid_locked(tid);
  if (!t || !t->mm || t->mm->cmdline_len == 0) {
    spinlock_release(&tid_lock);
    return 0;
  }

  size_t total = t->mm->cmdline_len;
  if (offset >= total) {
    spinlock_release(&tid_lock);
    return 0;
  }
  if (offset + size > total)
    size = total - offset;

  memcpy(buffer, ((uint8_t *)t->mm->saved_cmdline) + offset, size);
  spinlock_release(&tid_lock);
  return size;
}

size_t sched_thread_cmdline_size(uint32_t tid) {
  spinlock_acquire(&tid_lock);
  struct thread *t = find_thread_by_tid_locked(tid);
  size_t total = (t && t->mm) ? t->mm->cmdline_len : 0;
  spinlock_release(&tid_lock);
  return total;
}

bool sched_get_nth_thread_tid(uint32_t index, uint32_t *tid) {
  if (!tid)
    return false;
  spinlock_acquire(&tid_lock);
  struct thread *t = global_thread_list;
  while (t && index--)
    t = t->global_next;
  if (t)
    *tid = t->tid;
  spinlock_release(&tid_lock);
  return t != NULL;
}

uint32_t sched_get_group_threads(uint32_t tgid, uint32_t index, uint32_t *tid) {
  uint32_t count = 0;
  if (tid) *tid = 0;
  spinlock_acquire(&tid_lock);
  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    if ((t->tgid ? t->tgid : t->tid) != tgid ||
        t->state == THREAD_DEAD || t->state == THREAD_ZOMBIE)
      continue;
    if (tid && count == index) *tid = t->tid;
    count++;
  }
  spinlock_release(&tid_lock);
  return count;
}

uint16_t sched_get_thread_count(void) {
  /* Count is maintained at insert/unlink time - no list walk, no tid_lock
   * (the walk was half of sys_sysinfo's 1.5us). */
  return (uint16_t)__atomic_load_n(&global_thread_count, __ATOMIC_RELAXED);
}

uint16_t sched_get_runnable_thread_count(void) {
  spinlock_acquire(&tid_lock);
  uint16_t count = 0;
  for (struct thread *t = global_thread_list; t; t = t->global_next)
    if (!t->is_idle &&
        (t->state == THREAD_RUNNING || t->state == THREAD_READY))
      count++;
  spinlock_release(&tid_lock);
  return count;
}

/* Exponentially decaying averages of the number of runnable threads, with
 * Linux's constants. The caller itself is not counted. After a late call the
 * present number stands for the periods that were missed. */
static uint64_t load_avg[3];

void sched_update_load(void) {
  static const uint32_t decay[3] = {1884, 2014, 2037};
  static uint64_t last_ms;
  uint64_t steps = (lapic_timer_get_ms() - last_ms) / SCHED_LOAD_MS;
  if (!steps)
    return;
  last_ms += steps * SCHED_LOAD_MS;
  if (steps > 720) /* an hour: all three have settled */
    steps = 720;
  const uint64_t one = 1ULL << SCHED_LOAD_SHIFT;
  uint64_t active = sched_get_runnable_thread_count();
  active = (active ? active - 1 : 0) << SCHED_LOAD_SHIFT;
  for (int i = 0; i < 3; i++) {
    uint64_t load = load_avg[i];
    for (uint64_t n = 0; n < steps; n++) {
      uint64_t sum = load * decay[i] + active * (one - decay[i]);
      if (active >= load)
        sum += one - 1; /* round towards the target, or it is never reached */
      load = sum >> SCHED_LOAD_SHIFT;
    }
    __atomic_store_n(&load_avg[i], load, __ATOMIC_RELAXED);
  }
}

void sched_get_load(uint64_t load[3]) {
  for (int i = 0; i < 3; i++)
    load[i] = __atomic_load_n(&load_avg[i], __ATOMIC_RELAXED);
}

/*
 * Sum the runtime of every non-idle thread to derive user-mode CPU ms.
 * idle_ms = total_elapsed_ms * ncpus - user_ms (clamped ≥ 0).
 * Both outputs are in milliseconds.
 */
void sched_get_total_cpu_ms(uint64_t *out_user_ms, uint64_t *out_idle_ms) {
  uint64_t user_ms = 0;

  spinlock_acquire(&tid_lock);
  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    if (!t->is_idle)
      user_ms += t->runtime_total;
  }
  spinlock_release(&tid_lock);

  uint32_t ncpus = cpu_get_count();
  if (ncpus == 0) ncpus = 1;

  uint64_t elapsed_ms = lapic_timer_get_ms();
  uint64_t total_ms   = elapsed_ms * (uint64_t)ncpus;

  if (user_ms > total_ms)
    user_ms = total_ms;

  if (out_user_ms) *out_user_ms = user_ms;
  if (out_idle_ms) *out_idle_ms = total_ms - user_ms;
}

void sched_get_cpu_times(uint32_t cpu_id, uint64_t *out_user_ms,
                         uint64_t *out_system_ms, uint64_t *out_idle_ms) {
  struct cpu_info *cpu = cpu_get_info(cpu_id);
  if (!cpu) {
    if (out_user_ms) *out_user_ms = 0;
    if (out_system_ms) *out_system_ms = 0;
    if (out_idle_ms) *out_idle_ms = 0;
    return;
  }
  hal_irq_state_t flags = hal_irq_save();
  spinlock_acquire(&cpu->queue_lock);
  uint64_t user = __atomic_load_n(&cpu->stats_user_cycles, __ATOMIC_RELAXED);
  uint64_t system =
      __atomic_load_n(&cpu->stats_system_cycles, __ATOMIC_RELAXED);
  uint64_t idle = __atomic_load_n(&cpu->stats_idle_cycles, __ATOMIC_RELAXED);
  /* A halted CPU charges its idle time only when it next wakes, up to two
   * seconds later. Add the stretch in progress, or a reader sampling every
   * second sees no idle time at all and then twice too much. */
  int64_t since = (int64_t)(rdtsc() - cpu->stats_last_tsc);
  if (cpu->current_thread && cpu->current_thread->is_idle && since > 0)
    idle += (uint64_t)since;
  spinlock_release(&cpu->queue_lock);
  hal_irq_restore(flags);
  if (out_user_ms)
    *out_user_ms = sched_cputime_to_ns(user) / 1000000ULL;
  if (out_system_ms)
    *out_system_ms = sched_cputime_to_ns(system) / 1000000ULL;
  if (out_idle_ms)
    *out_idle_ms = sched_cputime_to_ns(idle) / 1000000ULL;
}

struct thread *sched_get_thread_list_head(void) { return global_thread_list; }

void sched_reparent_children(struct thread *parent) {
  if (!parent)
    return;

  spinlock_acquire(&tid_lock);
  if (!parent->children) {
    spinlock_release(&tid_lock);
    return;
  }

  // Linux process children belong to the thread group for wait purposes.
  // Keep them with a live group member when a pthread exits.
  struct thread *adopter = NULL;
  if (parent->tgid != parent->tid) {
    for (struct thread *candidate = global_thread_list; candidate;
         candidate = candidate->global_next) {
      if (candidate != parent && candidate->tgid == parent->tgid &&
          candidate->state != THREAD_DEAD &&
          candidate->state != THREAD_ZOMBIE) {
        adopter = candidate;
        if (candidate->tid == parent->tgid)
          break;
      }
    }
  }

  /* Reparent within the active PID namespace. An orphan must never escape
   * to a process outside its visible ancestry while its namespace init lives. */
  if (!adopter && parent->pid_ns) {
    for (struct thread *candidate = global_thread_list; candidate; candidate = candidate->global_next)
      if (candidate != parent && pid_namespace_tid(parent, candidate) == 1 &&
          candidate->state != THREAD_DEAD && candidate->state != THREAD_ZOMBIE) {
        adopter = candidate; break;
      }
  }
  // Orphans from a terminating process go to the BSP idle task as init.
  if (!adopter) {
    adopter = global_thread_list;
    while (adopter && adopter->tid != 1)
      adopter = adopter->global_next;
  }

  /* pdeath_signal targets queued under tid_lock, woken after releasing it:
   * waking takes runqueue/wait-queue locks and must never run with tid_lock
   * held (sys_kill hung this way). Stack cap is ample: one entry per child. */
  struct thread *pdeath_notify[64];
  int pdeath_sig[64];
  uint32_t pdeath_count = 0;
  struct thread *child = parent->children;
  while (child) {
    struct thread *next_sibling = child->sibling_next;
    /* If the child has already terminated, its parent exited without reading
     * its exit status. When reparenting to init (or if adopter is not waiting),
     * reap the dead zombie immediately so orphans do not leak. */
    if (sched_thread_is_zombie(child) || child->state == THREAD_DEAD) {
      child->sibling_next = NULL;
      child->parent = NULL;
      child->zombie_published = false;
      child->state = THREAD_DEAD;
      /* Queue under tid_lock so orphan scans cannot reclaim a child while
       * it is waiting on an unprotected temporary sibling chain. */
      sched_queue_reap(child);
      child = next_sibling;
      continue;
    }
    if (child->pdeath_signal > 0 && child->pdeath_signal <= 64) {
      int psig = child->pdeath_signal;
      __atomic_or_fetch(&child->pending_signals, (1ULL << (psig - 1)), __ATOMIC_SEQ_CST);
      /* Sender unknown here; preserve SI_USER-style info. */
      if (pdeath_count < 64) {
        pdeath_notify[pdeath_count] = child;
        pdeath_sig[pdeath_count] = psig;
        pdeath_count++;
      }
    }
    child->parent = adopter;
    /* A sibling thread taking over is still the same parent process. */
    if (!adopter || adopter->tgid != parent->tgid)
      child->adopted_orphan = true;
    if (adopter) {
      child->sibling_next = adopter->children;
      adopter->children = child;
    } else {
      child->sibling_next = NULL;
    }
    child = next_sibling;
  }
  parent->children = NULL;
  spinlock_release(&tid_lock);

  sched_kick_reaper();
  for (uint32_t i = 0; i < pdeath_count; i++)
    signal_notify_thread(pdeath_notify[i], pdeath_sig[i]);

}

int sched_get_mount_snapshot(uint32_t tid, vfs_mount_info_t *mounts, int count) {
  spinlock_acquire(&tid_lock);
  struct thread *target = find_thread_by_tid_locked(tid);
  int result = target && pid_namespace_tid(sched_get_current(), target)
                 ? vfs_get_mounts_task(target, mounts, count) : 0;
  spinlock_release(&tid_lock);
  return result;
}

static uint64_t next_fs_share_id = 1;

void sched_share_fs(struct thread *child, struct thread *parent) {
  if (!child || !parent)
    return;
  spinlock_acquire(&tid_lock);
  uint64_t id = parent->fs_share_id;
  if (!id) {
    id = next_fs_share_id++;
    if (!id)
      id = next_fs_share_id++;
    parent->fs_share_id = id;
  }
  child->fs_share_id = id;
  spinlock_release(&tid_lock);
}

void sched_set_cwd(struct thread *t, vfs_node_t *node, const char *path) {
  if (!t || !node || !path)
    return;
  uint64_t share_id = __atomic_load_n(&t->fs_share_id, __ATOMIC_ACQUIRE);
  if (!share_id) {
    vfs_node_t *old = t->cwd_node;
    t->cwd_node = node;
    strncpy(t->cwd_path, path, sizeof(t->cwd_path) - 1);
    t->cwd_path[sizeof(t->cwd_path) - 1] = '\0';
    if (old)
      vfs_close(old);
    return;
  }

  vfs_node_t *olds[64];
  int old_count = 0;
  bool updated_self = false;
  spinlock_acquire(&tid_lock);
  for (struct thread *it = global_thread_list; it; it = it->global_next) {
    if (it->fs_share_id == share_id) {
      vfs_node_t *old = it->cwd_node;
      if (it != t)
        vfs_open(node);
      else
        updated_self = true;
      it->cwd_node = node;
      strncpy(it->cwd_path, path, sizeof(it->cwd_path) - 1);
      it->cwd_path[sizeof(it->cwd_path) - 1] = '\0';
      if (old && old_count < 64)
        olds[old_count++] = old;
    }
  }
  if (!updated_self) {
    vfs_node_t *old = t->cwd_node;
    t->cwd_node = node;
    strncpy(t->cwd_path, path, sizeof(t->cwd_path) - 1);
    t->cwd_path[sizeof(t->cwd_path) - 1] = '\0';
    if (old && old_count < 64)
      olds[old_count++] = old;
  }
  spinlock_release(&tid_lock);
  for (int i = 0; i < old_count; i++)
    vfs_close(olds[i]);
}
