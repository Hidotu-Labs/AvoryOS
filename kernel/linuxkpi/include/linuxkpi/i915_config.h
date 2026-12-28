#ifndef LINUXKPI_I915_CONFIG_H
#define LINUXKPI_I915_CONFIG_H

/* Defaults from the pinned i915 Kconfig and Kconfig.profile. Apply these
 * only to i915 objects so other drivers retain their LinuxKPI config. */
#define CONFIG_DRM_I915 1
#define CONFIG_DRM_I915_FORCE_PROBE ""
#define CONFIG_DRM_I915_FENCE_TIMEOUT 10000
#define CONFIG_DRM_I915_HEARTBEAT_INTERVAL 2500
#define CONFIG_DRM_I915_MAX_REQUEST_BUSYWAIT 8000
#define CONFIG_DRM_I915_PREEMPT_TIMEOUT 640
#define CONFIG_DRM_I915_PREEMPT_TIMEOUT_COMPUTE 7500
#define CONFIG_DRM_I915_REQUEST_TIMEOUT 20000
#define CONFIG_DRM_I915_STOP_TIMEOUT 100
#define CONFIG_DRM_I915_TIMESLICE_DURATION 1
#define CONFIG_DRM_I915_USERFAULT_AUTOSUSPEND 250

/* Compiles in intel_backlight registration (linuxkpi/src/backlight.c). */
#define CONFIG_BACKLIGHT_CLASS_DEVICE 1

#endif
