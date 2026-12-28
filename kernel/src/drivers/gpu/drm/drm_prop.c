#include "drm_prop_internal.h"

/* ── Global property catalogue ──────────────────────────────────────────── */

static const struct drm_property_def drm_prop_catalogue[] = {
    /* Plane properties */
    {DRM_PROP_ID_CRTC_ID, DRM_PROP_TYPE_OBJECT | DRM_PROP_FLAG_ATOMIC, "CRTC_ID", 0, UINT32_MAX},
    {DRM_PROP_ID_FB_ID, DRM_PROP_TYPE_OBJECT | DRM_PROP_FLAG_ATOMIC, "FB_ID", 0, UINT32_MAX},
    {DRM_PROP_ID_SRC_X, DRM_PROP_TYPE_RANGE | DRM_PROP_FLAG_ATOMIC, "SRC_X", 0, UINT32_MAX},
    {DRM_PROP_ID_SRC_Y, DRM_PROP_TYPE_RANGE | DRM_PROP_FLAG_ATOMIC, "SRC_Y", 0, UINT32_MAX},
    {DRM_PROP_ID_SRC_W, DRM_PROP_TYPE_RANGE | DRM_PROP_FLAG_ATOMIC, "SRC_W", 0, UINT32_MAX},
    {DRM_PROP_ID_SRC_H, DRM_PROP_TYPE_RANGE | DRM_PROP_FLAG_ATOMIC, "SRC_H", 0, UINT32_MAX},
    {DRM_PROP_ID_CRTC_X, DRM_PROP_TYPE_SIGNED_RANGE | DRM_PROP_FLAG_ATOMIC, "CRTC_X", (uint64_t)INT32_MIN, INT32_MAX},
    {DRM_PROP_ID_CRTC_Y, DRM_PROP_TYPE_SIGNED_RANGE | DRM_PROP_FLAG_ATOMIC, "CRTC_Y", (uint64_t)INT32_MIN, INT32_MAX},
    {DRM_PROP_ID_CRTC_W, DRM_PROP_TYPE_RANGE | DRM_PROP_FLAG_ATOMIC, "CRTC_W", 0, UINT32_MAX},
    {DRM_PROP_ID_CRTC_H, DRM_PROP_TYPE_RANGE | DRM_PROP_FLAG_ATOMIC, "CRTC_H", 0, UINT32_MAX},
    {DRM_PROP_ID_HOTSPOT_X, DRM_PROP_TYPE_SIGNED_RANGE | DRM_PROP_FLAG_ATOMIC, "HOTSPOT_X", 0, INT32_MAX},
    {DRM_PROP_ID_HOTSPOT_Y, DRM_PROP_TYPE_SIGNED_RANGE | DRM_PROP_FLAG_ATOMIC, "HOTSPOT_Y", 0, INT32_MAX},
    {DRM_PROP_ID_FB_DAMAGE_CLIPS, DRM_PROP_TYPE_BLOB | DRM_PROP_FLAG_ATOMIC,
     "FB_DAMAGE_CLIPS", 0, UINT32_MAX},
    /* CRTC properties */
    {DRM_PROP_ID_ACTIVE, DRM_PROP_TYPE_RANGE | DRM_PROP_FLAG_ATOMIC, "ACTIVE", 0, 1},
    {DRM_PROP_ID_MODE_ID, DRM_PROP_FLAG_ATOMIC | DRM_PROP_TYPE_BLOB, "MODE_ID",
     0, UINT32_MAX},
    /* Connector properties */
    {DRM_PROP_ID_DPMS, DRM_PROP_TYPE_ENUM, "DPMS", 0, 3},
    {DRM_PROP_ID_CONNECTOR_ID, DRM_PROP_TYPE_OBJECT | DRM_PROP_FLAG_ATOMIC | DRM_PROP_FLAG_IMMUTABLE,
     "CONNECTOR_ID", 0, UINT32_MAX},
    /* Plane type property */
    {DRM_PROP_ID_TYPE, DRM_PROP_TYPE_ENUM | DRM_PROP_FLAG_IMMUTABLE, "type", 0,
     2},
    /* Note: DRM_PROP_ID_CRTC_ID is shared between planes and connectors —
     * the same catalogue entry covers both (name "CRTC_ID", atomic flag). */
};

#define PROP_CATALOGUE_SIZE                                                    \
  (sizeof(drm_prop_catalogue) / sizeof(drm_prop_catalogue[0]))

const struct drm_property_def *ascentdrm_prop_find_def(uint32_t prop_id) {
  for (size_t i = 0; i < PROP_CATALOGUE_SIZE; i++) {
    if (drm_prop_catalogue[i].id == prop_id)
      return &drm_prop_catalogue[i];
  }
  return NULL;
}

