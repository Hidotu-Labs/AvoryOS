#include "pci_internal.h"

static void kpi_pci_teardown_legacy_intx(struct pci_dev *dev);

static struct resource *kpi_pci_region_parent(unsigned long flags) {
  return (flags & IORESOURCE_IO) ? &ioport_resource : &iomem_resource;
}

/* ── configuration space / capabilities ─────────────────────────────────── */

static bool kpi_pci_cfg_ok(const struct pci_dev *dev, int where, int width) {
  /* Native CF8/CFC accesses only cover 256 bytes. Do not report success
   * for dropped writes, misaligned accesses, or overflowed offsets. */
  return dev && dev->sysdata && where >= 0 &&
         where <= dev->cfg_size - width && !(where & (width - 1));
}

int pci_read_config_byte(const struct pci_dev *dev, int where, u8 *val) {
  if (!val || !kpi_pci_cfg_ok(dev, where, 1))
    return PCIBIOS_BAD_REGISTER_NUMBER;
  *val = linuxkpi_pci_config_read8(dev->sysdata, (unsigned short)where);
  return PCIBIOS_SUCCESSFUL;
}

int pci_read_config_word(const struct pci_dev *dev, int where, u16 *val) {
  if (!val || !kpi_pci_cfg_ok(dev, where, 2))
    return PCIBIOS_BAD_REGISTER_NUMBER;
  *val = linuxkpi_pci_config_read16(dev->sysdata, (unsigned short)where);
  return PCIBIOS_SUCCESSFUL;
}

int pci_read_config_dword(const struct pci_dev *dev, int where, u32 *val) {
  if (!val || !kpi_pci_cfg_ok(dev, where, 4))
    return PCIBIOS_BAD_REGISTER_NUMBER;
  *val = linuxkpi_pci_config_read32(dev->sysdata, (unsigned short)where);
  return PCIBIOS_SUCCESSFUL;
}

int pci_write_config_byte(const struct pci_dev *dev, int where, u8 val) {
  if (!kpi_pci_cfg_ok(dev, where, 1))
    return PCIBIOS_BAD_REGISTER_NUMBER;
  linuxkpi_pci_config_write8(dev->sysdata, (unsigned short)where, val);
  return PCIBIOS_SUCCESSFUL;
}

int pci_write_config_word(const struct pci_dev *dev, int where, u16 val) {
  if (!kpi_pci_cfg_ok(dev, where, 2))
    return PCIBIOS_BAD_REGISTER_NUMBER;
  linuxkpi_pci_config_write16(dev->sysdata, (unsigned short)where, val);
  return PCIBIOS_SUCCESSFUL;
}

int pci_write_config_dword(const struct pci_dev *dev, int where, u32 val) {
  if (!kpi_pci_cfg_ok(dev, where, 4))
    return PCIBIOS_BAD_REGISTER_NUMBER;
  linuxkpi_pci_config_write32(dev->sysdata, (unsigned short)where, val);
  return PCIBIOS_SUCCESSFUL;
}

u8 pci_find_capability(struct pci_dev *dev, int cap) {
  if (!dev || !dev->sysdata)
    return 0;
  return linuxkpi_pci_find_capability(dev->sysdata, (u8)cap);
}

u8 pci_find_next_capability(struct pci_dev *dev, u8 pos, int cap) {
  int ttl = 48;
  u16 ent;

  if (!dev || pos < 0x40 || pos > 0xfc ||
      pci_read_config_byte(dev, pos + 1, &pos) != PCIBIOS_SUCCESSFUL)
    return 0;
  while (ttl-- && pos >= 0x40) {
    pos &= ~3u;
    if (pci_read_config_word(dev, pos, &ent) != PCIBIOS_SUCCESSFUL)
      break;
    if ((ent & 0xff) == 0xff)
      break;
    if ((ent & 0xFF) == cap)
      return pos;
    pos = (u8)((ent >> 8) & 0xFF);
    if (!pos)
      break;
  }
  return 0;
}

u16 pci_find_next_ext_capability(struct pci_dev *dev, u16 pos, int cap) {
  int ttl;
  u16 start = pos;
  u32 header;

  if (!dev || !dev->sysdata || dev->cfg_size <= 0x100)
    return 0;
  ttl = (dev->cfg_size - 0x100) / 8;
  if (pos && (pos < 0x100 || pos & 3))
    return 0;
  if (pos < 0x100)
    pos = 0x100;

  while (ttl-- && pos >= 0x100) {
    if (pci_read_config_dword(dev, pos, &header) != PCIBIOS_SUCCESSFUL)
      return 0;
    if (header == 0 || header == 0xFFFFFFFFu)
      return 0;
    if ((header & 0xFFFF) == (u32)cap && pos != start)
      return pos;
    pos = (u16)((header >> 20) & 0xFFC);
    if (pos < 0x100)
      break;
  }
  return 0;
}

