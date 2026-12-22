#include "drivers/pci/pci.h"
#include "console/console.h"
#include "console/klog.h"
#include "drivers/manager/device.h"
#include "drivers/pci/pcie.h"
#include <ascension/io/io.h>
#include "lock/spinlock.h"
#include "lib/string.h"
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <stddef.h>
static struct pci_device devices[PCI_MAX_DEVICES];
static uint32_t device_count = 0;
static struct bus_type pci_bus = {.name = "pci"};

struct bus_type *asc_pci_bus_type(void) { return &pci_bus; }

/* Keep the requested transaction width: PCI status registers contain
 * write-one-to-clear bits, so widening a byte/word write into a dword RMW
 * changes neighboring registers. CF8/CFC also share one address latch across
 * CPUs and IRQ handlers; hold the native IRQ-saving lock for each transfer.
 */
static spinlock_t pci_config_lock = SPINLOCK_INIT;

static uint32_t pci_config_address(uint8_t bus, uint8_t slot, uint8_t func,
                                   uint16_t offset) {
  return (1u << 31) | ((uint32_t)bus << 16) | ((uint32_t)slot << 11) |
         ((uint32_t)func << 8) | (offset & 0xFC);
}

uint32_t pci_config_read32(uint8_t bus, uint8_t slot, uint8_t func,
                           uint16_t offset) {
  if (pcie_available(bus))
    return pcie_config_read32(bus, slot, func, offset);
  if (offset > 255 || slot >= 32 || func >= 8 || (offset & 3))
    return 0xFFFFFFFF;
  spinlock_acquire(&pci_config_lock);
  outl(PCI_CONFIG_ADDRESS, pci_config_address(bus, slot, func, offset));
  uint32_t value = inl(PCI_CONFIG_DATA);
  spinlock_release(&pci_config_lock);
  return value;
}

void pci_config_write32(uint8_t bus, uint8_t slot, uint8_t func,
                        uint16_t offset, uint32_t value) {
  if (pcie_available(bus)) {
    pcie_config_write32(bus, slot, func, offset, value);
    return;
  }
  if (offset > 255 || slot >= 32 || func >= 8 || (offset & 3))
    return;
  spinlock_acquire(&pci_config_lock);
  outl(PCI_CONFIG_ADDRESS, pci_config_address(bus, slot, func, offset));
  outl(PCI_CONFIG_DATA, value);
  spinlock_release(&pci_config_lock);
}

uint16_t pci_config_read16(uint8_t bus, uint8_t slot, uint8_t func,
                           uint16_t offset) {
  if (pcie_available(bus))
    return pcie_config_read16(bus, slot, func, offset);
  if (offset > 255 || slot >= 32 || func >= 8 || (offset & 1))
    return 0xFFFF;
  spinlock_acquire(&pci_config_lock);
  outl(PCI_CONFIG_ADDRESS, pci_config_address(bus, slot, func, offset));
  uint16_t value = inw(PCI_CONFIG_DATA + (offset & 2));
  spinlock_release(&pci_config_lock);
  return value;
}

void pci_config_write16(uint8_t bus, uint8_t slot, uint8_t func,
                        uint16_t offset, uint16_t value) {
  if (pcie_available(bus)) {
    pcie_config_write16(bus, slot, func, offset, value);
    return;
  }
  if (offset > 255 || slot >= 32 || func >= 8 || (offset & 1))
    return;
  spinlock_acquire(&pci_config_lock);
  outl(PCI_CONFIG_ADDRESS, pci_config_address(bus, slot, func, offset));
  outw(PCI_CONFIG_DATA + (offset & 2), value);
  spinlock_release(&pci_config_lock);
}

uint8_t pci_config_read8(uint8_t bus, uint8_t slot, uint8_t func,
                           uint16_t offset) {
  if (pcie_available(bus))
    return pcie_config_read8(bus, slot, func, offset);
  if (offset > 255 || slot >= 32 || func >= 8)
    return 0xFF;
  spinlock_acquire(&pci_config_lock);
  outl(PCI_CONFIG_ADDRESS, pci_config_address(bus, slot, func, offset));
  uint8_t value = inb(PCI_CONFIG_DATA + (offset & 3));
  spinlock_release(&pci_config_lock);
  return value;
}

void pci_config_write8(uint8_t bus, uint8_t slot, uint8_t func,
                        uint16_t offset, uint8_t value) {
  if (pcie_available(bus)) {
    pcie_config_write8(bus, slot, func, offset, value);
    return;
  }
  if (offset > 255 || slot >= 32 || func >= 8)
    return;
  spinlock_acquire(&pci_config_lock);
  outl(PCI_CONFIG_ADDRESS, pci_config_address(bus, slot, func, offset));
  outb(PCI_CONFIG_DATA + (offset & 3), value);
  spinlock_release(&pci_config_lock);
}

