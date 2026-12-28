/* Shared by pci.c and the files split from it. Not for use elsewhere. */
#ifndef LINUXKPI_SRC_PCI_INTERNAL_H
#define LINUXKPI_SRC_PCI_INTERNAL_H

#include <linux/delay.h>
#include <linux/device.h>
#include <linuxkpi/intel_display_platform.h>
#include <linuxkpi/probe_diag.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/interrupt.h>
#include <linux/ioport.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/moduleparam.h>
#include <linux/pci.h>
#include <linux/pm.h>
#include <linux/pm_runtime.h>
#include <linux/version.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/jiffies.h>
#include <linux/workqueue.h>
#include <linuxkpi/log.h>
#include <linuxkpi/native_irq.h>
#include <linuxkpi/native_pci.h>
#include <linuxkpi/native_sysfs.h>

/* Registered LinuxKPI PCI drivers. */
struct kpi_pci_driver {
  struct pci_driver *drv;
  struct list_head node;
};

/* ── MSI/MSI-X vector allocation (Phase 5 C2) ───────────────────────────── */

#define KPI_PCI_IRQ_MAX_VECTORS 32

struct kpi_pci_irq_vec {
  void *native;
  unsigned int index;
};

struct kpi_pci_irq_state {
  bool legacy_msi;
  bool auto_intx;
  unsigned int old_irq;
  bool used;
  void *native;
  unsigned int count;
  unsigned int irq[KPI_PCI_IRQ_MAX_VECTORS];
  struct kpi_pci_irq_vec vecs[KPI_PCI_IRQ_MAX_VECTORS];
};

extern bool linuxkpi_nouveau_device_registered(struct pci_dev *) __attribute__((weak));
extern void linuxkpi_netdev_fail_next_register(int) __attribute__((weak));
extern unsigned linuxkpi_netdev_registered_count(void) __attribute__((weak));

extern struct pci_dev **kpi_devs;
extern int kpi_dev_count;
extern struct list_head kpi_pci_drivers;
extern bool kpi_amdgpu;
extern bool kpi_nouveau;
extern bool kpi_nouveau_probed;
extern bool kpi_nouveau_probe_cleanup_test;
extern bool kpi_nouveau_remove_on_shutdown;
extern char kpi_nouveau_bdf[32];
extern bool kpi_i915_probe_test;
bool kpi_i915_probe_allowed(struct pci_driver *drv, struct pci_dev *pdev,
                                   const struct pci_device_id **match);
void kpi_i915_test_stolen(void);
void kpi_i915_test_selection(struct pci_driver *drv);
extern bool kpi_r8169_probe_fail_test;
bool kpi_realtek_probe_allowed(const struct pci_driver *drv,
                                     const struct pci_dev *pdev);
extern bool kpi_amdgpu_probed;
extern int kpi_amdgpu_probe_result;
extern struct resource ioport_resource;
struct resource *__request_region(struct resource *parent,
                                  resource_size_t start, resource_size_t n,
                                  const char *name, int flags);
void __release_region(struct resource *parent, resource_size_t start,
                      resource_size_t n);
void kpi_devm_release_region_action(void *data);
const struct pci_device_id *pci_match_id(const struct pci_device_id *ids,
                                         struct pci_dev *dev);
int pci_read_config_byte(const struct pci_dev *dev, int where, u8 *val);
int pci_read_config_word(const struct pci_dev *dev, int where, u16 *val);
int pci_read_config_dword(const struct pci_dev *dev, int where, u32 *val);
int pci_write_config_byte(const struct pci_dev *dev, int where, u8 val);
int pci_write_config_word(const struct pci_dev *dev, int where, u16 val);
int pci_write_config_dword(const struct pci_dev *dev, int where, u32 val);
u8 pci_find_capability(struct pci_dev *dev, int cap);
int pcie_capability_read_word(struct pci_dev *dev, int pos, u16 *val);
int pcie_capability_read_dword(struct pci_dev *dev, int pos, u32 *val);
int pcie_capability_clear_and_set_word_locked(struct pci_dev *dev, int pos,
                                              u16 clear, u16 set);
int pci_set_power_state(struct pci_dev *dev, pci_power_t state);
int kpi_pci_index_of(const struct pci_dev *dev);
extern struct kpi_pci_irq_state kpi_pci_irqs[256];
void pci_free_irq_vectors(struct pci_dev *dev);
void kpi_pci_setup_legacy_intx(struct pci_dev *dev);
int pci_pm_runtime_suspend(struct device *dev);
int pci_pm_runtime_resume(struct device *dev);
int pci_pm_runtime_idle(struct device *dev);

#endif
