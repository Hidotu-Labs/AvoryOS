#include "cgroupfs_internal.h"
#define CGROUP_CTRL_ALL    (CGROUP_CTRL_CPU | CGROUP_CTRL_MEMORY | CGROUP_CTRL_PIDS)

/* Fixed-point PSI EWMA constants (2-second sample window, FSHIFT=11).
 * EXP_W = round(2048 * exp(-2 / W)). */
#define PSI_FIXED_1   2048ULL
#define PSI_EXP_10    1677ULL
#define PSI_EXP_60    1981ULL
#define PSI_EXP_300   2034ULL
#define PSI_SAMPLE_NS 2000000000ULL
struct cgroupfs_member *cgroupfs_members[CGROUPFS_BUCKETS];
spinlock_t members_lock = SPINLOCK_INIT;
static struct cgroupfs_group *all_groups = NULL;
static struct psi_state global_psi[3];

static bool tgid_alive(uint32_t tgid) {
  struct sched_thread_snapshot s;
  return sched_get_thread_snapshot(tgid, &s) && s.tgid == tgid &&
         s.state != THREAD_ZOMBIE && s.state != THREAD_DEAD;
}

static bool group_within(const struct cgroupfs_group *g,
                         const struct cgroupfs_group *ancestor) {
  for (; g; g = g->parent)
    if (g == ancestor)
      return true;
  return false;
}

/* Calls fn for every live member of group (or of its subtree when
 * subtree is set) and frees entries of exited processes. Caller holds
 * members_lock. Returns the number of live members visited. */
uint32_t walk_members_locked(struct cgroupfs_group *group, bool subtree,
                                    void (*fn)(uint32_t tgid, void *ctx),
                                    void *ctx) {
  uint32_t count = 0;
  for (int b = 0; b < CGROUPFS_BUCKETS; b++) {
    struct cgroupfs_member **link = &cgroupfs_members[b];
    while (*link) {
      struct cgroupfs_member *m = *link;
      if (!tgid_alive(m->tgid)) {
        *link = m->next;
        kfree(m);
        continue;
      }
      if (subtree ? group_within(m->group, group) : m->group == group) {
        count++;
        if (fn)
          fn(m->tgid, ctx);
      }
      link = &m->next;
    }
  }
  return count;
}

/* Sets tgid's cgroup (NULL = root). Returns the group it left. */
struct cgroupfs_group *attach_locked(uint32_t tgid,
                                            struct cgroupfs_group *group,
                                            struct cgroupfs_member *spare) {
  struct cgroupfs_member **link = bucket_of(tgid);
  for (; *link; link = &(*link)->next) {
    if ((*link)->tgid != tgid)
      continue;
    struct cgroupfs_member *m = *link;
    struct cgroupfs_group *old = m->group;
    if (group) {
      m->group = group;
    } else {
      *link = m->next;
      kfree(m);
    }
    if (spare)
      kfree(spare);
    return old;
  }
  if (group && spare) {
    spare->tgid = tgid;
    spare->group = group;
    spare->next = *bucket_of(tgid);
    *bucket_of(tgid) = spare;
  } else if (spare) {
    kfree(spare);
  }
  return NULL;
}

/* After a move, tell watchers of every cgroup the process left that has now
 * emptied (systemd watches cgroup.events with inotify). */
void notify_emptied(struct cgroupfs_group *left,
                           struct cgroupfs_group *joined) {
  vfs_node_t *events[16];
  int n = 0;
  spinlock_acquire(&members_lock);
  for (struct cgroupfs_group *g = left; g && n < 16; g = g->parent) {
    if (group_within(joined, g))
      break; /* still populated through the cgroup it joined */
    if (g->events && !g->removed &&
        walk_members_locked(g, true, NULL, NULL) == 0) {
      vfs_node_ref(g->events);
      events[n++] = g->events;
    }
  }
  spinlock_release(&members_lock);
  for (int i = 0; i < n; i++) {
    inotify_notify(events[i], IN_MODIFY, NULL, 0);
    vfs_close(events[i]);
  }
}

/* Called after the leader's terminal state is visible, with no scheduler
 * locks held. Membership scans then see the process as gone. */
void cgroupfs_process_exit(struct thread *task) {
  struct cgroupfs_group *group =
      __atomic_load_n(&task->cgroup, __ATOMIC_ACQUIRE);
  if (group)
    notify_emptied(group, NULL);
}

