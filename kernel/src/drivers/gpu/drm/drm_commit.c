#include "drm_internal.h"

static bool drm_damage_intersects(const struct drm_clip_rect *a,
                                  const struct drm_clip_rect *b) {
  return a->x1 <= b->x2 && b->x1 <= a->x2 &&
         a->y1 <= b->y2 && b->y1 <= a->y2;
}

void drm_sync_cursor_backend(struct drm_device *dev, uint32_t flags,
                                    uint32_t target_crtc) {
  if (!g_ascent_drm_cursor_fn || !dev)
    return;
  struct cursor_state {
    uint32_t crtc_id, width, height, pitch;
    int32_t x, y, hot_x, hot_y;
    struct drm_gem_object *gem;
  } states[VIRTIO_GPU_MAX_SCANOUTS] = {0};
  uint32_t count = 0;
  spinlock_acquire(&dev->lock);
  struct drm_mode_object *obj;
  list_for_each_entry(obj, &dev->kms_objects, list) {
    if (obj->type != DRM_MODE_OBJECT_CRTC ||
        (target_crtc && obj->id != target_crtc))
      continue;
    if (count == VIRTIO_GPU_MAX_SCANOUTS)
      break;
    struct drm_crtc *crtc = (struct drm_crtc *)obj;
    struct drm_plane *cursor = crtc->cursor;
    struct cursor_state *state = &states[count++];
    state->crtc_id = obj->id;
    if (!cursor)
      continue;
    state->x = cursor->crtc_x;
    state->y = cursor->crtc_y;
    state->hot_x = cursor->hotspot_x;
    state->hot_y = cursor->hotspot_y;
    state->width = cursor->crtc_w;
    state->height = cursor->crtc_h;
    if (cursor->fb) {
      state->gem = cursor->fb->gem_obj;
      state->pitch = cursor->fb->pitch;
      if (!state->width) state->width = cursor->fb->width;
      if (!state->height) state->height = cursor->fb->height;
      if (state->gem) ascentdrm_gem_get(state->gem);
    }
  }
  spinlock_release(&dev->lock);
  for (uint32_t i = 0; i < count; i++) {
    struct cursor_state *state = &states[i];
    g_ascent_drm_cursor_fn(state->crtc_id, state->gem, state->width,
                          state->height, state->pitch, state->x, state->y,
                          state->hot_x, state->hot_y, flags);
    if (state->gem && ascentdrm_gem_put_last(state->gem))
      ascentdrm_gem_object_free(state->gem->dev, state->gem);
  }
}

void ascentdrm_cursor_reset(struct drm_device *dev) {
  struct drm_framebuffer *old[VIRTIO_GPU_MAX_SCANOUTS] = {0};
  uint32_t count = 0;
  spinlock_acquire(&dev->lock);
  struct drm_mode_object *obj;
  list_for_each_entry(obj, &dev->kms_objects, list) {
    if (obj->type != DRM_MODE_OBJECT_CRTC)
      continue;
    struct drm_crtc *crtc = (struct drm_crtc *)obj;
    if (crtc->cursor) crtc->cursor->fb = NULL;
    if (crtc->legacy_cursor_fb && count < VIRTIO_GPU_MAX_SCANOUTS) {
      old[count++] = crtc->legacy_cursor_fb;
      crtc->legacy_cursor_fb = NULL;
    }
  }
  spinlock_release(&dev->lock);
  drm_sync_cursor_backend(dev, DRM_MODE_CURSOR_BO, 0);
  for (uint32_t i = 0; i < count; i++) {
    struct drm_gem_object *gem = old[i]->gem_obj;
    if (gem && ascentdrm_gem_put_last(gem))
      ascentdrm_gem_object_free(gem->dev, gem);
    kfree(old[i]);
  }
}

static void drm_commit_cursor_damage(struct drm_device *dev,
                                     const struct drm_clip_rect *old_damage,
                                     bool have_old_damage,
                                     const struct drm_clip_rect *new_damage,
                                     bool have_new_damage) {
  if (g_ascent_drm_cursor_fn) return;
  struct drm_clip_rect clips[2];
  uint32_t count = 0;

  if (have_old_damage)
    clips[count++] = *old_damage;
  if (have_new_damage) {
    if (count && drm_damage_intersects(&clips[0], new_damage)) {
      if (new_damage->x1 < clips[0].x1) clips[0].x1 = new_damage->x1;
      if (new_damage->y1 < clips[0].y1) clips[0].y1 = new_damage->y1;
      if (new_damage->x2 > clips[0].x2) clips[0].x2 = new_damage->x2;
      if (new_damage->y2 > clips[0].y2) clips[0].y2 = new_damage->y2;
    } else {
      clips[count++] = *new_damage;
    }
  }

  if (count)
    drm_commit_damage(dev, clips, count, 0);
}

