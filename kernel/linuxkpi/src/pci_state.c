#include "pci_internal.h"
void pci_disable_msi(struct pci_dev *dev) {
  if (dev && dev->msi_enabled)
    pci_free_irq_vectors(dev);
}

/* ── configuration state save/restore (Phase 5 C1) ──────────────────────── */

/* Endpoint-only restore: never replay status, IDs or bridge controls. Save
 * PCIe device controls and MSI routing explicitly. MSI-X table restore and
 * extended capability recovery are not implemented; active MSI-X snapshots
 * fail rather than claiming to cover state we cannot restore. */
struct pci_saved_state {
  u32 config_space[16];
  u16 pcie_cap, pcie_version, devctl, devctl2;
  u16 msi_cap, msi_flags, msi_data;
  u32 msi_address, msi_address_hi, msi_mask;
};

struct kpi_pci_saved_caps {
  struct hlist_node node;
  struct pci_saved_state state;
};

static struct kpi_pci_saved_caps *kpi_pci_saved_caps(struct pci_dev *dev) {
  if (hlist_empty(&dev->saved_cap_space))
    return NULL;
  return hlist_entry(dev->saved_cap_space.first,
                     struct kpi_pci_saved_caps, node);
}

int pci_save_state(struct pci_dev *dev) {
  struct kpi_pci_saved_caps *caps;
  struct pci_saved_state state = {0};
  u16 flags;
  int i;

  if (!dev)
    return -EINVAL;
  dev->state_saved = false;
  if (dev->hdr_type != PCI_HEADER_TYPE_NORMAL)
    return -ENOTSUPP;
  if (dev->msix_cap) {
    if (pci_read_config_word(dev, dev->msix_cap + PCI_MSIX_FLAGS, &flags))
      return -EIO;
    if (flags & PCI_MSIX_FLAGS_ENABLE)
      return -ENOTSUPP;
  }
  for (i = 0; i < 16; i++) {
    if (pci_read_config_dword(dev, i * 4, &state.config_space[i]))
      return -EIO;
  }
  state.pcie_cap = dev->pcie_cap;
  if (state.pcie_cap) {
    if (pci_read_config_word(dev, state.pcie_cap + PCI_EXP_FLAGS, &flags) ||
        pci_read_config_word(dev, state.pcie_cap + PCI_EXP_DEVCTL, &state.devctl))
      return -EIO;
    state.pcie_version = flags & PCI_EXP_FLAGS_VERS;
    /* Bit 15 triggers FLR on endpoints; never replay a reset request. */
    state.devctl &= ~PCI_EXP_DEVCTL_BCR_FLR;
    if (state.pcie_version > 1 &&
        pci_read_config_word(dev, state.pcie_cap + PCI_EXP_DEVCTL2, &state.devctl2))
      return -EIO;
  }
  state.msi_cap = dev->msi_cap;
  if (state.msi_cap) {
    int cap = state.msi_cap;
    if (pci_read_config_word(dev, cap + PCI_MSI_FLAGS, &state.msi_flags) ||
        pci_read_config_dword(dev, cap + PCI_MSI_ADDRESS_LO, &state.msi_address))
      return -EIO;
    bool wide = state.msi_flags & PCI_MSI_FLAGS_64BIT;
    if ((wide && pci_read_config_dword(dev, cap + PCI_MSI_ADDRESS_HI, &state.msi_address_hi)) ||
        pci_read_config_word(dev, cap + (wide ? PCI_MSI_DATA_64 : PCI_MSI_DATA_32), &state.msi_data))
      return -EIO;
    if ((state.msi_flags & PCI_MSI_FLAGS_MASKBIT) &&
        pci_read_config_dword(dev, cap + (wide ? PCI_MSI_MASK_64 : PCI_MSI_MASK_32), &state.msi_mask))
      return -EIO;
  }
  caps = kpi_pci_saved_caps(dev);
  if (!caps) {
    caps = kzalloc(sizeof(*caps), GFP_KERNEL);
    if (!caps)
      return -ENOMEM;
    hlist_add_head(&caps->node, &dev->saved_cap_space);
  }
  caps->state = state;
  memcpy(dev->saved_config_space, state.config_space, sizeof(state.config_space));
  dev->state_saved = true;
  return 0;
}

