#include "ahci_internal.h"
/* After COMRESET a spinning disk stays BSY until it is up to speed. */
#define AHCI_RESET_READY_MS 15000u
static volatile uint32_t ahci_missed_irq_warned = 0;

int ahci_ncq_try_acquire_slot(struct ahci_drive *drive) {
  struct thread *self = sched_get_current();
  hal_irq_state_t flags = hal_irq_save();
  spinlock_acquire(&drive->lock);
  int got = -1;
  if (!drive->failed && !drive->port_busy && drive->non_ncq_waiters == 0 &&
      drive->ncq_inflight < drive->ncq_depth) {
    uint32_t n = drive->ncq_depth;
    for (uint32_t s = 0; s < n; s++) {
      if (__atomic_load_n(&drive->slot_state[s], __ATOMIC_ACQUIRE) ==
          AHCI_SLOT_FREE) {
        drive->slot_issued[s] = false;
        drive->slot_issued_mask &= ~(1u << s);
        drive->slot_ncq[s] = true;
        drive->slot_owner[s] = self;
        drive->slot_err_is[s] = 0;
        __atomic_store_n(&drive->slot_result[s], 0, __ATOMIC_RELEASE);
        __atomic_store_n(&drive->slot_state[s], AHCI_SLOT_BUSY,
                         __ATOMIC_RELEASE);
        drive->ncq_inflight++;
        got = (int)s;
        break;
      }
    }
  }
  spinlock_release(&drive->lock);
  hal_irq_restore(flags);
  return got;
}

int ahci_ncq_acquire_slot(struct ahci_drive *drive) {
  bool can_block = ahci_can_block();
  struct thread *self = can_block ? sched_get_current() : NULL;

  if (!can_block || !self) {
    uint64_t spin_deadline = lapic_timer_get_ms() + 30000;
    for (;;) {
      hal_irq_state_t flags = hal_irq_save();
      spinlock_acquire(&drive->lock);
      if (drive->failed) {
        spinlock_release(&drive->lock);
        hal_irq_restore(flags);
        return -1;
      }
      if (!drive->port_busy && drive->non_ncq_waiters == 0 &&
          drive->ncq_inflight < drive->ncq_depth) {
        uint32_t n = drive->ncq_depth;
        for (uint32_t s = 0; s < n; s++) {
          if (__atomic_load_n(&drive->slot_state[s], __ATOMIC_ACQUIRE) ==
              AHCI_SLOT_FREE) {
            drive->slot_issued[s] = false;
            drive->slot_ncq[s] = true;
            drive->slot_owner[s] = sched_get_current();
            drive->slot_err_is[s] = 0;
            __atomic_store_n(&drive->slot_result[s], 0, __ATOMIC_RELEASE);
            __atomic_store_n(&drive->slot_state[s], AHCI_SLOT_BUSY,
                             __ATOMIC_RELEASE);
            drive->ncq_inflight++;
            spinlock_release(&drive->lock);
            hal_irq_restore(flags);
            return (int)s;
          }
        }
      }
      spinlock_release(&drive->lock);
      hal_irq_restore(flags);
      if (lapic_timer_get_ms() >= spin_deadline)
        return -1;
      tlb_shootdown_poll();
      vfs_rcu_poll();
      hal_cpu_relax();
    }
  }

  wait_queue_entry_t wqe = { .thread = self, .next = NULL };
  bool linked = false;
  int got_slot = -1;
  for (;;) {
    bool decided = false;
    hal_irq_state_t flags = hal_irq_save();
    spinlock_acquire(&drive->lock);
    if (drive->failed) {
      decided = true;
    } else if (!drive->port_busy && drive->non_ncq_waiters == 0 &&
               drive->ncq_inflight < drive->ncq_depth) {
      uint32_t n = drive->ncq_depth;
      for (uint32_t s = 0; s < n; s++) {
        if (__atomic_load_n(&drive->slot_state[s], __ATOMIC_ACQUIRE) ==
            AHCI_SLOT_FREE) {
          drive->slot_issued[s] = false;
          drive->slot_ncq[s] = true;
          drive->slot_owner[s] = self;
          drive->slot_err_is[s] = 0;
          __atomic_store_n(&drive->slot_result[s], 0, __ATOMIC_RELEASE);
          __atomic_store_n(&drive->slot_state[s], AHCI_SLOT_BUSY,
                           __ATOMIC_RELEASE);
          drive->ncq_inflight++;
          got_slot = (int)s;
          decided = true;
          break;
        }
      }
    }
    if (!decided) {
      if (!linked || !wqe.wq) {
        if (linked) /* see ahci_port_acquire() */
          wait_queue_remove(&drive->ncq_slot_wq, &wqe);
        wait_queue_add_tail(&drive->ncq_slot_wq, &wqe);
        linked = true;
      }
      self->wakeup_ticks = lapic_timer_get_ticks() + 5;
      self->state = THREAD_BLOCKED;
    }
    spinlock_release(&drive->lock);
    hal_irq_restore(flags);
    if (decided)
      break;
    sched_yield();
    self->wakeup_ticks = 0;
    self->state = THREAD_RUNNING;
  }
  if (linked)
    wait_queue_remove(&drive->ncq_slot_wq, &wqe);
  return got_slot;
}

