#include "drivers/storage/ahci.h"
#include "arch/uaccess.h"
#include <ascension/cpu/irq.h>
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
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include "smp/smp.h"
#include "drivers/manager/device.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ATA_CMD_READ_DMA_EX 0x25
#define ATA_CMD_WRITE_DMA_EX 0x35
#define ATA_CMD_READ_FPDMA_QUEUED 0x60
#define ATA_CMD_WRITE_FPDMA_QUEUED 0x61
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
  const struct thread *port_owner;
  int port_owner_slot;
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
  bool ncq_supported;
  uint32_t ncq_depth;
  uint32_t ncq_inflight;
  uint32_t non_ncq_waiters;
  ahci_command_header_t *cmdheaders;
  ahci_command_table_t *cmdtables[32];
  struct block_device blkdev;
  spinlock_t lock; // Serializes slot ownership, issue and IRQ completion
  int port_index;
  /* Slot ownership (FREE/BUSY), changed only under drive->lock.  The thread
   * that issued the command is the only one that ever frees its slot. */
  volatile uint32_t slot_state[32];
  uint32_t slot_issued_mask;
  bool slot_issued[32];
  bool slot_ncq[32];
  const struct thread *slot_owner[32];
  /* Per-command verdict: 0 pending, 1 done, -1 error.  Recorded exactly once
   * with a compare-exchange so a late IRQ cannot overwrite the result a waiter
   * already observed. */
  volatile int slot_result[32];
  volatile uint32_t slot_err_is[32];
  wait_queue_t slot_wq[32]; /* per-slot completion waiters */
  wait_queue_t port_wq;     /* serializes non-NCQ port access */
  wait_queue_t ncq_slot_wq; /* waiters for a free NCQ slot */
  wait_queue_t ncq_drain_wq;/* non-NCQ waiters draining ncq_inflight */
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

_Static_assert(sizeof(ahci_command_table_t) == 4096,
               "AHCI command table must fit one 4096-byte page");

static ahci_hba_mem_t *hba;
static struct ahci_drive ahci_drives[32];
static struct ahci_drive *ahci_port_drives[32];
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

// AHCI Command IO

static ahci_command_header_t *ahci_command_header(ahci_port_t *port, int slot) {
  uint64_t clb_addr = ((uint64_t)port->clbu << 32) | port->clb;
  return &((ahci_command_header_t *)(clb_addr + pmm_get_hhdm_offset()))[slot];
}

static ahci_command_table_t *ahci_command_table(ahci_command_header_t *header) {
  uint64_t ctba_addr = ((uint64_t)header->ctbau << 32) | header->ctba;
  return (ahci_command_table_t *)(ctba_addr + pmm_get_hhdm_offset());
}

static inline ahci_command_header_t *
ahci_drive_header(struct ahci_drive *drive, int slot) {
  if (drive->cmdheaders)
    return &drive->cmdheaders[slot];
  return ahci_command_header(drive->port, slot);
}

static inline ahci_command_table_t *
ahci_drive_table(struct ahci_drive *drive, int slot) {
  if (drive->cmdtables[slot])
    return drive->cmdtables[slot];
  return ahci_command_table(ahci_drive_header(drive, slot));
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

static uint32_t ahci_build_prdt(ahci_command_table_t *table, uint64_t cr3,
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
      port->is = is; /* write-1-to-clear */
      if (is & (AHCI_PXIS_FATAL_ERRORS | AHCI_PXIS_INFS | AHCI_PXIS_PCS |
                AHCI_PXIS_PRCS))
        port->serr = port->serr;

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
        if (!error) {
          uint32_t slot_active = drive->slot_ncq[s] ? (sact | ci) : ci;
          if (slot_active & (1u << s))
            continue;
        }

        if (error)
          drive->slot_err_is[s] = is;

        /* Record the verdict exactly once; the waiter may already have polled
         * CI/SACT and set it itself. */
        int expected = 0;
        __atomic_compare_exchange_n(&drive->slot_result[s], &expected,
                                    error ? -1 : 1, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_RELAXED);
        wake_mask |= (1u << s);
      }

      spinlock_release(&drive->lock);

      while (wake_mask) {
        uint32_t s = (uint32_t)__builtin_ctz(wake_mask);
        wake_mask &= wake_mask - 1;
        wait_queue_wake_all(&drive->slot_wq[s]);
      }
    }

    hba->is = hba_is; /* clear handled global bits */
  }
}

