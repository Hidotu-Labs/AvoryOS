#include "ahci_internal.h"
#define AHCI_PXIS_PCS (1u << 6)
#define AHCI_PXIS_PRCS (1u << 22)

_Static_assert(sizeof(ahci_command_table_t) == 4096,
               "AHCI command table must fit one 4096-byte page");

ahci_hba_mem_t *ahci_hba;
struct ahci_drive ahci_drives[32];
struct ahci_drive *ahci_port_drives[32];
int ahci_drive_count = 0;
bool ahci_irq_active = false;
struct pci_irq ahci_pci_irq;
volatile uint64_t ahci_irq_count = 0;
volatile uint32_t ahci_lost_irqs = 0;

void ahci_pause(bool can_block) {
  if (can_block) {
    struct thread *self = sched_get_current();
    if (self) {
      hal_irq_state_t flags = hal_irq_save();
      self->wakeup_ticks = lapic_timer_get_ticks() + 1;
      self->state = THREAD_SLEEPING;
      hal_irq_restore(flags);
      sched_yield();
      self->wakeup_ticks = 0;
      self->state = THREAD_RUNNING;
      return;
    }
  }
  tlb_shootdown_poll();
  vfs_rcu_poll();
  hal_cpu_relax();
}

/* Stop DMA before releasing memory named by a failed command table. */
bool quiesce_port(ahci_port_t *port) {
  bool can_block = ahci_can_block();
  port->cmd &= ~AHCI_CMD_ST;
  uint64_t deadline = lapic_timer_get_ms() + 1000;
  while (port->cmd & AHCI_CMD_CR) {
    if (lapic_timer_get_ms() >= deadline)
      return false;
    ahci_pause(can_block);
  }
  port->cmd &= ~AHCI_CMD_FRE;
  deadline = lapic_timer_get_ms() + 1000;
  while (port->cmd & AHCI_CMD_FR) {
    if (lapic_timer_get_ms() >= deadline)
      return false;
    ahci_pause(can_block);
  }
  return true;
}

bool port_rebase(ahci_port_t *port) {
  port->ie = 0;
  if (!quiesce_port(port))
    return false;

  /* Disable ALPM and Partial/Slumber link power transitions that cause
   * sporadic link drops on mobile Intel AHCI controllers. */
  port->cmd &= ~(AHCI_CMD_ALPE | AHCI_CMD_ASP);
  port->sctl = (port->sctl & ~0x0F0Fu) | AHCI_SCTL_IPM_NONE;

  // Command list offset: 1K per port
  void *phys_clb = pmm_alloc(); // alloc 1 page (4K) for simplicity
  if (!phys_clb)
    return false;
  memset((void *)((uint64_t)phys_clb + pmm_get_hhdm_offset()), 0, 1024);
  port->clb = (uint32_t)(uint64_t)phys_clb;
  port->clbu = (uint32_t)((uint64_t)phys_clb >> 32);

  // FIS offset: 256 bytes per port - just use the second KB of the same page
  uint64_t phys_fb = (uint64_t)phys_clb + 1024;
  memset((void *)(phys_fb + pmm_get_hhdm_offset()), 0, 256);
  port->fb = (uint32_t)phys_fb;
  port->fbu = (uint32_t)(phys_fb >> 32);

  // Command table offset: 4096 bytes per command table, 32 commands
  void *phys_ctba_pages[32];
  for (int i = 0; i < 32; i++) {
    phys_ctba_pages[i] = pmm_alloc();
    if (!phys_ctba_pages[i]) {
      for (int j = 0; j < i; j++)
        pmm_free(phys_ctba_pages[j]);
      pmm_free(phys_clb);
      return false;
    }
    memset((void *)((uint64_t)phys_ctba_pages[i] + pmm_get_hhdm_offset()), 0,
           4096);
  }

  ahci_command_header_t *cmdheader =
      (ahci_command_header_t *)((uint64_t)phys_clb + pmm_get_hhdm_offset());
  for (int i = 0; i < 32; i++) {
    cmdheader[i].prdtl = AHCI_PRDT_MAX_ENTRIES;
    uint64_t phys_ctba = (uint64_t)phys_ctba_pages[i];
    cmdheader[i].ctba = (uint32_t)phys_ctba;
    cmdheader[i].ctbau = (uint32_t)(phys_ctba >> 32);
  }

  /* quiesce_port proved CR/FR clear before changing DMA addresses. */
  port->serr = port->serr;
  port->is = port->is;
  port->cmd |= AHCI_CMD_FRE;
  uint64_t deadline = lapic_timer_get_ms() + 500;
  while (!(port->cmd & AHCI_CMD_FR)) {
    if (lapic_timer_get_ms() >= deadline) {
      kprintf("[AHCI] port FRE failed to activate FR (cmd=%08x)\n", port->cmd);
      port->cmd &= ~AHCI_CMD_FRE;
      if (!(port->cmd & AHCI_CMD_FR)) {
        pmm_free(phys_clb);
        for (int i = 0; i < 32; i++)
          pmm_free(phys_ctba_pages[i]);
      }
      return false;
    }
    hal_cpu_relax();
  }
  port->cmd |= AHCI_CMD_ST;
  return true;
}