struct cgroupfs_group *cgroupfs_group_create(struct cgroupfs_group *parent) {
  struct cgroupfs_group *g = kmalloc(sizeof(*g));
  if (!g)
    return NULL;
  memset(g, 0, sizeof(*g));
  g->parent = parent;
  g->subtree_control = CGROUP_CTRL_ALL;
  g->cpu_weight = 100;
  g->cpu_quota_us = UINT64_MAX;
  g->cpu_period_us = 100000;
  g->mem_high = UINT64_MAX;
  g->mem_max = UINT64_MAX;
  g->pids_max = UINT64_MAX;

  spinlock_acquire(&members_lock);
  g->next_all = all_groups;
  all_groups = g;
  spinlock_release(&members_lock);
  return g;
}

void cgroupfs_group_set_name(struct cgroupfs_group *group, const char *name) {
  if (!group || !name)
    return;
  strncpy(group->name, name, sizeof(group->name) - 1);
  group->name[sizeof(group->name) - 1] = 0;
}

/* "/a/b/c" for tgid's cgroup ("/" for a root or untracked process), as the
 * "0::" line of /proc/<pid>/cgroup. Groups are never freed and their names
 * never change, so walking the parent chain under members_lock is safe. */
uint32_t cgroupfs_format_path(uint32_t tgid, char *buf, uint32_t cap) {
  if (!buf || cap < 2)
    return 0;
  const struct cgroupfs_group *chain[64];
  uint32_t depth = 0;
  bool removed = false;
  spinlock_acquire(&members_lock);
  const struct cgroupfs_group *g = NULL;
  for (struct cgroupfs_member *m = *bucket_of(tgid); m; m = m->next)
    if (m->tgid == tgid) { g = m->group; break; }
  if (g)
    removed = g->removed;
  for (; g && g->parent && depth < 64; g = g->parent)
    chain[depth++] = g;
  uint32_t len = 0;
  while (depth--) {
    uint32_t n = (uint32_t)strlen(chain[depth]->name);
    if (len + 1 + n >= cap)
      break;
    buf[len++] = '/';
    memcpy(buf + len, chain[depth]->name, n);
    len += n;
  }
  spinlock_release(&members_lock);
  if (!len)
    buf[len++] = '/';
  static const char deleted[] = " (deleted)";
  if (removed && len + sizeof(deleted) <= cap) {
    memcpy(buf + len, deleted, sizeof(deleted) - 1);
    len += sizeof(deleted) - 1;
  }
  buf[len] = 0;
  return len;
}

/* Groups are never freed: control-file nodes may outlive the directory
 * through open descriptors and still point here. */
bool cgroupfs_group_remove(struct cgroupfs_group *group) {
  if (!group)
    return true;
  spinlock_acquire(&members_lock);
  bool empty = walk_members_locked(group, true, NULL, NULL) == 0;
  if (empty) {
    group->removed = true;
    group->events = NULL;
  }
  spinlock_release(&members_lock);
  return empty;
}

/* ---------- Memory accounting & OOM killer ---------- */

/* Takes one fault from the credit. False: the group must be measured. */
static bool mem_take_credit(struct cgroupfs_group *g, uint64_t now_ms) {
  if (now_ms - __atomic_load_n(&g->mem_measured_ms, __ATOMIC_ACQUIRE) >=
      CGROUP_MEM_RECHECK_MS)
    return false;
  uint32_t left = __atomic_load_n(&g->mem_credit, __ATOMIC_RELAXED);
  while (left)
    if (__atomic_compare_exchange_n(&g->mem_credit, &left, left - 1, true,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED))
      return true;
  return false;
}

static void mem_set_credit(struct cgroupfs_group *g, uint32_t credit,
                           uint64_t now_ms) {
  __atomic_store_n(&g->mem_credit, credit, __ATOMIC_RELAXED);
  __atomic_store_n(&g->mem_measured_ms, now_ms, __ATOMIC_RELEASE);
}

struct mem_sum_ctx {
  uint64_t total_bytes;
  uint64_t max_bytes;
  uint32_t max_tgid;
};

static void collect_tgid_mem_cb(uint32_t tgid, void *raw) {
  struct mem_sum_ctx *ctx = raw;
  uint64_t bytes = 0;
  if (!sched_get_mem_snapshot(tgid, NULL, &bytes))
    return;
  ctx->total_bytes += bytes;
  if (bytes >= ctx->max_bytes && tgid > 1) {
    ctx->max_bytes = bytes;
    ctx->max_tgid = tgid;
  }
}

