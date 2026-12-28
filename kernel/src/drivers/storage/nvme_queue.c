#include "nvme_internal.h"

/*
 * PRP list pages are allocated on first use and kept for the queue's
 * lifetime; a CID reuses the same pages for every command it carries, so a
 * steady workload allocates nothing.  Most commands never need one at all (a
 * single PRP1/PRP2 pair covers up to two pages) and only transfers above
 * 2 MiB reach the second chained page.
 */
static uint64_t *nvme_prp_page(struct nvme_iovq *vq, uint32_t cid,
                               unsigned index) {
  if (index >= NVME_PRP_PAGES || cid >= NVME_CID_MAX)
    return NULL;
  struct nvme_prp_pool *pool = &vq->prp[cid];
  if (!pool->page[index]) {
    uint64_t phys = 0;
    uint64_t *page =
        (uint64_t *)dma_alloc_page_flags(DMA_FLAG_ANYWHERE, &phys);
    if (!page)
      return NULL;
    memset(page, 0, NVME_PAGE_SIZE);
    pool->page[index] = page;
    pool->phys[index] = phys;
  }
  return pool->page[index];
}

/* Take a completed verdict for `cid`; 0 means it is still outstanding. */
static int nvme_take_verdict(struct nvme_iovq *vq, uint32_t cid) {
  if (cid >= NVME_CID_MAX)
    return 0;
  if (__atomic_load_n(&vq->cid_result[cid], __ATOMIC_ACQUIRE) == 0)
    return 0;
  spinlock_acquire(&vq->lock);
  int verdict = __atomic_load_n(&vq->cid_result[cid], __ATOMIC_RELAXED);
  if (verdict) {
    __atomic_store_n(&vq->cid_result[cid], 0, __ATOMIC_RELAXED);
    vq->cid_in_use &= ~(1ull << cid);
  }
  spinlock_release(&vq->lock);
  if (verdict)
    wait_queue_wake_one(&vq->cid_free_wq);
  return verdict;
}

/*
 * Whether the caller may sleep. Syscall dispatch enables interrupts after
 * switching stacks; callers holding IRQ-masking locks must still poll.
 * Early boot (nvme_runtime false) simply spins.
 */
bool nvme_may_block(void) {
  if (!nvme_runtime)
    return false;
  struct thread *self = sched_get_current();
  if (!self || self->is_idle)
    return false;
  hal_irq_state_t flags = hal_irq_save();
  hal_irq_restore(flags);
  return (flags & SPINLOCK_RFLAGS_IF) != 0;
}

/*
 * Wait for a submitted command.  Returns 0 on success, -1 on a command status
 * error and -2 on a transport failure (timeout, controller reset/fatal).  Only
 * -2 may be retried by the recovery path.
 */
/* CSTS is an MMIO register: on a VM every read is an exit into the device
 * model, which on QEMU serializes with the completion it is waiting for.
 * Check the fatal-status bit at most once per millisecond while a command is
 * outstanding instead of on every poll iteration. Completions are found in
 * CQ memory; the deadline below still bounds a controller that stops posting. */
static inline bool nvme_csts_check_due(uint64_t *next, uint64_t mhz) {
  uint64_t now = rdtsc();
  if (now < *next)
    return false;
  *next = now + (mhz ? mhz * 1000 : 4000000);
  return true;
}