void ahci_ncq_release_slot(struct ahci_drive *drive, int slot) {
  hal_irq_state_t flags = hal_irq_save();
  spinlock_acquire(&drive->lock);
  drive->slot_issued[slot] = false;
  drive->slot_issued_mask &= ~(1u << slot);
  drive->slot_ncq[slot] = false;
  drive->slot_owner[slot] = NULL;
  drive->slot_err_is[slot] = 0;
  __atomic_store_n(&drive->slot_result[slot], 0, __ATOMIC_RELEASE);
  __atomic_store_n(&drive->slot_state[slot], AHCI_SLOT_FREE, __ATOMIC_RELEASE);
  if (drive->ncq_inflight > 0)
    drive->ncq_inflight--;
  bool wake_drain = (drive->ncq_inflight == 0 && drive->non_ncq_waiters > 0);
  bool wake_ncq = !drive->port_busy && drive->non_ncq_waiters == 0;
  spinlock_release(&drive->lock);
  hal_irq_restore(flags);

  if (wake_drain)
    wait_queue_wake_all(&drive->ncq_drain_wq);
  if (wake_ncq)
    wait_queue_wake_one(&drive->ncq_slot_wq);
}

/* Program the command header and FIS for a slot without ringing SACT/CI yet.
 * Caller holds drive->lock. */
void ahci_program_slot_common(struct ahci_drive *drive, int slot,
                                     uint8_t command, int is_write, uint64_t lba,
                                     uint32_t sectors, bool is_ncq) {
  ahci_command_header_t *header = ahci_drive_header(drive, slot);
  ahci_command_table_t *table = ahci_drive_table(drive, slot);

  header->a = 0;
  header->p = 0;
  header->r = 0;
  header->b = 0;
  header->c = 0;
  header->pmp = 0;
  header->prdbc = 0;
  header->cfl = sizeof(fis_reg_h2d_t) / sizeof(uint32_t);
  header->w = is_write ? 1 : 0;

  fis_reg_h2d_t *cmdfis = (fis_reg_h2d_t *)(&table->cfis);
  cmdfis->fis_type = FIS_TYPE_REG_H2D;
  cmdfis->c = 1; // Command
  cmdfis->command = command;

  cmdfis->lba0 = (uint8_t)(lba & 0xFF);
  cmdfis->lba1 = (uint8_t)((lba >> 8) & 0xFF);
  cmdfis->lba2 = (uint8_t)((lba >> 16) & 0xFF);
  cmdfis->device =
      (command == ATA_CMD_FLUSH_CACHE || command == ATA_CMD_FLUSH_CACHE_EXT)
          ? 0
          : (1 << 6); // LBA mode

  cmdfis->lba3 = (uint8_t)((lba >> 24) & 0xFF);
  cmdfis->lba4 = (uint8_t)((lba >> 32) & 0xFF);
  cmdfis->lba5 = (uint8_t)((lba >> 40) & 0xFF);

  if (is_ncq) {
    cmdfis->featurel = (uint8_t)(sectors & 0xFF);
    cmdfis->featureh = (uint8_t)((sectors >> 8) & 0xFF);
    cmdfis->countl = (uint8_t)(slot << 3);
    cmdfis->counth = 0;
  } else {
    cmdfis->countl = sectors & 0xFF;
    cmdfis->counth = (sectors >> 8) & 0xFF;
  }

  drive->slot_issued_ms[slot] = lapic_timer_get_ms();
  drive->slot_issued[slot] = true;
  drive->slot_issued_mask |= (1u << slot);
}

