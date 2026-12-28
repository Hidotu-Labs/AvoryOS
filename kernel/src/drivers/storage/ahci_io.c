#include "ahci_internal.h"

static void ahci_free_bounce(void *phys, uint64_t pages) {
  if (!phys)
    return;
  if (pages == 1)
    pmm_free(phys);
  else
    pmm_free_blocks(phys, pages);
}

/* User and odd-address buffers need a physically contiguous scratch buffer.
 * Word-aligned kernel heap buffers use the scatter-gather path directly. */
static int ahci_io_bounce(struct ahci_drive *drive, uint64_t lba,
                          uint32_t count, void *buf, int is_write) {
  bool user_buf = is_user_ptr((uint64_t)buf);

  while (count > 0) {
    uint32_t chunk = count > 128u ? 128u : count;
    uint64_t bytes = (uint64_t)chunk * 512u;
    uint64_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    void *bounce_phys = (pages == 1) ? pmm_alloc() : pmm_alloc_blocks(pages);
    if (!bounce_phys && pages > 1) {
      chunk = count > 8u ? 8u : count;
      bytes = (uint64_t)chunk * 512u;
      pages = 1;
      bounce_phys = pmm_alloc();
    }
    if (!bounce_phys) {
      console_puts(KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                   " AHCI OOM: bounce buffer alloc failed\n");
      return -1;
    }
    void *bounce_virt =
        (void *)((uint64_t)bounce_phys + pmm_get_hhdm_offset());

    if (is_write) {
      if (user_buf) {
        if (copy_from_user(bounce_virt, buf, (unsigned long)bytes) != 0) {
          ahci_free_bounce(bounce_phys, pages);
          return -1;
        }
      } else {
        memcpy(bounce_virt, buf, (size_t)bytes);
      }
    }

    int rc = AHCI_WAIT_ERROR;
    if (drive->ncq_supported && ahci_irq_active) {
      for (int attempt = 0; attempt < AHCI_IO_MAX_RETRIES; attempt++) {
        if (attempt > 0)
          ahci_delay_ms(50);
        int slot = ahci_ncq_acquire_slot(drive);
        if (slot < 0) {
          rc = AHCI_WAIT_ERROR;
          break;
        }
        ahci_command_header_t *header = ahci_drive_header(drive, slot);
        ahci_command_table_t *table = ahci_drive_table(drive, slot);
        memset(table, 0, 128);

        table->prdt_entry[0].dba = (uint32_t)(uint64_t)bounce_phys;
        table->prdt_entry[0].dbau = (uint32_t)((uint64_t)bounce_phys >> 32);
        table->prdt_entry[0].dbc = (uint32_t)(bytes - 1);
        table->prdt_entry[0].i = 1;
        header->prdtl = 1;

        hal_irq_state_t flags = hal_irq_save();
        spinlock_acquire(&drive->lock);
        if (drive->failed) {
          spinlock_release(&drive->lock);
          hal_irq_restore(flags);
          ahci_ncq_release_slot(drive, slot);
          rc = AHCI_WAIT_ERROR;
          break;
        }
        if (is_write)
          __atomic_store_n(&drive->has_writes, true, __ATOMIC_RELEASE);
        ahci_start_slot_common(
            drive, slot,
            is_write ? ATA_CMD_WRITE_FPDMA_QUEUED : ATA_CMD_READ_FPDMA_QUEUED,
            is_write, lba, chunk, true);
        spinlock_release(&drive->lock);
        hal_irq_restore(flags);

        rc = ahci_wait_slot(drive, slot, AHCI_IO_TIMEOUT_MS);
        if (rc == AHCI_WAIT_OK)
          break;
        if ((rc != AHCI_WAIT_ERROR && rc != AHCI_WAIT_TIMEOUT) ||
            __atomic_load_n(&drive->failed, __ATOMIC_ACQUIRE))
          break;
      }
    } else {
      if (!ahci_port_acquire(drive)) {
        ahci_free_bounce(bounce_phys, pages);
        return -1;
      }

      for (int attempt = 0; attempt < AHCI_IO_MAX_RETRIES; attempt++) {
        if (attempt > 0)
          ahci_delay_ms(50);
        if (!ahci_wait_tfd_ready(drive, AHCI_IO_TIMEOUT_MS)) {
          rc = AHCI_WAIT_ERROR;
          break;
        }
        spinlock_acquire(&drive->lock);
        if (drive->failed) {
          spinlock_release(&drive->lock);
          rc = AHCI_WAIT_ERROR;
          break;
        }
        int slot = ahci_alloc_slot(drive);
        if (slot == -1) {
          spinlock_release(&drive->lock);
          rc = AHCI_WAIT_ERROR;
          break;
        }
        drive->port_owner_slot = slot;

        ahci_command_header_t *header = ahci_drive_header(drive, slot);
        ahci_command_table_t *table = ahci_drive_table(drive, slot);
        memset(table, 0, 128);

        table->prdt_entry[0].dba = (uint32_t)(uint64_t)bounce_phys;
        table->prdt_entry[0].dbau = (uint32_t)((uint64_t)bounce_phys >> 32);
        table->prdt_entry[0].dbc = (uint32_t)(bytes - 1); // Byte count - 1
        table->prdt_entry[0].i = 1;                      // Interrupt on completion
        header->prdtl = 1;

        if (is_write)
          __atomic_store_n(&drive->has_writes, true, __ATOMIC_RELEASE);
        ahci_start_slot(drive, slot,
                        is_write ? ATA_CMD_WRITE_DMA_EX : ATA_CMD_READ_DMA_EX,
                        is_write, lba, chunk);
        spinlock_release(&drive->lock);

        rc = ahci_wait_slot(drive, slot, AHCI_IO_TIMEOUT_MS);
        if (rc == AHCI_WAIT_OK)
          break;
        if ((rc != AHCI_WAIT_ERROR && rc != AHCI_WAIT_TIMEOUT) ||
            __atomic_load_n(&drive->failed, __ATOMIC_ACQUIRE))
          break;
      }

      ahci_port_release(drive);
    }

    if (rc == AHCI_WAIT_OK && !is_write) {
      if (user_buf) {
        if (copy_to_user(buf, bounce_virt, (unsigned long)bytes) != 0)
          rc = AHCI_WAIT_ERROR;
      } else {
        memcpy(buf, bounce_virt, (size_t)bytes);
      }
    }

    /* If the port could not be quiesced, the HBA may still own this buffer. */
    if (rc != AHCI_WAIT_UNQUIESCED)
      ahci_free_bounce(bounce_phys, pages);

    if (rc != AHCI_WAIT_OK)
      return -1;

    lba += chunk;
    buf = (uint8_t *)buf + bytes;
    count -= chunk;
  }

  return 0;
}

