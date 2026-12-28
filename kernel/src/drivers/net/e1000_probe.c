#include "e1000_internal.h"
#define SERVICE_INTERVAL_MS 100u

static const struct e1000_profile profile_82540em = {
    .driver_name = "e1000",
    .log_tag = "E1000",
    .vendor_id = E1000_VENDOR,
    .device_id = E1000_82540EM,
    .mmio_size = E1000_MMIO_SIZE,
    .eerd_start = E1000_EERD_START,
    .eerd_done = E1000_EERD_DONE,
    .eerd_address_shift = E1000_EERD_ADDR_SHIFT,
    .eerd_data_shift = E1000_EERD_DATA_SHIFT,
};

/* QEMU e1000e models the Intel 82574L. Its EERD address and DONE fields use
 * the newer layout; keep it separate from the 82540EM profile above. */
static const struct e1000_profile profile_82574l = {
    .driver_name = "e1000e",
    .log_tag = "E1000E",
    .vendor_id = E1000_VENDOR,
    .device_id = E1000E_82574L,
    .mmio_size = E1000_MMIO_SIZE,
    .eerd_start = E1000E_EERD_START,
    .eerd_done = E1000E_EERD_DONE,
    .eerd_address_shift = E1000E_EERD_ADDR_SHIFT,
    .eerd_data_shift = E1000E_EERD_DATA_SHIFT,
};
static wait_queue_entry_t monitor_entry;

static const struct net_device_ops ops = {
    .start = e1000_start, .stop = e1000_stop, .link_up = link_up, .transmit = e1000_transmit,
};

void service_worker(void) {
  struct thread *self = sched_get_current();
  memset(&monitor_entry, 0, sizeof(monitor_entry));
  monitor_entry.thread = self;
  for (;;) {
    bool more_rx = false;
    for (unsigned i = 0; i < NET_DEVICE_MAX; i++) {
      struct e1000 *dev = &e1000_controllers[i];
      spinlock_acquire(&dev->lock);
      if (dev->active &&
          __atomic_load_n(&dev->rx_poll_pending, __ATOMIC_ACQUIRE)) {
        bool pending = drain_rx(dev);
        more_rx |= pending;
        if (!pending) {
          __atomic_store_n(&dev->rx_poll_pending, false, __ATOMIC_RELEASE);
          write32(dev, E1000_IMS, RX_INT_MASK);
          flush(dev);
        }
      }
      spinlock_release(&dev->lock);
    }
    if (!__atomic_load_n(&shutting_down, __ATOMIC_ACQUIRE))
      for (unsigned i = 0; i < NET_DEVICE_MAX; i++)
        service_device(&e1000_controllers[i]);

    if (more_rx) {
      sched_yield(); /* Keep each poll bounded and let other runnable work run. */
      continue;
    }

    /* Pair waiter publication with an RX-pending recheck, so an interrupt
     * arriving during the park handoff cannot leave the poller asleep. */
    hal_irq_state_t flags = hal_irq_save();
    self->wakeup_ticks = lapic_timer_get_ticks() + SERVICE_INTERVAL_MS;
    self->state = THREAD_SLEEPING;
    wait_queue_add(&monitor_wait, &monitor_entry);
    bool pending = false;
    for (unsigned i = 0; i < NET_DEVICE_MAX; i++)
      pending |= __atomic_load_n(&e1000_controllers[i].rx_poll_pending,
                                 __ATOMIC_ACQUIRE);
    if (pending)
      self->state = THREAD_RUNNING;
    hal_irq_restore(flags);
    if (!pending)
      sched_yield();
    flags = hal_irq_save();
    self->state = THREAD_RUNNING;
    self->wakeup_ticks = 0;
    wait_queue_remove(&monitor_wait, &monitor_entry);
    hal_irq_restore(flags);
  }
}

void e1000_shutdown(void) {
  __atomic_store_n(&shutting_down, true, __ATOMIC_RELEASE);
  for (unsigned i = 0; i < NET_DEVICE_MAX; i++) {
    struct e1000 *dev = &e1000_controllers[i];
    if (!dev->pci)
      continue;
    e1000_stop(&dev->netdev);
    kprintf("[%s] %s shutdown: DMA/interrupts disabled, buffers=%s\n",
          dev->profile->log_tag, dev->netdev.name,
          dev->quarantined ? "quarantined" : "released");
  }
}

