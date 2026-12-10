#include "drivers/storage/ahci.h"
#include "arch/uaccess.h"
#include "cpu/irq.h"
#include "hal/hal.h"
#include "apic/lapic_timer.h"
#include "console/console.h"
#include "console/klog.h"
#include "drivers/pci/pci.h"
#include "drivers/pci/pci_irq.h"
#include "drivers/storage/block.h"
#include "lib/string.h"
#include "lib/tsc.h"
#include "lock/spinlock.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "sched/sched.h"
#include "sched/wait.h"
#include "smp/cpu.h"
#include "drivers/manager/device.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ATA_CMD_READ_DMA_EX 0x25
#define ATA_CMD_WRITE_DMA_EX 0x35
#define ATA_CMD_IDENTIFY 0xEC
#define ATA_CMD_FLUSH_CACHE 0xE7
#define ATA_CMD_FLUSH_CACHE_EXT 0xEA
#define ATA_CMD_SET_FEATURES 0xEF
#define ATA_SETFEAT_ENABLE_APM 0x05

// Private structures

struct ahci_drive {
  ahci_port_t *port;
  bool present;
  uint64_t total_sectors;
  char model[41];
  bool failed; /* Fail-stop after an uncertain command; never risk a later write. */
  bool port_busy;
  /* A reservation only. The recipient has not issued a command yet. */
  const struct thread *port_grant;
  bool has_writes;
  bool supports_flush_ext;
  bool supports_flush;
  /* IDENTIFY words 83/86/91 (APM), 82/85 (write cache), 217 (rotation). */
  bool apm_supported;
  bool apm_enabled;
  uint8_t apm_level;
  bool wcache_supported;
  bool wcache_enabled;
  uint16_t rotation_rate; /* 0 unreported, 1 non-rotational, else RPM */
  uint32_t num_slots;
  struct block_device blkdev;
  spinlock_t lock; // Serializes slot ownership, issue and IRQ completion
  int port_index;
  /* Slot ownership (FREE/BUSY), changed only under drive->lock.  The thread
   * that issued the command is the only one that ever frees its slot. */
  volatile uint32_t slot_state[32];
  /* Per-command verdict: 0 pending, 1 done, -1 error.  Recorded exactly once
   * with a compare-exchange so a late IRQ cannot overwrite the result a waiter
   * already observed. */
  volatile int slot_result[32];
  volatile uint32_t slot_err_is[32];
  wait_queue_t slot_wq[32]; /* per-slot completion waiters */
  wait_queue_t port_wq;     /* serializes non-NCQ port access */
};

#define AHCI_SLOT_FREE 0u
#define AHCI_SLOT_BUSY 1u

/* PxIS / PxIE bits we care about. */
#define AHCI_PXIS_DHRS (1u << 0)
#define AHCI_PXIS_PSS (1u << 1)
#define AHCI_PXIS_DSS (1u << 2)
#define AHCI_PXIS_SDBS (1u << 3)
#define AHCI_PXIS_PCS (1u << 6)
#define AHCI_PXIS_PRCS (1u << 22)
#define AHCI_PXIS_OFS (1u << 24)
#define AHCI_PXIS_INFS (1u << 26)
#define AHCI_PXIS_IFS (1u << 27)
#define AHCI_PXIS_HBDS (1u << 28)
#define AHCI_PXIS_HBFS (1u << 29)
#define AHCI_PXIS_TFES (1u << 30)

#define AHCI_PXIS_FATAL_ERRORS                                                 \
  (AHCI_PXIS_TFES | AHCI_PXIS_HBDS | AHCI_PXIS_HBFS | AHCI_PXIS_IFS |          \
   AHCI_PXIS_OFS)

#define AHCI_PORT_IRQ_ENABLE                                                    \
  (AHCI_PXIS_DHRS | AHCI_PXIS_PSS | AHCI_PXIS_DSS | AHCI_PXIS_SDBS |           \
   AHCI_PXIS_OFS | AHCI_PXIS_INFS | AHCI_PXIS_IFS | AHCI_PXIS_HBDS |           \
   AHCI_PXIS_HBFS | AHCI_PXIS_TFES)

#define AHCI_TFD_BSY (1u << 7)
#define AHCI_TFD_DRQ (1u << 3)
#define AHCI_CMD_ALPE (1u << 26)
#define AHCI_CMD_ASP (1u << 27)
#define AHCI_SCTL_IPM_NONE 0x0300u       /* disallow Partial and Slumber states */
#define AHCI_MAX_SECTORS_PER_CMD 8192u /* per command: 4 MiB */
/* A laptop hard disk leaving standby spins up for 5-10 s before it answers a
 * single read or write. A shorter timeout turns that into a COMRESET, which
 * restarts the spin-up, and repeated recoveries end with the port failed.
 * Keep Linux libata's 30 s command timeout. */
#define AHCI_IO_TIMEOUT_MS 30000u
#define AHCI_IO_MAX_RETRIES 5
#define AHCI_FLUSH_TIMEOUT_MS 30000u
/* After COMRESET a spinning disk stays BSY until it is up to speed. */
#define AHCI_RESET_READY_MS 15000u

/* Wait results. */
#define AHCI_WAIT_OK 0
#define AHCI_WAIT_ERROR (-1)
#define AHCI_WAIT_TIMEOUT (-2)     /* command wedged, port quiesced */
#define AHCI_WAIT_UNQUIESCED (-3)  /* HBA may still own the buffer */

_Static_assert(sizeof(ahci_command_table_t) == 256,
               "AHCI command table must fit the 256-byte command slot");

