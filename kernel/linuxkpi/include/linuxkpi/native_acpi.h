#ifndef LINUXKPI_NATIVE_ACPI_H
#define LINUXKPI_NATIVE_ACPI_H

/* Native ACPI bridge for LinuxKPI implementation files.
 *
 * The native layer (kernel/src/acpi, backed by uACPI) owns the firmware
 * tables; these entry points hide its structures so linuxkpi/src/acpi.c can
 * stay a Linux-API translation unit.  Only builtin types are used. */

/* Returns the table header pointer for `signature` (4 chars) or NULL. uACPI
 * hands out tables with a bad checksum too (it logs a warning). */
void *linuxkpi_acpi_find_table(const char *signature);

/* Formats space-separated 4-char signatures of every known ACPI table. */
void linuxkpi_acpi_format_table_signatures(char *buf, unsigned int buf_size);

/* `length` field of a returned table header (0 when NULL). */
unsigned int linuxkpi_acpi_table_length(const void *header);

/* Constant SystemMemory OperationRegions declared in the DSDT and SSDTs with
 * a length in [min_len, max_len]. Fills base/len, returns the count. */
unsigned linuxkpi_acpi_find_sysmem_regions(unsigned long long min_len,
                                           unsigned long long max_len,
                                           unsigned long long *base,
                                           unsigned long long *len,
                                           unsigned max);

#endif /* LINUXKPI_NATIVE_ACPI_H */
