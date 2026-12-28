#include "drm_internal.h"

uint64_t ascentdrm_gem_mmap_offset(uint64_t phys) {
  struct thread *t = sched_get_current();
  if (t && t->mm && t->mm->compat32) {
    if (phys >= DRM_GEM_MMAP_COMPAT_TAG)
      return 0;
    return phys | DRM_GEM_MMAP_COMPAT_TAG;
  }
  return phys | DRM_GEM_MMAP_TAG;
}

/* vrefresh is a userspace convenience field, often zero or stale. KMS
 * timing comes from the pixel clock (kHz), totals, and scan flags. */
static uint32_t drm_mode_refresh_hz(const struct drm_mode_modeinfo *mode) {
  if (!mode->clock || !mode->htotal || !mode->vtotal)
    return mode->vrefresh;
  uint64_t numerator = (uint64_t)mode->clock * 1000;
  uint64_t denominator = (uint64_t)mode->htotal * mode->vtotal;
  if (mode->flags & (1U << 4)) /* DRM_MODE_FLAG_INTERLACE */
    numerator *= 2;
  if (mode->flags & (1U << 5)) /* DRM_MODE_FLAG_DBLSCAN */
    denominator *= 2;
  if (mode->vscan > 1)
    denominator *= mode->vscan;
  return (uint32_t)((numerator + denominator / 2) / denominator);
}

void ascentdrm_crtc_set_mode(struct drm_crtc *crtc,
                            const struct drm_mode_modeinfo *mode) {
  crtc->mode_set = true;
  crtc->mode_valid = mode != NULL;
  if (mode) {
    crtc->mode = *mode;
    crtc->mode.vrefresh = drm_mode_refresh_hz(&crtc->mode);
  } else
    memset(&crtc->mode, 0, sizeof(crtc->mode));
}

_Static_assert(sizeof(struct drm_mode_list_lessees_uapi) == 16,
               "DRM list lessees UAPI size");

struct drm_device global_ascentdrm_dev;
struct drm_stats drm_perf_stats;

/* The DRM client allocates its own framebuffers, but this backend blits the
 * damaged regions into the same scanout buffer the framebuffer console owns
 * (fb_get_base()).  Until a client actually takes the display over, kernel
 * messages are still expected there; the first real modeset/flip is the point
 * where console painting must stop, or every later klog line lands on top of
 * the graphics client's pixels. */
void drm_console_takeover(void) {
  if (fb_get_kd_mode() == KD_GRAPHICS)
    return;
  /* Flush whatever the console already rendered, then hand the scanout over.
   * Wiping the stale boot log gives the client a clean black screen instead
   * of console text showing through wherever the client has not painted. */
  fb_set_kd_mode(KD_GRAPHICS);
  fb_clear(0x00000000u);
}

void ascentdrm_console_takeover(void) {
  drm_console_takeover();
}

void ascentdrm_stats_snapshot(struct drm_stats *out) {
  if (!out)
    return;
  spinlock_acquire(&global_ascentdrm_dev.lock);
  *out = drm_perf_stats;
  spinlock_release(&global_ascentdrm_dev.lock);
}

/* ── virtio-gpu hook pointers (NULL = use Limine software blit) ──────────── */
drm_commit_damage_fn_t g_ascent_drm_commit_damage_fn = NULL;

drm_pageflip_fn_t g_ascent_drm_pageflip_fn = NULL;
drm_async_flip_fn_t drm_async_flip;

void ascentdrm_register_async_flip(drm_async_flip_fn_t submit) {
  drm_async_flip = submit;
}

drm_cursor_fn_t g_ascent_drm_cursor_fn = NULL;

void ascentdrm_register_cursor_backend(drm_cursor_fn_t cursor) {
  g_ascent_drm_cursor_fn = cursor;
}

drm_create_dumb_fn_t g_ascent_drm_create_dumb_fn = NULL;
drm_set_fb_fn_t g_ascent_drm_set_fb_fn = NULL;

drm_get_modes_fn_t g_ascent_drm_get_modes_fn = NULL;

void ascentdrm_register_scanout_backend(drm_create_dumb_fn_t create_dumb,
                                  drm_commit_damage_fn_t commit_damage,
                                  drm_get_modes_fn_t get_modes,
                                  drm_pageflip_fn_t pageflip) {
  g_ascent_drm_create_dumb_fn = create_dumb;
  g_ascent_drm_commit_damage_fn = commit_damage;
  g_ascent_drm_get_modes_fn = get_modes;
  g_ascent_drm_pageflip_fn = pageflip;
}

