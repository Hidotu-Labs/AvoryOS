#include "drm_internal.h"

static void drm_fill_vblank_event(struct drm_event_vblank *ev,
                                  uint32_t crtc_id) {
  uint32_t seq = vblank_sequence();
  uint32_t sec, usec;
  vblank_timestamp(seq, &sec, &usec);
  ev->tv_sec = sec;
  ev->tv_usec = usec;
  ev->sequence = seq;
  ev->crtc_id = crtc_id;
}

static void drm_commit(struct drm_device *dev) {
  drm_commit_heads(dev,NULL,0);
}

/* Consume damage recorded while applying the immediately preceding atomic
 * request.  If userspace did not provide FB_DAMAGE_CLIPS, preserve the
 * conservative full-frame fallback. */
static void drm_commit_atomic(struct drm_device *dev) {
  struct drm_clip_rect damage;
  bool have_damage = false;

  spinlock_acquire(&dev->lock);
  if (dev->pending_damage_valid) {
    damage = dev->pending_damage;
    dev->pending_damage_valid = 0;
    have_damage = true;
  }
  spinlock_release(&dev->lock);

  if (have_damage)
    drm_commit_heads(dev, &damage, 1);
  else
    drm_commit(dev);
}

static int drm_ioctl_gem_create(struct drm_file *file, struct drm_device *dev, uint64_t arg) {
  struct drm_gem_create *c = (struct drm_gem_create *)arg;
  struct drm_gem_object *obj = ascentdrm_gem_object_create_sg(dev, c->size);
  if (!obj)
    return -12; /* ENOMEM */
  /* Register in global list AND per-client table */
  uint32_t local_h = ascentdrm_file_gem_register(file, obj);
  if (!local_h) {
    ascentdrm_gem_object_free(dev, obj);
    return -12;
  }
  /* Transfer creator ownership to the handle: register took its own ref
   * (1 -> 2), so drop the creator ref (2 -> 1, never last here). */
  __atomic_fetch_sub(&obj->refcount, 1, __ATOMIC_ACQ_REL);
  c->handle = local_h;
  klog_debug_puts("[DRM] GEM_CREATE size=");
  klog_debug_uint64(c->size);
  klog_debug_puts(" handle=");
  klog_debug_uint64(c->handle);
  klog_debug_puts(" phys=0x");
  klog_debug_hex64(obj->phys_addr);
  klog_debug_puts("\n");
  return 0;
}

static int drm_ioctl_mode_addfb(struct drm_file *file, struct drm_device *dev, uint64_t arg) {
  struct drm_mode_fb_cmd *cmd = (struct drm_mode_fb_cmd *)arg;
  klog_debug_puts("[DRM] ADDFB in handle=");
  klog_debug_uint64(cmd->handle);
  klog_debug_puts(" width=");
  klog_debug_uint64(cmd->width);
  klog_debug_puts(" height=");
  klog_debug_uint64(cmd->height);
  klog_debug_puts(" pitch=");
  klog_debug_uint64(cmd->pitch);
  klog_debug_puts(" bpp=");
  klog_debug_uint64(cmd->bpp);
  klog_debug_puts(" depth=");
  klog_debug_uint64(cmd->depth);
  klog_debug_puts("\n");
  /* Resolve local handle → global gem object */
  struct drm_gem_object *gem = ascentdrm_file_gem_lookup(file, cmd->handle);
  if (!gem) {
    klog_debug_puts("[DRM] ADDFB missing GEM handle=");
    klog_debug_uint64(cmd->handle);
    klog_debug_puts("\n");
    return -2; /* ENOENT */
  }
  /* Temporarily patch handle to global for drm_framebuffer_create */
  uint32_t saved = cmd->handle;
  cmd->handle = gem->handle;
  struct drm_framebuffer *fb =
      ascentdrm_framebuffer_create_for_file(file, dev, cmd);
  cmd->handle = saved;
  if (!fb) {
    klog_debug_puts("[DRM] ADDFB framebuffer create failed\n");
    return -1;
  }
  cmd->fb_id = fb->base.id;
  klog_debug_puts("[DRM] ADDFB out fb_id=");
  klog_debug_uint64(cmd->fb_id);
  klog_debug_puts(" gem_phys=0x");
  klog_debug_hex64(fb->gem_obj ? fb->gem_obj->phys_addr : 0);
  klog_debug_puts("\n");
  return 0;
}

