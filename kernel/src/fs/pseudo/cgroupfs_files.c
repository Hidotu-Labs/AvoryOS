#include "cgroupfs_internal.h"

/* ---------- VFS read/write handlers ---------- */

struct procs_buf {
  char *out;
  uint32_t len, cap;
};

static bool group_is_frozen(const struct cgroupfs_group *g) {
  for (; g; g = g->parent) {
    if (__atomic_load_n(&g->frozen, __ATOMIC_RELAXED))
      return true;
  }
  return false;
}

static void update_tgid_threads_cgroup(uint32_t tgid,
                                       struct cgroupfs_group *group) {
  hal_irq_state_t flags = hal_irq_save();
  spinlock_acquire(&tid_lock);
  for (struct thread *t = global_thread_list; t; t = t->global_next) {
    uint32_t t_tgid = t->tgid ? t->tgid : t->tid;
    if (t_tgid == tgid)
      __atomic_store_n(&t->cgroup, group, __ATOMIC_RELEASE);
  }
  spinlock_release(&tid_lock);
  hal_irq_restore(flags);
}

static void move_process(uint32_t tgid, struct cgroupfs_group *group) {
  struct cgroupfs_member *spare =
      group ? kmalloc(sizeof(struct cgroupfs_member)) : NULL;
  spinlock_acquire(&members_lock);
  struct cgroupfs_group *old = attach_locked(tgid, group, spare);
  spinlock_release(&members_lock);
  update_tgid_threads_cgroup(tgid, group);
  if (old && old != group)
    notify_emptied(old, group);
}

/* ---------- Helpers for parsing / formatting ---------- */

static uint32_t copy_window(const char *text, uint32_t len, uint32_t offset,
                            uint32_t size, uint8_t *buffer) {
  if (offset >= len)
    return 0;
  if (size > len - offset)
    size = len - offset;
  memcpy(buffer, text + offset, size);
  return size;
}

static struct cgroupfs_group *group_of(vfs_node_t *node) {
  return (struct cgroupfs_group *)node->ptr;
}

static bool parse_u64_or_max(const uint8_t *buf, uint32_t size,
                             uint64_t *out) {
  uint32_t i = 0;
  while (i < size && (buf[i] == ' ' || buf[i] == '\t'))
    i++;
  if (i + 3 <= size && strncmp((const char *)buf + i, "max", 3) == 0) {
    *out = UINT64_MAX;
    return true;
  }
  if (i >= size || buf[i] < '0' || buf[i] > '9')
    return false;
  uint64_t val = 0;
  while (i < size && buf[i] >= '0' && buf[i] <= '9') {
    val = val * 10 + (uint64_t)(buf[i] - '0');
    i++;
  }
  *out = val;
  return true;
}

static uint32_t format_u64_or_max(char *buf, uint32_t cap, uint64_t val) {
  if (val == UINT64_MAX)
    return (uint32_t)snprintf(buf, cap, "max\n");
  return (uint32_t)snprintf(buf, cap, "%llu\n", (unsigned long long)val);
}

static void append_pid(uint32_t tgid, void *ctx) {
  struct procs_buf *b = ctx;
  uint32_t visible = pid_namespace_visible(sched_get_current(), tgid);
  if (!visible || b->len + 12 > b->cap)
    return;
  b->len += (uint32_t)snprintf(b->out + b->len, b->cap - b->len, "%u\n",
                               visible);
}

static uint32_t cgroupfs_procs_read(vfs_node_t *node, uint32_t offset,
                                    uint32_t size, uint8_t *buffer) {
  struct cgroupfs_group *g = group_of(node);
  if (!g)
    return 0;
  spinlock_acquire(&members_lock);
  uint32_t count = walk_members_locked(g, false, NULL, NULL);
  spinlock_release(&members_lock);

  struct procs_buf b = {.len = 0, .cap = (count + 8) * 12};
  b.out = kmalloc(b.cap);
  if (!b.out)
    return 0;
  spinlock_acquire(&members_lock);
  walk_members_locked(g, false, append_pid, &b);
  spinlock_release(&members_lock);
  uint32_t n = copy_window(b.out, b.len, offset, size, buffer);
  kfree(b.out);
  return n;
}

