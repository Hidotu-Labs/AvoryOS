#include "nvme_internal.h"
#define NVME_BAR_MIN_SIZE 0x4000u
/* Keep half of the maximum 64-entry I/O queue busy per submitter. This gives
 * large batches enough parallelism to amortize completion waits while leaving
 * queue capacity for other submitters; the CID table and queue depth bound the
 * actual number in flight on smaller controllers. */
#define NVME_BATCH_WAVE_MAX 32u

/* Every block request runs between these two. The hold keeps a thread from
 * being killed or frozen with a command ID, the RMW lock or the recovery flag:
 * nothing else gives those back, and the controller would still be writing to
 * the dead thread's buffers. */
bool nvme_pm_io_enter(struct nvme_controller *ctrl) {
  if (!ctrl || __atomic_load_n(&ctrl->pm_quiescing, __ATOMIC_ACQUIRE))
    return false;
  sched_hold_enter();
  __atomic_add_fetch(&ctrl->pm_activity, 1, __ATOMIC_ACQ_REL);
  if (__atomic_load_n(&ctrl->pm_quiescing, __ATOMIC_ACQUIRE)) {
    __atomic_sub_fetch(&ctrl->pm_activity, 1, __ATOMIC_ACQ_REL);
    sched_hold_exit();
    return false;
  }
  return true;
}

static inline uint64_t nvme_read64(const struct nvme_controller *ctrl,
                                   uint32_t offset) {
  return *(volatile uint64_t *)((volatile uint8_t *)ctrl->regs + offset);
}

/* PCI/BAR helpers --------------------------------------------------------- */

static uint64_t nvme_bar0_phys(const struct pci_device *pci) {
  if (!pci || (pci->bar[0] & 1u))
    return 0; /* I/O BAR or missing */
  uint64_t result = pci->bar[0] & ~0xFULL;
  if (((pci->bar[0] >> 1) & 3u) == 2u)
    result |= (uint64_t)pci->bar[1] << 32;
  return result;
}

/* The DM bus device carries the probed BAR size as a resource.  Fall back to a
 * conservative 16 KiB (registers + doorbells) when the resource is missing. */
static uint64_t nvme_bar0_size(const struct device *dev) {
  for (size_t i = 0; i < dev->resource_count; i++) {
    const struct resource *r = &dev->resources[i];
    if (r->name && strcmp(r->name, "bar0") == 0 && r->type == RES_MEM &&
        r->end >= r->start)
      return r->end - r->start + 1;
  }
  return 0;
}

/* Map the PCI MMIO range at its HHDM slot as uncached using pci_map_mmio. */
static bool nvme_map_mmio(uint64_t phys, uint64_t length) {
  return pci_map_mmio(phys, length) != NULL;
}

static struct pci_device *nvme_pci_for_device(struct device *dev) {
  uint32_t count = pci_get_device_count();
  for (uint32_t i = 0; i < count; i++) {
    struct pci_device *pci = asc_pci_get_device(i);
    if (pci && pci->kernel_device == dev)
      return pci;
  }
  return NULL;
}

static void nvme_log_controller(const struct nvme_controller *ctrl) {
  const struct pci_device *pci = ctrl->pdev;
  kprintf("[  OK  ] NVMe: %02x:%02x.%u %s VS=%u.%u CAP{mqes=%u cqr=%u to=%u "
        "dstrd=%u css=%02x mpsmin=%u mpsmax=%u}\n",
        pci->bus, pci->slot, pci->func, ctrl->name,
        (unsigned)((ctrl->vs >> 16) & 0xFFFFu),
        (unsigned)((ctrl->vs >> 8) & 0xFFu), (unsigned)NVME_CAP_MQES(ctrl->cap),
        (unsigned)NVME_CAP_CQR(ctrl->cap), (unsigned)NVME_CAP_TO(ctrl->cap),
        (unsigned)NVME_CAP_DSTRD(ctrl->cap), (unsigned)NVME_CAP_CSS(ctrl->cap),
        (unsigned)NVME_CAP_MPSMIN(ctrl->cap),
        (unsigned)NVME_CAP_MPSMAX(ctrl->cap));
}