struct drm_mode_object *drm_drm_mode_object_find(struct drm_device *dev,
                                                    uint32_t id) {
  struct drm_mode_object *obj;
  list_for_each_entry(obj, &dev->kms_objects, list) {
    if (obj->id == id &&
        !(obj->type == DRM_MODE_OBJECT_FB &&
          ((struct drm_framebuffer *)obj)->destroying))
      return obj;
  }
  return NULL;
}

/* ── Per-client open / close ─────────────────────────────────────────────── */

/*
 * drm_open is called by vfs_open() on the per-client clone node.
 * The clone's device pointer is already set to the drm_file by drm_dri_finddir.
 */
void drm_drm_open(struct vfs_node *node) {
  /* Per-client DRM nodes use normal VFS fd reference counting. */
  (void)node;
}

void drm_close(struct vfs_node *node) {
  struct drm_file *file = node_to_file(node);
  if (file)
    ascentdrm_file_free(file);
  /* node itself is freed by vfs_close since it's non-persistent */
}

/* ── Display Commit (Software Blit) ─────────────────────────────────────── */
bool drm_cursor_damage_rect(const struct drm_plane *cursor,
                                   struct drm_clip_rect *clip) {
  if (!cursor || !cursor->fb || !clip)
    return false;

  int64_t x1 = (int64_t)cursor->crtc_x - cursor->hotspot_x;
  int64_t y1 = (int64_t)cursor->crtc_y - cursor->hotspot_y;
  uint32_t width = cursor->crtc_w ? cursor->crtc_w : cursor->fb->width;
  uint32_t height = cursor->crtc_h ? cursor->crtc_h : cursor->fb->height;
  int64_t x2 = x1 + width;
  int64_t y2 = y1 + height;

  if (x2 <= 0 || y2 <= 0 || x1 >= UINT16_MAX || y1 >= UINT16_MAX)
    return false;
  if (x1 < 0)
    x1 = 0;
  if (y1 < 0)
    y1 = 0;
  if (x2 > UINT16_MAX)
    x2 = UINT16_MAX;
  if (y2 > UINT16_MAX)
    y2 = UINT16_MAX;
  if (x2 <= x1 || y2 <= y1)
    return false;

  clip->x1 = (uint16_t)x1;
  clip->y1 = (uint16_t)y1;
  clip->x2 = (uint16_t)x2;
  clip->y2 = (uint16_t)y2;
  return true;
}

/* Merge one DIRTYFB clip into the framebuffer's pending damage list.  Keeping
 * the clips distinct instead of collapsing them into a bounding box lets the
 * software blit skip the gaps between them: a compositor repainting two
 * distant windows used to copy the whole union between them.  A clip already
 * covered by an earlier one is dropped; when the list is full the new clip is
 * folded into the nearest existing one, so over-fragmented damage degrades
 * gradually instead of turning into one huge box. */
void drm_damage_add(struct drm_framebuffer *fb,
                           const struct drm_clip_rect *clip) {
  if (clip->x2 <= clip->x1 || clip->y2 <= clip->y1)
    return;

  for (uint32_t i = 0; i < fb->pending_damage_count; i++) {
    const struct drm_clip_rect *c = &fb->pending_damage[i];
    if (clip->x1 >= c->x1 && clip->y1 >= c->y1 &&
        clip->x2 <= c->x2 && clip->y2 <= c->y2)
      return; /* already covered */
  }

  if (fb->pending_damage_count >= DRM_MAX_DAMAGE_CLIPS) {
    uint32_t best = 0;
    uint64_t best_dist = UINT64_MAX;
    for (uint32_t i = 0; i < fb->pending_damage_count; i++) {
      const struct drm_clip_rect *c = &fb->pending_damage[i];
      uint64_t dx = 0, dy = 0;
      if (clip->x2 <= c->x1) dx = (uint64_t)c->x1 - clip->x2;
      else if (c->x2 <= clip->x1) dx = (uint64_t)clip->x1 - c->x2;
      if (clip->y2 <= c->y1) dy = (uint64_t)c->y1 - clip->y2;
      else if (c->y2 <= clip->y1) dy = (uint64_t)clip->y1 - c->y2;
      uint64_t dist = dx + dy;
      if (dist < best_dist) {
        best_dist = dist;
        best = i;
      }
      if (!dist)
        break;
    }
    struct drm_clip_rect *c = &fb->pending_damage[best];
    if (clip->x1 < c->x1) c->x1 = clip->x1;
    if (clip->y1 < c->y1) c->y1 = clip->y1;
    if (clip->x2 > c->x2) c->x2 = clip->x2;
    if (clip->y2 > c->y2) c->y2 = clip->y2;
    fb->pending_damage_valid = 1;
    return;
  }

  fb->pending_damage[fb->pending_damage_count++] = *clip;
  fb->pending_damage_valid = 1;
}

