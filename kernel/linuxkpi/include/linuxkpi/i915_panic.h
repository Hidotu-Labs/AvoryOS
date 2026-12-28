#ifndef LINUXKPI_I915_PANIC_H
#define LINUXKPI_I915_PANIC_H

#include <linux/types.h>

struct drm_device;
struct drm_framebuffer;

enum kpi_panic_op {
  KPI_PANIC_CHECK, /* only look whether it can be shown, and how large */
  KPI_PANIC_SHOW,  /* the machine may go on: the driver can undo this */
  KPI_PANIC_HOLD,  /* repeat the last SHOW, over page flips made since */
  KPI_PANIC_FINAL, /* the machine is halted: also hide what lies on top */
};

/* linuxkpi/src/i915_panic.c; absent when the kernel is built without i915. */
void linuxkpi_i915_panic_save(struct drm_device *dev,
                              struct drm_framebuffer *fb) __attribute__((weak));
void linuxkpi_i915_panic_forget(struct drm_device *dev) __attribute__((weak));
bool linuxkpi_i915_panic_show(struct drm_device *dev, unsigned int *width,
                              unsigned int *height, enum kpi_panic_op op)
    __attribute__((weak));

#endif