int nvme_io_wait(struct nvme_controller *ctrl, struct nvme_iovq *vq,
                        uint32_t cid, uint32_t generation) {
  struct thread *self = sched_get_current();
  bool can_block = nvme_may_block();
  wait_queue_entry_t wqe = {.thread = self, .next = NULL};
  uint64_t deadline = lapic_timer_get_ms() + NVME_TIMEOUT_MS;
  /* Small synchronous metadata requests often complete just after the first
   * CQ check, particularly on a VM. Give them a bounded 20 us polling window
   * before paying a block/wakeup/context-switch for every journal write.
   * Keep IRQs enabled and never restart the budget after a wakeup. */
  uint64_t poll_start = rdtsc();
  uint64_t mhz = tsc_get_mhz();
  uint64_t poll_cycles = mhz ? mhz * 20 : 80000;
  uint64_t next_csts = poll_start + (mhz ? mhz * 250 : 1000000);

  for (;;) {
    /* A reset discarded every outstanding command; this CID's verdict will
     * never arrive and the new generation owns the queue state. */
    if (ctrl->generation != generation)
      return -2;

    int verdict = nvme_take_verdict(vq, cid);
    if (verdict)
      return verdict > 0 ? 0 : -1;

    if (!ctrl->irq_active || !can_block) {
      nvme_drain_cq(ctrl, vq, true);
      verdict = nvme_take_verdict(vq, cid);
      if (verdict)
        return verdict > 0 ? 0 : -1;
    } else if (vq->q.valid && ctrl->io_ready) {
      volatile nvme_completion_t *cqe = &vq->q.cq[vq->q.head];
      if ((cqe->status & NVME_CQE_PHASE) == vq->q.phase) {
        nvme_drain_cq(ctrl, vq, true);
        verdict = nvme_take_verdict(vq, cid);
        if (verdict)
          return verdict > 0 ? 0 : -1;
      }
    }

    if (ctrl->failed)
      return -2;

    if (nvme_csts_check_due(&next_csts, mhz) &&
        (nvme_read32(ctrl, NVME_REG_CSTS) & NVME_CSTS_CFS)) {
      nvme_fail_stop(ctrl, "I/O CSTS.CFS");
      return -2;
    }

    if (lapic_timer_get_ms() >= deadline) {
      kprintf("[NVMe] %s I/O timeout qid=%u cid=%u tail=%u head=%u phase=%u\n",
            ctrl->name, vq->q.qid, cid, vq->q.tail, vq->q.head, vq->q.phase);
      nvme_fail_stop(ctrl, "I/O command timeout");
      return -2;
    }

    if (!can_block) {
      tlb_shootdown_poll();
      vfs_rcu_poll();
      hal_cpu_relax();
      continue;
    }
    if (rdtsc() - poll_start < poll_cycles) {
      hal_cpu_relax();
      continue;
    }

    nvme_drain_cq(ctrl, vq, true);
    verdict = nvme_take_verdict(vq, cid);
    if (verdict)
      return verdict > 0 ? 0 : -1;

    /* Publish the deadline and wake entry without letting a local timer
     * park us halfway through registration. Recheck after linking to catch
     * a completion that preceded registration. */
    hal_irq_state_t irq_flags = hal_irq_save();
    self->wakeup_ticks = lapic_timer_get_ticks() + 10;
    self->state = THREAD_BLOCKED;
    wait_queue_add(&vq->cid_wq[cid], &wqe);
    if (__atomic_load_n(&vq->cid_result[cid], __ATOMIC_ACQUIRE) != 0) {
      self->state = THREAD_RUNNING;
      self->wakeup_ticks = 0;
      hal_irq_restore(irq_flags);
      wait_queue_remove(&vq->cid_wq[cid], &wqe);
      continue;
    }
    hal_irq_restore(irq_flags);
    sched_yield();
    self->wakeup_ticks = 0;
    self->state = THREAD_RUNNING;
    wait_queue_remove(&vq->cid_wq[cid], &wqe);
  }
}

/* Reap the verdicts already recorded for a batch.  Clears cid_result[] entries
 * through nvme_take_verdict(), so a CID is free again the moment its verdict
 * is consumed. */
static void nvme_reap_ready(struct nvme_iovq *vq, const uint32_t *cids,
                            int *verdicts, unsigned n, unsigned *remaining,
                            bool *status_error) {
  for (unsigned i = 0; i < n; i++) {
    if (verdicts[i] != 0)
      continue;
    int verdict = nvme_take_verdict(vq, cids[i]);
    if (verdict) {
      verdicts[i] = verdict;
      (*remaining)--;
      if (verdict < 0)
        *status_error = true;
    }
  }
}

/*
 * Wait for several submitted commands at once.  The pipelined path claims
 * several CIDs and submits them back to back, so this is the one place that
 * pays the poll window, the deadline and the blocking handoff for the whole
 * wave.  `verdicts[i]` is filled with 1 (success), -1 (command status error)
 * or 0 when a transport failure prevented a verdict for cids[i].
 *
 * Returns 0 when every command succeeded, -1 when at least one reported a
 * status error, -2 on a transport failure (controller reset/fatal or the
 * shared deadline).  On -1 every CID was reaped; on -2 the controller quiesced
 * or a reset discarded them, so none may still own a buffer.
 */
