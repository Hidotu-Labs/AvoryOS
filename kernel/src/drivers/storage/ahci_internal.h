/* Shared by ahci.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_STORAGE_AHCI_INTERNAL_H
#define SRC_DRIVERS_STORAGE_AHCI_INTERNAL_H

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
#define ATA_CMD_FLUSH_CACHE 0xE7
#define ATA_CMD_FLUSH_CACHE_EXT 0xEA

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
  uint64_t slot_issued_ms[32]; /* for the hang report */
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

/* Wait results. */
#define AHCI_WAIT_OK 0
#define AHCI_WAIT_ERROR (-1)
#define AHCI_WAIT_TIMEOUT (-2)     /* command wedged, port quiesced */
#define AHCI_WAIT_UNQUIESCED (-3)  /* HBA may still own the buffer */

/* How long a waiter sleeps before it looks at the port itself. That look is
 * only for completions without an interrupt, so it can be rare once interrupts
 * have proven to arrive. A controller that loses some goes back to the short
 * period for good, or each lost one would cost the long period. */
#define AHCI_LOST_IRQ_MAX 3u

/* The port shows a completion, but its interrupt may still be on its way (up to
 * a millisecond in a VM). A waiter gives it this long before it calls it lost. */
#define AHCI_IRQ_GRACE_MS 5u

extern ahci_hba_mem_t *ahci_hba;
extern struct ahci_drive ahci_drives[32];
extern struct ahci_drive *ahci_port_drives[32];
extern int ahci_drive_count;
extern bool ahci_irq_active;
extern struct pci_irq ahci_pci_irq;
extern volatile uint64_t ahci_irq_count;
extern volatile uint32_t ahci_lost_irqs;
void ahci_pause(bool can_block);
bool quiesce_port(ahci_port_t *port);
bool port_rebase(ahci_port_t *port);
uint32_t ahci_build_prdt(ahci_command_table_t *table, uint64_t cr3,
                                uint64_t va, uint32_t max_bytes,
                                uint32_t *out_entries);
uint32_t ahci_reap_locked(struct ahci_drive *drive, ahci_port_t *port,
                                 uint32_t is);
void ahci_irq_handler(struct registers *regs);
int ahci_alloc_slot(struct ahci_drive *drive);
bool ahci_port_acquire(struct ahci_drive *drive);
void ahci_port_release(struct ahci_drive *drive);
int ahci_ncq_try_acquire_slot(struct ahci_drive *drive);
int ahci_ncq_acquire_slot(struct ahci_drive *drive);
void ahci_ncq_release_slot(struct ahci_drive *drive, int slot);
void ahci_program_slot_common(struct ahci_drive *drive, int slot,
                                     uint8_t command, int is_write, uint64_t lba,
                                     uint32_t sectors, bool is_ncq);
void ahci_start_slot_common(struct ahci_drive *drive, int slot,
                                   uint8_t command, int is_write, uint64_t lba,
                                   uint32_t sectors, bool is_ncq);
bool ahci_port_recover(struct ahci_drive *drive);
bool ahci_wait_tfd_ready(struct ahci_drive *drive, uint32_t timeout_ms);
int ahci_wait_slot(struct ahci_drive *drive, int slot,
                          uint32_t timeout_ms);
int ahci_io_direct(struct ahci_drive *drive, uint64_t lba,
                          uint32_t count, void *buf, int is_write);
int ahci_read(struct block_device *dev, uint64_t lba, uint32_t count,
                     void *buf);
int ahci_write(struct block_device *dev, uint64_t lba, uint32_t count,
                      const void *buf);
int ahci_read_batch(struct block_device *dev, struct block_io_req *reqs,
                           unsigned n);
int ahci_issue_nodata(struct ahci_drive *drive, uint8_t cmd,
                             uint8_t feature, uint8_t count,
                             uint32_t timeout_ms);
static inline uint32_t ahci_recheck_ms(void) {
  return __atomic_load_n(&ahci_irq_count, __ATOMIC_RELAXED) >= 64 &&
                 __atomic_load_n(&ahci_lost_irqs, __ATOMIC_RELAXED) <
                     AHCI_LOST_IRQ_MAX
             ? 50 : 2;
}

/* A waiter found a completion that no interrupt had reported. */
static inline void ahci_note_lost_irq(void) {
  if (ahci_irq_active &&
      __atomic_add_fetch(&ahci_lost_irqs, 1, __ATOMIC_RELAXED) ==
          AHCI_LOST_IRQ_MAX)
    kprintf("[WARN] AHCI: completions without an interrupt; checking the port "
            "every 2 ms\n");
}

static inline bool ahci_can_block(void) {
  struct thread *self = sched_get_current();
  if (!self || self->is_idle)
    return false;
  hal_irq_state_t iflags = hal_irq_save();
  hal_irq_restore(iflags);
  return (iflags & (1ULL << 9)) != 0;
}

// AHCI Command IO

static inline ahci_command_header_t *ahci_command_header(ahci_port_t *port, int slot) {
  uint64_t clb_addr = ((uint64_t)port->clbu << 32) | port->clb;
  return &((ahci_command_header_t *)(clb_addr + pmm_get_hhdm_offset()))[slot];
}

static inline ahci_command_table_t *ahci_command_table(ahci_command_header_t *header) {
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

static inline void ahci_wake_slots(struct ahci_drive *drive, uint32_t wake_mask) {
  while (wake_mask) {
    uint32_t s = (uint32_t)__builtin_ctz(wake_mask);
    wake_mask &= wake_mask - 1;
    wait_queue_wake_all(&drive->slot_wq[s]);
  }
}

static inline void ahci_start_slot(struct ahci_drive *drive, int slot, uint8_t command,
                            int is_write, uint64_t lba, uint32_t sectors) {
  ahci_start_slot_common(drive, slot, command, is_write, lba, sectors, false);
}

static inline void ahci_delay_ms(uint32_t ms) {
  bool can_block = ahci_can_block();
  uint64_t end = lapic_timer_get_ms() + ms;
  while (lapic_timer_get_ms() < end)
    ahci_pause(can_block);
}

#endif
