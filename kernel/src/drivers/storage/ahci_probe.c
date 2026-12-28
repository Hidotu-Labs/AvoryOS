#include "ahci_internal.h"
#define ATA_CMD_IDENTIFY 0xEC
#define ATA_CMD_SET_FEATURES 0xEF
#define ATA_SETFEAT_ENABLE_APM 0x05
#define AHCI_FLUSH_TIMEOUT_MS 30000u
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
  if (!ahci_hba)
    return 32u;
  uint32_t ncs = ((ahci_hba->cap >> 8) & 0x1Fu) + 1u;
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
  bool hba_ncq = ahci_hba && ((ahci_hba->cap & (1u << 30)) != 0);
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
      blk->nonrotational = drive->rotation_rate == 1;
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
  ahci_hba = (ahci_hba_mem_t *)virt_abar;
  ahci_hba->ghc |= (1 << 31); // AHCI Enable

  /* AHCI 1.3.1 §10.6.3 BIOS/OS Handoff. */
  if (ahci_hba->cap2 & 1u) {
    ahci_hba->bohc |= (1u << 1); /* OOS: OS Owned Semaphore */
    uint64_t deadline = lapic_timer_get_ms() + 2000;
    while ((ahci_hba->bohc & 1u) && lapic_timer_get_ms() < deadline)
      hal_cpu_relax();
    if (ahci_hba->bohc & (1u << 4)) { /* BB: BIOS Busy */
      deadline = lapic_timer_get_ms() + 2000;
      while ((ahci_hba->bohc & (1u << 4)) && lapic_timer_get_ms() < deadline)
        hal_cpu_relax();
    }
  }

  uint32_t pi = ahci_hba->pi;
  for (int i = 0; i < 32; i++) {
    if (pi & (1u << i)) {
      ahci_hba->ports[i].ie = 0;
      ahci_hba->ports[i].is = ahci_hba->ports[i].is;
    }
  }
  for (int i = 0; i < 32; i++) {
    if (pi & (1 << i)) {
      probe_port(&ahci_hba->ports[i], i);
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
      ahci_hba->is = ahci_hba->is;     /* clear stale port interrupt bits */
      ahci_hba->ghc |= (1u << 1); /* GHC.IE: enable HBA interrupts */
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
  if (!pci || !ahci_hba)
    return -1;
  /* The current AHCI stack cannot quiesce live command engines yet. Refuse
   * S3 if any SATA disk is attached; the QEMU CD-ROM-only controller is idle. */
  if (ahci_drive_count)
    return -16;
  ahci_pm_saved_command =
      pci_config_read16(pci->bus, pci->slot, pci->func, 0x04);
  ahci_hba->ghc &= ~(1u << 1); /* Disable HBA interrupts. */
  pci_set_bus_mastering(pci, false);
  ahci_pm_suspended = true;
  return 0;
}

static int ahci_pm_resume(struct device *dev) {
  struct pci_device *pci = dev ? dev->driver_data : NULL;
  if (!pci || !ahci_hba)
    return -1;
  if (!ahci_pm_suspended)
    return 0;
  if (!pci_restore_bars(pci))
    return -5;
  pci_config_write16(pci->bus, pci->slot, pci->func, 0x04,
                     ahci_pm_saved_command);
  ahci_hba->ghc |= 1u << 31; /* Keep AHCI mode enabled. */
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