static int drm_ioctl_mode_closefb(struct drm_file *file, struct drm_device *dev, uint64_t arg) {
  if (!arg || !vmm_is_user_addr_range_valid(arg,
                                             sizeof(struct drm_mode_closefb)))
    return -14; /* EFAULT */
  struct drm_mode_closefb *closefb = (struct drm_mode_closefb *)arg;
  if (closefb->pad)
    return -22; /* EINVAL */

  spinlock_acquire(&dev->lock);
  struct drm_mode_object *mobj = drm_drm_mode_object_find(dev, closefb->fb_id);
  if (!mobj || mobj->type != DRM_MODE_OBJECT_FB ||
      ((struct drm_framebuffer *)mobj)->owner_file != file) {
    spinlock_release(&dev->lock);
    return -2; /* ENOENT */
  }
  struct drm_framebuffer *fb = (struct drm_framebuffer *)mobj;
  fb->owner_file = NULL;
  fb->closed = 1;
  spinlock_release(&dev->lock);

  /* Keep scanout's framebuffer reference alive; reap it after the next
   * commit detaches it from every CRTC and plane. */
  ascentdrm_framebuffer_reap_closed(dev);
  return 0;
}

static int drm_ioctl_mode_setcrtc(struct drm_device *dev, uint64_t arg) {
  struct drm_mode_crtc *crtc_cmd = (struct drm_mode_crtc *)arg;
  klog_debug_puts("[DRM] SETCRTC crtc=");
  klog_debug_uint64(crtc_cmd->crtc_id);
  klog_debug_puts(" fb=");
  klog_debug_uint64(crtc_cmd->fb_id);
  klog_debug_puts(" connectors=");
  klog_debug_uint64(crtc_cmd->count_connectors);
  klog_debug_puts(" mode_valid=");
  klog_debug_uint64(crtc_cmd->mode_valid);
  klog_debug_puts(" mode=");
  klog_debug_uint64(crtc_cmd->mode.hdisplay);
  klog_debug_puts("x");
  klog_debug_uint64(crtc_cmd->mode.vdisplay);
  klog_debug_puts("\n");
  spinlock_acquire(&dev->lock);
  struct drm_mode_object *crtc_obj =
      drm_drm_mode_object_find(dev, crtc_cmd->crtc_id);
  struct drm_mode_object *fb_obj = drm_drm_mode_object_find(dev, crtc_cmd->fb_id);
  if (!crtc_obj || crtc_obj->type != DRM_MODE_OBJECT_CRTC) {
    klog_debug_puts("[DRM] SETCRTC bad crtc id\n");
    spinlock_release(&dev->lock);
    return -1;
  }
  if (crtc_cmd->fb_id && (!fb_obj || fb_obj->type != DRM_MODE_OBJECT_FB)) {
    spinlock_release(&dev->lock);
    return -2; /* ENOENT */
  }
  struct drm_crtc *crtc = (struct drm_crtc *)crtc_obj;
  crtc->fb = fb_obj ? (struct drm_framebuffer *)fb_obj : NULL;
  if (crtc->primary)
    crtc->primary->fb = crtc->fb;
  if (g_ascent_drm_set_fb_fn)
    g_ascent_drm_set_fb_fn(crtc->base.id, crtc->fb);
  crtc->x = crtc_cmd->x;
  crtc->y = crtc_cmd->y;
  ascentdrm_crtc_set_mode(crtc, crtc_cmd->mode_valid ? &crtc_cmd->mode : NULL);
  if (crtc->mode_valid)
    vblank_set_refresh_hz(crtc->mode.vrefresh);
  spinlock_release(&dev->lock);
  drm_console_takeover();
  drm_commit_flipped_crtc(dev, crtc_cmd->crtc_id);
  ascentdrm_framebuffer_reap_closed(dev);
  return 0;
}