// Helpers


static void print_uint32(uint32_t num) {
  if (num == 0) {
    console_putchar('0');
    return;
  }
  char buf[10];
  int i = 0;
  while (num > 0) {
    buf[i++] = '0' + (num % 10);
    num /= 10;
  }
  while (i > 0) {
    console_putchar(buf[--i]);
  }
}

static uint64_t pci_probe_bar_size_unlocked(uint8_t bus, uint8_t slot,
                                            uint8_t func, uint8_t index,
                                            uint32_t raw) {
  uint16_t reg = (uint16_t)(0x10 + index * 4);
  bool io = (raw & 1U) != 0;
  bool wide = !io && (((raw >> 1) & 3U) == 2U) && index < 5;
  uint32_t high = wide ? pci_config_read32(bus, slot, func, reg + 4) : 0;
  pci_config_write32(bus, slot, func, reg, 0xffffffffU);
  if (wide)
    pci_config_write32(bus, slot, func, reg + 4, 0xffffffffU);
  uint32_t mask_low = pci_config_read32(bus, slot, func, reg);
  uint32_t mask_high =
      wide ? pci_config_read32(bus, slot, func, reg + 4) : 0;
  pci_config_write32(bus, slot, func, reg, raw);
  if (wide)
    pci_config_write32(bus, slot, func, reg + 4, high);
  if (io) {
    uint32_t mask = mask_low & ~3U;
    return mask ? (uint64_t)(~mask + 1U) : 0;
  }
  uint64_t mask = wide ? ((uint64_t)mask_high << 32) | (mask_low & ~0xfU)
                       : (uint64_t)(mask_low & ~0xfU);
  return mask ? (wide ? ~mask + 1ULL
                      : (uint64_t)(~(uint32_t)mask + 1U))
              : 0;
}

static uint64_t pci_probe_bar_size(uint8_t bus, uint8_t slot, uint8_t func,
                                   uint8_t index, uint32_t raw) {
  uint16_t command = pci_config_read16(bus, slot, func, 0x04);
  pci_config_write16(bus, slot, func, 0x04, command & ~3U);
  uint64_t size = pci_probe_bar_size_unlocked(bus, slot, func, index, raw);
  pci_config_write16(bus, slot, func, 0x04, command);
  return size;
}

// Device scanning

static bool scanned_bus[256];
static void pci_scan_bus(uint8_t bus);

static void pci_check_function(uint8_t bus, uint8_t slot, uint8_t func) {
  uint32_t reg0 = pci_config_read32(bus, slot, func, 0x00);
  uint16_t vendor_id = reg0 & 0xFFFF;
  uint16_t device_id = reg0 >> 16;

  if (vendor_id == 0xFFFF)
    return; // No device
  if (device_count >= PCI_MAX_DEVICES)
    return;

  uint32_t reg2 = pci_config_read32(bus, slot, func, 0x08);
  uint32_t reg3 = pci_config_read32(bus, slot, func, 0x0C);
  uint32_t reg_irq = pci_config_read32(bus, slot, func, 0x3C);

  struct pci_device *dev = &devices[device_count];
  memset(dev, 0, sizeof(*dev)); /* re-enumeration must not keep stale BARs */
  dev->bus = bus;
  dev->slot = slot;
  dev->func = func;
  dev->vendor_id = vendor_id;
  dev->device_id = device_id;
  dev->class_code = (reg2 >> 24) & 0xFF;
  dev->subclass = (reg2 >> 16) & 0xFF;
  dev->prog_if = (reg2 >> 8) & 0xFF;
  dev->header_type = (reg3 >> 16) & 0xFF;
  dev->irq_line = reg_irq & 0xFF;

  // Name the device by its PCI bus:slot.function address (BDF).
  char dev_name[16];
  snprintf(dev_name, sizeof(dev_name), "0000:%02x:%02x.%x", bus, slot, func);

  struct device *seg_dev = device_find_by_path("/sys/pci/seg0");
  if (!seg_dev)
    seg_dev = device_find_by_path("/sys/pci"); // Fallback

  struct device *pci_node = device_create_on_bus(&pci_bus, seg_dev, dev_name);
  if (pci_node) {
    pci_node->vendor_id = vendor_id;
    pci_node->device_id = device_id;
    pci_node->pci_class = dev->class_code;
    pci_node->pci_subclass = dev->subclass;
    pci_node->pci_prog_if = dev->prog_if;
    /* PCI bridges are platform topology. ACPI/QEMU keeps their S3 transition
     * with the chipset instead of treating them as ordinary endpoint devices. */
    if (dev->class_code == 0x06)
      pci_node->pm_managed_by_core = true;
    dev->kernel_device = pci_node;
  }

  if ((dev->header_type & 0x7F) == 0x00) {
    bool any_bar = false;
    for (int i = 0; i < 6; i++) {
      dev->bar[i] = pci_config_read32(bus, slot, func, 0x10 + i * 4);
      if (dev->bar[i] && dev->bar[i] != 0xffffffffU)
        any_bar = true;
    }
    if (any_bar) {
      uint16_t command = pci_config_read16(bus, slot, func, 0x04);
      pci_config_write16(bus, slot, func, 0x04, command & ~3U);
      for (int i = 0; i < 6; i++) {
        uint32_t bar = dev->bar[i];
        if (!bar || bar == 0xffffffffU)
          continue;
        bool io = (bar & 1U) != 0;
        bool wide = !io && (((bar >> 1) & 3U) == 2U) && i < 5;
        uint64_t start = io ? (bar & ~3U) : (bar & ~0xfU);
        if (wide)
          start |= (uint64_t)dev->bar[i + 1] << 32;
        uint64_t size =
            pci_probe_bar_size_unlocked(bus, slot, func, (uint8_t)i, bar);
        char name[8];
        snprintf(name, sizeof(name), "bar%d", i);
        device_add_resource(pci_node, io ? RES_IO : RES_MEM, name, start,
                            size ? start + size - 1 : start);
        dev->bar_size[i] = size;
        if (wide) {
          dev->bar_size[i + 1] = 0; /* high dword of a 64-bit BAR */
          i++;
        }
      }
      pci_config_write16(bus, slot, func, 0x04, command);
    }
  }
  device_add_resource(pci_node, RES_IRQ, "irq", dev->irq_line, dev->irq_line);

  dm_probe_device(pci_node);

  device_count++;

  if (dev->class_code == 0x06 && dev->subclass == 0x04) {
    uint32_t buses = pci_config_read32(bus, slot, func, 0x18);
    uint8_t secondary = (buses >> 8) & 0xFF;
    uint8_t subordinate = (buses >> 16) & 0xFF;
    if (secondary > 0 && subordinate >= secondary) {
      for (uint16_t b = secondary; b <= subordinate; b++)
        pci_scan_bus((uint8_t)b);
    }
  }
}

