#include "pci_internal.h"

static bool kpi_pci_irq_vectors_allocated(struct pci_dev *dev);

static struct pci_bus kpi_root_bus;
static struct pci_bus *kpi_pci_buses[256];
static bool kpi_pci_scanned;

static bool kpi_nouveau_probe_allowed(const struct pci_dev *pdev) {
  struct linuxkpi_pci_info info;
  char bdf[16];
  if (!kpi_nouveau || !pdev || !pdev->sysdata ||
      pdev->vendor != 0x10de || (pdev->class >> 16) != 0x03)
    return false;
  if (!kpi_nouveau_bdf[0])
    return true;
  linuxkpi_pci_native_snapshot(pdev->sysdata, &info);
  /* LinuxKPI's bus wrappers are flattened; use the real native BDF. */
  snprintf(bdf, sizeof(bdf), "0000:%02x:%02x.%u", info.bus, info.slot, info.func);
  return !strcmp(kpi_nouveau_bdf, bdf);
}

static bool kpi_realtek_driver(const struct pci_driver *drv) {
  return drv && drv->name &&
      (!strcmp(drv->name, "r8169") ||
       !strcmp(drv->name, "rtw89_8852be") ||
       !strcmp(drv->name, "rtw88_8822ce") ||
       !strcmp(drv->name, "wl"));
}

struct resource *__request_region(struct resource *parent,
                                  resource_size_t start, resource_size_t n,
                                  const char *name, int flags) {
  struct resource *res;
  resource_size_t end;

  if (!parent || !n)
    return NULL;
  end = start + n - 1;
  if (end < start)
    return NULL;

  for (res = parent->child; res; res = res->sibling) {
    if (res->end >= start && res->start <= end)
      return NULL; /* conflict */
  }

  res = kzalloc(sizeof(*res), GFP_KERNEL);
  if (!res)
    return NULL;

  res->name = name;
  res->start = start;
  res->end = end;
  res->flags = (unsigned long)flags;
  res->parent = parent;
  res->sibling = parent->child;
  parent->child = res;
  return res;
}

void __release_region(struct resource *parent, resource_size_t start,
                      resource_size_t n) {
  struct resource *res, *prev = NULL;
  resource_size_t end;

  if (!parent || !n)
    return;
  end = start + n - 1;

  for (res = parent->child; res; prev = res, res = res->sibling) {
    if (res->start == start && res->end == end) {
      if (prev)
        prev->sibling = res->sibling;
      else
        parent->child = res->sibling;
      kfree(res);
      return;
    }
  }
}

void kpi_devm_release_region_action(void *data) {
  struct resource *res = data;

  if (res)
    __release_region(res->parent, res->start, res->end - res->start + 1);
}

struct resource *__devm_request_region(struct device *dev,
                                       struct resource *parent,
                                       resource_size_t start,
                                       resource_size_t n,
                                       const char *name) {
  struct resource *res;

  if (!dev)
    return NULL;
  res = __request_region(parent, start, n, name, 0);
  if (!res)
    return NULL;
  if (devm_add_action(dev, kpi_devm_release_region_action, res)) {
    __release_region(parent, start, n);
    return NULL;
  }
  return res;
}

void __devm_release_region(struct device *dev, struct resource *parent,
                           resource_size_t start, resource_size_t n) {
  (void)dev;
  __release_region(parent, start, n);
}

/* ── wrapper construction ───────────────────────────────────────────────── */

static void kpi_pci_dev_release(struct device *dev) {
  /* Wrappers are permanent; release only exists so device_unregister() would
   * have something to call if the lifetime model changes. */
  (void)dev;
}