static int drm_ioctl_mode_page_flip(struct drm_file *file, struct drm_device *dev, uint64_t arg, struct vfs_node *node) {
  struct drm_mode_crtc_page_flip *flip =
      (struct drm_mode_crtc_page_flip *)arg;
  if (flip->flags & ~(DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_PAGE_FLIP_ASYNC))
    return -22;
#if DRM_DEBUG_LOGGING
  klog_debug_puts("[DRM] PAGE_FLIP crtc=");
  klog_debug_uint64(flip->crtc_id);
  klog_debug_puts(" fb=");
  klog_debug_uint64(flip->fb_id);
  klog_debug_puts(" flags=0x");
  klog_debug_hex32(flip->flags);
  klog_debug_puts(" user_data=0x");
  klog_debug_hex64(flip->user_data);
  klog_debug_puts("\n");
#endif
  spinlock_acquire(&dev->lock);
  struct drm_mode_object *crtc_obj = drm_drm_mode_object_find(dev, flip->crtc_id);
  struct drm_mode_object *fb_obj = drm_drm_mode_object_find(dev, flip->fb_id);
  if (!crtc_obj || crtc_obj->type != DRM_MODE_OBJECT_CRTC || !fb_obj ||
      fb_obj->type != DRM_MODE_OBJECT_FB) {
    klog_debug_puts("[DRM] PAGE_FLIP rejected: bad crtc or fb\n");
    spinlock_release(&dev->lock);
    return -1;
  }
  struct drm_crtc *crtc = (struct drm_crtc *)crtc_obj;
  if (drm_async_flip) {
    int ret = drm_async_flip(file, node, flip->crtc_id,
                            (struct drm_framebuffer *)fb_obj,
                            flip->user_data,
                            (flip->flags & DRM_MODE_PAGE_FLIP_EVENT) != 0,
                            (flip->flags & DRM_MODE_PAGE_FLIP_ASYNC) != 0);
    if (!ret) {
      crtc->fb = (struct drm_framebuffer *)fb_obj;
      if (crtc->primary)
        crtc->primary->fb = crtc->fb;
      if (g_ascent_drm_set_fb_fn)
        g_ascent_drm_set_fb_fn(crtc->base.id, crtc->fb);
    }
    spinlock_release(&dev->lock);
    if (!ret)
      ascentdrm_framebuffer_reap_closed(dev);
    return ret;
  }
  crtc->fb = (struct drm_framebuffer *)fb_obj;
  if (crtc->primary)
    crtc->primary->fb = crtc->fb;
  if (g_ascent_drm_set_fb_fn)
    g_ascent_drm_set_fb_fn(crtc->base.id, crtc->fb);
  if (flip->flags & DRM_MODE_PAGE_FLIP_EVENT) {
    /* Register flip with virtio hook first so it can record file+user_data */
    if (g_ascent_drm_pageflip_fn)
      g_ascent_drm_pageflip_fn(file, node, flip->crtc_id, flip->fb_id, flip->user_data);
    spinlock_release(&dev->lock);
    drm_console_takeover();
    drm_commit_flipped_crtc(dev, flip->crtc_id);
    ascentdrm_framebuffer_reap_closed(dev);
    if (g_ascent_drm_pageflip_fn && virtio_gpu_flush_flips)
      virtio_gpu_flush_flips();
    /* If no virtio hook took ownership, deliver event via legacy path.
     * Pace the event to the next vblank boundary: without this the
     * completion fires the instant the blit finishes and compositors
     * present uncapped. An interrupted wait still delivers the event;
     * the flip already happened, so failing the ioctl would lie. */
    if (!g_ascent_drm_pageflip_fn) {
      if (!(flip->flags & DRM_MODE_PAGE_FLIP_ASYNC))
        vblank_wait_next();
      struct drm_event_vblank ev = {0};
      ev.base.type = DRM_EVENT_FLIP_COMPLETE;
      ev.base.length = sizeof(ev);
      ev.user_data = flip->user_data;
      drm_fill_vblank_event(&ev, flip->crtc_id);
      ascentdrm_file_send_event(file, &ev, node);
    }
    return 0;
  }
  spinlock_release(&dev->lock);
  drm_console_takeover();
  drm_commit_flipped_crtc(dev, flip->crtc_id);
  ascentdrm_framebuffer_reap_closed(dev);
  return 0;
}

