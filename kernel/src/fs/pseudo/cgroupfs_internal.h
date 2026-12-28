/* Shared by cgroupfs.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_PSEUDO_CGROUPFS_INTERNAL_H
#define SRC_FS_PSEUDO_CGROUPFS_INTERNAL_H

#include <ascension/fs/cgroup_mem_credit.h>
#include <ascension/fs/cgroupfs.h>
#include <ascension/fs/inotify.h>
#include <ascension/fs/tmpfs.h>
#include "apic/lapic_timer.h"
#include "lib/string.h"
#include "lock/spinlock.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/vmm.h>
#include <ascension/mm/zram.h>
#include <ascension/sched/pid_namespace.h>
#include <ascension/sched/sched.h>

#define CGROUP_CTRL_CPU    (1U << 0)
#define CGROUP_CTRL_MEMORY (1U << 1)
#define CGROUP_CTRL_PIDS   (1U << 2)

struct psi_state {
  uint64_t some_total_ns;
  uint64_t full_total_ns;
  uint64_t some_prev_ns;
  uint64_t full_prev_ns;
  uint32_t some_avg10_bp;  /* basis points: 10000 = 100.00% */
  uint32_t some_avg60_bp;
  uint32_t some_avg300_bp;
  uint32_t full_avg10_bp;
  uint32_t full_avg60_bp;
  uint32_t full_avg300_bp;
  uint64_t last_sample_ns;
};

struct cgroupfs_group {
  struct cgroupfs_group *parent;
  struct cgroupfs_group *next_all;
  /* Directory name below the parent; empty for a hierarchy root. Written
   * once before the group is reachable from the filesystem. */
  char name[VFS_NAME_MAX + 1];
  vfs_node_t *events; /* cgroup.events, for IN_MODIFY when empty/frozen */
  bool removed;

  /* Core state */
  bool frozen;
  uint32_t subtree_control;

  /* CPU controller */
  uint32_t cpu_weight;        /* 1..10000, default 100 */
  uint64_t cpu_quota_us;      /* UINT64_MAX = "max" */
  uint64_t cpu_period_us;     /* default 100000 */
  uint64_t cpu_period_start_ns;
  uint64_t cpu_period_used_ns;
  uint64_t cpu_throttled_until_ns;
  uint64_t cpu_usage_ns;
  uint64_t cpu_user_ns;
  uint64_t cpu_system_ns;
  uint64_t cpu_nr_throttled;
  uint64_t cpu_throttled_ns;

  /* Memory controller */
  uint64_t mem_min;
  uint64_t mem_low;
  uint64_t mem_high;          /* UINT64_MAX = "max" */
  uint64_t mem_max;           /* UINT64_MAX = "max" */
  uint32_t mem_credit;        /* faults left before the next measurement */
  uint64_t mem_measured_ms;
  uint64_t mem_high_ms;       /* last reclaim for memory.high */
  bool mem_oom_group;
  uint64_t mem_events_low;
  uint64_t mem_events_high;
  uint64_t mem_events_max;
  uint64_t mem_events_oom;
  uint64_t mem_events_oom_kill;

  /* PIDs controller */
  uint64_t pids_max;          /* UINT64_MAX = "max" */
  uint64_t pids_events_max;

  /* Per-cgroup PSI */
  struct psi_state psi[3];
};

struct cgroupfs_member {
  uint32_t tgid;
  struct cgroupfs_group *group;
  struct cgroupfs_member *next;
};

#define CGROUPFS_BUCKETS 256

struct kill_list_ctx {
  uint32_t tgids[64];
  uint32_t count;
};

extern spinlock_t tid_lock;
extern struct thread *global_thread_list;
extern void signal_send(struct thread *t, int sig);

extern struct cgroupfs_member *cgroupfs_members[CGROUPFS_BUCKETS];
extern spinlock_t members_lock;
uint32_t walk_members_locked(struct cgroupfs_group *group, bool subtree,
                                    void (*fn)(uint32_t tgid, void *ctx),
                                    void *ctx);
struct cgroupfs_group *attach_locked(uint32_t tgid,
                                            struct cgroupfs_group *group,
                                            struct cgroupfs_member *spare);
void notify_emptied(struct cgroupfs_group *left,
                           struct cgroupfs_group *joined);
uint64_t compute_subtree_mem_bytes(struct cgroupfs_group *g,
                                          uint32_t *largest_tgid_out);
void collect_kill_tgid_cb(uint32_t tgid, void *raw);
void kill_tgid_list(const uint32_t *tgids, uint32_t count);
uint32_t psi_format(enum psi_resource res, struct cgroupfs_group *g,
                    char *buf, uint32_t cap);

static inline struct cgroupfs_member **bucket_of(uint32_t tgid) {
  return &cgroupfs_members[tgid % CGROUPFS_BUCKETS];
}

static inline void kill_subtree(struct cgroupfs_group *g) {
  struct kill_list_ctx ctx;
  ctx.count = 0;
  spinlock_acquire(&members_lock);
  walk_members_locked(g, true, collect_kill_tgid_cb, &ctx);
  spinlock_release(&members_lock);
  kill_tgid_list(ctx.tgids, ctx.count);
}

#endif