u16 pci_find_ext_capability(struct pci_dev *dev, int cap) {
  return pci_find_next_ext_capability(dev, 0, cap);
}

int pcie_capability_read_word(struct pci_dev *dev, int pos, u16 *val) {
  if (!val)
    return -EINVAL;
  *val = 0;
  if (!dev || !dev->pcie_cap || pos < 0)
    return -EINVAL;
  if (pci_read_config_word(dev, dev->pcie_cap + pos, val) !=
      PCIBIOS_SUCCESSFUL)
    return -EINVAL;
  return 0;
}

int pcie_capability_read_dword(struct pci_dev *dev, int pos, u32 *val) {
  if (!val)
    return -EINVAL;
  *val = 0;
  if (!dev || !dev->pcie_cap || pos < 0)
    return -EINVAL;
  if (pci_read_config_dword(dev, dev->pcie_cap + pos, val) !=
      PCIBIOS_SUCCESSFUL)
    return -EINVAL;
  return 0;
}

int pcie_capability_write_word(struct pci_dev *dev, int pos, u16 val) {
  if (!dev || !dev->pcie_cap || pos < 0)
    return -EINVAL;
  if (pci_write_config_word(dev, dev->pcie_cap + pos, val) !=
      PCIBIOS_SUCCESSFUL)
    return -EINVAL;
  return 0;
}

int pcie_capability_write_dword(struct pci_dev *dev, int pos, u32 val) {
  if (!dev || !dev->pcie_cap || pos < 0)
    return -EINVAL;
  if (pci_write_config_dword(dev, dev->pcie_cap + pos, val) !=
      PCIBIOS_SUCCESSFUL)
    return -EINVAL;
  return 0;
}

int pcie_capability_clear_and_set_word_unlocked(struct pci_dev *dev, int pos,
                                                u16 clear, u16 set) {
  u16 val;
  int ret;

  ret = pcie_capability_read_word(dev, pos, &val);
  if (ret)
    return ret;
  val &= ~clear;
  val |= set;
  return pcie_capability_write_word(dev, pos, val);
}

int pcie_capability_clear_and_set_word_locked(struct pci_dev *dev, int pos,
                                              u16 clear, u16 set) {
  unsigned long flags;
  int ret;

  if (!dev)
    return -EINVAL;
  spin_lock_irqsave(&dev->pcie_cap_lock, flags);
  ret = pcie_capability_clear_and_set_word_unlocked(dev, pos, clear, set);
  spin_unlock_irqrestore(&dev->pcie_cap_lock, flags);
  return ret;
}

int pcie_capability_clear_and_set_dword(struct pci_dev *dev, int pos,
                                        u32 clear, u32 set) {
  u32 val;
  int ret;

  ret = pcie_capability_read_dword(dev, pos, &val);
  if (ret)
    return ret;
  val &= ~clear;
  val |= set;
  return pcie_capability_write_dword(dev, pos, val);
}

/* ── enable / bus master ────────────────────────────────────────────────── */

static bool kpi_pci_has_flag(const struct pci_dev *dev, unsigned long flag) {
  int i;

  for (i = 0; i < PCI_STD_NUM_BARS; i++) {
    if (dev->resource[i].flags & flag)
      return true;
  }
  return false;
}

static int kpi_pci_do_enable(struct pci_dev *dev, bool want_io, bool want_mem) {
  u16 set = 0, clear = 0;

  if (!dev)
    return -EINVAL;
  /* Command decoding cannot power up a D3/unknown function. */
  if (dev->current_state != PCI_D0)
    return -ENOTSUPP;

  if (want_io)
    set |= PCI_COMMAND_IO;
  else
    clear |= PCI_COMMAND_IO;
  if (want_mem)
    set |= PCI_COMMAND_MEMORY;
  else
    clear |= PCI_COMMAND_MEMORY;

  if (atomic_read(&dev->enable_cnt) == 0) {
    linuxkpi_pci_command_update(dev->sysdata, set, clear);
    kpi_pci_setup_legacy_intx(dev);
  }

  atomic_inc(&dev->enable_cnt);
  return 0;
}

int pci_enable_device(struct pci_dev *dev) {
  if (!dev)
    return -EINVAL;
  return kpi_pci_do_enable(dev, kpi_pci_has_flag(dev, IORESOURCE_IO),
                           kpi_pci_has_flag(dev, IORESOURCE_MEM));
}