static void kpi_pci_root_init(void) {
  memset(&kpi_root_bus, 0, sizeof(kpi_root_bus));
  kpi_root_bus.number = 0;
  INIT_LIST_HEAD(&kpi_root_bus.devices);
  INIT_LIST_HEAD(&kpi_root_bus.resources);
  INIT_LIST_HEAD(&kpi_root_bus.children);
  INIT_LIST_HEAD(&kpi_root_bus.slots);
  INIT_LIST_HEAD(&kpi_root_bus.node);
  kpi_pci_buses[0] = &kpi_root_bus;

  device_initialize(&kpi_root_bus.dev);
  dev_set_name(&kpi_root_bus.dev, "pci0000:00");
  kpi_root_bus.dev.bus = &pci_bus_type;
  kpi_root_bus.dev.release = kpi_pci_dev_release;
  /* Not device_add()ed (the native sysfs tree owns /sys/pci), but the kobject
   * must be named/non-NULL for child parents and sysfs links. */
  kpi_root_bus.dev.kobj.name = kpi_root_bus.dev.init_name;
}

static struct pci_bus *kpi_pci_bus_get(u8 number) {
  struct pci_bus *bus = kpi_pci_buses[number];

  if (bus)
    return bus;
  bus = kzalloc(sizeof(*bus), GFP_KERNEL);
  if (!bus)
    return NULL;
  bus->number = number;
  INIT_LIST_HEAD(&bus->devices);
  INIT_LIST_HEAD(&bus->resources);
  INIT_LIST_HEAD(&bus->children);
  INIT_LIST_HEAD(&bus->slots);
  INIT_LIST_HEAD(&bus->node);
  device_initialize(&bus->dev);
  dev_set_name(&bus->dev, "pci0000:%02x", number);
  bus->dev.bus = &pci_bus_type;
  bus->dev.release = kpi_pci_dev_release;
  bus->dev.kobj.name = bus->dev.init_name;
  kpi_pci_buses[number] = bus;
  return bus;
}

static void kpi_pci_link_buses(void) {
  for (int index = 0; index < kpi_dev_count; index++) {
    struct pci_dev *bridge = kpi_devs[index];
    struct pci_bus *child, *ancestor;
    bool cycle = false;
    u8 primary, secondary;

    if (bridge->hdr_type != PCI_HEADER_TYPE_BRIDGE ||
        pci_read_config_byte(bridge, PCI_PRIMARY_BUS, &primary) ||
        pci_read_config_byte(bridge, PCI_SECONDARY_BUS, &secondary) ||
        primary != bridge->bus->number || !secondary || secondary == primary)
      continue;
    child = kpi_pci_bus_get(secondary);
    if (!child || child->self)
      continue;
    for (ancestor = bridge->bus; ancestor; ancestor = ancestor->parent) {
      if (ancestor == child) {
        cycle = true;
        break;
      }
    }
    if (cycle)
      continue;
    child->parent = bridge->bus;
    child->primary = primary;
    child->self = bridge;
    child->bridge = &bridge->dev;
    child->dev.parent = &bridge->dev;
    child->dev.kobj.parent = &bridge->dev.kobj;
    bridge->subordinate = child;
    list_add_tail(&child->node, &bridge->bus->children);
  }
  for (int index = 0; index < kpi_dev_count; index++) {
    struct pci_dev *pdev = kpi_devs[index];

    pdev->dev.parent = pdev->bus->self ? &pdev->bus->self->dev
                                       : &pdev->bus->dev;
    pdev->dev.kobj.parent = &pdev->dev.parent->kobj;
  }
}

static struct pci_dev *kpi_pci_dev_new(void *handle) {
  struct linuxkpi_pci_info info;
  struct pci_dev *pdev;
  int i;

  linuxkpi_pci_native_snapshot(handle, &info);
  pdev = kzalloc(sizeof(*pdev), GFP_KERNEL);
  if (!pdev)
    return NULL;