static uint32_t cgroupfs_procs_write(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer) {
  (void)offset;
  struct cgroupfs_group *g = group_of(node);
  if (!g || g->removed)
    return size;
  uint32_t pid = 0;
  for (uint32_t i = 0; i < size && buffer[i] >= '0' && buffer[i] <= '9'; i++)
    pid = pid * 10 + (uint32_t)(buffer[i] - '0');

  struct thread *current = sched_get_current();
  uint32_t tgid = 0;
  if (pid == 0) {
    tgid = current ? (current->tgid ? current->tgid : current->tid) : 0;
  } else {
    struct sched_thread_snapshot s;
    if (sched_get_thread_snapshot(pid, &s))
      tgid = s.tgid ? s.tgid : s.tid;
  }
  if (tgid)
    move_process(tgid, g);
  return size;
}

static uint32_t cgroupfs_events_read(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer) {
  struct cgroupfs_group *g = group_of(node);
  if (!g)
    return 0;
  spinlock_acquire(&members_lock);
  bool populated = walk_members_locked(g, true, NULL, NULL) != 0;
  spinlock_release(&members_lock);
  bool frozen = group_is_frozen(g);
  char text[48];
  int len = snprintf(text, sizeof(text), "populated %d\nfrozen %d\n",
                     populated ? 1 : 0, frozen ? 1 : 0);
  return copy_window(text, (uint32_t)len, offset, size, buffer);
}

static uint32_t cgroupfs_kill_write(vfs_node_t *node, uint32_t offset,
                                    uint32_t size, uint8_t *buffer) {
  (void)offset;
  struct cgroupfs_group *g = group_of(node);
  uint64_t val = 0;
  if (g && parse_u64_or_max(buffer, size, &val) && val == 1)
    kill_subtree(g);
  return size;
}

static uint32_t cgroupfs_freeze_read(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer) {
  struct cgroupfs_group *g = group_of(node);
  if (!g)
    return 0;
  char text[8];
  int len = snprintf(text, sizeof(text), "%d\n",
                     __atomic_load_n(&g->frozen, __ATOMIC_RELAXED) ? 1 : 0);
  return copy_window(text, (uint32_t)len, offset, size, buffer);
}

static uint32_t cgroupfs_freeze_write(vfs_node_t *node, uint32_t offset,
                                      uint32_t size, uint8_t *buffer) {
  (void)offset;
  struct cgroupfs_group *g = group_of(node);
  uint64_t val = 0;
  if (!g || !parse_u64_or_max(buffer, size, &val))
    return size;
  bool next = (val != 0);
  bool prev = __atomic_exchange_n(&g->frozen, next, __ATOMIC_ACQ_REL);
  if (prev != next && g->events)
    inotify_notify(g->events, IN_MODIFY, NULL, 0);
  return size;
}

static uint32_t cgroupfs_controllers_read(vfs_node_t *node, uint32_t offset,
                                          uint32_t size, uint8_t *buffer) {
  (void)node;
  const char *text = "cpu memory pids\n";
  return copy_window(text, (uint32_t)strlen(text), offset, size, buffer);
}

static uint32_t cgroupfs_subtree_read(vfs_node_t *node, uint32_t offset,
                                      uint32_t size, uint8_t *buffer) {
  struct cgroupfs_group *g = group_of(node);
  if (!g)
    return 0;
  uint32_t m = __atomic_load_n(&g->subtree_control, __ATOMIC_RELAXED);
  char text[64];
  int len = 0;
  if (m & CGROUP_CTRL_CPU)
    len += snprintf(text + len, sizeof(text) - (size_t)len, "%scpu",
                    len ? " " : "");
  if (m & CGROUP_CTRL_MEMORY)
    len += snprintf(text + len, sizeof(text) - (size_t)len, "%smemory",
                    len ? " " : "");
  if (m & CGROUP_CTRL_PIDS)
    len += snprintf(text + len, sizeof(text) - (size_t)len, "%spids",
                    len ? " " : "");
  len += snprintf(text + len, sizeof(text) - (size_t)len, "\n");
  return copy_window(text, (uint32_t)len, offset, size, buffer);
}

