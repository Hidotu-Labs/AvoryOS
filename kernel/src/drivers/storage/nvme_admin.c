#include "nvme_internal.h"

static inline uint32_t nvme_ld32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static inline uint64_t nvme_ld64(const uint8_t *p) {
  return (uint64_t)nvme_ld32(p) | ((uint64_t)nvme_ld32(p + 4) << 32);
}

/* Admin commands ---------------------------------------------------------- */

/*
 * Submit one admin command and poll its completion.  Admin commands are
 * serialized by admin_lock and only run during bring-up, so spinning with
 * interrupts masked is acceptable: a healthy command completes in
 * microseconds.  Returns 0 on success, 1 on a command status error and -1 on a
 * transport failure (timeout / controller failure).  `status` (when non-NULL)
 * always receives the 8-bit status code.
 */
static int nvme_admin_submit_locked(struct nvme_controller *ctrl,
                                    const nvme_command_t *cmd,
                                    uint32_t *result, uint16_t *status) {
  struct nvme_queue *q = &ctrl->admin;
  if (!q->valid || q->depth == 0)
    return -1;

  uint16_t cid = (uint16_t)(ctrl->admin_cid++ % q->depth);
  nvme_command_t *slot = &q->sq[q->tail];
  *slot = *cmd;
  slot->cid = cid;
  q->tail = (uint16_t)((q->tail + 1) % q->depth);
  /* Release fence between the SQE/tail stores and the doorbell MMIO write:
   * the controller must never observe the new tail before the command bytes.
   * x86 TSO already orders the stores; the fence makes the compiler honor it
   * and documents the invariant for other memory models. */
  __atomic_thread_fence(__ATOMIC_RELEASE);
  nvme_write32(ctrl, q->sq_db_off, q->tail);

  uint64_t deadline = lapic_timer_get_ms() + NVME_TIMEOUT_MS;
  for (;;) {
    volatile nvme_completion_t *cqe = &q->cq[q->head];
    uint16_t cqe_status = cqe->status;
    if ((cqe_status & NVME_CQE_PHASE) == q->phase) {
      /* Same acquire as nvme_drain_cq(): phase set implies fields are valid. */
      __atomic_thread_fence(__ATOMIC_ACQUIRE);
      uint16_t sc = NVME_CQE_SC(cqe_status);
      uint16_t cqe_cid = cqe->cid;
      uint32_t res = cqe->result;
      q->head = (uint16_t)((q->head + 1) % q->depth);
      if (q->head == 0)
        q->phase ^= 1u;
      nvme_write32(ctrl, q->cq_db_off, q->head);

      if (status)
        *status = sc;
      if (result)
        *result = res;

      if (cqe_cid != cid) {
        kprintf("[NVMe] %s admin completion CID mismatch: got %u want %u\n",
              ctrl->name, cqe_cid, cid);
        return -1;
      }
      return sc == NVME_SC_SUCCESS ? 0 : 1;
    }

    if (nvme_read32(ctrl, NVME_REG_CSTS) & NVME_CSTS_CFS) {
      kprintf("[NVMe] %s admin command: CSTS.CFS set\n", ctrl->name);
      nvme_fail_stop(ctrl, "admin CSTS.CFS");
      if (status)
        *status = 0x7F;
      return -1;
    }
    if (lapic_timer_get_ms() >= deadline) {
      kprintf("[NVMe] %s admin command timeout cid=%u tail=%u head=%u\n",
            ctrl->name, cid, q->tail, q->head);
      nvme_fail_stop(ctrl, "admin command timeout");
      if (status)
        *status = 0x7F;
      return -1;
    }
    hal_cpu_relax();
  }
}

static int nvme_admin_cmd(struct nvme_controller *ctrl,
                          const nvme_command_t *cmd, uint32_t *result,
                          uint16_t *status) {
  spinlock_acquire(&ctrl->admin_lock);
  int rc = nvme_admin_submit_locked(ctrl, cmd, result, status);
  spinlock_release(&ctrl->admin_lock);
  return rc;
}

