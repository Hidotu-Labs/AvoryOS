#include "drm_prop_internal.h"

static uint32_t drm_plane_type(struct drm_plane *plane) {
  uint64_t type = DRM_PLANE_TYPE_OVERLAY;
  ascentdrm_obj_get_prop(&plane->base, DRM_PROP_ID_TYPE, &type);
  return (uint32_t)type;
}

static struct drm_crtc *drm_find_crtc(struct drm_device *dev, uint32_t id) {
  struct drm_mode_object *obj;
  list_for_each_entry(obj, &dev->kms_objects, list) {
    if (obj->type == DRM_MODE_OBJECT_CRTC && obj->id == id)
      return (struct drm_crtc *)obj;
  }
  return NULL;
}

static struct drm_crtc *drm_find_crtc_for_plane(struct drm_device *dev,
                                                struct drm_plane *plane) {
  struct drm_mode_object *obj;
  list_for_each_entry(obj, &dev->kms_objects, list) {
    if (obj->type != DRM_MODE_OBJECT_CRTC)
      continue;
    struct drm_crtc *crtc = (struct drm_crtc *)obj;
    if (crtc->primary == plane || crtc->cursor == plane)
      return crtc;
  }
  return NULL;
}

static int drm_cursor_fb_validate(struct drm_framebuffer *fb) {
  if (!fb)
    return 0;
  if (!fb->gem_obj || !fb->gem_obj->virt_addr || fb->bpp != 32)
    return -22;
  if (fb->width == 0 || fb->height == 0 || fb->width > 64 || fb->height > 64)
    return -22;
  if (fb->pitch < fb->width * 4)
    return -22;
  if (fb->pixel_format != 0x34325241 && fb->pixel_format != 0x34325258)
    return -22;
  return 0;
}

static void drm_fill_atomic_vblank_event(struct drm_event_vblank *ev,
                                         uint32_t crtc_id) {
  uint32_t seq = vblank_sequence();
  uint32_t sec, usec;
  vblank_timestamp(seq, &sec, &usec);
  ev->tv_sec = sec;
  ev->tv_usec = usec;
  ev->sequence = seq;
  ev->crtc_id = crtc_id;
}

/*
 * Apply a single (object, property, value) triple.
 * Returns 0 on success, -1 on unknown object/property.
 */
/* A compositor may hand its cursor buffer (<= 64x64) to the primary plane
 * while it probes for or falls back from a hardware cursor, together with
 * the matching SRC_*, CRTC_* rectangle.  Presented as scanout, that tiny
 * buffer shrinks the display to cursor size, and an idle compositor never
 * repaints to undo it.  No real mode is that small, so such an update is
 * dropped whole: the primary plane keeps its current state. */
static bool drm_atomic_cursor_on_primary(struct drm_device *dev,
                                         struct drm_mode_object *mobj,
                                         const uint32_t *prop_ids,
                                         const uint64_t *prop_vals,
                                         uint32_t count) {
  if (mobj->type != DRM_MODE_OBJECT_PLANE ||
      drm_plane_type((struct drm_plane *)mobj) != DRM_PLANE_TYPE_PRIMARY)
    return false;
  for (uint32_t j = 0; j < count; j++) {
    if (prop_ids[j] != DRM_PROP_ID_FB_ID || !prop_vals[j])
      continue;
    struct drm_mode_object *fbobj;
    list_for_each_entry(fbobj, &dev->kms_objects, list) {
      if (fbobj->type == DRM_MODE_OBJECT_FB && fbobj->id == (uint32_t)prop_vals[j])
        return ((struct drm_framebuffer *)fbobj)->width <= 64 &&
               ((struct drm_framebuffer *)fbobj)->height <= 64;
    }
  }
  return false;
}