static void pci_check_device(uint8_t bus, uint8_t slot) {
  uint32_t reg0 = pci_config_read32(bus, slot, 0, 0x00);
  uint16_t vendor_id = reg0 & 0xFFFF;
  if (vendor_id == 0xFFFF)
    return;

  pci_check_function(bus, slot, 0);

  // Check if multi-function device
  uint32_t reg3 = pci_config_read32(bus, slot, 0, 0x0C);
  uint8_t header_type = (reg3 >> 16) & 0xFF;
  if (header_type & 0x80) {
    for (uint8_t func = 1; func < 8; func++) {
      pci_check_function(bus, slot, func);
    }
  }
}

static void pci_scan_bus(uint8_t bus) {
  if (scanned_bus[bus])
    return;
  scanned_bus[bus] = true;
  for (uint8_t slot = 0; slot < 32; slot++) {
    pci_check_device(bus, slot);
  }
}

// Public API

void pci_init(void) {
  dm_register_bus(&pci_bus);
  struct device *sys_node = device_find_by_path("/sys");
  struct device *pci_root = device_find_by_path("/sys/pci");
  if (!pci_root)
    pci_root = device_create(sys_node, "pci");
  if (pci_root && !device_find_by_path("/sys/pci/seg0"))
    device_create(pci_root, "seg0");

  pcie_init();
  device_count = 0;
  memset(scanned_bus, 0, sizeof(scanned_bus));
  console_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                              " Scanning PCI bus...\n");

  pci_scan_bus(0);
  uint32_t root_reg3 = pci_config_read32(0, 0, 0, 0x0C);
  if (((root_reg3 >> 16) & 0x80) != 0) {
    for (uint8_t func = 1; func < 8; func++) {
      if ((pci_config_read32(0, 0, func, 0x00) & 0xFFFF) != 0xFFFF)
        pci_scan_bus(func);
    }
  }

  console_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " PCI: Found ");
  print_uint32(device_count);
  console_puts(" device(s). Dumping Device Tree...\n");

  dm_dump_tree();
}

struct pci_device *pci_find_device(uint8_t class_code, uint8_t subclass) {
  for (uint32_t i = 0; i < device_count; i++) {
    if (devices[i].class_code == class_code &&
        devices[i].subclass == subclass) {
      return &devices[i];
    }
  }
  return NULL;
}

struct pci_device *pci_find_device_by_id(uint16_t vendor_id,
                                         uint16_t device_id) {
  for (uint32_t i = 0; i < device_count; i++) {
    if (devices[i].vendor_id == vendor_id &&
        devices[i].device_id == device_id) {
      return &devices[i];
    }
  }
  return NULL;
}

