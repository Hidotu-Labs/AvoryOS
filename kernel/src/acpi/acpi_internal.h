#ifndef ACPI_INTERNAL_H
#define ACPI_INTERNAL_H

/* Shared between acpi.c and the uACPI host glue (uacpi_host.c). */

#include "acpi/acpi.h"

void acpi_host_set_rsdp(uint64_t phys);
/* Kernel page tables are live: uacpi_kernel_map may add MMIO pages. */
void acpi_host_set_vmm_ready(void);
/* While set, uACPI sleeps and semaphore waits spin instead of blocking
 * (sleep-state transitions run with APs parked and the scheduler frozen). */
void acpi_host_set_atomic(bool atomic);
/* Starts the kacpid deferred-work thread. */
bool acpi_host_start_worker(void);

#endif