/* Sub-LBA (4Kn and up) support -------------------------------------------- */

/*
 * Serialize partial-logical-block read-modify-write sequences per namespace.
 * Two partial writes to the same LBA that interleave (read, read, write,
 * write) would otherwise each restore stale bytes for the other's range.
 * The lock blocks on a wait queue; during early boot it spins instead.
 */
static void nvme_rmw_lock(struct nvme_namespace *ns) {
  for (;;) {
    spinlock_acquire(&ns->rmw_state);
    bool got = !ns->rmw_held;
    if (got)
      ns->rmw_held = true;
    spinlock_release(&ns->rmw_state);
    if (got)
      return;

    if (!nvme_may_block()) {
      hal_cpu_relax();
      continue;
    }

    struct thread *self = sched_get_current();
    wait_queue_entry_t wqe = {.thread = self, .next = NULL};
    hal_irq_state_t irq_flags = hal_irq_save();
    self->wakeup_ticks = lapic_timer_get_ticks() + 10;
    self->state = THREAD_BLOCKED;
    wait_queue_add(&ns->rmw_wq, &wqe);
    /* Re-check after linking: a release raced between the first test and the
     * blocked store must still hand the lock over. */
    spinlock_acquire(&ns->rmw_state);
    got = !ns->rmw_held;
    if (got)
      ns->rmw_held = true;
    spinlock_release(&ns->rmw_state);
    if (got) {
      self->state = THREAD_RUNNING;
      self->wakeup_ticks = 0;
    }
    hal_irq_restore(irq_flags);
    if (!got) {
      sched_yield();
      self->wakeup_ticks = 0;
    }
    self->state = THREAD_RUNNING;
    wait_queue_remove(&ns->rmw_wq, &wqe);
    if (got)
      return;
  }
}

static void nvme_rmw_unlock(struct nvme_namespace *ns) {
  spinlock_acquire(&ns->rmw_state);
  ns->rmw_held = false;
  spinlock_release(&ns->rmw_state);
  wait_queue_wake_all(&ns->rmw_wq);
}

/*
 * Read or write `len` bytes contained in one logical block: read the block
 * into the namespace RMW page, patch or extract the requested slice, and for
 * writes put the whole block back.  Serialized by nvme_rmw_lock().
 */
static int nvme_io_partial(struct nvme_namespace *ns, uint64_t plba,
                           uint8_t *buf, uint32_t off, uint32_t len, bool write,
                           bool user_ptr, bool fua) {
  if (!ns->rmw_buf || len == 0 || off + len > ns->lba_size)
    return -1;

  struct nvme_controller *ctrl = ns->ctrl;
  uint64_t rmw_va = ns->rmw_phys + pmm_get_hhdm_offset();
  uint8_t *rmw = (uint8_t *)ns->rmw_buf;

  nvme_rmw_lock(ns);
  int rc = nvme_io_direct(ctrl, ns, plba, 1, rmw_va, false, false);
  if (rc == 0 && write) {
    if (user_ptr) {
      if (copy_from_user(rmw + off, buf, len) != 0)
        rc = -1;
    } else {
      memcpy(rmw + off, buf, len);
    }
    if (rc == 0)
      rc = nvme_io_direct(ctrl, ns, plba, 1, rmw_va, true, fua);
  } else if (rc == 0) {
    if (user_ptr) {
      if (copy_to_user(buf, rmw + off, len) != 0)
        rc = -1;
    } else {
      memcpy(buf, rmw + off, len);
    }
  }
  nvme_rmw_unlock(ns);
  return rc;
}

/*
 * Submit `lbas` whole logical blocks, chunked to respect max_transfer.  The
 * chunks of one range are independent, so up to NVME_BATCH_WAVE_MAX of them
 * are pipelined: the device sees several commands in flight instead of one
 * submit/wait round trip per chunk.  A failed wave stops the range with the
 * wave's result; the recovery wrapper re-issues the failed members on a fresh
 * generation.
 */