void pci_set_bus_mastering(struct pci_device *dev, bool enabled) {
  if (!dev)
    return;
  uint16_t command =
      pci_config_read16(dev->bus, dev->slot, dev->func, 0x04);
  if (enabled)
    command |= (1U << 2);
  else
    command &= ~(1U << 2);
  pci_config_write16(dev->bus, dev->slot, dev->func, 0x04, command);
}

void pci_enable_bus_mastering(struct pci_device *dev) {
  pci_set_bus_mastering(dev, true);
}

uint8_t asc_pci_find_capability(struct pci_device *dev, uint8_t cap_id) {
  if (!dev)
    return 0;
  uint16_t status = pci_config_read16(dev->bus, dev->slot, dev->func, 0x06);
  if (!(status & (1 << 4)))
    return 0; // Capabilities bit not set

  uint8_t header = dev->header_type & 0x7f;
  if (header > 2)
    return 0;
  uint8_t cap_ptr = pci_config_read8(dev->bus, dev->slot, dev->func,
                                    header == 2 ? 0x14 : 0x34);
  for (unsigned int remaining = 48; remaining && cap_ptr >= 0x40; remaining--) {
    cap_ptr &= ~3u;
    uint16_t cap_reg =
        pci_config_read16(dev->bus, dev->slot, dev->func, cap_ptr);
    if ((cap_reg & 0xff) == 0xff)
      break;
    if ((cap_reg & 0xFF) == cap_id)
      return cap_ptr;
    cap_ptr = (cap_reg >> 8) & 0xFF;
  }
  return 0;
}

uint64_t pci_bar_phys(struct pci_device *dev, uint8_t bir) {
  if (!dev || bir >= 6 || (dev->bar[bir] & 1U)) return 0;
  uint64_t phys = dev->bar[bir] & ~0xFULL;
  if (((dev->bar[bir] >> 1) & 3U) == 2U && bir < 5)
    phys |= (uint64_t)dev->bar[bir + 1] << 32;
  return phys;
}

bool pci_restore_bars(struct pci_device *dev) {
  if (!dev || (dev->header_type & 0x7FU) != 0)
    return false;

  uint8_t pm_cap = asc_pci_find_capability(dev, PCI_CAP_ID_PM);
  if (pm_cap) {
    uint16_t pmcsr = pci_config_read16(dev->bus, dev->slot, dev->func,
                                       (uint16_t)pm_cap + 4);
    if (pmcsr == 0xFFFF)
      return false;
    if (pmcsr & 0x0003U) {
      /* PME_STATUS is write-one-to-clear; do not replay it while returning
       * the endpoint to D0. */
      pci_config_write16(dev->bus, dev->slot, dev->func,
                         (uint16_t)pm_cap + 4,
                         pmcsr & ~(0x8003U));
      for (int i = 0; i < 10000; i++)
        io_wait();
    }
    if (pci_config_read16(dev->bus, dev->slot, dev->func,
                          (uint16_t)pm_cap + 4) & 0x0003U) {
      kprintf("[PCI] could not return %04x:%02x:%02x.%x to D0\n",
            dev->vendor_id, dev->bus, dev->slot, dev->func);
      return false;
    }
  }

  uint16_t command =
      pci_config_read16(dev->bus, dev->slot, dev->func, 0x04);
  pci_config_write16(dev->bus, dev->slot, dev->func, 0x04,
                     command & ~0x0007U);

  bool ok = true;
  for (uint8_t i = 0; i < 6; i++) {
    uint16_t offset = (uint16_t)(0x10 + i * 4);
    uint32_t saved = dev->bar[i];
    uint32_t current =
        pci_config_read32(dev->bus, dev->slot, dev->func, offset);
    bool is_io = (saved & 1U) != 0;
    bool is_64 = !is_io && (((saved >> 1) & 3U) == 2U) && i < 5;

    if (current != saved) {
      kprintf("[PCI] restoring %04x:%02x:%02x.%x BAR%u %08x -> %08x\n",
            dev->vendor_id, dev->bus, dev->slot, dev->func, i, current, saved);
      pci_config_write32(dev->bus, dev->slot, dev->func, offset, saved);
    }
    if (is_64) {
      uint32_t saved_hi = dev->bar[i + 1];
      uint32_t current_hi = pci_config_read32(
          dev->bus, dev->slot, dev->func, (uint16_t)(offset + 4));
      if (current_hi != saved_hi)
        pci_config_write32(dev->bus, dev->slot, dev->func,
                           (uint16_t)(offset + 4), saved_hi);
      if (pci_config_read32(dev->bus, dev->slot, dev->func,
                            (uint16_t)(offset + 4)) != saved_hi)
        ok = false;
      i++;
    }
    if (pci_config_read32(dev->bus, dev->slot, dev->func, offset) != saved)
      ok = false;
  }

  if (ok && dev->irq_line != 0 && dev->irq_line != 0xFF) {
    uint32_t intr =
        pci_config_read32(dev->bus, dev->slot, dev->func, 0x3C);
    if ((uint8_t)(intr & 0xFFU) != dev->irq_line) {
      intr = (intr & ~0xFFU) | (uint32_t)dev->irq_line;
      pci_config_write32(dev->bus, dev->slot, dev->func, 0x3C, intr);
    }
  }

  if (!ok)
    kprintf("[PCI] BAR restore failed for %04x:%02x:%02x.%x\n",
          dev->vendor_id, dev->bus, dev->slot, dev->func);
  return ok;
}