/*
 * Fill PRDT entries for a physically scattered buffer.
 *
 * Walks the buffer page by page through the active page tables, coalescing
 * physically contiguous pages into single descriptors.  Each descriptor is
 * limited to 4 MiB (the 22-bit DBC field) and must not cross a 4 GiB physical
 * boundary.  The command table only has AHCI_PRDT_MAX_ENTRIES slots, so the
 * caller may need several commands for a large buffer.
 *
 * Returns the number of bytes covered, or 0 when a page is not mapped.  The
 * buffer needs only word alignment. If the descriptor budget runs out, trim
 * the tail to whole sectors so the next command can continue at that offset.
 */
static inline uint64_t ahci_virt_to_phys_fast(uint64_t *pml4, uint64_t va) {
  if (pmm_kernel_ptr_is_managed((const void *)va))
    return va - pmm_get_hhdm_offset();
  return vmm_virt_to_phys(pml4, va);
}

uint32_t ahci_build_prdt(ahci_command_table_t *table, uint64_t cr3,
                                uint64_t va, uint32_t max_bytes,
                                uint32_t *out_entries) {
  uint32_t covered = 0;
  uint32_t entries = 0;
  uint64_t cached_va = 0;
  uint64_t cached_phys = 0;

  while (covered < max_bytes && entries < AHCI_PRDT_MAX_ENTRIES) {
    uint64_t cur_va = va + covered;
    uint64_t phys = (cur_va == cached_va && cached_phys)
                        ? cached_phys
                        : ahci_virt_to_phys_fast((uint64_t *)cr3, cur_va);
    cached_va = 0;
    cached_phys = 0;
    if (!phys)
      return 0;

    uint32_t remaining = max_bytes - covered;
    uint32_t run = PAGE_SIZE - (uint32_t)(cur_va & (PAGE_SIZE - 1));
    if (run > remaining)
      run = remaining;

    /* Extend the descriptor across physically contiguous pages. */
    while (run < remaining && run < AHCI_PRDT_MAX_BYTES) {
      uint64_t end_phys = phys + run;
      if ((end_phys >> 32) != (phys >> 32))
        break; /* would cross a 4 GiB boundary */
      uint64_t next_phys =
          ahci_virt_to_phys_fast((uint64_t *)cr3, cur_va + run);
      if (next_phys != end_phys) {
        cached_va = cur_va + run;
        cached_phys = next_phys;
        break; /* physically discontiguous */
      }

      uint32_t step = PAGE_SIZE;
      if (step > remaining - run)
        step = remaining - run;
      if (step > AHCI_PRDT_MAX_BYTES - run)
        step = AHCI_PRDT_MAX_BYTES - run;
      run += step;
    }

    table->prdt_entry[entries].dba = (uint32_t)phys;
    table->prdt_entry[entries].dbau = (uint32_t)(phys >> 32);
    table->prdt_entry[entries].dbc = run - 1;
    table->prdt_entry[entries].i = 0;
    entries++;
    covered += run;
  }

  /* A heap buffer can start partway through a sector. At the PRDT limit,
   * keep only complete sectors and leave the tail for the next command. */
  uint32_t trim = covered & 511u;
  covered -= trim;
  while (trim && entries) {
    uint32_t bytes = table->prdt_entry[entries - 1].dbc + 1;
    if (bytes <= trim) {
      trim -= bytes;
      entries--;
    } else {
      table->prdt_entry[entries - 1].dbc -= trim;
      trim = 0;
    }
  }
  if (entries)
    table->prdt_entry[entries - 1].i = 1; /* interrupt on completion */
  *out_entries = entries;
  return covered;
}

