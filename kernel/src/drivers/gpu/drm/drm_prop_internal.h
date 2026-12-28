/* Shared by drm_prop.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_GPU_DRM_DRM_PROP_INTERNAL_H
#define SRC_DRIVERS_GPU_DRM_DRM_PROP_INTERNAL_H

#include "../../../console/klog.h"
#include "../../../fb/framebuffer.h"
#include "../../../fb/vblank.h"
#include "../../../apic/lapic_timer.h"
#include "../../../lib/string.h"
#include <ascension/mm/heap.h>
#include "drm.h"

extern drm_pageflip_fn_t g_ascent_drm_pageflip_fn;

/* ── Atomic commit engine ────────────────────────────────────────────────── */

extern struct drm_gem_object *ascentdrm_gem_find_by_handle(struct drm_device *dev,
                                                     uint32_t handle);
extern void ascentdrm_file_send_event(struct drm_file *file,
                                struct drm_event_vblank *ev,
                                struct vfs_node *node);

const struct drm_property_def *ascentdrm_prop_find_def(uint32_t prop_id);
int ascentdrm_obj_get_prop(struct drm_mode_object *obj, uint32_t prop_id,
                     uint64_t *out);
int ascentdrm_obj_set_prop(struct drm_mode_object *obj, uint32_t prop_id,
                     uint64_t value);
struct drm_prop_blob *ascentdrm_blob_find(struct drm_device *dev, uint32_t id);

#endif