/* Program the command header and FIS for a slot, then hand it to the HBA.
 * The caller must have set header->prdtl and filled the PRDT already.
 * Caller holds drive->lock. */
void ahci_start_slot_common(struct ahci_drive *drive, int slot,
                                   uint8_t command, int is_write, uint64_t lba,
                                   uint32_t sectors, bool is_ncq) {
  ahci_port_t *port = drive->port;
  ahci_program_slot_common(drive, slot, command, is_write, lba, sectors, is_ncq);

  /* PxIS is intentionally NOT cleared here: status bits are consumed by the
   * IRQ handler (under drive->lock) or by the waiter's CI/SACT poll. */
  __atomic_thread_fence(__ATOMIC_RELEASE);
  if (is_ncq)
    port->sact = 1u << slot;
  port->ci = 1u << slot;
}

/* AHCI 1.3.1 §6.2.2.1 port error recovery. Caller holds drive->port_busy. */
bool ahci_port_recover(struct ahci_drive *drive) {
  ahci_port_t *port = drive->port;
  bool can_block = ahci_can_block();

  if (__atomic_load_n(&drive->failed, __ATOMIC_ACQUIRE))
    return false;

  port->ie = 0;
  port->cmd &= ~(AHCI_CMD_ST | AHCI_CMD_ALPE | AHCI_CMD_ASP);
  port->sctl = (port->sctl & ~0x0F0Fu) | AHCI_SCTL_IPM_NONE;

  uint64_t deadline = lapic_timer_get_ms() + 1000;
  while (port->cmd & AHCI_CMD_CR) {
    if (lapic_timer_get_ms() >= deadline)
      break;
    ahci_pause(can_block);
  }
  bool cr_stuck = (port->cmd & AHCI_CMD_CR) != 0;

  port->serr = port->serr;
  port->is = port->is;
  if (ahci_hba)
    ahci_hba->is = (1u << drive->port_index);

  if (cr_stuck || (port->tfd & (AHCI_TFD_BSY | AHCI_TFD_DRQ | 0x01u))) {
    port->sctl = (port->sctl & ~0x0F0Fu) | AHCI_SCTL_IPM_NONE | 0x01u;
    uint64_t reset_end = lapic_timer_get_ms() + 2;
    while (lapic_timer_get_ms() < reset_end)
      ahci_pause(can_block);
    port->sctl = (port->sctl & ~0x0F0Fu) | AHCI_SCTL_IPM_NONE;

    deadline = lapic_timer_get_ms() + 2000;
    while ((port->ssts & 0x0Fu) != AHCI_PORT_DET_PRESENT) {
      if (lapic_timer_get_ms() >= deadline) {
        kprintf("[AHCI] port %d COMRESET link timeout (ssts=%08x)\n",
              drive->port_index, port->ssts);
        goto fail;
      }
      ahci_pause(can_block);
    }

    port->serr = port->serr;

    deadline = lapic_timer_get_ms() + AHCI_RESET_READY_MS;
    while (port->tfd & (AHCI_TFD_BSY | AHCI_TFD_DRQ)) {
      if (lapic_timer_get_ms() >= deadline) {
        kprintf("[AHCI] port %d stuck busy after COMRESET (tfd=%08x)\n",
              drive->port_index, port->tfd);
        goto fail;
      }
      ahci_pause(can_block);
    }

    if (port->cmd & AHCI_CMD_CR) {
      deadline = lapic_timer_get_ms() + 1000;
      while (port->cmd & AHCI_CMD_CR) {
        if (lapic_timer_get_ms() >= deadline) {
          kprintf("[AHCI] port %d CR stuck after COMRESET (cmd=%08x)\n",
                drive->port_index, port->cmd);
          goto fail;
        }
        ahci_pause(can_block);
      }
    }
  }

  port->serr = port->serr;
  port->is = port->is;
  if (ahci_hba)
    ahci_hba->is = (1u << drive->port_index);
  port->cmd |= AHCI_CMD_ST;
  port->ie = AHCI_PORT_IRQ_ENABLE;
  return true;

fail:
  spinlock_acquire(&drive->lock);
  drive->failed = true;
  spinlock_release(&drive->lock);
  wait_queue_wake_all(&drive->port_wq);
  return false;
}

