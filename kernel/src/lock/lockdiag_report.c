#include "lockdiag_internal.h"

#if LOCKDIAG


static ext3_journal_state_t *lockdiag_root_journal(void) {
  /* Root directories have no regular-file read callback. Identify their
   * mount through statfs instead of requiring ext4_read_impl. */
  if (!fs_root || !fs_root->device ||
      (VFS_OP(fs_root, statfs) != ext4_statfs_impl &&
       VFS_OP(fs_root, statfs) != ext2_statfs_impl))
    return NULL;
  ext2_mount_t *mnt = fs_root->device;
  return &mnt->journal;
}

static void stats_sum(lockdiag_stats_t *out) {
  *out = (lockdiag_stats_t){0};
  for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
    const lockdiag_stats_t *s = &g_stats[cpu].s;
#define SUM(f) out->f += s->f
    SUM(futex_waits), SUM(futex_wakes), SUM(futex_wake_nomatch);
    SUM(futex_timeouts), SUM(futex_eagain), SUM(futex_zero_timeout);
    SUM(wq_adds), SUM(wq_wakes);
    SUM(shootdowns), SUM(shootdown_slow_acks), SUM(shootdown_under_vmm_lock);
    SUM(hung_cpu_reports), SUM(stuck_task_reports);
#undef SUM
    if (s->shootdown_max_ack_ns > out->shootdown_max_ack_ns)
      out->shootdown_max_ack_ns = s->shootdown_max_ack_ns;
  }
}

static void ld_scr_begin(void) {
  __atomic_store_n(&ld_scr_overlay_active, 0, __ATOMIC_RELEASE);
  ld_scr_row = 0;
  ld_scr_col = 0;
  ld_scr_dropped = 0;
  ld_scr_max_rows = LD_SCR_MAX_ROWS;
  ld_scr_max_cols = LD_SCR_MAX_COLS;
  for (uint32_t r = 0; r < LD_SCR_MAX_ROWS; r++)
    ld_scr_len[r] = 0;
  ld_scr_capturing = true;
  ld_scr_fresh = true;
}

static void dump_spots(uint64_t now_tsc, uint64_t mhz) {
  ld_str("\n[LOCKDIAG] lock spotlight:");
  for (int s = 0; s < LOCKDIAG_SPOT_COUNT; s++) {
    const lockdiag_spot_t *sp = &g_spots[s];
    uint64_t depth = __atomic_load_n(&sp->depth, __ATOMIC_RELAXED);
    uint64_t taken = __atomic_load_n(&sp->taken_tsc, __ATOMIC_RELAXED);
    ld_str("\n[LOCKDIAG]   ");
    ld_str(lockdiag_spot_name(s));
    ld_str(depth ? " HELD by cpu=" : " free");
    if (depth) {
      ld_dec(__atomic_load_n(&sp->owner_cpu, __ATOMIC_RELAXED));
      ld_str(" tid=");
      ld_dec(__atomic_load_n(&sp->owner_tid, __ATOMIC_RELAXED));
      ld_str(" for=");
      ld_dec(taken && taken < now_tsc ? cycles_to_ms(now_tsc - taken, mhz) : 0);
      ld_str("ms taken-from=");
      ld_hex(__atomic_load_n(&sp->taken_ip, __ATOMIC_RELAXED));
    }
    ld_str(" | acquires=");
    ld_dec(__atomic_load_n(&sp->acquires, __ATOMIC_RELAXED));
    ld_str(" max-wait=");
    ld_dec(cycles_to_ms(__atomic_load_n(&sp->max_wait_cycles, __ATOMIC_RELAXED),
                        mhz));
    ld_str("ms max-hold=");
    ld_dec(cycles_to_ms(
        __atomic_load_n(&sp->max_hold_cycles, __ATOMIC_RELAXED), mhz));
    ld_str("ms slow-waits=");
    ld_dec(__atomic_load_n(&sp->slow_waits, __ATOMIC_RELAXED));
  }
}

/* A second CPU reporting while the first prints interleaves every line and
 * prolongs IRQ-masked stalls. Reports are best-effort; never wait for one. */
uint32_t report_active;

/* Serial output makes a full report take seconds; ages computed against the
 * live clock would grow down the page and look like missed wake-ups. */