static int drm_ioctl_mode_atomic(struct drm_file *file, struct drm_device *dev, uint64_t arg, struct vfs_node *node) {
  int ret = ascentdrm_ioctl_atomic(node, file, dev, arg);
  if (ret == 0 &&
      !(((struct drm_mode_atomic *)arg)->flags & DRM_MODE_ATOMIC_TEST_ONLY)) {
#if DRM_DEBUG_LOGGING
    klog_debug_puts("[DRM] ATOMIC commit triggering drm_commit\n");
#endif
    drm_sync_cursor_backend(dev, 0, 0);
    drm_console_takeover();
    drm_commit_atomic(dev);
    ascentdrm_framebuffer_reap_closed(dev);
    /* Every requested flip event must be delivered, even when the commit
     * touched no scanout (see virtio_gpu_flush_flips). */
    if (virtio_gpu_flush_flips)
      virtio_gpu_flush_flips();
  }
  return ret;
}

static int drm_ioctl_mode_createpropblob(struct drm_device *dev, uint64_t arg) {
  if (!arg || !vmm_is_user_addr_range_valid(
                  arg, sizeof(struct drm_mode_create_blob)))
    return -14; /* EFAULT */
  struct drm_mode_create_blob *b = (struct drm_mode_create_blob *)arg;
  if (!b->data || !b->length ||
      !vmm_is_user_addr_range_valid(b->data, b->length))
    return -14; /* EFAULT */
  /* b->data is a user pointer: stage through copy_from_user() instead
   * of letting ascentdrm_blob_create() memcpy() directly from it
   * (kernel-pointer deref / disclosure on readback otherwise). */
  void *copy = kmalloc(b->length);
  if (!copy)
    return -12; /* ENOMEM */
  if (copy_from_user(copy, (void *)(uintptr_t)b->data, b->length)) {
    kfree(copy);
    return -14; /* EFAULT */
  }
  struct drm_prop_blob *blob = ascentdrm_blob_create(dev, copy, b->length);
  kfree(copy);
  if (!blob)
    return -12; /* ENOMEM */
  b->blob_id = blob->id;
  return 0;
}

static int drm_ioctl_prime_handle_to_fd(struct drm_file *file, struct drm_device *dev, uint64_t arg) {
  struct drm_prime_handle *p = (struct drm_prime_handle *)arg;
  if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(*p)))
    return -14;
  struct drm_gem_object *obj = ascentdrm_file_gem_lookup_get(file, p->handle);
  if (!obj)
    return -2; /* ENOENT */
  int prime_fd = ascentdrm_prime_export(obj, p->flags);
  /* Drop the lookup reference; the exported fd holds its own. */
  if (ascentdrm_gem_put_last(obj))
    ascentdrm_gem_object_free(dev, obj);
  if (prime_fd < 0)
    return prime_fd;
  p->fd = prime_fd;
  return 0;
}

static int drm_ioctl_wait_vblank(struct drm_file *file, uint64_t arg, uint32_t request, struct vfs_node *node) {
  union drm_wait_vblank *vbl = (union drm_wait_vblank *)arg;
  uint32_t type = vbl->request.type;
  uint32_t req_seq = vbl->request.sequence;
  uint64_t user_data = vbl->request.signal;
#if DRM_DEBUG_LOGGING
  klog_debug_puts("[DRM] WAIT_VBLANK type=0x");
  klog_debug_hex32(type);
  klog_debug_puts(" seq_in=");
  klog_debug_uint64(vbl->request.sequence);
  klog_debug_puts("\n");
#endif
  /* Sequence targets follow Linux rules: RELATIVE counts from the current
   * boundary, ABSOLUTE names one; an already-passed target returns the
   * current count immediately instead of hanging. Far-future targets are
   * clamped to ~10s out so garbage cannot wedge the caller (signals still
   * break the wait early). Previously this replied instantly with a fresh
   * made-up sequence, so nothing ever throttled on it. */
  uint32_t cur = vblank_sequence();
  uint32_t target;
  if (type & DRM_VBLANK_RELATIVE)
    target = cur + (req_seq & 0x00ffffff);
  else
    target = req_seq;
  int64_t wrc = 0;
  if ((int32_t)(target - cur) > 0) {
    if ((int32_t)(target - cur) > 600)
      target = cur + 600;
    wrc = vblank_wait_for(target);
  }
  uint32_t seq = vblank_sequence();
  uint32_t sec, usec;
  vblank_timestamp(seq, &sec, &usec);
  vbl->reply.type = type;
  vbl->reply.sequence = seq;
  vbl->reply.tval_sec = (long)sec;
  vbl->reply.tval_usec = (long)usec;
  if (type & DRM_VBLANK_EVENT) {
    /* No vblank IRQ exists to deliver this asynchronously, so the event
     * carries the boundary we just waited for and is queued before return.
     * Slightly early relative to true async delivery, but sequenced and
     * timestamped correctly. */
    struct drm_event_vblank ev = {0};
    ev.base.type = DRM_EVENT_VBLANK;
    ev.base.length = sizeof(ev);
    ev.user_data = user_data;
    ev.tv_sec = sec;
    ev.tv_usec = usec;
    ev.sequence = seq;
    ev.crtc_id = 0;
    ascentdrm_file_send_event(file, &ev, node);
  }
  return wrc == 0 ? 0 : -4; /* EINTR when a signal broke the wait */
}