void pci_restore_state(struct pci_dev *dev) {
  struct kpi_pci_saved_caps *caps;
  struct pci_saved_state *state;
  u16 command;
  int i;

  if (!dev || !dev->state_saved)
    return;
  caps = kpi_pci_saved_caps(dev);
  if (!caps)
    return;
  state = &caps->state;
  if (pci_read_config_word(dev, PCI_COMMAND, &command)) {
    kprintf("%s", ("[WARN] LinuxKPI: PCI restore command read failed\n"));
    return;
  }
  /* Disable DMA and decoding until BARs and interrupt routing are valid. */
  pci_write_config_word(dev, PCI_COMMAND,
                        command & ~(PCI_COMMAND_IO | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER));
  for (i = 0; i < 6; i++)
    pci_write_config_dword(dev, PCI_BASE_ADDRESS_0 + i * 4, state->config_space[4 + i]);
  pci_write_config_dword(dev, PCI_ROM_ADDRESS, state->config_space[12]);
  pci_write_config_byte(dev, PCI_CACHE_LINE_SIZE, state->config_space[3] & 0xff);
  pci_write_config_byte(dev, PCI_LATENCY_TIMER, (state->config_space[3] >> 8) & 0xff);
  pci_write_config_byte(dev, PCI_INTERRUPT_LINE, state->config_space[15] & 0xff);
  if (state->pcie_cap) {
    pci_write_config_word(dev, state->pcie_cap + PCI_EXP_DEVCTL, state->devctl);
    if (state->pcie_version > 1)
      pci_write_config_word(dev, state->pcie_cap + PCI_EXP_DEVCTL2, state->devctl2);
  }
  if (state->msi_cap) {
    int cap = state->msi_cap;
    bool wide = state->msi_flags & PCI_MSI_FLAGS_64BIT;
    pci_write_config_word(dev, cap + PCI_MSI_FLAGS, state->msi_flags & ~PCI_MSI_FLAGS_ENABLE);
    pci_write_config_dword(dev, cap + PCI_MSI_ADDRESS_LO, state->msi_address);
    if (wide)
      pci_write_config_dword(dev, cap + PCI_MSI_ADDRESS_HI, state->msi_address_hi);
    pci_write_config_word(dev, cap + (wide ? PCI_MSI_DATA_64 : PCI_MSI_DATA_32), state->msi_data);
    if (state->msi_flags & PCI_MSI_FLAGS_MASKBIT)
      pci_write_config_dword(dev, cap + (wide ? PCI_MSI_MASK_64 : PCI_MSI_MASK_32), state->msi_mask);
    pci_write_config_word(dev, cap + PCI_MSI_FLAGS, state->msi_flags);
  }
  /* Narrow write avoids clearing the adjacent W1C PCI_STATUS register. */
  pci_write_config_word(dev, PCI_COMMAND, state->config_space[1] & 0xffff);
  dev->state_saved = false;
}

struct pci_saved_state *pci_store_saved_state(struct pci_dev *dev) {
  struct kpi_pci_saved_caps *caps;
  struct pci_saved_state *state;
  if (!dev || !dev->state_saved)
    return NULL;
  caps = kpi_pci_saved_caps(dev);
  if (!caps)
    return NULL;
  state = kzalloc(sizeof(*state), GFP_KERNEL);
  if (state)
    *state = caps->state;
  return state;
}

int pci_load_saved_state(struct pci_dev *dev, struct pci_saved_state *state) {
  struct kpi_pci_saved_caps *caps;
  if (!dev)
    return -EINVAL;
  dev->state_saved = false;
  if (!state)
    return 0;
  if (dev->hdr_type != PCI_HEADER_TYPE_NORMAL ||
      state->pcie_cap != dev->pcie_cap || state->msi_cap != dev->msi_cap)
    return -EINVAL;
  caps = kpi_pci_saved_caps(dev);
  if (!caps) {
    caps = kzalloc(sizeof(*caps), GFP_KERNEL);
    if (!caps)
      return -ENOMEM;
    hlist_add_head(&caps->node, &dev->saved_cap_space);
  }
  caps->state = *state;
  memcpy(dev->saved_config_space, state->config_space, sizeof(state->config_space));
  dev->state_saved = true;
  return 0;
}