static uint64_t report_start_ms;

void lockdiag_dump_all(const char *reason) {
  if (__atomic_exchange_n(&report_active, 1, __ATOMIC_ACQUIRE))
    return;
  ld_scr_begin();
  report_start_ms = lapic_timer_get_ms();
  uint64_t mhz = tsc_get_mhz();
  uint64_t now = rdtsc();
  uint32_t count = cpu_get_count();
  struct cpu_info *self = cpu_get_current();

  ld_str("\n\n[LOCKDIAG] ================= HANG REPORT =================");
  ld_str("\n[LOCKDIAG] (press ESC to dismiss on-screen overlay)");
  ld_str("\n[LOCKDIAG] reason: ");
  ld_str(reason ? reason : "unspecified");
  ld_str("\n[LOCKDIAG] reporter cpu=");
  ld_dec(self ? self->cpu_id : 0xFFFFFFFFULL);
  ld_str(" cpus=");
  ld_dec(count);
  ld_str(" tsc_mhz=");
  ld_dec(mhz);
  ld_str(" since-lockdiag-init=");
  ld_dec(g_init_tsc ? cycles_to_ms(now - g_init_tsc, mhz) : 0);
  ld_str("ms");

  /* Journal owner first: the on-screen overlay truncates after ~45 lines,
   * and on real hardware without serial the full listing further down never
   * reaches anyone. This is the one task a JBD2 stall is waiting on. */
  {
    ext3_journal_state_t *jr = lockdiag_root_journal();
    uint32_t owner = jr && __atomic_load_n(&jr->active, __ATOMIC_ACQUIRE)
                         ? __atomic_load_n(&jr->owner_tid, __ATOMIC_RELAXED)
                         : 0;
    bool locked = owner && spinlock_try_acquire(&tid_lock);
    if (locked) {
      for (const struct thread *t = global_thread_list; t; t = t->global_next) {
        if (t->tid != owner)
          continue;
        ld_str("\n[LOCKDIAG] JOURNAL OWNER: ");
        dump_thread(t);
        ld_str(" on_cpu=");
        ld_dec(__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE));
        ld_str(" on_rq="); ld_dec(t->se.on_rq);
        ld_str(" wake_at="); ld_dec(t->wakeup_ticks);
        if (!__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE))
          dump_parked_stack(t);
        break;
      }
      spinlock_release(&tid_lock);
    }
    static char disk[512];
    for (int i = 0; owner && ahci_describe(i, disk, sizeof(disk)); i++) {
      if (!disk[0])
        continue;
      ld_str("\n[LOCKDIAG] DISK ");
      ld_str(disk);
    }
  }

#ifdef LINUXKPI_LINUX_IMPORTED
  /* LinuxKPI sleeping-mutex owners next, for the same reason: a DRM/KMS
   * stall (mode_config.mutex, connection_mutex...) is one sleeping owner that
   * every later waiter, Xorg's GETCONNECTOR included, queues behind. On real
   * hardware the per-CPU idle stacks below push it off the overlay. */
  if (spinlock_try_acquire(&tid_lock)) {
    extern void *linuxkpi_mutex_owner_thread(void *mutex);
    const void *seen[4] = {0};
    unsigned nseen = 0;
    for (const struct thread *t = global_thread_list; t && nseen < 4;
         t = t->global_next) {
      void *m = __atomic_load_n(&t->kpi_wait_mutex, __ATOMIC_ACQUIRE);
      if (!m)
        continue;
      bool dup = false;
      for (unsigned i = 0; i < nseen; i++)
        dup = dup || seen[i] == m;
      if (dup)
        continue;
      seen[nseen++] = m;
      const struct thread *owner = linuxkpi_mutex_owner_thread(m);
      ld_str("\n[LOCKDIAG] KPI MUTEX ");
      ld_hex((uint64_t)(uintptr_t)m);
      ld_str(" waiter tid=");
      ld_dec(t->tid);
      ld_str(" comm=");
      ld_comm(t->comm);
      ld_str("\n[LOCKDIAG]   OWNER: ");
      dump_thread(owner);
      if (owner) {
        ld_str(" on_cpu=");
        ld_dec(__atomic_load_n(&owner->on_cpu, __ATOMIC_ACQUIRE));
        ld_str(" kpi-mutex-wait=");
        ld_hex((uint64_t)(uintptr_t)__atomic_load_n(&owner->kpi_wait_mutex,
                                                    __ATOMIC_ACQUIRE));
        ld_str(" kpi-timeout=");
        ld_dec(owner->kpi_timeout_active);
        if (!__atomic_load_n(&owner->on_cpu, __ATOMIC_ACQUIRE))
          dump_parked_stack(owner);
      }
    }
    spinlock_release(&tid_lock);
  }