static int nvme_io_range(struct nvme_controller *ctrl,
                         struct nvme_namespace *ns, uint64_t plba,
                         uint64_t lbas, uint8_t *buf, bool write, bool fua) {
  uint32_t max_lbas = ctrl->max_transfer / ns->lba_size;
  if (max_lbas == 0)
    max_lbas = 1;
  uint32_t sects_per_lba = ns->lba_size / 512u;

  while (lbas) {
    struct block_io_req reqs[NVME_BATCH_WAVE_MAX];
    unsigned n = 0;
    while (lbas && n < NVME_BATCH_WAVE_MAX) {
      uint32_t chunk = lbas > max_lbas ? max_lbas : (uint32_t)lbas;
      reqs[n].lba = plba * sects_per_lba;
      reqs[n].count = chunk * sects_per_lba;
      reqs[n].buf = buf;
      reqs[n].result = -1;
      plba += chunk;
      buf += (uint64_t)chunk * ns->lba_size;
      lbas -= chunk;
      n++;
    }
    int rc = nvme_io_batch(ctrl, ns, reqs, n, write, fua);
    if (rc != 0)
      return rc;
  }
  return 0;
}

/*
 * Translate a request in 512-byte virtual sectors into namespace logical
 * blocks.  Fully covered blocks are handed to the device; partially covered
 * edges go through the RMW page, which is what makes 4Kn media usable while
 * still exposing a 512-byte block device to the filesystem layer.
 */
int nvme_io(struct nvme_namespace *ns, uint64_t lba, uint32_t count,
                   uint8_t *buf, bool write, bool fua) {
  struct nvme_controller *ctrl = ns->ctrl;
  if (!ctrl || !ns->present || !ctrl->started || !ctrl->io_ready ||
      ctrl->failed || !buf)
    return -1;
  if (count == 0)
    return 0;
  if (lba >= ns->total_sectors ||
      (uint64_t)count > ns->total_sectors - lba)
    return -1;

  uint64_t total_bytes = (uint64_t)count * 512u;
  uint64_t byte_off = lba * 512u;
  bool user_ptr = is_user_ptr((uint64_t)buf);

  if ((byte_off & (ns->lba_size - 1)) == 0 &&
      (total_bytes & (ns->lba_size - 1)) == 0) {
    uint64_t plba = byte_off >> ns->lba_shift;
    uint64_t lbas = total_bytes >> ns->lba_shift;

    /* PRP1 permits a dword-aligned offset within its first page. Heap
     * metadata buffers commonly start at +32, not a sector boundary; their
     * following pages are already mapped individually by nvme_build_prp().
     * Avoid allocating/copying a bounce page for every such journal write. */
    if (!user_ptr && ((uint64_t)buf & 3u) == 0)
      return nvme_io_range(ctrl, ns, plba, lbas, buf, write, fua);

    /* User or odd-aligned buffer: stage full logical blocks through the
     * physically contiguous bounce buffer. */
    uint64_t done = 0;
    while (done < total_bytes) {
      uint64_t chunk = total_bytes - done;
      if (chunk > ctrl->max_transfer)
        chunk = ctrl->max_transfer;
      chunk &= ~((uint64_t)ns->lba_size - 1);
      if (chunk == 0)
        chunk = ns->lba_size;
      uint32_t nlb = (uint32_t)(chunk >> ns->lba_shift);
      int rc = nvme_io_bounce(ctrl, ns, plba + (done >> ns->lba_shift), nlb,
                              buf + done, write, user_ptr, (uint32_t)chunk,
                              fua);
      if (rc != 0)
        return -1;
      done += chunk;
    }
    return 0;
  }

  uint64_t plba = byte_off >> ns->lba_shift;
  uint32_t off = (uint32_t)(byte_off & (ns->lba_size - 1));
  uint64_t done = 0;

  if (off) {
    uint64_t len = ns->lba_size - off;
    if (len > total_bytes)
      len = total_bytes;
    int rc = nvme_io_partial(ns, plba, buf + done, off, (uint32_t)len, write,
                             user_ptr, fua);
    if (rc != 0)
      return -1;
    done += len;
    plba++;
  }

  uint64_t full = (total_bytes - done) / ns->lba_size;
  if (full) {
    int rc = nvme_io_range(ctrl, ns, plba, full, buf + done, write, fua);
    if (rc != 0)
      return -1;
    done += full * ns->lba_size;
    plba += full;
  }

  if (done < total_bytes) {
    int rc = nvme_io_partial(ns, plba, buf + done, 0,
                             (uint32_t)(total_bytes - done), write, user_ptr,
                             fua);
    if (rc != 0)
      return -1;
  }
  return 0;
}

