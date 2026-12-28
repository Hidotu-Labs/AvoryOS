#include "drm_internal.h"

static inline uint64_t drm_read_cycles(void) {
  uint32_t lo, hi;
  __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
  return ((uint64_t)hi << 32) | lo;
}

/* Time the damage blit on the real scanout for the patterns a compositor
 * produces, enabled with `drm_bench=1`.  The two-window case is printed twice
 * - once with the clips kept separate and once as the bounding box the old
 * planner collapsed them into - so the extra bytes a bounding-box upload
 * copies are visible directly. The screen is restored from the console
 * backbuffer afterwards. */
/* Run one blit pattern `iters` times; returns cycles per frame and the bytes
 * the last iteration copied. */
static uint64_t drm_bench_run(const struct drm_clip_rect *clips,
                              uint32_t num_clips, uint32_t iters, uint8_t *dst,
                              const uint8_t *src, uint32_t w, uint32_t h,
                              uint32_t cpp, uint32_t pitch,
                              uint64_t *bytes_out) {
  uint64_t bytes = 0;
  uint64_t t0 = drm_read_cycles();
  for (uint32_t i = 0; i < iters; i++)
    bytes = drm_blit_damage(dst, pitch, src, pitch, w, h, cpp, clips,
                            num_clips);
  __asm__ volatile("sfence" ::: "memory");
  if (bytes_out)
    *bytes_out = bytes;
  return (drm_read_cycles() - t0) / iters;
}

static void drm_bench_print(const char *name, const char *tag, uint64_t bytes,
                            uint64_t cycles) {
  uint64_t khz = tsc_get_freq_khz();

  kprintf("%s", ("[DRM-BENCH] "));
  kprintf("%s", (name));
  kprintf("%s", (" "));
  kprintf("%s", (tag));
  kprintf("%s", (": "));
  kprintf("%llu", (unsigned long long)(bytes));
  kprintf("%s", (" B"));
  if (khz && cycles) {
    kprintf("%s", (", "));
    kprintf("%llu", (unsigned long long)(cycles * 1000ULL / khz));
    kprintf("%s", (" us, "));
    kprintf("%llu", (unsigned long long)((bytes * khz) / (cycles * 1000ULL)));
    kprintf("%s", (" MB/s"));
  } else {
    kprintf("%s", (", "));
    kprintf("%llu", (unsigned long long)(cycles));
    kprintf("%s", (" cycles"));
  }
  kprintf("%s", ("\n"));
}

/* Measure a damage pattern twice: once with the clip list (new planner) and
 * once as the bounding box the old planner collapsed it into, then report the
 * difference.  Both calls go through drm_blit_damage(), so the only variable
 * is the rectangle set. */