static struct {
  bool valid_mch;
  uint16_t mch_cmd;
  uint32_t mch_pciexbar_lo;
  uint32_t mch_pciexbar_hi;

  bool valid_lpc;
  uint16_t lpc_cmd;
  uint32_t lpc_pmbase;
  uint32_t lpc_acpi_ctrl;
  uint32_t lpc_pirq_ad;
  uint32_t lpc_pirq_eh;
  uint32_t lpc_rcba;

  bool valid_amd_lpc;
  uint16_t amd_lpc_cmd;
  uint32_t amd_lpc_io_decode;
  uint32_t amd_lpc_iomem_decode;
  uint32_t amd_lpc_mem_range;
  uint32_t amd_lpc_wide_io;
  uint32_t amd_lpc_alt_wide_io_en;
} pci_platform_s3_state;

static uint32_t pci_legacy_read32(uint8_t bus, uint8_t slot, uint8_t func,
                                  uint16_t offset) {
  spinlock_acquire(&pci_config_lock);
  outl(PCI_CONFIG_ADDRESS, pci_config_address(bus, slot, func, offset));
  uint32_t val = inl(PCI_CONFIG_DATA);
  spinlock_release(&pci_config_lock);
  return val;
}

static void pci_legacy_write32(uint8_t bus, uint8_t slot, uint8_t func,
                               uint16_t offset, uint32_t value) {
  spinlock_acquire(&pci_config_lock);
  outl(PCI_CONFIG_ADDRESS, pci_config_address(bus, slot, func, offset));
  outl(PCI_CONFIG_DATA, value);
  spinlock_release(&pci_config_lock);
}

static void pci_legacy_write16(uint8_t bus, uint8_t slot, uint8_t func,
                               uint16_t offset, uint16_t value) {
  spinlock_acquire(&pci_config_lock);
  outl(PCI_CONFIG_ADDRESS, pci_config_address(bus, slot, func, offset));
  outw(PCI_CONFIG_DATA + (offset & 2), value);
  spinlock_release(&pci_config_lock);
}

static void pci_restore_reg32_if_changed(uint8_t bus, uint8_t slot, uint8_t func,
                                         uint16_t offset, uint32_t saved) {
  uint32_t current = pci_config_read32(bus, slot, func, offset);
  if (current != saved) {
    kprintf("[PCI] restoring %02x:%02x.%x reg 0x%02x %08x -> %08x\n",
          bus, slot, func, offset, current, saved);
    pci_config_write32(bus, slot, func, offset, saved);
  }
}

void pci_save_platform_s3_state(void) {
  memset(&pci_platform_s3_state, 0, sizeof(pci_platform_s3_state));

  if ((pci_legacy_read32(0, 0, 0, 0x00) & 0xFFFFU) == 0x8086U) {
    pci_platform_s3_state.valid_mch = true;
    pci_platform_s3_state.mch_cmd =
        (uint16_t)(pci_legacy_read32(0, 0, 0, 0x04) & 0xFFFFU);
    pci_platform_s3_state.mch_pciexbar_lo = pci_legacy_read32(0, 0, 0, 0x60);
    pci_platform_s3_state.mch_pciexbar_hi = pci_legacy_read32(0, 0, 0, 0x64);
  }

  if ((pci_legacy_read32(0, 0x1F, 0, 0x00) & 0xFFFFU) == 0x8086U) {
    pci_platform_s3_state.valid_lpc = true;
    pci_platform_s3_state.lpc_cmd =
        (uint16_t)(pci_legacy_read32(0, 0x1F, 0, 0x04) & 0xFFFFU);
    pci_platform_s3_state.lpc_pmbase = pci_legacy_read32(0, 0x1F, 0, 0x40);
    pci_platform_s3_state.lpc_acpi_ctrl = pci_legacy_read32(0, 0x1F, 0, 0x44);
    pci_platform_s3_state.lpc_pirq_ad = pci_legacy_read32(0, 0x1F, 0, 0x60);
    pci_platform_s3_state.lpc_pirq_eh = pci_legacy_read32(0, 0x1F, 0, 0x68);
    pci_platform_s3_state.lpc_rcba = pci_legacy_read32(0, 0x1F, 0, 0xF0);
  }

  uint16_t amd_vendor =
      (uint16_t)(pci_legacy_read32(0, 0x14, 3, 0x00) & 0xFFFFU);
  if (amd_vendor == 0x1022U || amd_vendor == 0x1002U) {
    uint32_t amd_class = pci_legacy_read32(0, 0x14, 3, 0x08);
    if ((amd_class >> 16) == 0x0601U) {
      pci_platform_s3_state.valid_amd_lpc = true;
      pci_platform_s3_state.amd_lpc_cmd =
          (uint16_t)(pci_legacy_read32(0, 0x14, 3, 0x04) & 0xFFFFU);
      pci_platform_s3_state.amd_lpc_io_decode =
          pci_legacy_read32(0, 0x14, 3, 0x44);
      pci_platform_s3_state.amd_lpc_iomem_decode =
          pci_legacy_read32(0, 0x14, 3, 0x48);
      pci_platform_s3_state.amd_lpc_mem_range =
          pci_legacy_read32(0, 0x14, 3, 0x4C);
      pci_platform_s3_state.amd_lpc_wide_io =
          pci_legacy_read32(0, 0x14, 3, 0x64);
      pci_platform_s3_state.amd_lpc_alt_wide_io_en =
          pci_legacy_read32(0, 0x14, 3, 0x74);
    }
  }
}