/*
 * A batch member takes the pipelined fast path when one command can describe
 * it: whole namespace logical blocks, a dword-aligned kernel buffer, and at
 * most ctrl->max_transfer bytes.  Everything else keeps the full nvme_io()
 * path (bounce staging, read-modify-write, chunking) as a per-member fallback.
 */
static bool nvme_batch_entry_fast(const struct nvme_controller *ctrl,
                                  const struct nvme_namespace *ns,
                                  const struct block_io_req *req) {
  if (!req->buf || req->count == 0)
    return false;
  if (req->lba >= ns->total_sectors ||
      (uint64_t)req->count > ns->total_sectors - req->lba)
    return false;
  uint64_t bytes = (uint64_t)req->count * 512u;
  uint64_t byte_off = req->lba * 512u;
  if ((byte_off & (ns->lba_size - 1u)) != 0 ||
      (bytes & (ns->lba_size - 1u)) != 0)
    return false;
  if (bytes > ctrl->max_transfer)
    return false;
  return !is_user_ptr((uint64_t)req->buf) && ((uint64_t)req->buf & 3u) == 0;
}

/*
 * Submit a set of independent block requests and wait for all of them.  Fast
 * members are gathered into a wave and submitted back to back before the wave
 * is waited on, so one submitter can keep up to NVME_BATCH_WAVE_MAX commands
 * on its queue; members needing the full path fall back to nvme_io().
 *
 * Every member is reaped before returning (a status error stops the batch, so
 * unattempted members are marked with the same result).  On return each
 * request carries 0/-1/-2 and the return value is the most severe member
 * result.  Members are independent by contract: no completion ordering across
 * members may be assumed.
 */
