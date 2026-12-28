#include "pci_internal.h"
#ifndef PCI_IRQ_LEGACY
#define PCI_IRQ_LEGACY PCI_IRQ_INTX
#endif

/* ── device lookup ──────────────────────────────────────────────────────── */

int kpi_pci_index_of(const struct pci_dev *dev) {
  int i;

  for (i = 0; i < kpi_dev_count; i++) {
    if (kpi_devs[i] == dev)
      return i;
  }
  return -1;
}

struct pci_dev *pci_get_device(unsigned int vendor, unsigned int device,
                               struct pci_dev *from) {
  int start = 0, i;

  if (from) {
    start = kpi_pci_index_of(from);
    if (start < 0)
      return NULL;
    start++;
  }

  for (i = start; i < kpi_dev_count; i++) {
    struct pci_dev *pdev = kpi_devs[i];

    if (vendor != PCI_ANY_ID && pdev->vendor != vendor)
      continue;
    if (device != PCI_ANY_ID && pdev->device != device)
      continue;
    return pdev;
  }
  return NULL;
}

struct pci_dev *pci_get_subsys(unsigned int vendor, unsigned int device,
                               unsigned int ss_vendor, unsigned int ss_device,
                               struct pci_dev *from) {
  int start = 0, i;

  if (from) {
    start = kpi_pci_index_of(from);
    if (start < 0)
      return NULL;
    start++;
  }

  for (i = start; i < kpi_dev_count; i++) {
    struct pci_dev *pdev = kpi_devs[i];

    if (vendor != PCI_ANY_ID && pdev->vendor != vendor)
      continue;
    if (device != PCI_ANY_ID && pdev->device != device)
      continue;
    if (ss_vendor != PCI_ANY_ID && pdev->subsystem_vendor != ss_vendor)
      continue;
    if (ss_device != PCI_ANY_ID && pdev->subsystem_device != ss_device)
      continue;
    return pdev;
  }
  return NULL;
}

struct pci_dev *pci_get_class(unsigned int class, struct pci_dev *from) {
  int start = 0, i;

  if (from) {
    start = kpi_pci_index_of(from);
    if (start < 0)
      return NULL;
    start++;
  }

  for (i = start; i < kpi_dev_count; i++) {
    if ((kpi_devs[i]->class & 0xFFFFFF) == (class & 0xFFFFFF))
      return kpi_devs[i];
  }
  return NULL;
}

struct pci_dev *pci_get_domain_bus_and_slot(int domain, unsigned int bus,
                                            unsigned int devfn) {
  int i;

  if (domain != 0)
    return NULL;
  for (i = 0; i < kpi_dev_count; i++) {
    struct pci_dev *pdev = kpi_devs[i];

    if (pdev->bus && pdev->bus->number == bus && pdev->devfn == devfn)
      return pdev;
  }
  return NULL;
}

int pci_bus_read_config_byte(struct pci_bus *bus, unsigned int devfn,
                             int where, u8 *value) {
  if (!value)
    return PCIBIOS_BAD_REGISTER_NUMBER;
  *value = 0xff;
  struct pci_dev *dev = bus ? pci_get_domain_bus_and_slot(
      pci_domain_nr(bus), bus->number, devfn) : NULL;
  return dev ? pci_read_config_byte(dev, where, value) : PCIBIOS_DEVICE_NOT_FOUND;
}

int pci_bus_read_config_word(struct pci_bus *bus, unsigned int devfn,
                             int where, u16 *value) {
  if (!value)
    return PCIBIOS_BAD_REGISTER_NUMBER;
  *value = 0xffff;
  struct pci_dev *dev = bus ? pci_get_domain_bus_and_slot(
      pci_domain_nr(bus), bus->number, devfn) : NULL;
  return dev ? pci_read_config_word(dev, where, value) : PCIBIOS_DEVICE_NOT_FOUND;
}

int pci_bus_write_config_byte(struct pci_bus *bus, unsigned int devfn,
                              int where, u8 value) {
  struct pci_dev *dev = bus ? pci_get_domain_bus_and_slot(
      pci_domain_nr(bus), bus->number, devfn) : NULL;
  return dev ? pci_write_config_byte(dev, where, value) : PCIBIOS_DEVICE_NOT_FOUND;
}