int pci_enable_device_io(struct pci_dev *dev) {
  return kpi_pci_do_enable(dev, true, false);
}

int pci_enable_device_mem(struct pci_dev *dev) {
  return kpi_pci_do_enable(dev, false, true);
}

int pci_reenable_device(struct pci_dev *dev) {
  if (!dev)
    return -EINVAL;
  pci_disable_device(dev);
  return pci_enable_device(dev);
}

/* ── power management (inert bookkeeping, Phase 5 C5) ───────────────────── */

/* Transition PCI device power state via the PCI PM capability (D0 <-> D3hot).
 * PCI_D3cold falls back to PCI_D3hot until ACPI _PR3 power resources exist. */
int pci_set_power_state(struct pci_dev *dev, pci_power_t state) {
  u16 pmcsr;
  pci_power_t hw_state;

  if (!dev || state < PCI_D0 || state > PCI_D3cold)
    return -EINVAL;
  if (state == dev->current_state)
    return 0;
  if (!dev->pm_cap)
    return -ENOTSUPP;

  hw_state = (state == PCI_D3cold) ? PCI_D3hot : state;
  if (pci_read_config_word(dev, dev->pm_cap + PCI_PM_CTRL, &pmcsr) ||
      pmcsr == 0xffff)
    return -EIO;

  pmcsr = (u16)((pmcsr & ~PCI_PM_CTRL_STATE_MASK) |
                ((u16)hw_state & PCI_PM_CTRL_STATE_MASK));
  if (pci_write_config_word(dev, dev->pm_cap + PCI_PM_CTRL, pmcsr))
    return -EIO;

  if (hw_state == PCI_D3hot || dev->current_state == PCI_D3hot ||
      dev->current_state == PCI_D3cold)
    msleep(10);

  dev->current_state = hw_state;
  return 0;
}

pci_power_t pci_choose_state(struct pci_dev *dev, pm_message_t state) {
  (void)dev;
  (void)state;
  return PCI_D0;
}

int pci_wake_from_d3(struct pci_dev *dev, bool enable) {
  if (!dev)
    return -EINVAL;
  return enable ? -ENOTSUPP : 0;
}

void pci_disable_device(struct pci_dev *dev) {
  if (!dev)
    return;
  /* Failed probe paths may disable an already disabled device. Linux treats
   * that as a no-op; never underflow the enable nesting count. */
  if (atomic_read(&dev->enable_cnt) <= 0)
    return;
  if (atomic_dec_and_test(&dev->enable_cnt)) {
    /* Linux x86 do_pci_disable_device() stops DMA but preserves BAR
     * decoding. Nouveau's failed-probe path disables before deleting its
     * DRM/NVKM device; that destructor still needs MMIO register access. */
    linuxkpi_pci_set_bus_mastering(dev->sysdata, 0);
    dev->is_busmaster = 0;
    kpi_pci_teardown_legacy_intx(dev);
  }
}

static void kpi_pcim_disable_action(void *data) {
  struct pci_dev *pdev = data;
  pci_disable_device(pdev);
  pdev->is_managed = 0;
}

int pcim_enable_device(struct pci_dev *pdev) {
  int ret;

  if (!pdev)
    return -EINVAL;
  if (pdev->is_managed)
    return 0;

  ret = pci_enable_device(pdev);
  if (ret)
    return ret;
  ret = devm_add_action_or_reset(&pdev->dev, kpi_pcim_disable_action, pdev);
  if (ret)
    return ret;
  pdev->is_managed = 1;
  return 0;
}

void pcim_pin_device(struct pci_dev *pdev) { (void)pdev; }

int pcim_set_mwi(struct pci_dev *pdev) {
  /* The native PCI core does not configure the cache line size for MWI.
   * Drivers can keep using ordinary memory writes. */
  return pdev ? -EOPNOTSUPP : -EINVAL;
}

bool pci_dev_run_wake(struct pci_dev *pdev) {
  (void)pdev;
  return false; /* Runtime PCI wake is unavailable in this profile. */
}

int pci_prepare_to_sleep(struct pci_dev *pdev) {
  return pdev ? -EOPNOTSUPP : -EINVAL;
}

int pci_status_get_and_clear_errors(struct pci_dev *pdev) {
  u16 status;
  if (pci_read_config_word(pdev, PCI_STATUS, &status))
    return -EIO;
  status &= PCI_STATUS_ERROR_BITS;
  if (status && pci_write_config_word(pdev, PCI_STATUS, status))
    return -EIO;
  return status;
}