  pdev->sysdata = handle;
  pdev->bus = kpi_pci_bus_get(info.bus);
  if (!pdev->bus) {
    kfree(pdev);
    return NULL;
  }
  pdev->devfn = (unsigned int)((info.slot << 3) | (info.func & 0x7));
  pdev->vendor = info.vendor_id;
  pdev->device = info.device_id;
  pdev->subsystem_vendor = info.subsystem_vendor;
  pdev->subsystem_device = info.subsystem_device;
  pdev->class = ((unsigned int)info.class_code << 16) |
                ((unsigned int)info.subclass << 8) | info.prog_if;
  pdev->revision = info.revision;
  pdev->hdr_type = (u8)(info.header_type & 0x7F);
  pdev->multifunction = (info.header_type & 0x80) ? 1 : 0;
  pdev->irq = info.irq_line;
  pdev->pin = info.irq_pin;
  pdev->current_state = PCI_UNKNOWN;
  pdev->cfg_size = linuxkpi_pci_config_size(handle);
  pdev->error_state = pci_channel_io_normal;
  atomic_set(&pdev->enable_cnt, 0);
  spin_lock_init(&pdev->pcie_cap_lock);

  device_initialize(&pdev->dev);
  pdev->dev.bus = &pci_bus_type;
  pdev->dev.parent = &pdev->bus->dev;
  pdev->dev.release = kpi_pci_dev_release;
  pdev->dev.dma_mask = 0xFFFFFFFFULL;
  pdev->dev.coherent_dma_mask = 0xFFFFFFFFULL;
  dev_set_name(&pdev->dev, "0000:%02x:%02x.%x", info.bus, info.slot,
               info.func);
  /* Attach the wrapper to the native PCI sysfs directory so driver dev_groups
   * (and sysfs_create_file on this device) materialize under
   * /sys/bus/pci/devices/<bdf>. */
  {
    char path[64];

    snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s",
             pci_name(pdev));
    pdev->dev.kobj.sd = (struct kernfs_node *)asc_sysfs_dir_by_path(path);
  }
  device_register(&pdev->dev);

  /* Decode BARs into struct resource; 64-bit BARs consume two raw dwords. */
  for (i = 0; i < 6; i++) {
    struct resource *res = &pdev->resource[i];
    u32 raw = info.bar_raw[i];

    if (!raw || raw == 0xFFFFFFFFu)
      continue;

    if (raw & 1u) {
      res->flags = IORESOURCE_IO;
    } else {
      res->flags = IORESOURCE_MEM;
      if (((raw >> 1) & 3u) == 2u)
        res->flags |= IORESOURCE_MEM_64;
      if (raw & 8u)
        res->flags |= IORESOURCE_PREFETCH;
    }
    res->start = (resource_size_t)info.bar_phys[i];
    res->end = info.bar_size[i] ? res->start + info.bar_size[i] - 1
                                : res->start;
    if (((raw >> 1) & 3u) == 2u)
      i++; /* skip the high dword of a 64-bit BAR */
  }

  pdev->pm_cap = pci_find_capability(pdev, PCI_CAP_ID_PM);
  if (pdev->pm_cap) {
    u16 pmcsr;
    if (!pci_read_config_word(pdev, pdev->pm_cap + PCI_PM_CTRL, &pmcsr) &&
        pmcsr != 0xffff)
      pdev->current_state = pmcsr & PCI_PM_CTRL_STATE_MASK;
  } else {
    pdev->current_state = PCI_D0; /* no PM capability: always powered */
  }
  pdev->pcie_cap = pci_find_capability(pdev, PCI_CAP_ID_EXP);
  pdev->msi_cap = pci_find_capability(pdev, PCI_CAP_ID_MSI);
  pdev->msix_cap = pci_find_capability(pdev, PCI_CAP_ID_MSIX);
  if (pdev->pcie_cap) {
    u16 flags = 0;

    pcie_capability_read_word(pdev, PCI_EXP_FLAGS, &flags);
    pdev->pcie_flags_reg = flags;
  }
  pm_runtime_set_active(&pdev->dev);
  pm_runtime_forbid(&pdev->dev);
  pm_runtime_enable(&pdev->dev);
  list_add_tail(&pdev->bus_list, &pdev->bus->devices);
  return pdev;
}

