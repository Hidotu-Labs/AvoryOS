#include "device_internal.h"
static struct device *pm_devices[DM_PM_DEVICE_MAX];
static size_t pm_device_count;

static bool pm_pci_unbound_endpoint(struct device *dev) {
  return dev && dev->bus == asc_pci_bus_type() &&
         dev->pci_class != 0x06 && !dev->pm_managed_by_core;
}

static int pm_pci_resume_unbound(struct device *dev) {
  struct pci_device *pci = pm_pci_device(dev);
  if (!pci || !dev->pm_pci_suspended)
    return -1;
  if (dev->pm_pci_pm_cap) {
    /* Restore the prior power and PME-enable state. PME status is W1C, so
     * write it as zero rather than replaying a possibly set status bit. */
    uint16_t pmcsr = dev->pm_pci_pmcsr & ~(1U << 15);
    pci_config_write16(pci->bus, pci->slot, pci->func,
                       (uint16_t)dev->pm_pci_pm_cap + 4, pmcsr);
    for (int i = 0; i < 10000; i++)
      io_wait();
  }
  if (!pci_restore_bars(pci))
    return -5;
  pci_config_write16(pci->bus, pci->slot, pci->func, 0x04,
                     dev->pm_pci_command);
  dev->pm_pci_suspended = false;
  return 0;
}

static int pm_resume_one(struct device *dev) {
  if (dev->pm_pci_suspended)
    return pm_pci_resume_unbound(dev);
  return dev->driver && dev->driver->resume ? dev->driver->resume(dev) : -95;
}

static bool pm_snapshot_tree(struct device *parent) {
  for (struct device *dev = parent->first_child; dev; dev = dev->next_sibling) {
    if (pm_device_count == DM_PM_DEVICE_MAX)
      return false;
    device_get(dev);
    pm_devices[pm_device_count++] = dev;
    if (!pm_snapshot_tree(dev))
      return false;
  }
  return true;
}

static void pm_drop_snapshot(void) {
  for (size_t i = 0; i < pm_device_count; i++) {
    device_put(pm_devices[i]);
    pm_devices[i] = NULL;
  }
  pm_device_count = 0;
}

bool dm_claim_external_device(struct device *dev, const char *driver_name) {
  bool claimed = false;
  if (!dev || !driver_name || !driver_name[0])
    return false;
  spinlock_acquire(&core_lock);
  if (pm_transition || pm_suspended || driver_transition) {
    spinlock_release(&core_lock);
    return false;
  }
  spinlock_acquire(&dev->lock);
  if (dev->state == DEVICE_UNBOUND && !dev->driver && !dev->external_driver) {
    dev->external_driver = driver_name;
    dev->state = DEVICE_BOUND_EXTERNAL;
    claimed = true;
  }
  spinlock_release(&dev->lock);
  spinlock_release(&core_lock);
  return claimed;
}

void dm_release_external_device(struct device *dev, const char *driver_name) {
  if (!dev || !driver_name)
    return;
  spinlock_acquire(&core_lock);
  if (pm_transition || pm_suspended || driver_transition) {
    spinlock_release(&core_lock);
    return;
  }
  spinlock_acquire(&dev->lock);
  if (dev->external_driver && strcmp(dev->external_driver, driver_name) == 0) {
    dev->external_driver = NULL;
    if (dev->state == DEVICE_BOUND_EXTERNAL)
      dev->state = DEVICE_UNBOUND;
  }
  spinlock_release(&dev->lock);
  spinlock_release(&core_lock);
}

void dm_for_each_device(struct bus_type *bus, dm_device_iter_t fn, void *ctx) {
  if (!bus || !fn)
    return;
  for (struct device *dev = bus->devices; dev; dev = dev->next_bus_device) {
    if (!fn(dev, ctx))
      break;
  }
}