/* AHCI 1.3.1 §5.5.1: wait for CI/SACT and BSY/DRQ to clear before ringing CI
 * for a non-queued command. Caller holds drive->port_busy. */
bool ahci_wait_tfd_ready(struct ahci_drive *drive, uint32_t timeout_ms) {
  ahci_port_t *port = drive->port;
  if (__atomic_load_n(&drive->failed, __ATOMIC_ACQUIRE))
    return false;

  if ((port->ci | port->sact) == 0 &&
      !(port->tfd & (AHCI_TFD_BSY | AHCI_TFD_DRQ)))
    return true;

  bool can_block = ahci_can_block();
  uint64_t deadline = lapic_timer_get_ms() + timeout_ms;
  while ((port->ci | port->sact) != 0 ||
         (port->tfd & (AHCI_TFD_BSY | AHCI_TFD_DRQ))) {
    if (__atomic_load_n(&drive->failed, __ATOMIC_ACQUIRE))
      return false;
    if (lapic_timer_get_ms() >= deadline) {
      kprintf("[AHCI] port %d TFD/CI stuck busy before issue (ci=%08x sact=%08x tfd=%08x)\n",
            drive->port_index, port->ci, port->sact, port->tfd);
      if (!ahci_port_recover(drive))
        return false;
      return (port->ci | port->sact) == 0 &&
             !(port->tfd & (AHCI_TFD_BSY | AHCI_TFD_DRQ));
    }
    ahci_pause(can_block);
  }
  return true;
}

/*
 * Wait for a slot to complete.
 *
 * The completion verdict lives in drive->slot_result[] and is recorded exactly
 * once: by the IRQ handler, or by this poll when no interrupt arrives.  The
 * waiter never changes slot ownership until it has consumed the verdict, so a
 * slot cannot be reallocated while a completion is outstanding.
 *
 * The first ~100k TSC cycles are spent in an adaptive spin (most commands
 * finish in microseconds); afterwards the thread blocks on the slot wait queue
 * with a short wakeup_ticks fallback so a lost interrupt degrades to periodic
 * CI polling instead of a 5-second hang.
 */