void linuxkpi_pci_scan(void) {
  int native_count, i;

  if (kpi_pci_scanned)
    return;
  kpi_pci_scanned = true;

  kpi_pci_root_init();

  native_count = linuxkpi_pci_native_count();
  if (native_count <= 0) {
    kprintf("%s", ("[KERNEL] LinuxKPI: PCI scan found no devices\n"));
    return;
  }

  kpi_devs = kzalloc(sizeof(*kpi_devs) * (size_t)native_count, GFP_KERNEL);
  if (!kpi_devs) {
    kprintf("%s", ("[WARN] LinuxKPI: PCI wrapper array allocation failed\n"));
    return;
  }

  for (i = 0; i < native_count; i++) {
    void *handle = linuxkpi_pci_native_get(i);
    struct pci_dev *pdev;

    if (!handle)
      continue;
    pdev = kpi_pci_dev_new(handle);
    if (pdev)
      kpi_devs[kpi_dev_count++] = pdev;
  }
  kpi_pci_link_buses();

  kprintf("[KERNEL] LinuxKPI: PCI %d wrapper(s) over %d native device(s)\n",
        kpi_dev_count, native_count);
}

/* ── driver registry ────────────────────────────────────────────────────── */

static bool kpi_pci_match_one(const struct pci_device_id *id,
                              const struct pci_dev *pdev) {
  if (id->vendor != PCI_ANY_ID && id->vendor != pdev->vendor)
    return false;
  if (id->device != PCI_ANY_ID && id->device != pdev->device)
    return false;
  if (id->subvendor != PCI_ANY_ID &&
      id->subvendor != pdev->subsystem_vendor)
    return false;
  if (id->subdevice != PCI_ANY_ID &&
      id->subdevice != pdev->subsystem_device)
    return false;
  if ((pdev->class ^ id->class) & id->class_mask)
    return false;
  return true;
}

const struct pci_device_id *pci_match_id(const struct pci_device_id *ids,
                                         struct pci_dev *dev) {
  if (!ids || !dev)
    return NULL;

  while (ids->vendor || ids->device || ids->subvendor || ids->subdevice ||
         ids->class_mask) {
    if (kpi_pci_match_one(ids, dev))
      return ids;
    ids++;
  }
  return NULL;
}

struct kpi_probe_usage {
  struct linuxkpi_firmware_usage firmware;
  unsigned long maps, irqs, queues, netdevs;
  int enables;
};

static void kpi_probe_usage(struct pci_dev *pdev, struct kpi_probe_usage *usage) {
  linuxkpi_firmware_usage(&usage->firmware);
  usage->maps = linuxkpi_vmap_live_areas();
  usage->irqs = linuxkpi_irq_live_actions();
  usage->queues = linuxkpi_workqueue_live_count();
  usage->enables = atomic_read(&pdev->enable_cnt);
  usage->netdevs = linuxkpi_netdev_registered_count
      ? linuxkpi_netdev_registered_count() : 0;
}

static void kpi_probe_cleanup_check(struct pci_dev *pdev,
                                    const char *name,
                                    const struct kpi_probe_usage *before) {
  struct kpi_probe_usage after;
  bool clean;
  kpi_probe_usage(pdev, &after);
  clean = before->firmware.headers == after.firmware.headers &&
          before->firmware.buffers == after.firmware.buffers &&
          before->firmware.bytes == after.firmware.bytes &&
          before->maps == after.maps && before->irqs == after.irqs &&
          before->queues == after.queues && before->enables == after.enables &&
          before->netdevs == after.netdevs &&
          !pdev->driver && !pdev->dev.driver && !pci_get_drvdata(pdev) &&
          list_empty(&pdev->dev.devres_head) && !pdev->msi_enabled &&
          !pdev->msix_enabled && !kpi_pci_irq_vectors_allocated(pdev) &&
          !pdev->is_msi_managed;
  if (!strcmp(name, "nouveau"))
    clean = clean && linuxkpi_nouveau_device_registered &&
            !linuxkpi_nouveau_device_registered(pdev);
  kprintf("[%s] LinuxKPI: %s failed-probe cleanup headers=%lu/%lu "
        "buffers=%lu/%lu bytes=%lu/%lu maps=%lu/%lu IRQ=%lu/%lu "
        "queues=%lu/%lu netdevs=%lu/%lu enables=%d/%d vectors=%d "
        "unbound=%d\n",
        clean ? "  OK  " : "FAIL", name,
        before->firmware.headers, after.firmware.headers,
        before->firmware.buffers, after.firmware.buffers,
        before->firmware.bytes, after.firmware.bytes, before->maps, after.maps,
        before->irqs, after.irqs, before->queues, after.queues,
        before->netdevs, after.netdevs, before->enables, after.enables,
        kpi_pci_irq_vectors_allocated(pdev), !pdev->driver);
}