static ahci_hba_mem_t *hba;
static struct ahci_drive ahci_drives[32];
static int ahci_drive_count = 0;
static bool ahci_irq_active = false;
static struct pci_irq ahci_pci_irq;
static volatile uint64_t ahci_irq_count = 0;
static volatile uint32_t ahci_missed_irq_warned = 0;
static uint16_t ahci_pm_saved_command;
static bool ahci_pm_suspended;

// Helpers

static void print_uint64(uint64_t num) {
  if (num == 0) {
    console_putchar('0');
    return;
  }
  char buf[20];
  int i = 0;
  while (num > 0) {
    buf[i++] = '0' + (num % 10);
    num /= 10;
  }
  while (i > 0) {
    console_putchar(buf[--i]);
  }
}

// AHCI Control

static uint32_t ahci_hba_num_slots(void) {
  if (!hba)
    return 32u;
  uint32_t ncs = ((hba->cap >> 8) & 0x1Fu) + 1u;
  return ncs > 32u ? 32u : ncs;
}

static int find_cmdslot(ahci_port_t *port, uint32_t num_slots) {
  // If not set, bit isn't set in SACT and CI
  uint32_t slots = (port->sact | port->ci);
  if (num_slots == 0 || num_slots > 32u)
    num_slots = 32u;
  for (uint32_t i = 0; i < num_slots; i++) {
    if ((slots & (1u << i)) == 0)
      return (int)i;
  }
  return -1;
}

static bool ahci_can_block(void) {
  struct thread *self = sched_get_current();
  if (!self || self->is_idle)
    return false;
  hal_irq_state_t iflags = hal_irq_save();
  hal_irq_restore(iflags);
  return (iflags & (1ULL << 9)) != 0;
}

static void ahci_pause(bool can_block) {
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
static bool quiesce_port(ahci_port_t *port) {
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

static bool port_rebase(ahci_port_t *port) {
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

  // Command table offset: 256 bytes per command table, 32 commands
  // We need 256 * 32 = 8K per port. Alloc 2 pages.
  void *phys_ctba_base = pmm_alloc_blocks(2);
  if (!phys_ctba_base) {
    pmm_free(phys_clb);
    return false;
  }
  memset((void *)((uint64_t)phys_ctba_base + pmm_get_hhdm_offset()), 0, 8192);

  ahci_command_header_t *cmdheader =
      (ahci_command_header_t *)((uint64_t)phys_clb + pmm_get_hhdm_offset());
  for (int i = 0; i < 32; i++) {
    cmdheader[i].prdtl =
        8; // Max 8 PRDT entries per command slot for our static struct size
    uint64_t phys_ctba = (uint64_t)phys_ctba_base + (256 * i);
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
        pmm_free_blocks(phys_ctba_base, 2);
      }
      return false;
    }
    hal_cpu_relax();
  }
  port->cmd |= AHCI_CMD_ST;
  return true;
}

// AHCI Command IO

static ahci_command_header_t *ahci_command_header(ahci_port_t *port, int slot) {
  uint64_t clb_addr = ((uint64_t)port->clbu << 32) | port->clb;
  return &((ahci_command_header_t *)(clb_addr + pmm_get_hhdm_offset()))[slot];
}