static int nvme_batch_submit(struct nvme_controller *ctrl,
                             struct nvme_namespace *ns,
                             struct block_io_req *reqs, unsigned n, bool write,
                             bool fua) {
  if (!ctrl || !ns || !reqs || n == 0)
    return -1;
  for (unsigned i = 0; i < n; i++)
    reqs[i].result = -1;

  if (!ns->present || !ctrl->started || !ctrl->io_ready || ctrl->failed)
    return -1;
  struct nvme_iovq *vq = nvme_current_vq(ctrl);
  if (!vq)
    return -1;

  uint32_t generation = ctrl->generation;
  unsigned i = 0;
  while (i < n) {
    struct block_io_req *first = &reqs[i];
    if (!nvme_batch_entry_fast(ctrl, ns, first)) {
      /* Full single-request path.  It may block and drain completions, but no
       * command of this batch is outstanding at this point. */
      int rc = nvme_io(ns, first->lba, first->count, first->buf, write, fua);
      first->result = rc == 0 ? 0 : (rc == -2 ? -2 : -1);
      i++;
      continue;
    }

    uint32_t cids[NVME_BATCH_WAVE_MAX];
    unsigned slots[NVME_BATCH_WAVE_MAX];
    unsigned wave = 0;
    int wave_rc = 0;
    uint64_t wave_t0 = rdtsc();
    uint64_t wave_bytes = 0;

    while (i < n && wave < NVME_BATCH_WAVE_MAX &&
           nvme_batch_entry_fast(ctrl, ns, &reqs[i])) {
      struct block_io_req *req = &reqs[i];
      uint64_t bytes = (uint64_t)req->count * 512u;

      int cid;
      spinlock_acquire(&vq->lock);
      cid = nvme_cid_claim_locked(vq);
      spinlock_release(&vq->lock);
      if (cid < 0) {
        if (wave > 0)
          break; /* reap this wave, then continue where the CID table refills */
        cid = nvme_alloc_cid(ctrl, vq);
        if (cid < 0) {
          req->result = -2;
          wave_rc = -2;
          i++;
          break;
        }
      }

      uint64_t prp1 = 0, prp2 = 0;
      if (!nvme_build_prp(vq, (uint32_t)cid, (uint64_t)req->buf,
                          (uint32_t)bytes, &prp1, &prp2)) {
        if (ctrl->generation == generation)
          nvme_free_cid(vq, (uint32_t)cid);
        req->result = -1;
        i++;
        continue;
      }

      nvme_command_t cmd;
      memset(&cmd, 0, sizeof(cmd));
      cmd.opcode = write ? NVME_CMD_WRITE : NVME_CMD_READ;
      cmd.nsid = ns->nsid;
      cmd.prp1 = prp1;
      cmd.prp2 = prp2;
      uint64_t plba = (req->lba * 512u) >> ns->lba_shift;
      uint32_t nlb = (uint32_t)(bytes >> ns->lba_shift);
      cmd.cdw10 = (uint32_t)(plba & 0xFFFFFFFFu);
      cmd.cdw11 = (uint32_t)(plba >> 32);
      cmd.cdw12 = ((nlb - 1u) & 0xFFFFu) |
                  ((write && fua) ? NVME_RW_FUA : 0u); /* NLB is zero-based */

      if (nvme_sq_submit(ctrl, vq, (uint16_t)cid, &cmd, generation) != 0) {
        if (ctrl->generation == generation)
          nvme_free_cid(vq, (uint32_t)cid);
        req->result = -2;
        wave_rc = -2;
        i++;
        break;
      }

      wave_bytes += bytes;
      cids[wave] = (uint32_t)cid;
      slots[wave] = i;
      wave++;
      i++;
    }

    if (wave) {
      struct block_device *dev = &ns->blkdev;
      __atomic_add_fetch(write ? &dev->hw_writes : &dev->hw_reads, wave,
                         __ATOMIC_RELAXED);
      __atomic_add_fetch(write ? &dev->hw_write_bytes : &dev->hw_read_bytes,
                         wave_bytes, __ATOMIC_RELAXED);
      int verdicts[NVME_BATCH_WAVE_MAX];
      int rc = nvme_io_wait_many(ctrl, vq, cids, verdicts, wave, generation);
      if (!write)
        nvme_account_read_latency(&ns->blkdev, rdtsc() - wave_t0, wave);
      for (unsigned k = 0; k < wave; k++) {
        int verdict = verdicts[k];
        reqs[slots[k]].result = verdict > 0 ? 0 : (verdict < 0 ? -1 : -2);
      }
      if (rc < wave_rc)
        wave_rc = rc;
    }

    if (wave_rc != 0) {
      /* Same stop-at-first-failure contract as the single-request path; the
       * wave above was reaped, so nothing still owns a caller buffer. */
      for (; i < n; i++)
        reqs[i].result = wave_rc;
      break;
    }
  }

  int worst = 0;
  for (unsigned k = 0; k < n; k++)
    if (reqs[k].result < worst)
      worst = reqs[k].result;
  return worst;
}

/*
 * Pipelined entry point with the same reset-recovery contract as
 * nvme_io_direct(): a transport failure retries the members that did not
 * succeed on the restarted controller.  Successful members are left alone so
 * a retry never re-executes device work that already completed.
 */
