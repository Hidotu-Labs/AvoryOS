#include "pci_internal.h"

static void pci_scan_bus(uint8_t bus);
struct pci_device pci_devices[PCI_MAX_DEVICES];
uint32_t device_count = 0;
static struct bus_type pci_bus = {.name = "pci"};

struct bus_type *asc_pci_bus_type(void) { return &pci_bus; }

/* Keep the requested transaction width: PCI status registers contain
 * write-one-to-clear bits, so widening a byte/word write into a dword RMW
 * changes neighboring registers. CF8/CFC also share one address latch across
 * CPUs and IRQ handlers; hold the native IRQ-saving lock for each transfer.
 */
spinlock_t pci_config_lock = SPINLOCK_INIT;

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

uint64_t pci_probe_bar_size_unlocked(uint8_t bus, uint8_t slot,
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

// Device scanning

static bool scanned_bus[256];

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

  struct pci_device *dev = &pci_devices[device_count];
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
    if (pci_devices[i].class_code == class_code &&
        pci_devices[i].subclass == subclass) {
      return &pci_devices[i];
    }
  }
  return NULL;
}

struct pci_device *pci_find_device_by_id(uint16_t vendor_id,
                                         uint16_t device_id) {
  for (uint32_t i = 0; i < device_count; i++) {
    if (pci_devices[i].vendor_id == vendor_id &&
        pci_devices[i].device_id == device_id) {
      return &pci_devices[i];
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
