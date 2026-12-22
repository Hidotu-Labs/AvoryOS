#include "drm.h"
#include <linuxkpi/native_prime.h>
#include "drivers/gpu/virtio_gpu/virtio_gpu.h"
#include "../../../apic/lapic_timer.h"
#include "../../../console/klog.h"
#include <ascension/cpu/tsc.h>
#include "../../../fb/framebuffer.h"
#include "../../../fb/vblank.h"
#include <ascension/fs/ramfs.h>
#include "../../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include "arch/uaccess.h"

#include <linuxkpi/native_vfs.h>
#include <linuxkpi/native_sysfs.h>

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

struct drm_mode_list_lessees_uapi {
  uint32_t count_lessees;
  uint32_t pad;
  uint64_t lessees_ptr;
};

_Static_assert(sizeof(struct drm_mode_list_lessees_uapi) == 16,
               "DRM list lessees UAPI size");

struct drm_device global_ascentdrm_dev;
static struct drm_stats drm_perf_stats;

/* The DRM client allocates its own framebuffers, but this backend blits the
 * damaged regions into the same scanout buffer the framebuffer console owns
 * (fb_get_base()).  Until a client actually takes the display over, kernel
 * messages are still expected there; the first real modeset/flip is the point
 * where console painting must stop, or every later klog line lands on top of
 * the graphics client's pixels. */