/* HBA interrupt: wake waiters whose command slots have completed. */
/* Record the verdict of every finished command, not just the caller's own:
 * clearing the port status takes the completion of the others away from the
 * interrupt handler, and their waiters would sleep until their next recheck.
 * Caller holds drive->lock and wakes the returned slots after dropping it. */
uint32_t ahci_reap_locked(struct ahci_drive *drive, ahci_port_t *port,
                                 uint32_t is) {
  port->is = is; /* write-1-to-clear */
  if (is & (AHCI_PXIS_FATAL_ERRORS | AHCI_PXIS_INFS | AHCI_PXIS_PCS |
            AHCI_PXIS_PRCS))
    port->serr = port->serr;

  /* Read after the status is cleared: a command that ends from here on sets
   * the status again and brings its own interrupt. */
  bool error = (is & AHCI_PXIS_FATAL_ERRORS) || (port->tfd & 0x01u);
  uint32_t ci = port->ci;
  uint32_t sact = port->sact;
  uint32_t active = drive->ncq_supported ? (sact | ci) : ci;
  uint32_t check = error ? drive->slot_issued_mask
                         : (drive->slot_issued_mask & ~active);

  uint32_t wake_mask = 0;
  while (check) {
    uint32_t s = (uint32_t)__builtin_ctz(check);
    check &= check - 1;
    if (error)
      drive->slot_err_is[s] = is;

    /* Record the verdict exactly once; someone else may already have. */
    int expected = 0;
    if (__atomic_compare_exchange_n(&drive->slot_result[s], &expected,
                                    error ? -1 : 1, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_RELAXED))
      wake_mask |= (1u << s);
  }
  return wake_mask;
}

void ahci_irq_handler(struct registers *regs) {
  (void)regs;
  if (!ahci_hba)
    return;

  for (int iter = 0; iter < 32; iter++) {
    uint32_t hba_is = ahci_hba->is;
    if (!hba_is)
      break;

    __atomic_add_fetch(&ahci_irq_count, 1, __ATOMIC_RELAXED);

    for (int i = 0; i < 32; i++) {
      if (!(hba_is & (1u << i)))
        continue;

      ahci_port_t *port = &ahci_hba->ports[i];

      struct ahci_drive *drive = ahci_port_drives[i];
      if (!drive) {
        port->is = port->is;
        continue;
      }

      /* Serialize with the issue path, which holds this lock across
       * alloc-slot -> fill PRDT -> set CI.  Without it the handler can observe
       * a slot between BUSY and its CI bit and attribute a stale IS from the
       * previous command to the new one. */
      spinlock_acquire(&drive->lock);

      uint32_t is = port->is;
      if (!is) {
        spinlock_release(&drive->lock);
        continue;
      }
      uint32_t wake_mask = ahci_reap_locked(drive, port, is);
      spinlock_release(&drive->lock);
      ahci_wake_slots(drive, wake_mask);
    }

    ahci_hba->is = hba_is; /* clear handled global bits */
  }
}

/* Pick a free command slot.  Caller holds drive->lock. */
int ahci_alloc_slot(struct ahci_drive *drive) {
  uint32_t ncs = drive->num_slots ? drive->num_slots : 32u;
  if (ncs > 32u)
    ncs = 32u;
  for (uint32_t i = 0; i < ncs; i++) {
    if (__atomic_load_n(&drive->slot_state[i], __ATOMIC_ACQUIRE) ==
        AHCI_SLOT_BUSY)
      continue;
    drive->slot_issued[i] = false;
    drive->slot_issued_mask &= ~(1u << i);
    drive->slot_ncq[i] = false;
    __atomic_store_n(&drive->slot_result[i], 0, __ATOMIC_RELEASE);
    drive->slot_err_is[i] = 0;
    __atomic_store_n(&drive->slot_state[i], AHCI_SLOT_BUSY, __ATOMIC_RELEASE);
    return (int)i;
  }
  return -1;
}

/* Release hands the still-busy port to the oldest queued waiter instead of
 * clearing port_busy and waking it to race for the port. Under a stream of
 * page-cache reads a woken waiter otherwise loses to whoever runs first and
 * goes back to the tail; with a hard disk at ~10 ms per command the journal
 * owner could wait seconds for one write while every other writer waits on
 * the journal behind it. Runs under drive->lock and the port_wq lock. */