uint64_t compute_subtree_mem_bytes(struct cgroupfs_group *g,
                                          uint32_t *largest_tgid_out) {
  struct mem_sum_ctx ctx;
  memset(&ctx, 0, sizeof(ctx));
  spinlock_acquire(&members_lock);
  walk_members_locked(g, true, collect_tgid_mem_cb, &ctx);
  spinlock_release(&members_lock);
  if (largest_tgid_out)
    *largest_tgid_out = ctx.max_tgid;
  return ctx.total_bytes;
}

void collect_kill_tgid_cb(uint32_t tgid, void *raw) {
  struct kill_list_ctx *ctx = raw;
  if (tgid > 1 && ctx->count < 64)
    ctx->tgids[ctx->count++] = tgid;
}

void kill_tgid_list(const uint32_t *tgids, uint32_t count) {
  if (!count)
    return;
  struct thread *targets[64];
  uint32_t n = 0;

  hal_irq_state_t flags = hal_irq_save();
  spinlock_acquire(&tid_lock);
  for (struct thread *t = global_thread_list; t && n < 64; t = t->global_next) {
    if (t->state == THREAD_DEAD || t->state == THREAD_ZOMBIE)
      continue;
    uint32_t t_tgid = t->tgid ? t->tgid : t->tid;
    if (t->tid != t_tgid)
      continue; /* send SIGKILL once per process leader */
    for (uint32_t i = 0; i < count; i++) {
      if (tgids[i] == t_tgid) {
        targets[n++] = t;
        break;
      }
    }
  }
  spinlock_release(&tid_lock);
  hal_irq_restore(flags);

  for (uint32_t i = 0; i < n; i++)
    signal_send(targets[i], SIGKILL);
}

int cgroupfs_mem_try_charge(struct thread *t, uint64_t bytes) {
  if (!t || !bytes)
    return 0;
  struct cgroupfs_group *leaf = __atomic_load_n(&t->cgroup, __ATOMIC_ACQUIRE);
  if (!leaf)
    return 0;

  /* Fast check: does any ancestor have memory.high or memory.max configured? */
  bool has_limit = false;
  for (struct cgroupfs_group *g = leaf; g; g = g->parent) {
    if (__atomic_load_n(&g->mem_high, __ATOMIC_RELAXED) != UINT64_MAX ||
        __atomic_load_n(&g->mem_max, __ATOMIC_RELAXED) != UINT64_MAX) {
      has_limit = true;
      break;
    }
  }
  if (!has_limit)
    return 0;

  uint32_t cur_tgid = t->tgid ? t->tgid : t->tid;
  uint64_t now_ms = lapic_timer_get_ms();
  for (struct cgroupfs_group *g = leaf; g; g = g->parent) {
    uint64_t high = __atomic_load_n(&g->mem_high, __ATOMIC_RELAXED);
    uint64_t max = __atomic_load_n(&g->mem_max, __ATOMIC_RELAXED);
    if (high == UINT64_MAX && max == UINT64_MAX)
      continue;
    if (mem_take_credit(g, now_ms))
      continue;

    /* Only a max limit within reach brings a group back here early. */
    bool high_due = now_ms - __atomic_load_n(&g->mem_high_ms, __ATOMIC_RELAXED) >=
                    CGROUP_MEM_RECHECK_MS;
    uint32_t victim_tgid = 0;
    uint64_t current = compute_subtree_mem_bytes(g, &victim_tgid);

    if (high != UINT64_MAX && current + bytes > high && high_due) {
      __atomic_store_n(&g->mem_high_ms, now_ms, __ATOMIC_RELAXED);
      __atomic_add_fetch(&g->mem_events_high, 1, __ATOMIC_RELAXED);
      uint64_t t0 = lapic_timer_get_ns();
      zram_reclaim(64);
      mm_file_cache_reclaim(64);
      uint64_t t1 = lapic_timer_get_ns();
      if (t1 > t0)
        psi_record_stall(PSI_MEMORY, g, true, t1 - t0);
      /* Re-check after reclaim; if still over memory.high, throttle briefly. */
      current = compute_subtree_mem_bytes(g, &victim_tgid);
      if (current + bytes > high)
        sched_yield();
    }

    if (max != UINT64_MAX && current + bytes > max) {
      uint64_t t0 = lapic_timer_get_ns();
      zram_reclaim(256);
      mm_file_cache_reclaim(256);
      uint64_t t1 = lapic_timer_get_ns();
      if (t1 > t0)
        psi_record_stall(PSI_MEMORY, g, true, t1 - t0);

      current = compute_subtree_mem_bytes(g, &victim_tgid);
      if (current + bytes > max) {
        __atomic_add_fetch(&g->mem_events_max, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g->mem_events_oom, 1, __ATOMIC_RELAXED);

        if (__atomic_load_n(&g->mem_oom_group, __ATOMIC_RELAXED)) {
          kill_subtree(g);
          __atomic_add_fetch(&g->mem_events_oom_kill, 1, __ATOMIC_RELAXED);
          return -12;
        }
        if (!victim_tgid)
          victim_tgid = cur_tgid;
        kill_tgid_list(&victim_tgid, 1);
        __atomic_add_fetch(&g->mem_events_oom_kill, 1, __ATOMIC_RELAXED);
        if (victim_tgid == cur_tgid)
          return -12;
      }
    }
    mem_set_credit(g, cgroup_mem_credit(current, high, max), now_ms);
  }
  return 0;
}

