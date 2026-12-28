#include "drm_internal.h"

/* ── Per-client open / close ─────────────────────────────────────────────── */

int drm_ioctl_version(uint64_t arg, bool compat_version) {
  klog_debug_puts("[DRM] VERSION ioctl\n");
  struct { int32_t major, minor, patch; uint32_t name_len, name, date_len, date, desc_len, desc; } narrow;
  struct drm_version staged;
  struct drm_version *v = (struct drm_version *)arg;
  if (compat_version) {
    if (copy_from_user(&narrow, (void *)arg, sizeof(narrow))) return -14;
    staged = (struct drm_version){ .name_len=narrow.name_len, .name=(void *)(uintptr_t)narrow.name,
      .date_len=narrow.date_len, .date=(void *)(uintptr_t)narrow.date,
      .desc_len=narrow.desc_len, .desc=(void *)(uintptr_t)narrow.desc };
    v = &staged;
  }
  static const char ascent_name[] = "ascentdrm";
  const char *name = virtio_gpu_virgl_enabled() ? "virtio_gpu" : ascent_name;
  static const char date[] = "20260706";
  static const char desc[] = "AscentOS DRM/KMS";
  size_t name_len = v->name_len;
  size_t date_len = v->date_len;
  size_t desc_len = v->desc_len;

  v->version_major = virtio_gpu_virgl_enabled() ? 0 : 1;
  v->version_minor = virtio_gpu_virgl_enabled() ? 1 : 0;
  v->version_patchlevel = 0;

  if (v->name && name_len > 0) {
    size_t copy = (strlen(name) < name_len) ? strlen(name) : name_len;
    memcpy(v->name, name, copy);
    if (copy < name_len)
      v->name[copy] = '\0';
  }
  if (v->date && date_len > 0) {
    size_t copy = (sizeof(date) - 1 < date_len) ? sizeof(date) - 1 : date_len;
    memcpy(v->date, date, copy);
    if (copy < date_len)
      v->date[copy] = '\0';
  }
  if (v->desc && desc_len > 0) {
    size_t copy = (sizeof(desc) - 1 < desc_len) ? sizeof(desc) - 1 : desc_len;
    memcpy(v->desc, desc, copy);
    if (copy < desc_len)
      v->desc[copy] = '\0';
  }

  v->name_len = strlen(name);
  v->date_len = sizeof(date) - 1;
  v->desc_len = sizeof(desc) - 1;
  if (compat_version) {
    narrow.major=v->version_major; narrow.minor=v->version_minor; narrow.patch=v->version_patchlevel;
    narrow.name_len=v->name_len; narrow.date_len=v->date_len; narrow.desc_len=v->desc_len;
    if (copy_to_user((void *)arg, &narrow, sizeof(narrow))) return -14;
  }
  return 0;
}

int drm_ioctl_get_unique(uint64_t arg, bool compat_unique) {
  klog_debug_puts("[DRM] GET_UNIQUE ioctl\n");
  struct { uint32_t length, pointer; } narrow;
  struct drm_unique staged;
  struct drm_unique *u = (struct drm_unique *)arg;
  if (compat_unique) {
    if (copy_from_user(&narrow, (void *)arg, sizeof(narrow))) return -14;
    staged = (struct drm_unique){ .unique_len=narrow.length, .unique=(void *)(uintptr_t)narrow.pointer };
    u = &staged;
  }
  char busid[32];
  const struct pci_device *pci = virtio_gpu_pci_device();
  if (pci)
    snprintf(busid, sizeof(busid), "pci:0000:%02x:%02x.%u",
             pci->bus, pci->slot, pci->func);
  else
    strcpy(busid, "platform:ascentdrm:0");
  size_t busid_len = strlen(busid);
  size_t unique_len = u->unique_len;

  if (u->unique && unique_len > 0) {
    size_t copy =
        (busid_len < unique_len) ? busid_len : unique_len;
    memcpy(u->unique, busid, copy);
    if (copy < unique_len)
      u->unique[copy] = '\0';
  }

  u->unique_len = busid_len;
  if (compat_unique) {
    narrow.length=busid_len;
    if (copy_to_user((void *)arg, &narrow, sizeof(narrow))) return -14;
  }
  return 0;
}

