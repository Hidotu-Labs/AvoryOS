/*
 * Out-of-memory handling for user page faults.
 *
 * A fault that found no free page used to kill the process that took it. That
 * is whoever touched memory next, not whoever used it up: opening tabs in
 * Firefox could kill Xorg, Cinnamon or PID 1. It also gave up while swap still
 * had room, because another CPU was already reclaiming.
 *
 * Now faults stop at a small reserve, wait for reclaim, and only when that
 * makes no progress is the largest process killed. The reserve keeps the
 * kernel's own allocations (signals, exit, compression) working meanwhile.
 */
#include "../console/klog.h"
#include "../apic/lapic_timer.h"
#include "../lib/string.h"
#include <ascension/fs/vfs.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vma.h>
#include <ascension/mm/vmm.h>
#include <ascension/mm/zram.h>
#include <ascension/sched/capability.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/sched_internal.h>
#include "vmm_internal.h"

#define OOM_NAP_MS 4
#define OOM_STALL_ROUNDS 50      /* rounds without progress before a kill */
#define OOM_GIVE_UP_MS 5000      /* or this long without reaching the reserve */
#define ALLOC_MARGIN_PAGES 64
#define ALLOC_STALL_MS 1000      /* vmm_make_room_for_page() without progress */
#define OOM_VICTIM_WAIT_MS 5000  /* let one victim exit before the next */
#define OOM_SETTLE_MS 500        /* its memory comes back a little later */
#define OOM_MAX_GROUPS 2048

extern spinlock_t tid_lock;
extern struct thread *global_thread_list;
extern void signal_send(struct thread *t, int sig);
extern int signal_send_tgid(uint32_t tgid, int sig, uint32_t sender_pid);

static uint32_t oom_busy; /* owns the arrays and the victim fields */
static struct { uint32_t tgid; int adj; } oom_groups[OOM_MAX_GROUPS];
static uint32_t oom_victim;
static uint64_t oom_victim_ms;
static uint64_t oom_freed_ms; /* when the last victim was gone */

uint64_t vmm_oom_reserve_pages(void) {
  static uint64_t reserve;
  if (!reserve) {
    uint64_t pages = pmm_get_usable_memory() / PAGE_SIZE / 512;
    reserve = pages < 512 ? 512 : pages > 4096 ? 4096 : pages;
  }
  return reserve;
}

static bool oom_dying(struct thread *t) {
  return t->killed ||
         (__atomic_load_n(&t->pending_signals, __ATOMIC_ACQUIRE) &
          (1ULL << (SIGKILL - 1)));
}

static void oom_nap(struct thread *self) {
  sched_prepare_sleep(self, lapic_timer_get_ticks() + OOM_NAP_MS);
  sched_yield();
  self->wakeup_ticks = 0;
  self->state = THREAD_RUNNING;
}

static bool thread_live(const struct thread *t) {
  return t->state != THREAD_DEAD && t->state != THREAD_ZOMBIE;
}

static struct thread *group_thread_locked(uint32_t tgid) {
  for (struct thread *t = global_thread_list; t; t = t->global_next)
    if (t->tgid == tgid && thread_live(t))
      return t;
  return NULL;
}

static uint64_t group_pages(uint32_t tgid) {
  uint64_t resident = 0, swapped = 0;
  uint32_t tid = 0;
  /* The leader may have exited while other threads still use the memory. */
  spinlock_acquire(&tid_lock);
  struct thread *t = group_thread_locked(tgid);
  if (t)
    tid = t->tid;
  spinlock_release(&tid_lock);
  if (!tid || !sched_get_mem_usage(tid, NULL, &resident, &swapped))
    return 0;
  return (resident + swapped) / PAGE_SIZE;
}

/* Kill the process whose exit frees the most, weighted by oom_score_adj as on
 * Linux. That can be `current`, which then takes the signal like any other: a
 * thread that only stopped running would leave its parent waiting forever. */
