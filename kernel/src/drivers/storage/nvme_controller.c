#include "nvme_internal.h"

static bool nvme_irq_restore_after_s3(struct nvme_controller *ctrl);

static inline void nvme_write64(const struct nvme_controller *ctrl,
                                uint32_t offset, uint64_t value) {
  *(volatile uint64_t *)((volatile uint8_t *)ctrl->regs + offset) = value;
}

/* Little-endian field readers for the Identify payload. */
static inline uint16_t nvme_ld16(const uint8_t *p) {
  return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

/* Copy an Identify string into a NUL-terminated, space-trimmed buffer. */
static void nvme_copy_string(char *dst, size_t dst_size, const uint8_t *src,
                             size_t src_len) {
  size_t n = src_len < dst_size - 1 ? src_len : dst_size - 1;
  memcpy(dst, src, n);
  dst[n] = '\0';
  while (n > 0 && (dst[n - 1] == ' ' || dst[n - 1] == '\0'))
    dst[--n] = '\0';
}

static void nvme_queue_free(struct nvme_queue *q) {
  if (q->sq) {
    dma_free_page(q->sq);
    q->sq = NULL;
  }
  if (q->cq) {
    dma_free_page((void *)q->cq);
    q->cq = NULL;
  }
  q->valid = false;
}

/* Release every list page a queue accumulated.  Pages are allocated lazily by
 * nvme_prp_page() on the first transfer that needs a chain, so a boot with no
 * I/O pays nothing for them. */
static void nvme_free_prp_lists(struct nvme_iovq *vq) {
  for (uint32_t i = 0; i < NVME_CID_MAX; i++) {
    for (unsigned p = 0; p < NVME_PRP_PAGES; p++) {
      if (vq->prp[i].page[p]) {
        dma_free_page(vq->prp[i].page[p]);
        vq->prp[i].page[p] = NULL;
      }
    }
  }
}

/*
 * Drop this controller's vector-map entries.  The interrupt vectors are about
 * to be returned to the CPU vector pool and can be handed to another device
 * (or the same controller after a re-probe), so a stale entry pointing at a
 * freed-or-reused controller slot must not survive release.  Must run before
 * pci_irq_release clears irq.vector_count.
 */
static void nvme_irq_map_clear(struct nvme_controller *ctrl) {
  if (!ctrl->irq_active)
    return;
  for (uint16_t i = 0; i < ctrl->irq.vector_count; i++) {
    uint8_t vector = pci_irq_vector(&ctrl->irq, i);
    if (vector == 0xFF)
      continue;
    nvme_vector_map[vector].ctrl = NULL;
    nvme_vector_map[vector].queue_mask = 0;
  }
}

static void nvme_parse_controller(struct nvme_controller *ctrl) {
  const uint8_t *id = (const uint8_t *)ctrl->id_virt;
  nvme_copy_string(ctrl->sn, sizeof(ctrl->sn), id + NVME_ID_CTRL_SN, 20);
  nvme_copy_string(ctrl->mn, sizeof(ctrl->mn), id + NVME_ID_CTRL_MN, 40);
  nvme_copy_string(ctrl->fr, sizeof(ctrl->fr), id + NVME_ID_CTRL_FR, 8);
  ctrl->mdts = id[NVME_ID_CTRL_MDTS];
  ctrl->nn = nvme_ld16(id + NVME_ID_CTRL_NN);
  ctrl->oacs = nvme_ld16(id + NVME_ID_CTRL_OACS);

  ctrl->max_transfer = nvme_max_transfer_for(ctrl->mdts);

  if (!ctrl->logged) {
    kprintf("[  OK  ] NVMe: %s SN=\"%s\" MN=\"%s\" FR=\"%s\" NN=%u MDTS=%u "
          "max_xfer=%u\n",
          ctrl->name, ctrl->sn, ctrl->mn, ctrl->fr, ctrl->nn, ctrl->mdts,
          ctrl->max_transfer);
    ctrl->logged = true;
  }
}

static void nvme_scan_namespaces(struct nvme_controller *ctrl) {
  for (unsigned i = 0; i < NVME_MAX_NAMESPACES; i++)
    ctrl->namespaces[i].present = false;
  ctrl->ns_count = 0;

  if (nvme_scan_active_namespaces(ctrl))
    return;

  /* Fallback for controllers without the active namespace list. */
  unsigned limit = ctrl->nn;
  if (limit > NVME_MAX_NAMESPACES)
    limit = NVME_MAX_NAMESPACES;

  for (uint32_t nsid = 1; nsid <= limit; nsid++) {
    uint16_t sc = 0;
    if (nvme_identify(ctrl, nsid, NVME_ID_CNS_NAMESPACE, &sc) != 0 || sc) {
      /* Inactive or detached namespace: normal, just skip it. */
      continue;
    }
    if (nvme_parse_namespace(ctrl, nsid))
      ctrl->ns_count++;
  }
}

void nvme_register_namespaces(struct nvme_controller *ctrl) {
  for (unsigned i = 0; i < NVME_MAX_NAMESPACES; i++) {
    struct nvme_namespace *ns = &ctrl->namespaces[i];
    if (!ns->present || ns->nsid == 0)
      continue;
    if (ns->blkdev.read_sectors)
      continue; /* already registered during an earlier start */

    snprintf(ns->name, sizeof(ns->name), "%sn%u", ctrl->name, ns->nsid);
    memset(&ns->blkdev, 0, sizeof(ns->blkdev));
    strncpy(ns->blkdev.name, ns->name, sizeof(ns->blkdev.name) - 1);
    ns->blkdev.sector_size = 512;
    ns->blkdev.nonrotational = true;
    ns->blkdev.total_sectors = ns->total_sectors;
    ns->blkdev.read_sectors = nvme_ns_read;
    ns->blkdev.write_sectors = nvme_ns_write;
    ns->blkdev.write_sectors_fua = nvme_ns_write_fua;
#ifdef NVME_BATCH_IO
    ns->blkdev.read_batch = nvme_ns_read_batch;
    ns->blkdev.write_batch = nvme_ns_write_batch;
#endif
    ns->blkdev.flush = nvme_ns_flush;
    ns->blkdev.driver_data = ns;

    if (block_register(&ns->blkdev) != 0)
      kprintf("[NVMe] %s registration failed for %s\n", ctrl->name, ns->name);
  }
}

/* Controller bring-up / teardown ------------------------------------------- */

static bool nvme_controller_enable_admin(struct nvme_controller *ctrl) {
  nvme_queue_reset(&ctrl->admin);

  nvme_write64(ctrl, NVME_REG_ASQ, ctrl->admin.sq_phys);
  nvme_write64(ctrl, NVME_REG_ACQ, ctrl->admin.cq_phys);
  nvme_write32(ctrl, NVME_REG_AQA,
               (uint32_t)(ctrl->admin.depth - 1) |
                   ((uint32_t)(ctrl->admin.depth - 1) << 16));
  nvme_write32(ctrl, NVME_REG_CC,
               NVME_CC_EN | NVME_CC_CSS_NVM | NVME_CC_MPS_4K |
                   NVME_CC_IOSQES_64 | NVME_CC_IOCQES_16);
  /* CC.EN=1 may start descriptor fetches at any moment; only an observed
   * RDY=0 (nvme_controller_disable) restores the quiesced guarantee. */
  ctrl->dma_quiesced = false;

  if (!nvme_wait_csts(ctrl, NVME_CSTS_RDY, NVME_CSTS_RDY, NVME_TIMEOUT_MS)) {
    kprintf("[NVMe] %s CC.EN=1 never reached CSTS.RDY (CC=%08x CSTS=%08x)\n",
          ctrl->name, nvme_read32(ctrl, NVME_REG_CC),
          nvme_read32(ctrl, NVME_REG_CSTS));
    return false;
  }
  if (nvme_read32(ctrl, NVME_REG_CSTS) & NVME_CSTS_CFS) {
    kprintf("[NVMe] %s controller fatal status after enable\n", ctrl->name);
    return false;
  }

  /* Completion delivery.  With a message/pin interrupt, CLR the mask bits so
   * the device can signal vector IV; otherwise mask everything so a polled
   * controller cannot turn completions into an unhandled INTx storm. */
  if (ctrl->irq_active)
    nvme_write32(ctrl, NVME_REG_INTMC, 0xFFFFFFFFu);
  else
    nvme_write32(ctrl, NVME_REG_INTMS, 0xFFFFFFFFu);
  return true;
}

int nvme_controller_start(struct nvme_controller *ctrl) {
  ctrl->started = false;
  ctrl->io_ready = false;
  ctrl->failed = false;
  ctrl->io_queue_count = 0;

  /* Bumped first: waiters holding a CID from the previous generation bail out
   * as soon as they observe it, before the bitmaps are cleared underneath them
   * (and their eventual nvme_free_cid() is suppressed). */
  ctrl->generation++;

  /* A previous fail-stop may have left CIDs reserved for commands that never
   * completed; CC.EN=0 discarded their context, so start clean. */
  for (unsigned v = 0; v < NVME_MAX_QUEUES; v++) {
    struct nvme_iovq *vq = &ctrl->io[v];
    spinlock_acquire(&vq->lock);
    vq->cid_in_use = 0;
    for (unsigned i = 0; i < NVME_CID_MAX; i++)
      vq->cid_result[i] = 0;
    spinlock_release(&vq->lock);
  }

  if (!ctrl->id_virt) {
    ctrl->id_virt =
        dma_alloc_page_flags(DMA_FLAG_ANYWHERE, &ctrl->id_phys);
    if (!ctrl->id_virt) {
      kprintf("[NVMe] %s identify buffer allocation failed\n", ctrl->name);
      return -1;
    }
  }

  uint16_t depth = 0;
  nvme_queue_depth_for(ctrl->cap, &depth);

  if (!ctrl->admin.valid &&
      !nvme_queue_alloc(&ctrl->admin, 0, depth, ctrl->dstrd)) {
    kprintf("[NVMe] %s admin queue allocation failed\n", ctrl->name);
    return -1;
  }

  if (!nvme_controller_disable(ctrl)) {
    kprintf("[NVMe] %s did not quiesce before enable\n", ctrl->name);
    return -1;
  }
  if (!nvme_controller_enable_admin(ctrl)) {
    nvme_controller_disable(ctrl);
    return -1;
  }

  ctrl->admin_cid = 0;

  if (nvme_identify(ctrl, 0, NVME_ID_CNS_CONTROLLER, NULL) != 0) {
    kprintf("[NVMe] %s Identify Controller failed\n", ctrl->name);
    nvme_controller_disable(ctrl);
    return -1;
  }
  nvme_parse_controller(ctrl);
  nvme_scan_namespaces(ctrl);
  nvme_dbbuf_setup(ctrl);

  unsigned queue_limit = nvme_negotiate_io_queues(ctrl);
  if (nvme_create_io_queues(ctrl, queue_limit) != 0) {
    nvme_controller_disable(ctrl);
    return -1;
  }
  nvme_irq_map_queues(ctrl);

  ctrl->started = true;
  ctrl->io_ready = true;
  return 0;
}

void __attribute__((unused))
nvme_controller_stop(struct nvme_controller *ctrl) {
  ctrl->io_ready = false;
  ctrl->started = false;

  /* Stop each CQ consumer before wiping its ring so an in-flight drain cannot
   * observe a half-cleared queue; lock order matches nvme_drain_cq(). */
  for (unsigned v = 0; v < NVME_MAX_QUEUES; v++) {
    struct nvme_iovq *vq = &ctrl->io[v];
    if (!vq->q.valid)
      continue;
    spinlock_acquire(&vq->cq_lock);
    spinlock_acquire(&vq->lock);
    vq->cid_in_use = 0;
    for (unsigned i = 0; i < NVME_CID_MAX; i++)
      vq->cid_result[i] = 0;
    nvme_queue_reset(&vq->q);
    spinlock_release(&vq->lock);
    spinlock_release(&vq->cq_lock);
  }
  ctrl->io_queue_count = 0;

  nvme_controller_disable(ctrl);
  nvme_queue_reset(&ctrl->admin);
}

/*
 * Graceful shutdown: request CC.SHN=normal, wait for CSTS.SHST to report
 * "shutdown complete", then clear CC.EN.  Returns true when the controller
 * acknowledged the shutdown (or was already disabled), false on timeout.
 */
bool nvme_controller_shutdown(struct nvme_controller *ctrl) {
  ctrl->io_ready = false;
  ctrl->started = false;

  uint32_t cc = nvme_read32(ctrl, NVME_REG_CC);
  bool acknowledged = true;
  if (cc & NVME_CC_EN) {
    nvme_write32(ctrl, NVME_REG_CC,
                 (cc & ~NVME_CC_SHN_MASK) | NVME_CC_SHN_NORMAL);
    acknowledged = nvme_wait_csts(ctrl, NVME_CSTS_SHST_MASK,
                                  NVME_CSTS_SHST_COMPLETE, 2000);
    if (!acknowledged)
      kprintf("[NVMe] %s CC.SHN did not complete; forcing disable\n",
            ctrl->name);
  }
  nvme_controller_disable(ctrl);
  return acknowledged;
}

int nvme_pm_suspend(struct device *dev) {
  struct nvme_controller *ctrl = dev ? dev->driver_data : NULL;
  if (!ctrl)
    return -1;
  if (ctrl->pm_suspended)
    return 0;

  __atomic_store_n(&ctrl->pm_quiescing, true, __ATOMIC_RELEASE);
  uint64_t deadline = lapic_timer_get_ms() + NVME_TIMEOUT_MS;
  while (__atomic_load_n(&ctrl->pm_activity, __ATOMIC_ACQUIRE) &&
         lapic_timer_get_ms() < deadline)
    hal_cpu_relax();
  if (__atomic_load_n(&ctrl->pm_activity, __ATOMIC_ACQUIRE)) {
    __atomic_store_n(&ctrl->pm_quiescing, false, __ATOMIC_RELEASE);
    return -16;
  }

  ctrl->pm_was_started = ctrl->started && ctrl->io_ready;
  ctrl->pm_saved_pci_command = pci_config_read16(
      ctrl->pdev->bus, ctrl->pdev->slot, ctrl->pdev->func, 0x04);
  bool shutdown_ok = true;
  if (ctrl->pm_was_started)
    shutdown_ok = nvme_controller_shutdown(ctrl);
  else
    shutdown_ok = nvme_controller_disable(ctrl);

  if (!ctrl->dma_quiesced) {
    /* Do not enter S3 while the controller may still own queue or data DMA. */
    __atomic_store_n(&ctrl->pm_quiescing, false, __ATOMIC_RELEASE);
    return -16;
  }
  nvme_controller_stop(ctrl);
  pci_set_bus_mastering(ctrl->pdev, false);
  if (!shutdown_ok) {
    /* A timed-out SHN may still be made safe by CC.EN clearing, but report the
     * failed orderly shutdown and restore service instead of entering S3. */
    pci_config_write16(ctrl->pdev->bus, ctrl->pdev->slot, ctrl->pdev->func,
                       0x04, ctrl->pm_saved_pci_command);
    int restarted = nvme_controller_start(ctrl);
    if (restarted != 0)
      kprintf("[NVMe] %s could not restart after S3 preparation failed\n",
            ctrl->name);
    /* If restart failed, started/io_ready remain false and new requests fail
     * before submitting DMA. Do not leave the namespace permanently PM-gated. */
    __atomic_store_n(&ctrl->pm_quiescing, false, __ATOMIC_RELEASE);
    return -16;
  }

  ctrl->pm_suspended = true;
  kprintf("[NVMe] %s quiesced for S3\n", ctrl->name);
  return 0;
}

int nvme_pm_resume(struct device *dev) {
  struct nvme_controller *ctrl = dev ? dev->driver_data : NULL;
  if (!ctrl)
    return -1;
  if (!ctrl->pm_suspended)
    return 0;

  if (!pci_restore_bars(ctrl->pdev)) {
    ctrl->pm_suspended = false;
    __atomic_store_n(&ctrl->pm_quiescing, false, __ATOMIC_RELEASE);
    return -5;
  }
  uint16_t command = ctrl->pm_saved_pci_command;
  if (ctrl->pm_was_started)
    command |= 1u << 2;
  pci_config_write16(ctrl->pdev->bus, ctrl->pdev->slot, ctrl->pdev->func, 0x04,
                     command);
  (void)nvme_irq_restore_after_s3(ctrl);
  if (ctrl->pm_was_started) {
    nvme_controller_stop(ctrl);
    if (nvme_controller_start(ctrl) != 0) {
      ctrl->pm_suspended = false;
      __atomic_store_n(&ctrl->pm_quiescing, false, __ATOMIC_RELEASE);
      kprintf("[NVMe] %s failed to restart after S3\n", ctrl->name);
      return -5;
    }
  }

  ctrl->pm_suspended = false;
  __atomic_store_n(&ctrl->pm_quiescing, false, __ATOMIC_RELEASE);
  kprintf("[NVMe] %s resumed after S3\n", ctrl->name);
  return 0;
}

void nvme_s4_pre_snapshot(void) {
  for (unsigned c = 0; c < nvme_count; c++) {
    struct nvme_controller *ctrl = nvme_controllers[c];
    ctrl->pm_was_started = ctrl->started && ctrl->io_ready;
    ctrl->pm_saved_pci_command = pci_config_read16(
        ctrl->pdev->bus, ctrl->pdev->slot, ctrl->pdev->func, 0x04);
    ctrl->pm_suspended = true;
  }
}

void nvme_s4_post_snapshot_quiesce(void) {
  for (unsigned c = 0; c < nvme_count; c++) {
    struct nvme_controller *ctrl = nvme_controllers[c];
    if (ctrl->pm_was_started)
      (void)nvme_controller_shutdown(ctrl);
    else
      (void)nvme_controller_disable(ctrl);
    nvme_controller_stop(ctrl);
    pci_set_bus_mastering(ctrl->pdev, false);
  }
}

void nvme_shutdown(void) {
  for (unsigned c = 0; c < nvme_count; c++) {
    struct nvme_controller *ctrl = nvme_controllers[c];
    uint32_t cc = nvme_read32(ctrl, NVME_REG_CC);
    if (!(cc & NVME_CC_EN))
      continue;
    /* Phase 6 diagnostics: how evenly the workload spread over queues. */
    kprintf("NVME-QSTAT-CPU: %s cpu_seen=%llx apic_seen=%llx hint_hits=%llu "
          "multi=%llu none=%llu hints=%llu/%llu/%llu/%llu\n",
          ctrl->name, (unsigned long long)ctrl->cpu_seen,
          (unsigned long long)ctrl->apic_seen,
          (unsigned long long)ctrl->hint_hits,
          (unsigned long long)ctrl->nohint_multi,
          (unsigned long long)ctrl->nohint_none,
          (unsigned long long)ctrl->hint_cpu[0],
          (unsigned long long)ctrl->hint_cpu[1],
          (unsigned long long)ctrl->hint_cpu[2],
          (unsigned long long)ctrl->hint_cpu[3]);
    for (unsigned q = 0; q < ctrl->io_queue_count; q++)
      kprintf("NVME-QSTAT: %s qid=%u submitted=%llu\n", ctrl->name,
            ctrl->io[q].q.qid, (unsigned long long)ctrl->io[q].submitted);
    kprintf("NVME-QSTAT-WAIT: %s sleeps=%llu irqs=%llu/%llu/%llu/%llu\n",
          ctrl->name, (unsigned long long)ctrl->wait_blocks,
          (unsigned long long)ctrl->vector_irqs[0],
          (unsigned long long)ctrl->vector_irqs[1],
          (unsigned long long)ctrl->vector_irqs[2],
          (unsigned long long)ctrl->vector_irqs[3]);
    bool ok = nvme_controller_shutdown(ctrl);
    kprintf("NVME-SHUTDOWN: %s SHST=%s\n", ctrl->name,
          ok ? "complete" : "timeout");
  }
}

void nvme_controller_release(struct nvme_controller *ctrl) {
  bool stopped = nvme_controller_disable(ctrl);

  /* Return the vectors first: the map entry must be gone before the vector
   * number can be recycled by another device. */
  nvme_irq_map_clear(ctrl);
  if (ctrl->irq_active) {
    pci_irq_release(&ctrl->irq);
    ctrl->irq_active = false;
  }

  /*
   * Only free DMA pages once the controller has acknowledged CC.EN=0.  A
   * controller that still has RDY set may be executing a transfer into these
   * pages; leaking them is recoverable, handing them to the allocator while
   * the device writes is not.  Probe failure paths reach here, so the leak is
   * bounded by the number of failed controllers.
   */
  if (!stopped) {
    kprintf("[NVMe] %s refused to quiesce during release; DMA pages retained\n",
          ctrl->name);
    return;
  }

  for (unsigned v = 0; v < NVME_MAX_QUEUES; v++) {
    nvme_free_prp_lists(&ctrl->io[v]);
    nvme_queue_free(&ctrl->io[v].q);
  }
  nvme_queue_free(&ctrl->admin);
  for (unsigned i = 0; i < NVME_MAX_NAMESPACES; i++) {
    if (ctrl->namespaces[i].rmw_buf) {
      dma_free_page(ctrl->namespaces[i].rmw_buf);
      ctrl->namespaces[i].rmw_buf = NULL;
    }
  }
  if (ctrl->id_virt) {
    dma_free_page(ctrl->id_virt);
    ctrl->id_virt = NULL;
  }
  ctrl->dbbuf_enabled = false;
  if (ctrl->dbbuf_dbs) {
    dma_free_page((void *)ctrl->dbbuf_dbs);
    ctrl->dbbuf_dbs = NULL;
  }
  if (ctrl->dbbuf_eis) {
    dma_free_page((void *)ctrl->dbbuf_eis);
    ctrl->dbbuf_eis = NULL;
  }
}

/* I/O completion plumbing -------------------------------------------------- */

/*
 * Consume every ready entry from the I/O completion queue.  The CQ is
 * single-consumer: cq_lock serializes head/phase updates.  Each completion
 * records a once-only verdict in cid_result[] and wakes the CID's waiter.
 *
 * `wake` is false only for the lost-interrupt injection build: the entry is
 * still consumed and the verdict recorded, but the wait queue is left alone,
 * forcing the waiter onto its scheduler-tick fallback.
 */
void nvme_drain_cq(struct nvme_controller *ctrl, struct nvme_iovq *vq,
                          bool wake) {
  struct nvme_queue *q = &vq->q;
  /* During a reset the queue is being reinitialized; a concurrent waiter must
   * not touch the CQ memory until the new generation is live. */
  if (!q->valid || !ctrl->io_ready)
    return;

  spinlock_acquire(&vq->cq_lock);
  uint32_t consumed = 0;
  uint64_t wake_mask = 0;
  for (;;) {
    volatile nvme_completion_t *cqe = &q->cq[q->head];
    uint16_t status = cqe->status;
    if ((status & NVME_CQE_PHASE) != q->phase)
      break;

    /* Acquire fence: the device writes the CQE fields before toggling the
     * phase bit, so a matching phase guarantees cid/result are valid.  The
     * fence keeps the compiler from speculating those reads above the check
     * (x86 load-load order already preserves it on the CPU side). */
    __atomic_thread_fence(__ATOMIC_ACQUIRE);

    uint16_t cid = cqe->cid;
    int verdict = NVME_CQE_SC(status) == NVME_SC_SUCCESS ? 1 : -1;

    if (cid < NVME_CID_MAX) {
      int expected = 0;
      __atomic_compare_exchange_n(&vq->cid_result[cid], &expected, verdict,
                                  false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
      if (wake)
        wake_mask |= (1ULL << cid);
    }

    consumed++;
    q->head = (uint16_t)((q->head + 1) % q->depth);
    if (q->head == 0)
      q->phase ^= 1u;
  }
  if (consumed > 0)
    nvme_ring_doorbell(ctrl, q->cq_db_off, q->cq_shadow_db, q->cq_shadow_ei,
                       q->head);
  spinlock_release(&vq->cq_lock);

  /* Wake waiters outside cq_lock so IRQ-off time stays minimal. */
  if (wake_mask) {
    uint64_t mask = wake_mask;
    while (mask) {
      int c = __builtin_ctzll(mask);
      mask &= mask - 1;
      wait_queue_wake_all(&vq->cid_wq[c]);
    }
    wait_queue_wake_all(&vq->batch_wq);
  }
}

/*
 * Completion interrupt.  Its vector was allocated per queue by
 * nvme_irq_setup(); the dispatch map says which queues a vector feeds (all of
 * them when the MSI-X table is smaller than the queue count).  INTx has a
 * shared line and no stable vector, so it drains every queue.
 *
 * With NVME_NOIRQ the driver never requests a handler, so the function is
 * compiled out to keep the -Wall -Wextra build clean.
 */
#ifndef NVME_NOIRQ
static void nvme_irq_handler(struct registers *regs) {
  uint8_t vector = (uint8_t)regs->int_no;
  for (unsigned c = 0; c < nvme_count; c++) {
    struct nvme_controller *ctrl = nvme_controllers[c];
    if (!ctrl->irq_active || !ctrl->io_ready)
      continue;

#ifdef NVME_FAULT_DROP_IRQ
    const bool wake = false;
#else
    const bool wake = true;
#endif

    if (ctrl->irq.mode == PCI_IRQ_INTX) {
      for (unsigned q = 0; q < ctrl->io_queue_count; q++)
        nvme_drain_cq(ctrl, &ctrl->io[q], wake);
      continue;
    }

    struct nvme_vector_entry *entry = &nvme_vector_map[vector];
    if (entry->ctrl != ctrl)
      continue;
    ctrl->vector_irqs[vector % PCI_IRQ_MAX_VECTORS]++;
    for (unsigned q = 0; q < ctrl->io_queue_count; q++) {
      if (entry->queue_mask & (uint16_t)(1u << q))
        nvme_drain_cq(ctrl, &ctrl->io[q], wake);
    }
  }
}
#endif /* !NVME_NOIRQ */

/* Request one completion vector per queue, with the phase 4 fallbacks. */
bool nvme_irq_setup(struct nvme_controller *ctrl) {
#ifdef NVME_NOIRQ
  (void)ctrl;
  return false;
#else
  uint32_t modes = PCI_IRQ_MODE_INTX;
#ifndef NVME_DISABLE_MSIX
  modes |= PCI_IRQ_MODE_MSIX;
#endif
#ifndef NVME_DISABLE_MSI
  modes |= PCI_IRQ_MODE_MSI;
#endif

  unsigned want = ctrl->wanted_queues ? ctrl->wanted_queues : 1;
  if (want > NVME_MAX_QUEUES)
    want = NVME_MAX_QUEUES;

  /* Prefer one MSI-X vector per queue; falls through to the single-vector
   * chain (MSI-X entry 0, MSI, INTx) when the table is too small. */
#ifndef NVME_DISABLE_MSIX
  if (want > 1) {
    isr_t handlers[NVME_MAX_QUEUES];
    uint8_t destinations[NVME_MAX_QUEUES];
    uint8_t bsp = (uint8_t)lapic_get_id();
    for (unsigned i = 0; i < want; i++) {
      handlers[i] = nvme_irq_handler;
      destinations[i] = bsp;
      /* Vector i targets CPU i when that CPU is known, so queue i's
       * completions are drained by the CPU that submits to it. */
      struct cpu_info *ci = cpu_get_info(i);
      if (ci && ci->status != CPU_STATUS_OFFLINE)
        destinations[i] = (uint8_t)ci->apic_id;
    }
    if (pci_irq_request_modes_routed(ctrl->pdev, &ctrl->irq, handlers,
                                     destinations, (uint16_t)want,
                                     PCI_IRQ_MODE_MSIX)) {
      ctrl->irq_active = true;
      kprintf("[  OK  ] NVMe: %s completions: MSI-X %u vectors (one per queue)\n",
            ctrl->name, ctrl->irq.vector_count);
      kprintf("NVME-IRQ: %s mode=msix vectors=%u queues=%u\n", ctrl->name,
            ctrl->irq.vector_count, want);
      for (unsigned i = 0; i < want; i++)
        kprintf("NVME-IRQ-DEST: %s vec=%u apic=%u\n", ctrl->name,
              pci_irq_vector(&ctrl->irq, i), destinations[i]);
      return true;
    }
  }
#endif

  isr_t handler = nvme_irq_handler;
  if (!pci_irq_request_modes(ctrl->pdev, &ctrl->irq, &handler, 1,
                             (uint8_t)lapic_get_id(), modes))
    return false;

  ctrl->irq_active = true;
  if (ctrl->irq.mode == PCI_IRQ_MSIX) {
    kprintf("[  OK  ] NVMe: %s completions: MSI-X vector=%u\n", ctrl->name,
          pci_irq_vector(&ctrl->irq, 0));
    kprintf("NVME-IRQ: %s mode=msix vector=%u\n", ctrl->name,
          pci_irq_vector(&ctrl->irq, 0));
  } else if (ctrl->irq.mode == PCI_IRQ_MSI) {
    kprintf("[  OK  ] NVMe: %s completions: MSI vector=%u\n", ctrl->name,
          pci_irq_vector(&ctrl->irq, 0));
    kprintf("NVME-IRQ: %s mode=msi vector=%u\n", ctrl->name,
          pci_irq_vector(&ctrl->irq, 0));
  } else {
    kprintf("[  OK  ] NVMe: %s completions: INTx line=%u\n", ctrl->name,
          (unsigned)ctrl->pdev->irq_line);
    kprintf("NVME-IRQ: %s mode=intx line=%u\n", ctrl->name,
          (unsigned)ctrl->pdev->irq_line);
  }
  return true;
#endif
}

/* S3 firmware or the PCI function may lose message routes even though the
 * driver's vector allocations and handlers remain live. Rebuild the MSI-X
 * table after BAR restoration and before recreating I/O CQs, otherwise disk
 * callers can end up waiting for completion polling instead of interrupts. */
static bool nvme_irq_restore_after_s3(struct nvme_controller *ctrl) {
  if (!ctrl->irq_active)
    return true;

  if (ctrl->irq.mode == PCI_IRQ_MSIX) {
    if (!pci_msix_init(ctrl->pdev, &ctrl->irq.msix) ||
        ctrl->irq.msix.table_size < ctrl->irq.vector_count) {
      kprintf("[NVMe] %s could not restore MSI-X table; using polled I/O\n",
            ctrl->name);
      ctrl->irq_active = false;
      return false;
    }

    uint8_t bsp = (uint8_t)lapic_get_id();
    for (uint16_t i = 0; i < ctrl->irq.vector_count; i++) {
      uint8_t destination = bsp;
      struct cpu_info *ci = cpu_get_info(i);
      if (ci && ci->status != CPU_STATUS_OFFLINE)
        destination = (uint8_t)ci->apic_id;
      if (!pci_msix_program(&ctrl->irq.msix, i, ctrl->irq.vectors[i],
                            destination)) {
        kprintf("[NVMe] %s could not restore MSI-X vector %u; using polled I/O\n",
              ctrl->name, i);
        ctrl->irq_active = false;
        return false;
      }
      pci_msix_mask(&ctrl->irq.msix, i, false);
    }
    if (!pci_msix_enable(&ctrl->irq.msix)) {
      kprintf("[NVMe] %s could not enable restored MSI-X; using polled I/O\n",
            ctrl->name);
      ctrl->irq_active = false;
      return false;
    }
    kprintf("[NVMe] %s restored MSI-X routes (%u vectors)\n", ctrl->name,
          ctrl->irq.vector_count);
    return true;
  }

  if (ctrl->irq.mode == PCI_IRQ_MSI && ctrl->irq.vector_count) {
    if (!pci_msi_enable(ctrl->pdev, &ctrl->irq.msi, ctrl->irq.vectors[0],
                        (uint8_t)lapic_get_id())) {
      kprintf("[NVMe] %s could not restore MSI; using polled I/O\n", ctrl->name);
      ctrl->irq_active = false;
      return false;
    }
    kprintf("[NVMe] %s restored MSI route\n", ctrl->name);
  }
  return true;
}