int drm_ioctl_get_cap(uint64_t arg) {
  struct drm_get_cap *cap = (struct drm_get_cap *)arg;
  klog_debug_puts("[DRM] GET_CAP capability=0x");
  klog_debug_hex64(cap->capability);
  klog_debug_puts("\n");
  switch (cap->capability) {
  case DRM_CAP_DUMB_BUFFER:
    cap->value = 1;
    break;
  case DRM_CAP_VBLANK_HIGH_CRTC:
    cap->value = 1;
    break;
  case DRM_CAP_DUMB_PREFER_SHADOW:
    /* VirtIO GEM buffers are normal WB memory and map directly. */
    cap->value = 0;
    break;
  case DRM_CAP_PRIME:
#ifdef LINUXKPI_LINUX_IMPORTED
    cap->value = 3;
#else
    cap->value = 0;
#endif
    break; /* (IMPORT | EXPORT) */
  case DRM_CAP_TIMESTAMP_MONOTONIC:
    cap->value = 1;
    break;
  case DRM_CAP_ASYNC_PAGE_FLIP:
    cap->value = 1;
    break;
  case 0x12:
    cap->value = 1;
    break; /* CRTC_IN_VBLANK_EVENT */
  case 0x13:
    cap->value = 0;
    break; /* SYNCOBJ not implemented */
  case 0x14:
    cap->value = 0;
    break; /* SYNCOBJ_TIMELINE not implemented */
  case 0x15:
    cap->value = 0;
    break; /* DRM_CAP_PAGE_FLIP_TARGET not implemented */
  case DRM_CAP_ADDFB2_MODIFIERS:
    cap->value = 0;
    break;
  case DRM_CAP_CURSOR_WIDTH:
    cap->value = 64;
    break;
  case DRM_CAP_CURSOR_HEIGHT:
    cap->value = 64;
    break;
  case DRM_CAP_ATOMIC:
    cap->value = 1;
    break;
  case 0x11:
    cap->value = 0;
    break; /* DRM_CAP_LESSOR (not supported) */
  default:
    cap->value = 0;
    break;
  }
  klog_debug_puts("[DRM] GET_CAP value=0x");
  klog_debug_hex64(cap->value);
  klog_debug_puts("\n");
  return 0;
}

int drm_ioctl_set_client_cap(struct drm_file *file, uint64_t arg) {
  struct drm_set_client_cap *cap = (struct drm_set_client_cap *)arg;
  klog_debug_puts("[DRM] SET_CLIENT_CAP cap=");
  klog_debug_uint64(cap->capability);
  klog_debug_puts(" val=");
  klog_debug_uint64(cap->value);
  klog_debug_puts("\n");
  uint32_t bit = 0;
  switch (cap->capability) {
  case DRM_CLIENT_CAP_STEREO_3D:
    bit = DRM_FILE_CAP_STEREO_3D;
    break;
  case DRM_CLIENT_CAP_UNIVERSAL_PLANES:
    bit = DRM_FILE_CAP_UNIVERSAL_PLANES;
    break;
  case DRM_CLIENT_CAP_ATOMIC:
    /* Linux DRM makes ATOMIC imply universal planes and aspect-ratio modes.
     */
    bit = DRM_FILE_CAP_ATOMIC | DRM_FILE_CAP_UNIVERSAL_PLANES |
          DRM_FILE_CAP_ASPECT_RATIO;
    break;
  case DRM_CLIENT_CAP_ASPECT_RATIO:
    bit = DRM_FILE_CAP_ASPECT_RATIO;
    break;
  case DRM_CLIENT_CAP_WRITEBACK_CONNECTORS:
    /* No writeback connectors exist, but enabling visibility is harmless. */
    bit = DRM_FILE_CAP_WRITEBACK_CONNECTORS;
    break;
  case DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT:
    bit = DRM_FILE_CAP_CURSOR_PLANE_HOTSPOT;
    break;
  default:
    klog_debug_puts("[DRM] SET_CLIENT_CAP unsupported\n");
    return -95; /* EOPNOTSUPP */
  }

  if (cap->value)
    file->client_caps |= bit;
  else
    file->client_caps &= ~bit;
  return 0;
}