static ahci_command_table_t *ahci_command_table(ahci_command_header_t *header) {
  uint64_t ctba_addr = ((uint64_t)header->ctbau << 32) | header->ctba;
  return (ahci_command_table_t *)(ctba_addr + pmm_get_hhdm_offset());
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
static uint32_t ahci_build_prdt(ahci_command_table_t *table, uint64_t cr3,
                                uint64_t va, uint32_t max_bytes,
                                uint32_t *out_entries) {
  uint32_t covered = 0;
  uint32_t entries = 0;

  while (covered < max_bytes && entries < AHCI_PRDT_MAX_ENTRIES) {
    uint64_t cur_va = va + covered;
    uint64_t phys = vmm_virt_to_phys((uint64_t *)cr3, cur_va);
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
      if (vmm_virt_to_phys((uint64_t *)cr3, cur_va + run) != end_phys)
        break; /* physically discontiguous */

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
static void ahci_irq_handler(struct registers *regs) {
  (void)regs;
  if (!hba)
    return;

  for (int iter = 0; iter < 32; iter++) {
    uint32_t hba_is = hba->is;
    if (!hba_is)
      break;

    __atomic_add_fetch(&ahci_irq_count, 1, __ATOMIC_RELAXED);

    for (int i = 0; i < 32; i++) {
      if (!(hba_is & (1u << i)))
        continue;

      ahci_port_t *port = &hba->ports[i];

      struct ahci_drive *drive = NULL;
      for (int d = 0; d < ahci_drive_count; d++) {
        if (ahci_drives[d].port_index == i) {
          drive = &ahci_drives[d];
          break;
        }
      }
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
      port->is = is; /* write-1-to-clear */
      if (is & (AHCI_PXIS_FATAL_ERRORS | AHCI_PXIS_INFS | AHCI_PXIS_PCS |
                AHCI_PXIS_PRCS))
        port->serr = port->serr;

      bool error = (is & AHCI_PXIS_FATAL_ERRORS) || (port->tfd & 0x01u);
      uint32_t ci = port->ci;
      uint32_t ncs = drive->num_slots ? drive->num_slots : 32u;
      if (ncs > 32u)
        ncs = 32u;

      uint32_t wake_mask = 0;
      for (uint32_t s = 0; s < ncs; s++) {
        if (__atomic_load_n(&drive->slot_state[s], __ATOMIC_ACQUIRE) !=
            AHCI_SLOT_BUSY)
          continue;
        if (!error && (ci & (1u << s)))
          continue; /* hardware still owns this slot */

        if (error)
          drive->slot_err_is[s] = is;

        /* Record the verdict exactly once; the waiter may already have polled
         * CI and set it itself. */
        int expected = 0;
        __atomic_compare_exchange_n(&drive->slot_result[s], &expected,
                                    error ? -1 : 1, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_RELAXED);
        wake_mask |= (1u << s);
      }

      spinlock_release(&drive->lock);

      for (uint32_t s = 0; s < ncs; s++) {
        if (wake_mask & (1u << s))
          wait_queue_wake_all(&drive->slot_wq[s]);
      }
    }

    hba->is = hba_is; /* clear handled global bits */
  }
}

/* Pick a free command slot.  Caller holds drive->lock. */
static int ahci_alloc_slot(struct ahci_drive *drive) {
  ahci_port_t *port = drive->port;
  uint32_t hw_busy = port->sact | port->ci;
  uint32_t ncs = drive->num_slots ? drive->num_slots : 32u;
  if (ncs > 32u)
    ncs = 32u;
  for (uint32_t i = 0; i < ncs; i++) {
    if ((__atomic_load_n(&drive->slot_state[i], __ATOMIC_ACQUIRE) ==
         AHCI_SLOT_BUSY) ||
        (hw_busy & (1u << i)))
      continue;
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
    hal_irq_state_t flags = hal_irq_save();
    spinlock_acquire(&drive->lock);
    /* Reaping a waiter can happen between the handoff and its first run.
     * A reservation can be passed on without changing any DMA state. */
    if (drive->port_grant == thread)
      ahci_port_handoff(drive);
    spinlock_release(&drive->lock);
    hal_irq_restore(flags);
  }
}

/* Acquire exclusive port ownership for non-NCQ commands and recovery. */
static bool ahci_port_acquire(struct ahci_drive *drive) {
  bool can_block = ahci_can_block();
  struct thread *self = can_block ? sched_get_current() : NULL;

  if (!can_block || !self) {
    uint64_t spin_deadline = lapic_timer_get_ms() + 30000;
    for (;;) {
      hal_irq_state_t flags = hal_irq_save();
      spinlock_acquire(&drive->lock);
      bool failed = drive->failed;
      bool got = !failed && !drive->port_busy;
      if (got)
        drive->port_busy = true;
      spinlock_release(&drive->lock);
      hal_irq_restore(flags);
      if (failed)
        return false;
      if (got) {
        sched_critical_enter();
        return true;
      }
      if (lapic_timer_get_ms() >= spin_deadline)
        return false;
      tlb_shootdown_poll();
      vfs_rcu_poll();
      hal_cpu_relax();
    }
  }

  /* Queue once and keep the place across the 5-tick safety wakes, so a
   * spurious wake never sends this waiter back to the tail. Raise priority
   * before queuing: a reserved port also blocks the next journal writer. */
  sched_critical_enter();
  wait_queue_entry_t wqe = { .thread = self, .next = NULL };
  bool linked = false;
  bool got = false;
  for (;;) {
    bool decided = true;
    hal_irq_state_t flags = hal_irq_save();
    spinlock_acquire(&drive->lock);
    if (drive->port_grant == self) {
      /* Handed over by release with port_busy still set. Taken even if the
       * drive failed meanwhile: the caller notices and releases it. */
      drive->port_grant = NULL;
      got = true;
    } else if (drive->failed) {
      got = false;
    } else if (!drive->port_busy) {
      drive->port_busy = true;
      got = true;
    } else {
      decided = false;
      /* Release unlinks under drive->lock when it grants, and a failed
       * drive's wake_all is handled above, so wq == NULL means re-queue. */
      if (!linked || !wqe.wq) {
        wait_queue_add_tail(&drive->port_wq, &wqe);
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
    wait_queue_remove(&drive->port_wq, &wqe);
  if (!got)
    sched_critical_exit();
  return got;
}

static void ahci_port_release(struct ahci_drive *drive) {
  hal_irq_state_t flags = hal_irq_save();
  spinlock_acquire(&drive->lock);
  bool failed = drive->failed;
  ahci_port_handoff(drive);
  spinlock_release(&drive->lock);
  hal_irq_restore(flags);

  if (failed)
    wait_queue_wake_all(&drive->port_wq);
  sched_critical_exit();
}

/* Program the command header and FIS for a slot, then hand it to the HBA.
 * The caller must have set header->prdtl and filled the PRDT already.
 * Caller holds drive->lock. */
static void ahci_start_slot(ahci_port_t *port, int slot, uint8_t command,
                            int is_write, uint64_t lba, uint32_t sectors) {
  ahci_command_header_t *header = ahci_command_header(port, slot);
  ahci_command_table_t *table = ahci_command_table(header);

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

  cmdfis->countl = sectors & 0xFF;
  cmdfis->counth = (sectors >> 8) & 0xFF;

  /* PxIS is intentionally NOT cleared here: status bits are consumed by the
   * IRQ handler (under drive->lock) or by the waiter's CI poll.  Clearing them
   * at issue time can discard another in-flight command's error status and
   * make a failed transfer look successful. */
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  port->ci = 1u << slot;
}

/* AHCI 1.3.1 §6.2.2.1 port error recovery. Caller holds drive->port_busy. */
static bool ahci_port_recover(struct ahci_drive *drive) {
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
  if (hba)
    hba->is = (1u << drive->port_index);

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
  if (hba)
    hba->is = (1u << drive->port_index);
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
static bool ahci_wait_tfd_ready(struct ahci_drive *drive, uint32_t timeout_ms) {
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
static int ahci_wait_slot(struct ahci_drive *drive, int slot,
                          uint32_t timeout_ms) {
  ahci_port_t *port = drive->port;
  uint32_t bit = 1u << slot;
  struct thread *self = sched_get_current();
  wait_queue_entry_t wqe = { .thread = self, .next = NULL };
  uint64_t deadline = lapic_timer_get_ms() + timeout_ms;
  int result = AHCI_WAIT_ERROR;
  bool slept = false;

  /* Blocking is only safe with interrupts enabled.  A caller that already
   * holds a spinlock runs with IF=0, and sleeping there would stall delivery
   * of the very completion IRQ we are waiting for, so those callers poll. */
  hal_irq_state_t iflags = hal_irq_save();
  hal_irq_restore(iflags);
  bool can_block = self && !self->is_idle && ahci_irq_active && (iflags & (1ULL << 9));

  /* Adaptive spin: cheap fast path for quick completions. */
  uint64_t spin_until = rdtsc() + 100000;
  while (rdtsc() < spin_until) {
    if (__atomic_load_n(&drive->slot_result[slot], __ATOMIC_ACQUIRE) != 0)
      break;
    if (!(port->ci & bit) || (port->is & AHCI_PXIS_FATAL_ERRORS))
      break; /* resolved by the loop below */
    hal_cpu_relax();
  }

  for (;;) {
    int done = __atomic_load_n(&drive->slot_result[slot], __ATOMIC_ACQUIRE);
    if (done != 0) {
      result = done > 0 ? AHCI_WAIT_OK : AHCI_WAIT_ERROR;
      break;
    }

    /* CI polling also covers a missing/misrouted interrupt and fatal errors
     * where AHCI leaves PxCI bit set until PxCMD.ST is cleared. */
    if (!(port->ci & bit) || (port->is & AHCI_PXIS_FATAL_ERRORS)) {
      if (slept && ahci_irq_active &&
          __atomic_load_n(&ahci_irq_count, __ATOMIC_RELAXED) == 0 &&
          __atomic_add_fetch(&ahci_missed_irq_warned, 1, __ATOMIC_RELAXED) ==
              16) {
        kprintf("[WARN] AHCI: completion IRQ not arriving (mode=%u); using 1ms "
              "polled fallback\n",
              (unsigned)ahci_pci_irq.mode);
      }
      spinlock_acquire(&drive->lock);
      if (__atomic_load_n(&drive->slot_result[slot], __ATOMIC_ACQUIRE) == 0) {
        uint32_t is = port->is;
        if (is)
          port->is = is;
        if (is & (AHCI_PXIS_FATAL_ERRORS | AHCI_PXIS_INFS | AHCI_PXIS_PCS |
                  AHCI_PXIS_PRCS))
          port->serr = port->serr;
        if (hba)
          hba->is = (1u << drive->port_index);
        bool err = (is & AHCI_PXIS_FATAL_ERRORS) || (port->tfd & 0x01u);
        if (err)
          drive->slot_err_is[slot] = is;
        int expected = 0;
        __atomic_compare_exchange_n(&drive->slot_result[slot], &expected,
                                    err ? -1 : 1, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_RELAXED);
      }
      spinlock_release(&drive->lock);
      continue;
    }

    if (lapic_timer_get_ms() >= deadline) {
      uint32_t ci = port->ci;
      uint32_t is = port->is;
      uint32_t tfd = port->tfd;
      uint32_t serr = port->serr;
      kprintf("[AHCI] command timeout slot=%d ci=%08x is=%08x tfd=%08x serr=%08x\n",
            slot, ci, is, tfd, serr);
      spinlock_acquire(&drive->lock);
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

    /* Block first, then link: a wake that lands between linking and the
     * state store must not be overwritten by a later THREAD_BLOCKED store. */
    hal_irq_state_t flags = hal_irq_save();
    self->wakeup_ticks = lapic_timer_get_ticks() + 1;
    self->state = THREAD_BLOCKED;
    wait_queue_add(&drive->slot_wq[slot], &wqe);
    hal_irq_restore(flags);
    if (__atomic_load_n(&drive->slot_result[slot], __ATOMIC_ACQUIRE) != 0 ||
        !(port->ci & bit) || (port->is & AHCI_PXIS_FATAL_ERRORS)) {
      self->wakeup_ticks = 0;
      self->state = THREAD_RUNNING;
      wait_queue_remove(&drive->slot_wq[slot], &wqe);
      continue;
    }
    slept = true;
    sched_yield();
    self->wakeup_ticks = 0;
    self->state = THREAD_RUNNING;
    wait_queue_remove(&drive->slot_wq[slot], &wqe);
  }

  /* Consume the verdict and release ownership atomically against alloc. */
  spinlock_acquire(&drive->lock);
  uint32_t err_is = drive->slot_err_is[slot];
  drive->slot_err_is[slot] = 0;
  __atomic_store_n(&drive->slot_result[slot], 0, __ATOMIC_RELEASE);
  __atomic_store_n(&drive->slot_state[slot], AHCI_SLOT_FREE, __ATOMIC_RELEASE);
  spinlock_release(&drive->lock);

  if (result == AHCI_WAIT_ERROR) {
    uint32_t cur_is = port->is | err_is;
    uint32_t tfd = port->tfd;
    uint32_t serr = port->serr;
    kprintf("[AHCI] command error slot=%d ci=%08x is=%08x tfd=%08x serr=%08x\n",
          slot, port->ci, cur_is, tfd, serr);
    if ((tfd & (AHCI_TFD_BSY | AHCI_TFD_DRQ | 0x01u)) ||
        (cur_is & AHCI_PXIS_FATAL_ERRORS)) {
      ahci_port_recover(drive);
    }
  }

  return result;
}

static void ahci_delay_ms(uint32_t ms) {
  bool can_block = ahci_can_block();
  uint64_t end = lapic_timer_get_ms() + ms;
  while (lapic_timer_get_ms() < end)
    ahci_pause(can_block);
}

static void ahci_free_bounce(void *phys, uint64_t pages) {
  if (!phys)
    return;
  if (pages == 1)
    pmm_free(phys);
  else
    pmm_free_blocks(phys, pages);
}

/* DMA straight into a kernel buffer using scatter-gather PRDT entries.
 * `buf` must be word aligned. */
static int ahci_io_direct(struct ahci_drive *drive, uint64_t lba,
                          uint32_t count, void *buf, int is_write) {
  ahci_port_t *port = drive->port;
  uint64_t cr3;
  __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));

  while (count > 0) {
    uint32_t chunk =
        count > AHCI_MAX_SECTORS_PER_CMD ? AHCI_MAX_SECTORS_PER_CMD : count;
    uint32_t covered = 0;
    uint32_t sectors = 0;
    int rc = AHCI_WAIT_ERROR;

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

      ahci_command_header_t *header = ahci_command_header(port, slot);
      ahci_command_table_t *table = ahci_command_table(header);
      memset(table, 0, sizeof(*table));

      uint32_t entries = 0;
      covered =
          ahci_build_prdt(table, cr3, (uint64_t)buf, chunk * 512u, &entries);
      if (!covered || (covered & 511u)) {
        __atomic_store_n(&drive->slot_state[slot], AHCI_SLOT_FREE,
                         __ATOMIC_RELEASE);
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
      if (is_write)
        __atomic_store_n(&drive->has_writes, true, __ATOMIC_RELEASE);
      ahci_start_slot(port, slot,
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

/* User and odd-address buffers need a physically contiguous scratch buffer.
 * Word-aligned kernel heap buffers use the scatter-gather path directly. */
static int ahci_io_bounce(struct ahci_drive *drive, uint64_t lba,
                          uint32_t count, void *buf, int is_write) {
  ahci_port_t *port = drive->port;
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

    if (!ahci_port_acquire(drive)) {
      ahci_free_bounce(bounce_phys, pages);
      return -1;
    }

    int rc = AHCI_WAIT_ERROR;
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

      ahci_command_header_t *header = ahci_command_header(port, slot);
      ahci_command_table_t *table = ahci_command_table(header);
      memset(table, 0, sizeof(*table));

      table->prdt_entry[0].dba = (uint32_t)(uint64_t)bounce_phys;
      table->prdt_entry[0].dbau = (uint32_t)((uint64_t)bounce_phys >> 32);
      table->prdt_entry[0].dbc = (uint32_t)(bytes - 1); // Byte count - 1
      table->prdt_entry[0].i = 1;                      // Interrupt on completion
      header->prdtl = 1;

      if (is_write)
        __atomic_store_n(&drive->has_writes, true, __ATOMIC_RELEASE);
      ahci_start_slot(port, slot,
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

static int ahci_io(ahci_port_t *port, uint64_t lba, uint32_t count, void *buf,
                   int is_write) {
  // Find the drive associated with this port
  struct ahci_drive *drive = NULL;
  for (int i = 0; i < 32; i++) {
    if (ahci_drives[i].port == port) {
      drive = &ahci_drives[i];
      break;
    }
  }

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

  if (is_user_ptr((uint64_t)buf) || ((uint64_t)buf & 1u)) {
    return ahci_io_bounce(drive, lba, count, buf, is_write);
  }
  return ahci_io_direct(drive, lba, count, buf, is_write);
}

static int ahci_read(struct block_device *dev, uint64_t lba, uint32_t count,
                     void *buf) {
  struct ahci_drive *drive = (struct ahci_drive *)dev->driver_data;
  int ret = ahci_io(drive->port, lba, count, buf, 0);
  if (ret == 0)
    block_stat_read(dev, count);
  return ret;
}

static int ahci_write(struct block_device *dev, uint64_t lba, uint32_t count,
                      const void *buf) {
  struct ahci_drive *drive = (struct ahci_drive *)dev->driver_data;
  // Cast away const for our naive physical address calculation
  int ret = ahci_io(drive->port, lba, count, (void *)buf, 1);
  if (ret == 0)
    block_stat_write(dev, count);
  return ret;
}

/* Non-data command: cache flush, or SET FEATURES with `feature`/`count`. */
static int ahci_issue_nodata(struct ahci_drive *drive, uint8_t cmd,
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

  ahci_port_t *port = drive->port;
  ahci_command_header_t *header = ahci_command_header(port, slot);
  ahci_command_table_t *table = ahci_command_table(header);
  memset(table, 0, sizeof(*table));
  header->prdtl = 0;
  ((fis_reg_h2d_t *)(&table->cfis))->featurel = feature;

  ahci_start_slot(port, slot, cmd, 0, 0, count);
  spinlock_release(&drive->lock);

  int rc = ahci_wait_slot(drive, slot, timeout_ms);
  ahci_port_release(drive);
  return rc;
}

static int ahci_issue_flush(struct ahci_drive *drive, uint8_t cmd) {
  return ahci_issue_nodata(drive, cmd, 0, 0, AHCI_FLUSH_TIMEOUT_MS);
}

/* Laptop disks ship with an aggressive APM level: they park and spin down
 * after a few idle seconds, and the next access waits for a multi-second
 * spin-up while the journal owner holds every other writer. Ask for the
 * highest APM level that still permits power management (254, what
 * `hdparm -B 254` sets), which disables standby. SSDs are left alone. */
static void ahci_tune_power(struct ahci_drive *drive, struct block_device *blk) {
  bool rotational = drive->rotation_rate != 1;
  kprintf("[AHCI] %s: rotation=%u apm=%s level=%u wcache=%s\n", blk->name,
          (unsigned)drive->rotation_rate,
          !drive->apm_supported ? "unsupported"
                                : (drive->apm_enabled ? "on" : "off"),
          (unsigned)drive->apm_level,
          !drive->wcache_supported ? "unsupported"
                                   : (drive->wcache_enabled ? "on" : "off"));
  if (!rotational || !drive->apm_supported ||
      (drive->apm_enabled && drive->apm_level >= 0xFE))
    return;
  int rc = ahci_issue_nodata(drive, ATA_CMD_SET_FEATURES,
                             ATA_SETFEAT_ENABLE_APM, 0xFE, 10000);
  if (rc == AHCI_WAIT_OK) {
    drive->apm_enabled = true;
    drive->apm_level = 0xFE;
    kprintf("[AHCI] %s: APM level set to 254 (no spin-down)\n", blk->name);
  } else {
    kprintf("[AHCI] %s: SET FEATURES APM failed rc=%d\n", blk->name, rc);
  }
}

static int ahci_flush(struct block_device *dev) {
  struct ahci_drive *drive = (struct ahci_drive *)dev->driver_data;
  if (!drive)
    return -1;
  if (!drive->supports_flush_ext && !drive->supports_flush)
    return 0;

  uint8_t cmd = drive->supports_flush_ext ? ATA_CMD_FLUSH_CACHE_EXT
                                          : ATA_CMD_FLUSH_CACHE;
  int rc = ahci_issue_flush(drive, cmd);
  if (rc == AHCI_WAIT_ERROR && cmd == ATA_CMD_FLUSH_CACHE_EXT &&
      !__atomic_load_n(&drive->failed, __ATOMIC_ACQUIRE) &&
      drive->supports_flush) {
    drive->supports_flush_ext = false;
    rc = ahci_issue_flush(drive, ATA_CMD_FLUSH_CACHE);
  }
  return rc == AHCI_WAIT_OK ? 0 : -1;
}

void ahci_shutdown(void) {
  for (int i = 0; i < ahci_drive_count; i++) {
    struct ahci_drive *drive = &ahci_drives[i];
    if (__atomic_load_n(&drive->has_writes, __ATOMIC_ACQUIRE) &&
        ahci_flush(&drive->blkdev) != 0)
      kprintf("[AHCI] %s: cache flush failed during shutdown\n",
              drive->blkdev.name);
  }
}

// Identify & Setup

static bool ahci_identify(ahci_port_t *port, struct ahci_drive *drive) {
  int slot = find_cmdslot(port, drive->num_slots);
  if (slot == -1)
    return false;

  // Use page allocator for temp buffer (must be physical!)
  void *phys_buf = pmm_alloc();
  if (!phys_buf)
    return false;
  void *virt_buf = (void *)((uint64_t)phys_buf + pmm_get_hhdm_offset());
  memset(virt_buf, 0, 4096);

  uint64_t clb_addr = ((uint64_t)port->clbu << 32) | port->clb;
  ahci_command_header_t *cmdheader =
      (ahci_command_header_t *)(clb_addr + pmm_get_hhdm_offset());

  cmdheader[slot].cfl = sizeof(fis_reg_h2d_t) / sizeof(uint32_t);
  cmdheader[slot].w = 0;
  cmdheader[slot].prdtl = 1;

  uint64_t ctba_addr =
      ((uint64_t)cmdheader[slot].ctbau << 32) | cmdheader[slot].ctba;
  ahci_command_table_t *cmdtbl =
      (ahci_command_table_t *)(ctba_addr + pmm_get_hhdm_offset());
  memset(cmdtbl, 0, sizeof(ahci_command_table_t));

  cmdtbl->prdt_entry[0].dba = (uint32_t)(uint64_t)phys_buf;
  cmdtbl->prdt_entry[0].dbau = (uint32_t)((uint64_t)phys_buf >> 32);
  cmdtbl->prdt_entry[0].dbc = 511; // 512 bytes
  cmdtbl->prdt_entry[0].i = 1;

  fis_reg_h2d_t *cmdfis = (fis_reg_h2d_t *)(&cmdtbl->cfis);
  cmdfis->fis_type = FIS_TYPE_REG_H2D;
  cmdfis->c = 1;
  cmdfis->command = ATA_CMD_IDENTIFY;

  uint64_t deadline = lapic_timer_get_ms() + 5000;
  while (port->tfd & (AHCI_TFD_BSY | AHCI_TFD_DRQ)) {
    if (lapic_timer_get_ms() >= deadline) {
      pmm_free(phys_buf);
      kprintf("[AHCI] port %d not ready for IDENTIFY\n", drive->port_index);
      return false;
    }
    hal_cpu_relax();
  }

  port->is = port->is;
  port->ci = 1u << slot;
  deadline = lapic_timer_get_ms() + 5000;

  while (1) {
    if ((port->ci & (1 << slot)) == 0)
      break;
    if ((port->is & AHCI_PXIS_TFES) || lapic_timer_get_ms() >= deadline) {
      /* The DMA target cannot be freed until the controller releases it. */
      if (quiesce_port(port))
        pmm_free(phys_buf);
      kprintf("[AHCI] port %d IDENTIFY failed/timed out\n", drive->port_index);
      return false;
    }
    hal_cpu_relax();
  }

  if ((port->is & AHCI_PXIS_TFES) || (port->tfd & 1u)) {
    pmm_free(phys_buf);
    return false;
  }

  uint16_t *identify_data = (uint16_t *)virt_buf;

  uint64_t lba48_sectors = (uint64_t)identify_data[100] |
                           ((uint64_t)identify_data[101] << 16) |
                           ((uint64_t)identify_data[102] << 32) |
                           ((uint64_t)identify_data[103] << 48);

  uint32_t lba28_sectors =
      (uint32_t)identify_data[60] | ((uint32_t)identify_data[61] << 16);

  drive->total_sectors = lba48_sectors ? lba48_sectors : lba28_sectors;

  bool w83_valid = ((identify_data[83] & 0xC000u) == 0x4000u);
  if (w83_valid) {
    drive->supports_flush_ext = (identify_data[83] & (1u << 13)) != 0;
    drive->supports_flush = (identify_data[83] & (1u << 12)) != 0;
  } else {
    drive->supports_flush = true;
    drive->supports_flush_ext = (lba48_sectors != 0);
  }
  bool w86_valid = (identify_data[87] & 0xC000u) == 0x4000u;
  drive->apm_supported = w83_valid && (identify_data[83] & (1u << 3)) != 0;
  drive->apm_enabled = drive->apm_supported && w86_valid &&
                       (identify_data[86] & (1u << 3)) != 0;
  drive->apm_level = (uint8_t)(identify_data[91] & 0xFFu);
  bool w82_valid = (identify_data[83] & 0xC000u) == 0x4000u &&
                   identify_data[82] != 0xFFFFu;
  drive->wcache_supported = w82_valid && (identify_data[82] & (1u << 5)) != 0;
  drive->wcache_enabled = drive->wcache_supported &&
                          (identify_data[85] & (1u << 5)) != 0;
  drive->rotation_rate = identify_data[217];

  for (int i = 0; i < 20; i++) {
    drive->model[i * 2] = (char)(identify_data[27 + i] >> 8);
    drive->model[i * 2 + 1] = (char)(identify_data[27 + i] & 0xFF);
  }
  drive->model[40] = '\0';

  for (int i = 39; i >= 0; i--) {
    if (drive->model[i] == ' ')
      drive->model[i] = '\0';
    else
      break;
  }

  pmm_free(phys_buf);
  return true;
}

static void probe_port(ahci_port_t *port, int portno) {
  uint64_t started_ms = lapic_timer_get_ms();
  uint32_t ssts = port->ssts;

  uint8_t ipm = (ssts >> 8) & 0x0F;
  uint8_t det = ssts & 0x0F;

  if (det != AHCI_PORT_DET_PRESENT || ipm != AHCI_PORT_IPM_ACTIVE)
    return; // Device not present or not active

  // Check signature
  if (port->sig == SATA_SIG_ATAPI) {
    console_puts("     Port ");
    console_putchar('0' + portno);
    console_puts(": ATAPI drive found. Skipping.\n");
  } else if (port->sig == SATA_SIG_SEMB) {
    // Enclosure management
  } else if (port->sig == SATA_SIG_PM) {
    // Port multiplier
  } else if (port->sig == SATA_SIG_ATA) {
    console_puts("     Port ");
    console_putchar('0' + portno);
    console_puts(": SATA drive found.\n");
    if (!port_rebase(port)) {
      kprintf("[AHCI] port %d could not stop/setup DMA engines; skipped\n", portno);
      return;
    }

    struct ahci_drive *drive = &ahci_drives[ahci_drive_count];
    drive->port = port;
    drive->port_index = portno;
    drive->failed = false;
    drive->port_busy = false;
    drive->port_grant = NULL;
    drive->has_writes = false;
    drive->num_slots = ahci_hba_num_slots();
    drive->lock = (spinlock_t)SPINLOCK_INIT;
    wait_queue_init(&drive->port_wq);
    for (int s = 0; s < 32; s++) {
      __atomic_store_n(&drive->slot_state[s], AHCI_SLOT_FREE,
                       __ATOMIC_RELEASE);
      __atomic_store_n(&drive->slot_result[s], 0, __ATOMIC_RELEASE);
      drive->slot_err_is[s] = 0;
      wait_queue_init(&drive->slot_wq[s]);
    }

    if (ahci_identify(port, drive)) {
      kprintf("[AHCI] port %d ready in %llu ms\n", portno,
            (unsigned long long)(lapic_timer_get_ms() - started_ms));
      struct block_device *blk = &drive->blkdev;
      if (!block_pick_sd_name(blk->name)) {
        kprintf("[AHCI] port %d: no free sdX name, skipping\n", portno);
        return;
      }
      drive->present = true;
      uint64_t size_mb = (drive->total_sectors * 512) / (1024 * 1024);

      console_puts("     ");
      console_puts(blk->name);
      console_puts(": ");
      console_puts(drive->model);
      console_puts(" (");
      print_uint64(size_mb);
      console_puts(" MB, ");
      print_uint64(drive->total_sectors);
      console_puts(" sectors)\n");

      blk->sector_size = 512;
      blk->total_sectors = drive->total_sectors;
      blk->read_sectors = ahci_read;
      blk->write_sectors = ahci_write;
      blk->flush = ahci_flush;
      blk->driver_data = drive;

      block_register(blk);
      ahci_drive_count++;

      /* Command completions wake waiters instead of being polled. */
      port->is = port->is;
      port->ie = AHCI_PORT_IRQ_ENABLE;
      ahci_tune_power(drive, blk);
    }
  }
}

// Initialization

static int ahci_probe(struct device *dev) {
  uint32_t abar = 0;
  // Get ABAR from BAR5
  // We should ideally have BARs in dev->resources, but for now we'll do legacy PCI read
  struct pci_device *pci_dev = pci_find_device_by_id(dev->vendor_id, dev->device_id);
  if (!pci_dev) return -1;
  dev->driver_data = pci_dev;
  
  abar = pci_dev->bar[5];
  if (abar == 0) return -1;

  uint64_t phys_abar = abar & 0xFFFFFFF0;
  uint64_t virt_abar = phys_abar + pmm_get_hhdm_offset();
  
  // The kernel accesses PCI MMIO through the existing HHDM mapping. Do not
  // reinstall it here: remapping during SMP early boot requires a global TLB
  // shootdown and can deadlock idle APs.

  /* IDENTIFY already uses DMA: enable PCI decoding/mastering before it,
   * rather than relying on firmware to have left bus mastering enabled. */
  uint16_t pci_cmd = pci_config_read16(pci_dev->bus, pci_dev->slot, pci_dev->func, 0x04);
  pci_config_write16(pci_dev->bus, pci_dev->slot, pci_dev->func, 0x04,
                    pci_cmd | (1u << 1) | (1u << 2));
  hba = (ahci_hba_mem_t *)virt_abar;
  hba->ghc |= (1 << 31); // AHCI Enable

  /* AHCI 1.3.1 §10.6.3 BIOS/OS Handoff. */
  if (hba->cap2 & 1u) {
    hba->bohc |= (1u << 1); /* OOS: OS Owned Semaphore */
    uint64_t deadline = lapic_timer_get_ms() + 2000;
    while ((hba->bohc & 1u) && lapic_timer_get_ms() < deadline)
      hal_cpu_relax();
    if (hba->bohc & (1u << 4)) { /* BB: BIOS Busy */
      deadline = lapic_timer_get_ms() + 2000;
      while ((hba->bohc & (1u << 4)) && lapic_timer_get_ms() < deadline)
        hal_cpu_relax();
    }
  }

  uint32_t pi = hba->pi;
  for (int i = 0; i < 32; i++) {
    if (pi & (1u << i)) {
      hba->ports[i].ie = 0;
      hba->ports[i].is = hba->ports[i].is;
    }
  }
  for (int i = 0; i < 32; i++) {
    if (pi & (1 << i)) {
      probe_port(&hba->ports[i], i);
    }
  }

  if (ahci_drive_count > 0) {
    /* Ensure bus mastering is on and legacy INTx is not disabled. */
    uint16_t cmd =
        pci_config_read16(pci_dev->bus, pci_dev->slot, pci_dev->func, 0x04);
    pci_config_write16(pci_dev->bus, pci_dev->slot, pci_dev->func, 0x04,
                       (uint16_t)((cmd | (1u << 2)) & ~(1u << 10)));

    struct cpu_info *bsp = cpu_get_bsp();
    uint8_t dest_apic = bsp ? (uint8_t)bsp->apic_id : 0;
    isr_t handler = ahci_irq_handler;
    uint32_t irq_modes = PCI_IRQ_MODE_MSI;
    if (pci_dev->irq_line != 0)
      irq_modes |= PCI_IRQ_MODE_INTX;
    if (pci_irq_request_modes(pci_dev, &ahci_pci_irq, &handler, 1, dest_apic,
                              irq_modes)) {
      hba->is = hba->is;     /* clear stale port interrupt bits */
      hba->ghc |= (1u << 1); /* GHC.IE: enable HBA interrupts */
      ahci_irq_active = true;
      kprintf("[OK] AHCI: interrupts enabled (%s, vector=%u, line=%u)\n",
            ahci_pci_irq.mode == PCI_IRQ_MSI ? "MSI" : "INTx",
            (unsigned)ahci_pci_irq.vectors[0], (unsigned)pci_dev->irq_line);
    } else {
      console_puts(KLOG_CLR_YELLOW "[ WARN ]" KLOG_CLR_RESET
                   " AHCI: IRQ unavailable, using polled completion\n");
    }
  }
  return 0;
}

static int ahci_pm_suspend(struct device *dev) {
  struct pci_device *pci = dev ? dev->driver_data : NULL;
  if (!pci || !hba)
    return -1;
  /* The current AHCI stack cannot quiesce live command engines yet. Refuse
   * S3 if any SATA disk is attached; the QEMU CD-ROM-only controller is idle. */
  if (ahci_drive_count)
    return -16;
  ahci_pm_saved_command =
      pci_config_read16(pci->bus, pci->slot, pci->func, 0x04);
  hba->ghc &= ~(1u << 1); /* Disable HBA interrupts. */
  pci_set_bus_mastering(pci, false);
  ahci_pm_suspended = true;
  return 0;
}

static int ahci_pm_resume(struct device *dev) {
  struct pci_device *pci = dev ? dev->driver_data : NULL;
  if (!pci || !hba)
    return -1;
  if (!ahci_pm_suspended)
    return 0;
  if (!pci_restore_bars(pci))
    return -5;
  pci_config_write16(pci->bus, pci->slot, pci->func, 0x04,
                     ahci_pm_saved_command);
  hba->ghc |= 1u << 31; /* Keep AHCI mode enabled. */
  ahci_pm_suspended = false;
  return 0;
}

static struct device_id ahci_ids[] = {
    { .type = ID_PCI, .pci = { .match_class = true, .class = 0x01, .subclass = 0x06 } }
};

static struct driver ahci_driver = {
    .name = "ahci",
    .kind = DRIVER_KERNEL,
    .ids = ahci_ids,
    .id_count = 1,
    .probe = ahci_probe,
    .suspend = ahci_pm_suspend,
    .resume = ahci_pm_resume
};

int ahci_init(void) {
  uint64_t started_ms = lapic_timer_get_ms();
  ahci_drive_count = 0;
  dm_register_driver(&ahci_driver);

  if (ahci_drive_count == 0) {
    console_puts(KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET " No SATA drives successfully initialized.\n");
  } else {
    console_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " AHCI: ");
    print_uint64(ahci_drive_count);
    console_puts(" drive(s) registered.\n");
  }
  kprintf("[AHCI] initialization completed in %llu ms\n",
        (unsigned long long)(lapic_timer_get_ms() - started_ms));
  return ahci_drive_count;
}