int pci_load_and_free_saved_state(struct pci_dev *dev,
                                  struct pci_saved_state **state) {
  int ret;

  if (!state)
    return -EINVAL;
  ret = pci_load_saved_state(dev, *state);
  kfree(*state);
  *state = NULL;
  return ret;
}

/* ── PCIe link helpers (Phase 5 C1) ─────────────────────────────────────── */

enum pci_bus_speed pcie_get_speed_cap(struct pci_dev *dev) {
  u32 lnkcap2 = 0, lnkcap = 0;

  if (!dev || !pci_is_pcie(dev))
    return PCI_SPEED_UNKNOWN;

  /* Link Capabilities 2 (PCIe r3.0+) reports the full supported-speed
   * vector; fall back to the 2.5/5.0 GT/s field in Link Capabilities. */
  if (pcie_capability_read_dword(dev, PCI_EXP_LNKCAP2, &lnkcap2) == 0 &&
      lnkcap2) {
    if (lnkcap2 & PCI_EXP_LNKCAP2_SLS_64_0GB)
      return PCIE_SPEED_64_0GT;
    if (lnkcap2 & PCI_EXP_LNKCAP2_SLS_32_0GB)
      return PCIE_SPEED_32_0GT;
    if (lnkcap2 & PCI_EXP_LNKCAP2_SLS_16_0GB)
      return PCIE_SPEED_16_0GT;
    if (lnkcap2 & PCI_EXP_LNKCAP2_SLS_8_0GB)
      return PCIE_SPEED_8_0GT;
    if (lnkcap2 & PCI_EXP_LNKCAP2_SLS_5_0GB)
      return PCIE_SPEED_5_0GT;
    if (lnkcap2 & PCI_EXP_LNKCAP2_SLS_2_5GB)
      return PCIE_SPEED_2_5GT;
    return PCI_SPEED_UNKNOWN;
  }

  if (pcie_capability_read_dword(dev, PCI_EXP_LNKCAP, &lnkcap) != 0 ||
      !lnkcap)
    return PCI_SPEED_UNKNOWN;

  switch (lnkcap & PCI_EXP_LNKCAP_SLS) {
  case PCI_EXP_LNKCAP_SLS_2_5GB:
    return PCIE_SPEED_2_5GT;
  case PCI_EXP_LNKCAP_SLS_5_0GB:
    return PCIE_SPEED_5_0GT;
  case PCI_EXP_LNKCAP_SLS_8_0GB:
    return PCIE_SPEED_8_0GT;
  case PCI_EXP_LNKCAP_SLS_16_0GB:
    return PCIE_SPEED_16_0GT;
  case PCI_EXP_LNKCAP_SLS_32_0GB:
    return PCIE_SPEED_32_0GT;
  case PCI_EXP_LNKCAP_SLS_64_0GB:
    return PCIE_SPEED_64_0GT;
  default:
    return PCI_SPEED_UNKNOWN;
  }
}

enum pcie_link_width pcie_get_width_cap(struct pci_dev *dev) {
  u32 lnkcap = 0;

  if (!dev || !pci_is_pcie(dev))
    return PCIE_LNK_WIDTH_UNKNOWN;
  if (pcie_capability_read_dword(dev, PCI_EXP_LNKCAP, &lnkcap) != 0 ||
      !lnkcap)
    return PCIE_LNK_WIDTH_UNKNOWN;
  lnkcap = (lnkcap & PCI_EXP_LNKCAP_MLW) >> 4;
  return lnkcap ? (enum pcie_link_width)lnkcap : PCIE_LNK_WIDTH_UNKNOWN;
}