int drm_ioctl_mode_create_dumb(struct drm_file *file, struct drm_device *dev, uint64_t arg) {
  struct drm_mode_create_dumb *c = (struct drm_mode_create_dumb *)arg;
  klog_debug_puts("[DRM] CREATE_DUMB in width=");
  klog_debug_uint64(c->width);
  klog_debug_puts(" height=");
  klog_debug_uint64(c->height);
  klog_debug_puts(" bpp=");
  klog_debug_uint64(c->bpp);
  klog_debug_puts(" flags=0x");
  klog_debug_hex32(c->flags);
  klog_debug_puts("\n");

  if (g_ascent_drm_create_dumb_fn) {
    struct drm_gem_object *obj = NULL;
    int rc = g_ascent_drm_create_dumb_fn(dev, c->width, c->height, c->bpp, &obj);
    if (rc != 0 || !obj) return rc ? rc : -12;
    uint32_t local_h = ascentdrm_file_gem_register(file, obj);
    if (!local_h) { ascentdrm_gem_object_free(dev, obj); return -12; }
    __atomic_fetch_sub(&obj->refcount, 1, __ATOMIC_ACQ_REL);
    c->pitch = c->width * (c->bpp / 8);
    c->size = obj->size;
    c->handle = local_h;
    return 0;
  }

  /* Dumb/render buffers stay WB. Only the fixed physical scanout is WC. */
  if (c->width == 0 || c->height == 0 || c->bpp < 8 || c->bpp > 32 ||
      (c->bpp & 7u))
    return -22; /* EINVAL */
  uint64_t pitch64 =
      ((uint64_t)c->width * (c->bpp / 8) + 63) & ~63ULL;
  if (pitch64 > UINT32_MAX || pitch64 == 0 ||
      (uint64_t)c->height > UINT64_MAX / pitch64)
    return -22; /* EINVAL: pitch/size would wrap their fields */
  c->pitch = (uint32_t)pitch64;
  c->size = pitch64 * c->height;
  struct drm_gem_object *obj = ascentdrm_gem_object_create_sg(dev, c->size);
  if (!obj)
    return -12; /* ENOMEM */
  uint32_t local_h = ascentdrm_file_gem_register(file, obj);
  if (!local_h) {
    ascentdrm_gem_object_free(dev, obj);
    return -12;
  }
  __atomic_fetch_sub(&obj->refcount, 1, __ATOMIC_ACQ_REL);
  c->handle = local_h;
  klog_debug_puts("[DRM] CREATE_DUMB out handle=");
  klog_debug_uint64(c->handle);
  klog_debug_puts(" pitch=");
  klog_debug_uint64(c->pitch);
  klog_debug_puts(" size=");
  klog_debug_uint64(c->size);
  klog_debug_puts(" gem_phys=0x");
  klog_debug_hex64(obj->phys_addr);
  klog_debug_puts(" gem_virt=0x");
  klog_debug_hex64((uint64_t)obj->virt_addr);
  klog_debug_puts("\n");
  return 0;
}

int drm_ioctl_mode_getresources(struct drm_device *dev, uint64_t arg) {
  struct drm_mode_card_res *res = (struct drm_mode_card_res *)arg;
  uint32_t fbs = 0, crtcs = 0, connectors = 0, encoders = 0;
  struct drm_mode_object *mobj;
  spinlock_acquire(&dev->lock);
  list_for_each_entry(mobj, &dev->kms_objects, list) {
    if (mobj->type == DRM_MODE_OBJECT_CRTC) {
      if (res->crtc_id_ptr && crtcs < res->count_crtcs)
        ((uint32_t *)res->crtc_id_ptr)[crtcs] = mobj->id;
      crtcs++;
    } else if (mobj->type == DRM_MODE_OBJECT_CONNECTOR) {
      if (res->connector_id_ptr && connectors < res->count_connectors) {
        ((uint32_t *)res->connector_id_ptr)[connectors] = mobj->id;
        klog_debug_puts("[DRM] GETRESOURCES: filling connector id=");
        klog_debug_uint64(mobj->id);
        klog_debug_puts(" at ptr=");
        klog_debug_hex64(res->connector_id_ptr + connectors * 4);
        klog_debug_puts("\n");
      }
      connectors++;
    } else if (mobj->type == DRM_MODE_OBJECT_ENCODER) {
      if (res->encoder_id_ptr && encoders < res->count_encoders)
        ((uint32_t *)res->encoder_id_ptr)[encoders] = mobj->id;
      encoders++;
    } else if (mobj->type == DRM_MODE_OBJECT_FB) {
      if (((struct drm_framebuffer *)mobj)->destroying)
        continue;
      if (res->fb_id_ptr && fbs < res->count_fbs)
        ((uint32_t *)res->fb_id_ptr)[fbs] = mobj->id;
      fbs++;
    }
  }
  spinlock_release(&dev->lock);
  klog_debug_puts("[DRM] GETRESOURCES: fbs=");
  klog_debug_uint64(fbs);
  klog_debug_puts(" crtcs=");
  klog_debug_uint64(crtcs);
  klog_debug_puts(" connectors=");
  klog_debug_uint64(connectors);
  klog_debug_puts(" encoders=");
  klog_debug_uint64(encoders);
  klog_debug_puts("\n");

  res->count_fbs = fbs;
  res->count_crtcs = crtcs;
  res->count_connectors = connectors;
  res->count_encoders = encoders;
  res->min_width = 0;
  res->max_width = 8192;
  res->min_height = 0;
  res->max_height = 8192;
  return 0;
}