static void drm_console_takeover(void) {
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

static inline uint64_t drm_read_cycles(void) {
  uint32_t lo, hi;
  __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
  return ((uint64_t)hi << 32) | lo;
}

void ascentdrm_stats_snapshot(struct drm_stats *out) {
  if (!out)
    return;
  spinlock_acquire(&global_ascentdrm_dev.lock);
  *out = drm_perf_stats;
  spinlock_release(&global_ascentdrm_dev.lock);
}

/* ── External symbols ────────────────────────────────────────────────────── */
extern struct drm_gem_object *ascentdrm_gem_object_create(struct drm_device *dev,
                                                    size_t size);
extern void ascentdrm_gem_object_free(struct drm_device *dev,
                                struct drm_gem_object *obj);
extern struct drm_gem_object *ascentdrm_gem_find_by_handle(struct drm_device *dev,
                                                     uint32_t handle);
extern void ascentdrm_kms_init(struct drm_device *dev);
extern struct drm_framebuffer *ascentdrm_framebuffer_create_for_file(
    struct drm_file *file, struct drm_device *dev,
    struct drm_mode_fb_cmd *cmd);
extern void ascentdrm_framebuffer_free(struct drm_device *dev,
                                 struct drm_framebuffer *fb);
extern void epoll_notify_event(struct vfs_node *node, uint32_t events);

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

/* drm_prop.c */
extern int ascentdrm_ioctl_obj_getprops(struct drm_device *dev, uint64_t arg);
extern int ascentdrm_ioctl_getproperty(struct drm_device *dev, uint64_t arg);
extern int ascentdrm_ioctl_obj_setproperty(struct drm_device *dev, uint64_t arg);
extern int ascentdrm_ioctl_atomic(struct vfs_node *node, struct drm_file *file,
                            struct drm_device *dev, uint64_t arg);
extern struct drm_prop_blob *ascentdrm_blob_create(struct drm_device *dev,
                                             const void *data, uint32_t length);
extern struct drm_prop_blob *ascentdrm_blob_find(struct drm_device *dev, uint32_t id);
extern void ascentdrm_blob_destroy(struct drm_device *dev, uint32_t id);

/* drm_file.c */
extern struct drm_file *ascentdrm_file_alloc(struct drm_device *dev);
extern void ascentdrm_file_free(struct drm_file *file);
extern uint32_t ascentdrm_file_gem_register(struct drm_file *file,
                                      struct drm_gem_object *obj);
extern struct drm_gem_object *ascentdrm_file_gem_lookup(struct drm_file *file,
                                                  uint32_t handle);
extern struct drm_gem_object *ascentdrm_file_gem_lookup_get(struct drm_file *file,
                                                  uint32_t handle);
extern void ascentdrm_file_gem_release(struct drm_file *file, uint32_t handle);
extern void ascentdrm_file_send_event(struct drm_file *file,
                                struct drm_event_vblank *ev,
                                struct vfs_node *node);

/* drm_fb.c */
extern int ascentdrm_ioctl_addfb2(struct drm_file *file, struct drm_device *dev,
                            uint64_t arg);

/* ── virtio-gpu hook pointers (NULL = use Limine software blit) ──────────── */
drm_commit_damage_fn_t g_ascent_drm_commit_damage_fn = NULL;

drm_pageflip_fn_t g_ascent_drm_pageflip_fn = NULL;
/* virtio-gpu: deliver flip events no scanout commit completed. */
extern void virtio_gpu_flush_flips(void) __attribute__((weak));
static drm_async_flip_fn_t drm_async_flip;

void ascentdrm_register_async_flip(drm_async_flip_fn_t submit) {
  drm_async_flip = submit;
}

drm_cursor_fn_t g_ascent_drm_cursor_fn = NULL;

void ascentdrm_register_cursor_backend(drm_cursor_fn_t cursor) {
  g_ascent_drm_cursor_fn = cursor;
}

drm_create_dumb_fn_t g_ascent_drm_create_dumb_fn = NULL;

typedef void (*drm_set_fb_fn_t)(uint32_t crtc_id, struct drm_framebuffer *fb);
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

/* ── Helper: get drm_file from node->device ──────────────────────────────── */
/*
 * The VFS node's device pointer is set to drm_file* on open (per-client node).
 * For the template node (before first open), device points to drm_device.
 * We distinguish by checking whether the pointer is the global device.
 */
static inline struct drm_file *node_to_file(struct vfs_node *node) {
  return (struct drm_file *)node->device;
}

static struct drm_mode_object *drm_mode_object_find(struct drm_device *dev,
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
static void drm_open(struct vfs_node *node) {
  /* Per-client DRM nodes use normal VFS fd reference counting. */
  (void)node;
}

static void drm_close(struct vfs_node *node) {
  struct drm_file *file = node_to_file(node);
  if (file)
    ascentdrm_file_free(file);
  /* node itself is freed by vfs_close since it's non-persistent */
}

/* ── Display Commit (Software Blit) ─────────────────────────────────────── */
static bool drm_cursor_damage_rect(const struct drm_plane *cursor,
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

static bool drm_damage_intersects(const struct drm_clip_rect *a,
                                  const struct drm_clip_rect *b) {
  return a->x1 <= b->x2 && b->x1 <= a->x2 &&
         a->y1 <= b->y2 && b->y1 <= a->y2;
}

/* Merge one DIRTYFB clip into the framebuffer's pending damage list.  Keeping
 * the clips distinct instead of collapsing them into a bounding box lets the
 * software blit skip the gaps between them: a compositor repainting two
 * distant windows used to copy the whole union between them.  A clip already
 * covered by an earlier one is dropped; when the list is full the new clip is
 * folded into the nearest existing one, so over-fragmented damage degrades
 * gradually instead of turning into one huge box. */
static void drm_damage_add(struct drm_framebuffer *fb,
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
static uint64_t drm_blit_damage(uint8_t *dst, uint32_t dst_pitch,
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

static void drm_commit_damage(struct drm_device *dev,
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

static void drm_sync_cursor_backend(struct drm_device *dev, uint32_t flags,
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
  struct drm_mode_object *obj = drm_mode_object_find(dev, cur->crtc_id);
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

static void drm_commit_heads(struct drm_device *dev,const struct drm_clip_rect *clips,uint32_t count){uint32_t ids[16],n=0;spinlock_acquire(&dev->lock);struct drm_mode_object *o;list_for_each_entry(o,&dev->kms_objects,list)if(o->type==DRM_MODE_OBJECT_CRTC&&((struct drm_crtc*)o)->fb&&n<16)ids[n++]=o->id;spinlock_release(&dev->lock);for(uint32_t i=0;i<n;i++)drm_commit_damage(dev,clips,count,ids[i]);}

/* PAGE_FLIP has no damage payload. DIRTYFB may have described changes to a
 * back buffer before it became active, so consume that cached damage here.
 * A buffer that has never been scanned out remains a full upload: the host
 * has no valid contents for it yet. */
static void drm_commit_flipped_crtc(struct drm_device *dev, uint32_t crtc_id) {
  struct drm_clip_rect clips[DRM_MAX_DAMAGE_CLIPS];
  uint32_t count = 0;

  spinlock_acquire(&dev->lock);
  struct drm_mode_object *obj = drm_mode_object_find(dev, crtc_id);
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

static void drm_commit(struct drm_device *dev) {
  drm_commit_heads(dev,NULL,0);
}

/* Store legacy damage on the framebuffer. If it is already visible, submit
 * it immediately; otherwise PAGE_FLIP will submit it when that buffer is
 * selected. */
static bool drm_dirtyfb_seen_damage;

static int drm_dirtyfb(struct drm_device *dev,
                       const struct drm_mode_fb_dirty_cmd *dirty) {
  if (!dirty)
    return -14;
  if (dirty->num_clips > 4096)
    return -22;

  bool have_damage = false;

  spinlock_acquire(&dev->lock);
  struct drm_mode_object *obj = drm_mode_object_find(dev, dirty->fb_id);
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

/* ── Per-client open / close ─────────────────────────────────────────────── */

static int drm_ioctl(struct vfs_node *node, uint32_t request, uint64_t arg) {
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
  case DRM_IOCTL_VERSION: {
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
  case DRM_IOCTL_GET_UNIQUE: {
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
  case DRM_IOCTL_SET_VERSION: {
    klog_debug_puts("[DRM] SET_VERSION ioctl\n");
    struct drm_set_version *sv = (struct drm_set_version *)arg;
    sv->drm_di_major = 1;
    sv->drm_di_minor = 4;
    sv->drm_dd_major = virtio_gpu_virgl_enabled() ? 0 : 1;
    sv->drm_dd_minor = virtio_gpu_virgl_enabled() ? 1 : 0;
    return 0;
  }
  case DRM_IOCTL_GET_CAP: {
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
  case 0x4010640D: /* DRM_IOCTL_SET_CLIENT_CAP */ {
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
  case DRM_IOCTL_GEM_CREATE: {
    struct drm_gem_create *c = (struct drm_gem_create *)arg;
    struct drm_gem_object *obj = ascentdrm_gem_object_create(dev, c->size);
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
  case DRM_IOCTL_MODE_CREATE_DUMB: {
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
    struct drm_gem_object *obj = ascentdrm_gem_object_create(dev, c->size);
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
  case DRM_IOCTL_MODE_GETRESOURCES: {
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
  case DRM_IOCTL_MODE_GETPLANERESOURCES: {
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
  case 0xC02064B6: { /* DRM_IOCTL_MODE_GETPLANE */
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

    struct drm_mode_object *mobj = drm_mode_object_find(dev, p->plane_id);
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
  case DRM_IOCTL_MODE_GETCRTC: {
    struct drm_mode_get_crtc *c = (struct drm_mode_get_crtc *)arg;
    spinlock_acquire(&dev->lock);
    struct drm_mode_object *mobj = drm_mode_object_find(dev, c->crtc_id);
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

  case DRM_IOCTL_MODE_GETENCODER: {
    struct drm_mode_get_encoder *e = (struct drm_mode_get_encoder *)arg;
    spinlock_acquire(&dev->lock);
    struct drm_mode_object *mobj = drm_mode_object_find(dev, e->encoder_id);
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
  case DRM_IOCTL_MODE_GETCONNECTOR: {
    struct drm_mode_get_connector *c = (struct drm_mode_get_connector *)arg;
    klog_debug_puts("[DRM] GETCONNECTOR: arg=");
    klog_debug_hex64((uint64_t)arg);
    klog_debug_puts(" id_in_struct=");
    klog_debug_uint64(c->connector_id);
    klog_debug_puts("\n");
    spinlock_acquire(&dev->lock);
    struct drm_mode_object *mobj = drm_mode_object_find(dev, c->connector_id);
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

  /* ── Framebuffer management ──────────────────────────────────────── */
  case DRM_IOCTL_MODE_ADDFB: {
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
  case DRM_IOCTL_MODE_RMFB: {
    uint32_t fb_id = *(uint32_t *)arg;
    spinlock_acquire(&dev->lock);
    struct drm_mode_object *mobj = drm_mode_object_find(dev, fb_id);
    if (!mobj || mobj->type != DRM_MODE_OBJECT_FB) {
      spinlock_release(&dev->lock);
      return -1;
    }
    ((struct drm_framebuffer *)mobj)->destroying = 1;
    spinlock_release(&dev->lock);
    ascentdrm_framebuffer_free(dev, (struct drm_framebuffer *)mobj);
    return 0;
  }
  case DRM_IOCTL_MODE_CLOSEFB: {
    if (!arg || !vmm_is_user_addr_range_valid(arg,
                                               sizeof(struct drm_mode_closefb)))
      return -14; /* EFAULT */
    struct drm_mode_closefb *closefb = (struct drm_mode_closefb *)arg;
    if (closefb->pad)
      return -22; /* EINVAL */

    spinlock_acquire(&dev->lock);
    struct drm_mode_object *mobj = drm_mode_object_find(dev, closefb->fb_id);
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
  case DRM_IOCTL_MODE_ADDFB2:
    /* Full multi-planar path — resolves handles via global gem list */
    return ascentdrm_ioctl_addfb2(file, dev, arg);

  /* ── Legacy modesetting ──────────────────────────────────────────── */
  case DRM_IOCTL_MODE_SETCRTC: {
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
        drm_mode_object_find(dev, crtc_cmd->crtc_id);
    struct drm_mode_object *fb_obj = drm_mode_object_find(dev, crtc_cmd->fb_id);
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
  case DRM_IOCTL_MODE_PAGE_FLIP: {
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
    struct drm_mode_object *crtc_obj = drm_mode_object_find(dev, flip->crtc_id);
    struct drm_mode_object *fb_obj = drm_mode_object_find(dev, flip->fb_id);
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

  /* ── Atomic modesetting ──────────────────────────────────────────── */
  case DRM_IOCTL_MODE_ATOMIC: {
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
  case DRM_IOCTL_MODE_CREATEPROPBLOB: {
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
  case DRM_IOCTL_MODE_DESTROYPROPBLOB: {
    struct drm_mode_destroy_blob *b = (struct drm_mode_destroy_blob *)arg;
    ascentdrm_blob_destroy(dev, b->blob_id);
    return 0;
  }

  /* ── GEM PRIME / DMA-buf ─────────────────────────────────────────── */
  case DRM_IOCTL_PRIME_HANDLE_TO_FD: {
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
  case DRM_IOCTL_PRIME_FD_TO_HANDLE: {
    struct drm_prime_handle *p = (struct drm_prime_handle *)arg;
    if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(*p)))
      return -14;
    return ascentdrm_prime_import(file, p->fd, &p->handle);
  }

  case DRM_IOCTL_WAIT_VBLANK: {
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

  case DRM_IOCTL_CRTC_GET_SEQUENCE: {
    struct drm_crtc_get_sequence *s = (struct drm_crtc_get_sequence *)arg;
    spinlock_acquire(&dev->lock);
    struct drm_mode_object *mobj = drm_mode_object_find(dev, s->crtc_id);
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

  case DRM_IOCTL_CRTC_QUEUE_SEQUENCE: {
    struct drm_crtc_queue_sequence *q = (struct drm_crtc_queue_sequence *)arg;
    if (q->flags &
        ~(DRM_CRTC_SEQUENCE_RELATIVE | DRM_CRTC_SEQUENCE_NEXT_ON_MISS))
      return -22; /* EINVAL */
    spinlock_acquire(&dev->lock);
    struct drm_mode_object *mobj = drm_mode_object_find(dev, q->crtc_id);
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

/* ── mmap — resolve GEM offset to physical pages ─────────────────────────── */

static uint64_t drm_vfs_mmap(vfs_node_t *node, uint64_t addr, uint64_t length,
                             uint64_t prot, uint64_t flags, uint64_t offset) {
  (void)flags;
  (void)prot;
  struct drm_file *file = node_to_file(node);
  if (!file || length == 0)
    return (uint64_t)-1;
  if (offset & 0x2000000000000000ULL) {
#ifdef LINUXKPI_LINUX_IMPORTED
    uint32_t global_handle = (uint32_t)((offset & ~0x2000000000000000ULL) >> 32);
    struct drm_gem_object *obj = NULL;
    spinlock_acquire(&file->lock);
    for (uint32_t i = 1; i < file->handle_high_water; i++) {
      struct drm_gem_object *c = ascentdrm_file_handle_peek(file, i);
      if (c && c->prime_buffer && c->handle == global_handle) {
        obj = c;
        ascentdrm_gem_get(obj);
        break;
      }
    }
    spinlock_release(&file->lock);
    if (!obj)
      return (uint64_t)-1;
    uint64_t result = linuxkpi_prime_mmap(obj->prime_buffer, addr, length,
                                         prot, flags, (uint32_t)offset);
    if (ascentdrm_gem_put_last(obj))
      ascentdrm_gem_object_free(obj->dev, obj);
    return result;
#else
    return (uint64_t)-1;
#endif
  }
  uint64_t tag = offset & DRM_GEM_MMAP_TAG ? DRM_GEM_MMAP_TAG :
                 offset & DRM_GEM_MMAP_COMPAT_TAG ? DRM_GEM_MMAP_COMPAT_TAG : 0;
  if (!tag)
    return (uint64_t)-1;
  uint64_t phys = offset & ~tag;

  /* Resolve the opaque MAP_DUMB token to an object owned by this DRM file. */
  enum drm_gem_cache_mode cache_mode = DRM_GEM_CACHE_WB;
  struct drm_gem_object *mapped_obj = NULL;
  uint64_t mapped_offset = 0;
  bool found = false;
  spinlock_acquire(&file->lock);
  for (uint32_t i = 1; i < file->handle_high_water; i++) {
    struct drm_gem_object *candidate = ascentdrm_file_handle_peek(file, i);
    if (!candidate || phys < candidate->phys_addr)
      continue;
    uint64_t object_offset = phys - candidate->phys_addr;
    /* A scatter-gather object's token is its first page; the interval
     * [phys_addr, phys_addr + size) is fictional and overlaps unrelated
     * memory. Range-matching it resolved one virgl BO's mmap to another
     * BO, so the client wrote into foreign (later freed) pages: corrupted
     * renders and PMM free-list corruption. Only an exact token hits. */
    if (candidate->sg_pages && object_offset != 0)
      continue;
    if (object_offset <= candidate->size &&
        length <= candidate->size - object_offset) {
      cache_mode = candidate->cache_mode;
      found = true;
      mapped_obj = candidate;
      mapped_offset = object_offset;
      break;
    }
  }
  if (!found && file->hw_fb_gem && phys >= file->hw_fb_gem->phys_addr) {
    uint64_t object_offset = phys - file->hw_fb_gem->phys_addr;
    if (object_offset <= file->hw_fb_gem->size &&
        length <= file->hw_fb_gem->size - object_offset) {
      cache_mode = file->hw_fb_gem->cache_mode;
      found = true;
      mapped_obj = file->hw_fb_gem;
      mapped_offset = object_offset;
    }
  }
  spinlock_release(&file->lock);
  if (!found)
    return (uint64_t)-1;
  uint64_t vaddr = addr;
  if (vaddr == 0) {
    extern uint64_t mm_alloc_mmap_region(uint64_t length);
    vaddr = mm_alloc_mmap_region(length);
    if (vaddr == 0)
      vaddr = 0x500000000000ULL + (offset & 0xFFFFFFF);
  }
  if (vaddr == 0)
    return (uint64_t)-1;

  uint64_t page_flags = PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_RW;
  if (cache_mode == DRM_GEM_CACHE_WC)
    page_flags |= PAGE_FLAG_PWT | PAGE_FLAG_PCD | PAGE_FLAG_PAT;
  uint32_t num_pages = (length + 4095) / 4096;
  uint64_t *pml4 = vmm_get_active_pml4();
  for (uint32_t i = 0; i < num_pages; i++) {
    uint64_t page_offset = mapped_offset + (uint64_t)i * 4096;
    uint64_t page_phys = mapped_obj->get_page_phys
        ? mapped_obj->get_page_phys(mapped_obj, (uint32_t)(page_offset / 4096))
        : mapped_obj->phys_addr + page_offset;
    if (!page_phys || !vmm_map_page(pml4, vaddr + (uint64_t)i * 4096,
                                    page_phys, page_flags)) {
      /* Undo this call's PTEs and their references: no VMA will exist to
       * tear them down. */
      for (uint32_t j = 0; j < i; j++) {
        uint64_t va = vaddr + (uint64_t)j * 4096;
        uint64_t mapped = vmm_virt_to_phys(pml4, va) & PAGE_MASK;
        vmm_unmap_page(pml4, va);
        if (mapped && pmm_is_managed(mapped))
          pmm_free_page((void *)mapped);
      }
      return (uint64_t)-1;
    }
    /* Each PTE owns a PMM reference (mmap_shared/private_pmm_refs on the
     * client node), as Linux pins a GEM object for the VMA's lifetime.
     * Without it, GEM_CLOSE before munmap returned live-mapped frames to the
     * PMM; the client kept writing through the stale PTEs into whatever
     * reused them (free-list headers, other processes' heaps). */
    if (pmm_is_managed(page_phys))
      pmm_incref((void *)page_phys);
  }
  return vaddr;
}

/* ── poll / read — per-client event queue ────────────────────────────────── */

static int drm_poll(struct vfs_node *node, int events) {
  struct drm_file *file = node_to_file(node);
  int revents = (0x0004 | 0x0100); /* POLLOUT | POLLWRNORM always */
  if (file) {
    spinlock_acquire(&file->lock);
    if (!list_empty(&file->event_queue))
      revents |= (0x0001 | 0x0040); /* POLLIN | POLLRDNORM */
    spinlock_release(&file->lock);
  }
  return revents & events;
}

static uint32_t drm_read(struct vfs_node *node, uint32_t offset,
                         uint32_t length, uint8_t *buffer) {
  struct drm_file *file = node_to_file(node);
  (void)offset;
  if (!file)
    return 0;

  if (!length)
    return 0;
  spinlock_acquire(&file->lock);
  while (list_empty(&file->event_queue)) {
    if (node->flags & FS_NONBLOCK) {
      spinlock_release(&file->lock);
      return (uint32_t)-11; /* EAGAIN, not EOF or a blocking wait */
    }
    struct thread *current = sched_get_current();
    if (current && thread_has_pending_signal(current)) {
      spinlock_release(&file->lock);
      return (uint32_t)-4; /* EINTR */
    }
    wait_queue_entry_t entry = {.thread = current, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
    if (current)
      current->state = THREAD_BLOCKED;
    /* file->lock held across add+recheck: event delivery takes the same
     * lock before waking, so no wake can slip between. */
    wait_queue_add(&file->event_wq, &entry);
    if (!list_empty(&file->event_queue)) {
      if (current)
        current->state = THREAD_RUNNING;
      spinlock_release(&file->lock);
      wait_queue_remove(&file->event_wq, &entry);
      if (current && current->state == THREAD_BLOCKED)
        current->state = THREAD_RUNNING;
      spinlock_acquire(&file->lock);
      continue;
    }
    spinlock_release(&file->lock);
    sched_yield();
    wait_queue_remove(&file->event_wq, &entry);
    if (current && current->state == THREAD_BLOCKED)
      current->state = THREAD_RUNNING;
    spinlock_acquire(&file->lock);
  }

  struct drm_pending_event *e =
      list_first_entry(&file->event_queue, struct drm_pending_event, list);
  uint32_t event_size = e->event.base.length;
  if (length < event_size) {
    spinlock_release(&file->lock);
    return 0;
  }
  memcpy(buffer, &e->event, event_size);
  list_del(&e->list);
  struct drm_pending_event *heap_event;
  ascentdrm_event_release_locked(file, e, &heap_event);
  spinlock_release(&file->lock);
  kfree(heap_event);
  return event_size;
}

/* ── Per-client node factory and lookup metadata ───────────────────── */
/*
 * finddir() is also called by getdents64() merely to determine d_type and by
 * stat-family path resolution. It must therefore not allocate per-open state.
 * Mesa scans /dev/dri several times before choosing a device; allocating a
 * drm_file here leaked every scan because no fd existed to release it.
 */
static vfs_node_t drm_card_metadata_node;
static int ascentdrm_card_minor = 0;
static char ascentdrm_card_name[16] = "card0";
static bool ascentdrm_card_registered;
static int virgl_render_minor = -1;
static void *drm_render_open(void *metadata) {
  (void)metadata;
  vfs_node_t *node = ascentdrm_create_client_node();
  if (node) {
    struct drm_file *file = node->device;
    file->is_master = 0; file->is_render = true;
    node->inode = (226U << 8) | virgl_render_minor;
    snprintf(node->name, sizeof(node->name), "renderD%d", virgl_render_minor);
  }
  return node;
}
static vfs_node_t *drm_open_instance(vfs_node_t *metadata);

static struct dirent *drm_dri_readdir(vfs_node_t *dir, uint64_t index) {
  struct dirent *entry = vfs_readdir_buffer();

  memset(entry, 0, sizeof(*entry));
  if (index == 0) {
    strcpy(entry->name, ".");
    entry->ino = dir->inode;
    entry->d_type = DT_DIR;
  } else if (index == 1) {
    strcpy(entry->name, "..");
    entry->ino = dir->inode;
    entry->d_type = DT_DIR;
  } else if (ascentdrm_card_registered && index == 2) {
    strcpy(entry->name, ascentdrm_card_name);
    entry->ino = (226U << 8) | (uint32_t)ascentdrm_card_minor;
    entry->d_type = DT_CHR;
  } else {
    /* Minors registered by the imported DRM core (dri/card0,
     * dri/renderD128, ...) live in the LinuxKPI dynamic devnode registry. */
    uint32_t rdev = 0;
    uint64_t reg_idx = ascentdrm_card_registered ? (index - 3) : (index - 2);
    const char *name = asc_vfs_devnode_name_at("dri", reg_idx, &rdev);
    if (!name)
      return NULL;
    strncpy(entry->name, name, sizeof(entry->name) - 1);
    entry->name[sizeof(entry->name) - 1] = '\0';
    entry->ino = rdev;
    entry->d_type = DT_CHR;
  }

  return entry;
}

/* /dev/dri is a ramfs directory whose lookups this file overrides. Keep the
 * original so ordinary children (udev's /dev/dri/by-path and the symlinks in
 * it) stay reachable: without the fallback they are created in the index but
 * invisible to lookup, and mkdir cannot tell that the name already exists. */
static vfs_node_t *(*drm_dri_base_finddir)(vfs_node_t *, char *);

static vfs_node_t *drm_dri_finddir(vfs_node_t *dir, char *name) {
  if (ascentdrm_card_registered && strcmp(name, ascentdrm_card_name) == 0)
    return &drm_card_metadata_node;

  vfs_node_t *dev = (vfs_node_t *)asc_vfs_devnode_lookup("dri", name);
  if (dev)
    return dev;
  return drm_dri_base_finddir ? drm_dri_base_finddir(dir, name) : NULL;
}

/* Create /dev/dri and hook the dynamic LinuxKPI devnode registry into it.
 * Called whether ascentdrm registers its own card or is suppressed in favor
 * of an imported hardware DRM driver (i915/amdgpu/nouveau). */
static void drm_dri_ensure_dir(void) {
  vfs_node_t *dev_dir = vfs_resolve_path("/dev");
  if (!dev_dir)
    return;
  vfs_mkdir(dev_dir, "dri", 0755);
  vfs_node_t *dri_dir = vfs_resolve_path("/dev/dri");
  if (!dri_dir)
    return;

  /* Keep enumeration consistent with the dynamic per-open node factory.
   * Mesa scans /dev/dri before opening a preferred KMS/render device. */
  dri_dir->flags |= FS_DENTRY_NOCACHE;
  if (dri_dir->finddir != drm_dri_finddir)
    drm_dri_base_finddir = dri_dir->finddir;
  dri_dir->readdir = drm_dri_readdir;
  dri_dir->finddir = drm_dri_finddir;
}

static vfs_node_t *drm_alloc_client_node(void) {

  /* Allocate per-client drm_file */
  struct drm_file *file = ascentdrm_file_alloc(&global_ascentdrm_dev);
  if (!file)
    return NULL;

  /* Allocate a fresh non-persistent clone node */
  vfs_node_t *clone = kmalloc(sizeof(vfs_node_t));
  if (!clone) {
    ascentdrm_file_free(file);
    return NULL;
  }
  vfs_node_init(clone);
  strcpy(clone->name, ascentdrm_card_name);
  clone->flags = FS_CHARDEV; /* non-persistent: freed when refcount→0 */
  clone->mask = 0666;
  clone->inode = (226U << 8) | (uint32_t)ascentdrm_card_minor; /* makedev(226,N) — DRM major:minor */
  clone->device = file;            /* ← per-client state */
  clone->ioctl = drm_ioctl;
  clone->mmap = drm_vfs_mmap;
  /* Native GEM mappings pin their frames per PTE (see drm_vfs_mmap). PRIME
   * mappings go through Linux f_op->mmap and carry linux_vma, which the
   * teardown paths treat as reference-free. */
  clone->mmap_shared_pmm_refs = true;
  clone->mmap_private_pmm_refs = true;
  clone->open = drm_open;
  clone->close = drm_close;
  clone->read = drm_read;
  clone->poll = drm_poll;
  clone->wait_queue = &file->event_wq;
  clone->refcount = 0; /* first vfs_open() creates the fd reference */

  return clone;
}
vfs_node_t *ascentdrm_create_client_node(void) {
  return drm_alloc_client_node();
}

bool ascentdrm_is_card_node(vfs_node_t *node) {
  return node == &drm_card_metadata_node;
}

/* ── Init ────────────────────────────────────────────────────────────────── */

void ascentdrm_init(void) {
  memset(&global_ascentdrm_dev, 0, sizeof(struct drm_device));
  global_ascentdrm_dev.name = "card0";
  global_ascentdrm_dev.next_gem_handle = 1;
  global_ascentdrm_dev.next_kms_id = 1000;
  global_ascentdrm_dev.next_blob_id = 1;
  global_ascentdrm_dev.next_prime_id = 1;
  spinlock_init(&global_ascentdrm_dev.lock);
  INIT_LIST_HEAD(&global_ascentdrm_dev.gem_objects);
  INIT_LIST_HEAD(&global_ascentdrm_dev.kms_objects);
  INIT_LIST_HEAD(&global_ascentdrm_dev.event_queue);
  INIT_LIST_HEAD(&global_ascentdrm_dev.blob_objects);
  INIT_LIST_HEAD(&global_ascentdrm_dev.file_list);
  wait_queue_init(&global_ascentdrm_dev.event_wq);
  ascentdrm_kms_init(&global_ascentdrm_dev);

  /* Bridge hardware framebuffer as a global GEM object */
  void *fb_base = fb_get_base();
  if (fb_base) {
    uint64_t fb_phys =
        vmm_virt_to_phys(vmm_get_active_pml4(), (uint64_t)fb_base);
    size_t fb_size = fb_get_height() * fb_get_pitch();
    struct drm_gem_object *fb_obj = kmalloc(sizeof(struct drm_gem_object));
    if (fb_obj) {
      memset(fb_obj, 0, sizeof(struct drm_gem_object));
      fb_obj->dev = &global_ascentdrm_dev;
      fb_obj->size = fb_size;
      fb_obj->phys_addr = fb_phys;
      fb_obj->virt_addr = fb_base;
      fb_obj->cache_mode = DRM_GEM_CACHE_WC;
      __atomic_store_n(&fb_obj->refcount, 1, __ATOMIC_RELAXED);
      fb_obj->handle = 0xF0B0;
      spinlock_acquire(&global_ascentdrm_dev.lock);
      list_add_tail(&fb_obj->list, &global_ascentdrm_dev.gem_objects);
      spinlock_release(&global_ascentdrm_dev.lock);
      kprintf("%s", ("[DRM] Bridged HW framebuffer to GEM handle 0xF0B0\n"));
    }
  }
}

int ascentdrm_get_card_minor(void) { return ascentdrm_card_minor; }
bool ascentdrm_is_card_registered(void) { return ascentdrm_card_registered; }

void ascentdrm_register_vfs(void) {
#ifdef LINUXKPI_LINUX_IMPORTED
  extern int linuxkpi_ascentdrm_primary_reserve(void);
  extern int linuxkpi_drm_modeset_registered(void);
  /* A probed hardware DRM device (i915/amdgpu/nouveau) owns the display
   * pipe; the firmware GOP framebuffer it displaced must not also appear
   * as a competing card with a connected connector. The virtio GPU hooks
   * bind through this driver, so it stays when virtio is the backend.
   * When the hardware probe failed, no primary minor is registered and
   * the firmware card remains as the fallback. */
  if (!virtio_gpu_is_initialized() && linuxkpi_drm_modeset_registered()) {
    drm_dri_ensure_dir();
    kprintf("[DRM] Firmware framebuffer card suppressed; hardware DRM present\n");
    return;
  }
  int reserved = linuxkpi_ascentdrm_primary_reserve();
  if (reserved >= 0)
    ascentdrm_card_minor = reserved;
#endif
  snprintf(ascentdrm_card_name, sizeof(ascentdrm_card_name), "card%d",
           ascentdrm_card_minor);
  global_ascentdrm_dev.name = ascentdrm_card_name;

  vfs_node_init(&drm_card_metadata_node);
  strcpy(drm_card_metadata_node.name, ascentdrm_card_name);
  drm_card_metadata_node.flags = FS_CHARDEV | FS_PERSISTENT;
  drm_card_metadata_node.mask = 0666;
  drm_card_metadata_node.inode = (226U << 8) | (uint32_t)ascentdrm_card_minor;
  drm_card_metadata_node.device = &global_ascentdrm_dev;
  drm_card_metadata_node.open_instance = drm_open_instance;
  drm_card_metadata_node.refcount = 1;

  drm_dri_ensure_dir();

  ascentdrm_card_registered = true;
  kprintf("[DRM] Registered /dev/dri/%s (per-client mode)\n", ascentdrm_card_name);
}
static vfs_node_t *drm_open_instance(vfs_node_t *metadata) {
  (void)metadata;
  return drm_alloc_client_node();
}

/* The Linux xarray allocator is initialized after native devfs. Reserve
 * a render minor only once LinuxKPI bring-up has completed. */
void ascentdrm_register_render_vfs(void) {
#ifdef LINUXKPI_LINUX_IMPORTED
  if (virtio_gpu_virgl_enabled()) {
    extern int linuxkpi_virgl_render_reserve(void);
    extern void linuxkpi_virgl_render_release(unsigned int);
    virgl_render_minor = linuxkpi_virgl_render_reserve();
    if (virgl_render_minor >= 0) {
      char name[24];
      snprintf(name, sizeof(name), "renderD%d", virgl_render_minor);
      if (asc_vfs_register_devnode_at("dri", name,
              (226U << 20) | virgl_render_minor, drm_render_open)) {
        linuxkpi_virgl_render_release(virgl_render_minor);
        virgl_render_minor = -1;
      } else {
        const struct pci_device *pci = virtio_gpu_pci_device();
        char bdf[24];
        snprintf(bdf, sizeof(bdf), "0000:%02x:%02x.%u", pci->bus, pci->slot, pci->func);
        asc_sysfs_drm_minor_add(asc_sysfs_dir_by_path("/sys/class/drm"),
            name, bdf, NULL, NULL, 226, virgl_render_minor);
      }
    }
  }
#endif
}