/* ---------- CPU & PIDs controllers ---------- */

bool cgroupfs_can_fork(struct thread *parent, vfs_node_t *cgroup_dir) {
  struct cgroupfs_group *target = NULL;
  if (cgroup_dir) {
    target = tmpfs_cgroup_of(cgroup_dir);
    if (!target || target->removed)
      return true;
  } else if (parent) {
    target = __atomic_load_n(&parent->cgroup, __ATOMIC_ACQUIRE);
  }
  if (!target)
    return true;

  for (struct cgroupfs_group *g = target; g; g = g->parent) {
    uint64_t limit = __atomic_load_n(&g->pids_max, __ATOMIC_RELAXED);
    if (limit == UINT64_MAX)
      continue;
    spinlock_acquire(&members_lock);
    uint32_t cur = walk_members_locked(g, true, NULL, NULL);
    spinlock_release(&members_lock);
    if (cur >= limit) {
      __atomic_add_fetch(&g->pids_events_max, 1, __ATOMIC_RELAXED);
      return false;
    }
  }
  return true;
}

uint32_t cgroupfs_effective_cpu_weight(struct thread *t, uint32_t base_weight) {
  if (!t)
    return base_weight;
  struct cgroupfs_group *g = __atomic_load_n(&t->cgroup, __ATOMIC_ACQUIRE);
  if (!g)
    return base_weight;
  uint32_t cw = __atomic_load_n(&g->cpu_weight, __ATOMIC_RELAXED);
  if (cw == 100 || cw == 0)
    return base_weight;
  uint64_t scaled = ((uint64_t)base_weight * (uint64_t)cw) / 100ULL;
  if (scaled < 1)
    scaled = 1;
  if (scaled > 1000000ULL)
    scaled = 1000000ULL;
  return (uint32_t)scaled;
}

void cgroupfs_account_cpu_tick(struct thread *t, uint64_t dt_ns,
                               uint64_t now_ns, bool in_user) {
  if (!t || !dt_ns)
    return;
  struct cgroupfs_group *leaf = __atomic_load_n(&t->cgroup, __ATOMIC_ACQUIRE);
  if (!leaf)
    return;

  for (struct cgroupfs_group *g = leaf; g; g = g->parent) {
    __atomic_add_fetch(&g->cpu_usage_ns, dt_ns, __ATOMIC_RELAXED);
    if (in_user)
      __atomic_add_fetch(&g->cpu_user_ns, dt_ns, __ATOMIC_RELAXED);
    else
      __atomic_add_fetch(&g->cpu_system_ns, dt_ns, __ATOMIC_RELAXED);

    uint64_t quota_us = __atomic_load_n(&g->cpu_quota_us, __ATOMIC_RELAXED);
    if (quota_us == UINT64_MAX)
      continue;

    uint64_t period_us = __atomic_load_n(&g->cpu_period_us, __ATOMIC_RELAXED);
    if (period_us < 1000)
      period_us = 1000;
    uint64_t period_ns = period_us * 1000ULL;
    uint64_t quota_ns = quota_us * 1000ULL;

    uint64_t pstart = __atomic_load_n(&g->cpu_period_start_ns, __ATOMIC_RELAXED);
    /* now_ns < pstart: the period began before the boot-time clock rebase
     * (see sched_account_cpu_time_locked); restart it instead of throttling
     * until a deadline seconds in the future. */
    if (pstart == 0 || now_ns < pstart || now_ns >= pstart + period_ns) {
      __atomic_store_n(&g->cpu_period_start_ns, now_ns, __ATOMIC_RELAXED);
      __atomic_store_n(&g->cpu_period_used_ns, dt_ns, __ATOMIC_RELAXED);
      __atomic_store_n(&g->cpu_throttled_until_ns, 0, __ATOMIC_RELAXED);
    } else {
      uint64_t used =
          __atomic_add_fetch(&g->cpu_period_used_ns, dt_ns, __ATOMIC_RELAXED);
      if (used >= quota_ns) {
        uint64_t until = pstart + period_ns;
        uint64_t prev =
            __atomic_load_n(&g->cpu_throttled_until_ns, __ATOMIC_RELAXED);
        if (prev < until) {
          __atomic_store_n(&g->cpu_throttled_until_ns, until, __ATOMIC_RELAXED);
          __atomic_add_fetch(&g->cpu_nr_throttled, 1, __ATOMIC_RELAXED);
          if (until > now_ns) {
            uint64_t stall = until - now_ns;
            __atomic_add_fetch(&g->cpu_throttled_ns, stall, __ATOMIC_RELAXED);
            psi_record_stall(PSI_CPU, g, false, stall);
          }
        }
      }
    }
  }
}