int ahci_wait_slot(struct ahci_drive *drive, int slot,
                          uint32_t timeout_ms) {
  ahci_port_t *port = drive->port;
  uint32_t bit = 1u << slot;
  struct thread *self = sched_get_current();
  wait_queue_entry_t wqe = { .thread = self, .next = NULL };
  uint64_t deadline = lapic_timer_get_ms() + timeout_ms;
  int result = AHCI_WAIT_ERROR;
  bool slept = false;
  bool slept_full = false;
  bool irq_due = false; /* completion seen; giving its interrupt a moment */
  uint64_t recheck_at = 0;
  bool is_ncq = drive->slot_ncq[slot];

  /* Blocking is only safe with interrupts enabled.  A caller that already
   * holds a spinlock runs with IF=0, and sleeping there would stall delivery
   * of the very completion IRQ we are waiting for, so those callers poll. */
  hal_irq_state_t iflags = hal_irq_save();
  hal_irq_restore(iflags);
  bool can_block = self && !self->is_idle && ahci_irq_active && (iflags & (1ULL << 9));

  /* Adaptive spin: cheap fast path in RAM when IRQs are active (no MMIO
   * VM-exit storm while QEMU's AHCI thread completes DMA). */
  if (can_block) {
    uint64_t spin_until = rdtsc() + 16000;
    while (rdtsc() < spin_until) {
      if (__atomic_load_n(&drive->slot_result[slot], __ATOMIC_ACQUIRE) != 0)
        break;
      hal_cpu_relax();
    }
  }

  for (;;) {
    int done = __atomic_load_n(&drive->slot_result[slot], __ATOMIC_ACQUIRE);
    if (done != 0) {
      result = done > 0 ? AHCI_WAIT_OK : AHCI_WAIT_ERROR;
      break;
    }

    /* Only touch MMIO CI/SACT/IS when polling (!can_block) or after a
     * wakeup_ticks fallback, to avoid MMIO exits on normal IRQ completions. */
    if (!can_block || slept) {
      uint32_t active = is_ncq ? (port->sact | port->ci) : port->ci;
      if (!(active & bit) || (port->is & AHCI_PXIS_FATAL_ERRORS)) {
        if (slept && ahci_irq_active &&
            __atomic_load_n(&ahci_irq_count, __ATOMIC_RELAXED) == 0 &&
            __atomic_add_fetch(&ahci_missed_irq_warned, 1, __ATOMIC_RELAXED) ==
                16) {
          kprintf("[WARN] AHCI: completion IRQ not arriving (mode=%u); using 1ms "
                "polled fallback\n",
                (unsigned)ahci_pci_irq.mode);
        }
        if (slept_full && !irq_due) {
          irq_due = true;
          goto sleep;
        }
        uint32_t wake_mask = 0;
        spinlock_acquire(&drive->lock);
        if (__atomic_load_n(&drive->slot_result[slot], __ATOMIC_ACQUIRE) == 0) {
          uint32_t is = port->is;
          if (is)
            wake_mask = ahci_reap_locked(drive, port, is);
          if (ahci_hba)
            ahci_hba->is = (1u << drive->port_index);
          bool err = (is & AHCI_PXIS_FATAL_ERRORS) || (port->tfd & 0x01u);
          if (err)
            drive->slot_err_is[slot] = is;
          int expected = 0;
          __atomic_compare_exchange_n(&drive->slot_result[slot], &expected,
                                      err ? -1 : 1, false, __ATOMIC_ACQ_REL,
                                      __ATOMIC_RELAXED);
          if (slept_full)
            ahci_note_lost_irq();
        }
        spinlock_release(&drive->lock);
        ahci_wake_slots(drive, wake_mask);
        continue;
      }
    }

    if (lapic_timer_get_ms() >= deadline) {
      uint32_t ci = port->ci;
      uint32_t sact = port->sact;
      uint32_t is = port->is;
      uint32_t tfd = port->tfd;
      uint32_t serr = port->serr;
      kprintf("[AHCI] command timeout slot=%d ncq=%d ci=%08x sact=%08x is=%08x tfd=%08x serr=%08x\n",
            slot, is_ncq ? 1 : 0, ci, sact, is, tfd, serr);
      if (is_ncq) {
        ahci_ncq_release_slot(drive, slot);
        if (!ahci_port_acquire(drive))
          return AHCI_WAIT_UNQUIESCED;
        bool ok = ahci_port_recover(drive);
        ahci_port_release(drive);
        return ok ? AHCI_WAIT_TIMEOUT : AHCI_WAIT_UNQUIESCED;
      }
      spinlock_acquire(&drive->lock);
      drive->slot_issued[slot] = false;
      drive->slot_issued_mask &= ~(1u << slot);
      drive->slot_ncq[slot] = false;
      drive->slot_owner[slot] = NULL;
      __atomic_store_n(&drive->slot_result[slot], 0, __ATOMIC_RELEASE);
      __atomic_store_n(&drive->slot_state[slot], AHCI_SLOT_FREE,
                       __ATOMIC_RELEASE);
      drive->slot_err_is[slot] = 0;
      spinlock_release(&drive->lock);
      return ahci_port_recover(drive) ? AHCI_WAIT_TIMEOUT
                                      : AHCI_WAIT_UNQUIESCED;
    }

    /* No scheduler context, IRQs unwired, or IRQs masked by a caller's
     * spinlock: poll. */
    if (!can_block) {
      tlb_shootdown_poll();
      vfs_rcu_poll();
      hal_cpu_relax();
      continue;
    }

  sleep:
    /* Block first, then link: a wake that lands between linking and the
     * state store must not be overwritten by a later THREAD_BLOCKED store. */
    hal_irq_state_t flags = hal_irq_save();
    recheck_at = lapic_timer_get_ticks() +
                 (irq_due ? AHCI_IRQ_GRACE_MS : ahci_recheck_ms());
    self->wakeup_ticks = recheck_at;
    self->state = THREAD_BLOCKED;
    wait_queue_add(&drive->slot_wq[slot], &wqe);
    hal_irq_restore(flags);
    if (__atomic_load_n(&drive->slot_result[slot], __ATOMIC_ACQUIRE) != 0) {
      self->wakeup_ticks = 0;
      self->state = THREAD_RUNNING;
      wait_queue_remove(&drive->slot_wq[slot], &wqe);
      continue;
    }
    slept = true;
    sched_yield();
    slept_full = lapic_timer_get_ticks() >= recheck_at;
    self->wakeup_ticks = 0;
    self->state = THREAD_RUNNING;
    wait_queue_remove(&drive->slot_wq[slot], &wqe);
  }

  /* Consume the verdict and release ownership atomically against alloc. */
  spinlock_acquire(&drive->lock);
  uint32_t err_is = drive->slot_err_is[slot];
  drive->slot_issued[slot] = false;
  drive->slot_issued_mask &= ~(1u << slot);
  drive->slot_ncq[slot] = false;
  drive->slot_owner[slot] = NULL;
  drive->slot_err_is[slot] = 0;
  __atomic_store_n(&drive->slot_result[slot], 0, __ATOMIC_RELEASE);
  __atomic_store_n(&drive->slot_state[slot], AHCI_SLOT_FREE, __ATOMIC_RELEASE);
  if (drive->port_owner_slot == slot)
    drive->port_owner_slot = -1;
  bool wake_drain = false;
  bool wake_ncq = false;
  if (is_ncq) {
    if (drive->ncq_inflight > 0)
      drive->ncq_inflight--;
    wake_drain = (drive->ncq_inflight == 0 && drive->non_ncq_waiters > 0);
    wake_ncq = !drive->port_busy && drive->non_ncq_waiters == 0;
  }
  spinlock_release(&drive->lock);

  if (wake_drain)
    wait_queue_wake_all(&drive->ncq_drain_wq);
  if (wake_ncq)
    wait_queue_wake_one(&drive->ncq_slot_wq);

  if (result == AHCI_WAIT_ERROR) {
    uint32_t cur_is = port->is | err_is;
    uint32_t tfd = port->tfd;
    uint32_t serr = port->serr;
    kprintf("[AHCI] command error slot=%d ncq=%d ci=%08x sact=%08x is=%08x tfd=%08x serr=%08x\n",
          slot, is_ncq ? 1 : 0, port->ci, port->sact, cur_is, tfd, serr);
    if ((tfd & (AHCI_TFD_BSY | AHCI_TFD_DRQ | 0x01u)) ||
        (cur_is & AHCI_PXIS_FATAL_ERRORS)) {
      if (is_ncq) {
        if (ahci_port_acquire(drive)) {
          ahci_port_recover(drive);
          ahci_port_release(drive);
        }
      } else {
        ahci_port_recover(drive);
      }
    }
  }

  return result;
}