int ascentdrm_atomic_apply_prop(struct drm_device *dev,
                             struct drm_mode_object *obj, uint32_t prop_id,
                             uint64_t value) {
  /* Validate the property exists in our catalogue */
  if (!ascentdrm_prop_find_def(prop_id))
    return -38; /* ENOSYS */

  switch (obj->type) {
  case DRM_MODE_OBJECT_PLANE: {
    struct drm_plane *plane = (struct drm_plane *)obj;
    switch (prop_id) {
    case DRM_PROP_ID_FB_ID: {
      uint32_t plane_type = drm_plane_type(plane);
      struct drm_framebuffer *new_fb = NULL;
      if (value != 0) {
        struct drm_mode_object *fbobj;
        list_for_each_entry(fbobj, &dev->kms_objects, list) {
          if (fbobj->type == DRM_MODE_OBJECT_FB &&
              fbobj->id == (uint32_t)value &&
              !((struct drm_framebuffer *)fbobj)->destroying) {
            new_fb = (struct drm_framebuffer *)fbobj;
            break;
          }
        }
        if (!new_fb)
          return -2;
      }

      if (plane_type == DRM_PLANE_TYPE_CURSOR &&
          drm_cursor_fb_validate(new_fb) != 0) {
        klog_debug_puts("[DRM] atomic cursor: rejected invalid cursor FB\n");
        return -22;
      }

      /* A compositor may hand its cursor buffer (<= 64x64) to the primary
       * plane while it probes for or falls back from a hardware cursor.
       * Presented as scanout, that tiny buffer shrinks the display to
       * cursor size and the desktop never comes back until the next full
       * repaint, which an idle compositor does not issue. No real mode is
       * that small, so keep the existing primary buffer. */
      if (plane_type == DRM_PLANE_TYPE_PRIMARY && new_fb &&
          new_fb->width <= 64 && new_fb->height <= 64)
        break;

      plane->fb = new_fb;

      struct drm_crtc *owner = drm_find_crtc_for_plane(dev, plane);
      if (owner && owner->primary == plane)
        owner->fb = new_fb;

      if (new_fb) {
        if (plane->src_w == 0)
          plane->src_w = new_fb->width << 16;
        if (plane->src_h == 0)
          plane->src_h = new_fb->height << 16;
        if (plane->crtc_w == 0)
          plane->crtc_w = new_fb->width;
        if (plane->crtc_h == 0)
          plane->crtc_h = new_fb->height;
      }

      if (plane_type == DRM_PLANE_TYPE_CURSOR) {
#if DRM_DEBUG_LOGGING
        klog_debug_puts("[DRM] atomic cursor: FB_ID=");
        klog_debug_uint64((uint32_t)value);
        klog_debug_puts(" size=");
        klog_debug_uint64(new_fb ? new_fb->width : 0);
        klog_debug_puts("x");
        klog_debug_uint64(new_fb ? new_fb->height : 0);
        klog_debug_puts(" fmt=0x");
        klog_debug_hex32(new_fb ? new_fb->pixel_format : 0);
        klog_debug_puts("\n");
#endif
      }
      break;
    }
    case DRM_PROP_ID_CRTC_ID: {
      uint32_t plane_type = drm_plane_type(plane);
      if (value == 0) {
        plane->fb = NULL;
        struct drm_crtc *owner = drm_find_crtc_for_plane(dev, plane);
        if (owner && owner->primary == plane)
          owner->fb = NULL;
      } else {
        struct drm_crtc *crtc = drm_find_crtc(dev, (uint32_t)value);
        if (!crtc)
          return -2;
        if (plane_type == DRM_PLANE_TYPE_CURSOR)
          crtc->cursor = plane;
        else if (plane_type == DRM_PLANE_TYPE_PRIMARY) {
          crtc->primary = plane;
          if (plane->fb)
            crtc->fb = plane->fb;
        }
      }
      if (plane_type == DRM_PLANE_TYPE_CURSOR) {
#if DRM_DEBUG_LOGGING
        klog_debug_puts("[DRM] atomic cursor: CRTC_ID=");
        klog_debug_uint64((uint32_t)value);
        klog_debug_puts("\n");
#endif
      }
      break;
    }

    case DRM_PROP_ID_SRC_X:
      plane->src_x = (uint32_t)value;
      break;
    case DRM_PROP_ID_SRC_Y:
      plane->src_y = (uint32_t)value;
      break;
    case DRM_PROP_ID_SRC_W:
      plane->src_w = (uint32_t)value;
      break;
    case DRM_PROP_ID_SRC_H:
      plane->src_h = (uint32_t)value;
      break;

    case DRM_PROP_ID_CRTC_X:
      plane->crtc_x = (int32_t)value;
      break;
    case DRM_PROP_ID_CRTC_Y:
      plane->crtc_y = (int32_t)value;
      break;
    case DRM_PROP_ID_CRTC_W:
      plane->crtc_w = (uint32_t)value;
      break;
    case DRM_PROP_ID_CRTC_H:
      plane->crtc_h = (uint32_t)value;
      break;
    case DRM_PROP_ID_HOTSPOT_X:
      plane->hotspot_x = (int32_t)value;
      break;
    case DRM_PROP_ID_HOTSPOT_Y:
      plane->hotspot_y = (int32_t)value;
      break;
    case DRM_PROP_ID_FB_DAMAGE_CLIPS:
      /* The blob payload is consumed by drm_ioctl_atomic below. */
      break;
    default:
      return -1;
    }
    break;
  }
  case DRM_MODE_OBJECT_CRTC: {
    switch (prop_id) {
    case DRM_PROP_ID_ACTIVE:
      break;
    case DRM_PROP_ID_MODE_ID: {
      struct drm_prop_blob *blob = value ? ascentdrm_blob_find(dev, (uint32_t)value) : NULL;
      if (value && (value > UINT32_MAX || !blob ||
                    blob->length != sizeof(struct drm_mode_modeinfo)))
        return -22;
      struct drm_crtc *crtc = (struct drm_crtc *)obj;
      ascentdrm_crtc_set_mode(crtc, blob ? blob->data : NULL);
      crtc->x = crtc->y = 0;
      break;
    }
    default:
      return -1;
    }
    break;
  }
  case DRM_MODE_OBJECT_CONNECTOR: {
    switch (prop_id) {
    case DRM_PROP_ID_DPMS:
    case DRM_PROP_ID_CONNECTOR_ID:
      break;
    case DRM_PROP_ID_CRTC_ID: {
      /*
       * wlroots sets CRTC_ID on the connector during atomic modeset.
       * Link this connector to the specified CRTC so the KMS pipeline
       * is complete: connector → encoder → CRTC.
       */
      struct drm_connector *conn = (struct drm_connector *)obj;
      if (value == 0) {
        /* Disconnect: detach encoder from any CRTC */
        (void)conn;
      } else {
        /* Find the CRTC and make sure the encoder points to it */
        struct drm_mode_object *cobj;
        list_for_each_entry(cobj, &dev->kms_objects, list) {
          if (cobj->type == DRM_MODE_OBJECT_CRTC &&
              cobj->id == (uint32_t)value) {
            /* The encoder already has possible_crtcs=0x1 covering
             * this CRTC — nothing structural to change, just
             * persist the value so GETCONNECTOR reflects it. */
            break;
          }
        }
      }
      break;
    }
    default:
      return -38; /* ENOSYS */
    }
    break;
  }
  default:
    return -38; /* ENOSYS */
  }

  /* Persist the value in the object's property table */
  ascentdrm_obj_set_prop(obj, prop_id, value);
  if (obj->type == DRM_MODE_OBJECT_CRTC &&
      (prop_id == DRM_PROP_ID_MODE_ID || prop_id == DRM_PROP_ID_ACTIVE)) {
    uint64_t active = 0, mode_id = 0;
    ascentdrm_obj_get_prop(obj, DRM_PROP_ID_ACTIVE, &active);
    ascentdrm_obj_get_prop(obj, DRM_PROP_ID_MODE_ID, &mode_id);
    struct drm_crtc *crtc = (struct drm_crtc *)obj;
    crtc->mode_set = true;
    crtc->mode_valid = active != 0 && mode_id != 0;
    if (crtc->mode_valid)
      vblank_set_refresh_hz(crtc->mode.vrefresh);
  }
  return 0;
}