static void oom_kill(struct thread *current) {
  if (__atomic_exchange_n(&oom_busy, 1, __ATOMIC_ACQUIRE))
    return; /* another CPU is choosing */

  uint32_t groups = 0;
  bool waiting = false;
  spinlock_acquire(&tid_lock);
  if (oom_victim) {
    waiting = group_thread_locked(oom_victim) &&
              lapic_timer_get_ms() - oom_victim_ms < OOM_VICTIM_WAIT_MS;
    if (!waiting) {
      oom_victim = 0;
      oom_freed_ms = lapic_timer_get_ms();
    }
  }
  if (oom_freed_ms && lapic_timer_get_ms() - oom_freed_ms < OOM_SETTLE_MS)
    waiting = true;
  for (struct thread *t = global_thread_list; t && !waiting; t = t->global_next) {
    if (t->is_kthread || t->is_idle || !t->mm || !thread_live(t) ||
        t->tgid <= 1 || t->oom_score_adj <= -1000)
      continue;
    bool seen = false;
    for (uint32_t i = 0; i < groups && !seen; i++)
      seen = oom_groups[i].tgid == t->tgid;
    if (seen || groups == OOM_MAX_GROUPS)
      continue;
    oom_groups[groups].tgid = t->tgid;
    oom_groups[groups++].adj = t->oom_score_adj;
  }
  spinlock_release(&tid_lock);
  if (waiting)
    goto out;

  int64_t total = (int64_t)(pmm_get_usable_memory() / PAGE_SIZE);
  int64_t best = INT64_MIN;
  uint64_t best_pages = 0;
  uint32_t victim = 0;
  for (uint32_t i = 0; i < groups; i++) {
    uint64_t pages = group_pages(oom_groups[i].tgid);
    if (!pages)
      continue;
    int64_t score = (int64_t)pages + oom_groups[i].adj * total / 1000;
    if (score > best) {
      best = score;
      best_pages = pages;
      victim = oom_groups[i].tgid;
    }
  }
  if (!victim) {
    kprintf("[OOM] nothing left to kill for tid=%u\n", current->tid);
    goto out;
  }

  char comm[16] = "?";
  spinlock_acquire(&tid_lock);
  struct thread *target = group_thread_locked(victim);
  if (target)
    memcpy(comm, target->comm, sizeof(comm));
  comm[15] = 0;
  spinlock_release(&tid_lock);
  kprintf("[OOM] killing pid %u (%s), %llu MiB in RAM and swap; needed by pid "
          "%u (%s), %llu pages free\n",
          victim, comm, (unsigned long long)(best_pages / 256), current->tgid,
          current->comm,
          (unsigned long long)pmm_get_free_pages_including_pcp());
  oom_victim = victim;
  oom_victim_ms = lapic_timer_get_ms();
  if (signal_send_tgid(victim, SIGKILL, 0) == -12)
    signal_send(target, SIGKILL); /* allocates nothing, rechecks the pointer */
out:
  __atomic_store_n(&oom_busy, 0, __ATOMIC_RELEASE);
}

/* Called from a user-mode fault with no locks held and IRQs enabled. Retry the
 * fault afterwards; a pending SIGKILL is taken on the way back to user mode. */
void vmm_oom_make_room(struct thread *current, void (*reclaim_all)(void)) {
  uint64_t reserve = vmm_oom_reserve_pages();
  uint64_t start = lapic_timer_get_ms();
  struct zram_stats swap;
  zram_get_stats(&swap);
  uint64_t swapouts = swap.swapouts;
  uint64_t scanned = swap.scans, last_scans = swap.scans;
  for (unsigned stall = 0;;) {
    if (oom_dying(current))
      return;
    if (pmm_get_free_pages_including_pcp() >= reserve)
      return;
    /* An exited process's memory waits here for an idle CPU to free it. */
    int torn_down = vmm_defer_drain(0);
    vmm_drain_deferred_work();
    size_t freed = zram_reclaim(256);
    freed += mm_file_cache_reclaim(256);
    if (stall % 16 == 8)
      reclaim_all();
    if (pmm_get_free_pages_including_pcp() >= reserve)
      return;
    /* Only one CPU reclaims at a time; its progress counts for all. */
    zram_get_stats(&swap);
    bool progress = freed >= 32 || torn_down || swap.swapouts - swapouts >= 32;
    swapouts = swap.swapouts;
    /* The first pass over memory in use only marks it, and the second swaps it
     * out. A program that had just filled memory was killed during the first,
     * with swap still empty. */
    if (progress)
      scanned = swap.scans;
    bool aging = zram_is_enabled() && swap.scans != last_scans &&
                 swap.scans - scanned <
                     2 * (pmm_get_usable_memory() / PAGE_SIZE);
    last_scans = swap.scans;
    if (progress)
      stall = 0;
    else if (!aging)
      stall++;
    if (stall % 8 == 1) /* a killed process nobody has waited for yet */
      sched_request_zombie_memory();
    /* The reclaim above may have been resting after a poor scan. */
    if (stall >= OOM_STALL_ROUNDS && mm_file_cache_reclaim_now(256) >= 32)
      stall = 0;
    if (stall >= OOM_STALL_ROUNDS ||
        lapic_timer_get_ms() - start >= OOM_GIVE_UP_MS) {
      oom_kill(current);
      stall = 0;
      start = lapic_timer_get_ms();
    }
    oom_nap(current);
  }
}