/* DMA straight into a kernel buffer using scatter-gather PRDT entries.
 * `buf` must be word aligned. */
int ahci_io_direct(struct ahci_drive *drive, uint64_t lba,
                          uint32_t count, void *buf, int is_write) {
  uint64_t cr3;
  __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));

  while (count > 0) {
    uint32_t chunk =
        count > AHCI_MAX_SECTORS_PER_CMD ? AHCI_MAX_SECTORS_PER_CMD : count;
    uint32_t covered = 0;
    uint32_t sectors = 0;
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

        uint32_t entries = 0;
        covered =
            ahci_build_prdt(table, cr3, (uint64_t)buf, chunk * 512u, &entries);
        if (!covered || (covered & 511u)) {
          ahci_ncq_release_slot(drive, slot);
          static uint32_t prdt_fail;
          if (__atomic_add_fetch(&prdt_fail, 1, __ATOMIC_RELAXED) <= 8)
            kprintf("[AHCI] PRDT build failed: va=%llx bytes=%u covered=%u entries=%u\n",
                  (unsigned long long)(uintptr_t)buf, chunk * 512u, covered,
                  entries);
          return -1;
        }
        header->prdtl = entries;
        sectors = covered / 512u;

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
            is_write, lba, sectors, true);
        spinlock_release(&drive->lock);
        hal_irq_restore(flags);

        rc = ahci_wait_slot(drive, slot, AHCI_IO_TIMEOUT_MS);
        if (rc == AHCI_WAIT_OK)
          break;
        if ((rc != AHCI_WAIT_ERROR && rc != AHCI_WAIT_TIMEOUT) ||
            __atomic_load_n(&drive->failed, __ATOMIC_ACQUIRE))
          break;
      }

      if (rc != AHCI_WAIT_OK)
        return -1;

      lba += sectors;
      buf = (uint8_t *)buf + covered;
      count -= sectors;
      continue;
    }

    if (!ahci_port_acquire(drive))
      return -1;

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
      spinlock_release(&drive->lock);

      memset(table, 0, 128);

      uint32_t entries = 0;
      covered =
          ahci_build_prdt(table, cr3, (uint64_t)buf, chunk * 512u, &entries);
      if (!covered || (covered & 511u)) {
        spinlock_acquire(&drive->lock);
        drive->slot_issued[slot] = false;
        drive->slot_issued_mask &= ~(1u << slot);
        __atomic_store_n(&drive->slot_state[slot], AHCI_SLOT_FREE,
                         __ATOMIC_RELEASE);
        if (drive->port_owner_slot == slot)
          drive->port_owner_slot = -1;
        spinlock_release(&drive->lock);
        static uint32_t prdt_fail;
        if (__atomic_add_fetch(&prdt_fail, 1, __ATOMIC_RELAXED) <= 8)
          kprintf("[AHCI] PRDT build failed: va=%llx bytes=%u covered=%u entries=%u\n",
                (unsigned long long)(uintptr_t)buf, chunk * 512u, covered,
                entries);
        ahci_port_release(drive);
        return -1;
      }

      header->prdtl = entries;

      sectors = covered / 512u;
      spinlock_acquire(&drive->lock);
      if (drive->failed) {
        drive->slot_issued[slot] = false;
        drive->slot_issued_mask &= ~(1u << slot);
        __atomic_store_n(&drive->slot_state[slot], AHCI_SLOT_FREE,
                         __ATOMIC_RELEASE);
        if (drive->port_owner_slot == slot)
          drive->port_owner_slot = -1;
        spinlock_release(&drive->lock);
        rc = AHCI_WAIT_ERROR;
        break;
      }
      if (is_write)
        __atomic_store_n(&drive->has_writes, true, __ATOMIC_RELEASE);
      ahci_start_slot(drive, slot,
                      is_write ? ATA_CMD_WRITE_DMA_EX : ATA_CMD_READ_DMA_EX,
                      is_write, lba, sectors);
      spinlock_release(&drive->lock);

      rc = ahci_wait_slot(drive, slot, AHCI_IO_TIMEOUT_MS);
      if (rc == AHCI_WAIT_OK)
        break;
      if ((rc != AHCI_WAIT_ERROR && rc != AHCI_WAIT_TIMEOUT) ||
          __atomic_load_n(&drive->failed, __ATOMIC_ACQUIRE))
        break;
    }

    ahci_port_release(drive);

    if (rc != AHCI_WAIT_OK)
      return -1;

    lba += sectors;
    buf = (uint8_t *)buf + covered;
    count -= sectors;
  }

  return 0;
}