int drm_ioctl_mode_getplaneresources(struct drm_device *dev, uint64_t arg) {
  struct {
    uint64_t plane_id_ptr;
    uint32_t count_planes;
  } *res = (void *)arg;

  uint32_t planes = 0;
  struct drm_mode_object *mobj;

  klog_debug_puts("[DRM] GETPLANERESOURCES in count=");
  klog_debug_uint64(res->count_planes);
  klog_debug_puts(" ptr=0x");
  klog_debug_hex64(res->plane_id_ptr);
  klog_debug_puts("\n");

  spinlock_acquire(&dev->lock);

  list_for_each_entry(mobj, &dev->kms_objects, list) {
    if (mobj->type == DRM_MODE_OBJECT_PLANE) {
      uint64_t type_val = 999;
      ascentdrm_obj_get_prop(mobj, DRM_PROP_ID_TYPE, &type_val);

      /* The Limine framebuffer bridge has no independent hardware cursor:
       * drm_commit() emulates one by blending it into the scanout buffer.
       * Do not expose that internal plane through universal-plane discovery.
       *
       * Weston 14 with the Pixman renderer otherwise sees a cursor plane but
       * does not allocate GBM cursor BOs. It keeps the cursor view off the
       * primary plane while never enabling the KMS cursor plane, making the
       * cursor invisible. Reporting only the real primary plane makes the
       * compositor use its correct software-cursor fallback.
       *
       * Keep the object for legacy MODE_CURSOR ioctls and for a future DRM
       * backend with a genuinely independent cursor plane. */
      if ((uint32_t)type_val == DRM_PLANE_TYPE_CURSOR && !g_ascent_drm_cursor_fn)
        continue;

      klog_debug_puts("[DRM] GETPLANERESOURCES found plane index=");
      klog_debug_uint64(planes);
      klog_debug_puts(" id=");
      klog_debug_uint64(mobj->id);
      klog_debug_puts(" type=");
      klog_debug_uint64(type_val);
      klog_debug_puts("\n");

      if (res->plane_id_ptr && planes < res->count_planes) {
        ((uint32_t *)res->plane_id_ptr)[planes] = mobj->id;

        klog_debug_puts("[DRM] GETPLANERESOURCES wrote index=");
        klog_debug_uint64(planes);
        klog_debug_puts(" id=");
        klog_debug_uint64(mobj->id);
        klog_debug_puts("\n");
      }

      planes++;
    }
  }

  spinlock_release(&dev->lock);

  res->count_planes = planes;

  klog_debug_puts("[DRM] GETPLANERESOURCES out count=");
  klog_debug_uint64(planes);
  klog_debug_puts("\n");

  return 0;
}