static int probe(struct device *device) {
  const struct e1000_profile *profile =
      device && device->driver ? device->driver->private_data : NULL;
  if (!profile || !device->driver->name ||
      strcmp(device->driver->name, profile->driver_name))
    return -1;

  struct pci_device *pci = NULL;
  for (uint32_t i = 0; i < pci_get_device_count(); i++) {
    struct pci_device *candidate = asc_pci_get_device(i);
    if (candidate && candidate->kernel_device == device) {
      pci = candidate;
      break;
    }
  }
  if (!pci || pci->linux_driver_name || pci->vendor_id != profile->vendor_id ||
      pci->device_id != profile->device_id || pci->class_code != 2 ||
      pci->subclass != 0)
    return -1;

  /* Supported profiles use a non-prefetchable 32-bit memory BAR0. Fail
   * closed rather than truncating a 64-bit BAR or mapping I/O. */
  uint32_t bar = pci->bar[0];
  uint64_t phys = bar & ~0xfu;
  if ((bar & 0xfu) || !phys || (phys & (PAGE_SIZE - 1)) ||
      pci->bar_size[0] < profile->mmio_size ||
      pci->bar_size[0] > (1ull << 32) - phys) {
    kprintf("[%s] %s invalid BAR0\n", profile->log_tag, device->name);
    return -1;
  }
  uint64_t khz = tsc_get_freq_khz();
  if (!khz || khz > UINT64_MAX / RESET_TIMEOUT_MS)
    return -1;
  struct e1000 *dev = NULL;
  for (unsigned i = 0; i < NET_DEVICE_MAX; i++) {
    if (e1000_controllers[i].pci == pci) {
      dev = &e1000_controllers[i];
      break;
    }
    if (!e1000_controllers[i].pci && !dev)
      dev = &e1000_controllers[i];
  }
  if (!dev || dev->bound || dev->quarantined)
    return -1;
  lifecycle_lock(dev);
  if (__atomic_load_n(&shutting_down, __ATOMIC_ACQUIRE) || dev->bound || dev->quarantined) {
    lifecycle_unlock(dev);
    return -1;
  }
  /* Slot addresses, locks and installed handlers survive unbind/reprobe. */
  dev->profile = profile;
  dev->pci = pci;
  dev->netdev.driver_private = dev;
  dev->cycles_per_ms = khz;
  dev->saved_command = pci_config_read16(pci->bus, pci->slot, pci->func, 0x04);
  set_command(dev, (dev->saved_command | PCI_COMMAND_MEMORY |
                    PCI_COMMAND_INTX_DISABLE) & ~PCI_COMMAND_MASTER);

  void *mapped = pci_map_mmio(phys, profile->mmio_size);
  if (!mapped) {
    kprintf("[%s] %s BAR0 mapping failed\n", profile->log_tag, device->name);
    goto fail;
  }
  dev->regs = (volatile uint8_t *)mapped;
  write32(dev, E1000_IMC, UINT32_MAX);
  write32(dev, E1000_RCTL, 0);
  write32(dev, E1000_TCTL, 0);
  flush(dev);
  (void)read32(dev, E1000_ICR);
  uint32_t ctrl = read32(dev, E1000_CTRL);
  if (ctrl == UINT32_MAX)
    goto fail;
  write32(dev, E1000_CTRL, ctrl | E1000_CTRL_RST);
  flush(dev);
  if (!e1000_wait32(dev, E1000_CTRL, E1000_CTRL_RST, 0, RESET_TIMEOUT_MS)) {
    kprintf("[%s] %s reset timeout\n", profile->log_tag, device->name);
    goto fail;
  }
  /* Allow EEPROM auto-read to settle before consuming RAR0 or using EERD. */
  delay_ms(dev, 10);
  write32(dev, E1000_IMC, UINT32_MAX);
  write32(dev, E1000_RCTL, 0);
  write32(dev, E1000_TCTL, 0);
  (void)read32(dev, E1000_ICR);
  if (!read_mac(dev)) {
    kprintf("[%s] %s MAC/EEPROM read failed\n", profile->log_tag,
          device->name);
    goto fail;
  }
  write32(dev, E1000_CTRL, read32(dev, E1000_CTRL) | E1000_CTRL_SLU);
  flush(dev);
  memcpy(dev->netdev.mac, dev->mac, sizeof(dev->mac));
  dev->netdev.driver_private = dev;
  dev->netdev.pci = pci;
  dev->netdev.mtu = NET_MTU_ETHERNET;
  dev->netdev.persistent = true;
  dev->netdev.ops = &ops;
  if (net_device_find(dev->netdev.name))
    dev->netdev.name[0] = 0;
  if (net_device_register(&dev->netdev)) {
    kprintf("[%s] %s network registration failed\n", profile->log_tag,
          device->name);
    goto fail;
  }
  dev->bound = true;
  device->driver_data = dev;
  dev->netdev.stats.resets++;
  if (!dev->test_configured) {
    const char *option = kernel_boot_cmdline ? strstr(kernel_boot_cmdline, "e1000_test_tx_stall=1") : NULL;
    dev->test_stall = option && (option == kernel_boot_cmdline || option[-1] == ' ') &&
                       (!option[21] || option[21] == ' ');
    dev->test_configured = true;
    if (dev->test_stall)
      kprintf("[%s] %s diagnostic TX stall armed\n", profile->log_tag,
            dev->netdev.name);
  }
  kprintf("[%s] %s %04x:%04x MAC %02x:%02x:%02x:%02x:%02x:%02x link=%s; "
        "probe ready, RX/TX/DMA/interrupts disabled\n",
        profile->log_tag, device->name, profile->vendor_id, profile->device_id,
        dev->mac[0], dev->mac[1], dev->mac[2], dev->mac[3],
        dev->mac[4], dev->mac[5],
        (read32(dev, E1000_STATUS) & E1000_STATUS_LU) ? "up" : "down");
  /* A sysfs rebind after protocol startup must reactivate this NIC without
   * rerunning the global protocol initialization or creating new workers. */
  if (net_devices_started()) {
    if (!start_device(dev)) {
      net_device_unregister(&dev->netdev);
      dev->bound = false;
      device->driver_data = NULL;
      goto fail;
    }
    dev->netdev.started = true;
    if (dev->restore_default) {
      net_device_set_default(dev->netdev.name);
      dev->restore_default = false;
    }
  }
  lifecycle_unlock(dev);
  return 0;

fail:
  e1000_quiesce(dev);
  lifecycle_unlock(dev);
  return -1;
}