int ascentdrm_ioctl_obj_setproperty(struct drm_device *dev, uint64_t arg) {
  struct {
    uint64_t value;
    uint32_t prop_id;
    uint32_t obj_id;
    uint32_t obj_type;
  } *req = (void *)arg;

#if DRM_DEBUG_LOGGING
  klog_debug_puts("[DRM] OBJ_SETPROPERTY obj=");
  klog_debug_uint64(req->obj_id);
  klog_debug_puts(" type=0x");
  klog_debug_hex32(req->obj_type);
  klog_debug_puts(" prop=");
  klog_debug_uint64(req->prop_id);
  klog_debug_puts(" val=");
  klog_debug_uint64(req->value);
  klog_debug_puts("\n");
#endif

  spinlock_acquire(&dev->lock);
  struct drm_mode_object *mobj = NULL;
  struct drm_mode_object *iter;
  list_for_each_entry(iter, &dev->kms_objects, list) {
    if (iter->id == req->obj_id &&
        (req->obj_type == 0 || req->obj_type == iter->type)) {
      mobj = iter;
      break;
    }
  }
  if (!mobj) {
    spinlock_release(&dev->lock);
    return -2;
  }

  int ret = ascentdrm_atomic_apply_prop(dev, mobj, req->prop_id, req->value);
  spinlock_release(&dev->lock);
  return ret;
}