int drm_ioctl_mode_getplane(struct drm_device *dev, uint64_t arg) {
  struct {
    uint32_t plane_id;
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t possible_crtcs;
    uint32_t gamma_size;
    uint32_t count_formats;
    uint64_t format_type_ptr;
  } *p = (void *)arg;

  klog_debug_puts("[DRM] GETPLANE in id=");
  klog_debug_uint64(p->plane_id);
  klog_debug_puts(" format_ptr=0x");
  klog_debug_hex64(p->format_type_ptr);
  klog_debug_puts(" count_in=");
  klog_debug_uint64(p->count_formats);
  klog_debug_puts("\n");

  spinlock_acquire(&dev->lock);

  struct drm_mode_object *mobj = drm_drm_mode_object_find(dev, p->plane_id);
  if (!mobj || mobj->type != DRM_MODE_OBJECT_PLANE) {
    spinlock_release(&dev->lock);
    klog_debug_puts("[DRM] GETPLANE failed: bad plane id\n");
    return -2; /* ENOENT */
  }

  struct drm_plane *plane = (struct drm_plane *)mobj;

  uint64_t type_val = 0;
  if (ascentdrm_obj_get_prop(&plane->base, DRM_PROP_ID_TYPE, &type_val) != 0)
    type_val = DRM_PLANE_TYPE_OVERLAY;

  uint64_t crtc_id = 0;
  uint64_t fb_id = 0;
  ascentdrm_obj_get_prop(&plane->base, DRM_PROP_ID_CRTC_ID, &crtc_id);
  ascentdrm_obj_get_prop(&plane->base, DRM_PROP_ID_FB_ID, &fb_id);

  p->crtc_id = (uint32_t)crtc_id;
  p->fb_id = (uint32_t)fb_id;
  p->possible_crtcs = plane->possible_crtcs;
  p->gamma_size = 0;

  uint32_t formats[2];

  if ((uint32_t)type_val == DRM_PLANE_TYPE_CURSOR) {
    formats[0] = 0x34325241; /* ARGB8888 */
    formats[1] = 0x34325258; /* XRGB8888 */
    p->count_formats = 2;
  } else {
    formats[0] = 0x34325258; /* XRGB8888 */
    formats[1] = 0x34325241; /* ARGB8888 */
    p->count_formats = 2;
  }

  if (p->format_type_ptr) {
    ((uint32_t *)p->format_type_ptr)[0] = formats[0];
    ((uint32_t *)p->format_type_ptr)[1] = formats[1];
  }

  klog_debug_puts("[DRM] GETPLANE out id=");
  klog_debug_uint64(p->plane_id);
  klog_debug_puts(" type=");
  klog_debug_uint64(type_val);
  klog_debug_puts(" possible_crtcs=0x");
  klog_debug_hex32(p->possible_crtcs);
  klog_debug_puts(" formats=");
  klog_debug_uint64(p->count_formats);
  klog_debug_puts("\n");

  spinlock_release(&dev->lock);
  return 0;
}

int drm_ioctl_mode_getcrtc(struct drm_device *dev, uint64_t arg) {
  struct drm_mode_get_crtc *c = (struct drm_mode_get_crtc *)arg;
  spinlock_acquire(&dev->lock);
  struct drm_mode_object *mobj = drm_drm_mode_object_find(dev, c->crtc_id);
  if (!mobj || mobj->type != DRM_MODE_OBJECT_CRTC) {
    spinlock_release(&dev->lock);
    return -1;
  }
  struct drm_crtc *crtc = (struct drm_crtc *)mobj;
  c->fb_id = crtc->fb ? crtc->fb->base.id : 0;
  c->x = 0;
  c->y = 0;
  c->gamma_size = 0;
  if (crtc->mode_set) {
    c->x = crtc->x;
    c->y = crtc->y;
    c->mode_valid = crtc->mode_valid;
    c->mode = crtc->mode;
    spinlock_release(&dev->lock);
    return 0;
  }
  c->mode_valid = 1;
  memset(&c->mode, 0, sizeof(c->mode));
  c->mode.hdisplay = fb_get_width();
  c->mode.hsync_start = c->mode.hdisplay + 8;
  c->mode.hsync_end = c->mode.hdisplay + 16;
  c->mode.htotal = c->mode.hdisplay + 32;
  c->mode.vdisplay = fb_get_height();
  c->mode.vsync_start = c->mode.vdisplay + 4;
  c->mode.vsync_end = c->mode.vdisplay + 8;
  c->mode.vtotal = c->mode.vdisplay + 12;
  c->mode.vrefresh = 60;
  c->mode.clock = (uint32_t)((uint64_t)c->mode.htotal *
                            c->mode.vtotal * c->mode.vrefresh / 1000);
  strcpy(c->mode.name, "Native");
  spinlock_release(&dev->lock);
  return 0;
}