void pci_d3cold_disable(struct pci_dev *dev) {
  if (dev)
    dev->no_d3cold = true;
}

void pci_d3cold_enable(struct pci_dev *dev) {
  if (dev)
    dev->no_d3cold = false;
}

struct pci_dev *pci_dev_get(struct pci_dev *dev) { return dev; }

void pci_dev_put(struct pci_dev *dev) { (void)dev; }

int pci_dev_present(const struct pci_device_id *ids) {
  int i;

  for (i = 0; i < kpi_dev_count; i++) {
    if (pci_match_id(ids, kpi_devs[i]))
      return 1;
  }
  return 0;
}

/* One state slot per wrapper; wrappers live for the kernel's lifetime. */
struct kpi_pci_irq_state kpi_pci_irqs[256];

static void kpi_pci_irq_mask_cb(void *data, int masked) {
  struct kpi_pci_irq_vec *v = data;

  linuxkpi_native_pci_irq_mask(v->native, v->index, masked);
}

int pci_msi_vec_count(struct pci_dev *dev) {
  if (!dev || !dev->msi_cap)
    return 0;
  return 1; /* the native MSI path supports one vector */
}

int pci_msix_vec_count(struct pci_dev *dev) {
  u16 flags = 0;

  if (!dev || !dev->msix_cap)
    return 0;
  if (pci_read_config_word(dev, dev->msix_cap + PCI_MSIX_FLAGS, &flags) !=
      PCIBIOS_SUCCESSFUL)
    return 0;
  return (int)(flags & PCI_MSIX_FLAGS_QSIZE) + 1;
}

static unsigned int kpi_pci_flags_to_modes(unsigned int flags) {
  unsigned int modes = 0;

  if (flags & PCI_IRQ_LEGACY)
    modes |= LINUXKPI_IRQ_MODE_INTX;
  if (flags & PCI_IRQ_MSI)
    modes |= LINUXKPI_IRQ_MODE_MSI;
  if (flags & PCI_IRQ_MSIX)
    modes |= LINUXKPI_IRQ_MODE_MSIX;
  return modes;
}

static void kpi_pcim_msi_release(void *data) {
  struct pci_dev *dev = data;

  dev->is_msi_managed = false;
  pci_free_irq_vectors(dev);
}

int pci_alloc_irq_vectors_affinity(struct pci_dev *dev, unsigned int min_vecs,
                                   unsigned int max_vecs, unsigned int flags,
                                   struct irq_affinity *affd) {
  struct kpi_pci_irq_state *st;
  unsigned int modes, i;
  int idx, count;

  (void)affd;
  if (!dev || min_vecs == 0 || max_vecs < min_vecs)
    return -EINVAL;
  idx = kpi_pci_index_of(dev);
  if (idx < 0 ||
      idx >= (int)(sizeof(kpi_pci_irqs) / sizeof(kpi_pci_irqs[0])))
    return -EINVAL;
  st = &kpi_pci_irqs[idx];
  if (st->used) {
    if (st->auto_intx)
      pci_free_irq_vectors(dev);
    else
      return -EBUSY;
  }

  modes = kpi_pci_flags_to_modes(flags);
  if (!modes)
    return -EINVAL;
  count = (int)min_vecs;
  if (count > KPI_PCI_IRQ_MAX_VECTORS)
    count = KPI_PCI_IRQ_MAX_VECTORS;

  st->native =
      linuxkpi_native_pci_irq_request(dev->sysdata, (unsigned int)count, modes);
  if (!st->native)
    return -ENOSPC;

  st->used = true;
  st->count = (unsigned int)count;
  for (i = 0; i < (unsigned int)count; i++) {
    int irq = linuxkpi_native_pci_irq_vector(st->native, i);

    if (irq < 0) {
      for (unsigned int j = 0; j < i; j++)
        linuxkpi_irq_unregister_mask(st->irq[j]);
      linuxkpi_native_pci_irq_release(st->native);
      memset(st, 0, sizeof(*st));
      return -ENOSPC;
    }
    st->irq[i] = (unsigned int)irq;
    st->vecs[i].native = st->native;
    st->vecs[i].index = i;
    if (linuxkpi_native_pci_irq_can_mask(st->native))
      linuxkpi_irq_register_mask(st->irq[i], kpi_pci_irq_mask_cb, &st->vecs[i]);
  }
  /* Upstream pcim_setup_msi_release(): vectors of a pcim-enabled device are
   * freed by devres, including the failed-probe unwind. */
  if (pci_is_managed(dev) && !dev->is_msi_managed) {
    if (devm_add_action(&dev->dev, kpi_pcim_msi_release, dev)) {
      pci_free_irq_vectors(dev);
      return -ENOMEM;
    }
    dev->is_msi_managed = true;
  }
  return count;
}

