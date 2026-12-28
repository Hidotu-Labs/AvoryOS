#ifndef ACPI_HOTKEYS_H
#define ACPI_HOTKEYS_H

/* Keys that the firmware reports through ACPI instead of a scancode:
 *
 *  - control-method power and sleep buttons (PNP0C0C, PNP0C0E),
 *  - the fixed-hardware sleep button,
 *  - Lenovo IdeaPad / G-series Fn keys (the VPC2004 device).
 *
 * Each one becomes a key press on the keyboard (event0). Brightness keys are
 * in video.h, the fixed power button in acpi.c. The touchpad and the radios
 * are never switched here; only their keys are reported. */

void acpi_hotkeys_init(void);

#endif