int nvme_io_batch(struct nvme_controller *ctrl, struct nvme_namespace *ns,
                         struct block_io_req *reqs, unsigned n, bool write,
                         bool fua) {
  int rc = nvme_batch_submit(ctrl, ns, reqs, n, write, fua);
#ifdef NVME_RESET_RECOVERY
  if (rc == -2 && nvme_recover(ctrl)) {
    unsigned i = 0;
    while (i < n) {
      if (reqs[i].result == 0) {
        i++;
        continue;
      }
      unsigned j = i;
      while (j < n && reqs[j].result != 0)
        j++;
      (void)nvme_batch_submit(ctrl, ns, &reqs[i], j - i, write, fua);
      i = j;
    }
    rc = 0;
    for (i = 0; i < n; i++)
      if (reqs[i].result < rc)
        rc = reqs[i].result;
  }
#endif
  return rc;
}

int nvme_ns_read(struct block_device *dev, uint64_t lba, uint32_t count,
                        void *buf) {
  struct nvme_namespace *ns = nvme_ns_from_block(dev);
  if (!ns)
    return -1;
  struct nvme_controller *ctrl = ns->ctrl;
  if (!nvme_pm_io_enter(ctrl))
    return -16;
  int ret = nvme_io(ns, lba, count, (uint8_t *)buf, false, false);
  if (ret == 0)
    block_stat_read(dev, count);
  nvme_pm_io_exit(ctrl);
  return ret;
}

int nvme_ns_write(struct block_device *dev, uint64_t lba,
                         uint32_t count, const void *buf) {
  struct nvme_namespace *ns = nvme_ns_from_block(dev);
  if (!ns)
    return -1;
  struct nvme_controller *ctrl = ns->ctrl;
  if (!nvme_pm_io_enter(ctrl))
    return -16;
  int ret = nvme_io(ns, lba, count, (uint8_t *)buf, true, NVME_FUA_DEFAULT);
  if (ret == 0)
    block_stat_write(dev, count);
  nvme_pm_io_exit(ctrl);
  return ret;
}

int nvme_ns_write_fua(struct block_device *dev, uint64_t lba,
                             uint32_t count, const void *buf) {
  struct nvme_namespace *ns = nvme_ns_from_block(dev);
  if (!ns)
    return -1;
  struct nvme_controller *ctrl = ns->ctrl;
  if (!nvme_pm_io_enter(ctrl))
    return -16;
  int ret = nvme_io(ns, lba, count, (uint8_t *)buf, true, true);
  if (ret == 0)
    block_stat_write(dev, count);
  nvme_pm_io_exit(ctrl);
  return ret;
}

static int nvme_flush_once(struct nvme_controller *ctrl,
                           struct nvme_namespace *ns) {
  struct nvme_iovq *vq = nvme_current_vq(ctrl);
  if (!vq)
    return -2;
  uint32_t generation = ctrl->generation;
  int cid = nvme_alloc_cid(ctrl, vq);
  if (cid < 0)
    return -2;

  nvme_command_t cmd;
  memset(&cmd, 0, sizeof(cmd));
  cmd.opcode = NVME_CMD_FLUSH;
  cmd.nsid = ns->nsid;

  if (nvme_sq_submit(ctrl, vq, (uint16_t)cid, &cmd, generation) != 0) {
    if (ctrl->generation == generation)
      nvme_free_cid(vq, (uint32_t)cid);
    return -2;
  }
  uint64_t start_ms = lapic_timer_get_ms();
  int rc = nvme_io_wait(ctrl, vq, (uint32_t)cid, generation);
  storage_latency_record(&ns->blkdev.hw_flush,
                          lapic_timer_get_ms() - start_ms, rc != 0);
  return rc;
}