static void ahci_publish_port_grant(struct thread *next, void *arg) {
  ((struct ahci_drive *)arg)->port_grant = next;
}

/* Caller holds drive->lock. Keep the port busy while handing it to a waiter. */
static void ahci_port_handoff(struct ahci_drive *drive) {
  drive->port_grant = NULL;
  drive->port_busy = !drive->failed &&
      wait_queue_handoff(&drive->port_wq, ahci_publish_port_grant, drive);
}

void ahci_release_thread_grants(const struct thread *thread) {
  for (int i = 0; i < ahci_drive_count; i++) {
    struct ahci_drive *drive = &ahci_drives[i];
    if (__atomic_load_n(&drive->port_grant, __ATOMIC_RELAXED) != thread &&
        __atomic_load_n(&drive->port_owner, __ATOMIC_RELAXED) != thread &&
        __atomic_load_n(&drive->ncq_inflight, __ATOMIC_RELAXED) == 0)
      continue;
    hal_irq_state_t flags = hal_irq_save();
    spinlock_acquire(&drive->lock);
    /* Reaping a waiter can happen between the handoff and its first run.
     * A reservation can be passed on without changing any DMA state. */
    if (drive->port_grant == thread) {
      ahci_port_handoff(drive);
    } else if (drive->port_busy && drive->port_owner == thread) {
      /* Forced exit_group can reap a sibling thread while it owns the port
       * (e.g. blocked in ahci_wait_slot). Quiesce any in-flight DMA before
       * releasing the slot and handing off port ownership. */
      drive->port_owner = sched_get_current();
      int slot = drive->port_owner_slot;
      spinlock_release(&drive->lock);
      hal_irq_restore(flags);

      ahci_wait_tfd_ready(drive, AHCI_IO_TIMEOUT_MS);

      flags = hal_irq_save();
      spinlock_acquire(&drive->lock);
      if (slot >= 0 && slot < 32) {
        drive->slot_issued[slot] = false;
        drive->slot_issued_mask &= ~(1u << slot);
        drive->slot_ncq[slot] = false;
        drive->slot_owner[slot] = NULL;
        drive->slot_err_is[slot] = 0;
        __atomic_store_n(&drive->slot_result[slot], 0, __ATOMIC_RELEASE);
        __atomic_store_n(&drive->slot_state[slot], AHCI_SLOT_FREE,
                         __ATOMIC_RELEASE);
      }
      drive->port_owner = NULL;
      drive->port_owner_slot = -1;
      bool failed = drive->failed;
      ahci_port_handoff(drive);
      bool wake_ncq = !drive->port_busy && drive->non_ncq_waiters == 0;
      spinlock_release(&drive->lock);
      hal_irq_restore(flags);
      if (failed)
        wait_queue_wake_all(&drive->port_wq);
      if (wake_ncq)
        wait_queue_wake_all(&drive->ncq_slot_wq);
      continue;
    }
    /* Reap any NCQ slots owned by a forcibly exited thread. */
    for (int s = 0; s < 32; s++) {
      if (__atomic_load_n(&drive->slot_state[s], __ATOMIC_ACQUIRE) ==
              AHCI_SLOT_BUSY &&
          drive->slot_ncq[s] && drive->slot_owner[s] == thread) {
        drive->slot_owner[s] = sched_get_current();
        bool issued = drive->slot_issued[s];
        spinlock_release(&drive->lock);
        hal_irq_restore(flags);

        if (issued) {
          ahci_port_t *port = drive->port;
          uint32_t bit = 1u << s;
          uint64_t deadline = lapic_timer_get_ms() + AHCI_IO_TIMEOUT_MS;
          while (((port->sact | port->ci) & bit) &&
                 !__atomic_load_n(&drive->failed, __ATOMIC_ACQUIRE) &&
                 lapic_timer_get_ms() < deadline) {
            ahci_pause(ahci_can_block());
          }
        }

        flags = hal_irq_save();
        spinlock_acquire(&drive->lock);
        drive->slot_issued[s] = false;
        drive->slot_issued_mask &= ~(1u << s);
        drive->slot_ncq[s] = false;
        drive->slot_owner[s] = NULL;
        drive->slot_err_is[s] = 0;
        __atomic_store_n(&drive->slot_result[s], 0, __ATOMIC_RELEASE);
        __atomic_store_n(&drive->slot_state[s], AHCI_SLOT_FREE,
                         __ATOMIC_RELEASE);
        if (drive->ncq_inflight > 0)
          drive->ncq_inflight--;
        bool wake_drain =
            (drive->ncq_inflight == 0 && drive->non_ncq_waiters > 0);
        bool wake_ncq = !drive->port_busy && drive->non_ncq_waiters == 0;
        spinlock_release(&drive->lock);
        hal_irq_restore(flags);
        if (wake_drain)
          wait_queue_wake_all(&drive->ncq_drain_wq);
        if (wake_ncq)
          wait_queue_wake_all(&drive->ncq_slot_wq);
        flags = hal_irq_save();
        spinlock_acquire(&drive->lock);
      }
    }
    spinlock_release(&drive->lock);
    hal_irq_restore(flags);
  }
}

