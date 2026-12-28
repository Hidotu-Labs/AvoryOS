/* System power source for imported drivers.
 *
 * CONFIG_POWER_SUPPLY is off, and the stock stub returns -ENOSYS, which GPU
 * drivers read as "on battery": amdgpu then applies the board's battery clock
 * limits for good. The state comes from the native ACPI driver instead
 * (kernel/src/acpi/power_supply.c). */

#include <linux/power_supply.h>

/* Native; reads a cached snapshot, never AML. */
extern int acpi_power_system_supplied(void);

int power_supply_is_system_supplied(void) {
  return acpi_power_system_supplied();
}

#ifdef AVORYOS_AMDGPU_MEMORY_POLICY
#include <linux/init.h>
#include <linux/pci.h>
#include <linux/pm_runtime.h>
#include <linux/workqueue.h>
#include "amdgpu.h"
#include "amdgpu_dpm.h"

/* Upstream learns of AC changes through an ACPI notifier that needs
 * CONFIG_ACPI. */
static void kpi_amdgpu_power_source_work(struct work_struct *work) {
  bool supplied = power_supply_is_system_supplied() > 0;
  struct pci_dev *pdev = NULL;

  (void)work;
  while ((pdev = pci_get_device(PCI_VENDOR_ID_ATI, PCI_ANY_ID, pdev))) {
    struct drm_device *ddev;
    struct amdgpu_device *adev;
    int active;

    if (!pdev->driver || strcmp(pdev->driver->name, "amdgpu"))
      continue;
    ddev = pci_get_drvdata(pdev);
    if (!ddev)
      continue;
    adev = drm_to_adev(ddev);
    /* Not initialized yet: the next refresh tries again. */
    if (!adev->pm.dpm_enabled || adev->pm.ac_power == supplied)
      continue;

    /* 0: runtime suspended, so leave the registers alone; the refresh after
     * it resumes applies the change. Negative: runtime PM is off, active. */
    active = pm_runtime_get_if_active(&pdev->dev);
    if (!active)
      continue;
    dev_info(&pdev->dev, "power source: %s\n", supplied ? "AC" : "battery");
    amdgpu_pm_acpi_event_handler(adev);
    amdgpu_dpm_compute_clocks(adev);
    if (active > 0) {
      pm_runtime_mark_last_busy(&pdev->dev);
      pm_runtime_put_autosuspend(&pdev->dev);
    }
  }
}

static DECLARE_WORK(kpi_power_source_work, kpi_amdgpu_power_source_work);
static bool kpi_power_source_ready;

/* Called by kpower after every refresh of the AC state, which can start
 * before the workqueues exist. */
void linuxkpi_power_source_refreshed(void) {
  if (__atomic_load_n(&kpi_power_source_ready, __ATOMIC_ACQUIRE))
    schedule_work(&kpi_power_source_work);
}

static int __init kpi_power_source_init(void) {
  __atomic_store_n(&kpi_power_source_ready, true, __ATOMIC_RELEASE);
  return 0;
}
late_initcall(kpi_power_source_init);
#endif