void pci_set_master(struct pci_dev *dev) {
  if (!dev)
    return;
  linuxkpi_pci_command_update(dev->sysdata, PCI_COMMAND_MASTER, 0);
  dev->is_busmaster = 1;
}

void pci_clear_master(struct pci_dev *dev) {
  if (!dev)
    return;
  linuxkpi_pci_command_update(dev->sysdata, 0, PCI_COMMAND_MASTER);
  dev->is_busmaster = 0;
}

/* ── region requests ────────────────────────────────────────────────────── */

int pci_request_region(struct pci_dev *pdev, int bar, const char *res_name) {
  struct resource *res;
  struct resource *parent, *child;
  resource_size_t size;

  if (!pdev || bar < 0 || bar >= PCI_STD_NUM_BARS)
    return -EINVAL;
  res = &pdev->resource[bar];
  if (!res->flags)
    return -EINVAL;
  if (res->flags & IORESOURCE_BUSY)
    return -EBUSY;

  size = resource_size(res);
  parent = kpi_pci_region_parent(res->flags);
  child = __request_region(parent, res->start, size, res_name, 0);
  if (!child)
    return -EBUSY;
  res->flags |= IORESOURCE_BUSY;

  if (pdev->is_managed) {
    if (devm_add_action(&pdev->dev, kpi_devm_release_region_action, child)) {
      __release_region(parent, res->start, size);
      res->flags &= ~IORESOURCE_BUSY;
      return -ENOMEM;
    }
  }
  return 0;
}

void pci_release_region(struct pci_dev *pdev, int bar) {
  struct resource *res;

  if (!pdev || bar < 0 || bar >= PCI_STD_NUM_BARS)
    return;
  res = &pdev->resource[bar];
  if (!(res->flags & IORESOURCE_BUSY))
    return;
  __release_region(kpi_pci_region_parent(res->flags), res->start,
                   resource_size(res));
  res->flags &= ~IORESOURCE_BUSY;
}

static int kpi_pci_request_selected(struct pci_dev *pdev, int bars,
                                    const char *name) {
  int i, ret;

  for (i = 0; i < PCI_STD_NUM_BARS; i++) {
    if (!(bars & (1 << i)))
      continue;
    ret = pci_request_region(pdev, i, name);
    if (ret) {
      for (i--; i >= 0; i--) {
        if (bars & (1 << i))
          pci_release_region(pdev, i);
      }
      return ret;
    }
  }
  return 0;
}

static void kpi_pci_release_selected(struct pci_dev *pdev, int bars) {
  int i;

  for (i = 0; i < PCI_STD_NUM_BARS; i++) {
    if (bars & (1 << i))
      pci_release_region(pdev, i);
  }
}

static int kpi_pci_all_bars(const struct pci_dev *pdev) {
  int bars = 0, i;

  for (i = 0; i < PCI_STD_NUM_BARS; i++) {
    if (pdev->resource[i].flags)
      bars |= 1 << i;
  }
  return bars;
}

int pci_select_bars(struct pci_dev *dev, unsigned long flags) {
  int bars = 0, i;

  if (!dev)
    return 0;
  for (i = 0; i < PCI_STD_NUM_BARS; i++) {
    if (pci_resource_flags(dev, i) & flags)
      bars |= 1 << i;
  }
  return bars;
}

int pci_request_regions(struct pci_dev *pdev, const char *res_name) {
  if (!pdev)
    return -EINVAL;
  return kpi_pci_request_selected(pdev, kpi_pci_all_bars(pdev), res_name);
}

int pci_request_regions_exclusive(struct pci_dev *pdev, const char *res_name) {
  return pci_request_regions(pdev, res_name);
}

void pci_release_regions(struct pci_dev *pdev) {
  if (!pdev)
    return;
  kpi_pci_release_selected(pdev, kpi_pci_all_bars(pdev));
}

int pci_request_selected_regions(struct pci_dev *pdev, int bars,
                                 const char *res_name) {
  return kpi_pci_request_selected(pdev, bars, res_name);
}

int pci_request_selected_regions_exclusive(struct pci_dev *pdev, int bars,
                                           const char *res_name) {
  return kpi_pci_request_selected(pdev, bars, res_name);
}

void pci_release_selected_regions(struct pci_dev *pdev, int bars) {
  if (!pdev)
    return;
  kpi_pci_release_selected(pdev, bars);
}

/* ── BAR mapping ────────────────────────────────────────────────────────── */