static int drm_ioctl_crtc_get_sequence(struct drm_device *dev, uint64_t arg) {
  struct drm_crtc_get_sequence *s = (struct drm_crtc_get_sequence *)arg;
  spinlock_acquire(&dev->lock);
  struct drm_mode_object *mobj = drm_drm_mode_object_find(dev, s->crtc_id);
  if (!mobj || mobj->type != DRM_MODE_OBJECT_CRTC) {
    spinlock_release(&dev->lock);
    return -2; /* ENOENT: unknown CRTC, same as GETCONNECTOR */
  }
  uint32_t active = ((struct drm_crtc *)mobj)->fb ? 1 : 0;
  spinlock_release(&dev->lock);
  /* Sequence and timestamp come from the same software vblank engine
   * that backs WAIT_VBLANK, so the two ioctls agree with each other. */
  uint32_t seq = vblank_sequence();
  uint32_t sec, usec;
  vblank_timestamp(seq, &sec, &usec);
  s->active = active;
  s->sequence = seq;
  s->sequence_ns = (uint64_t)sec * 1000000000ULL + (uint64_t)usec * 1000ULL;
  return 0;
}

static int drm_ioctl_crtc_queue_sequence(struct drm_file *file, struct drm_device *dev, uint64_t arg, struct vfs_node *node) {
  struct drm_crtc_queue_sequence *q = (struct drm_crtc_queue_sequence *)arg;
  if (q->flags &
      ~(DRM_CRTC_SEQUENCE_RELATIVE | DRM_CRTC_SEQUENCE_NEXT_ON_MISS))
    return -22; /* EINVAL */
  spinlock_acquire(&dev->lock);
  struct drm_mode_object *mobj = drm_drm_mode_object_find(dev, q->crtc_id);
  if (!mobj || mobj->type != DRM_MODE_OBJECT_CRTC) {
    spinlock_release(&dev->lock);
    return -2; /* ENOENT */
  }
  if (!((struct drm_crtc *)mobj)->fb) {
    spinlock_release(&dev->lock);
    return -22; /* EINVAL: CRTC off, like Linux vblank_get */
  }
  spinlock_release(&dev->lock);
  uint32_t cur = vblank_sequence();
  uint64_t target = q->sequence;
  if (q->flags & DRM_CRTC_SEQUENCE_RELATIVE)
    target = (uint64_t)cur + (q->sequence & 0x00ffffff);
  if ((q->flags & DRM_CRTC_SEQUENCE_NEXT_ON_MISS) &&
      (int64_t)(target - cur) <= 0)
    target = (uint64_t)cur + 1;
  /* No vblank IRQ exists to arm against, and the boundary clock only
   * moves forward, so deliver the event synchronously with the queued
   * sequence — same approach as WAIT_VBLANK_EVENT above. */
  uint32_t tseq = (uint32_t)target;
  uint32_t sec, usec;
  vblank_timestamp(tseq, &sec, &usec);
  struct drm_event_vblank ev = {0};
  ev.base.type = DRM_EVENT_VBLANK;
  ev.base.length = sizeof(ev);
  ev.user_data = q->user_data;
  ev.tv_sec = sec;
  ev.tv_usec = usec;
  ev.sequence = tseq;
  ev.crtc_id = q->crtc_id;
  ascentdrm_file_send_event(file, &ev, node);
  q->sequence = target;
  return 0;
}