int ascentdrm_ioctl_atomic(struct vfs_node *node, struct drm_file *file,
                     struct drm_device *dev, uint64_t arg) {
  struct drm_mode_atomic *req = (struct drm_mode_atomic *)arg;

  if (!req->count_objs)
    return 0;

  uint32_t *obj_ids = (uint32_t *)req->objs_ptr;
  uint32_t *prop_cnts = (uint32_t *)req->count_props_ptr;
  uint32_t *prop_ids = (uint32_t *)req->props_ptr;
  uint64_t *prop_vals = (uint64_t *)req->prop_values_ptr;

  if (!obj_ids || !prop_cnts || !prop_ids || !prop_vals)
    return -14; /* EFAULT */

  int test_only = (req->flags & DRM_MODE_ATOMIC_TEST_ONLY) != 0;
  int nonblock = (req->flags & DRM_MODE_ATOMIC_NONBLOCK) != 0;
  (void)nonblock;

  spinlock_acquire(&dev->lock);

  if (!test_only)
    dev->pending_damage_valid = 0;

  uint32_t event_crtc_id = 0;
  uint32_t prop_offset = 0;
  for (uint32_t i = 0; i < req->count_objs; i++) {
    uint32_t obj_id = obj_ids[i];
    uint32_t num_props = prop_cnts[i];

    /* Find the object */
    struct drm_mode_object *mobj = NULL;
    struct drm_mode_object *iter;
    list_for_each_entry(iter, &dev->kms_objects, list) {
      if (iter->id == obj_id) {
        mobj = iter;
        break;
      }
    }
    if (!mobj) {
      spinlock_release(&dev->lock);
      klog_debug_puts("[DRM] atomic: unknown object id=");
      klog_debug_uint64(obj_id);
      klog_debug_puts("\n");
      return -1;
    }

    if (!test_only &&
        drm_atomic_cursor_on_primary(dev, mobj, prop_ids + prop_offset,
                                     prop_vals + prop_offset, num_props)) {
      prop_offset += num_props;
      continue;
    }

    for (uint32_t j = 0; j < num_props; j++) {
      uint32_t pid = prop_ids[prop_offset + j];
      uint64_t val = prop_vals[prop_offset + j];

#if DRM_DEBUG_LOGGING
      klog_debug_puts("[DRM] atomic: obj=");
      klog_debug_uint64(obj_id);
      klog_debug_puts(" prop=");
      klog_debug_uint64(pid);
      klog_debug_puts(" val=");
      klog_debug_uint64(val);
      klog_debug_puts("\n");
#endif

      if (mobj->type == DRM_MODE_OBJECT_CRTC)
        event_crtc_id = obj_id;
      if (pid == DRM_PROP_ID_CRTC_ID && val != 0)
        event_crtc_id = (uint32_t)val;

      if (mobj->type == DRM_MODE_OBJECT_CRTC &&
          pid == DRM_PROP_ID_MODE_ID && val != 0) {
        struct drm_prop_blob *blob = ascentdrm_blob_find(dev, (uint32_t)val);
        if (val > UINT32_MAX || !blob ||
            blob->length != sizeof(struct drm_mode_modeinfo)) {
          spinlock_release(&dev->lock);
          return -22;
        }
      }

      if (!test_only) {
        if (mobj->type == DRM_MODE_OBJECT_PLANE &&
            pid == DRM_PROP_ID_FB_DAMAGE_CLIPS && val != 0) {
          struct drm_prop_blob *blob = ascentdrm_blob_find(dev, (uint32_t)val);
          if (blob && blob->length >= sizeof(struct drm_mode_rect) &&
              blob->length % sizeof(struct drm_mode_rect) == 0) {
            const struct drm_mode_rect *rects = blob->data;
            uint32_t count = blob->length / sizeof(*rects);
            int32_t x1 = INT32_MAX, y1 = INT32_MAX;
            int32_t x2 = 0, y2 = 0;

            for (uint32_t r = 0; r < count; r++) {
              if (rects[r].x2 <= rects[r].x1 ||
                  rects[r].y2 <= rects[r].y1)
                continue;
              int32_t rx1 = rects[r].x1 < 0 ? 0 : rects[r].x1;
              int32_t ry1 = rects[r].y1 < 0 ? 0 : rects[r].y1;
              int32_t rx2 = rects[r].x2 > UINT16_MAX
                                ? UINT16_MAX : rects[r].x2;
              int32_t ry2 = rects[r].y2 > UINT16_MAX
                                ? UINT16_MAX : rects[r].y2;
              if (rx2 <= rx1 || ry2 <= ry1)
                continue;
              if (rx1 < x1) x1 = rx1;
              if (ry1 < y1) y1 = ry1;
              if (rx2 > x2) x2 = rx2;
              if (ry2 > y2) y2 = ry2;
            }

            if (x1 < x2 && y1 < y2) {
              dev->pending_damage.x1 = (uint16_t)x1;
              dev->pending_damage.y1 = (uint16_t)y1;
              dev->pending_damage.x2 = (uint16_t)x2;
              dev->pending_damage.y2 = (uint16_t)y2;
              dev->pending_damage_valid = 1;
            }
          }
        }
        if (ascentdrm_atomic_apply_prop(dev, mobj, pid, val) != 0) {
          klog_debug_puts("[DRM] atomic: unknown prop_id=");
          klog_debug_uint64(pid);
          klog_debug_puts(" on obj=");
          klog_debug_uint64(obj_id);
          klog_debug_puts(" (ignored)\n");
          /* Non-fatal: skip unknown props for forward compat */
        }
      }
    }
    prop_offset += num_props;
  }

  /* Fire a page-flip complete event to the calling client's queue */
  if (!test_only && (req->flags & DRM_MODE_PAGE_FLIP_EVENT)) {
    if (g_ascent_drm_pageflip_fn) {
      g_ascent_drm_pageflip_fn(file, node, event_crtc_id, 0, req->user_data);
      spinlock_release(&dev->lock);
      goto done;
    }
    spinlock_release(&dev->lock);
    /* Pace to the next vblank like the legacy flip path: instant delivery
     * lets compositors present uncapped. An interrupted wait still sends
     * the event; the commit happened, so failing would lie. */
    if (!(req->flags & DRM_MODE_PAGE_FLIP_ASYNC))
      vblank_wait_next();
    struct drm_event_vblank ev = {0};
    ev.base.type = DRM_EVENT_FLIP_COMPLETE;
    ev.base.length = sizeof(struct drm_event_vblank);
    ev.user_data = req->user_data;
    drm_fill_atomic_vblank_event(&ev, event_crtc_id);
    ascentdrm_file_send_event(file, &ev, node);
    goto done;
  }

  spinlock_release(&dev->lock);
done:
#if DRM_DEBUG_LOGGING
  klog_debug_puts("[DRM] atomic commit: ");
  klog_debug_uint64(req->count_objs);
  klog_debug_puts(" objects, flags=0x");
  klog_debug_hex32(req->flags);
  klog_debug_puts(test_only ? " (TEST_ONLY)\n" : "\n");
#endif

  return 0;
}