static void *kpi_i915_post_probe_drm;
static struct delayed_work kpi_i915_post_probe_work;

static void kpi_i915_post_probe_fn(struct work_struct *work) {
  extern void linuxkpi_backlight_ensure_on(void);
  extern void drm_client_setup(void *dev, const void *format);
  void *drm = __atomic_exchange_n(&kpi_i915_post_probe_drm, NULL,
                                  __ATOMIC_ACQ_REL);
  (void)work;
  linuxkpi_backlight_ensure_on();
  if (drm) {
    drm_client_setup(drm, NULL);
  }
}

static void kpi_pci_probe_device(struct pci_driver *drv,
                                 struct pci_dev *pdev) {
  const struct pci_device_id *id = NULL;
  struct kpi_probe_usage before;
  bool check_cleanup = kpi_nouveau_probe_cleanup_test && !strcmp(drv->name, "nouveau");
  bool r8169_fail_test = false;
  int ret;

  if (!pdev || pdev->driver)
    return;
  if (!strcmp(drv->name, "i915")) {
    /* Selected device only: BARs validated, stolen range published and
     * firmware console quiesced by the gate. Falls through to the common
     * probe/unwind path below. */
    if (!kpi_i915_probe_allowed(drv, pdev, &id))
      return;
  }
  if (!strcmp(drv->name, "nouveau") && !kpi_nouveau_probe_allowed(pdev))
    return;
  if (!kpi_realtek_probe_allowed(drv, pdev))
    return;
  if (!id) {
    id = pci_match_id(drv->id_table, pdev);
    if (!id)
      return;
  }

  /* Device-manager ownership is claimed under the same native device lock
   * used by dm_bind_device(). This closes the race with native and user
   * driver binds; the sysfs Linux driver symlink is publication only. */
  bool claim_native = kpi_realtek_driver(drv);
  if (claim_native &&
      !linuxkpi_pci_native_claim(pdev->sysdata, drv->name)) {
    kprintf("[KERNEL] LinuxKPI: pci %s skipped %s; native device already owned\n",
          drv->name, pci_name(pdev));
    return;
  }

  pdev->driver = drv;
  pdev->dev.driver = &drv->driver;
  if (!drv->probe) {
    linuxkpi_pci_native_driver(pdev->sysdata, drv->name);
    return;
  }

  if (!strcmp(drv->name, "nouveau")) {
    kpi_nouveau_probed = true;
    kprintf("[NOUVEAU] probe begin %s vendor=%04x device=%04x irq=%u\n",
          pci_name(pdev), pdev->vendor, pdev->device, pdev->irq);
    for (int bar = 0; bar < 6; bar++)
      kprintf("[NOUVEAU] BAR%d start=%llx size=%llx flags=%lx\n", bar,
            (unsigned long long)pci_resource_start(pdev, bar),
            (unsigned long long)pci_resource_len(pdev, bar),
            (unsigned long)pci_resource_flags(pdev, bar));
  }
  if (kpi_r8169_probe_fail_test && !strcmp(drv->name, "r8169") &&
      linuxkpi_netdev_fail_next_register) {
    /* One shot: the retry below must take the normal path. */
    kpi_r8169_probe_fail_test = false;
    r8169_fail_test = check_cleanup = true;
    linuxkpi_netdev_fail_next_register(-EIO);
  }
  if (check_cleanup)
    kpi_probe_usage(pdev, &before);
  pm_runtime_get_sync(&pdev->dev);
  ret = drv->probe(pdev, id);
  if (!strcmp(drv->name, "i915"))
    kprintf("[I915] probe end %s result=%d\n", pci_name(pdev), ret);
  if (!strcmp(drv->name, "nouveau"))
    kprintf("[NOUVEAU] probe end %s result=%d\n", pci_name(pdev), ret);
  if (!strcmp(drv->name, "amdgpu")) {
    kpi_amdgpu_probed = true;
    kpi_amdgpu_probe_result = ret;
  }
  if (ret) {
    pm_runtime_put_noidle(&pdev->dev);
    kprintf("[KERNEL] LinuxKPI: pci %s probe %s failed: %d\n", drv->name,
          pci_name(pdev), ret);
    /* Permanent PCI wrappers never reach device_unregister(). Match the
     * driver core's failed-probe unwind here, including managed DRM/IRQs. */
    devres_release_all(&pdev->dev);
    pci_set_drvdata(pdev, NULL);
    pdev->driver = NULL;
    pdev->dev.driver = NULL;
    if (claim_native)
      linuxkpi_pci_native_release(pdev->sysdata, drv->name);
    if (check_cleanup)
      kpi_probe_cleanup_check(pdev, drv->name, &before);
    if (r8169_fail_test) {
      kprintf("[KERNEL] LinuxKPI: pci r8169 retrying %s after failed probe\n",
            pci_name(pdev));
      kpi_pci_probe_device(drv, pdev);
    }
    return;
  }

  /* Driver-level sysfs groups appear on a successful bind and disappear on
   * unbind, like the upstream driver core. */
  device_add_groups(&pdev->dev, drv->driver.dev_groups);
  linuxkpi_pci_native_driver(pdev->sysdata, drv->name);

  /* i915 only calls drm_client_setup_with_color_mode() from intel_fbdev.c,
   * which is compiled out without CONFIG_DRM_FBDEV_EMULATION. Defer both the
   * zero-brightness backlight raise and drm_client_setup() onto the system
   * workqueue so linuxkpi_run_initcalls() always returns and reaches init
   * with full logs visible even if an initial modeset stalls on hardware. */
  if (!strcmp(drv->name, "i915")) {
    void *drm = pci_get_drvdata(pdev);
    if (drm) {
      __atomic_store_n(&kpi_i915_post_probe_drm, drm, __ATOMIC_RELEASE);
      INIT_DELAYED_WORK(&kpi_i915_post_probe_work, kpi_i915_post_probe_fn);
      queue_delayed_work(system_unbound_wq, &kpi_i915_post_probe_work,
                         msecs_to_jiffies(250));
    }
  }
}