#endif

  uint64_t ack = lockdiag_probe_cpus(LOCKDIAG_PROBE_TIMEOUT_MS);

  ld_str("\n[LOCKDIAG] probe acks: cpu");
  ld_dec(count > 0 ? count - 1 : 0);
  ld_str("..cpu0 = ");
  for (int i = 31; i >= 0; i--) {
    if ((uint32_t)i >= count)
      continue;
    char ch = (ack & (1ULL << i)) ? 'Y' : 'N';
    ld_emit(&ch, 1);
  }
  {
    extern uint64_t ascentdrm_efifb_commits, ascentdrm_prime_import_ok,
        ascentdrm_prime_import_err;
    extern uint32_t ascentdrm_efifb_last_fb, ascentdrm_efifb_last_pb,
        ascentdrm_efifb_last_nz;
    extern int32_t ascentdrm_prime_last_err;
    int32_t last_err =
        __atomic_load_n(&ascentdrm_prime_last_err, __ATOMIC_RELAXED);
    ld_str("\n[LOCKDIAG] DRM EFIFB: fb=");
    ld_dec(__atomic_load_n(&ascentdrm_efifb_last_fb, __ATOMIC_RELAXED));
    ld_str(" pb=");
    ld_dec(__atomic_load_n(&ascentdrm_efifb_last_pb, __ATOMIC_RELAXED));
    ld_str(" nz=");
    ld_dec(__atomic_load_n(&ascentdrm_efifb_last_nz, __ATOMIC_RELAXED));
    ld_str(" commits=");
    ld_dec(__atomic_load_n(&ascentdrm_efifb_commits, __ATOMIC_RELAXED));
    ld_str(" prime_ok=");
    ld_dec(__atomic_load_n(&ascentdrm_prime_import_ok, __ATOMIC_RELAXED));
    ld_str(" prime_err=");
    ld_dec(__atomic_load_n(&ascentdrm_prime_import_err, __ATOMIC_RELAXED));
    ld_str(" last_err=");
    if (last_err < 0) {
      ld_str("-");
      ld_dec((uint64_t)(-(int64_t)last_err));
    } else {
      ld_dec((uint64_t)last_err);
    }
  }

  for (uint32_t i = 0; i < count && i < MAX_CPUS; i++)
    dump_cpu(i, ack, now, mhz);

  dump_spots(now, mhz);
  dump_wq_holds(now, mhz);

  /* Lock-free diagnostic samples, before lengthy task output can perturb
   * completion latency. Do not take driver locks from a hang report. */
  struct virtio_gpu_stats gpu_stats;
  virtio_gpu_get_stats(&gpu_stats);
  ld_str("\n[LOCKDIAG] GPU progress: submitted="); ld_dec(gpu_stats.commands_submitted);
  ld_str(" completed="); ld_dec(gpu_stats.commands_completed);
  ld_str(" in_flight="); ld_dec(gpu_stats.frames_in_flight);
  ld_str(" interrupts="); ld_dec(gpu_stats.interrupts);
  ld_str(" timeouts="); ld_dec(gpu_stats.commands_timed_out);
  ld_str(" host_errors="); ld_dec(gpu_stats.host_errors);
  ld_str(" invalid_responses="); ld_dec(gpu_stats.invalid_responses);
  ld_str(" frames="); ld_dec(gpu_stats.frames_presented);
  ld_str(" present_failures="); ld_dec(gpu_stats.present_failures);
  ld_str(" pending_flip="); ld_dec(gpu_stats.pending_flip);
  ld_str(" async_flip="); ld_dec(gpu_stats.async_flip_state);
  {
    extern uint64_t ascentdrm_live_gem_objects, ascentdrm_live_gem_bytes,
        ascentdrm_live_virgl_resources;
    ld_str("\n[LOCKDIAG] GPU objects: gem_live=");
    ld_dec(__atomic_load_n(&ascentdrm_live_gem_objects, __ATOMIC_RELAXED));
    ld_str(" gem_mib=");
    ld_dec(__atomic_load_n(&ascentdrm_live_gem_bytes, __ATOMIC_RELAXED) >> 20);
    ld_str(" virgl_resources_live=");
    ld_dec(__atomic_load_n(&ascentdrm_live_virgl_resources, __ATOMIC_RELAXED));
  }

  lockdiag_stats_t sum;
  stats_sum(&sum);
  const lockdiag_stats_t *s = &sum;
  ld_str("\n[LOCKDIAG] counters: futex waits=");
  ld_dec(s->futex_waits);
  ld_str(" wakes=");
  ld_dec(s->futex_wakes);
  ld_str(" wake-no-match=");
  ld_dec(s->futex_wake_nomatch);
  ld_str(" timeouts=");
  ld_dec(s->futex_timeouts);
  ld_str(" zero-timeout=");
  ld_dec(s->futex_zero_timeout);
  ld_str("\n[LOCKDIAG]            wait_queue adds=");
  ld_dec(s->wq_adds);
  ld_str(" wakes=");
  ld_dec(s->wq_wakes);
  ld_str(" | shootdowns=");
  ld_dec(s->shootdowns);
  ld_str(" slow-acks=");
  ld_dec(s->shootdown_slow_acks);
  ld_str(" max-ack-wait=");
  ld_dec(s->shootdown_max_ack_ns);
  ld_str("ns shot-down-under-vmm_lock=");
  ld_dec(s->shootdown_under_vmm_lock);
  ld_str("\n[LOCKDIAG]            hung-cpu-reports=");
  ld_dec(s->hung_cpu_reports);
  ld_str(" stuck-waiter-warns=");
  ld_dec(s->stuck_task_reports);

  /* Which call sites started these shootdowns, and how many of them did so
   * while holding vmm_lock: that is what turns "2079 shootdowns" into a name
   * that can be fixed. */
  ld_str("\n[LOCKDIAG] shootdown callers:");
  int any_callers = 0;
  for (int i = 0; i < 8; i++) {
    uint64_t ip = 0, total = 0, under = 0;
    if (!tlb_shootdown_caller_info(i, &ip, &total, &under))
      break;
    any_callers = 1;
    ld_str("\n[LOCKDIAG]   ");
    ld_hex(ip);
    ld_str(" flushes=");
    ld_dec(total);
    ld_str(" under-vmm_lock=");
    ld_dec(under);
  }
  if (!any_callers)
    ld_str(" none");
  ld_str("\n[LOCKDIAG] owner tracking: ");