void dm_for_each_driver(struct bus_type *bus, dm_driver_iter_t fn, void *ctx) {
  if (!bus || !fn)
    return;
  for (struct driver *drv = bus->drivers; drv; drv = drv->next) {
    if (!fn(drv, ctx))
      break;
  }
}

static void dump_device(struct device *dev, int depth) {
  for (int i = 0; i < depth; i++)
    console_puts("  ");
  console_puts("- ");
  console_puts(dev->name);
  if (dev->driver) {
    console_puts(" [");
    console_puts(dev->driver->name);
    console_puts("]");
  } else if (dev->external_driver) {
    console_puts(" [external: ");
    console_puts(dev->external_driver);
    console_puts("]");
  }
  console_puts("\n");
  for (struct device *child = dev->first_child; child;
       child = child->next_sibling)
    dump_device(child, depth + 1);
}

void dm_dump_tree(void) {
  console_puts("Device Tree Hierarchy:\n");
  if (root_node)
    dump_device(root_node, 0);
}

int dm_suspend_devices(void) {
  spinlock_acquire(&core_lock);
  if (pm_transition || pm_suspended || driver_transition || active_mutations) {
    spinlock_release(&core_lock);
    return -16;
  }
  pm_transition = true;
  pm_device_count = 0;
  bool snapshot_ok = root_node && pm_snapshot_tree(root_node);
  bool devices_ready = snapshot_ok;
  int preflight_error = snapshot_ok ? -16 : -28;
  struct device *unsupported_device = NULL;
  for (size_t i = 0; devices_ready && i < pm_device_count; i++) {
    struct device *dev = pm_devices[i];
    spinlock_acquire(&dev->lock);
    device_state_t state = dev->state;
    bool has_pci_core_owner = pm_pci_unbound_endpoint(dev);
    bool unsupported_unbound_hardware =
        state == DEVICE_UNBOUND && (dev->bus || dev->resource_count != 0) &&
        !dev->pm_managed_by_core && !has_pci_core_owner;
    spinlock_release(&dev->lock);
    if (state == DEVICE_PROBING || state == DEVICE_REMOVING ||
        state == DEVICE_DEAD) {
      devices_ready = false;
      preflight_error = -16;
      break;
    }
    // A hardware device outside the bound-driver state machine has no owner
    // to save or restore its registers. Treat it as unsupported for S3.
    if (unsupported_unbound_hardware) {
      devices_ready = false;
      preflight_error = -95;
      unsupported_device = dev;
      break;
    }
  }
  if (!devices_ready) {
    pm_transition = false;
    spinlock_release(&core_lock);
    if (unsupported_device) {
      kprintf("%s", ("[PM] S3 refused: unbound hardware device "));
      kprintf("%s", (unsupported_device->name ? unsupported_device->name : "?"));
      kprintf("%s", (" has no suspend owner.\n"));
    }
    pm_drop_snapshot();
    return preflight_error;
  }
  spinlock_release(&core_lock);

  // The device tree snapshot is preorder: reverse traversal suspends children
  // before parents, as required when a parent provides a device's resources.
  for (size_t pos = pm_device_count; pos > 0; pos--) {
    struct device *dev = pm_devices[pos - 1];
    if (dev->state == DEVICE_UNBOUND && pm_pci_unbound_endpoint(dev)) {
      int result = pm_pci_suspend_unbound(dev);
      if (result) {
        kprintf("%s", ("[PM] S3 refused: PCI core could not suspend unbound "));
        kprintf("%s", (dev->name ? dev->name : "?"));
        kprintf("%s", (" (error "));
        kprintf("%llu", (unsigned long long)((uint64_t)(-(int64_t)result)));
        kprintf("%s", (").\n"));
        for (size_t j = pos; j < pm_device_count; j++) {
          struct device *done = pm_devices[j];
          if (done->pm_suspended) {
            (void)pm_resume_one(done);
            done->pm_suspended = false;
          }
        }
        spinlock_acquire(&core_lock);
        pm_transition = false;
        spinlock_release(&core_lock);
        pm_drop_snapshot();
        return result;
      }
      dev->pm_suspended = true;
      kprintf("%s", ("[PM] PCI core suspended unbound endpoint "));
      kprintf("%s", (dev->name ? dev->name : "?"));
      kprintf("%s", ("\n"));
      continue;
    }
    if (dev->state != DEVICE_BOUND_KERNEL &&
        dev->state != DEVICE_BOUND_USER &&
        dev->state != DEVICE_BOUND_EXTERNAL)
      continue;
    struct driver *drv = dev->driver;
    if (!drv || !drv->suspend || !drv->resume) {
      kprintf("%s", ("[PM] S3 refused: device "));
      kprintf("%s", (dev->name ? dev->name : "?"));
      kprintf("%s", (" driver "));
      kprintf("%s", (drv && drv->name ? drv->name : "?"));
      kprintf("%s", (" has no complete suspend/resume callbacks.\n"));
      // Never enter S3 with a bound device that cannot restore its state.
      for (size_t j = pos; j < pm_device_count; j++) {
        struct device *done = pm_devices[j];
        if (done->pm_suspended) {
          (void)pm_resume_one(done);
          done->pm_suspended = false;
        }
      }
      spinlock_acquire(&core_lock);
      pm_transition = false;
      spinlock_release(&core_lock);
      pm_drop_snapshot();
      return -95;
    }
    int result = drv->suspend(dev);
    if (result) {
      kprintf("%s", ("[PM] S3 refused: device suspend failed for "));
      kprintf("%s", (dev->name ? dev->name : "?"));
      kprintf("%s", (" (error "));
      kprintf("%llu", (unsigned long long)((uint64_t)(-(int64_t)result)));
      kprintf("%s", (").\n"));
      for (size_t j = pos; j < pm_device_count; j++) {
        struct device *done = pm_devices[j];
        if (done->pm_suspended) {
          (void)pm_resume_one(done);
          done->pm_suspended = false;
        }
      }
      spinlock_acquire(&core_lock);
      pm_transition = false;
      spinlock_release(&core_lock);
      pm_drop_snapshot();
      return result;
    }
    dev->pm_suspended = true;
  }

  spinlock_acquire(&core_lock);
  pm_suspended = true;
  pm_transition = false;
  spinlock_release(&core_lock);
  return 0;
}