static int ahci_io_drive(struct ahci_drive *drive, uint64_t lba, uint32_t count,
                         void *buf, int is_write) {
  if (!drive || !buf || count == 0 || lba >= drive->total_sectors ||
      (uint64_t)count > drive->total_sectors - lba ||
      lba > 0x0000FFFFFFFFFFFFULL) {
    return -1;
  }
  if (drive->failed) {
    static uint32_t refused;
    if (__atomic_add_fetch(&refused, 1, __ATOMIC_RELAXED) <= 8)
      kprintf("[AHCI] I/O refused: drive failed lba=%llu count=%u wr=%d\n",
            (unsigned long long)lba, count, is_write);
    return -1;
  }

  /* A thread that is killed or frozen with a command slot stops the port: a
   * cache flush waits for every slot, and new commands wait for the flush. */
  sched_hold_enter();
  int rc = is_user_ptr((uint64_t)buf) || ((uint64_t)buf & 1u)
               ? ahci_io_bounce(drive, lba, count, buf, is_write)
               : ahci_io_direct(drive, lba, count, buf, is_write);
  sched_hold_exit();
  return rc;
}

int ahci_read(struct block_device *dev, uint64_t lba, uint32_t count,
                     void *buf) {
  struct ahci_drive *drive = (struct ahci_drive *)dev->driver_data;
  int ret = ahci_io_drive(drive, lba, count, buf, 0);
  if (ret == 0)
    block_stat_read(dev, count);
  return ret;
}