/* Who holds the port of drive `index`, for the hang report. The slot owners
 * show whether the disk is slow (hw=1, the command is still in the HBA) or a
 * thread does not give its slot back (hw=0). */
bool ahci_describe(int index, char *buf, size_t size) {
  if (index < 0 || index >= ahci_drive_count || !size)
    return false;
  struct ahci_drive *drive = &ahci_drives[index];
  buf[0] = 0;
  if (!drive->port)
    return true;
  hal_irq_state_t flags = hal_irq_save();
  if (!spinlock_try_acquire(&drive->lock)) {
    hal_irq_restore(flags);
    snprintf(buf, size, "%s: drive lock is taken", drive->blkdev.name);
    return true;
  }
  uint64_t now = lapic_timer_get_ms();
  uint32_t hw = drive->port->sact | drive->port->ci;
  int used = snprintf(
      buf, size, "%s: busy=%u owner=%u grant=%u waiters=%u ncq=%u hw=%08x tfd=%x",
      drive->blkdev.name, (unsigned)drive->port_busy,
      drive->port_owner ? drive->port_owner->tid : 0,
      drive->port_grant ? drive->port_grant->tid : 0, drive->non_ncq_waiters,
      drive->ncq_inflight, hw, drive->port->tfd);
  for (int s = 0, shown = 0; s < 32 && shown < 4; s++) {
    const struct thread *t = drive->slot_owner[s];
    if (drive->slot_state[s] != AHCI_SLOT_BUSY || !t || used < 0 ||
        (size_t)used >= size)
      continue;
    used += snprintf(buf + used, size - (size_t)used,
                     " [slot%d tid=%u '%s' state=%u hw=%u %llums]", s, t->tid,
                     t->comm, (unsigned)t->state, (hw >> s) & 1u,
                     drive->slot_issued[s]
                         ? (unsigned long long)(now - drive->slot_issued_ms[s])
                         : 0ULL);
    shown++;
  }
  spinlock_release(&drive->lock);
  hal_irq_restore(flags);
  return true;
}