int nvme_io_wait_many(struct nvme_controller *ctrl, struct nvme_iovq *vq,
                             const uint32_t *cids, int *verdicts, unsigned n,
                             uint32_t generation) {
  for (unsigned i = 0; i < n; i++)
    verdicts[i] = 0;

  struct thread *self = sched_get_current();
  bool can_block = nvme_may_block();
  wait_queue_entry_t wqe = {.thread = self, .next = NULL};
  uint64_t deadline = lapic_timer_get_ms() + NVME_TIMEOUT_MS;
  /* Same bounded polling window as the single-command wait: a wave that the
   * device completes promptly returns without a scheduler handoff. */
  uint64_t poll_start = rdtsc();
  uint64_t mhz = tsc_get_mhz();
  uint64_t poll_cycles = mhz ? mhz * 20 : 80000;
  uint64_t next_csts = poll_start + (mhz ? mhz * 250 : 1000000);
  unsigned remaining = n;
  bool status_error = false;

  for (;;) {
    /* A reset discarded every outstanding command; this wave's verdicts will
     * never arrive and the new generation owns the queue state. */
    if (ctrl->generation != generation)
      return -2;

    nvme_reap_ready(vq, cids, verdicts, n, &remaining, &status_error);
    if (remaining == 0)
      return status_error ? -1 : 0;

    if (!ctrl->irq_active || !can_block) {
      nvme_drain_cq(ctrl, vq, true);
      nvme_reap_ready(vq, cids, verdicts, n, &remaining, &status_error);
      if (remaining == 0)
        return status_error ? -1 : 0;
    } else if (vq->q.valid && ctrl->io_ready) {
      volatile nvme_completion_t *cqe = &vq->q.cq[vq->q.head];
      if ((cqe->status & NVME_CQE_PHASE) == vq->q.phase) {
        nvme_drain_cq(ctrl, vq, true);
        nvme_reap_ready(vq, cids, verdicts, n, &remaining, &status_error);
        if (remaining == 0)
          return status_error ? -1 : 0;
      }
    }

    if (ctrl->failed)
      return -2;

    if (nvme_csts_check_due(&next_csts, mhz) &&
        (nvme_read32(ctrl, NVME_REG_CSTS) & NVME_CSTS_CFS)) {
      nvme_fail_stop(ctrl, "I/O CSTS.CFS");
      return -2;
    }

    if (lapic_timer_get_ms() >= deadline) {
      kprintf("[NVMe] %s I/O timeout qid=%u outstanding=%u/%u head=%u phase=%u\n",
            ctrl->name, vq->q.qid, remaining, n, vq->q.head, vq->q.phase);
      nvme_fail_stop(ctrl, "I/O command timeout");
      return -2;
    }

    if (!can_block) {
      tlb_shootdown_poll();
      vfs_rcu_poll();
      hal_cpu_relax();
      continue;
    }
    if (rdtsc() - poll_start < poll_cycles) {
      hal_cpu_relax();
      continue;
    }

    nvme_drain_cq(ctrl, vq, true);
    nvme_reap_ready(vq, cids, verdicts, n, &remaining, &status_error);
    if (remaining == 0)
      return status_error ? -1 : 0;

    /* Same publish/recheck discipline as the single-command wait: park on the
     * queue's batch wait queue and treat a verdict that landed while linking
     * as a completion, not a wakeup. */
    hal_irq_state_t irq_flags = hal_irq_save();
    self->wakeup_ticks = lapic_timer_get_ticks() + 10;
    self->state = THREAD_BLOCKED;
    wait_queue_add(&vq->batch_wq, &wqe);
    bool ready = false;
    for (unsigned i = 0; i < n; i++) {
      if (verdicts[i] == 0 &&
          __atomic_load_n(&vq->cid_result[cids[i]], __ATOMIC_ACQUIRE) != 0) {
        ready = true;
        break;
      }
    }
    if (ready) {
      self->state = THREAD_RUNNING;
      self->wakeup_ticks = 0;
      hal_irq_restore(irq_flags);
      wait_queue_remove(&vq->batch_wq, &wqe);
      continue;
    }
    hal_irq_restore(irq_flags);
    sched_yield();
    self->wakeup_ticks = 0;
    self->state = THREAD_RUNNING;
    wait_queue_remove(&vq->batch_wq, &wqe);
  }
}