static uint32_t cgroupfs_subtree_write(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer) {
  (void)offset;
  struct cgroupfs_group *g = group_of(node);
  if (!g)
    return size;
  uint32_t m = __atomic_load_n(&g->subtree_control, __ATOMIC_RELAXED);
  uint32_t i = 0;
  while (i < size) {
    while (i < size && (buffer[i] == ' ' || buffer[i] == '\t' ||
                        buffer[i] == '\n' || buffer[i] == '\r'))
      i++;
    if (i >= size)
      break;
    bool add = true;
    if (buffer[i] == '+') {
      add = true;
      i++;
    } else if (buffer[i] == '-') {
      add = false;
      i++;
    }
    uint32_t start = i;
    while (i < size && buffer[i] != ' ' && buffer[i] != '\t' &&
           buffer[i] != '\n' && buffer[i] != '\r')
      i++;
    uint32_t len = i - start;
    uint32_t bit = 0;
    if (len == 3 && strncmp((const char *)buffer + start, "cpu", 3) == 0)
      bit = CGROUP_CTRL_CPU;
    else if (len == 6 && strncmp((const char *)buffer + start, "memory", 6) == 0)
      bit = CGROUP_CTRL_MEMORY;
    else if (len == 4 && strncmp((const char *)buffer + start, "pids", 4) == 0)
      bit = CGROUP_CTRL_PIDS;
    if (add)
      m |= bit;
    else
      m &= ~bit;
  }
  __atomic_store_n(&g->subtree_control, m, __ATOMIC_RELAXED);
  return size;
}

static uint32_t cgroupfs_cpu_weight_read(vfs_node_t *node, uint32_t offset,
                                         uint32_t size, uint8_t *buffer) {
  struct cgroupfs_group *g = group_of(node);
  if (!g)
    return 0;
  char text[24];
  int len = snprintf(text, sizeof(text), "%u\n",
                     __atomic_load_n(&g->cpu_weight, __ATOMIC_RELAXED));
  return copy_window(text, (uint32_t)len, offset, size, buffer);
}

static uint32_t cgroupfs_cpu_weight_write(vfs_node_t *node, uint32_t offset,
                                          uint32_t size, uint8_t *buffer) {
  (void)offset;
  struct cgroupfs_group *g = group_of(node);
  uint64_t val = 0;
  if (!g || !parse_u64_or_max(buffer, size, &val))
    return size;
  if (val < 1)
    val = 1;
  if (val > 10000)
    val = 10000;
  __atomic_store_n(&g->cpu_weight, (uint32_t)val, __ATOMIC_RELAXED);
  return size;
}

static uint32_t cgroupfs_cpu_max_read(vfs_node_t *node, uint32_t offset,
                                      uint32_t size, uint8_t *buffer) {
  struct cgroupfs_group *g = group_of(node);
  if (!g)
    return 0;
  uint64_t q = __atomic_load_n(&g->cpu_quota_us, __ATOMIC_RELAXED);
  uint64_t p = __atomic_load_n(&g->cpu_period_us, __ATOMIC_RELAXED);
  char text[64];
  int len;
  if (q == UINT64_MAX)
    len = snprintf(text, sizeof(text), "max %llu\n", (unsigned long long)p);
  else
    len = snprintf(text, sizeof(text), "%llu %llu\n", (unsigned long long)q,
                   (unsigned long long)p);
  return copy_window(text, (uint32_t)len, offset, size, buffer);
}