void pci_restore_platform_s3_state(void) {
  if (pci_platform_s3_state.valid_mch) {
    /* Restore PCIEXBAR via legacy CF8/CFC before any ECAM MMIO accesses run. */
    pci_legacy_write32(0, 0, 0, 0x64, pci_platform_s3_state.mch_pciexbar_hi);
    pci_legacy_write32(0, 0, 0, 0x60, pci_platform_s3_state.mch_pciexbar_lo);
    pci_legacy_write16(0, 0, 0, 0x04, pci_platform_s3_state.mch_cmd);
  }

  if (pci_platform_s3_state.valid_lpc) {
    pci_config_write32(0, 0x1F, 0, 0x40, pci_platform_s3_state.lpc_pmbase);
    pci_config_write32(0, 0x1F, 0, 0x44, pci_platform_s3_state.lpc_acpi_ctrl);
    pci_config_write32(0, 0x1F, 0, 0x60, pci_platform_s3_state.lpc_pirq_ad);
    pci_config_write32(0, 0x1F, 0, 0x68, pci_platform_s3_state.lpc_pirq_eh);
    pci_config_write32(0, 0x1F, 0, 0xF0, pci_platform_s3_state.lpc_rcba);
    pci_config_write16(0, 0x1F, 0, 0x04, pci_platform_s3_state.lpc_cmd);
  }

  if (pci_platform_s3_state.valid_amd_lpc) {
    pci_restore_reg32_if_changed(0, 0x14, 3, 0x44,
                                 pci_platform_s3_state.amd_lpc_io_decode);
    pci_restore_reg32_if_changed(0, 0x14, 3, 0x48,
                                 pci_platform_s3_state.amd_lpc_iomem_decode);
    pci_restore_reg32_if_changed(0, 0x14, 3, 0x4C,
                                 pci_platform_s3_state.amd_lpc_mem_range);
    pci_restore_reg32_if_changed(0, 0x14, 3, 0x64,
                                 pci_platform_s3_state.amd_lpc_wide_io);
    pci_restore_reg32_if_changed(0, 0x14, 3, 0x74,
                                 pci_platform_s3_state.amd_lpc_alt_wide_io_en);
    uint16_t cmd = pci_config_read16(0, 0x14, 3, 0x04);
    if (cmd != pci_platform_s3_state.amd_lpc_cmd) {
      kprintf("[PCI] restoring 00:14.3 reg 0x04 %04x -> %04x\n",
            cmd, pci_platform_s3_state.amd_lpc_cmd);
      pci_config_write16(0, 0x14, 3, 0x04, pci_platform_s3_state.amd_lpc_cmd);
    }
  }
}