/*
 * Build PRP1/PRP2 for a kernel virtual buffer.  Only PRP1 may carry an offset:
 * every following page starts at a page boundary, so the PRP list entries are
 * naturally aligned.  A list that needs more than one page is chained: the
 * last slot of a page points at the next list page with bit 0 set.  `cid`
 * selects the per-command list pool.
 */
static inline uint64_t nvme_virt_to_phys_fast(uint64_t *pml4, uint64_t va) {
  if (pmm_kernel_ptr_is_managed((const void *)va))
    return va - pmm_get_hhdm_offset();
  return vmm_virt_to_phys(pml4, va);
}

bool nvme_build_prp(struct nvme_iovq *vq, uint32_t cid, uint64_t va,
                           uint32_t bytes, uint64_t *prp1_out,
                           uint64_t *prp2_out) {
  uint64_t cr3;
  __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
  uint64_t *pml4 = (uint64_t *)cr3;

  /* Callers cap transfers, but the builder rejects anything oversized by
   * itself so a future caller cannot overflow `entries` or the NLB field. */
  if (bytes == 0 || bytes > NVME_MAX_TRANSFER || (va & 3u))
    return false;

  uint64_t first = nvme_virt_to_phys_fast(pml4, va);
  if (!first)
    return false;

  uint32_t first_len = NVME_PAGE_SIZE - (uint32_t)(va & (NVME_PAGE_SIZE - 1));
  *prp1_out = first;
  *prp2_out = 0;
  if (bytes <= first_len)
    return true;

  uint32_t remaining = bytes - first_len;
  uint64_t next = va + first_len;
  if (next < va) /* virtual address wrapped */
    return false;

  if (remaining <= NVME_PAGE_SIZE) {
    uint64_t phys = nvme_virt_to_phys_fast(pml4, next);
    if (!phys)
      return false;
    *prp2_out = phys;
    return true;
  }

  uint32_t entries = (remaining + NVME_PAGE_SIZE - 1) / NVME_PAGE_SIZE;
  if (entries > NVME_MAX_PRP_ENTRIES)
    return false;
  /* The last listed page must not wrap either; entries is small (<= 1534) but
   * `next` can start anywhere in the address space, so check explicitly. */
  if (next > UINT64_MAX - (uint64_t)(entries - 1) * NVME_PAGE_SIZE)
    return false;

  uint64_t *list = nvme_prp_page(vq, cid, 0);
  if (!list)
    return false;

  unsigned page = 0;
  uint32_t placed = 0;
  for (uint32_t i = 0; i < entries; i++) {
    /* Slot 511 is the chain link unless this is the final entry. */
    if (placed == NVME_PRP_LIST_ENTRIES - 1 && i + 1 < entries) {
      if (page + 1 >= NVME_PRP_PAGES)
        return false;
      uint64_t *next_page = nvme_prp_page(vq, cid, page + 1);
      if (!next_page)
        return false;
      list[placed] = vq->prp[cid].phys[page + 1] | 1u;
      page++;
      list = next_page;
      placed = 0;
    }

    uint64_t phys =
        nvme_virt_to_phys_fast(pml4, next + (uint64_t)i * NVME_PAGE_SIZE);
    if (!phys)
      return false;
    list[placed++] = phys;
  }

  __atomic_thread_fence(__ATOMIC_RELEASE);
  *prp2_out = vq->prp[cid].phys[0];
  return true;
}

/*
 * Claim the first free CID on this queue.  The caller holds vq->lock.  The
 * scan is bounded by both the queue depth and NVME_CID_MAX, so the 64-bit
 * bitmap shift can never overflow; -1 means every CID is outstanding.
 */
int nvme_cid_claim_locked(struct nvme_iovq *vq) {
  uint32_t limit = vq->q.depth < NVME_CID_MAX ? vq->q.depth : NVME_CID_MAX;
  if (limit == 0)
    return -1;
  uint64_t valid_mask = (limit >= 64) ? ~0ULL : ((1ULL << limit) - 1ULL);
  uint64_t free_mask = (~vq->cid_in_use) & valid_mask;
  if (!free_mask)
    return -1;
  int cid = __builtin_ctzll(free_mask);
  vq->cid_in_use |= 1ull << cid;
  __atomic_store_n(&vq->cid_result[cid], 0, __ATOMIC_RELAXED);
  return cid;
}