static void __iomem *kpi_pci_iomap(struct pci_dev *dev, int bar,
                                   unsigned long offset, unsigned long maxlen,
                                   bool wc) {
  resource_size_t start, len;
  unsigned long flags;

  if (!dev || bar < 0 || bar >= PCI_STD_NUM_BARS)
    return NULL;
  if (!(dev->resource[bar].flags))
    return NULL;

  len = pci_resource_len(dev, bar);
  flags = pci_resource_flags(dev, bar);
  if (!len || offset > len)
    return NULL;
  if (!maxlen || maxlen > len - offset)
    maxlen = (unsigned long)(len - offset);

  start = pci_resource_start(dev, bar) + offset;
  if (flags & IORESOURCE_IO)
    return (void __iomem *)(uintptr_t)start; /* raw port address */
  if (flags & IORESOURCE_MEM)
    return wc ? ioremap_wc(start, maxlen) : ioremap(start, maxlen);
  return NULL;
}

void __iomem *pci_iomap_range(struct pci_dev *dev, int bar,
                              unsigned long offset, unsigned long maxlen) {
  return kpi_pci_iomap(dev, bar, offset, maxlen, false);
}

void __iomem *pci_iomap_wc_range(struct pci_dev *dev, int bar,
                                 unsigned long offset, unsigned long maxlen) {
  return kpi_pci_iomap(dev, bar, offset, maxlen, true);
}

void __iomem *pci_iomap(struct pci_dev *dev, int bar, unsigned long max) {
  return kpi_pci_iomap(dev, bar, 0, max, false);
}

void __iomem *pci_iomap_wc(struct pci_dev *dev, int bar, unsigned long max) {
  return kpi_pci_iomap(dev, bar, 0, max, true);
}

void pci_iounmap(struct pci_dev *dev, void __iomem *addr) {
  (void)dev;
  /* I/O BAR mappings are raw port addresses, not VMAP addresses. */
  if (addr && (uintptr_t)addr > 0xFFFF)
    iounmap(addr);
}

struct kpi_pcim_mapping {
  struct pci_dev *dev;
  void __iomem *addr;
  int bar;
};

static void kpi_pcim_release_mapping(void *data) {
  struct kpi_pcim_mapping *mapping = data;
  pci_iounmap(mapping->dev, mapping->addr);
  pci_release_region(mapping->dev, mapping->bar);
  kfree(mapping);
}

void __iomem *pcim_iomap_region(struct pci_dev *pdev, int bar,
                                 const char *name) {
  if (!pdev || bar < 0 || bar >= PCI_STD_NUM_BARS)
    return IOMEM_ERR_PTR(-EINVAL);
  struct resource *res = &pdev->resource[bar];
  if (!(res->flags & (IORESOURCE_MEM | IORESOURCE_IO)) ||
      !pci_resource_len(pdev, bar))
    return IOMEM_ERR_PTR(-EINVAL);
  if (res->flags & IORESOURCE_BUSY)
    return IOMEM_ERR_PTR(-EBUSY);
  struct kpi_pcim_mapping *mapping = kzalloc(sizeof(*mapping), GFP_KERNEL);
  if (!mapping)
    return IOMEM_ERR_PTR(-ENOMEM);
  /* Own the region and mapping in one devres action so the BAR busy flag
   * is cleared on both probe failure and driver removal. */
  if (!__request_region(kpi_pci_region_parent(res->flags), res->start,
                        resource_size(res), name, 0)) {
    kfree(mapping);
    return IOMEM_ERR_PTR(-EBUSY);
  }
  res->flags |= IORESOURCE_BUSY;
  mapping->dev = pdev;
  mapping->bar = bar;
  mapping->addr = pci_iomap(pdev, bar, 0);
  if (!mapping->addr) {
    kpi_pcim_release_mapping(mapping);
    return IOMEM_ERR_PTR(-ENOMEM);
  }
  void __iomem *addr = mapping->addr;
  int ret = devm_add_action_or_reset(&pdev->dev, kpi_pcim_release_mapping,
                                     mapping);
  return ret ? IOMEM_ERR_PTR(ret) : addr;
}

static void kpi_pci_teardown_legacy_intx(struct pci_dev *dev) {
  int idx;

  if (!dev)
    return;
  idx = kpi_pci_index_of(dev);
  if (idx < 0 ||
      idx >= (int)(sizeof(kpi_pci_irqs) / sizeof(kpi_pci_irqs[0])))
    return;
  if (kpi_pci_irqs[idx].used && kpi_pci_irqs[idx].auto_intx)
    pci_free_irq_vectors(dev);
}