int ascentdrm_ioctl_legacy_cursor(struct drm_file *file, struct drm_device *dev,
                             const struct drm_mode_cursor2 *cur) {
  uint32_t flags = cur->flags;
  struct drm_framebuffer *new_fb = NULL, *old_fb = NULL;
  struct drm_clip_rect old_damage = {0}, new_damage = {0};
  bool have_old_damage, have_new_damage;
  int ret = 0;

  if (!flags || (flags & ~(DRM_MODE_CURSOR_BO | DRM_MODE_CURSOR_MOVE)))
    return -22;
  /* The fallback console blitter can compose cursors itself. An external
   * scanout backend must explicitly provide cursor support: accepting an
   * invisible cursor prevents Xorg from falling back to software rendering. */
  if (g_ascent_drm_commit_damage_fn && !g_ascent_drm_cursor_fn)
    return -6; /* ENXIO: no hardware cursor */
  if ((flags & DRM_MODE_CURSOR_BO) && cur->handle) {
    if (!cur->width || !cur->height || cur->width > 64 || cur->height > 64 ||
        cur->hot_x < 0 || cur->hot_y < 0 ||
        (uint32_t)cur->hot_x >= cur->width || (uint32_t)cur->hot_y >= cur->height)
      return -22;
    struct drm_gem_object *gem = ascentdrm_file_gem_lookup_get(file, cur->handle);
    if (!gem)
      return -2;
    if (!gem->virt_addr || (uint64_t)cur->width * cur->height * 4 > gem->size) {
      ret = -22;
    } else {
      new_fb = kcalloc(1, sizeof(*new_fb));
      if (!new_fb) ret = -12;
    }
    if (ret) {
      if (ascentdrm_gem_put_last(gem)) ascentdrm_gem_object_free(gem->dev, gem);
      return ret;
    }
    new_fb->width = cur->width;
    new_fb->height = cur->height;
    new_fb->pitch = cur->width * 4;
    new_fb->bpp = 32;
    new_fb->pixel_format = 0x34325241; /* ARGB8888 */
    new_fb->gem_obj = gem; /* retain the reference until replace/hide */
  }

  spinlock_acquire(&dev->lock);
  struct drm_mode_object *obj = drm_drm_mode_object_find(dev, cur->crtc_id);
  if (!obj || obj->type != DRM_MODE_OBJECT_CRTC) {
    ret = -2;
    goto unlock;
  }
  struct drm_crtc *crtc = (struct drm_crtc *)obj;
  struct drm_plane *cursor = crtc->cursor;
  if (!cursor) {
    ret = -6;
    goto unlock;
  }
  have_old_damage = drm_cursor_damage_rect(cursor, &old_damage);
  if (flags & DRM_MODE_CURSOR_MOVE) {
    cursor->crtc_x = cur->x;
    cursor->crtc_y = cur->y;
  }
  if (flags & DRM_MODE_CURSOR_BO) {
    old_fb = crtc->legacy_cursor_fb;
    crtc->legacy_cursor_fb = new_fb;
    cursor->fb = new_fb;
    cursor->crtc_w = new_fb ? new_fb->width : 0;
    cursor->crtc_h = new_fb ? new_fb->height : 0;
    cursor->src_x = cursor->src_y = 0;
    cursor->src_w = cursor->crtc_w << 16;
    cursor->src_h = cursor->crtc_h << 16;
    cursor->hotspot_x = cur->hot_x;
    cursor->hotspot_y = cur->hot_y;
  }
  have_new_damage = drm_cursor_damage_rect(cursor, &new_damage);
unlock:
  spinlock_release(&dev->lock);
  if (!ret) {
    drm_sync_cursor_backend(dev, flags, cur->crtc_id);
    drm_commit_cursor_damage(dev, &old_damage, have_old_damage,
                             &new_damage, have_new_damage);
  } else {
    old_fb = new_fb;
  }
  if (old_fb) {
    struct drm_gem_object *gem = old_fb->gem_obj;
    if (ascentdrm_gem_put_last(gem)) ascentdrm_gem_object_free(gem->dev, gem);
    kfree(old_fb);
  }
  return ret;
}

/* PAGE_FLIP has no damage payload. DIRTYFB may have described changes to a
 * back buffer before it became active, so consume that cached damage here.
 * A buffer that has never been scanned out remains a full upload: the host
 * has no valid contents for it yet. */