int nvme_ns_flush(struct block_device *dev) {
  struct nvme_namespace *ns = nvme_ns_from_block(dev);
  struct nvme_controller *ctrl = ns ? ns->ctrl : NULL;
  if (!ctrl)
    return -1;
  if (!nvme_pm_io_enter(ctrl))
    return -16;
  if (!ctrl->started || !ctrl->io_ready || ctrl->failed) {
    nvme_pm_io_exit(ctrl);
    return -1;
  }

  int rc = nvme_flush_once(ctrl, ns);
#ifdef NVME_RESET_RECOVERY
  if (rc == -2 && nvme_recover(ctrl))
    rc = nvme_flush_once(ctrl, ns);
#endif
  nvme_pm_io_exit(ctrl);
  return rc;
}

/* Driver probe ------------------------------------------------------------ */

static int nvme_probe(struct device *dev) {
  if (nvme_count >= NVME_MAX_CONTROLLERS) {
    kprintf("[NVMe] too many controllers, ignoring %s\n", dev->name);
    return -1;
  }

  struct pci_device *pci = nvme_pci_for_device(dev);
  if (!pci)
    return -1;

  uint64_t bar_phys = nvme_bar0_phys(pci);
  if (!bar_phys) {
    kprintf("[NVMe] %s has no usable BAR0\n", dev->name);
    return -1;
  }

  uint64_t bar_size = nvme_bar0_size(dev);
  if (bar_size < NVME_BAR_MIN_SIZE)
    bar_size = NVME_BAR_MIN_SIZE;

  if (!nvme_map_mmio(bar_phys, bar_size)) {
    kprintf("[NVMe] MMIO map failed for %s\n", dev->name);
    return -1;
  }

  if (!nvme_controllers[nvme_count]) {
    nvme_controllers[nvme_count] = kmalloc(sizeof(struct nvme_controller));
    if (!nvme_controllers[nvme_count]) {
      kprintf("[NVMe] out of memory for controller %s\n", dev->name);
      return -1;
    }
  }
  struct nvme_controller *ctrl = nvme_controllers[nvme_count];
  memset(ctrl, 0, sizeof(*ctrl));
  ctrl->pdev = pci;
  ctrl->bar_phys = bar_phys;
  ctrl->bar_size = bar_size;
  ctrl->regs = (volatile nvme_regs_t *)(bar_phys + pmm_get_hhdm_offset());
  ctrl->index = (uint8_t)nvme_count;
  snprintf(ctrl->name, sizeof(ctrl->name), "nvme%u", nvme_count);
  spinlock_init(&ctrl->admin_lock);
  for (unsigned v = 0; v < NVME_MAX_QUEUES; v++) {
    struct nvme_iovq *vq = &ctrl->io[v];
    spinlock_init(&vq->lock);
    spinlock_init(&vq->cq_lock);
    for (unsigned i = 0; i < NVME_CID_MAX; i++)
      wait_queue_init(&vq->cid_wq[i]);
  }
  for (unsigned i = 0; i < NVME_MAX_NAMESPACES; i++) {
    spinlock_init(&ctrl->namespaces[i].rmw_state);
    wait_queue_init(&ctrl->namespaces[i].rmw_wq);
  }

  /* One I/O queue pair per CPU, up to the driver and device limits; extra
   * CPUs share queues modulo the count that was actually created. */
  uint32_t ncpu = cpu_get_count();
  if (ncpu == 0)
    ncpu = 1;
  if (ncpu > NVME_MAX_QUEUES)
    ncpu = NVME_MAX_QUEUES;
  ctrl->wanted_queues = ncpu;

  ctrl->cap = nvme_read64(ctrl, NVME_REG_CAP);
  ctrl->vs = nvme_read32(ctrl, NVME_REG_VS);
  ctrl->dstrd = (uint8_t)NVME_CAP_DSTRD(ctrl->cap);

  if (!(NVME_CAP_CSS(ctrl->cap) & 1u)) {
    kprintf("[NVMe] %s lacks the NVM command set (CSS=%02x), skipping\n",
          ctrl->name, (unsigned)NVME_CAP_CSS(ctrl->cap));
    return -1;
  }
  if (NVME_CAP_MPSMIN(ctrl->cap) > 0) {
    kprintf("[NVMe] %s needs >4K host pages (MPSMIN=%u), unsupported\n",
          ctrl->name, (unsigned)NVME_CAP_MPSMIN(ctrl->cap));
    return -1;
  }

  /* Memory space enable + bus mastering.  INTx starts enabled so the
   * MSI-X/MSI/INTx request chain can choose a delivery mode; the polled
   * fallback disables the pin again below. */
  uint16_t command = pci_config_read16(pci->bus, pci->slot, pci->func, 0x04);
  pci_config_write16(pci->bus, pci->slot, pci->func, 0x04,
                     (uint16_t)((command | (1u << 1) | (1u << 2)) &
                                ~(1u << 10)));

  if (!nvme_controller_disable(ctrl)) {
    kprintf("[NVMe] %s did not quiesce (CC=%08x CSTS=%08x); not usable\n",
          ctrl->name, nvme_read32(ctrl, NVME_REG_CC),
          nvme_read32(ctrl, NVME_REG_CSTS));
    return -1;
  }

  /* Completions: MSI-X, then MSI, then INTx, else polled.  Setup happens
   * before the first enable so the I/O CQ is created with IEN=1 when a
   * vector is available. */
  if (!nvme_irq_setup(ctrl)) {
    command = pci_config_read16(pci->bus, pci->slot, pci->func, 0x04);
    pci_config_write16(pci->bus, pci->slot, pci->func, 0x04,
                       (uint16_t)(command | (1u << 10)));
    kprintf("[ INFO ] NVMe: %s no usable interrupt; polled completions\n",
          ctrl->name);
    kprintf("NVME-IRQ: %s mode=poll\n", ctrl->name);
  }

  if (nvme_controller_start(ctrl) != 0) {
    kprintf("[NVMe] %s bring-up failed; controller left disabled\n", ctrl->name);
    nvme_controller_release(ctrl);
    return -1;
  }

  nvme_log_controller(ctrl);
  kprintf("[  OK  ] NVMe: %s %u I/O queue(s), %u completion vector(s)\n",
        ctrl->name, ctrl->io_queue_count,
        ctrl->irq_active ? ctrl->irq.vector_count : 0);
  kprintf("NVME-QUEUES: %s io=%u vectors=%u wanted=%u\n", ctrl->name,
        ctrl->io_queue_count, ctrl->irq_active ? ctrl->irq.vector_count : 0,
        ctrl->wanted_queues);
  nvme_register_namespaces(ctrl);
  dev->driver_data = ctrl;
  nvme_count++;
  return 0;
}