int drm_drm_ioctl(struct vfs_node *node, uint32_t request, uint64_t arg) {
  bool compat_version = request == 0xc0246400U;
  bool compat_unique = request == 0xc0086401U;
  if (compat_version) request = DRM_IOCTL_VERSION;
  if (compat_unique) request = DRM_IOCTL_GET_UNIQUE;
  struct drm_file *file = node_to_file(node);
  struct drm_device *dev = file ? file->dev : NULL;
  if (!dev)
    return -9; /* EBADF */

#if DRM_DEBUG_LOGGING
  klog_debug_puts("[DRM] ioctl request=0x");
  klog_debug_hex32(request);
  klog_debug_puts("\n");
#endif

  if ((request & 0xff00U) == 0x6400U &&
      (request & 0xffU) >= 0x41 && (request & 0xffU) <= 0x4b)
    return virtio_gpu_virgl_ioctl(file, request, arg);

  if (file->is_render && request != DRM_IOCTL_VERSION &&
      request != DRM_IOCTL_GET_CAP && request != DRM_IOCTL_GET_UNIQUE &&
      request != DRM_IOCTL_GEM_CLOSE && request != DRM_IOCTL_PRIME_HANDLE_TO_FD &&
      request != DRM_IOCTL_PRIME_FD_TO_HANDLE)
    return -13;

  switch (request) {

  case DRM_IOCTL_MODE_LIST_LESSEES: {
    if (!arg || !vmm_is_user_addr_range_valid(
                    arg, sizeof(struct drm_mode_list_lessees_uapi)))
      return -14; /* EFAULT */
    struct drm_mode_list_lessees_uapi *list = (void *)arg;
    if (!file->is_master)
      return -13; /* EACCES */
    if (list->pad)
      return -22; /* EINVAL */
    /* Lease creation is unsupported, so there are no lessees to enumerate. */
    list->count_lessees = 0;
    return 0;
  }

  /* ── Version / caps ──────────────────────────────────────────────── */
  case DRM_IOCTL_VERSION:
    return drm_ioctl_version(arg, compat_version);
  case DRM_IOCTL_GET_UNIQUE:
    return drm_ioctl_get_unique(arg, compat_unique);
  case DRM_IOCTL_SET_VERSION: {
    klog_debug_puts("[DRM] SET_VERSION ioctl\n");
    struct drm_set_version *sv = (struct drm_set_version *)arg;
    sv->drm_di_major = 1;
    sv->drm_di_minor = 4;
    sv->drm_dd_major = virtio_gpu_virgl_enabled() ? 0 : 1;
    sv->drm_dd_minor = virtio_gpu_virgl_enabled() ? 1 : 0;
    return 0;
  }
  case DRM_IOCTL_GET_CAP:
    return drm_ioctl_get_cap(arg);
  case 0x4010640D: /* DRM_IOCTL_SET_CLIENT_CAP */
    return drm_ioctl_set_client_cap(file, arg);
  case DRM_IOCTL_SET_MASTER:
    file->is_master = 1;
    return 0;
  case DRM_IOCTL_DROP_MASTER:
    file->is_master = 0;
    return 0;
  case 0x40046411: /* DRM_IOCTL_AUTH_MAGIC */
    return 0;
  case 0x80046402: /* DRM_IOCTL_GET_MAGIC */ {
    uint32_t *magic = (uint32_t *)arg;
    *magic = 0x1234; /* dummy magic */
    return 0;
  }
  case 0x80086406: /* DRM_IOCTL_GET_STATS */
    klog_debug_puts("[DRM] GET_STATS -> ENOTTY\n");
    return -25; /* ENOTTY */
  case DRM_IOCTL_MODE_CREATE_LEASE:
    klog_debug_puts("[DRM] MODE_CREATE_LEASE -> EINVAL\n");
    return -22; /* EINVAL: Leasing not supported on this driver version */

  /* ── Per-client GEM ──────────────────────────────────────────────── */
  case DRM_IOCTL_GEM_CREATE:
    return drm_ioctl_gem_create(file, dev, arg);
  case DRM_IOCTL_GEM_CLOSE: {
    struct drm_gem_free *f = (struct drm_gem_free *)arg;
    ascentdrm_file_gem_release(file, f->handle);
    return 0;
  }
  case DRM_IOCTL_GEM_FREE: {
    struct drm_gem_free *f = (struct drm_gem_free *)arg;
    ascentdrm_file_gem_release(file, f->handle);
    return 0;
  }

  /* ── Dumb buffers (use per-client handle table) ───────────────────── */
  case DRM_IOCTL_MODE_CREATE_DUMB:
    return drm_ioctl_mode_create_dumb(file, dev, arg);
  case DRM_IOCTL_MODE_MAP_DUMB: {
    struct drm_mode_map_dumb *m = (struct drm_mode_map_dumb *)arg;
    struct drm_gem_object *obj = ascentdrm_file_gem_lookup(file, m->handle);
    if (!obj)
      return -2; /* ENOENT */
    m->offset = obj->prime_buffer
        ? 0x2000000000000000ULL | ((uint64_t)obj->handle << 32)
        : ascentdrm_gem_mmap_offset(obj->phys_addr);
    if (!m->offset)
      return -75; /* EOVERFLOW: cannot encode this physical address. */
    return 0;
  }
  case DRM_IOCTL_MODE_DESTROY_DUMB: {
    uint32_t handle = *(uint32_t *)arg;
    ascentdrm_file_gem_release(file, handle);
    return 0;
  }

  /* ── KMS resource queries ────────────────────────────────────────── */
  case DRM_IOCTL_MODE_GETRESOURCES:
    return drm_ioctl_mode_getresources(dev, arg);
  case DRM_IOCTL_MODE_GETPLANERESOURCES:
    return drm_ioctl_mode_getplaneresources(dev, arg);
  case 0xC02064B6: /* DRM_IOCTL_MODE_GETPLANE */
    return drm_ioctl_mode_getplane(dev, arg);
  case DRM_IOCTL_MODE_GETCRTC:
    return drm_ioctl_mode_getcrtc(dev, arg);

  case DRM_IOCTL_MODE_GETENCODER: {
    struct drm_mode_get_encoder *e = (struct drm_mode_get_encoder *)arg;
    spinlock_acquire(&dev->lock);
    struct drm_mode_object *mobj = drm_drm_mode_object_find(dev, e->encoder_id);
    if (!mobj || mobj->type != DRM_MODE_OBJECT_ENCODER) {
      spinlock_release(&dev->lock);
      return -1;
    }
    struct drm_encoder *enc = (struct drm_encoder *)mobj;
    e->encoder_type = enc->encoder_type;
    e->possible_crtcs = enc->possible_crtcs;
    e->possible_clones = 0;
    struct drm_mode_object *obj;
    list_for_each_entry(obj, &dev->kms_objects, list) {
      if (obj->type == DRM_MODE_OBJECT_CRTC &&
          ((struct drm_crtc *)obj)->scanout_id == enc->scanout_id) {
        e->crtc_id = obj->id;
        break;
      }
    }
    spinlock_release(&dev->lock);
    return 0;
  }
  case DRM_IOCTL_MODE_GETCONNECTOR:
    return drm_ioctl_mode_getconnector(dev, arg);

  /* ── Framebuffer management ──────────────────────────────────────── */
  case DRM_IOCTL_MODE_ADDFB:
    return drm_ioctl_mode_addfb(file, dev, arg);
  case DRM_IOCTL_MODE_RMFB: {
    uint32_t fb_id = *(uint32_t *)arg;
    spinlock_acquire(&dev->lock);
    struct drm_mode_object *mobj = drm_drm_mode_object_find(dev, fb_id);
    if (!mobj || mobj->type != DRM_MODE_OBJECT_FB) {
      spinlock_release(&dev->lock);
      return -1;
    }
    ((struct drm_framebuffer *)mobj)->destroying = 1;
    spinlock_release(&dev->lock);
    ascentdrm_framebuffer_free(dev, (struct drm_framebuffer *)mobj);
    return 0;
  }
  case DRM_IOCTL_MODE_CLOSEFB:
    return drm_ioctl_mode_closefb(file, dev, arg);
  case DRM_IOCTL_MODE_ADDFB2:
    /* Full multi-planar path — resolves handles via global gem list */
    return ascentdrm_ioctl_addfb2(file, dev, arg);

  /* ── Legacy modesetting ──────────────────────────────────────────── */
  case DRM_IOCTL_MODE_SETCRTC:
    return drm_ioctl_mode_setcrtc(dev, arg);
  case DRM_IOCTL_MODE_PAGE_FLIP:
    return drm_ioctl_mode_page_flip(file, dev, arg, node);

  /* ── Atomic modesetting ──────────────────────────────────────────── */
  case DRM_IOCTL_MODE_ATOMIC:
    return drm_ioctl_mode_atomic(file, dev, arg, node);
  case DRM_IOCTL_MODE_OBJ_GETPROPERTIES:
    return ascentdrm_ioctl_obj_getprops(dev, arg);
  case DRM_IOCTL_MODE_GETPROPERTY:
    return ascentdrm_ioctl_getproperty(dev, arg);
  case DRM_IOCTL_MODE_OBJ_SETPROPERTY:
    /* Legacy (non-atomic) KMS clients such as Muffin set connector DPMS
     * through drmModeObjectSetProperty. The handler existed but was never
     * dispatched, so every call failed with ENOTTY. */
    if (!arg || !vmm_is_user_addr_range_valid(arg, 24))
      return -14;
    return ascentdrm_ioctl_obj_setproperty(dev, arg);
  case DRM_IOCTL_MODE_SETPROPERTY:
    return 0; /* stub */
  case DRM_IOCTL_MODE_DIRTYFB:
  case DRM_IOCTL_MODE_DIRTYFB_LEGACY: {
    struct drm_mode_fb_dirty_cmd *dirty = (void *)arg;
    return drm_dirtyfb(dev, dirty);
  }
  case DRM_IOCTL_MODE_CREATEPROPBLOB:
    return drm_ioctl_mode_createpropblob(dev, arg);
  case DRM_IOCTL_MODE_DESTROYPROPBLOB: {
    struct drm_mode_destroy_blob *b = (struct drm_mode_destroy_blob *)arg;
    ascentdrm_blob_destroy(dev, b->blob_id);
    return 0;
  }

  /* ── GEM PRIME / DMA-buf ─────────────────────────────────────────── */
  case DRM_IOCTL_PRIME_HANDLE_TO_FD:
    return drm_ioctl_prime_handle_to_fd(file, dev, arg);
  case DRM_IOCTL_PRIME_FD_TO_HANDLE: {
    struct drm_prime_handle *p = (struct drm_prime_handle *)arg;
    if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(*p)))
      return -14;
    return ascentdrm_prime_import(file, p->fd, &p->handle);
  }

  case DRM_IOCTL_WAIT_VBLANK:
    return drm_ioctl_wait_vblank(file, arg, request, node);

  case DRM_IOCTL_CRTC_GET_SEQUENCE:
    return drm_ioctl_crtc_get_sequence(dev, arg);

  case DRM_IOCTL_CRTC_QUEUE_SEQUENCE:
    return drm_ioctl_crtc_queue_sequence(file, dev, arg, node);

  case DRM_IOCTL_MODE_CURSOR: {
    struct drm_mode_cursor *cur = (struct drm_mode_cursor *)arg;
    struct drm_mode_cursor2 cur2 = {
        .flags = cur->flags, .crtc_id = cur->crtc_id,
        .x = cur->x, .y = cur->y, .width = cur->width,
        .height = cur->height, .handle = cur->handle,
    };
    return ascentdrm_ioctl_legacy_cursor(file, dev, &cur2);
  }
  case DRM_IOCTL_MODE_CURSOR2:
    return ascentdrm_ioctl_legacy_cursor(file, dev, (struct drm_mode_cursor2 *)arg);

  case DRM_IOCTL_MODE_GETGAMMA:
  case DRM_IOCTL_MODE_SETGAMMA:
    return 0; /* stub */
  default: {
    klog_debug_puts("[DRM] unknown ioctl request=0x");
    klog_debug_hex32(request);
    klog_debug_puts("\n");
    return -25; /* ENOTTY */
  }
  }
}