/* Run an Identify command and leave the 4 KiB payload in ctrl->id_virt. */
int nvme_identify(struct nvme_controller *ctrl, uint32_t nsid,
                         uint32_t cns, uint16_t *status) {
  if (!ctrl->id_virt)
    return -1;

  nvme_command_t cmd;
  memset(&cmd, 0, sizeof(cmd));
  cmd.opcode = NVME_ADMIN_IDENTIFY;
  cmd.nsid = nsid;
  cmd.prp1 = ctrl->id_phys;
  cmd.cdw10 = cns;

  uint16_t sc = 0;
  int rc = nvme_admin_cmd(ctrl, &cmd, NULL, &sc);
  if (status)
    *status = sc;
  return rc == 0 ? 0 : -1;
}

/*
 * Create one I/O queue pair (qid = index + 1): completion queue first, then
 * the submission queue bound to it.  IEN=1 points the CQ at its MSI-X vector
 * when a vector feeds this queue; INTx and polled modes post to vector IV=0
 * or stay silent.  On partial failure the CQ is deleted so a later retry (or
 * the next controller reset) starts from a clean device state.
 */
static int nvme_create_io_queue(struct nvme_controller *ctrl, unsigned index) {
  struct nvme_iovq *vq = &ctrl->io[index];
  uint16_t qid = (uint16_t)(index + 1);
  uint16_t depth = vq->q.depth;
  uint32_t qsize = (uint32_t)(depth - 1) << 16;
  uint32_t iv = (ctrl->irq_active && ctrl->irq.mode == PCI_IRQ_MSIX)
                    ? vq->vector
                    : 0;

  nvme_command_t cmd;
  uint16_t sc = 0;

  memset(&cmd, 0, sizeof(cmd));
  cmd.opcode = NVME_ADMIN_CREATE_CQ;
  cmd.prp1 = vq->q.cq_phys;
  cmd.cdw10 = qid | qsize;
  cmd.cdw11 =
      NVME_CQ_PC | (ctrl->irq_active ? NVME_CQ_IEN : 0u) | NVME_CQ_IV(iv);
  int rc = nvme_admin_cmd(ctrl, &cmd, NULL, &sc);
  if (rc != 0 || sc != NVME_SC_SUCCESS) {
    kprintf("[NVMe] %s create I/O CQ qid=%u failed (rc=%d sc=%02x)\n", ctrl->name,
          qid, rc, sc);
    return -1;
  }

  memset(&cmd, 0, sizeof(cmd));
  cmd.opcode = NVME_ADMIN_CREATE_SQ;
  cmd.prp1 = vq->q.sq_phys;
  cmd.cdw10 = qid | qsize;
  cmd.cdw11 = NVME_SQ_PC | NVME_SQ_QPRIO(0) | NVME_SQ_CQID(qid);
  rc = nvme_admin_cmd(ctrl, &cmd, NULL, &sc);
  if (rc != 0 || sc != NVME_SC_SUCCESS) {
    kprintf("[NVMe] %s create I/O SQ qid=%u failed (rc=%d sc=%02x)\n", ctrl->name,
          qid, rc, sc);
    memset(&cmd, 0, sizeof(cmd));
    cmd.opcode = NVME_ADMIN_DELETE_CQ;
    cmd.cdw10 = qid;
    nvme_admin_cmd(ctrl, &cmd, NULL, NULL);
    return -1;
  }
  return 0;
}

/* Shadow doorbells --------------------------------------------------------
 *
 * With Doorbell Buffer Config the host publishes each I/O SQ tail / CQ head
 * in a shared page and rings the MMIO doorbell only when the controller's
 * EventIdx says it is waiting for that update. On an emulated controller each
 * MMIO doorbell is a VM exit serialized on the hypervisor's device lock; with
 * shadow doorbells (and QEMU's nvme ioeventfd=on, which only arms once they
 * are configured) a busy queue rarely traps, and a vCPU no longer sits in a
 * doorbell exit with IRQs masked under vq->lock - which held TLB shootdown
 * acknowledgements for hundreds of ms during swap-heavy I/O. */

static void nvme_dbbuf_detach(struct nvme_queue *q) {
  q->sq_shadow_db = q->sq_shadow_ei = NULL;
  q->cq_shadow_db = q->cq_shadow_ei = NULL;
}

/* Entries are indexed like the MMIO doorbells: 2*qid (SQ) and 2*qid+1 (CQ),
 * scaled by the doorbell stride, in 32-bit units. */