static struct device_id nvme_ids[] = {
    {.type = ID_PCI,
     .pci = {.match_class = true, .class = 0x01, .subclass = 0x08}}};

static struct driver nvme_driver = {.name = "nvme",
                                    .kind = DRIVER_KERNEL,
                                    .ids = nvme_ids,
                                    .id_count = 1,
                                    .probe = nvme_probe,
                                    .suspend = nvme_pm_suspend,
                                    .resume = nvme_pm_resume};

int nvme_init(void) {
  nvme_count = 0;
  nvme_runtime = false;
  dm_register_driver(&nvme_driver);

  if (nvme_count == 0) {
    console_puts(KLOG_CLR_YELLOW "[ INFO ]" KLOG_CLR_RESET
                           " NVMe: no controllers found.\n");
  } else {
    unsigned namespaces = nvme_namespace_count();
    kprintf("[  OK  ] NVMe: %u controller(s), %u namespace(s) initialized.\n",
          nvme_count, namespaces);
  }
  nvme_runtime = true;
  return (int)nvme_count;
}

/* Controller/namespace census, used by the boot self-test and for logging. */

unsigned nvme_controller_count(void) { return nvme_count; }

unsigned nvme_namespace_count(void) {
  unsigned total = 0;
  for (unsigned c = 0; c < nvme_count; c++)
    total += nvme_controllers[c]->ns_count;
  return total;
}