static void remove_device(struct device *device) {
  struct e1000 *dev = device->driver_data;
  if (!dev)
    return;
  dev->restore_default = net_device_is_default(&dev->netdev);
  e1000_stop(&dev->netdev);
  net_device_unregister(&dev->netdev);
  dev->bound = false;
  device->driver_data = NULL;
}

static struct device_id e1000_ids[] = {
    {.type = ID_PCI, .pci = {.vendor = E1000_VENDOR, .device = E1000_82540EM}},
};
static struct device_id e1000e_ids[] = {
    {.type = ID_PCI, .pci = {.vendor = E1000_VENDOR, .device = E1000E_82574L}},
};
static struct driver e1000_driver = {
    .name = "e1000", .ids = e1000_ids, .id_count = 1,
    .probe = probe, .remove = remove_device, .kind = DRIVER_KERNEL,
    .private_data = (void *)&profile_82540em,
};
static struct driver e1000e_driver = {
    .name = "e1000e", .ids = e1000e_ids, .id_count = 1,
    .probe = probe, .remove = remove_device, .kind = DRIVER_KERNEL,
    .private_data = (void *)&profile_82574l,
};

void e1000_init(void) {
  struct driver *drivers[] = {&e1000_driver, &e1000e_driver};
  struct bus_type *bus = asc_pci_bus_type();
  for (unsigned i = 0; i < sizeof(drivers) / sizeof(drivers[0]); i++) {
    drivers[i]->bus = bus;
    dm_register_driver(drivers[i]);
    sysfs_pci_driver_registered(drivers[i]);
  }
  for (uint32_t i = 0; i < pci_get_device_count(); i++) {
    struct pci_device *pci = asc_pci_get_device(i);
    if (pci && pci->kernel_device &&
        (pci->kernel_device->driver == &e1000_driver ||
         pci->kernel_device->driver == &e1000e_driver))
      sysfs_pci_device_bound(pci->kernel_device);
  }
}