void *pci_map_mmio(uint64_t phys, uint64_t length) {
  if (!phys || !length)
    return NULL;
  /* phys+length must not wrap (a device-supplied length near 2^64
   * previously mapped an arbitrary wrapped range as MMIO), and cap the
   * mapping at 1 GiB like pci_map_bar() does for BARs: this helper is
   * for register windows, not multi-GB apertures. */
  if (length - 1 > UINT64_MAX - phys || length > (1ULL << 30)) {
    kprintf("[PCI] Refusing unreasonable MMIO length phys=0x%llx len=0x%llx\n",
          (unsigned long long)phys, (unsigned long long)length);
    return NULL;
  }

  uint64_t hhdm = pmm_get_hhdm_offset();
  uint64_t first = phys & ~0xFFFULL;
  uint64_t last = (phys + length - 1) & ~0xFFFULL;
  uint64_t *pml4 = vmm_get_active_pml4();
  uint64_t flags = PAGE_FLAG_PRESENT | PAGE_FLAG_RW | PAGE_FLAG_PCD |
                   PAGE_FLAG_PWT | PAGE_FLAG_NX;

  /* Count pages down instead of `page <= last` so the loop terminates
   * even for a range ending at the top of the address space. */
  uint64_t pages_left = (last - first) / PAGE_SIZE + 1;
  uint64_t page = first;
  while (pages_left > 0) {
    uint64_t virt = page + hhdm;
    uint64_t remaining = pages_left * PAGE_SIZE;

    /* 2 MB huge page optimization: if both phys and virt are 2 MB aligned
     * and at least 2 MB remains, attempt a huge page PDE mapping. */
    if ((page & 0x1FFFFFULL) == 0 &&
        (virt & 0x1FFFFFULL) == 0 &&
        remaining >= 0x200000ULL) {
      if (vmm_map_huge_page(pml4, virt, page, flags)) {
        page += 0x200000ULL;
        pages_left -= 0x200000ULL / PAGE_SIZE;
        continue;
      }
    }

    /* 4 KB fallback / boundary mapping */
    if (!vmm_virt_to_phys(pml4, virt) &&
        !vmm_map_page(pml4, virt, page, flags)) {
      kprintf("[PCI] Failed to map MMIO page phys=0x%llx virt=0x%llx\n",
            (unsigned long long)page, (unsigned long long)virt);
      return NULL;
    }
    page += PAGE_SIZE;
    pages_left--;
  }

  return (void *)(phys + hhdm);
}

void *pci_map_bar(struct pci_device *dev, int bar_idx, uint64_t *out_size) {
  if (!dev || bar_idx < 0 || bar_idx >= 6)
    return NULL;

  if (dev->bar[bar_idx] & 1U) {
    /* I/O port BAR, not MMIO */
    return NULL;
  }

  uint64_t phys = pci_bar_phys(dev, (uint8_t)bar_idx);
  if (!phys)
    return NULL;

  uint64_t size = dev->bar_size[bar_idx];
  if (!size) {
    size = pci_probe_bar_size(dev->bus, dev->slot, dev->func, (uint8_t)bar_idx,
                              dev->bar[bar_idx]);
    dev->bar_size[bar_idx] = size;
  }

  if (out_size)
    *out_size = size;

  if (!size)
    return NULL;

  /* Cap absurd BAR sizes to prevent unbounded loops */
  if (size > (1024ULL * 1024 * 1024)) {
    kprintf("[PCI] Refusing unreasonable BAR%d size: 0x%llx\n",
          bar_idx, (unsigned long long)size);
    return NULL;
  }

  return pci_map_mmio(phys, size);
}

bool pci_msix_init(struct pci_device *dev, struct pci_msix *msix) {
  if (!dev || !msix) return false;
  memset(msix, 0, sizeof(*msix));
  uint8_t cap = asc_pci_find_capability(dev, PCI_CAP_ID_MSIX);
  if (!cap) return false;
  uint16_t control = pci_config_read16(dev->bus, dev->slot, dev->func, cap + 2);
  uint32_t table_info = pci_config_read32(dev->bus, dev->slot, dev->func, cap + 4);
  uint8_t bir = table_info & 7U;
  uint16_t count = (control & 0x7FFU) + 1U;
  /* BIR must name a real BAR: pci_bar_phys() returns 0 for bir >= 6,
   * which previously turned table_phys into the raw device offset
   * (masked writes then landed at arbitrary low phys addresses).
   * The table must also fit inside that BAR without wrapping. */
  if (bir >= 6) return false;
  uint64_t bar_phys = pci_bar_phys(dev, bir);
  if (!bar_phys) return false;
  uint64_t bar_size = dev->bar_size[bir];
  if (!bar_size) {
    bar_size = pci_probe_bar_size(dev->bus, dev->slot, dev->func, bir,
                                  dev->bar[bir]);
    dev->bar_size[bir] = bar_size;
  }
  uint64_t table_off = table_info & ~7U;
  uint64_t table_bytes = (uint64_t)count * 16U;
  if (!bar_size || bar_phys > UINT64_MAX - bar_size ||
      table_off > bar_size || table_bytes > bar_size - table_off)
    return false;
  uint64_t table_phys = bar_phys + table_off;
  if (!table_phys || !count) return false;
  if (!pci_map_mmio(table_phys, (uint64_t)count * 16U))
    return false;
  uint64_t hhdm = pmm_get_hhdm_offset();
  msix->dev = dev;msix->capability = cap;msix->table_size = count;
  msix->table = (volatile uint32_t *)(table_phys + hhdm);msix->initialized = true;
  /* Function-mask while callers populate entries. */
  pci_config_write16(dev->bus, dev->slot, dev->func, cap + 2,
                     (uint16_t)((control | (1U << 14)) & ~(1U << 15)));
  for (uint16_t i = 0; i < count; i++) msix->table[i * 4 + 3] = PCI_MSIX_VECTOR_MASK;
  return true;
}