int __pci_register_driver(struct pci_driver *drv, struct module *owner,
                          const char *mod_name) {
  struct kpi_pci_driver *node;
  int i;

  (void)owner;
  (void)mod_name;
  if (!drv || !drv->name)
    return -EINVAL;

  if (!drv->driver.name) {
    drv->driver.name = drv->name;
    drv->driver.bus = &pci_bus_type;
  }

  node = kzalloc(sizeof(*node), GFP_KERNEL);
  if (!node)
    return -ENOMEM;
  node->drv = drv;
  list_add_tail(&node->node, &kpi_pci_drivers);

  if (!strcmp(drv->name, "i915")) {
    if (kpi_i915_probe_test) {
      kpi_i915_test_selection(drv);
      kpi_i915_test_stolen();
    }
  }

  /* Phase 6 C2 boot-safety gate: see kpi_amdgpu above. */
  if (!kpi_amdgpu && !strcmp(drv->name, "amdgpu"))
    return 0;

  for (i = 0; i < kpi_dev_count; i++)
    kpi_pci_probe_device(drv, kpi_devs[i]);
  return 0;
}

/* Native shutdown runs while interrupts and scheduler waits still work.
 * Failed probes are unbound and must never receive a shutdown callback. */
void linuxkpi_pci_shutdown(void) {
  static int started;
  int i;

  if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL))
    return;
  if (kpi_nouveau_remove_on_shutdown) {
    for (i = kpi_dev_count - 1; i >= 0; i--) {
      struct pci_dev *pdev = kpi_devs[i];
      struct pci_driver *drv = pdev ? pdev->driver : NULL;
    uint32_t expected_id, config_before, config_after;
    uint8_t irq_pin;
    bool config_ok;

      if (!drv || strcmp(drv->name, "nouveau") ||
          !kpi_nouveau_probe_allowed(pdev))
        continue;
    expected_id = ((uint32_t)pdev->device << 16) | pdev->vendor;
    config_before = linuxkpi_pci_config_read32(pdev->sysdata, 0x00);
      kprintf("[KERNEL] LinuxKPI: Nouveau shutdown remove begin %s\n",
            pci_name(pdev));
      pci_unregister_driver(drv);
    config_after = linuxkpi_pci_config_read32(pdev->sysdata, 0x00);
    irq_pin = linuxkpi_pci_config_read8(pdev->sysdata, 0x3d);
    config_ok = config_before == expected_id &&
        config_after == expected_id && irq_pin >= 1 && irq_pin <= 4;
    kprintf("[%s] LinuxKPI: Nouveau shutdown PCI pre-handoff %s "
      "id=%08x->%08x irq_pin=%u\n",
      config_ok ? "  OK  " : "WARN ", pci_name(pdev), config_before,
      config_after, irq_pin);
      kprintf("[KERNEL] LinuxKPI: Nouveau shutdown remove complete %s\n",
            pci_name(pdev));
      break;
    }
  }
  for (i = kpi_dev_count - 1; i >= 0; i--) {
    struct pci_dev *pdev = kpi_devs[i];
    struct pci_driver *drv = pdev ? pdev->driver : NULL;

    if (!drv || !drv->shutdown)
      continue;
    kprintf("[KERNEL] LinuxKPI: shutting down pci %s %s\n",
          drv->name, pci_name(pdev));
    drv->shutdown(pdev);
    kprintf("[KERNEL] LinuxKPI: pci %s %s shutdown complete\n",
          drv->name, pci_name(pdev));
  }
}