void pcie_print_link_status(struct pci_dev *dev) {
  u16 lnksta = 0;

  if (!dev || !pci_is_pcie(dev))
    return;
  pcie_capability_read_word(dev, PCI_EXP_LNKSTA, &lnksta);
  dev_info(&dev->dev,
           "PCIe link: current x%u (speed code %u), capable x%d (speed %d)\n",
           (unsigned int)((lnksta & PCI_EXP_LNKSTA_NLW) >> 4),
           (unsigned int)(lnksta & PCI_EXP_LNKSTA_CLS),
           (int)pcie_get_width_cap(dev), (int)pcie_get_speed_cap(dev));
}

int pci_wait_for_pending_transaction(struct pci_dev *dev) {
  u16 devsta = 0;
  int i;

  if (!dev || !pci_is_pcie(dev))
    return 1; /* nothing to wait for */
  for (i = 0; i < 100; i++) {
    if (pcie_capability_read_word(dev, PCI_EXP_DEVSTA, &devsta) != 0)
      return 0;
    if (!(devsta & PCI_EXP_DEVSTA_TRPND))
      return 1;
    msleep(1);
  }
  return 0; /* bounded 100 ms wait */
}

bool pci_device_is_present(struct pci_dev *pdev) {
  u32 id = 0;

  if (!pdev || pci_dev_is_disconnected(pdev))
    return false;
  if (pci_read_config_dword(pdev, PCI_VENDOR_ID, &id) != PCIBIOS_SUCCESSFUL)
    return false;
  return (id & 0xFFFF) != 0xFFFF;
}

static int kpi_pci_release_resource(struct pci_dev *dev, int resno) {
  struct resource *res;

  if (!dev || resno < 0 || resno >= DEVICE_COUNT_RESOURCE)
    return -EINVAL;
  res = &dev->resource[resno];
  if (res->parent) {
    __release_region(res->parent, res->start, resource_size(res));
    res->parent = NULL;
  }
  res->start = 0;
  res->end = 0;
  res->flags = 0;
  return 0;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 18, 0)
int pci_release_resource(struct pci_dev *dev, int resno) {
  return kpi_pci_release_resource(dev, resno);
}
#else
void pci_release_resource(struct pci_dev *dev, int resno) {
  (void)kpi_pci_release_resource(dev, resno);
}
#endif

/* ── ROM (size probe + map) ─────────────────────────────────────────────── */

int pci_enable_rom(struct pci_dev *pdev) {
  u32 rom_addr = 0;

  if (!pdev)
    return -EINVAL;
  if (pci_read_config_dword(pdev, PCI_ROM_ADDRESS, &rom_addr) !=
      PCIBIOS_SUCCESSFUL)
    return -EIO;
  if (!rom_addr || rom_addr == 0xFFFFFFFFu)
    return -EIO;
  if (!(rom_addr & PCI_ROM_ADDRESS_ENABLE))
    pci_write_config_dword(pdev, PCI_ROM_ADDRESS,
                           rom_addr | PCI_ROM_ADDRESS_ENABLE);
  return 0;
}

void pci_disable_rom(struct pci_dev *pdev) {
  u32 rom_addr = 0;

  if (!pdev)
    return;
  if (pci_read_config_dword(pdev, PCI_ROM_ADDRESS, &rom_addr) !=
      PCIBIOS_SUCCESSFUL)
    return;
  if (rom_addr & PCI_ROM_ADDRESS_ENABLE)
    pci_write_config_dword(pdev, PCI_ROM_ADDRESS,
                           rom_addr & ~PCI_ROM_ADDRESS_ENABLE);
}

/* Firmware (OVMF under QEMU, and the same for VFIO boots) commonly leaves
 * expansion ROM BARs unassigned (address bits all-ones).  Upstream assigns
 * one from the bridge windows with pci_assign_resource(); this shim scans the
 * low 32-bit MMIO hole downwards, avoiding every decoded BAR.  Reserved
 * CPU/IOAPIC/HPET space starts at 0xFEC00000.  Documented in gaps.md. */
