#ifndef ACPI_LID_H
#define ACPI_LID_H

/* ACPI control-method lid switch (PNP0C0D), ACPI 6.5 section 9.4.
 *
 * acpi_lid_init() finds the lid, installs its Notify handler and starts
 * "klid", the only thread that evaluates _LID. acpi_lid_publish() then adds
 * the "Lid Switch" input device, once evdev and /sys exist. Machines without
 * a lid get neither the thread nor the device. */

void acpi_lid_init(void);
void acpi_lid_publish(void);

#endif