int pci_alloc_irq_vectors(struct pci_dev *dev, unsigned int min_vecs,
                          unsigned int max_vecs, unsigned int flags) {
  return pci_alloc_irq_vectors_affinity(dev, min_vecs, max_vecs, flags, NULL);
}

int pci_irq_vector(struct pci_dev *dev, unsigned int nr) {
  struct kpi_pci_irq_state *st;
  int idx;

  if (!dev)
    return -EINVAL;
  idx = kpi_pci_index_of(dev);
  if (idx < 0 ||
      idx >= (int)(sizeof(kpi_pci_irqs) / sizeof(kpi_pci_irqs[0])))
    return -EINVAL;
  st = &kpi_pci_irqs[idx];
  if (!st->used || nr >= st->count)
    return -EINVAL;
  return (int)st->irq[nr];
}

const struct cpumask *pci_irq_get_affinity(struct pci_dev *pdev, int vec) {
  (void)pdev;
  (void)vec;
  return NULL;
}

void pci_free_irq_vectors(struct pci_dev *dev) {
  struct kpi_pci_irq_state *st;
  unsigned int i;
  int idx;

  if (!dev)
    return;
  idx = kpi_pci_index_of(dev);
  if (idx < 0 ||
      idx >= (int)(sizeof(kpi_pci_irqs) / sizeof(kpi_pci_irqs[0])))
    return;
  st = &kpi_pci_irqs[idx];
  if (!st->used)
    return;
  for (i = 0; i < st->count; i++)
    linuxkpi_irq_unregister_mask(st->irq[i]);
  linuxkpi_native_pci_irq_release(st->native);
  if (st->legacy_msi || st->auto_intx) {
    dev->irq = st->old_irq;
    if (st->legacy_msi)
      dev->msi_enabled = 0;
  }
  memset(st, 0, sizeof(*st));
}

void kpi_pci_setup_legacy_intx(struct pci_dev *dev) {
  struct kpi_pci_irq_state *st;
  unsigned int modes = LINUXKPI_IRQ_MODE_MSI;
  int idx, vec;

  if (!dev || !dev->sysdata)
    return;
  if (dev->pin != 0 && dev->irq > 0 && dev->irq < 224)
    modes |= LINUXKPI_IRQ_MODE_INTX;
  idx = kpi_pci_index_of(dev);
  if (idx < 0 ||
      idx >= (int)(sizeof(kpi_pci_irqs) / sizeof(kpi_pci_irqs[0])))
    return;
  st = &kpi_pci_irqs[idx];
  if (st->used)
    return;

  st->native = linuxkpi_native_pci_irq_request(dev->sysdata, 1, modes);
  if (!st->native)
    return;
  vec = linuxkpi_native_pci_irq_vector(st->native, 0);
  if (vec < 0) {
    linuxkpi_native_pci_irq_release(st->native);
    st->native = NULL;
    return;
  }
  st->used = true;
  st->auto_intx = true;
  st->old_irq = dev->irq;
  st->count = 1;
  st->irq[0] = (unsigned int)vec;
  dev->irq = st->irq[0];
}

/* Legacy MSI callers use pdev->irq, unlike pci_irq_vector users. */
int pci_enable_msi(struct pci_dev *dev) {
  int result = pci_alloc_irq_vectors(dev, 1, 1, PCI_IRQ_MSI);
  if (result < 0)
    return result;
  int index = kpi_pci_index_of(dev);
  struct kpi_pci_irq_state *state = &kpi_pci_irqs[index];
  state->old_irq = dev->irq;
  state->legacy_msi = true;
  dev->irq = state->irq[0];
  dev->msi_enabled = 1;
  return 0;
}