void pci_unregister_driver(struct pci_driver *drv) {
  struct kpi_pci_driver *node, *tmp;
  int i;

  if (!drv)
    return;

  list_for_each_entry_safe(node, tmp, &kpi_pci_drivers, node) {
    if (node->drv != drv)
      continue;

    for (i = 0; i < kpi_dev_count; i++) {
      struct pci_dev *pdev = kpi_devs[i];

      if (!pdev || pdev->driver != drv)
        continue;
      device_remove_groups(&pdev->dev, drv->driver.dev_groups);
      if (drv->remove)
        drv->remove(pdev);
      devres_release_all(&pdev->dev);
      pci_set_drvdata(pdev, NULL);
      linuxkpi_pci_native_driver(pdev->sysdata, NULL);
      pdev->driver = NULL;
      pdev->dev.driver = NULL;
      /* Keep native ownership reserved through remove, resource release and
       * sysfs unpublication. Only then may a native driver bind. */
      if (kpi_realtek_driver(drv))
        linuxkpi_pci_native_release(pdev->sysdata, drv->name);
    }

    list_del(&node->node);
    kfree(node);
  }
}

struct pci_driver *pci_dev_driver(const struct pci_dev *dev) {
  return dev ? dev->driver : NULL;
}

static bool kpi_pci_irq_vectors_allocated(struct pci_dev *dev) {
  int idx = kpi_pci_index_of(dev);

  return idx >= 0 &&
         idx < (int)(sizeof(kpi_pci_irqs) / sizeof(kpi_pci_irqs[0])) &&
         kpi_pci_irqs[idx].used;
}
