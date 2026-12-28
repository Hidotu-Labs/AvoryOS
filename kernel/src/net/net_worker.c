#include "core_internal.h"

void net_core_start_worker(void) {
  struct cpu_info *online_cpus[4];
  uint32_t online_count = 0;
  uint32_t cpu_count = cpu_get_count();
  for (uint32_t i = 0; i < cpu_count && online_count < 4; i++) {
    struct cpu_info *cpu = cpu_get_info(i);
    if (cpu && cpu->status != CPU_STATUS_OFFLINE)
      online_cpus[online_count++] = cpu;
  }

  uint32_t workers = online_count > 1 ? 2 : 1;
  if (!online_count) {
    kprintf("%s", ("[NET] no online CPU for RX workers\n"));
    core_ready = false;
    return;
  }

  for (uint32_t i = 0; i < workers; i++) {
    struct cpu_info *target = online_cpus[i];
    /* Prepare the worker before publishing it to a remote CPU's runqueue. */
    struct thread *worker =
        sched_create_kernel_thread(net_worker, target, false);
    if (!worker) {
      core_ready = false;
      kprintf("%s", ("[NET] worker creation failed\n"));
      return;
    }
    strcpy(worker->comm, "net-worker");
    worker->is_net_worker = true;
    sched_set_priority(worker, 0, -2);
    sched_enqueue_thread(worker, target);
    kprintf("%s", ("[NET] rx worker assigned cpu="));
    kprintf("%llu", (unsigned long long)(target->cpu_id));
    kprintf("%s", ("\n"));
  }
  kprintf("%s", ("[NET] rx workers started\n"));
}

void net_core_start_timer(void) {
  struct thread *timer =
      sched_create_kernel_thread(net_timer_worker, cpu_get_current(), true);
  if (!timer) {
    kprintf("%s", ("[NET] tcp timer creation failed\n"));
    return;
  }
  strcpy(timer->comm, "tcp-timer");
  sched_set_priority(timer, 0, -10);
  kprintf("%s", ("[NET] tcp timer started\n"));
}

void net_print_stats(const struct net_device *dev) {
  if (!dev)
    return;
  kprintf("%s", ("[NET] rx="));
  kprintf("%llu", (unsigned long long)(dev->stats.rx_packets));
  kprintf("%s", (" tx="));
  kprintf("%llu", (unsigned long long)(dev->stats.tx_packets));
  kprintf("%s", (" drop="));
  kprintf("%llu", (unsigned long long)(dev->stats.rx_dropped + dev->stats.tx_dropped));
  kprintf("%s", (" err="));
  kprintf("%llu", (unsigned long long)(dev->stats.rx_errors + dev->stats.tx_errors));
  kprintf("%s", (" irq="));
  kprintf("%llu", (unsigned long long)(dev->stats.interrupts));
  kprintf("%s", (" reset="));
  kprintf("%llu", (unsigned long long)(dev->stats.resets));
  kprintf("%s", (" qfull="));
  kprintf("%llu", (unsigned long long)(dev->stats.queue_full));
  kprintf("%s", (" linkchg="));
  kprintf("%llu", (unsigned long long)(dev->stats.link_changes));
  kprintf("%s", (" rxovf="));
  kprintf("%llu", (unsigned long long)(dev->stats.rx_overflows));
  kprintf("%s", (" txunderrun="));
  kprintf("%llu", (unsigned long long)(dev->stats.tx_underruns));
  kprintf("%s", (" txtimeout="));
  kprintf("%llu", (unsigned long long)(dev->stats.tx_timeouts));
  kprintf("%s", (" recovered="));
  kprintf("%llu", (unsigned long long)(dev->stats.recoveries));
  kprintf("%s", (" recoveryfail="));
  kprintf("%llu", (unsigned long long)(dev->stats.recovery_failures));
  kprintf("%s", ("\n"));
}

void net_queue_snapshot(uint32_t *queued, uint32_t *in_use) {
  spinlock_acquire(&core_lock_impl);
  if (queued)
    *queued = queue_depth;
  if (in_use)
    *in_use = active_packets;
  spinlock_release(&core_lock_impl);
}

void net_deferred_work_init(struct net_deferred_work *work,
                            bool (*run)(struct net_deferred_work *)) {
  if (!work)
    return;
  work->next = NULL;
  work->run = run;
  work->queued = false;
  __atomic_store_n(&work->running, false, __ATOMIC_RELAXED);
  work->reschedule = false;
  work->cancelled = false;
}

bool net_deferred_work_schedule(struct net_deferred_work *work) {
  if (!work || !work->run || !core_ready)
    return false;
  spinlock_acquire(&core_lock_impl);
  if (work->queued) {
    spinlock_release(&core_lock_impl);
    return true;
  }
  if (__atomic_load_n(&work->running, __ATOMIC_ACQUIRE)) {
    work->cancelled = false;
    work->reschedule = true;
    spinlock_release(&core_lock_impl);
    return true;
  }
  if (work_depth + work_running >= 128) {
    spinlock_release(&core_lock_impl);
    return false;
  }
  work->queued = true;
  work->cancelled = false;
  work->next = NULL;
  if (work_tail)
    work_tail->next = work;
  else
    work_head = work;
  work_tail = work;
  work_depth++;
  spinlock_release(&core_lock_impl);
  wait_queue_wake_one(&worker_wait);
  return true;
}

void net_deferred_work_cancel(struct net_deferred_work *work) {
  if (!work)
    return;
  spinlock_acquire(&core_lock_impl);
  if (work->queued) {
    struct net_deferred_work **link = &work_head;
    while (*link && *link != work)
      link = &(*link)->next;
    if (*link == work) {
      *link = work->next;
      if (work_tail == work) {
        work_tail = NULL;
        for (struct net_deferred_work *it = work_head; it; it = it->next)
          work_tail = it;
      }
      work->next = NULL;
      work->queued = false;
      work->reschedule = false;
      work_depth--;
    }
  }
  work->cancelled = true;
  spinlock_release(&core_lock_impl);
  while (__atomic_load_n(&work->running, __ATOMIC_ACQUIRE))
    sched_yield();
  spinlock_acquire(&core_lock_impl);
  /* A callback cannot republish after cancellation; remove any item that was
   * queued just before the suppress flag became visible. */
  if (work->queued) {
    struct net_deferred_work **link = &work_head;
    while (*link && *link != work)
      link = &(*link)->next;
    if (*link == work) {
      *link = work->next;
      if (work_tail == work) {
        work_tail = NULL;
        for (struct net_deferred_work *it = work_head; it; it = it->next)
          work_tail = it;
      }
      work->next = NULL;
      work->queued = false;
      work_depth--;
    }
  }
  work->reschedule = false;
  spinlock_release(&core_lock_impl);
}