/* Call before taking a page in code that has a proper error to return, such as
 * a write to a file. Frees what can be freed and never kills. False: no memory,
 * return the error.
 *
 * Page faults stop at the reserve, because swapping out needs memory itself, and
 * kill a program when they cannot get above it. Filling a temporary file must
 * not lead to that, so while nothing can be freed this stops at twice the
 * reserve. While memory is being freed it is content with what faults need:
 * otherwise they would take every page first and this would never get one.
 *
 * The caller holds no spinlock and no lock that reclaim needs. With IRQs masked,
 * or before the scheduler runs, it cannot wait and allows the allocation.
 * @failed: an allocation was refused although this returned true; ask for more
 * then. */
bool vmm_make_room_for_page(bool failed) {
  uint64_t busy_limit = vmm_oom_reserve_pages() + ALLOC_MARGIN_PAGES;
  uint64_t limit = 2 * vmm_oom_reserve_pages();
  if (failed) {
    busy_limit += ALLOC_MARGIN_PAGES;
    limit += ALLOC_MARGIN_PAGES;
  }
  if (__builtin_expect(pmm_get_free_pages() >= limit, 1))
    return true;
  struct thread *self = sched_get_current();
  if (!self || self->is_idle || !hal_irq_enabled())
    return true;
  struct zram_stats swap;
  zram_get_stats(&swap);
  uint64_t swapouts = swap.swapouts;
  /* The first passes over memory in use only mark it, and free nothing. So
   * judge by time, not by rounds. */
  uint64_t progress_ms = lapic_timer_get_ms();
  while (!oom_dying(self)) {
    int torn_down = vmm_defer_drain(0);
    vmm_drain_deferred_work();
    size_t freed = mm_file_cache_reclaim(256);
    freed += zram_reclaim(256);
    /* Only one CPU swaps out at a time; its progress counts for all. */
    zram_get_stats(&swap);
    bool progress = freed >= 32 || torn_down || swap.swapouts - swapouts >= 32;
    if (pmm_get_free_pages() >= (progress ? busy_limit : limit))
      return true;
    if (progress) {
      progress_ms = lapic_timer_get_ms();
      swapouts = swap.swapouts;
    } else if (lapic_timer_get_ms() - progress_ms >= ALLOC_STALL_MS) {
      return false;
    } else {
      sched_request_zombie_memory();
    }
    oom_nap(self);
  }
  return false;
}

/* /proc/<pid>/oom_score_adj. The value belongs to the process. */
bool oom_score_adj_get(uint32_t tid, int *adj) {
  spinlock_acquire(&tid_lock);
  struct thread *t = find_thread_by_tid_locked(tid);
  if (t)
    *adj = t->oom_score_adj;
  spinlock_release(&tid_lock);
  return t != NULL;
}

int oom_score_adj_set(uint32_t tid, int adj) {
  if (adj < -1000 || adj > 1000)
    return -22;
  bool privileged = capability_has(sched_get_current(), CAP_SYS_RESOURCE);
  int rc = -3;
  spinlock_acquire(&tid_lock);
  struct thread *t = find_thread_by_tid_locked(tid);
  if (t) {
    rc = 0;
    /* Without the capability a process may go back down to where a privileged
     * one put it, but no further. */
    if (adj < t->oom_score_adj_min && !privileged)
      rc = -13;
    uint32_t tgid = t->tgid;
    for (struct thread *g = global_thread_list; g && !rc; g = g->global_next) {
      if (g->tgid != tgid)
        continue;
      g->oom_score_adj = (int16_t)adj;
      if (privileged)
        g->oom_score_adj_min = (int16_t)adj;
    }
  }
  spinlock_release(&tid_lock);
  return rc;
}

int oom_score(uint32_t tid) {
  int adj = 0;
  uint64_t resident = 0, swapped = 0;
  if (!oom_score_adj_get(tid, &adj) || adj <= -1000 ||
      !sched_get_mem_usage(tid, NULL, &resident, &swapped))
    return 0;
  int64_t score =
      (int64_t)((resident + swapped) * 1000 / pmm_get_usable_memory()) + adj;
  return score < 0 ? 0 : (int)score;
}