static void drm_bench_pair(const char *name, const struct drm_clip_rect *clips,
                           uint32_t num_clips, uint32_t iters, uint8_t *dst,
                           const uint8_t *src, uint32_t w, uint32_t h,
                           uint32_t cpp, uint32_t pitch) {
  uint64_t clips_bytes = 0, box_bytes = 0;

  struct drm_clip_rect box = { .x1 = UINT16_MAX, .y1 = UINT16_MAX,
                               .x2 = 0, .y2 = 0 };
  for (uint32_t i = 0; i < num_clips; i++) {
    if (clips[i].x1 < box.x1) box.x1 = clips[i].x1;
    if (clips[i].y1 < box.y1) box.y1 = clips[i].y1;
    if (clips[i].x2 > box.x2) box.x2 = clips[i].x2;
    if (clips[i].y2 > box.y2) box.y2 = clips[i].y2;
  }
  /* Two identical clips force the generic per-scanline span path - exactly
   * what the old planner always ran for a reported damage rect.  A single
   * clip would take the new fast path and understate the old cost; the bytes
   * copied are the same either way. */
  struct drm_clip_rect box_pair[2] = { box, box };

  /* Interleave two passes and keep the best time per side: whichever side
   * ran first after the previous case carries the cold-cache cost, and the
   * minimum cancels that ordering bias. */
  uint64_t c1, c2, b1, b2;
  uint64_t cc1 = drm_bench_run(clips, num_clips, iters, dst, src, w, h, cpp,
                               pitch, &c1);
  uint64_t bc1 = drm_bench_run(box_pair, 2, iters, dst, src, w, h, cpp, pitch,
                               &b1);
  uint64_t bc2 = drm_bench_run(box_pair, 2, iters, dst, src, w, h, cpp, pitch,
                               &b2);
  uint64_t cc2 = drm_bench_run(clips, num_clips, iters, dst, src, w, h, cpp,
                               pitch, &c2);
  uint64_t clips_cycles = cc1 < cc2 ? cc1 : cc2;
  uint64_t box_cycles = bc1 < bc2 ? bc1 : bc2;
  (void)c1;
  (void)b1;
  clips_bytes = c2;
  box_bytes = b2;

  drm_bench_print(name, "clips", clips_bytes, clips_cycles);
  drm_bench_print(name, "bbox ", box_bytes, box_cycles);

  uint64_t khz = tsc_get_freq_khz();
  uint64_t clips_us = khz ? clips_cycles * 1000ULL / khz : clips_cycles;
  uint64_t box_us = khz ? box_cycles * 1000ULL / khz : box_cycles;
  uint64_t saved_bytes = box_bytes > clips_bytes ? box_bytes - clips_bytes : 0;
  uint64_t saved_us = box_us > clips_us ? box_us - clips_us : 0;

  kprintf("%s", ("[DRM-BENCH] "));
  kprintf("%s", (name));
  kprintf("%s", ("saved: "));
  kprintf("%llu", (unsigned long long)(saved_bytes));
  kprintf("%s", (" B ("));
  kprintf("%llu", (unsigned long long)(box_bytes ? saved_bytes * 100ULL / box_bytes : 0));
  kprintf("%s", ("%), "));
  kprintf("%llu", (unsigned long long)(saved_us));
  if (khz)
    kprintf("%s", (" us"));
  else
    kprintf("%s", (" cycles"));
  kprintf("%s", (" ("));
  kprintf("%llu", (unsigned long long)(box_us ? saved_us * 100ULL / box_us : 0));
  kprintf("%s", ("%)\n"));
}