/* Copy the damaged rectangles of a write-back framebuffer into the scanout.
 * Spans are unioned per scanline so overlapping clips write each pixel once.
 * A single rectangle takes a direct path: full-width damage becomes one
 * linear copy and anything else walks its rows without rebuilding the span
 * set (this is the common case - a window repaint or a cursor move).
 * Returns the number of bytes written; the caller owns the sfence. */
uint64_t drm_blit_damage(uint8_t *dst, uint32_t dst_pitch,
                                const uint8_t *src, uint32_t src_pitch,
                                uint32_t width, uint32_t height, uint32_t cpp,
                                const struct drm_clip_rect *clips,
                                uint32_t num_clips) {
  uint64_t copied = 0;

  if (!dst || !src || !cpp)
    return 0;

  if (num_clips == 1) {
    uint32_t x1 = clips[0].x1, y1 = clips[0].y1;
    uint32_t x2 = clips[0].x2, y2 = clips[0].y2;
    if (x2 > width) x2 = width;
    if (y2 > height) y2 = height;
    if (x1 >= x2 || y1 >= y2)
      return 0;

    size_t xoff = (size_t)x1 * cpp;
    if (xoff >= dst_pitch || xoff >= src_pitch)
      return 0;
    size_t row_bytes = (size_t)(x2 - x1) * cpp;
    if (row_bytes > dst_pitch - xoff)
      row_bytes = dst_pitch - xoff;
    if (row_bytes > src_pitch - xoff)
      row_bytes = src_pitch - xoff;
    if (!row_bytes)
      return 0;

    uint8_t *d = dst + (size_t)y1 * dst_pitch + xoff;
    const uint8_t *s = src + (size_t)y1 * src_pitch + xoff;
    if (x1 == 0 && dst_pitch == src_pitch && row_bytes >= dst_pitch) {
      size_t bytes = (size_t)dst_pitch * (y2 - y1);
      memcpy_to_wc(d, s, bytes);
      return bytes;
    }
    for (uint32_t y = y1; y < y2; y++) {
      memcpy_to_wc(d, s, row_bytes);
      d += dst_pitch;
      s += src_pitch;
    }
    return (uint64_t)row_bytes * (y2 - y1);
  }

  struct drm_damage_span { uint32_t x1, x2; };
  struct drm_damage_span spans[64];
  uint32_t damage_y1 = height, damage_y2 = 0;
  for (uint32_t i = 0; i < num_clips; i++) {
    uint32_t y1 = clips[i].y1;
    uint32_t y2 = clips[i].y2;
    if (y1 > height) y1 = height;
    if (y2 > height) y2 = height;
    if (y2 <= y1)
      continue;
    if (y1 < damage_y1) damage_y1 = y1;
    if (y2 > damage_y2) damage_y2 = y2;
  }

  /* Build a union of the damage on each scanline.  Xorg can send
   * overlapping clips; copying each rectangle independently writes those
   * pixels to the WC scanout more than once. */
  for (uint32_t y = damage_y1; y < damage_y2; y++) {
    uint32_t span_count = 0;
    for (uint32_t i = 0; i < num_clips; i++) {
      if (y < clips[i].y1 || y >= clips[i].y2)
        continue;
      uint32_t x1 = clips[i].x1;
      uint32_t x2 = clips[i].x2;
      if (x1 > width) x1 = width;
      if (x2 > width) x2 = width;
      if (x2 <= x1)
        continue;

      uint32_t pos = 0;
      while (pos < span_count && spans[pos].x2 < x1)
        pos++;
      uint32_t end = pos;
      while (end < span_count && spans[end].x1 <= x2) {
        if (spans[end].x1 < x1) x1 = spans[end].x1;
        if (spans[end].x2 > x2) x2 = spans[end].x2;
        end++;
      }

      if (end > pos) {
        spans[pos].x1 = x1;
        spans[pos].x2 = x2;
        uint32_t remove = end - pos - 1;
        for (uint32_t j = end; j < span_count; j++)
          spans[j - remove] = spans[j];
        span_count -= remove;
      } else if (span_count < 64) {
        for (uint32_t j = span_count; j > pos; j--)
          spans[j] = spans[j - 1];
        spans[pos].x1 = x1;
        spans[pos].x2 = x2;
        span_count++;
      } else {
        /* Pathological fragmentation: one bounding span still avoids a
         * full-height framebuffer copy. */
        uint32_t bx1 = x1, bx2 = x2;
        for (uint32_t j = 0; j < span_count; j++) {
          if (spans[j].x1 < bx1) bx1 = spans[j].x1;
          if (spans[j].x2 > bx2) bx2 = spans[j].x2;
        }
        spans[0].x1 = bx1;
        spans[0].x2 = bx2;
        span_count = 1;
      }
    }

    for (uint32_t i = 0; i < span_count; i++) {
      size_t xoff = (size_t)spans[i].x1 * cpp;
      if (xoff >= dst_pitch || xoff >= src_pitch)
        continue;
      size_t line_bytes = (size_t)(spans[i].x2 - spans[i].x1) * cpp;
      if (line_bytes > dst_pitch - xoff)
        line_bytes = dst_pitch - xoff;
      if (line_bytes > src_pitch - xoff)
        line_bytes = src_pitch - xoff;
      if (!line_bytes)
        continue;
      memcpy_to_wc(dst + (size_t)y * dst_pitch + xoff,
                   src + (size_t)y * src_pitch + xoff, line_bytes);
      copied += line_bytes;
    }
  }

  return copied;
}