/*
 * Reserve a CID on this queue, draining completions while it is saturated.
 * A controller that never completes anything must not spin forever: after
 * NVME_TIMEOUT_MS the controller is fail-stopped with a diagnostic instead.
 */
int nvme_alloc_cid(struct nvme_controller *ctrl, struct nvme_iovq *vq) {
  uint64_t deadline = lapic_timer_get_ms() + NVME_TIMEOUT_MS;
  for (;;) {
    spinlock_acquire(&vq->lock);
    if (ctrl->failed || !ctrl->io_ready) {
      spinlock_release(&vq->lock);
      return -1;
    }
    int cid = nvme_cid_claim_locked(vq);
    uint64_t in_use = vq->cid_in_use;
    spinlock_release(&vq->lock);
    if (cid >= 0)
      return cid;

    nvme_drain_cq(ctrl, vq, true);
    if (lapic_timer_get_ms() >= deadline) {
      kprintf("[NVMe] %s CID exhaustion qid=%u depth=%u in_use=%llx\n",
            ctrl->name, vq->q.qid, vq->q.depth,
            (unsigned long long)in_use);
      nvme_fail_stop(ctrl, "CID exhaustion");
      return -1;
    }
    if (nvme_may_block()) {
      struct thread *self = sched_get_current();
      wait_queue_entry_t wqe = {.thread = self};
      hal_irq_state_t irq_flags = hal_irq_save();
      self->wakeup_ticks = lapic_timer_get_ticks() + 10;
      self->state = THREAD_BLOCKED;
      wait_queue_add_tail(&vq->cid_free_wq, &wqe);
      spinlock_acquire(&vq->lock);
      bool stop = ctrl->failed || !ctrl->io_ready;
      int recheck = stop ? -1 : nvme_cid_claim_locked(vq);
      spinlock_release(&vq->lock);
      if (stop || recheck >= 0) {
        self->state = THREAD_RUNNING;
        self->wakeup_ticks = 0;
        hal_irq_restore(irq_flags);
        wait_queue_remove(&vq->cid_free_wq, &wqe);
        return stop ? -1 : recheck;
      }
      hal_irq_restore(irq_flags);
      sched_yield();
      self->wakeup_ticks = 0;
      self->state = THREAD_RUNNING;
      wait_queue_remove(&vq->cid_free_wq, &wqe);
    } else {
      hal_cpu_relax();
    }
  }
}

void nvme_free_cid(struct nvme_iovq *vq, uint32_t cid) {
  if (cid >= NVME_CID_MAX)
    return;
  spinlock_acquire(&vq->lock);
  vq->cid_result[cid] = 0;
  vq->cid_in_use &= ~(1ull << cid);
  spinlock_release(&vq->lock);
  wait_queue_wake_one(&vq->cid_free_wq);
}

/*
 * Copy a prepared command into this queue's submission queue and ring its
 * doorbell.  The generation re-check closes the race with a concurrent reset:
 * a command reserved against the old queue must not be appended to the new
 * one (the CID bitmap has already been cleared, so the caller abandons it).
 * Returns 0 when the command was submitted, -1 when it was not.
 */
int nvme_sq_submit(struct nvme_controller *ctrl, struct nvme_iovq *vq,
                          uint16_t cid, const nvme_command_t *cmd,
                          uint32_t generation) {
  spinlock_acquire(&vq->lock);
  if (ctrl->generation != generation || ctrl->failed || !ctrl->io_ready) {
    spinlock_release(&vq->lock);
    return -1;
  }
  nvme_command_t *slot = &vq->q.sq[vq->q.tail];
  *slot = *cmd;
  slot->cid = cid;
  vq->q.tail = (uint16_t)((vq->q.tail + 1) % vq->q.depth);
  vq->submitted++;

  bool wedge = false;
  if (nvme_fault_wedge > 0) {
    nvme_fault_wedge--;
    wedge = true; /* test hook: swallow this command */
  }
  /* Same release ordering as the admin path: SQE + tail before doorbell. */
  __atomic_thread_fence(__ATOMIC_RELEASE);
  if (!wedge)
    nvme_ring_doorbell(ctrl, vq->q.sq_db_off, vq->q.sq_shadow_db,
                       vq->q.sq_shadow_ei, vq->q.tail);
  spinlock_release(&vq->lock);
  return 0;
}