static uint32_t cgroupfs_cpu_max_write(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer) {
  (void)offset;
  struct cgroupfs_group *g = group_of(node);
  if (!g)
    return size;
  uint64_t quota = UINT64_MAX;
  if (!parse_u64_or_max(buffer, size, &quota))
    return size;
  /* Check for optional second field: period_us */
  uint32_t i = 0;
  while (i < size && (buffer[i] == ' ' || buffer[i] == '\t'))
    i++;
  while (i < size && buffer[i] != ' ' && buffer[i] != '\t' &&
         buffer[i] != '\n' && buffer[i] != '\r')
    i++;
  while (i < size && (buffer[i] == ' ' || buffer[i] == '\t'))
    i++;
  if (i < size && buffer[i] >= '0' && buffer[i] <= '9') {
    uint64_t period = 0;
    if (parse_u64_or_max(buffer + i, size - i, &period) &&
        period != UINT64_MAX) {
      if (period < 1000)
        period = 1000;
      if (period > 1000000)
        period = 1000000;
      __atomic_store_n(&g->cpu_period_us, period, __ATOMIC_RELAXED);
    }
  }
  if (quota != UINT64_MAX && quota < 1000)
    quota = 1000;
  __atomic_store_n(&g->cpu_quota_us, quota, __ATOMIC_RELAXED);
  __atomic_store_n(&g->cpu_throttled_until_ns, 0, __ATOMIC_RELAXED);
  return size;
}

static uint32_t cgroupfs_cpu_stat_read(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer) {
  struct cgroupfs_group *g = group_of(node);
  if (!g)
    return 0;
  char text[256];
  int len = snprintf(
      text, sizeof(text),
      "usage_usec %llu\nuser_usec %llu\nsystem_usec %llu\n"
      "nr_periods 0\nnr_throttled %llu\nthrottled_usec %llu\n",
      (unsigned long long)(__atomic_load_n(&g->cpu_usage_ns, __ATOMIC_RELAXED) / 1000ULL),
      (unsigned long long)(__atomic_load_n(&g->cpu_user_ns, __ATOMIC_RELAXED) / 1000ULL),
      (unsigned long long)(__atomic_load_n(&g->cpu_system_ns, __ATOMIC_RELAXED) / 1000ULL),
      (unsigned long long)__atomic_load_n(&g->cpu_nr_throttled, __ATOMIC_RELAXED),
      (unsigned long long)(__atomic_load_n(&g->cpu_throttled_ns, __ATOMIC_RELAXED) / 1000ULL));
  return copy_window(text, (uint32_t)len, offset, size, buffer);
}

static uint32_t cgroupfs_mem_current_read(vfs_node_t *node, uint32_t offset,
                                          uint32_t size, uint8_t *buffer) {
  struct cgroupfs_group *g = group_of(node);
  if (!g)
    return 0;
  uint64_t bytes = compute_subtree_mem_bytes(g, NULL);
  char text[32];
  int len = snprintf(text, sizeof(text), "%llu\n", (unsigned long long)bytes);
  return copy_window(text, (uint32_t)len, offset, size, buffer);
}

static uint32_t cgroupfs_mem_min_read(vfs_node_t *node, uint32_t offset,
                                      uint32_t size, uint8_t *buffer) {
  struct cgroupfs_group *g = group_of(node);
  char text[32];
  uint32_t len = g ? format_u64_or_max(text, sizeof(text), g->mem_min) : 0;
  return copy_window(text, len, offset, size, buffer);
}
static uint32_t cgroupfs_mem_min_write(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer) {
  (void)offset;
  struct cgroupfs_group *g = group_of(node);
  uint64_t val = 0;
  if (g && parse_u64_or_max(buffer, size, &val))
    __atomic_store_n(&g->mem_min, val == UINT64_MAX ? 0 : val, __ATOMIC_RELAXED);
  return size;
}

static uint32_t cgroupfs_mem_low_read(vfs_node_t *node, uint32_t offset,
                                      uint32_t size, uint8_t *buffer) {
  struct cgroupfs_group *g = group_of(node);
  char text[32];
  uint32_t len = g ? format_u64_or_max(text, sizeof(text), g->mem_low) : 0;
  return copy_window(text, len, offset, size, buffer);
}
static uint32_t cgroupfs_mem_low_write(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer) {
  (void)offset;
  struct cgroupfs_group *g = group_of(node);
  uint64_t val = 0;
  if (g && parse_u64_or_max(buffer, size, &val))
    __atomic_store_n(&g->mem_low, val == UINT64_MAX ? 0 : val, __ATOMIC_RELAXED);
  return size;
}