void ascentdrm_damage_bench(void) {
  extern const char *kernel_boot_cmdline;
  if (!kernel_boot_cmdline || !strstr(kernel_boot_cmdline, "drm_bench"))
    return;

  uint32_t w = fb_get_width();
  uint32_t h = fb_get_height();
  uint32_t pitch = fb_get_pitch();
  uint32_t cpp = fb_get_bpp() / 8;
  uint8_t *dst = (uint8_t *)fb_get_base();
  if (!w || !h || !pitch || !cpp || !dst)
    return;

  uint8_t *src = kmalloc((size_t)pitch * h);
  if (!src) {
    kprintf("%s", ("[DRM-BENCH] skipped: no source buffer\n"));
    return;
  }
  for (uint32_t y = 0; y < h; y++) {
    uint32_t *row = (uint32_t *)(src + (size_t)y * pitch);
    for (uint32_t x = 0; x < w; x++)
      row[x] = 0x11223344u ^ (x * 2654435761u) ^ (y * 40503u);
  }

  kprintf("%s", ("[DRM-BENCH] scanout damage blit: "));
  kprintf("%llu", (unsigned long long)(w));
  kprintf("%s", ("x"));
  kprintf("%llu", (unsigned long long)(h));
  kprintf("%s", ("\n"));

  struct drm_clip_rect full = { .x1 = 0, .y1 = 0,
                                .x2 = (uint16_t)w, .y2 = (uint16_t)h };
  drm_bench_pair("full-frame ", &full, 1, 20, dst, src, w, h, cpp, pitch);

  struct drm_clip_rect win = { .x1 = 100, .y1 = 100,
                               .x2 = 700, .y2 = 500 };
  drm_bench_pair("window     ", &win, 1, 100, dst, src, w, h, cpp, pitch);

  struct drm_clip_rect cursor = { .x1 = 640, .y1 = 400,
                                  .x2 = 672, .y2 = 432 };
  drm_bench_pair("cursor     ", &cursor, 1, 2000, dst, src, w, h, cpp, pitch);

  struct drm_clip_rect two[2] = {
      { .x1 = 50, .y1 = 50, .x2 = 650, .y2 = 450 },
      { .x1 = 700, .y1 = 300, .x2 = 1200, .y2 = 700 },
  };
  drm_bench_pair("two-windows", two, 2, 50, dst, src, w, h, cpp, pitch);

  struct drm_clip_rect four[4] = {
      { .x1 = 40, .y1 = 40, .x2 = 440, .y2 = 340 },
      { .x1 = 840, .y1 = 40, .x2 = 1240, .y2 = 340 },
      { .x1 = 40, .y1 = 460, .x2 = 440, .y2 = 760 },
      { .x1 = 840, .y1 = 460, .x2 = 1240, .y2 = 760 },
  };
  drm_bench_pair("four-window", four, 4, 40, dst, src, w, h, cpp, pitch);

  struct drm_clip_rect tiles[16];
  uint32_t tile = 0;
  for (uint32_t ty = 0; ty < 4; ty++) {
    for (uint32_t tx = 0; tx < 4; tx++) {
      uint16_t x1 = (uint16_t)(20 + tx * 310);
      uint16_t y1 = (uint16_t)(20 + ty * 190);
      tiles[tile].x1 = x1;
      tiles[tile].y1 = y1;
      tiles[tile].x2 = (uint16_t)(x1 + 240);
      tiles[tile].y2 = (uint16_t)(y1 + 140);
      tile++;
    }
  }
  drm_bench_pair("tiles-16   ", tiles, 16, 30, dst, src, w, h, cpp, pitch);

  struct drm_clip_rect typing[2] = {
      { .x1 = 100, .y1 = 600, .x2 = 900, .y2 = 620 },
      { .x1 = 110, .y1 = 600, .x2 = 126, .y2 = 616 },
  };
  drm_bench_pair("typing     ", typing, 2, 500, dst, src, w, h, cpp, pitch);

  kfree(src);

  /* Put the console contents back on screen. */
  fb_swap_buffer_rect(0, 0, w, h);
}

uint64_t ascentdrm_efifb_commits = 0;
uint32_t ascentdrm_efifb_last_fb = 0;
uint32_t ascentdrm_efifb_last_pb = 0;
uint32_t ascentdrm_efifb_last_nz = 0;