static void nvme_dbbuf_attach(struct nvme_controller *ctrl,
                              struct nvme_queue *q) {
  nvme_dbbuf_detach(q);
  if (!ctrl->dbbuf_enabled)
    return;
  uint32_t stride = 1u << ctrl->dstrd;
  uint32_t sq = 2u * q->qid * stride, cq = (2u * q->qid + 1u) * stride;
  q->sq_shadow_db = &ctrl->dbbuf_dbs[sq];
  q->sq_shadow_ei = &ctrl->dbbuf_eis[sq];
  q->cq_shadow_db = &ctrl->dbbuf_dbs[cq];
  q->cq_shadow_ei = &ctrl->dbbuf_eis[cq];
  /* A fresh queue starts at index 0 on both sides. */
  *q->sq_shadow_db = 0;
  *q->cq_shadow_db = 0;
}

/* Linux nvme_dbbuf_need_event(): has new_idx moved past event_idx since old? */
static inline bool nvme_dbbuf_need_event(uint16_t event_idx, uint16_t new_idx,
                                         uint16_t old) {
  return (uint16_t)(new_idx - event_idx - 1) < (uint16_t)(new_idx - old);
}

/* Publish `value` to a doorbell; write the MMIO register only when there is
 * no shadow or the controller asked to be notified. */