/*
 * Submit one NVM Read/Write for a kernel virtual buffer.  `nlb` is in
 * logical blocks of the namespace; the caller has already capped the transfer
 * at ctrl->max_transfer and made it a whole number of logical blocks.
 * Returns 0 on success, -1 on a command status error and -2 on a transport
 * failure; only -2 is retried by the reset-recovery wrapper.
 */
/* Each of `n` reads in flight together took `dt` cycles submit-to-complete. */
void nvme_account_read_latency(struct block_device *dev, uint64_t dt,
                                      unsigned n) {
  __atomic_add_fetch(&dev->hw_read_cycles, dt * n, __ATOMIC_RELAXED);
  __atomic_add_fetch(&dev->hw_read_timed, n, __ATOMIC_RELAXED);
  uint64_t max = __atomic_load_n(&dev->hw_read_max_cycles, __ATOMIC_RELAXED);
  while (dt > max &&
         !__atomic_compare_exchange_n(&dev->hw_read_max_cycles, &max, dt, false,
                                      __ATOMIC_RELAXED, __ATOMIC_RELAXED))
    ;
}

static int nvme_io_direct_once(struct nvme_controller *ctrl,
                               struct nvme_namespace *ns, uint64_t slba,
                               uint32_t nlb, uint64_t va, bool write,
                               bool fua) {
  struct nvme_iovq *vq = nvme_current_vq(ctrl);
  if (!vq)
    return -2;
  /* NLB is a zero-based 16-bit field: 1..65536 blocks per command.  The
   * caller's chunking keeps this true; the check is a belt-and-braces guard
   * against a future caller building an unencodable command. */
  if (nlb == 0 || nlb > 0x10000u)
    return -1;
  uint32_t generation = ctrl->generation;
  int cid = nvme_alloc_cid(ctrl, vq);
  if (cid < 0)
    return -2;

  uint32_t bytes = nlb * ns->lba_size;
  uint64_t prp1 = 0, prp2 = 0;
  if (!nvme_build_prp(vq, (uint32_t)cid, va, bytes, &prp1, &prp2)) {
    /* The bitmap is only ours while the generation that handed it out is
     * current; after a reset it was cleared wholesale. */
    if (ctrl->generation == generation)
      nvme_free_cid(vq, (uint32_t)cid);
    static uint32_t prp_fail;
    if (__atomic_add_fetch(&prp_fail, 1, __ATOMIC_RELAXED) <= 8)
      kprintf("[NVMe] %s PRP build failed: va=%llx bytes=%u\n", ctrl->name,
            (unsigned long long)va, bytes);
    return -1;
  }

  nvme_command_t cmd;
  memset(&cmd, 0, sizeof(cmd));
  cmd.opcode = write ? NVME_CMD_WRITE : NVME_CMD_READ;
  cmd.nsid = ns->nsid;
  cmd.prp1 = prp1;
  cmd.prp2 = prp2;
  cmd.cdw10 = (uint32_t)(slba & 0xFFFFFFFFu);
  cmd.cdw11 = (uint32_t)(slba >> 32);
  cmd.cdw12 = ((nlb - 1u) & 0xFFFFu) |
              ((write && fua) ? NVME_RW_FUA : 0u); /* NLB is zero-based */

  if (nvme_sq_submit(ctrl, vq, (uint16_t)cid, &cmd, generation) != 0) {
    if (ctrl->generation == generation)
      nvme_free_cid(vq, (uint32_t)cid);
    return -2;
  }

  struct block_device *dev = &ns->blkdev;
  __atomic_add_fetch(write ? &dev->hw_writes : &dev->hw_reads, 1,
                     __ATOMIC_RELAXED);
  __atomic_add_fetch(write ? &dev->hw_write_bytes : &dev->hw_read_bytes,
                     bytes, __ATOMIC_RELAXED);
  uint64_t t0 = write ? 0 : rdtsc();
  int rc = nvme_io_wait(ctrl, vq, (uint32_t)cid, generation);
  if (rc) __atomic_add_fetch(&dev->hw_errors, 1, __ATOMIC_RELAXED);
  if (!write)
    nvme_account_read_latency(dev, rdtsc() - t0, 1);
  return rc;
}