void drm_commit_damage(struct drm_device *dev,
                              const struct drm_clip_rect *clips,
                              uint32_t num_clips, uint32_t target_fb_id) {
  /* Native backends still feed the common commit counters. */
  if (g_ascent_drm_commit_damage_fn) {
    if (dev) {
      spinlock_acquire(&dev->lock);
      drm_perf_stats.commits++;
      drm_perf_stats.direct_scanout_commits++;
      if (clips && num_clips) drm_perf_stats.damage_commits++;
      else drm_perf_stats.full_commits++;
      spinlock_release(&dev->lock);
    }
    g_ascent_drm_commit_damage_fn(dev, clips, num_clips, target_fb_id);
    return;
  }
  if (!dev)
    return;

  struct drm_gem_object *prime_objs[4] = {0};
  int prime_sync_rets[4] = {0};
  uint32_t prime_count = 0;

  spinlock_acquire(&dev->lock);
  struct drm_mode_object *scan_obj;
  list_for_each_entry(scan_obj, &dev->kms_objects, list) {
    if (scan_obj->type != DRM_MODE_OBJECT_CRTC)
      continue;
    struct drm_crtc *crtc = (struct drm_crtc *)scan_obj;
    if ((!target_fb_id || crtc->base.id == target_fb_id ||
         (crtc->fb && crtc->fb->base.id == target_fb_id)) &&
        crtc->fb && crtc->fb->gem_obj &&
        (crtc->fb->gem_obj->prime_buffer ||
         __atomic_load_n(&crtc->fb->gem_obj->prime_reservation,
                         __ATOMIC_ACQUIRE)) &&
        prime_count < 4) {
      struct drm_gem_object *g = crtc->fb->gem_obj;
      bool dup = false;
      for (uint32_t k = 0; k < prime_count; k++) {
        if (prime_objs[k] == g) {
          dup = true;
          break;
        }
      }
      if (!dup) {
        ascentdrm_gem_get(g);
        prime_objs[prime_count++] = g;
      }
    }
  }
  spinlock_release(&dev->lock);

  for (uint32_t k = 0; k < prime_count; k++)
    prime_sync_rets[k] = ascentdrm_gem_begin_cpu(prime_objs[k]);

  spinlock_acquire(&dev->lock);
  uint64_t start_cycles = drm_read_cycles();
  uint64_t copied_bytes = 0;
  bool wrote_wc = false;
  bool saw_direct_scanout = false;

  drm_perf_stats.commits++;
  if (clips && num_clips)
    drm_perf_stats.damage_commits++;
  else
    drm_perf_stats.full_commits++;

  struct drm_mode_object *obj;
  list_for_each_entry(obj, &dev->kms_objects, list) {
    if (obj->type == DRM_MODE_OBJECT_CRTC) {
      struct drm_crtc *crtc = (struct drm_crtc *)obj;
      if ((!target_fb_id || crtc->base.id == target_fb_id ||
           (crtc->fb && crtc->fb->base.id == target_fb_id)) &&
          crtc->fb && crtc->fb->gem_obj && crtc->fb->gem_obj->virt_addr) {
        void *hw_fb = fb_get_base();
        if (hw_fb) {
          uint32_t width = fb_get_width();
          uint32_t height = fb_get_height();
          uint32_t hw_pitch = fb_get_pitch();
          if (width > crtc->fb->width)
            width = crtc->fb->width;
          if (height > crtc->fb->height)
            height = crtc->fb->height;
          uint32_t sw_pitch = crtc->fb->pitch;

          bool direct_scanout = crtc->fb->gem_obj->virt_addr == hw_fb &&
                                sw_pitch == hw_pitch &&
                                crtc->fb->backing_offset == 0;
          if (direct_scanout)
            saw_direct_scanout = true;

          uint64_t fb_off = crtc->fb->backing_offset < crtc->fb->gem_obj->size
                                ? crtc->fb->backing_offset
                                : 0;
          const uint8_t *fb_src =
              (const uint8_t *)crtc->fb->gem_obj->virt_addr + fb_off;

          {
            extern uint64_t ascentdrm_efifb_commits;
            extern uint32_t ascentdrm_efifb_last_fb, ascentdrm_efifb_last_pb,
                ascentdrm_efifb_last_nz;
            __atomic_fetch_add(&ascentdrm_efifb_commits, 1, __ATOMIC_RELAXED);
            __atomic_store_n(&ascentdrm_efifb_last_fb, crtc->fb->base.id,
                             __ATOMIC_RELAXED);
            __atomic_store_n(&ascentdrm_efifb_last_pb,
                             crtc->fb->gem_obj->prime_buffer ? 1U : 0U,
                             __ATOMIC_RELAXED);
            uint64_t avail = crtc->fb->gem_obj->size - fb_off;
            uint64_t span = (uint64_t)height * sw_pitch;
            if (span > avail)
              span = avail;
            uint32_t total_px = (uint32_t)(span / 4);
            uint32_t step = total_px > 64 ? total_px / 64 : 1;
            const uint32_t *px = (const uint32_t *)fb_src;
            uint32_t nz = 0;
            for (uint32_t p = 0; p < total_px; p += step) {
              if (px[p] != 0) {
                nz = 1;
                break;
              }
            }
            __atomic_store_n(&ascentdrm_efifb_last_nz, nz, __ATOMIC_RELAXED);
          }

          if (!direct_scanout && clips && num_clips) {
            uint32_t cpp = crtc->fb->bpp / 8;
            if (!cpp) cpp = 4;
            uint64_t blitted = drm_blit_damage(
                (uint8_t *)hw_fb, hw_pitch,
                fb_src, sw_pitch,
                width, height, cpp, clips, num_clips);
            if (blitted) {
              copied_bytes += blitted;
              wrote_wc = true;
            }

            /* Accounting: the same clips as a bounding box are exactly what
             * the old planner would have copied. */
            uint32_t bx1 = UINT32_MAX, by1 = UINT32_MAX, bx2 = 0, by2 = 0;
            for (uint32_t i = 0; i < num_clips; i++) {
              uint32_t ax = clips[i].x1 < width ? clips[i].x1 : width;
              uint32_t ay = clips[i].y1 < height ? clips[i].y1 : height;
              uint32_t az = clips[i].x2 < width ? clips[i].x2 : width;
              uint32_t aw = clips[i].y2 < height ? clips[i].y2 : height;
              if (ax >= az || ay >= aw)
                continue;
              if (ax < bx1) bx1 = ax;
              if (ay < by1) by1 = ay;
              if (az > bx2) bx2 = az;
              if (aw > by2) by2 = aw;
            }
            if (bx1 < bx2 && by1 < by2) {
              drm_perf_stats.damage_clips += num_clips;
              drm_perf_stats.bbox_bytes +=
                  (uint64_t)(bx2 - bx1) * (by2 - by1) * cpp;
            }
          } else if (!direct_scanout && hw_pitch == sw_pitch) {
#if DRM_DEBUG_LOGGING
            kprintf("%s", ("[DRM] Blit: fast copy, size="));
            kprintf("%llu", (unsigned long long)((size_t)height * hw_pitch));
            kprintf("%s", ("\n"));

            /* Check if the first few pixels are non-zero to see if anything is
             * being rendered */
            uint32_t *pixels = (uint32_t *)crtc->fb->gem_obj->virt_addr;
            bool all_zero = true;
            for (int i = 0; i < 16; i++) {
              if (pixels[i] != 0) {
                all_zero = false;
                break;
              }
            }
            if (all_zero) {
              kprintf("%s", ("[DRM] Warning: first 16 pixels are zero\n"));
            } else {
              kprintf("%s", ("[DRM] Info: first pixels are non-zero: "));
              kprintf("0x%08X", (unsigned)(pixels[0]));
              kprintf("%s", ("\n"));
            }
#endif

            memcpy_to_wc(hw_fb, fb_src,
                         (size_t)height * hw_pitch);
            copied_bytes += (uint64_t)height * hw_pitch;
            wrote_wc = true;
          } else if (!direct_scanout) {
            uint32_t copy_len = width * 4;
            if (copy_len > hw_pitch)
              copy_len = hw_pitch;
            if (copy_len > sw_pitch)
              copy_len = sw_pitch;

#if DRM_DEBUG_LOGGING
            kprintf("%s", ("[DRM] Blit: line copy (pitch mismatch), lines="));
            kprintf("%llu", (unsigned long long)(height));
            kprintf("%s", ("\n"));

            /* Check if the first few pixels are non-zero to see if anything is
             * being rendered */
            uint32_t *pixels = (uint32_t *)crtc->fb->gem_obj->virt_addr;
            bool all_zero = true;
            for (int i = 0; i < 16; i++) {
              if (pixels[i] != 0) {
                all_zero = false;
                break;
              }
            }
            if (all_zero) {
              kprintf("%s", ("[DRM] Warning: first 16 pixels are zero\n"));
            } else {
              kprintf("%s", ("[DRM] Info: first pixels are non-zero: "));
              kprintf("0x%08X", (unsigned)(pixels[0]));
              kprintf("%s", ("\n"));
            }
#endif

            for (uint32_t y = 0; y < height; y++) {
              memcpy_to_wc(
                  (uint8_t *)hw_fb + y * hw_pitch,
                  fb_src + y * sw_pitch,
                  copy_len);
            }
            copied_bytes += (uint64_t)copy_len * height;
            wrote_wc = true;
          }

          struct drm_plane *cursor = crtc->cursor;
          if (!g_ascent_drm_cursor_fn && cursor && cursor->fb && cursor->fb->gem_obj &&
              cursor->fb->gem_obj->virt_addr && cursor->fb->bpp == 32 &&
              cursor->fb->gem_obj->cache_mode == DRM_GEM_CACHE_WB &&
              crtc->fb->bpp == 32 &&
              crtc->fb->gem_obj->cache_mode == DRM_GEM_CACHE_WB) {
            uint32_t src_x = cursor->src_x >> 16;
            uint32_t src_y = cursor->src_y >> 16;
            uint32_t src_w = cursor->src_w ? (cursor->src_w >> 16) : 0;
            uint32_t src_h = cursor->src_h ? (cursor->src_h >> 16) : 0;

            if (src_x >= cursor->fb->width || src_y >= cursor->fb->height)
              goto cursor_done;

            uint32_t max_w = cursor->fb->width - src_x;
            uint32_t max_h = cursor->fb->height - src_y;
            uint32_t cw =
                cursor->crtc_w ? cursor->crtc_w : (src_w ? src_w : max_w);
            uint32_t ch =
                cursor->crtc_h ? cursor->crtc_h : (src_h ? src_h : max_h);
            if (cw > max_w)
              cw = max_w;
            if (ch > max_h)
              ch = max_h;

            int32_t cx = cursor->crtc_x - cursor->hotspot_x;
            int32_t cy = cursor->crtc_y - cursor->hotspot_y;
            uint8_t *src_base = (uint8_t *)cursor->fb->gem_obj->virt_addr;
            uint8_t *primary_base = (uint8_t *)fb_src;
            uint8_t *dst_base = (uint8_t *)hw_fb;
            for (uint32_t sy = 0; sy < ch; sy++) {
              int32_t dy = cy + (int32_t)sy;
              if (dy < 0 || dy >= (int32_t)height ||
                  dy >= (int32_t)crtc->fb->height)
                continue;
              uint32_t *src =
                  (uint32_t *)(src_base + (src_y + sy) * cursor->fb->pitch) +
                  src_x;
              uint32_t *background =
                  (uint32_t *)(primary_base + (uint32_t)dy * sw_pitch);
              uint32_t *dst = (uint32_t *)(dst_base + (uint32_t)dy * hw_pitch);
              for (uint32_t sx = 0; sx < cw; sx++) {
                int32_t dx = cx + (int32_t)sx;
                if (dx < 0 || dx >= (int32_t)width ||
                    dx >= (int32_t)crtc->fb->width)
                  continue;
                uint32_t sp = src[sx];
                uint32_t a = sp >> 24;
                if (a == 0)
                  continue;
                if (a == 255) {
                  dst[dx] = sp;
                } else {
                  /* Never read the WC scanout. Blend over the WB primary. */
                  uint32_t dp = background[dx];
                  uint32_t sr = (sp >> 16) & 0xff;
                  uint32_t sg = (sp >> 8) & 0xff;
                  uint32_t sb = sp & 0xff;
                  uint32_t dr = (dp >> 16) & 0xff;
                  uint32_t dg = (dp >> 8) & 0xff;
                  uint32_t db = dp & 0xff;
                  uint32_t r = (sr * a + dr * (255 - a)) / 255;
                  uint32_t g = (sg * a + dg * (255 - a)) / 255;
                  uint32_t b = (sb * a + db * (255 - a)) / 255;
                  dst[dx] = 0xff000000 | (r << 16) | (g << 8) | b;
                }
                copied_bytes += sizeof(uint32_t);
                wrote_wc = true;
              }
            }
          cursor_done:;
          }
        }
      }
    }
  }

  if (wrote_wc) {
    __asm__ volatile("sfence" ::: "memory");
    uint64_t elapsed = drm_read_cycles() - start_cycles;
    drm_perf_stats.copy_batches++;
    drm_perf_stats.bytes_copied += copied_bytes;
    drm_perf_stats.copy_cycles += elapsed;
    if (elapsed > drm_perf_stats.max_copy_cycles)
      drm_perf_stats.max_copy_cycles = elapsed;
  } else if (!saw_direct_scanout) {
    drm_perf_stats.empty_commits++;
  }
  if (saw_direct_scanout)
    drm_perf_stats.direct_scanout_commits++;

  spinlock_release(&dev->lock);

  for (uint32_t k = 0; k < prime_count; k++) {
    if (prime_sync_rets[k] == 0)
      ascentdrm_gem_end_cpu(prime_objs[k]);
    if (ascentdrm_gem_put_last(prime_objs[k]))
      ascentdrm_gem_object_free(dev, prime_objs[k]);
  }
}