/* Acquire exclusive port ownership for non-NCQ commands and recovery. */
bool ahci_port_acquire(struct ahci_drive *drive) {
  bool can_block = ahci_can_block();
  struct thread *self = can_block ? sched_get_current() : NULL;

  if (!can_block || !self) {
    uint64_t spin_deadline = lapic_timer_get_ms() + 30000;
    hal_irq_state_t flags = hal_irq_save();
    spinlock_acquire(&drive->lock);
    drive->non_ncq_waiters++;
    spinlock_release(&drive->lock);
    hal_irq_restore(flags);

    for (;;) {
      flags = hal_irq_save();
      spinlock_acquire(&drive->lock);
      bool failed = drive->failed;
      bool got = !failed && !drive->port_busy && drive->ncq_inflight == 0;
      if (got) {
        drive->port_busy = true;
        drive->port_owner = sched_get_current();
        drive->port_owner_slot = -1;
        drive->non_ncq_waiters--;
      } else if (failed) {
        drive->non_ncq_waiters--;
      }
      bool wake_ncq =
          failed && !drive->port_busy && drive->non_ncq_waiters == 0;
      spinlock_release(&drive->lock);
      hal_irq_restore(flags);
      if (wake_ncq)
        wait_queue_wake_all(&drive->ncq_slot_wq);
      if (failed)
        return false;
      if (got) {
        sched_critical_enter();
        return true;
      }
      if (lapic_timer_get_ms() >= spin_deadline) {
        flags = hal_irq_save();
        spinlock_acquire(&drive->lock);
        if (drive->non_ncq_waiters > 0)
          drive->non_ncq_waiters--;
        wake_ncq = !drive->port_busy && drive->non_ncq_waiters == 0;
        spinlock_release(&drive->lock);
        hal_irq_restore(flags);
        if (wake_ncq)
          wait_queue_wake_all(&drive->ncq_slot_wq);
        return false;
      }
      tlb_shootdown_poll();
      vfs_rcu_poll();
      hal_cpu_relax();
    }
  }

  /* Queue once and keep the place across the 5-tick safety wakes, so a
   * spurious wake never sends this waiter back to the tail. Raise priority
   * before queuing: a reserved port also blocks the next journal writer.
   *
   * A wake takes the entry off the queue but leaves it on this thread's own
   * entry list. Adding it again without wait_queue_remove() links it to itself
   * there, and the list then points into this stack frame after we return. */
  sched_critical_enter();
  wait_queue_entry_t wqe = { .thread = self, .next = NULL };
  wait_queue_entry_t drain_wqe = { .thread = self, .next = NULL };
  bool linked = false;
  bool drain_linked = false;
  bool got = false;
  bool accounted = false;
  for (;;) {
    bool decided = true;
    hal_irq_state_t flags = hal_irq_save();
    spinlock_acquire(&drive->lock);
    if (!accounted) {
      drive->non_ncq_waiters++;
      accounted = true;
    }
    if (drive->port_grant == self && drive->ncq_inflight == 0) {
      /* Handed over by release with port_busy still set. Taken even if the
       * drive failed meanwhile: the caller notices and releases it. */
      drive->port_grant = NULL;
      drive->port_owner = self;
      drive->port_owner_slot = -1;
      drive->non_ncq_waiters--;
      got = true;
    } else if (drive->failed) {
      drive->non_ncq_waiters--;
      got = false;
    } else if (!drive->port_busy && drive->ncq_inflight == 0) {
      drive->port_busy = true;
      drive->port_owner = self;
      drive->port_owner_slot = -1;
      drive->non_ncq_waiters--;
      got = true;
    } else {
      decided = false;
      if (!drive->port_busy && drive->ncq_inflight > 0) {
        if (!drain_linked || !drain_wqe.wq) {
          if (drain_linked)
            wait_queue_remove(&drive->ncq_drain_wq, &drain_wqe);
          wait_queue_add_tail(&drive->ncq_drain_wq, &drain_wqe);
          drain_linked = true;
        }
      } else {
        if (!linked || !wqe.wq) {
          if (linked)
            wait_queue_remove(&drive->port_wq, &wqe);
          wait_queue_add_tail(&drive->port_wq, &wqe);
          linked = true;
        }
      }
      self->wakeup_ticks = lapic_timer_get_ticks() + 5;
      self->state = THREAD_BLOCKED;
    }
    bool wake_ncq = decided && !got && !drive->port_busy &&
                    drive->non_ncq_waiters == 0;
    spinlock_release(&drive->lock);
    hal_irq_restore(flags);
    if (wake_ncq)
      wait_queue_wake_all(&drive->ncq_slot_wq);
    if (decided)
      break;
    sched_yield();
    self->wakeup_ticks = 0;
    self->state = THREAD_RUNNING;
  }
  if (linked)
    wait_queue_remove(&drive->port_wq, &wqe);
  if (drain_linked)
    wait_queue_remove(&drive->ncq_drain_wq, &drain_wqe);
  if (!got)
    sched_critical_exit();
  return got;
}

void ahci_port_release(struct ahci_drive *drive) {
  hal_irq_state_t flags = hal_irq_save();
  spinlock_acquire(&drive->lock);
  bool failed = drive->failed;
  drive->port_owner = NULL;
  drive->port_owner_slot = -1;
  ahci_port_handoff(drive);
  bool wake_ncq = !drive->port_busy && drive->non_ncq_waiters == 0;
  spinlock_release(&drive->lock);
  hal_irq_restore(flags);

  if (failed)
    wait_queue_wake_all(&drive->port_wq);
  if (wake_ncq)
    wait_queue_wake_all(&drive->ncq_slot_wq);
  sched_critical_exit();
}