int drm_ioctl_mode_getconnector(struct drm_device *dev, uint64_t arg) {
  struct drm_mode_get_connector *c = (struct drm_mode_get_connector *)arg;
  klog_debug_puts("[DRM] GETCONNECTOR: arg=");
  klog_debug_hex64((uint64_t)arg);
  klog_debug_puts(" id_in_struct=");
  klog_debug_uint64(c->connector_id);
  klog_debug_puts("\n");
  spinlock_acquire(&dev->lock);
  struct drm_mode_object *mobj = drm_drm_mode_object_find(dev, c->connector_id);
  if (!mobj || mobj->type != DRM_MODE_OBJECT_CONNECTOR) {
    klog_debug_puts("[DRM] GETCONNECTOR: object not found or wrong type: id=");
    klog_debug_uint64(c->connector_id);
    klog_debug_puts("\n");
    spinlock_release(&dev->lock);
    return -2; /* ENOENT */
  }
  struct drm_connector *conn = (struct drm_connector *)mobj;
  c->connector_type = conn->connector_type;
  c->connector_type_id = conn->scanout_id + 1;
  c->connection = conn->connection_status;
  c->mm_width = 300;
  c->mm_height = 200;
  c->subpixel = 1;
  if (conn->encoder)
    c->encoder_id = conn->encoder->base.id;

  /* Expose connector properties — wlroots needs CRTC_ID on the connector */
  uint32_t prop_count = mobj->prop_count;
  if (c->props_ptr && c->count_props >= prop_count) {
    uint32_t *prop_ids = (uint32_t *)c->props_ptr;
    uint64_t *prop_vals = (uint64_t *)c->prop_values_ptr;
    for (uint32_t i = 0; i < prop_count; i++) {
      prop_ids[i] = mobj->props[i].prop_id;
      prop_vals[i] = mobj->props[i].value;
    }
  }
  c->count_props = prop_count;

  uint32_t mode_capacity = c->count_modes;
  c->count_modes = 1;
  if (g_ascent_drm_get_modes_fn) {
    uint32_t mode_count = c->modes_ptr ? mode_capacity : 0;
    g_ascent_drm_get_modes_fn(c->connector_id,
                       c->modes_ptr ? (struct drm_mode_modeinfo *)c->modes_ptr : NULL,
                       &mode_count);
    c->count_modes = mode_count;
  } else if (c->modes_ptr) {
    struct drm_mode_modeinfo *m = (struct drm_mode_modeinfo *)c->modes_ptr;
    m->clock = 60000;
    m->hdisplay = fb_get_width();
    m->hsync_start = m->hdisplay + 8;
    m->hsync_end = m->hdisplay + 16;
    m->htotal = m->hdisplay + 32;
    m->vdisplay = fb_get_height();
    m->vsync_start = m->vdisplay + 4;
    m->vsync_end = m->vdisplay + 8;
    m->vtotal = m->vdisplay + 12;
    m->vrefresh = 60;
    m->flags = 0;
    m->type = 0x48; /* DRM_MODE_TYPE_DRIVER | PREFERRED */
    strcpy(m->name, "Native");
  }
  c->count_encoders = 0;
  if (conn->encoder) {
    c->count_encoders = 1;
    if (c->encoders_ptr)
      ((uint32_t *)c->encoders_ptr)[0] = conn->encoder->base.id;
  }
  klog_debug_puts("[DRM] GETCONNECTOR out id=");
  klog_debug_uint64(c->connector_id);
  klog_debug_puts(" conn=");
  klog_debug_uint64(c->connection);
  klog_debug_puts(" enc=");
  klog_debug_uint64(c->encoder_id);
  klog_debug_puts(" modes=");
  klog_debug_uint64(c->count_modes);
  klog_debug_puts(" props=");
  klog_debug_uint64(c->count_props);
  klog_debug_puts(" encoders=");
  klog_debug_uint64(c->count_encoders);
  klog_debug_puts(" modes_ptr=0x");
  klog_debug_hex64(c->modes_ptr);
  klog_debug_puts(" props_ptr=0x");
  klog_debug_hex64(c->props_ptr);
  klog_debug_puts("\n");
  spinlock_release(&dev->lock);
  return 0;
}