/* Pick a free command slot.  Caller holds drive->lock. */
static int ahci_alloc_slot(struct ahci_drive *drive) {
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

static bool ahci_wait_tfd_ready(struct ahci_drive *drive, uint32_t timeout_ms);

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

/* Acquire exclusive port ownership for non-NCQ commands and recovery. */
static bool ahci_port_acquire(struct ahci_drive *drive) {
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

static void ahci_port_release(struct ahci_drive *drive) {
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

static int ahci_ncq_try_acquire_slot(struct ahci_drive *drive) {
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

static int ahci_ncq_acquire_slot(struct ahci_drive *drive) {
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

static void ahci_ncq_release_slot(struct ahci_drive *drive, int slot) {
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
static void ahci_program_slot_common(struct ahci_drive *drive, int slot,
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

  drive->slot_issued[slot] = true;
  drive->slot_issued_mask |= (1u << slot);
}

/* Program the command header and FIS for a slot, then hand it to the HBA.
 * The caller must have set header->prdtl and filled the PRDT already.
 * Caller holds drive->lock. */
static void ahci_start_slot_common(struct ahci_drive *drive, int slot,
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

static void ahci_start_slot(struct ahci_drive *drive, int slot, uint8_t command,
                            int is_write, uint64_t lba, uint32_t sectors) {
  ahci_start_slot_common(drive, slot, command, is_write, lba, sectors, false);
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

    /* Block first, then link: a wake that lands between linking and the
     * state store must not be overwritten by a later THREAD_BLOCKED store. */
    hal_irq_state_t flags = hal_irq_save();
    self->wakeup_ticks = lapic_timer_get_ticks() + 2;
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

  if (is_user_ptr((uint64_t)buf) || ((uint64_t)buf & 1u)) {
    return ahci_io_bounce(drive, lba, count, buf, is_write);
  }
  return ahci_io_direct(drive, lba, count, buf, is_write);
}

static int ahci_read(struct block_device *dev, uint64_t lba, uint32_t count,
                     void *buf) {
  struct ahci_drive *drive = (struct ahci_drive *)dev->driver_data;
  int ret = ahci_io_drive(drive, lba, count, buf, 0);
  if (ret == 0)
    block_stat_read(dev, count);
  return ret;
}

static int ahci_write(struct block_device *dev, uint64_t lba, uint32_t count,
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
        spinlock_acquire(&drive->lock);
        uint32_t is = port->is;
        if (is)
          port->is = is;
        if (is & (AHCI_PXIS_FATAL_ERRORS | AHCI_PXIS_INFS | AHCI_PXIS_PCS |
                  AHCI_PXIS_PRCS))
          port->serr = port->serr;
        if (hba)
          hba->is = (1u << drive->port_index);
        bool err = (is & AHCI_PXIS_FATAL_ERRORS) || (port->tfd & 0x01u);
        uint32_t hw_active = port->sact | port->ci;
        for (int j = 0; j < nslots; j++) {
          if (slot_rc[j] <= 0)
            continue;
          int s = slots[j];
          if (!err && (hw_active & (1u << s)))
            continue;
          if (err)
            drive->slot_err_is[s] = is;
          int expected = 0;
          __atomic_compare_exchange_n(&drive->slot_result[s], &expected,
                                      err ? -1 : 1, false, __ATOMIC_ACQ_REL,
                                      __ATOMIC_RELAXED);
        }
        spinlock_release(&drive->lock);
        continue;
      }
    }

    if (lapic_timer_get_ms() >= deadline) {
      kprintf("[AHCI] batch command timeout remaining=%d ci=%08x sact=%08x is=%08x\n",
              remaining, port->ci, port->sact, port->is);
      for (int j = 0; j < nslots; j++) {
        if (slot_rc[j] > 0)
          slot_rc[j] = AHCI_WAIT_TIMEOUT;
      }
      break;
    }

    if (!can_block) {
      tlb_shootdown_poll();
      vfs_rcu_poll();
      hal_cpu_relax();
      continue;
    }

    if (sched_thread_killed(self)) {
      for (int j = 0; j < nslots; j++) {
        if (slot_rc[j] > 0)
          slot_rc[j] = AHCI_WAIT_ERROR;
      }
      break;
    }

    hal_irq_state_t flags = hal_irq_save();
    if (!sched_thread_killed(self)) {
      self->wakeup_ticks = lapic_timer_get_ticks() + 2;
      self->state = THREAD_BLOCKED;
    }
    wait_queue_add(&drive->slot_wq[first_pending], &wqe);
    hal_irq_restore(flags);
    if (sched_thread_killed(self) ||
        __atomic_load_n(&drive->slot_result[first_pending], __ATOMIC_ACQUIRE) != 0) {
      self->wakeup_ticks = 0;
      if (!sched_thread_killed(self))
        self->state = THREAD_RUNNING;
      wait_queue_remove(&drive->slot_wq[first_pending], &wqe);
      continue;
    }
    slept = true;
    sched_yield();
    self->wakeup_ticks = 0;
    if (!sched_thread_killed(self))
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
    if ((tfd & (AHCI_TFD_BSY | AHCI_TFD_DRQ | 0x01u)) ||
        (cur_is & AHCI_PXIS_FATAL_ERRORS)) {
      if (ahci_port_acquire(drive)) {
        ahci_port_recover(drive);
        ahci_port_release(drive);
      }
    }
  }
}

static int ahci_read_batch(struct block_device *dev, struct block_io_req *reqs,
                           unsigned n) {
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
  bool hba_ncq = hba && ((hba->cap & (1u << 30)) != 0);
  bool dev_ncq = (identify_data[76] != 0xFFFFu) &&
                 ((identify_data[76] & (1u << 8)) != 0);
  uint32_t dev_qdepth = (uint32_t)(identify_data[75] & 0x1Fu) + 1u;
  drive->ncq_supported = hba_ncq && dev_ncq && dev_qdepth > 1u && drive->num_slots > 1u;
  drive->ncq_depth = drive->ncq_supported
                         ? (dev_qdepth < drive->num_slots ? dev_qdepth : drive->num_slots)
                         : 1u;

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
    drive->port_owner = NULL;
    drive->port_owner_slot = -1;
    drive->has_writes = false;
    drive->num_slots = ahci_hba_num_slots();
    drive->ncq_supported = false;
    drive->ncq_depth = 1;
    drive->ncq_inflight = 0;
    drive->non_ncq_waiters = 0;
    drive->cmdheaders = ahci_command_header(port, 0);
    for (int s = 0; s < 32; s++)
      drive->cmdtables[s] = ahci_command_table(&drive->cmdheaders[s]);
    drive->lock = (spinlock_t)SPINLOCK_INIT;
    drive->slot_issued_mask = 0;
    wait_queue_init(&drive->port_wq);
    wait_queue_init(&drive->ncq_slot_wq);
    wait_queue_init(&drive->ncq_drain_wq);
    for (int s = 0; s < 32; s++) {
      __atomic_store_n(&drive->slot_state[s], AHCI_SLOT_FREE,
                       __ATOMIC_RELEASE);
      drive->slot_issued[s] = false;
      drive->slot_ncq[s] = false;
      drive->slot_owner[s] = NULL;
      __atomic_store_n(&drive->slot_result[s], 0, __ATOMIC_RELEASE);
      drive->slot_err_is[s] = 0;
      wait_queue_init(&drive->slot_wq[s]);
    }

    if (ahci_identify(port, drive)) {
      kprintf("[AHCI] port %d ready in %llu ms (slots=%u ncq=%s depth=%u)\n",
            portno,
            (unsigned long long)(lapic_timer_get_ms() - started_ms),
            (unsigned)drive->num_slots,
            drive->ncq_supported ? "on" : "off",
            (unsigned)drive->ncq_depth);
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
      blk->read_batch = ahci_read_batch;
      blk->flush = ahci_flush;
      blk->driver_data = drive;

      ahci_port_drives[portno] = drive;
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