bool cgroupfs_is_throttled_or_frozen(struct thread *t, uint64_t now_ns) {
  return cgroupfs_throttle_until_ns(t, now_ns) != 0;
}

uint64_t cgroupfs_throttle_until_ns(struct thread *t, uint64_t now_ns) {
  /* Parking a thread that owns a disk slot or the journal would stop every
   * other group as well. It is parked when it leaves the hold. */
  if (!t || __atomic_load_n(&t->kernel_hold, __ATOMIC_ACQUIRE))
    return 0;
  struct cgroupfs_group *leaf = __atomic_load_n(&t->cgroup, __ATOMIC_ACQUIRE);
  if (!leaf)
    return 0;

  uint64_t max_until = 0;
  for (struct cgroupfs_group *g = leaf; g; g = g->parent) {
    if (__atomic_load_n(&g->frozen, __ATOMIC_RELAXED))
      return UINT64_MAX;
    uint64_t until =
        __atomic_load_n(&g->cpu_throttled_until_ns, __ATOMIC_RELAXED);
    if (until && now_ns < until && until > max_until)
      max_until = until;
  }
  return max_until;
}

/* ---------- PSI (Pressure Stall Information) ---------- */

static uint32_t calc_psi_ewma(uint32_t prev_bp, uint32_t sample_bp,
                              uint64_t exp_w) {
  uint64_t decayed = ((uint64_t)prev_bp * exp_w) / PSI_FIXED_1;
  uint64_t fresh = ((uint64_t)sample_bp * (PSI_FIXED_1 - exp_w)) / PSI_FIXED_1;
  uint64_t res = decayed + fresh;
  if (res > 10000)
    res = 10000;
  return (uint32_t)res;
}

static void psi_sample_state(struct psi_state *s, uint64_t now_ns) {
  uint64_t last = __atomic_load_n(&s->last_sample_ns, __ATOMIC_RELAXED);
  if (last == 0) {
    __atomic_store_n(&s->last_sample_ns, now_ns, __ATOMIC_RELAXED);
    s->some_prev_ns = __atomic_load_n(&s->some_total_ns, __ATOMIC_RELAXED);
    s->full_prev_ns = __atomic_load_n(&s->full_total_ns, __ATOMIC_RELAXED);
    return;
  }
  if (now_ns < last + PSI_SAMPLE_NS)
    return;
  uint64_t elapsed = now_ns - last;
  __atomic_store_n(&s->last_sample_ns, now_ns, __ATOMIC_RELAXED);

  uint64_t cur_some = __atomic_load_n(&s->some_total_ns, __ATOMIC_RELAXED);
  uint64_t cur_full = __atomic_load_n(&s->full_total_ns, __ATOMIC_RELAXED);
  uint64_t d_some = cur_some >= s->some_prev_ns ? cur_some - s->some_prev_ns : 0;
  uint64_t d_full = cur_full >= s->full_prev_ns ? cur_full - s->full_prev_ns : 0;
  s->some_prev_ns = cur_some;
  s->full_prev_ns = cur_full;

  uint32_t some_bp = (uint32_t)((d_some * 10000ULL) / elapsed);
  uint32_t full_bp = (uint32_t)((d_full * 10000ULL) / elapsed);
  if (some_bp > 10000) some_bp = 10000;
  if (full_bp > 10000) full_bp = 10000;

  s->some_avg10_bp = calc_psi_ewma(s->some_avg10_bp, some_bp, PSI_EXP_10);
  s->some_avg60_bp = calc_psi_ewma(s->some_avg60_bp, some_bp, PSI_EXP_60);
  s->some_avg300_bp = calc_psi_ewma(s->some_avg300_bp, some_bp, PSI_EXP_300);
  s->full_avg10_bp = calc_psi_ewma(s->full_avg10_bp, full_bp, PSI_EXP_10);
  s->full_avg60_bp = calc_psi_ewma(s->full_avg60_bp, full_bp, PSI_EXP_60);
  s->full_avg300_bp = calc_psi_ewma(s->full_avg300_bp, full_bp, PSI_EXP_300);
}