void drm_commit_flipped_crtc(struct drm_device *dev, uint32_t crtc_id) {
  struct drm_clip_rect clips[DRM_MAX_DAMAGE_CLIPS];
  uint32_t count = 0;

  spinlock_acquire(&dev->lock);
  struct drm_mode_object *obj = drm_drm_mode_object_find(dev, crtc_id);
  if (obj && obj->type == DRM_MODE_OBJECT_CRTC) {
    struct drm_crtc *crtc = (struct drm_crtc *)obj;
    struct drm_framebuffer *fb = crtc->fb;
    if (fb) {
      if (fb->scanout_valid && fb->pending_damage_valid) {
        count = fb->pending_damage_count;
        if (count > DRM_MAX_DAMAGE_CLIPS)
          count = DRM_MAX_DAMAGE_CLIPS;
        for (uint32_t i = 0; i < count; i++)
          clips[i] = fb->pending_damage[i];
      }
      fb->pending_damage_valid = 0;
      fb->pending_damage_count = 0;
      fb->scanout_valid = 1;
    }
  }
  spinlock_release(&dev->lock);

  drm_commit_damage(dev, count ? clips : NULL, count, crtc_id);
}

/* Store legacy damage on the framebuffer. If it is already visible, submit
 * it immediately; otherwise PAGE_FLIP will submit it when that buffer is
 * selected. */
static bool drm_dirtyfb_seen_damage;

int drm_dirtyfb(struct drm_device *dev,
                       const struct drm_mode_fb_dirty_cmd *dirty) {
  if (!dirty)
    return -14;
  if (dirty->num_clips > 4096)
    return -22;

  bool have_damage = false;

  spinlock_acquire(&dev->lock);
  struct drm_mode_object *obj = drm_drm_mode_object_find(dev, dirty->fb_id);
  if (!obj || obj->type != DRM_MODE_OBJECT_FB) {
    spinlock_release(&dev->lock);
    return -2;
  }
  struct drm_framebuffer *fb = (struct drm_framebuffer *)obj;

  if (dirty->num_clips && dirty->clips_ptr) {
    const struct drm_clip_rect *clips =
        (const struct drm_clip_rect *)dirty->clips_ptr;
    for (uint32_t i = 0; i < dirty->num_clips; i++) {
      struct drm_clip_rect clip = clips[i];
      if (clip.x1 > fb->width) clip.x1 = fb->width;
      if (clip.x2 > fb->width) clip.x2 = fb->width;
      if (clip.y1 > fb->height) clip.y1 = fb->height;
      if (clip.y2 > fb->height) clip.y2 = fb->height;
      if (clip.x2 <= clip.x1 || clip.y2 <= clip.y1)
        continue;
      drm_damage_add(fb, &clip);
      have_damage = true;
    }
  }

  bool active = false;
  struct drm_mode_object *iter;
  list_for_each_entry(iter, &dev->kms_objects, list) {
    if (iter->type == DRM_MODE_OBJECT_CRTC &&
        ((struct drm_crtc *)iter)->fb == fb) {
      active = true;
      break;
    }
  }

  struct drm_clip_rect commit_clips[DRM_MAX_DAMAGE_CLIPS];
  uint32_t commit_count = 0;
  bool announce_damage;
  if (active) {
    if (have_damage) {
      commit_count = fb->pending_damage_count;
      if (commit_count > DRM_MAX_DAMAGE_CLIPS)
        commit_count = DRM_MAX_DAMAGE_CLIPS;
      for (uint32_t i = 0; i < commit_count; i++)
        commit_clips[i] = fb->pending_damage[i];
    }
    /* An empty or malformed DIRTYFB is conservatively a full update; do not
     * let a region from an earlier frame turn its following flip into a
     * partial upload. */
    fb->pending_damage_valid = 0;
    fb->pending_damage_count = 0;
    fb->scanout_valid = 1;
  }
  /* One line the first time a compositor actually reports damage, so a boot
   * log shows whether the dirty path is live at all. */
  announce_damage = have_damage && !drm_dirtyfb_seen_damage;
  drm_dirtyfb_seen_damage = drm_dirtyfb_seen_damage || have_damage;
  spinlock_release(&dev->lock);

  if (announce_damage)
    kprintf("%s", ("[DRM] DIRTYFB damage tracking active\n"));

  if (active)
    drm_commit_damage(dev, commit_count ? commit_clips : NULL, commit_count,
                      dirty->fb_id);
  return 0;
}