void nvme_ring_doorbell(struct nvme_controller *ctrl, uint32_t db_off,
                               volatile uint32_t *shadow,
                               volatile uint32_t *event_idx, uint16_t value) {
  if (shadow) {
    /* Queue entries / consumed CQEs before the shadow value. */
    __atomic_thread_fence(__ATOMIC_RELEASE);
    uint16_t old = (uint16_t)*shadow;
    *shadow = value;
    /* Store->load: the controller may update EventIdx and then read the
     * shadow; without a full fence we could miss each other's update. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!nvme_dbbuf_need_event((uint16_t)*event_idx, value, old))
      return;
  }
  nvme_write32(ctrl, db_off, value);
}

/* Called once per enable, after Identify Controller and before any I/O queue
 * exists (queues created later inherit the configuration). Failure is not
 * fatal: the driver keeps ringing MMIO doorbells. */
void nvme_dbbuf_setup(struct nvme_controller *ctrl) {
  ctrl->dbbuf_enabled = false;
  for (unsigned v = 0; v < NVME_MAX_QUEUES; v++)
    nvme_dbbuf_detach(&ctrl->io[v].q);

  if (!(ctrl->oacs & NVME_OACS_DBBUF))
    return;
  /* One page per buffer must cover every queue's SQ+CQ entries. */
  if ((uint64_t)(NVME_MAX_QUEUES + 1u) * 2u * NVME_DOORBELL_STRIDE(ctrl->dstrd) >
      NVME_PAGE_SIZE)
    return;
  if (!ctrl->dbbuf_dbs)
    ctrl->dbbuf_dbs = dma_alloc_page_flags(DMA_FLAG_ANYWHERE,
                                           &ctrl->dbbuf_dbs_phys);
  if (!ctrl->dbbuf_eis)
    ctrl->dbbuf_eis = dma_alloc_page_flags(DMA_FLAG_ANYWHERE,
                                           &ctrl->dbbuf_eis_phys);
  if (!ctrl->dbbuf_dbs || !ctrl->dbbuf_eis)
    return;
  memset((void *)ctrl->dbbuf_dbs, 0, NVME_PAGE_SIZE);
  memset((void *)ctrl->dbbuf_eis, 0, NVME_PAGE_SIZE);

  nvme_command_t cmd;
  memset(&cmd, 0, sizeof(cmd));
  cmd.opcode = NVME_ADMIN_DBBUF;
  cmd.prp1 = ctrl->dbbuf_dbs_phys;
  cmd.prp2 = ctrl->dbbuf_eis_phys;
  uint16_t sc = 0;
  if (nvme_admin_cmd(ctrl, &cmd, NULL, &sc) != 0 || sc != NVME_SC_SUCCESS) {
    kprintf("[NVMe] %s Doorbell Buffer Config failed (sc=%02x); using MMIO "
          "doorbells\n", ctrl->name, sc);
    return;
  }
  ctrl->dbbuf_enabled = true;
  if (!ctrl->logged_dbbuf) {
    kprintf("[  OK  ] NVMe: %s shadow doorbells enabled\n", ctrl->name);
    ctrl->logged_dbbuf = true;
  }
}

/* Ask the controller to allocate the queue pairs before creating them.
 * Create I/O CQ/SQ commands for unallocated qids are rejected even when the
 * controller has enough MSI-X vectors.  The returned counts are zero-based
 * per the Number of Queues feature, so add one and use the smaller direction. */
unsigned nvme_negotiate_io_queues(struct nvme_controller *ctrl) {
  unsigned wanted = ctrl->wanted_queues;
  if (wanted <= 1)
    return 1;

  uint32_t requested = wanted - 1;
  nvme_command_t cmd;
  memset(&cmd, 0, sizeof(cmd));
  cmd.opcode = NVME_ADMIN_SET_FEATURES;
  cmd.cdw10 = NVME_FEAT_NUMBER_OF_QUEUES;
  cmd.cdw11 = requested | (requested << 16);

  uint32_t result = 0;
  uint16_t sc = 0;
  if (nvme_admin_cmd(ctrl, &cmd, &result, &sc) != 0 ||
      sc != NVME_SC_SUCCESS) {
    kprintf("[NVMe] %s Number of Queues negotiation failed (sc=%02x); "
          "using one I/O queue\n",
          ctrl->name, sc);
    return 1;
  }

  unsigned sq_count = (result & 0xFFFFu) + 1u;
  unsigned cq_count = ((result >> 16) & 0xFFFFu) + 1u;
  unsigned granted = sq_count < cq_count ? sq_count : cq_count;
  if (granted > wanted)
    granted = wanted;
  if (granted == 0)
    granted = 1;

  kprintf("[NVMe] %s allocated %u/%u requested I/O queue pairs\n", ctrl->name,
        granted, wanted);
  return granted;
}

/*
 * Create the queue pairs granted by the controller.  CPUs beyond the actual
 * count share queues modulo that count.
 */
int nvme_create_io_queues(struct nvme_controller *ctrl,
                                 unsigned queue_limit) {
  unsigned created = 0;
  uint16_t depth = 0;
  nvme_queue_depth_for(ctrl->cap, &depth);

  if (queue_limit > ctrl->wanted_queues)
    queue_limit = ctrl->wanted_queues;
  for (unsigned i = 0; i < queue_limit; i++) {
    if (!ctrl->io[i].q.valid &&
        !nvme_queue_alloc(&ctrl->io[i].q, (uint16_t)(i + 1), depth,
                          ctrl->dstrd)) {
      kprintf("[NVMe] %s I/O queue %u allocation failed\n", ctrl->name, i);
      break;
    }
    /* The CQ's interrupt vector must be known before the Create CQ command:
     * it goes into the IV field. */
    ctrl->io[i].queue_index = (uint16_t)i;
    /* Must agree with nvme_irq_map_queues(): queues beyond the vector count
     * share the LAST vector, which scans them all.  Pointing them at vector 0
     * instead routed their completions to a vector that only drains queue 0,
     * so their waiters slept until the 10-tick timeout. */
    uint16_t vectors = ctrl->irq.vector_count;
    ctrl->io[i].vector = (uint16_t)((ctrl->irq_active &&
                                     ctrl->irq.mode == PCI_IRQ_MSIX && vectors)
                                        ? (i < vectors ? i : vectors - 1u)
                                        : 0);
    nvme_dbbuf_detach(&ctrl->io[i].q);
    if (nvme_create_io_queue(ctrl, i) != 0)
      break;
    nvme_dbbuf_attach(ctrl, &ctrl->io[i].q);
    created++;
  }

  if (created == 0) {
    kprintf("[NVMe] %s no I/O queue pair could be created\n", ctrl->name);
    return -1;
  }
  ctrl->io_queue_count = created;
  return 0;
}

/*
 * Rebuild the vector -> queue map after the actual queue count is known.
 * With enough MSI-X vectors each queue gets its own; when the table is too
 * small, the last allocated vector takes the remaining queues (one scan).
 */
void nvme_irq_map_queues(struct nvme_controller *ctrl) {
  if (!ctrl->irq_active)
    return;
  if (ctrl->irq.mode != PCI_IRQ_MSIX)
    return; /* INTx/MSI drain the whole controller at dispatch time */

  uint16_t vectors = ctrl->irq.vector_count;
  for (uint16_t i = 0; i < vectors; i++) {
    uint8_t vector = pci_irq_vector(&ctrl->irq, i);
    /* 0xFF is the "no vector" marker; the map has UINT8_MAX+1 entries, so
     * every other byte is in range. */
    if (vector == 0xFF)
      continue;

    /* Each vector owns queue i; the final vector also takes every queue
     * beyond the vector count (the "one scanning all" fallback). */
    uint16_t first = i;
    uint16_t end = (i + 1 == vectors && vectors <= ctrl->io_queue_count)
                       ? (uint16_t)ctrl->io_queue_count
                       : (uint16_t)(i + 1);
    uint16_t mask = 0;
    if (first < ctrl->io_queue_count) {
      if (end > ctrl->io_queue_count)
        end = (uint16_t)ctrl->io_queue_count;
      for (uint16_t q = first; q < end; q++)
        mask |= (uint16_t)(1u << q);
    }
    nvme_vector_map[vector].ctrl = ctrl;
    nvme_vector_map[vector].queue_mask = mask;
  }
}

/* Identify parsing --------------------------------------------------------- */

/*
 * Largest transfer the driver will submit given the controller's MDTS byte.
 * MDTS is 2^MDTS * MPS with 0 meaning "no limit" (NVMe 1.4 §3.1.3.1).  The
 * shift is clamped below 64 because a hostile/broken Identify byte must not
 * reach undefined behavior, and the comparison caps the result by
 * NVME_MAX_TRANSFER before any 32-bit truncation can happen.
 */
uint32_t nvme_max_transfer_for(uint8_t mdts) {
  uint32_t max_transfer = NVME_MAX_TRANSFER;
  if (mdts > 0 && mdts < 64) {
    uint64_t mdts_bytes = (uint64_t)NVME_PAGE_SIZE << mdts;
    if (mdts_bytes < max_transfer)
      max_transfer = (uint32_t)mdts_bytes;
  }
  if (max_transfer < 512)
    max_transfer = 512;
  return max_transfer;
}

static struct nvme_namespace *nvme_ns_slot(struct nvme_controller *ctrl,
                                           uint32_t nsid) {
  struct nvme_namespace *free_slot = NULL;
  for (unsigned i = 0; i < NVME_MAX_NAMESPACES; i++) {
    struct nvme_namespace *ns = &ctrl->namespaces[i];
    if (ns->nsid == nsid)
      return ns;
    if (!free_slot && ns->nsid == 0)
      free_slot = ns;
  }
  return free_slot;
}

/*
 * Validate namespace geometry and compute the virtual (512-byte) sector
 * count.  Pure arithmetic so the boot audit self-test can exercise every
 * bound with synthetic values.  nvme_io() relies on the result for its
 * lba*512 byte-offset math, which is why the UINT64_MAX/512 cap is part of
 * the acceptance rather than a plain 64-bit multiply overflow check.
 */
bool nvme_ns_geometry(uint64_t nsze, uint8_t lbads, uint16_t ms,
                             uint64_t *total_sectors) {
  if (nsze == 0 || lbads < NVME_MIN_LBA_SHIFT || lbads > NVME_MAX_LBA_SHIFT ||
      ms != 0)
    return false;
  uint64_t units = (uint64_t)1 << (lbads - 9u); /* virtual sectors per LBA */
  if (nsze > UINT64_MAX / units)
    return false;
  uint64_t sectors = nsze * units;
  if (sectors > NVME_MAX_SECTORS)
    return false;
  *total_sectors = sectors;
  return true;
}

bool nvme_parse_namespace(struct nvme_controller *ctrl, uint32_t nsid) {
  const uint8_t *id = (const uint8_t *)ctrl->id_virt;
  uint64_t nsze = nvme_ld64(id + NVME_ID_NS_NSZE);
  uint8_t nlbaf = id[NVME_ID_NS_NLBAF];
  uint8_t flbas = id[NVME_ID_NS_FLBAS];
  uint8_t lbaf_idx = flbas & 0x0Fu;

  if (nsze == 0)
    return false;
  if ((flbas & 0x10u) || lbaf_idx > nlbaf) {
    kprintf("[NVMe] %s nsid=%u unsupported FLBAS=%02x NLBAF=%u\n", ctrl->name,
          nsid, flbas, nlbaf);
    return false;
  }

  uint32_t lbaf = nvme_ld32(id + NVME_ID_NS_LBAF + 4u * lbaf_idx);
  uint8_t lbads = NVME_LBAF_LBADS(lbaf);
  uint16_t ms = NVME_LBAF_MS(lbaf);
  if (lbads == 0) {
    kprintf("[NVMe] %s nsid=%u LBAF[%u] has no valid LBA size\n", ctrl->name,
          nsid, lbaf_idx);
    return false;
  }
  if (lbads < NVME_MIN_LBA_SHIFT || lbads > NVME_MAX_LBA_SHIFT || ms != 0) {
    kprintf("[NVMe] %s nsid=%u LBA format LBADS=%u MS=%u unsupported "
          "(accepted: 512..4096-byte LBAs, no metadata)\n",
          ctrl->name, nsid, lbads, ms);
    return false;
  }

  struct nvme_namespace *ns = nvme_ns_slot(ctrl, nsid);
  if (!ns) {
    kprintf("[NVMe] %s namespace table full, skipping nsid=%u\n", ctrl->name,
          nsid);
    return false;
  }

  uint64_t total_sectors = 0;
  if (!nvme_ns_geometry(nsze, lbads, ms, &total_sectors)) {
    kprintf("[NVMe] %s nsid=%u NSZE=%llu LBADS=%u overflows the virtual sector "
          "count\n",
          ctrl->name, nsid, (unsigned long long)nsze, lbads);
    return false;
  }

  ns->nsid = nsid;
  ns->present = true;
  ns->nsze = nsze;
  ns->lba_shift = lbads;
  ns->lba_size = 1u << lbads;
  ns->total_sectors = total_sectors;
  ns->ctrl = ctrl;

  /* Sub-LBA writes need a full LBA in a DMA-safe page. */
  if (ns->lba_size > 512 && !ns->rmw_buf) {
    ns->rmw_buf =
        dma_alloc_page_flags(DMA_FLAG_ANYWHERE, &ns->rmw_phys);
    if (!ns->rmw_buf) {
      kprintf("[NVMe] %s nsid=%u RMW bounce allocation failed\n", ctrl->name,
            nsid);
      ns->present = false;
      return false;
    }
    /* A partial read of a block whose device content is stale must never leak
     * allocator bytes to the caller before the read fills the page. */
    memset(ns->rmw_buf, 0, NVME_PAGE_SIZE);
  }

  if (!ns->blkdev.read_sectors)
    kprintf("[  OK  ] NVMe: %s nsid=%u NSZE=%llu LBADS=%u (%u-byte LBAs, "
          "%llu sectors)\n",
          ctrl->name, nsid, (unsigned long long)nsze, lbads, ns->lba_size,
          (unsigned long long)ns->total_sectors);
  return true;
}

/*
 * Identify the active namespace ID list (CNS 0x02) and probe only the NSIDs
 * the controller reports.  One admin command replaces probing every NSID up to
 * CAP.NN: a 256-namespace controller would otherwise cost 256 synchronous
 * round-trips at boot, and some devices stall on Identify for detached NSIDs.
 * The list buffer is overwritten by the first per-namespace Identify, so the
 * IDs are copied out first.  Returns false when the controller rejects
 * CNS 0x02 (pre-1.1 or namespace-management disabled), letting the caller fall
 * back to the sequential scan.
 */
bool nvme_scan_active_namespaces(struct nvme_controller *ctrl) {
  const uint8_t *id = (const uint8_t *)ctrl->id_virt;
  uint16_t sc = 0;

  if (nvme_identify(ctrl, 0, NVME_ID_CNS_ACTIVE_NS, &sc) != 0 ||
      sc != NVME_SC_SUCCESS)
    return false;

  uint32_t list[NVME_MAX_NAMESPACES];
  unsigned count = 0;
  for (unsigned i = 0; i < NVME_IDENTIFY_SIZE / 4u && count < NVME_MAX_NAMESPACES;
       i++) {
    uint32_t nsid = nvme_ld32(id + 4u * i);
    if (nsid == 0)
      break; /* the list is zero-padded after the last active ID */
    list[count++] = nsid;
  }

  for (unsigned i = 0; i < count; i++) {
    if (nvme_identify(ctrl, list[i], NVME_ID_CNS_NAMESPACE, &sc) != 0 || sc)
      continue;
    if (nvme_parse_namespace(ctrl, list[i]))
      ctrl->ns_count++;
  }
  return true;
}