/* ── Object property helpers ─────────────────────────────────────────────── */

/* Attach a property with its default value to a mode object */
void ascentdrm_obj_add_prop(struct drm_mode_object *obj, uint32_t prop_id,
                      uint64_t default_val) {
  if (obj->prop_count >= DRM_MAX_OBJ_PROPS)
    return;
  obj->props[obj->prop_count].prop_id = prop_id;
  obj->props[obj->prop_count].value = default_val;
  obj->prop_count++;
}

/* Get a property value from an object; returns -1 if not found */
int ascentdrm_obj_get_prop(struct drm_mode_object *obj, uint32_t prop_id,
                     uint64_t *out) {
  for (uint32_t i = 0; i < obj->prop_count; i++) {
    if (obj->props[i].prop_id == prop_id) {
      *out = obj->props[i].value;
      return 0;
    }
  }
  return -1;
}

/* Set a property value on an object; returns -1 if not found */
int ascentdrm_obj_set_prop(struct drm_mode_object *obj, uint32_t prop_id,
                     uint64_t value) {
  for (uint32_t i = 0; i < obj->prop_count; i++) {
    if (obj->props[i].prop_id == prop_id) {
      obj->props[i].value = value;
      return 0;
    }
  }
  return -1;
}

/* ── Blob management ─────────────────────────────────────────────────────── */

struct drm_prop_blob *ascentdrm_blob_create(struct drm_device *dev, const void *data,
                                      uint32_t length) {
  struct drm_prop_blob *blob = kmalloc(sizeof(struct drm_prop_blob));
  if (!blob)
    return NULL;

  blob->data = kmalloc(length);
  if (!blob->data) {
    kfree(blob);
    return NULL;
  }

  memcpy(blob->data, data, length);
  blob->length = length;

  spinlock_acquire(&dev->lock);
  blob->id = dev->next_blob_id++;
  list_add_tail(&blob->list, &dev->blob_objects);
  spinlock_release(&dev->lock);

  return blob;
}

struct drm_prop_blob *ascentdrm_blob_find(struct drm_device *dev, uint32_t id) {
  struct drm_prop_blob *b;
  list_for_each_entry(b, &dev->blob_objects, list) {
    if (b->id == id)
      return b;
  }
  return NULL;
}

void ascentdrm_blob_destroy(struct drm_device *dev, uint32_t id) {
  spinlock_acquire(&dev->lock);
  struct drm_prop_blob *b;
  list_for_each_entry(b, &dev->blob_objects, list) {
    if (b->id == id) {
      list_del(&b->list);
      spinlock_release(&dev->lock);
      kfree(b->data);
      kfree(b);
      return;
    }
  }
  spinlock_release(&dev->lock);
}

/* ── DRM_IOCTL_MODE_OBJ_GETPROPERTIES ───────────────────────────────────── */

int ascentdrm_ioctl_obj_getprops(struct drm_device *dev, uint64_t arg) {
  struct drm_mode_obj_get_properties *req =
      (struct drm_mode_obj_get_properties *)arg;

  klog_debug_puts("[DRM] OBJ_GETPROPS obj=");
  klog_debug_uint64(req->obj_id);
  klog_debug_puts(" type_in=0x");
  klog_debug_hex32(req->obj_type);
  klog_debug_puts(" count_in=");
  klog_debug_uint64(req->count_props);
  klog_debug_puts(" props_ptr=0x");
  klog_debug_hex64(req->props_ptr);
  klog_debug_puts(" vals_ptr=0x");
  klog_debug_hex64(req->prop_values_ptr);
  klog_debug_puts("\n");

  spinlock_acquire(&dev->lock);
  struct drm_mode_object *mobj = NULL;
  struct drm_mode_object *iter;
  list_for_each_entry(iter, &dev->kms_objects, list) {
    if (iter->id == req->obj_id &&
        !(iter->type == DRM_MODE_OBJECT_FB &&
          ((struct drm_framebuffer *)iter)->destroying)) {
      mobj = iter;
      break;
    }
  }
  if (!mobj) {
    klog_debug_puts("[DRM] OBJ_GETPROPS missing obj=");
    klog_debug_uint64(req->obj_id);
    klog_debug_puts("\n");
    spinlock_release(&dev->lock);
    return -2;
  } /* ENOENT */

  uint32_t count = mobj->prop_count;
  if (req->props_ptr && req->count_props >= count) {
    uint32_t *prop_ids = (uint32_t *)req->props_ptr;
    uint64_t *prop_vals = (uint64_t *)req->prop_values_ptr;
    for (uint32_t i = 0; i < count; i++) {
      prop_ids[i] = mobj->props[i].prop_id;
      prop_vals[i] = mobj->props[i].value;
    }
  }
  req->count_props = count;
  klog_debug_puts("[DRM] OBJ_GETPROPS out obj=");
  klog_debug_uint64(req->obj_id);
  klog_debug_puts(" type=0x");
  klog_debug_hex32(mobj->type);
  klog_debug_puts(" count=");
  klog_debug_uint64(count);
  klog_debug_puts("\n");
  spinlock_release(&dev->lock);
  return 0;
}