static uint32_t cgroupfs_mem_high_read(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer) {
  struct cgroupfs_group *g = group_of(node);
  char text[32];
  uint32_t len = g ? format_u64_or_max(text, sizeof(text),
                                       __atomic_load_n(&g->mem_high, __ATOMIC_RELAXED))
                   : 0;
  return copy_window(text, len, offset, size, buffer);
}
static uint32_t cgroupfs_mem_high_write(vfs_node_t *node, uint32_t offset,
                                        uint32_t size, uint8_t *buffer) {
  (void)offset;
  struct cgroupfs_group *g = group_of(node);
  uint64_t val = UINT64_MAX;
  if (g && parse_u64_or_max(buffer, size, &val)) {
    __atomic_store_n(&g->mem_high, val, __ATOMIC_RELAXED);
    __atomic_store_n(&g->mem_credit, 0, __ATOMIC_RELAXED);
  }
  return size;
}

static uint32_t cgroupfs_mem_max_read(vfs_node_t *node, uint32_t offset,
                                      uint32_t size, uint8_t *buffer) {
  struct cgroupfs_group *g = group_of(node);
  char text[32];
  uint32_t len = g ? format_u64_or_max(text, sizeof(text),
                                       __atomic_load_n(&g->mem_max, __ATOMIC_RELAXED))
                   : 0;
  return copy_window(text, len, offset, size, buffer);
}
static uint32_t cgroupfs_mem_max_write(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer) {
  (void)offset;
  struct cgroupfs_group *g = group_of(node);
  uint64_t val = UINT64_MAX;
  if (g && parse_u64_or_max(buffer, size, &val)) {
    __atomic_store_n(&g->mem_max, val, __ATOMIC_RELAXED);
    __atomic_store_n(&g->mem_credit, 0, __ATOMIC_RELAXED);
  }
  return size;
}

static uint32_t cgroupfs_mem_oom_group_read(vfs_node_t *node, uint32_t offset,
                                            uint32_t size, uint8_t *buffer) {
  struct cgroupfs_group *g = group_of(node);
  if (!g)
    return 0;
  char text[8];
  int len = snprintf(text, sizeof(text), "%d\n",
                     __atomic_load_n(&g->mem_oom_group, __ATOMIC_RELAXED) ? 1 : 0);
  return copy_window(text, (uint32_t)len, offset, size, buffer);
}
static uint32_t cgroupfs_mem_oom_group_write(vfs_node_t *node, uint32_t offset,
                                             uint32_t size, uint8_t *buffer) {
  (void)offset;
  struct cgroupfs_group *g = group_of(node);
  uint64_t val = 0;
  if (g && parse_u64_or_max(buffer, size, &val))
    __atomic_store_n(&g->mem_oom_group, val != 0, __ATOMIC_RELAXED);
  return size;
}

static uint32_t cgroupfs_mem_events_read(vfs_node_t *node, uint32_t offset,
                                         uint32_t size, uint8_t *buffer) {
  struct cgroupfs_group *g = group_of(node);
  if (!g)
    return 0;
  char text[160];
  int len = snprintf(
      text, sizeof(text),
      "low %llu\nhigh %llu\nmax %llu\noom %llu\noom_kill %llu\n",
      (unsigned long long)__atomic_load_n(&g->mem_events_low, __ATOMIC_RELAXED),
      (unsigned long long)__atomic_load_n(&g->mem_events_high, __ATOMIC_RELAXED),
      (unsigned long long)__atomic_load_n(&g->mem_events_max, __ATOMIC_RELAXED),
      (unsigned long long)__atomic_load_n(&g->mem_events_oom, __ATOMIC_RELAXED),
      (unsigned long long)__atomic_load_n(&g->mem_events_oom_kill, __ATOMIC_RELAXED));
  return copy_window(text, (uint32_t)len, offset, size, buffer);
}

