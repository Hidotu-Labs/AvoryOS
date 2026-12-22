#ifndef LINUXKPI_INTEL_DISPLAY_PLATFORM_H
#define LINUXKPI_INTEL_DISPLAY_PLATFORM_H

#include <linux/types.h>

struct pci_dev;
struct resource;

#define I915_IVB_MOBILE_GT2 0x0166
#define I915_KBL_DESKTOP_GT2 0x5912

bool linuxkpi_i915_decode_stolen(u16 device, u16 gmch, u32 bsm,
                                struct resource *range);
bool linuxkpi_i915_decode_stolen64(u16 device, u16 gmch, u64 bsm,
                                  struct resource *range);
int linuxkpi_i915_read_stolen(struct pci_dev *pdev, struct resource *range);
/* Publish a validated stolen range as intel_graphics_stolen_res, the
 * contract upstream x86 arch code fulfils from e820 early quirks. Only
 * call with a range linuxkpi_i915_read_stolen() verified. */
void linuxkpi_i915_publish_stolen(const struct resource *range);
/* Stop the native GOP console from writing the firmware framebuffer.
 * Call immediately before an imported driver resets the GPU and modesets
 * the pipe that is currently scanning out that framebuffer; the imported
 * aperture-removal helpers are inert in this tree. Serial logging is
 * unaffected. */
void linuxkpi_firmware_fb_quiesce(void);
/* Read the VBT from the ACPI OpRegion (ASLS config dword), mirroring
 * upstream intel_opregion_get_vbt(). This tree is built without
 * CONFIG_ACPI, so the upstream OpRegion accessors are header stubs
 * returning NULL and integrated GPUs lose their VBT (LVDS presence is
 * still assumed, but child-device DDC pin, panel fixed mode and
 * backlight PWM parameters all fall back to defaults). Delivered to the
 * unmodified driver through the shim firmware loader's sentinel name
 * (see linuxkpi/src/firmware.c); returns a kmalloc copy, or NULL when
 * no valid VBT is present. */
const void *linuxkpi_i915_opregion_vbt(struct pci_dev *pdev, size_t *size);

#endif