/* ── DRM_IOCTL_MODE_GETPROPERTY ─────────────────────────────────────────── */

int ascentdrm_ioctl_getproperty(struct drm_device *dev, uint64_t arg) {
  (void)dev;
  struct {
    uint64_t values_ptr;
    uint64_t enum_blob_ptr;
    uint32_t prop_id;
    uint32_t flags;
    char name[32];
    uint32_t count_values;
    uint32_t count_enum_blobs;
  } *p = (void *)arg;

  klog_debug_puts("[DRM] GETPROPERTY id=");
  klog_debug_uint64(p->prop_id);
  klog_debug_puts(" values_ptr=0x");
  klog_debug_hex64(p->values_ptr);
  klog_debug_puts(" enum_ptr=0x");
  klog_debug_hex64(p->enum_blob_ptr);
  klog_debug_puts(" count_values_in=");
  klog_debug_uint64(p->count_values);
  klog_debug_puts(" count_enum_in=");
  klog_debug_uint64(p->count_enum_blobs);
  klog_debug_puts("\n");

  const struct drm_property_def *def = ascentdrm_prop_find_def(p->prop_id);
  if (!def) {
    /* Unknown property — return a harmless stub so userland doesn't crash */
    p->flags = 0;
    p->count_values = 0;
    p->count_enum_blobs = 0;
    strncpy(p->name, "Unknown", 32);
    klog_debug_puts("[DRM] GETPROPERTY unknown id=");
    klog_debug_uint64(p->prop_id);
    klog_debug_puts("\n");
    return 0;
  }

  p->flags = def->flags;
  p->count_enum_blobs = 0;
  strncpy(p->name, def->name, 32);

  /* For RANGE properties expose [min, max] */
  if ((def->flags & DRM_PROP_TYPE_RANGE) ||
      ((def->flags & DRM_PROP_EXTENDED_TYPE_MASK) ==
       DRM_PROP_TYPE_SIGNED_RANGE)) {
    p->count_values = 2;
    if (p->values_ptr) {
      uint64_t *vals = (uint64_t *)p->values_ptr;
      vals[0] = def->min_val;
      vals[1] = def->max_val;
    }
  } else if (def->flags & DRM_PROP_TYPE_ENUM) {
    /* Special-case enum labels that compositors expect. */
    if (def->id == DRM_PROP_ID_TYPE || def->id == DRM_PROP_ID_DPMS) {
      p->count_enum_blobs = (def->id == DRM_PROP_ID_TYPE) ? 3 : 4;
      if (p->enum_blob_ptr) {
        struct {
          uint64_t value;
          char name[32];
        } *enums = (void *)p->enum_blob_ptr;
        if (def->id == DRM_PROP_ID_TYPE) {
          enums[0].value = 0;
          strcpy(enums[0].name, "Overlay");
          enums[1].value = 1;
          strcpy(enums[1].name, "Primary");
          enums[2].value = 2;
          strcpy(enums[2].name, "Cursor");
        } else {
          enums[0].value = 0;
          strcpy(enums[0].name, "On");
          enums[1].value = 1;
          strcpy(enums[1].name, "Standby");
          enums[2].value = 2;
          strcpy(enums[2].name, "Suspend");
          enums[3].value = 3;
          strcpy(enums[3].name, "Off");
        }
      }
    } else {
      p->count_enum_blobs = 0;
    }
    p->count_values = 0;
  } else {
    p->count_values = 0;
  }
  klog_debug_puts("[DRM] GETPROPERTY out id=");
  klog_debug_uint64(p->prop_id);
  klog_debug_puts(" name=");
  klog_debug_puts(p->name);
  klog_debug_puts(" flags=0x");
  klog_debug_hex32(p->flags);
  klog_debug_puts(" values=");
  klog_debug_uint64(p->count_values);
  klog_debug_puts(" enums=");
  klog_debug_uint64(p->count_enum_blobs);
  klog_debug_puts("\n");
  return 0;
}