#define KPI_PCI_MMIO_HOLE_START 0x80000000ULL
#define KPI_PCI_MMIO_HOLE_END 0xFEC00000ULL

static bool kpi_pci_mmio_range_free(resource_size_t start, size_t len,
                                    const struct pci_dev *self) {
  int i, j;

  for (i = 0; i < kpi_dev_count; i++) {
    const struct pci_dev *pdev = kpi_devs[i];

    for (j = 0; j < DEVICE_COUNT_RESOURCE; j++) {
      const struct resource *r = &pdev->resource[j];
      resource_size_t rstart, rend;

      if (pdev == self && j == PCI_ROM_RESOURCE)
        continue;
      if (!(r->flags & IORESOURCE_MEM) || !resource_size(r))
        continue;
      rstart = r->start;
      rend = r->end + 1;
      if (rstart < start + len && start < rend)
        return false;
    }
  }
  return true;
}

static resource_size_t kpi_pci_assign_rom_address(const struct pci_dev *self,
                                                  size_t len) {
  resource_size_t candidate;

  if (!len)
    return 0;
  candidate = ((resource_size_t)KPI_PCI_MMIO_HOLE_END - len) &
              ~((resource_size_t)len - 1);
  while (candidate >= (resource_size_t)KPI_PCI_MMIO_HOLE_START) {
    if (kpi_pci_mmio_range_free(candidate, len, self))
      return candidate;
    if (candidate < (resource_size_t)KPI_PCI_MMIO_HOLE_START + len)
      break;
    candidate -= len;
  }
  return 0;
}

void __iomem *pci_map_rom(struct pci_dev *pdev, size_t *size) {
  struct resource *res;
  u32 orig = 0, probe = 0;
  resource_size_t start;
  size_t len;
  void __iomem *rom;
  bool was_enabled;

  if (!pdev || !size)
    return NULL;
  *size = 0;

  if (pci_read_config_dword(pdev, PCI_ROM_ADDRESS, &orig) !=
      PCIBIOS_SUCCESSFUL)
    return NULL;
  if (orig == 0xFFFFFFFFu)
    return NULL;

  /* Size the ROM BAR: save the original value, write all-ones, read the
   * size mask back, then restore.  This is the same sequence upstream's
   * pci_read_bases() uses for expansion ROMs.  The BAR may have been
   * disabled but its address bits assigned, which is the common case. */
  pci_write_config_dword(pdev, PCI_ROM_ADDRESS, ~PCI_ROM_ADDRESS_ENABLE);
  pci_read_config_dword(pdev, PCI_ROM_ADDRESS, &probe);
  pci_write_config_dword(pdev, PCI_ROM_ADDRESS, orig);
  if (!probe || probe == 0xFFFFFFFFu)
    return NULL;

  probe &= PCI_ROM_ADDRESS_MASK;
  len = (u32)~probe + 1;
  if (!len)
    return NULL;

  /* An unassigned BAR reads back all-ones in every address bit above the
   * size mask after the sizing write (e.g. 0xFFFF0000 for a 64K ROM), and
   * OVMF leaves expansion ROM BARs in exactly that state.  Both a zero
   * address and that all-ones pattern mean "assign one". */
  start = (resource_size_t)(orig & PCI_ROM_ADDRESS_MASK);
  if (start == 0 || start == (resource_size_t)probe ||
      start == (resource_size_t)PCI_ROM_ADDRESS_MASK) {
    start = kpi_pci_assign_rom_address(pdev, len);
    if (!start)
      return NULL;
    orig = (orig & ~PCI_ROM_ADDRESS_MASK) | (u32)start;
    pci_write_config_dword(pdev, PCI_ROM_ADDRESS, orig);
  }

  res = &pdev->resource[PCI_ROM_RESOURCE];
  res->start = start;
  res->end = start + len - 1;
  res->flags = IORESOURCE_MEM;
  was_enabled = (orig & PCI_ROM_ADDRESS_ENABLE) != 0;
  if (was_enabled)
    res->flags |= IORESOURCE_ROM_ENABLE;

  if (pci_enable_rom(pdev))
    return NULL;

  rom = ioremap(start, len);
  if (!rom) {
    if (!was_enabled)
      pci_disable_rom(pdev);
    return NULL;
  }

  *size = len;
  return rom;
}