void psi_record_stall(enum psi_resource res, struct cgroupfs_group *g,
                      bool full, uint64_t stall_ns) {
  if (res > PSI_IO || !stall_ns)
    return;
  __atomic_add_fetch(&global_psi[res].some_total_ns, stall_ns, __ATOMIC_RELAXED);
  if (full)
    __atomic_add_fetch(&global_psi[res].full_total_ns, stall_ns, __ATOMIC_RELAXED);
  for (; g; g = g->parent) {
    __atomic_add_fetch(&g->psi[res].some_total_ns, stall_ns, __ATOMIC_RELAXED);
    if (full)
      __atomic_add_fetch(&g->psi[res].full_total_ns, stall_ns, __ATOMIC_RELAXED);
  }
}

void psi_tick(uint64_t now_ns) {
  static uint64_t last_global_tick_ns = 0;
  uint64_t prev = __atomic_load_n(&last_global_tick_ns, __ATOMIC_RELAXED);
  if (now_ns < prev + PSI_SAMPLE_NS)
    return;
  if (!__atomic_compare_exchange_n(&last_global_tick_ns, &prev, now_ns, false,
                                   __ATOMIC_RELAXED, __ATOMIC_RELAXED))
    return;

  for (int r = 0; r < 3; r++)
    psi_sample_state(&global_psi[r], now_ns);

  if (spinlock_try_acquire(&members_lock)) {
    for (struct cgroupfs_group *g = all_groups; g; g = g->next_all) {
      if (g->removed)
        continue;
      for (int r = 0; r < 3; r++)
        psi_sample_state(&g->psi[r], now_ns);
    }
    spinlock_release(&members_lock);
  }
}

uint32_t psi_format(enum psi_resource res, struct cgroupfs_group *g,
                    char *buf, uint32_t cap) {
  if (res > PSI_IO || !buf || !cap)
    return 0;
  const struct psi_state *s = g ? &g->psi[res] : &global_psi[res];
  uint64_t some_us = __atomic_load_n(&s->some_total_ns, __ATOMIC_RELAXED) / 1000ULL;
  uint64_t full_us = __atomic_load_n(&s->full_total_ns, __ATOMIC_RELAXED) / 1000ULL;

  if (res == PSI_CPU && !g) {
    return (uint32_t)snprintf(
        buf, cap,
        "some avg10=%u.%02u avg60=%u.%02u avg300=%u.%02u total=%llu\n",
        s->some_avg10_bp / 100, s->some_avg10_bp % 100,
        s->some_avg60_bp / 100, s->some_avg60_bp % 100,
        s->some_avg300_bp / 100, s->some_avg300_bp % 100,
        (unsigned long long)some_us);
  }
  return (uint32_t)snprintf(
      buf, cap,
      "some avg10=%u.%02u avg60=%u.%02u avg300=%u.%02u total=%llu\n"
      "full avg10=%u.%02u avg60=%u.%02u avg300=%u.%02u total=%llu\n",
      s->some_avg10_bp / 100, s->some_avg10_bp % 100,
      s->some_avg60_bp / 100, s->some_avg60_bp % 100,
      s->some_avg300_bp / 100, s->some_avg300_bp % 100,
      (unsigned long long)some_us,
      s->full_avg10_bp / 100, s->full_avg10_bp % 100,
      s->full_avg60_bp / 100, s->full_avg60_bp % 100,
      s->full_avg300_bp / 100, s->full_avg300_bp % 100,
      (unsigned long long)full_us);
}