#if LOCKDIAG_OWNER
  ld_str("ON (held-lock chains printed per CPU)");
#else
  ld_str("OFF (rebuild with make LOCKDIAG_OWNER=1 to name every lock each CPU "
         "holds and where it took it from)");
#endif

  /* Threads parked on a futex with no timeout armed: the fingerprint of a lost
   * wakeup. */
  /* Every blocked thread, not just futex waiters.  A frozen desktop with no
   * hung CPU is a userspace deadlock, and the picture that proves it is who is
   * parked where: Xorg's reader asleep in a unix socket recv while the client
   * that owns the reply is asleep on a mutex, for example.  Threads are listed
   * with their last syscall and ktrack site, which says what each is waiting
   * for without needing a debugger. */
  int shown = 0, blocked_total = 0;
  int dead_shown = 0, dead_total = 0;
  bool got_tid_lock = spinlock_try_acquire(&tid_lock);
  if (!got_tid_lock) {
    uint64_t wait_budget = mhz ? LOCKDIAG_TICKS_PER_MS(mhz) * 50ULL : 50000000ULL;
    uint64_t t0 = rdtsc();
    while (!got_tid_lock && rdtsc() - t0 < wait_budget) {
      __asm__ volatile("pause" ::: "memory");
      got_tid_lock = spinlock_try_acquire(&tid_lock);
    }
  }
  if (got_tid_lock) {
    ld_str("\n[LOCKDIAG] display tasks and blocked / waiting threads:");
    uint32_t focus_tgid = 0;
    uint32_t journal_owner = 0;
    /* A blocked regular write can hold the journal and stall an entire
     * application. Include that application's futex workers before unrelated
     * desktop event loops, and expose the active root journal owner. */
    ext3_journal_state_t *j = lockdiag_root_journal();
    if (j) {
      journal_owner = __atomic_load_n(&j->owner_tid, __ATOMIC_RELAXED);
      ld_str("\n[LOCKDIAG] root journal: active="); ld_dec(j->active);
      ld_str(" owner="); ld_dec(journal_owner);
      ld_str(" comm="); ld_comm(j->owner_comm);
      ld_str(" depth="); ld_dec(j->depth);
      ld_str(" blocks="); ld_dec(j->blocks_in_trans);
      ld_str(" phase="); ld_str(j->phase ? j->phase : "unknown");
      ld_str(" owner_ip="); ld_hex(j->owner_ip);
      ld_str(" hold_ms=");
      ld_dec(j->active ? lapic_timer_get_ms() - j->started_ms : 0);
      ld_str(" granted=");
      ld_dec(__atomic_load_n(&j->granted_tid, __ATOMIC_ACQUIRE));
      /* A completion may have made the owner READY without it being
       * dispatched. The blocked-only listing below would omit precisely
       * that case, leaving a scheduler delay looking like device latency. */
      for (const struct thread *t = global_thread_list; t; t = t->global_next) {
        if (!journal_owner || t->tid != journal_owner)
          continue;
        ld_str("\n[LOCKDIAG] journal owner task: ");
        dump_thread(t);
        ld_str(" cpu="); ld_dec(t->cpu_index);
        ld_str(" on_cpu=");
        ld_dec(__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE));
        ld_str(" on_rq="); ld_dec(t->se.on_rq);
        ld_str(" ready_since_ms="); ld_dec(t->ready_since_ms);
        ld_str(" wake_at_ms="); ld_dec(t->wakeup_ticks);
        ld_str(" deadline_queued="); ld_dec(t->deadline_queued);
        uint64_t ready_at = __atomic_load_n(&t->ready_since_ms, __ATOMIC_RELAXED);
        uint64_t sampled_ms = lapic_timer_get_ms();
        ld_str(" ready_wait_ms=");
        ld_dec(ready_at && sampled_ms >= ready_at ? sampled_ms - ready_at : 0);
        ld_str(" vruntime="); ld_dec(sched_pol_se_service(&t->se));
        ld_str(" vdeadline="); ld_dec(sched_pol_se_deadline(&t->se));
        ld_str(" weight="); ld_dec(sched_pol_se_weight(&t->se));
        ld_str(" critical_depth="); ld_dec(sched_pol_se_critical_depth(&t->se));
        ld_str(" slice_ns="); ld_dec(sched_pol_se_slice_ns(&t->se));
        struct cpu_info *owner_cpu = cpu_get_info(t->cpu_index);
        /* Diagnostic snapshots only: taking queue_lock here can deadlock a
         * report requested by a scheduler/lock stall. These fields need not
         * describe the same instant; the next report can show progress. */
        if (owner_cpu) {
          ld_str("\n[LOCKDIAG] journal owner cpu: queued=");
          ld_dec(sched_pol_rq_nr_running(&owner_cpu->sched_rq));
          ld_str(" vtime="); ld_dec(sched_pol_rq_floor(&owner_cpu->sched_rq));
          ld_str(" timer_at_ms="); ld_dec(owner_cpu->timer_deadline_ms);
          ld_str(" quantum_at_ms="); ld_dec(owner_cpu->quantum_deadline_ms);
          const struct thread *running =
              __atomic_load_n(&owner_cpu->current_thread, __ATOMIC_ACQUIRE);
          if (running) {
            ld_str(" current_tid="); ld_dec(running->tid);
            ld_str(" need_resched="); ld_dec(running->need_resched);
            ld_str(" vruntime="); ld_dec(sched_pol_se_service(&running->se));
            ld_str(" vdeadline="); ld_dec(sched_pol_se_deadline(&running->se));
          }
        }
        if (!__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) &&
            (t->state == THREAD_BLOCKED || t->state == THREAD_SLEEPING ||
             t->state == THREAD_READY))
          dump_parked_stack(t);
        break;
      }
    }
    for (const struct thread *t = global_thread_list; t; t = t->global_next) {
      if (t->state != THREAD_BLOCKED) continue;
      if (t->tid == journal_owner) { focus_tgid = t->tgid; break; }
      if (!focus_tgid && (t->last_syscall_num == 1 || t->last_syscall_num == 18))
        focus_tgid = t->tgid;
    }
    /* Game-join stalls rarely sit in the journal owner: Main parks on a
     * futex while a crowd of workers parks in poll/write behind it, and the
     * journal may be held by an unrelated daemon (Firefox SQLite in one
     * capture). Track the tgid with the most BLOCKED threads as a second
     * focus so the whole client group prints first with full detail. */
    uint32_t busy_tgid = 0;
    uint64_t busy_count = 0;
    {
      uint32_t tgids[16];
      uint64_t counts[16];
      unsigned n = 0;
      for (const struct thread *t = global_thread_list; t; t = t->global_next) {
        if (t->state != THREAD_BLOCKED && t->state != THREAD_SLEEPING)
          continue;
        unsigned k = n;
        for (unsigned i = 0; i < n; i++) {
          if (tgids[i] == t->tgid) { k = i; break; }
        }
        if (k == n) {
          if (n >= 16) continue;
          tgids[n] = t->tgid;
          counts[n] = 1;
          n++;
        } else {
          counts[k]++;
        }
      }
      for (unsigned i = 0; i < n; i++) {
        if (counts[i] > busy_count) {
          busy_count = counts[i];
          busy_tgid = tgids[i];
        }
      }
    }
    if (busy_tgid && busy_tgid != focus_tgid) {
      ld_str("\n[LOCKDIAG] busiest blocked group: tgid=");
      ld_dec(busy_tgid);
      ld_str(" threads=");
      ld_dec(busy_count);
      ld_str(" (game-join focus: Main + workers print first)");
    }
    for (int pass = 0; pass < 4; pass++) {
    for (const struct thread *t = global_thread_list; t; t = t->global_next) {
      /* A thread that died while holding a lock leaves it held forever, and it
       * will never appear in the blocked list: the lock spotlight above is what
       * names the holder, this is what says whether the holder still exists. */
      if (t->state == THREAD_DEAD || t->state == THREAD_ZOMBIE) {
        if (pass != 3) continue;
        dead_total++;
        if (dead_shown < 8) {
          ld_str("\n[LOCKDIAG]   [zombie/exited] tid=");
          ld_dec(t->tid);
          ld_str(" tgid=");
          ld_dec(t->tgid);
          ld_str(" comm=");
          ld_comm(t->comm);
          ld_str(" ");
          ld_str(state_name(t->state));
          ld_str(" parent=");
          if (t->parent) {
            ld_dec(t->parent->tid);
            ld_str("/");
            ld_dec(t->parent->tgid);
            ld_str("(");
            ld_comm(t->parent->comm);
            ld_str(")");
          } else {
            ld_str("none");
          }
          ld_str(" exit-signal=");
          ld_dec(t->clone_flags & 0xff);
          ld_str(" reap-queued=");
          ld_dec(__atomic_load_n(&t->reap_queued, __ATOMIC_RELAXED));
          if (t->parent && SIGCHLD > 0 && SIGCHLD <= 64) {
            const struct k_sigaction *chld =
                &t->parent->signal_handlers[SIGCHLD - 1];
            ld_str(" parent-SIGCHLD-handler=");
            ld_hex((uint64_t)(uintptr_t)chld->sa_handler);
            ld_str(" flags=");
            ld_hex(chld->sa_flags);
          }
          dead_shown++;
        }
        continue;
      }
      if (t->state != THREAD_BLOCKED && t->state != THREAD_SLEEPING)
        continue;
      /* Focus tiers, first-seen first: journal-owner and busiest blocked
       * groups (plus linuxkpi-flagged threads). */
      bool focused = t->kpi_data || (focus_tgid && t->tgid == focus_tgid) ||
                     (busy_tgid && t->tgid == busy_tgid);
      if ((pass == 0 && !(focused && t->tid == t->tgid)) ||
          (pass == 1 && (!focused || t->tid == t->tgid)) ||
          (pass == 2 && (focused || !t->in_futex_wait)) ||
          (pass == 3 && (focused || t->in_futex_wait)))
        continue;
      blocked_total++;
      if (shown >= 128)
        continue;
      shown++;
      ld_str("\n[LOCKDIAG]   tid=");
      ld_dec(t->tid);
      ld_str(" tgid=");
      ld_dec(t->tgid);
      ld_str(" comm=");
      ld_comm(t->comm);
      ld_str(" ");
      ld_str(state_name(t->state));
#ifdef LINUXKPI_LINUX_IMPORTED
      if (t->kpi_wait_mutex) {
        extern void *linuxkpi_mutex_owner_thread(void *mutex);
        const struct thread *owner = linuxkpi_mutex_owner_thread(t->kpi_wait_mutex);
        ld_str(" [kpi mutex="); ld_hex((uint64_t)t->kpi_wait_mutex);
        ld_str(" owner="); ld_dec(owner ? owner->tid : 0);
        if (owner) {
          ld_str("/"); ld_comm(owner->comm);
          ld_str(" state="); ld_str(state_name(owner->state));
        }
        ld_str("]");
      }
#endif
      if (t->kpi_wait_prepared || t->kpi_timeout_active) {
        ld_str(" [kpi prepared="); ld_dec(t->kpi_wait_prepared);
        ld_str(" timeout="); ld_dec(t->kpi_timeout_active);
        ld_str(" wake="); ld_dec(t->kpi_wake_pending);
        ld_str(" block-wake="); ld_dec(t->kpi_block_pending);
        ld_str("]");
      }
      if (t->last_syscall_num) {
        const char *sn = syscall_get_name(t->last_syscall_num);
        ld_str(" in ");
        ld_str(sn ? sn : "syscall");
        ld_str("#");
        ld_dec(t->last_syscall_num);
      }
      if (t->last_kernel_func) {
        ld_str(" at ");
        ld_str(t->last_kernel_file ? t->last_kernel_file : "?");
        ld_str(":");
        ld_dec(t->last_kernel_line);
        ld_str(" ");
        ld_str(t->last_kernel_func);
      }
      uint64_t parked_ms = 0;
      if (t->blocked_since_ms) {
        uint64_t now_ms = report_start_ms;
        parked_ms = now_ms > t->blocked_since_ms ? now_ms - t->blocked_since_ms : 0;
      }
      if (t->in_futex_wait) {
        uint64_t wk = 0, nm = 0;
        futex_bucket_stats(t->futex_bucket, &wk, &nm);
        ld_str(" [uaddr="); ld_hex(t->last_syscall_args[0]);
        ld_str(" op="); ld_hex(t->last_syscall_args[1]);
        ld_str(" expected="); ld_hex(t->last_syscall_args[2]);
        ld_str("]");
        ld_str(" [futex bucket=");
        ld_dec(t->futex_bucket);
        ld_str(" wakes=");
        ld_dec(wk);
        ld_str(" no-match=");
        ld_dec(nm);
        if (t->blocked_since_ms) {
          ld_str(" parked=");
          ld_dec(parked_ms);
          ld_str("ms");
        }
        ld_str("]");
      } else {
        /* Non-futex waits never set blocked_since_ms; their deadline is
         * still diagnostic (infinite = -1/0, timed = uptime ms). */
        dump_poll_wait(t);
        dump_fd_wait(t);
      }
      ld_str(" cpu="); ld_dec(t->cpu_index);
      ld_str(" wake_at_ms="); ld_dec(t->wakeup_ticks);
      if (t->vfork_child) {
        ld_str(" vfork_child=");
        ld_dec(t->vfork_child);
        ld_str(" vfork_done=");
        ld_dec(__atomic_load_n(&t->vfork_done, __ATOMIC_ACQUIRE) ? 1 : 0);
      }
      if (t->wakeup_ticks && t->wakeup_ticks != (uint64_t)-1) {
        uint64_t now_ms = report_start_ms;
        if (now_ms > t->wakeup_ticks) {
          ld_str(" OVERDUE+");
          ld_dec(now_ms - t->wakeup_ticks);
          ld_str("ms");
        }
      }
      /* Focused groups always get stacks. Unfocused futex waiters are the
       * noisiest entries, so only long-parked ones (>10 s, e.g. a wedged
       * Main) pay for the scan; every other waiter type always does. */
      if (!t->in_futex_wait || focused || parked_ms > 10000)
        dump_parked_stack(t);
      /* parked_ms==0 here means the thread (re)parked after
       * report_start_ms -- a hot condvar waiter that keeps cycling. Those
       * are precisely the pipeline-head threads a freeze report must prove
       * or clear (word still == expected = legitimately waiting; word
       * changed = lost wake), so sample them too instead of skipping
       * every thread that woke during the seconds-long report scan. */
      if (focused && t->mm &&
          (!t->in_futex_wait || parked_ms > 10000 || parked_ms == 0))
        dump_user_wait(t);
    }
    }
    /* The listing above covers BLOCKED/SLEEPING threads only. A thread that is
     * RUNNING or READY but not executing is invisible there, and it is exactly
     * what a lost wake-up or a thread dropped from its run queue looks like:
     * with every CPU idle, a READY or RUNNING non-idle thread should not
     * exist. Report them all, with the scheduler's own bookkeeping. */
    {
      unsigned active = 0;
      ld_str("\n[LOCKDIAG] runnable/running non-idle threads:");
      for (const struct thread *t = global_thread_list; t; t = t->global_next) {
        if (t->state != THREAD_RUNNING && t->state != THREAD_READY)
          continue;
        if (t->is_idle)
          continue;
        if (active++ >= 48)
          continue;
        ld_str("\n[LOCKDIAG]   tid="); ld_dec(t->tid);
        ld_str(" tgid="); ld_dec(t->tgid);
        ld_str(" comm="); ld_comm(t->comm);
        ld_str(" "); ld_str(state_name(t->state));
        ld_str(" on_cpu="); ld_dec(t->on_cpu);
        ld_str(" on_rq="); ld_dec(t->se.on_rq);
        ld_str(" cpu="); ld_dec(t->cpu_index);
        ld_str(" ready_since_ms="); ld_dec(t->ready_since_ms);
        ld_str(" need_resched="); ld_dec(t->need_resched);
        ld_str(" in_syscall="); ld_dec(t->in_syscall);
        ld_str(" syscall="); ld_dec(t->last_syscall_num);
      }
      if (!active)
        ld_str(" none");
      else if (active > 48) {
        ld_str("\n[LOCKDIAG]   ... ");
        ld_dec(active - 48);
        ld_str(" more");
      }
    }
    spinlock_release(&tid_lock);
    ld_str("\n[LOCKDIAG]   ");
    ld_dec((uint64_t)blocked_total);
    ld_str(" blocked");
    if (blocked_total > shown) {
      ld_str(", first ");
      ld_dec((uint64_t)shown);
      ld_str(" listed");
    }
    if (dead_total) {
      ld_str("; ");
      ld_dec((uint64_t)dead_total);
      ld_str(" zombie/exited (see above)");
    }
  } else {
    /* Saying so is the point: tid_lock is held by somebody, and that somebody
     * is a strong candidate for whoever stopped the machine. */
    ld_str("\n[LOCKDIAG] tid_lock BUSY - cannot enumerate threads; rebuild with "
           "make LOCKDIAG_OWNER=1 to name the holder");
  }

  extern void fuse_lockdiag_dump(void);
  fuse_lockdiag_dump();

  /* A log that stops while the kernel still runs looks identical to a hang:
   * only the BSP's timer tick drains this ring, so a growing backlog means the
   * tail of the log is sitting in a buffer, not lost. */
  ld_str("\n[LOCKDIAG] serial ring: ");
  ld_dec(serial_pending_bytes());
  ld_str(" bytes queued but not yet on the wire\n");

  /* Missing syscalls and unhandled ioctls diagnostic report */
  extern void sysdiag_dump_report(void);
  sysdiag_dump_report();

  ld_str("\n[LOCKDIAG] ===================================================");
  ld_str("\n[LOCKDIAG] addresses are raw: resolve with "
         "addr2line -f -e kernel/bin-x86_64/kernel <addr>  (or nm -n that file "
         "and search); the same ELF the ISO was built from\n");
  ld_scr_render();
  __atomic_store_n(&report_active, 0, __ATOMIC_RELEASE);
}

#endif /* LOCKDIAG */