void pci_unmap_rom(struct pci_dev *pdev, void __iomem *rom) {
  struct resource *res;

  if (rom)
    iounmap(rom);
  if (!pdev)
    return;
  res = &pdev->resource[PCI_ROM_RESOURCE];
  /* IORESOURCE_ROM_ENABLE records that the ROM was already enabled before
   * pci_map_rom(); only disable when this call enabled it. */
  if (!(res->flags & IORESOURCE_ROM_ENABLE))
    pci_disable_rom(pdev);
}

/* ── Link-wave stubs (P6 C2) ──────────────────────────────────────────────
 *
 * Surface amdgpu references that has no native equivalent.  None of it is on
 * the Raphael bring-up path: PCIe MPS/bandwidth reporting, BAR resizing,
 * function-level reset and resource reassignment (no bridge windows), atomic
 * ops-to-root (no ACS routing), hotplug ignore, and MSI state restore.
 * Recorded in docs/graphics/linuxkpi-driver-development.md. */

int pcie_get_mps(struct pci_dev *dev) {
  u16 ctl = 0;
  if (!dev)
    return -EINVAL;
  if (pcie_capability_read_word(dev, PCI_EXP_DEVCTL, &ctl))
    return 128;
  return 128 << ((ctl & PCI_EXP_DEVCTL_PAYLOAD) >> 5);
}

u32 pcie_bandwidth_available(struct pci_dev *dev, struct pci_dev **limiting_dev,
                             enum pci_bus_speed *speed,
                             enum pcie_link_width *width) {
  if (limiting_dev)
    *limiting_dev = dev;
  if (speed)
    *speed = PCI_SPEED_UNKNOWN;
  if (width)
    *width = PCIE_LNK_WIDTH_UNKNOWN;
  return 0;
}

int pci_reset_function(struct pci_dev *dev) {
  u32 devcap = 0;
  int ret;

  if (!dev)
    return -EINVAL;
  if (!pci_is_pcie(dev))
    return -ENOTSUPP;
  if (pcie_capability_read_dword(dev, PCI_EXP_DEVCAP, &devcap) != 0 ||
      !(devcap & PCI_EXP_DEVCAP_FLR))
    return -ENOTSUPP;

  ret = pci_save_state(dev);
  if (ret)
    return ret;

  if (!pci_wait_for_pending_transaction(dev))
    dev_warn(&dev->dev, "PCIe FLR: pending transaction timeout before reset\n");

  ret = pcie_capability_set_word(dev, PCI_EXP_DEVCTL, PCI_EXP_DEVCTL_BCR_FLR);
  if (ret) {
    pci_restore_state(dev);
    return -EIO;
  }

  /* PCIe spec requires at least 100 ms after initiating FLR before accessing
   * configuration space or device registers. */
  msleep(100);
  (void)pci_wait_for_pending_transaction(dev);
  pci_restore_state(dev);
  return 0;
}

int pci_reset_bus(struct pci_dev *dev) {
  /* Reset affects other functions behind the bridge. LinuxKPI has no
   * coordinated bus reset/restore operation yet. */
  return dev ? -EOPNOTSUPP : -EINVAL;
}

int pcie_set_readrq(struct pci_dev *dev, int rq) {
  if (!dev || rq < 128 || rq > 4096 || (rq & (rq - 1)))
    return -EINVAL;
  u16 encoding = (u16)(__builtin_ctz((unsigned int)rq) - 7) << 12;
  int ret = pcie_capability_clear_and_set_word_locked(
      dev, PCI_EXP_DEVCTL, PCI_EXP_DEVCTL_READRQ, encoding);
  return ret ? -EIO : 0;
}

/* Max read request size in bytes (128..4096), as Linux returns it. amdgpu's
 * SI init (si.c) reads it and raises it to 512 when smaller. */
