/* Shared by pci.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_PCI_PCI_INTERNAL_H
#define SRC_DRIVERS_PCI_PCI_INTERNAL_H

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

extern struct pci_device pci_devices[PCI_MAX_DEVICES];
extern uint32_t device_count;
extern spinlock_t pci_config_lock;
uint32_t pci_config_read32(uint8_t bus, uint8_t slot, uint8_t func,
                           uint16_t offset);
void pci_config_write32(uint8_t bus, uint8_t slot, uint8_t func,
                        uint16_t offset, uint32_t value);
uint16_t pci_config_read16(uint8_t bus, uint8_t slot, uint8_t func,
                           uint16_t offset);
void pci_config_write16(uint8_t bus, uint8_t slot, uint8_t func,
                        uint16_t offset, uint16_t value);
uint64_t pci_probe_bar_size_unlocked(uint8_t bus, uint8_t slot,
                                            uint8_t func, uint8_t index,
                                            uint32_t raw);
uint8_t asc_pci_find_capability(struct pci_device *dev, uint8_t cap_id);
uint64_t pci_bar_phys(struct pci_device *dev, uint8_t bir);

static inline uint32_t pci_config_address(uint8_t bus, uint8_t slot, uint8_t func,
                                   uint16_t offset) {
  return (1u << 31) | ((uint32_t)bus << 16) | ((uint32_t)slot << 11) |
         ((uint32_t)func << 8) | (offset & 0xFC);
}

#endif