static uint32_t cgroupfs_mem_stat_read(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer) {
  struct cgroupfs_group *g = group_of(node);
  if (!g)
    return 0;
  uint64_t bytes = compute_subtree_mem_bytes(g, NULL);
  char text[64];
  int len = snprintf(text, sizeof(text), "anon %llu\n",
                     (unsigned long long)bytes);
  return copy_window(text, (uint32_t)len, offset, size, buffer);
}

static uint32_t cgroupfs_pids_current_read(vfs_node_t *node, uint32_t offset,
                                           uint32_t size, uint8_t *buffer) {
  struct cgroupfs_group *g = group_of(node);
  if (!g)
    return 0;
  spinlock_acquire(&members_lock);
  uint32_t cur = walk_members_locked(g, true, NULL, NULL);
  spinlock_release(&members_lock);
  char text[24];
  int len = snprintf(text, sizeof(text), "%u\n", cur);
  return copy_window(text, (uint32_t)len, offset, size, buffer);
}

static uint32_t cgroupfs_pids_max_read(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer) {
  struct cgroupfs_group *g = group_of(node);
  char text[32];
  uint32_t len = g ? format_u64_or_max(text, sizeof(text),
                                       __atomic_load_n(&g->pids_max, __ATOMIC_RELAXED))
                   : 0;
  return copy_window(text, len, offset, size, buffer);
}
static uint32_t cgroupfs_pids_max_write(vfs_node_t *node, uint32_t offset,
                                        uint32_t size, uint8_t *buffer) {
  (void)offset;
  struct cgroupfs_group *g = group_of(node);
  uint64_t val = UINT64_MAX;
  if (g && parse_u64_or_max(buffer, size, &val))
    __atomic_store_n(&g->pids_max, val, __ATOMIC_RELAXED);
  return size;
}

static uint32_t cgroupfs_pids_events_read(vfs_node_t *node, uint32_t offset,
                                          uint32_t size, uint8_t *buffer) {
  struct cgroupfs_group *g = group_of(node);
  if (!g)
    return 0;
  char text[32];
  int len = snprintf(
      text, sizeof(text), "max %llu\n",
      (unsigned long long)__atomic_load_n(&g->pids_events_max, __ATOMIC_RELAXED));
  return copy_window(text, (uint32_t)len, offset, size, buffer);
}

static uint32_t cgroupfs_cpu_pressure_read(vfs_node_t *node, uint32_t offset,
                                           uint32_t size, uint8_t *buffer) {
  char text[256];
  uint32_t len = psi_format(PSI_CPU, group_of(node), text, sizeof(text));
  return copy_window(text, len, offset, size, buffer);
}

static uint32_t cgroupfs_mem_pressure_read(vfs_node_t *node, uint32_t offset,
                                           uint32_t size, uint8_t *buffer) {
  char text[256];
  uint32_t len = psi_format(PSI_MEMORY, group_of(node), text, sizeof(text));
  return copy_window(text, len, offset, size, buffer);
}

static uint32_t cgroupfs_io_pressure_read(vfs_node_t *node, uint32_t offset,
                                          uint32_t size, uint8_t *buffer) {
  char text[256];
  uint32_t len = psi_format(PSI_IO, group_of(node), text, sizeof(text));
  return copy_window(text, len, offset, size, buffer);
}

static uint32_t cgroupfs_pressure_write(vfs_node_t *node, uint32_t offset,
                                        uint32_t size, uint8_t *buffer) {
  (void)node;
  (void)offset;
  if (!buffer || size == 0)
    return (uint32_t)-22; /* -EINVAL */
  return size;
}