/* Re-issue a command after a reset when the build enables recovery. */
int nvme_io_direct(struct nvme_controller *ctrl,
                          struct nvme_namespace *ns, uint64_t slba,
                          uint32_t nlb, uint64_t va, bool write, bool fua) {
  int rc = nvme_io_direct_once(ctrl, ns, slba, nlb, va, write, fua);
#ifdef NVME_RESET_RECOVERY
  if (rc == -2 && nvme_recover(ctrl))
    rc = nvme_io_direct_once(ctrl, ns, slba, nlb, va, write, fua);
#endif
  return rc;
}

/*
 * Read/write through a physically contiguous bounce buffer.  Used for user
 * pointers and buffers that are not dword aligned, both of which cannot be
 * handed directly to the device.
 */
int nvme_io_bounce(struct nvme_controller *ctrl,
                          struct nvme_namespace *ns, uint64_t slba,
                          uint32_t nlb, uint8_t *buf, bool write,
                          bool user_ptr, uint32_t chunk_bytes, bool fua) {
  uint32_t pages = (chunk_bytes + PAGE_SIZE - 1) / PAGE_SIZE;
  void *bounce_phys = pmm_alloc_pages(pages);
  if (!bounce_phys && nvme_may_block()) {
    /* Reclaim clean cache pages, then drain PCP pages
     * into buddy lists so a contiguous scratch allocation can use them. */
    mm_file_cache_reclaim_now(pages < 32 ? 32 : pages);
    pmm_pcp_drain_all();
    bounce_phys = pmm_alloc_pages(pages);
  }
  if (!bounce_phys) {
    static uint32_t bounce_alloc_failures;
    uint32_t failures =
        __atomic_add_fetch(&bounce_alloc_failures, 1, __ATOMIC_RELAXED);
    if (failures <= 8 || (failures & (failures - 1)) == 0)
      kprintf("[NVMe] %s bounce allocation failed (%u bytes), failures=%u\n",
            ctrl->name, chunk_bytes, failures);
    return -1;
  }
  uint8_t *bounce =
      (uint8_t *)((uint64_t)bounce_phys + pmm_get_hhdm_offset());
  int rc = 0;
  bool dma_safe = true;

  /* Zero first on reads (or tail slack on writes): neither a device short-read
   * nor a partially filled write path may expose stale allocator contents. */
  if (write) {
    size_t total_bytes = (size_t)pages * PAGE_SIZE;
    if (chunk_bytes < total_bytes)
      memset(bounce + chunk_bytes, 0, total_bytes - chunk_bytes);
    if (user_ptr) {
      if (copy_from_user(bounce, buf, chunk_bytes) != 0)
        rc = -1;
    } else {
      memcpy(bounce, buf, chunk_bytes);
    }
  } else {
    memset(bounce, 0, (size_t)pages * PAGE_SIZE);
  }

  if (rc == 0) {
    rc = nvme_io_direct(ctrl, ns, slba, nlb, (uint64_t)bounce, write, fua);
    /* -1 is a pre-submit error or a consumed command completion. Only a
     * transport failure (-2) can leave the device owning this buffer. */
    dma_safe = rc != -2;
  }

  if (rc == 0 && !write) {
    if (user_ptr) {
      if (copy_to_user(buf, bounce, chunk_bytes) != 0)
        rc = -1;
    } else {
      memcpy(buf, bounce, chunk_bytes);
    }
  }

  /*
   * Free the bounce once no command can still be writing to it. Copy faults,
   * PRP-build failures and completed error statuses must not leak the page.
   * A fail-stop clears CC.EN and waits for CSTS.RDY=0 before returning, which sets
   * dma_quiesced; only a controller that refused to stop keeps the page (a
   * bounded leak beats a device writing into recycled memory).  On success
   * the completion itself is the evidence that the transfer is over.
   */
  if (dma_safe || ctrl->dma_quiesced)
    pmm_free_pages(bounce_phys, pages);
  return rc;
}
