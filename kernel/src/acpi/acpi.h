#ifndef ACPI_H
#define ACPI_H

/* Ascension ACPI layer.
 *
 * Everything ACPI goes through uACPI (kernel/uacpi, host glue in
 * uacpi_host.c): table discovery, the AML interpreter, the event subsystem
 * (SCI, GPEs, fixed events), sleep states and reset.  This header keeps the
 * small kernel-facing API on top of it, and exposes uACPI's table layouts
 * (struct acpi_madt, acpi_fadt, acpi_mcfg, acpi_srat, acpi_hpet, ...).
 *
 * Bring-up happens in three stages:
 *   1. acpi_tables_init()     - before the PMM/heap: early table access only.
 *   2. acpi_init()            - after the VMM: parses the MADT.
 *   3. acpi_subsystem_init()  - after PCI enumeration with the scheduler up:
 *                               loads the namespace, installs the EC
 *                               OpRegion handler, runs _INI/_STA, enables
 *                               the SCI and fixed events. */

#include <limine.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <uacpi/acpi.h>
#include <uacpi/tables.h>

/* Stage 1: point uACPI at the RSDP and set up early table access. Needs only
 * the HHDM offset; safe before pmm_init(). Idempotent. */
bool acpi_tables_init(struct limine_rsdp_response *response);

/* Stage 2: parse the MADT (LAPIC/IOAPIC/ISO/CPU list). Calls
 * acpi_tables_init() itself if that has not happened yet. */
void acpi_init(struct limine_rsdp_response *response);

/* Stage 3: bring up the full uACPI subsystem. Boot option "acpi=noaml"
 * skips it and leaves only table access. */
void acpi_subsystem_init(void);

/* True once acpi_subsystem_init() loaded and initialized the namespace. */
bool acpi_aml_ready(void);

/* Table lookup. Returns the first checksum-valid table with this 4-char
 * signature, mapped for the kernel's lifetime, or NULL. */
void *acpi_find_table(const char *signature);
/* Space-separated signatures of every table uACPI knows about (for logs). */
void acpi_format_table_signatures(char *buf, size_t buf_size);

// MADT data accessors (valid after acpi_init)
uint32_t acpi_get_lapic_base(void);
uint32_t acpi_get_ioapic_base(void);
uint32_t acpi_get_ioapic_gsi_base(void);
/* Looks up an Interrupt Source Override for the given ISA IRQ. If found,
 * *gsi and *flags (MADT polarity/trigger bits) are set and true returned. */
bool acpi_get_irq_override(uint8_t irq, uint32_t *gsi, uint16_t *flags);
uint32_t acpi_get_cpu_count(void);
const uint32_t *acpi_get_cpu_apic_ids(void);

// Common tables (NULL if absent)
struct acpi_mcfg *acpi_get_mcfg(void);
/* uACPI's sanitized FADT: all register blocks converted to GAS form. */
struct acpi_fadt *acpi_get_fadt(void);

/* Logs FADT details and the sleep states the firmware advertises. Returns
 * true if a FADT exists. */
bool acpi_parse_fadt(void);

// Sleep and power control (need acpi_subsystem_init)
/* Set/clear the low-memory real-mode S3 wake vector in the FACS. */
bool acpi_set_waking_vector(uint32_t physical_address);
void acpi_clear_waking_vector(void);
/* The DSDT has a \_Sx package for this state. */
bool acpi_sleep_state_supported(uint8_t state);
bool acpi_s3_supported(void);
bool acpi_s4_supported(void);
/* Runs _PTS/_SST for S3. Call with APs parked, before interrupts go off. */
bool acpi_prepare_s3(void);
/* Writes SLP_TYP|SLP_EN. Called with interrupts disabled from the S3 entry
 * stub; returns true if the platform resumed without going through the wake
 * vector (treated as a wake), false if the transition failed. */
bool acpi_enter_s3(void);
/* Runs _WAK/_SST after S3, or after a failed/cancelled S3 attempt. */
void acpi_leave_s3(void);
/* Prepare and enter S4; returns false if the platform refused. */
bool acpi_enter_s4(void);
/* Enter S5 (soft-off); never returns. */
void acpi_poweroff(void);
/* Reset via the FADT reset register, then the 8042, then a triple fault;
 * never returns. */
void acpi_reboot(void);

#endif