int dm_resume_devices(void) {
  spinlock_acquire(&core_lock);
  if (pm_transition || !pm_suspended) {
    spinlock_release(&core_lock);
    return -22;
  }
  pm_transition = true;
  size_t count = pm_device_count;
  spinlock_release(&core_lock);

  // Preorder resumes parents before children so shared resources are ready.
  int first_error = 0;
  /* Restore marked devices ahead of slow sibling callbacks (for example,
   * bring the display back before xHCI synchronously re-enumerates USB). Keep
   * the parent-before-child rule: an early device waits for every suspended
   * ancestor to finish first. */
  for (size_t i = 0; i < count; i++) {
    struct device *dev = pm_devices[i];
    if (!dev->pm_suspended || !dev->driver ||
        !dev->driver->resume_early || !dev->driver->resume)
      continue;
    bool parents_ready = true;
    for (struct device *parent = dev->parent; parent; parent = parent->parent) {
      if (parent->pm_suspended) {
        parents_ready = false;
        break;
      }
    }
    if (!parents_ready)
      continue;
    int result = pm_resume_one(dev);
    if (result && !first_error)
      first_error = result;
    dev->pm_suspended = false;
  }
  for (size_t i = 0; i < count; i++) {
    struct device *dev = pm_devices[i];
    if (!dev->pm_suspended)
      continue;
    int result = pm_resume_one(dev);
    if (result && !first_error)
      first_error = result;
    dev->pm_suspended = false;
  }
  pm_drop_snapshot();

  spinlock_acquire(&core_lock);
  pm_suspended = false;
  pm_transition = false;
  spinlock_release(&core_lock);
  return first_error;
}