bool pci_msix_program(struct pci_msix *msix, uint16_t entry,
                      uint8_t vector, uint8_t destination_apic) {
  if (!msix || !msix->initialized || entry >= msix->table_size || vector < 32)
    return false;
  volatile uint32_t *e = msix->table + entry * 4;
  e[3] = PCI_MSIX_VECTOR_MASK;
  e[0] = 0xFEE00000U | ((uint32_t)destination_apic << 12);
  e[1] = 0;e[2] = vector;
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  return true;
}

void pci_msix_mask(struct pci_msix *msix, uint16_t entry, bool masked) {
  if (!msix || !msix->initialized || entry >= msix->table_size) return;
  volatile uint32_t *control = msix->table + entry * 4 + 3;
  if (masked) *control |= PCI_MSIX_VECTOR_MASK; else *control &= ~PCI_MSIX_VECTOR_MASK;
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

bool pci_msix_enable(struct pci_msix *msix) {
  if (!msix || !msix->initialized) return false;
  struct pci_device *d = msix->dev;
  uint16_t control = pci_config_read16(d->bus, d->slot, d->func, msix->capability + 2);
  control = (uint16_t)((control | (1U << 15)) & ~(1U << 14));
  pci_config_write16(d->bus, d->slot, d->func, msix->capability + 2, control);
  msix->enabled = true;return true;
}

void pci_msix_disable(struct pci_msix *msix) {
  if (!msix || !msix->initialized) return;
  struct pci_device *d = msix->dev;
  uint16_t control = pci_config_read16(d->bus, d->slot, d->func, msix->capability + 2);
  pci_config_write16(d->bus, d->slot, d->func, msix->capability + 2,
                     (uint16_t)((control & ~(1U << 15)) | (1U << 14)));
  msix->enabled = false;
}

bool pci_msi_enable(struct pci_device *dev, struct pci_msi *msi,
                    uint8_t vector, uint8_t destination_apic) {
  if (!dev || !msi || vector < 32)
    return false;
  uint8_t cap = asc_pci_find_capability(dev, PCI_CAP_ID_MSI);
  if (!cap)
    return false;

  uint16_t control = pci_config_read16(dev->bus, dev->slot, dev->func, cap + 2);
  bool address_64 = (control & (1U << 7)) != 0;
  bool per_vector_mask = (control & (1U << 8)) != 0;
  uint16_t data_offset = address_64 ? 12 : 8;
  uint16_t mask_offset = address_64 ? 16 : 12;

  /* Program one fixed, edge-triggered message while delivery is disabled. */
  pci_config_write16(dev->bus, dev->slot, dev->func, cap + 2,
                     (uint16_t)(control & ~1U));
  pci_config_write32(dev->bus, dev->slot, dev->func, cap + 4,
                     0xFEE00000U | ((uint32_t)destination_apic << 12));
  if (address_64)
    pci_config_write32(dev->bus, dev->slot, dev->func, cap + 8, 0);
  pci_config_write16(dev->bus, dev->slot, dev->func, cap + data_offset,
                     vector);
  if (per_vector_mask) {
    uint32_t mask = pci_config_read32(dev->bus, dev->slot, dev->func,
                                      cap + mask_offset);
    pci_config_write32(dev->bus, dev->slot, dev->func, cap + mask_offset,
                       mask & ~1U);
  }

  control = (uint16_t)((control & ~(7U << 4)) | 1U);
  pci_config_write16(dev->bus, dev->slot, dev->func, cap + 2, control);
  msi->dev = dev;
  msi->capability = cap;
  msi->enabled = true;
  return true;
}

void pci_msi_disable(struct pci_msi *msi) {
  if (!msi || !msi->enabled || !msi->dev)
    return;
  struct pci_device *dev = msi->dev;
  uint16_t control = pci_config_read16(dev->bus, dev->slot, dev->func,
                                       msi->capability + 2);
  pci_config_write16(dev->bus, dev->slot, dev->func, msi->capability + 2,
                     (uint16_t)(control & ~1U));
  msi->enabled = false;
}

uint32_t pci_get_device_count(void) { return device_count; }

struct pci_device *asc_pci_get_device(uint32_t index) {
  if (index >= device_count)
    return NULL;
  return &devices[index];
}