/* Boot-time verification of the damage planner, enabled with
 * `drm_selftest=1` on the kernel command line.  It drives drm_blit_damage()
 * over kmalloc'd WB buffers and checks that exactly the damaged pixels are
 * copied: the multi-rectangle case is what a bounding-box upload used to get
 * wrong (it also touched the gap between the rectangles), and the overlap
 * case checks the per-scanline span union. */
void ascentdrm_damage_selftest(void) {
  extern const char *kernel_boot_cmdline;
  if (!kernel_boot_cmdline || !strstr(kernel_boot_cmdline, "drm_selftest"))
    return;

  const uint32_t W = 64, H = 32, CPP = 4;
  const uint32_t pitch = W * CPP;
  const uint32_t sentinel = 0xA5A5A5A5u;
  uint32_t *src = kmalloc((size_t)pitch * H);
  uint32_t *dst = kmalloc((size_t)pitch * H);
  bool ok = true;

  if (!src || !dst) {
    kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
              " DRM damage selftest: allocation failed\n"));
    if (src) kfree(src);
    if (dst) kfree(dst);
    return;
  }

  for (uint32_t i = 0; i < W * H; i++)
    src[i] = 0x11000000u | i;

  /* 1. Two distant rectangles: the gap between them must stay untouched. */
  for (uint32_t i = 0; i < W * H; i++)
    dst[i] = sentinel;
  struct drm_clip_rect far_clips[2] = {
      { .x1 = 0, .y1 = 0, .x2 = 16, .y2 = 8 },
      { .x1 = 48, .y1 = 24, .x2 = 64, .y2 = 32 },
  };
  uint64_t bytes = drm_blit_damage((uint8_t *)dst, pitch,
                                   (const uint8_t *)src, pitch, W, H, CPP,
                                   far_clips, 2);
  __asm__ volatile("sfence" ::: "memory");
  if (bytes != (uint64_t)(16 * 8 + 16 * 8) * CPP)
    ok = false;
  for (uint32_t y = 0; y < H; y++) {
    for (uint32_t x = 0; x < W; x++) {
      bool damaged = (x < 16 && y < 8) || (x >= 48 && y >= 24);
      uint32_t expect = damaged ? src[y * W + x] : sentinel;
      if (dst[y * W + x] != expect)
        ok = false;
    }
  }

  /* 2. Overlapping rectangles: unioned per scanline, no double writes.
   * Row bands: 0-7 -> x[0,32), 8-15 -> x[0,48), 16-23 -> x[16,48). */
  for (uint32_t i = 0; i < W * H; i++)
    dst[i] = sentinel;
  struct drm_clip_rect overlap_clips[2] = {
      { .x1 = 0, .y1 = 0, .x2 = 32, .y2 = 16 },
      { .x1 = 16, .y1 = 8, .x2 = 48, .y2 = 24 },
  };
  bytes = drm_blit_damage((uint8_t *)dst, pitch, (const uint8_t *)src, pitch,
                          W, H, CPP, overlap_clips, 2);
  __asm__ volatile("sfence" ::: "memory");
  if (bytes != (uint64_t)(8 * 32 + 8 * 48 + 8 * 32) * CPP)
    ok = false;
  for (uint32_t y = 0; y < H; y++) {
    for (uint32_t x = 0; x < W; x++) {
      bool damaged = (y < 8)                    ? (x < 32)
                     : (y < 16)                 ? (x < 48)
                     : (y < 24)                 ? (x >= 16 && x < 48)
                                                : false;
      uint32_t expect = damaged ? src[y * W + x] : sentinel;
      if (dst[y * W + x] != expect)
        ok = false;
    }
  }

  /* 3. Single rectangle: the fast path, including a full-width bulk copy. */
  for (uint32_t i = 0; i < W * H; i++)
    dst[i] = sentinel;
  struct drm_clip_rect full_clip = { .x1 = 0, .y1 = 4, .x2 = W, .y2 = 12 };
  bytes = drm_blit_damage((uint8_t *)dst, pitch, (const uint8_t *)src, pitch,
                          W, H, CPP, &full_clip, 1);
  __asm__ volatile("sfence" ::: "memory");
  if (bytes != (uint64_t)pitch * 8)
    ok = false;
  for (uint32_t y = 0; y < H; y++) {
    for (uint32_t x = 0; x < W; x++) {
      uint32_t expect = (y >= 4 && y < 12) ? src[y * W + x] : sentinel;
      if (dst[y * W + x] != expect)
        ok = false;
    }
  }

  /* 4. Clip merging: contained clips are dropped; past the cap the nearest
   * pair merges, and the stored union must still cover every added clip. */
  struct drm_framebuffer fb;
  memset(&fb, 0, sizeof(fb));
  struct drm_clip_rect a = { .x1 = 0, .y1 = 0, .x2 = 10, .y2 = 10 };
  struct drm_clip_rect b = { .x1 = 5, .y1 = 5, .x2 = 15, .y2 = 15 };
  struct drm_clip_rect inner = { .x1 = 1, .y1 = 1, .x2 = 9, .y2 = 9 };
  drm_damage_add(&fb, &a);
  drm_damage_add(&fb, &b);
  drm_damage_add(&fb, &inner);
  if (!fb.pending_damage_valid || fb.pending_damage_count != 2)
    ok = false;

  uint32_t union_x1 = 0, union_y1 = 0, union_x2 = 15, union_y2 = 15;
  for (uint32_t i = 0; i < DRM_MAX_DAMAGE_CLIPS + 20; i++) {
    struct drm_clip_rect c = {
        .x1 = (uint16_t)(i * 3), .y1 = (uint16_t)(i % 7),
        .x2 = (uint16_t)(i * 3 + 2), .y2 = (uint16_t)(i % 7 + 2) };
    drm_damage_add(&fb, &c);
    if (c.x1 < union_x1) union_x1 = c.x1;
    if (c.y1 < union_y1) union_y1 = c.y1;
    if (c.x2 > union_x2) union_x2 = c.x2;
    if (c.y2 > union_y2) union_y2 = c.y2;
  }
  if (fb.pending_damage_count != DRM_MAX_DAMAGE_CLIPS ||
      !fb.pending_damage_valid)
    ok = false;
  uint32_t bx1 = UINT16_MAX, by1 = UINT16_MAX, bx2 = 0, by2 = 0;
  for (uint32_t i = 0; i < fb.pending_damage_count; i++) {
    const struct drm_clip_rect *c = &fb.pending_damage[i];
    if (c->x2 <= c->x1 || c->y2 <= c->y1)
      ok = false;
    if (c->x1 < bx1) bx1 = c->x1;
    if (c->y1 < by1) by1 = c->y1;
    if (c->x2 > bx2) bx2 = c->x2;
    if (c->y2 > by2) by2 = c->y2;
  }
  if (bx1 > union_x1 || by1 > union_y1 || bx2 < union_x2 || by2 < union_y2)
    ok = false;

  kprintf("%s", (ok ? KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                 " DRM damage planner selftest: rects, overlap, fast path, merge\n"
               : KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                 " DRM damage planner selftest FAILED\n"));
  kfree(src);
  kfree(dst);
}
