/* Shared by uacpi_host.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_ACPI_UACPI_HOST_INTERNAL_H
#define SRC_ACPI_UACPI_HOST_INTERNAL_H

#include "acpi/acpi_internal.h"
#include <uacpi/kernel_api.h>
#include <uacpi/namespace.h>
#include <uacpi/opregion.h>
#include <uacpi/resources.h>
#include <uacpi/status.h>
#include <uacpi/types.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include <ascension/io/io.h>
#include "console/console.h"
#include <ascension/cpu/irq.h>
#include "drivers/pci/pci.h"
#include "hal/hal.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lock/spinlock.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include "smp/smp.h"
#include "apic/lapic_timer.h"

extern volatile bool acpi_host_atomic;
void uacpi_kernel_stall(uacpi_u8 usec);
uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 initial_units);
uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle handle,
                                             uacpi_u16 timeout_ms);
void uacpi_kernel_signal_semaphore(uacpi_handle handle);

#endif
