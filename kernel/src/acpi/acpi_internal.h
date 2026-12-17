#ifndef ACPI_INTERNAL_H
#define ACPI_INTERNAL_H

/* Shared between acpi.c and the uACPI host glue (uacpi_host.c). */

#include <ascension/acpi/acpi.h>

void acpi_host_set_rsdp(uint64_t phys);
/* Kernel page tables are live: uacpi_kernel_map may add MMIO pages. */
void acpi_host_set_vmm_ready(void);
/* While set, uACPI sleeps and semaphore waits spin instead of blocking
 * (sleep-state transitions run with APs parked and the scheduler frozen). */
void acpi_host_set_atomic(bool atomic);
/* Starts the kacpid deferred-work thread. */
bool acpi_host_start_worker(void);
/* Finds the EC (PNP0C09), reads its ports from _CRS (legacy 0x62/0x66
 * fallback) and installs the EmbeddedControl OpRegion handler at the
 * namespace root. Must run between uacpi_namespace_load() and
 * uacpi_namespace_initialize() so EC _REG methods execute before any
 * _INI/_STA touches the EC. Returns false only if installation failed. */
bool acpi_host_install_ec_handler(void);
/* Starts the EC query-service thread (polls EC_SC.SCI, dispatches _Qnn).
 * Must run after uacpi_namespace_initialize() (so _Q methods can run)
 * and before GPE initialization enables the EC GPE, so a query pending
 * at boot is cleared instead of storming the SCI. No-op without an EC. */
bool acpi_host_start_ec_query(void);

#endif
