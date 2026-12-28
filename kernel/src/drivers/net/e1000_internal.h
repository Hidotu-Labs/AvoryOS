/* Shared by e1000.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_NET_E1000_INTERNAL_H
#define SRC_DRIVERS_NET_E1000_INTERNAL_H

#include "drivers/net/e1000.h"
#include "drivers/net/e1000_regs.h"
#include "console/klog.h"
#include <ascension/cpu/tsc.h>
#include "drivers/manager/device.h"
#include "drivers/pci/pci.h"
#include "drivers/pci/pci_irq.h"
#include <ascension/fs/sysfs_pci.h>
#include "hal/hal.h"
#include "lib/string.h"
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/mm/dma_alloc.h>
#include "net/core.h"
#include "apic/lapic_timer.h"
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include "smp/smp.h"
#include <ascension/socket/af_netlink.h>

#define PCI_COMMAND_MEMORY (1u << 1)
#define PCI_COMMAND_MASTER (1u << 2)
#define PCI_COMMAND_INTX_DISABLE (1u << 10)
#define RESET_TIMEOUT_MS 100u
#define RX_INT_MASK (E1000_INT_RXDMT0 | E1000_INT_RXO | E1000_INT_RXT0)

struct e1000_profile {
  const char *driver_name;
  const char *log_tag;
  uint16_t vendor_id;
  uint16_t device_id;
  uint32_t mmio_size;
  uint32_t eerd_start;
  uint32_t eerd_done;
  uint8_t eerd_address_shift;
  uint8_t eerd_data_shift;
};

struct e1000 {
  const struct e1000_profile *profile;
  struct pci_device *pci;
  volatile uint8_t *regs;
  uint16_t saved_command;
  uint8_t mac[6];
  uint64_t cycles_per_ms;
  struct net_device netdev;
  spinlock_t lock;
  struct pci_irq irq;
  dma_buffer_t *rx_ring, *tx_ring, *rx_data, *tx_data;
  uint16_t rx_next, tx_next, tx_clean, tx_pending;
  bool bound, active, rx_discard, rx_poll_pending, quarantined;
  /* Only task context takes changing; IRQ/data paths take lock and check active. */
  bool changing, carrier, notify_link, test_configured, test_stall, restore_default;
  wait_queue_t changing_wq;
  uint64_t tx_progress_ms;
  uint32_t last_cause;
};

extern const char *kernel_boot_cmdline;

extern struct e1000 e1000_controllers[NET_DEVICE_MAX];
extern bool shutting_down, monitor_started, monitor_changing;
extern wait_queue_t monitor_wait;
void wait_flag_lock(bool *flag, wait_queue_t *wq);
bool e1000_wait32(struct e1000 *dev, uint32_t reg, uint32_t mask,
                   uint32_t expected, unsigned timeout_ms);
void delay_ms(struct e1000 *dev, unsigned ms);
void e1000_quiesce(struct e1000 *dev);
bool read_mac(struct e1000 *dev);
int e1000_transmit(struct net_device *netdev, const void *frame, size_t length);
bool drain_rx(struct e1000 *dev);
bool start_device(struct e1000 *dev);
bool e1000_start(struct net_device *netdev);
bool link_up(struct net_device *netdev);
void e1000_stop(struct net_device *netdev);
void service_device(struct e1000 *dev);
void service_worker(void);

static inline void wait_flag_unlock(bool *flag, wait_queue_t *wq) {
  __atomic_clear(flag, __ATOMIC_RELEASE);
  wait_queue_wake_one(wq);
}

static inline void lifecycle_lock(struct e1000 *dev) {
  wait_flag_lock(&dev->changing, &dev->changing_wq);
}

static inline void lifecycle_unlock(struct e1000 *dev) {
  wait_flag_unlock(&dev->changing, &dev->changing_wq);
}

static inline uint32_t read32(struct e1000 *dev, uint32_t reg) {
  return *(volatile uint32_t *)(dev->regs + reg);
}

static inline void write32(struct e1000 *dev, uint32_t reg, uint32_t value) {
  *(volatile uint32_t *)(dev->regs + reg) = value;
}

static inline void flush(struct e1000 *dev) {
  (void)read32(dev, E1000_STATUS);
}

static inline void set_command(struct e1000 *dev, uint16_t command) {
  struct pci_device *pci = dev->pci;
  pci_config_write16(pci->bus, pci->slot, pci->func, 0x04, command);
}

#endif