int pcie_get_readrq(struct pci_dev *dev) {
  u16 ctl = 0;
  if (!dev)
    return -EINVAL;
  pcie_capability_read_word(dev, PCI_EXP_DEVCTL, &ctl);
  return 128 << ((ctl & PCI_EXP_DEVCTL_READRQ) >> 12);
}

u32 pci_rebar_get_possible_sizes(struct pci_dev *pdev, int bar) {
  (void)pdev;
  (void)bar;
  return 0;
}

int pci_resize_resource(struct pci_dev *dev, int i, int size,
                        int exclude_bars) {
  (void)dev;
  (void)i;
  (void)size;
  (void)exclude_bars;
  return -ENOTSUPP;
}

int pci_enable_atomic_ops_to_root(struct pci_dev *dev, u32 cap_mask) {
  (void)dev;
  (void)cap_mask;
  return -EINVAL;
}

void pci_ignore_hotplug(struct pci_dev *dev) { (void)dev; }

void pci_restore_msi_state(struct pci_dev *dev) {
  struct kpi_pci_saved_caps *caps;
  struct pci_saved_state *state;

  if (!dev || !dev->msi_enabled)
    return;
  caps = kpi_pci_saved_caps(dev);
  if (!caps)
    return;
  state = &caps->state;
  if (state->msi_cap) {
    int cap = state->msi_cap;
    bool wide = state->msi_flags & PCI_MSI_FLAGS_64BIT;
    pci_write_config_word(dev, cap + PCI_MSI_FLAGS,
                          state->msi_flags & ~PCI_MSI_FLAGS_ENABLE);
    pci_write_config_dword(dev, cap + PCI_MSI_ADDRESS_LO, state->msi_address);
    if (wide)
      pci_write_config_dword(dev, cap + PCI_MSI_ADDRESS_HI,
                             state->msi_address_hi);
    pci_write_config_word(dev, cap + (wide ? PCI_MSI_DATA_64 : PCI_MSI_DATA_32),
                          state->msi_data);
    if (state->msi_flags & PCI_MSI_FLAGS_MASKBIT)
      pci_write_config_dword(
          dev, cap + (wide ? PCI_MSI_MASK_64 : PCI_MSI_MASK_32),
          state->msi_mask);
    pci_write_config_word(dev, cap + PCI_MSI_FLAGS, state->msi_flags);
  }
}

int pci_pm_runtime_suspend(struct device *dev) {
  struct pci_dev *pdev = to_pci_dev(dev);
  const struct dev_pm_ops *pm = dev->driver ? dev->driver->pm : NULL;
  int error;

  if (!pm || !pm->runtime_suspend)
    return -ENOSYS;

  error = pm->runtime_suspend(dev);
  if (error)
    return error;

  if (!pdev->state_saved)
    (void)pci_save_state(pdev);
  if (pdev->pm_cap && pdev->current_state == PCI_D0)
    (void)pci_set_power_state(pdev, PCI_D3hot);
  return 0;
}

int pci_pm_runtime_resume(struct device *dev) {
  struct pci_dev *pdev = to_pci_dev(dev);
  const struct dev_pm_ops *pm = dev->driver ? dev->driver->pm : NULL;

  if (pdev->pm_cap && pdev->current_state != PCI_D0)
    (void)pci_set_power_state(pdev, PCI_D0);
  if (pdev->state_saved)
    pci_restore_state(pdev);
  pci_restore_msi_state(pdev);

  if (!pm || !pm->runtime_resume)
    return -ENOSYS;
  return pm->runtime_resume(dev);
}

int pci_pm_runtime_idle(struct device *dev) {
  const struct dev_pm_ops *pm = dev->driver ? dev->driver->pm : NULL;

  if (pm && pm->runtime_idle)
    return pm->runtime_idle(dev);
  return 0;
}

struct resource *pci_bus_resource_n(const struct pci_bus *bus, int n) {
  (void)bus;
  (void)n;
  return NULL;
}

void pci_assign_unassigned_bus_resources(struct pci_bus *bus) { (void)bus; }
