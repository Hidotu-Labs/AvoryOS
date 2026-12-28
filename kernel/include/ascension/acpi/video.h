#ifndef ACPI_VIDEO_H
#define ACPI_VIDEO_H

/* Brightness keys of ACPI video devices, ACPI 6.5 appendix B.
 *
 * Laptop firmware reports these keys as a Notify on the display output device
 * instead of a scancode. acpi_video_init() finds the graphics adapters, tells
 * the firmware that the OS changes the brightness itself, and turns each
 * Notify into a key press on the keyboard (event0). The brightness itself is
 * set by the GPU driver (linuxkpi/src/backlight.c); _BCM is never used. */

void acpi_video_init(void);

/* Firmware forgets the _DOS setting across S3. */
void acpi_video_resume(void);

#endif