void cgroupfs_bind_file(vfs_node_t *file, struct cgroupfs_group *group,
                        enum cgroupfs_file kind) {
  file->ptr = (vfs_node_t *)group;
  file->write = NULL;
  switch (kind) {
  case CGROUPFS_PROCS:
  case CGROUPFS_THREADS:
    file->read = cgroupfs_procs_read;
    file->write = cgroupfs_procs_write;
    break;
  case CGROUPFS_EVENTS:
    file->read = cgroupfs_events_read;
    group->events = file;
    break;
  case CGROUPFS_KILL:
    file->write = cgroupfs_kill_write;
    break;
  case CGROUPFS_FREEZE:
    file->read = cgroupfs_freeze_read;
    file->write = cgroupfs_freeze_write;
    break;
  case CGROUPFS_CONTROLLERS:
    file->read = cgroupfs_controllers_read;
    break;
  case CGROUPFS_SUBTREE_CONTROL:
    file->read = cgroupfs_subtree_read;
    file->write = cgroupfs_subtree_write;
    break;
  case CGROUPFS_CPU_WEIGHT:
    file->read = cgroupfs_cpu_weight_read;
    file->write = cgroupfs_cpu_weight_write;
    break;
  case CGROUPFS_CPU_MAX:
    file->read = cgroupfs_cpu_max_read;
    file->write = cgroupfs_cpu_max_write;
    break;
  case CGROUPFS_CPU_STAT:
    file->read = cgroupfs_cpu_stat_read;
    break;
  case CGROUPFS_CPU_PRESSURE:
    file->read = cgroupfs_cpu_pressure_read;
    file->write = cgroupfs_pressure_write;
    break;
  case CGROUPFS_MEM_CURRENT:
    file->read = cgroupfs_mem_current_read;
    break;
  case CGROUPFS_MEM_MIN:
    file->read = cgroupfs_mem_min_read;
    file->write = cgroupfs_mem_min_write;
    break;
  case CGROUPFS_MEM_LOW:
    file->read = cgroupfs_mem_low_read;
    file->write = cgroupfs_mem_low_write;
    break;
  case CGROUPFS_MEM_HIGH:
    file->read = cgroupfs_mem_high_read;
    file->write = cgroupfs_mem_high_write;
    break;
  case CGROUPFS_MEM_MAX:
    file->read = cgroupfs_mem_max_read;
    file->write = cgroupfs_mem_max_write;
    break;
  case CGROUPFS_MEM_OOM_GROUP:
    file->read = cgroupfs_mem_oom_group_read;
    file->write = cgroupfs_mem_oom_group_write;
    break;
  case CGROUPFS_MEM_EVENTS:
    file->read = cgroupfs_mem_events_read;
    break;
  case CGROUPFS_MEM_STAT:
    file->read = cgroupfs_mem_stat_read;
    break;
  case CGROUPFS_MEM_PRESSURE:
    file->read = cgroupfs_mem_pressure_read;
    file->write = cgroupfs_pressure_write;
    break;
  case CGROUPFS_PIDS_CURRENT:
    file->read = cgroupfs_pids_current_read;
    break;
  case CGROUPFS_PIDS_MAX:
    file->read = cgroupfs_pids_max_read;
    file->write = cgroupfs_pids_max_write;
    break;
  case CGROUPFS_PIDS_EVENTS:
    file->read = cgroupfs_pids_events_read;
    break;
  case CGROUPFS_IO_PRESSURE:
    file->read = cgroupfs_io_pressure_read;
    file->write = cgroupfs_pressure_write;
    break;
  }
}

void cgroupfs_fork(struct thread *parent, struct thread *child) {
  if (!parent || !child)
    return;
  uint32_t ptgid = parent->tgid ? parent->tgid : parent->tid;
  uint32_t ctgid = child->tgid ? child->tgid : child->tid;
  struct cgroupfs_member *spare = kmalloc(sizeof(struct cgroupfs_member));
  spinlock_acquire(&members_lock);
  struct cgroupfs_group *group = NULL;
  for (struct cgroupfs_member *m = *bucket_of(ptgid); m; m = m->next) {
    if (m->tgid == ptgid) {
      group = m->group;
      break;
    }
  }
  attach_locked(ctgid, group, spare);
  spinlock_release(&members_lock);
  __atomic_store_n(&child->cgroup, group, __ATOMIC_RELEASE);
}

int cgroupfs_clone_into(struct thread *child, vfs_node_t *dir) {
  struct cgroupfs_group *group = tmpfs_cgroup_of(dir);
  if (!group || group->removed)
    return -9; /* EBADF: not a cgroup2 directory */
  move_process(child->tgid ? child->tgid : child->tid, group);
  return 0;
}