int ahci_write(struct block_device *dev, uint64_t lba, uint32_t count,
                      const void *buf) {
  struct ahci_drive *drive = (struct ahci_drive *)dev->driver_data;
  // Cast away const for our naive physical address calculation
  int ret = ahci_io_drive(drive, lba, count, (void *)buf, 1);
  if (ret == 0)
    block_stat_write(dev, count);
  return ret;
}

/* Wait for `nslots` NCQ slots submitted together, then release all of them. */
static void ahci_wait_slots_batch(struct ahci_drive *drive, const int *slots,
                                  int nslots, int *slot_rc,
                                  uint32_t timeout_ms) {
  ahci_port_t *port = drive->port;
  struct thread *self = sched_get_current();
  wait_queue_entry_t wqe = { .thread = self, .next = NULL };
  uint64_t deadline = lapic_timer_get_ms() + timeout_ms;
  bool slept = false;
  bool slept_full = false;
  bool irq_due = false; /* completion seen; giving its interrupt a moment */
  uint64_t recheck_at = 0;
  bool timed_out = false;
  int remaining = nslots;
  for (int j = 0; j < nslots; j++)
    slot_rc[j] = 1; /* >0 = pending; AHCI_WAIT_OK is 0, errors are <0 */

  hal_irq_state_t iflags = hal_irq_save();
  hal_irq_restore(iflags);
  bool can_block = self && !self->is_idle && ahci_irq_active && (iflags & (1ULL << 9));

  if (can_block) {
    uint64_t spin_until = rdtsc() + 16000;
    while (rdtsc() < spin_until) {
      bool all_done = true;
      for (int j = 0; j < nslots; j++) {
        if (__atomic_load_n(&drive->slot_result[slots[j]], __ATOMIC_ACQUIRE) == 0) {
          all_done = false;
          break;
        }
      }
      if (all_done)
        break;
      hal_cpu_relax();
    }
  }

  for (;;) {
    int first_pending = -1;
    for (int j = 0; j < nslots; j++) {
      if (slot_rc[j] <= 0)
        continue;
      int done = __atomic_load_n(&drive->slot_result[slots[j]], __ATOMIC_ACQUIRE);
      if (done != 0) {
        slot_rc[j] = done > 0 ? AHCI_WAIT_OK : AHCI_WAIT_ERROR;
        remaining--;
        irq_due = false;
      } else if (first_pending < 0) {
        first_pending = slots[j];
      }
    }
    if (remaining == 0)
      break;

    if (!can_block || slept) {
      uint32_t active = port->sact | port->ci;
      uint32_t is_now = port->is;
      bool fatal = (is_now & AHCI_PXIS_FATAL_ERRORS) != 0;
      bool any_ready = fatal;
      if (!any_ready) {
        for (int j = 0; j < nslots; j++) {
          if (slot_rc[j] > 0 && !(active & (1u << slots[j]))) {
            any_ready = true;
            break;
          }
        }
      }
      if (any_ready) {
        if (slept_full && !irq_due) {
          irq_due = true;
          goto sleep;
        }
        uint32_t wake_mask = 0;
        spinlock_acquire(&drive->lock);
        uint32_t is = port->is;
        if (is)
          wake_mask = ahci_reap_locked(drive, port, is);
        if (ahci_hba)
          ahci_hba->is = (1u << drive->port_index);
        bool err = (is & AHCI_PXIS_FATAL_ERRORS) || (port->tfd & 0x01u);
        uint32_t hw_active = port->sact | port->ci;
        bool found = wake_mask != 0;
        for (int j = 0; j < nslots; j++) {
          if (slot_rc[j] <= 0)
            continue;
          int s = slots[j];
          if (!err && (hw_active & (1u << s)))
            continue;
          if (err)
            drive->slot_err_is[s] = is;
          int expected = 0;
          found |= __atomic_compare_exchange_n(
              &drive->slot_result[s], &expected, err ? -1 : 1, false,
              __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        }
        spinlock_release(&drive->lock);
        ahci_wake_slots(drive, wake_mask);
        if (found && slept_full)
          ahci_note_lost_irq();
        irq_due = false;
        continue;
      }
      irq_due = false;
    }

    if (lapic_timer_get_ms() >= deadline) {
      kprintf("[AHCI] batch command timeout remaining=%d ci=%08x sact=%08x is=%08x\n",
              remaining, port->ci, port->sact, port->is);
      for (int j = 0; j < nslots; j++) {
        if (slot_rc[j] > 0)
          slot_rc[j] = AHCI_WAIT_TIMEOUT;
      }
      timed_out = true;
      break;
    }

    if (!can_block) {
      tlb_shootdown_poll();
      vfs_rcu_poll();
      hal_cpu_relax();
      continue;
    }

  sleep:
    /* No early way out for a killed thread: the HBA still writes to these
     * buffers, and a freed slot would be issued again while it is active. */
    hal_irq_state_t flags = hal_irq_save();
    recheck_at = lapic_timer_get_ticks() +
                 (irq_due ? AHCI_IRQ_GRACE_MS : ahci_recheck_ms());
    self->wakeup_ticks = recheck_at;
    self->state = THREAD_BLOCKED;
    wait_queue_add(&drive->slot_wq[first_pending], &wqe);
    hal_irq_restore(flags);
    if (__atomic_load_n(&drive->slot_result[first_pending], __ATOMIC_ACQUIRE) != 0) {
      self->wakeup_ticks = 0;
      self->state = THREAD_RUNNING;
      wait_queue_remove(&drive->slot_wq[first_pending], &wqe);
      continue;
    }
    slept = true;
    sched_yield();
    slept_full = lapic_timer_get_ticks() >= recheck_at;
    self->wakeup_ticks = 0;
    self->state = THREAD_RUNNING;
    wait_queue_remove(&drive->slot_wq[first_pending], &wqe);
  }

  bool any_err = false;
  hal_irq_state_t flags = hal_irq_save();
  spinlock_acquire(&drive->lock);
  for (int j = 0; j < nslots; j++) {
    int s = slots[j];
    if (slot_rc[j] != AHCI_WAIT_OK)
      any_err = true;
    drive->slot_issued[s] = false;
    drive->slot_issued_mask &= ~(1u << s);
    drive->slot_ncq[s] = false;
    drive->slot_owner[s] = NULL;
    drive->slot_err_is[s] = 0;
    __atomic_store_n(&drive->slot_result[s], 0, __ATOMIC_RELEASE);
    __atomic_store_n(&drive->slot_state[s], AHCI_SLOT_FREE, __ATOMIC_RELEASE);
    if (drive->ncq_inflight > 0)
      drive->ncq_inflight--;
  }
  bool wake_drain = (drive->ncq_inflight == 0 && drive->non_ncq_waiters > 0);
  bool wake_ncq = !drive->port_busy && drive->non_ncq_waiters == 0;
  spinlock_release(&drive->lock);
  hal_irq_restore(flags);

  if (wake_drain)
    wait_queue_wake_all(&drive->ncq_drain_wq);
  if (wake_ncq)
    wait_queue_wake_all(&drive->ncq_slot_wq);

  if (any_err) {
    uint32_t tfd = port->tfd;
    uint32_t cur_is = port->is;
    /* After a timeout the commands are still active in the HBA. */
    if (timed_out || (tfd & (AHCI_TFD_BSY | AHCI_TFD_DRQ | 0x01u)) ||
        (cur_is & AHCI_PXIS_FATAL_ERRORS)) {
      if (ahci_port_acquire(drive)) {
        ahci_port_recover(drive);
        ahci_port_release(drive);
      }
    }
  }
}

static int ahci_read_batch_held(struct block_device *dev,
                                struct block_io_req *reqs, unsigned n) {
  if (!dev || !reqs || n == 0)
    return -1;
  struct ahci_drive *drive = (struct ahci_drive *)dev->driver_data;
  if (!drive || drive->failed) {
    for (unsigned i = 0; i < n; i++)
      reqs[i].result = -1;
    return -1;
  }

  if (!drive->ncq_supported || !ahci_irq_active || n == 1) {
    int overall = 0;
    for (unsigned i = 0; i < n; i++) {
      int rc = ahci_io_drive(drive, reqs[i].lba, reqs[i].count, reqs[i].buf, 0);
      reqs[i].result = rc;
      if (rc == 0)
        block_stat_read(dev, reqs[i].count);
      else
        overall = -1;
    }
    return overall;
  }

  uint64_t cr3;
  __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
  int overall = 0;
  unsigned idx = 0;

  while (idx < n) {
    struct block_io_req *r0 = &reqs[idx];
    if (!r0->buf || r0->count == 0 || r0->lba >= drive->total_sectors ||
        (uint64_t)r0->count > drive->total_sectors - r0->lba ||
        r0->lba > 0x0000FFFFFFFFFFFFULL) {
      r0->result = -1;
      overall = -1;
      idx++;
      continue;
    }
    if (is_user_ptr((uint64_t)r0->buf) || ((uint64_t)r0->buf & 1u) ||
        r0->count > AHCI_MAX_SECTORS_PER_CMD) {
      int rc = ahci_io_drive(drive, r0->lba, r0->count, r0->buf, 0);
      r0->result = rc;
      if (rc == 0)
        block_stat_read(dev, r0->count);
      else
        overall = -1;
      idx++;
      continue;
    }

    int slots[32];
    unsigned req_idx[32];
    int slot_rc[32];
    int k = 0;

    int s0 = ahci_ncq_acquire_slot(drive);
    if (s0 < 0) {
      for (; idx < n; idx++)
        reqs[idx].result = -1;
      return -1;
    }

    ahci_command_table_t *tbl0 = ahci_drive_table(drive, s0);
    memset(tbl0, 0, 128);
    uint32_t entries0 = 0;
    uint32_t cov0 = ahci_build_prdt(tbl0, cr3, (uint64_t)r0->buf,
                                    r0->count * 512u, &entries0);
    if (cov0 != r0->count * 512u) {
      ahci_ncq_release_slot(drive, s0);
      int rc = ahci_io_drive(drive, r0->lba, r0->count, r0->buf, 0);
      r0->result = rc;
      if (rc == 0)
        block_stat_read(dev, r0->count);
      else
        overall = -1;
      idx++;
      continue;
    }
    ahci_drive_header(drive, s0)->prdtl = entries0;
    slots[k] = s0;
    req_idx[k] = idx;
    k++;
    idx++;

    while (idx < n && k < (int)drive->ncq_depth && k < 32) {
      struct block_io_req *rj = &reqs[idx];
      if (!rj->buf || rj->count == 0 || rj->lba >= drive->total_sectors ||
          (uint64_t)rj->count > drive->total_sectors - rj->lba ||
          rj->lba > 0x0000FFFFFFFFFFFFULL ||
          is_user_ptr((uint64_t)rj->buf) || ((uint64_t)rj->buf & 1u) ||
          rj->count > AHCI_MAX_SECTORS_PER_CMD)
        break;

      int sj = ahci_ncq_try_acquire_slot(drive);
      if (sj < 0)
        break;
      ahci_command_table_t *tbl = ahci_drive_table(drive, sj);
      memset(tbl, 0, 128);
      uint32_t entries = 0;
      uint32_t cov = ahci_build_prdt(tbl, cr3, (uint64_t)rj->buf,
                                     rj->count * 512u, &entries);
      if (cov != rj->count * 512u) {
        ahci_ncq_release_slot(drive, sj);
        break;
      }
      ahci_drive_header(drive, sj)->prdtl = entries;
      slots[k] = sj;
      req_idx[k] = idx;
      k++;
      idx++;
    }

    hal_irq_state_t flags = hal_irq_save();
    spinlock_acquire(&drive->lock);
    if (drive->failed) {
      spinlock_release(&drive->lock);
      hal_irq_restore(flags);
      for (int j = 0; j < k; j++) {
        ahci_ncq_release_slot(drive, slots[j]);
        reqs[req_idx[j]].result = -1;
      }
      for (; idx < n; idx++)
        reqs[idx].result = -1;
      return -1;
    }

    uint32_t mask = 0;
    for (int j = 0; j < k; j++) {
      struct block_io_req *rj = &reqs[req_idx[j]];
      ahci_program_slot_common(drive, slots[j], ATA_CMD_READ_FPDMA_QUEUED, 0,
                               rj->lba, rj->count, true);
      mask |= (1u << slots[j]);
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    drive->port->sact = mask;
    drive->port->ci = mask;
    spinlock_release(&drive->lock);
    hal_irq_restore(flags);

    ahci_wait_slots_batch(drive, slots, k, slot_rc, AHCI_IO_TIMEOUT_MS);

    uint64_t batch_sectors = 0;
    uint32_t batch_reqs = 0;
    for (int j = 0; j < k; j++) {
      struct block_io_req *rj = &reqs[req_idx[j]];
      if (slot_rc[j] == AHCI_WAIT_OK) {
        rj->result = 0;
        batch_sectors += rj->count;
        batch_reqs++;
      } else {
        int rc = ahci_io_drive(drive, rj->lba, rj->count, rj->buf, 0);
        rj->result = rc;
        if (rc == 0) {
          batch_sectors += rj->count;
          batch_reqs++;
        } else {
          overall = -1;
        }
      }
    }
    if (batch_reqs)
      block_stat_read_n(dev, batch_reqs, batch_sectors);
  }

  return overall;
}

int ahci_read_batch(struct block_device *dev, struct block_io_req *reqs,
                           unsigned n) {
  sched_hold_enter(); /* see ahci_io_drive() */
  int rc = ahci_read_batch_held(dev, reqs, n);
  sched_hold_exit();
  return rc;
}

/* Non-data command: cache flush, or SET FEATURES with `feature`/`count`. */
int ahci_issue_nodata(struct ahci_drive *drive, uint8_t cmd,
                             uint8_t feature, uint8_t count,
                             uint32_t timeout_ms) {
  if (!ahci_port_acquire(drive))
    return AHCI_WAIT_ERROR;
  if (!ahci_wait_tfd_ready(drive, AHCI_IO_TIMEOUT_MS)) {
    ahci_port_release(drive);
    return AHCI_WAIT_ERROR;
  }
  spinlock_acquire(&drive->lock);
  if (drive->failed) {
    spinlock_release(&drive->lock);
    ahci_port_release(drive);
    return AHCI_WAIT_ERROR;
  }
  int slot = ahci_alloc_slot(drive);
  if (slot < 0) {
    spinlock_release(&drive->lock);
    ahci_port_release(drive);
    return AHCI_WAIT_ERROR;
  }
  drive->port_owner_slot = slot;

  ahci_command_header_t *header = ahci_drive_header(drive, slot);
  ahci_command_table_t *table = ahci_drive_table(drive, slot);
  memset(table, 0, 128);
  header->prdtl = 0;
  ((fis_reg_h2d_t *)(&table->cfis))->featurel = feature;

  ahci_start_slot(drive, slot, cmd, 0, 0, count);
  spinlock_release(&drive->lock);

  int rc = ahci_wait_slot(drive, slot, timeout_ms);
  ahci_port_release(drive);
  return rc;
}
