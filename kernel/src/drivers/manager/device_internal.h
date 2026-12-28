/* Shared by device.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_MANAGER_DEVICE_INTERNAL_H
#define SRC_DRIVERS_MANAGER_DEVICE_INTERNAL_H

#include "drivers/manager/device.h"
#include "console/console.h"
#include "console/klog.h"
#include "drivers/pci/pci.h"
#include <ascension/io/io.h>
#include "lib/string.h"
#include <ascension/mm/heap.h>
#define DM_PM_DEVICE_MAX 512

extern struct device *root_node;
extern spinlock_t core_lock;
extern bool pm_transition;
extern bool pm_suspended;
extern bool driver_transition;
extern size_t active_mutations;
struct pci_device *pm_pci_device(struct device *dev);
int pm_pci_suspend_unbound(struct device *dev);
void device_get(struct device *dev);
void device_put(struct device *dev);

#endif
