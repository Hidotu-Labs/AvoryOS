/* Lightweight drm_client -> native fb_global console bridge.
 *
 * Implements drm_client_setup() using the already-compiled drm_client /
 * drm_client_modeset core instead of Linux fbcon/vt.  When a KMS driver such as
 * amdgpu or bochs disables UEFI/BIOS GOP scanout during probe, this allocates
 * a dumb framebuffer, commits the preferred mode, and mirrors cached-backbuffer
 * dirty spans into it using WC streaming writes while KD_TEXT owns the display.
 */

#include <drm/clients/drm_client_setup.h>
#include <drm/drm_cache.h>
#include <drm/drm_crtc.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_modeset_lock.h>
#include <drm/drm_client.h>
#include <drm/drm_connector.h>
#include <drm/drm_drv.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_mode.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_panic.h>
#include <drm/drm_plane.h>
#include <drm/drm_print.h>

#include <linux/iosys-map.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#include <linuxkpi/drm_console.h>
#include <linuxkpi/i915_panic.h>
#include <linuxkpi/log.h>

#include "../../linux/drivers/gpu/drm/drm_internal.h"

struct kpi_drm_console {
  struct drm_client_dev client;
  struct drm_client_buffer *buffer;
  struct iosys_map map;
  u32 width;
  u32 height;
  u32 pitch;
  bool active;
  /* i915 vmaps dumb buffers write-back and expects the client to flush
   * (drm_client_framebuffer_flush -> clflush) before scanout, which does not
   * snoop the CPU cache. Console writes run under a spinlock with IRQs off,
   * so clflush the written lines directly instead. */
  bool clflush;
};

static struct kpi_drm_console *kpi_console_client;
/* Console writes may run with IRQs disabled. Protect the selected client and
 * drain its in-flight blits before releasing or remapping the buffer. DRM
 * serializes the client callbacks. Never call a DRM callback under this lock. */
static DEFINE_SPINLOCK(kpi_console_lock);
/* Undoes lockdiag's direct draw; set up with the i915 console. */
static struct delayed_work ld_drm_restore_work;
static void ld_drm_restore_fn(struct work_struct *work);

static inline u8 *kpi_drm_console_dst(const struct kpi_drm_console *con) {
  return con->map.is_iomem ? (u8 __force *)con->map.vaddr_iomem
                           : (u8 *)con->map.vaddr;
}

static void kpi_drm_console_flush(const struct kpi_drm_console *con,
                                  size_t off, size_t len) {
  if (con->clflush && !con->map.is_iomem && len)
    drm_clflush_virt_range(kpi_drm_console_dst(con) + off, len);
}

static void kpi_drm_console_blit(struct kpi_drm_console *con,
                                 const void *src_base, u32 fw, u32 fh,
                                 u32 fpitch, u32 src_y_off, u32 dst_x,
                                 u32 dst_y, u32 w, u32 h) {
  u8 *dst_base;
  u32 max_w, max_h;
  size_t row_bytes;

  if (!con || !con->buffer || iosys_map_is_null(&con->map))
    return;
  if (!src_base || !fw || !fh || !fpitch || !w || !h)
    return;
  if (src_y_off >= fh)
    return;
  if (h > fh - src_y_off)
    h = fh - src_y_off;

  max_w = fw < con->width ? fw : con->width;
  max_h = fh < con->height ? fh : con->height;
  if (dst_x >= max_w || dst_y >= max_h)
    return;
  if (w > max_w - dst_x)
    w = max_w - dst_x;
  if (h > max_h - dst_y)
    h = max_h - dst_y;
  if (!w || !h)
    return;

  dst_base = kpi_drm_console_dst(con);
  if (dst_x == 0 && w == max_w && fpitch == con->pitch) {
    linuxkpi_memcpy_to_wc(
        dst_base + (size_t)dst_y * con->pitch,
        (const u8 *)src_base + (size_t)src_y_off * fpitch, (size_t)h * fpitch);
    kpi_drm_console_flush(con, (size_t)dst_y * con->pitch, (size_t)h * fpitch);
  } else {
    row_bytes = (size_t)w * 4;
    for (u32 r = 0; r < h; r++) {
      size_t src_off = (size_t)(src_y_off + r) * fpitch + (size_t)dst_x * 4;
      size_t dst_off = (size_t)(dst_y + r) * con->pitch + (size_t)dst_x * 4;
      linuxkpi_memcpy_to_wc(dst_base + dst_off,
                            (const u8 *)src_base + src_off, row_bytes);
      kpi_drm_console_flush(con, dst_off, row_bytes);
    }
  }
}

static void kpi_drm_console_sync_full(struct kpi_drm_console *con) {
  unsigned int fw = 0, fh = 0, fpitch = 0, y_origin = 0;
  _Bool is_gfx = 0;
  const void *src =
      linuxkpi_native_fb_snapshot(&fw, &fh, &fpitch, &y_origin, &is_gfx);

  if (is_gfx || !src || !fw || !fh || !fpitch)
    return;
  if (__atomic_load_n(&con->client.dev->master, __ATOMIC_RELAXED) != NULL)
    return;

  if (fw < con->width) {
    u32 rows = fh < con->height ? fh : con->height;
    size_t tail_bytes = (size_t)(con->width - fw) * 4;
    for (u32 r = 0; r < rows; r++)
      iosys_map_memset(&con->map, (size_t)r * con->pitch + (size_t)fw * 4, 0,
                       tail_bytes);
  }
  if (fh < con->height) {
    iosys_map_memset(&con->map, (size_t)fh * con->pitch, 0,
                     (size_t)(con->height - fh) * con->pitch);
  }

  if (y_origin >= fh)
    y_origin = 0;
  u32 top_rows = fh - y_origin;
  kpi_drm_console_blit(con, src, fw, fh, fpitch, y_origin, 0, 0, fw, top_rows);
  if (y_origin > 0) {
    kpi_drm_console_blit(con, src, fw, fh, fpitch, 0, 0, top_rows, fw,
                         y_origin);
  }
  /* The tail memsets above use ordinary stores; blits flushed themselves. */
  kpi_drm_console_flush(con, 0, (size_t)con->pitch * con->height);
  wmb();
}

/* True when every CRTC of the console's configuration is still active and
 * scanning out the console framebuffer with no other plane left enabled on it
 * by a former master: the hardware already shows the console. */
static bool kpi_drm_console_scanout_intact(struct kpi_drm_console *con) {
  struct drm_client_dev *client = &con->client;
  struct drm_device *dev = client->dev;
  struct drm_mode_set *modeset;
  struct drm_plane *plane;
  bool intact = true, any = false;

  if (!con->buffer || !con->buffer->fb || !drm_drv_uses_atomic_modeset(dev))
    return false;

  mutex_lock(&client->modeset_mutex);
  drm_modeset_lock_all(dev);
  drm_client_for_each_modeset(modeset, client) {
    struct drm_crtc *crtc = modeset->crtc;

    if (!modeset->mode)
      continue;
    any = true;
    if (!crtc || !crtc->state || !crtc->state->active || !crtc->primary ||
        !crtc->primary->state || crtc->primary->state->crtc != crtc ||
        crtc->primary->state->fb != con->buffer->fb) {
      intact = false;
      break;
    }
    drm_for_each_plane(plane, dev) {
      if (plane != crtc->primary && plane->state &&
          plane->state->crtc == crtc && plane->state->fb) {
        intact = false;
        break;
      }
    }
    if (!intact)
      break;
  }
  drm_modeset_unlock_all(dev);
  mutex_unlock(&client->modeset_mutex);
  return intact && any;
}

static int kpi_drm_client_setup_modeset(struct kpi_drm_console *con) {
  struct drm_client_dev *client = &con->client;
  struct drm_device *dev = client->dev;
  struct drm_mode_set *modeset;
  u32 fb_w = 0, fb_h = 0;
  struct drm_client_buffer *buffer;
  struct iosys_map map;
  unsigned long flags;
  int ret;

  if (con->buffer) {
    /* restore() runs on every last close of the card and hotplug() on every
     * connector poll. When nobody changed the display meanwhile, re-committing
     * is at best a fastset and on i915 can become a full modeset: a visible
     * black blink. Just repaint the buffer that is already scanned out. */
    if (kpi_drm_console_scanout_intact(con)) {
      kpi_drm_console_sync_full(con);
      return 0;
    }
    spin_lock_irqsave(&kpi_console_lock, flags);
    con->active = false;
    spin_unlock_irqrestore(&kpi_console_lock, flags);
    if (!iosys_map_is_null(&con->map)) {
      drm_client_buffer_vunmap(con->buffer);
      iosys_map_clear(&con->map);
    }
    ret = drm_client_modeset_commit_locked(client);
    if (ret)
      return ret;
    ret = drm_client_buffer_vmap(con->buffer, &map);
    if (ret)
      return ret;
    con->map = map;
    kpi_drm_console_sync_full(con);
    if (con->clflush && linuxkpi_i915_panic_save)
      linuxkpi_i915_panic_save(dev, con->buffer->fb);
    spin_lock_irqsave(&kpi_console_lock, flags);
    con->active = true;
    spin_unlock_irqrestore(&kpi_console_lock, flags);
    return 0;
  }

  bool is_i915 = dev->driver && dev->driver->name &&
                 !strcmp(dev->driver->name, "i915");
  ret = drm_client_modeset_probe(client, 0, 0);
  if (ret) {
    if (is_i915)
      kprintf("[I915] drm_client modeset_probe failed ret=%d\n", ret);
    return ret;
  }

  mutex_lock(&client->modeset_mutex);
  drm_client_for_each_modeset(modeset, client) {
    if (!modeset->mode)
      continue;
    if (modeset->x + modeset->mode->hdisplay > fb_w)
      fb_w = modeset->x + modeset->mode->hdisplay;
    if (modeset->y + modeset->mode->vdisplay > fb_h)
      fb_h = modeset->y + modeset->mode->vdisplay;
  }
  mutex_unlock(&client->modeset_mutex);

  if (!fb_w || !fb_h)
    return 0;

  buffer = drm_client_framebuffer_create(client, fb_w, fb_h, DRM_FORMAT_XRGB8888);
  if (IS_ERR(buffer)) {
    if (is_i915)
      kprintf("[I915] drm_client framebuffer_create failed ret=%ld\n",
              PTR_ERR(buffer));
    return PTR_ERR(buffer);
  }

  mutex_lock(&client->modeset_mutex);
  drm_client_for_each_modeset(modeset, client) {
    if (modeset->mode)
      modeset->fb = buffer->fb;
  }
  mutex_unlock(&client->modeset_mutex);

  if (is_i915) {
    /* UMA driver: vmap and copy the console before switching scanout so the
     * panel never flashes blank prior to the first blit. Also drop
     * master_mutex during probe/alloc/vmap (see kpi_drm_client_update) so
     * userspace open("/dev/dri/card0") never deadlocks behind a slow probe. */
    ret = drm_client_buffer_vmap(buffer, &map);
    if (ret) {
      kprintf("[I915] drm_client buffer_vmap failed ret=%d\n", ret);
      drm_client_framebuffer_delete(buffer);
      return ret;
    }
    con->buffer = buffer;
    con->map = map;
    con->width = fb_w;
    con->height = fb_h;
    con->pitch = buffer->pitch;
    con->clflush = true;
    INIT_DELAYED_WORK(&ld_drm_restore_work, ld_drm_restore_fn);
    kpi_drm_console_sync_full(con);
    if (!drm_master_internal_acquire(dev)) {
      drm_client_buffer_vunmap(buffer);
      iosys_map_clear(&con->map);
      con->buffer = NULL;
      drm_client_framebuffer_delete(buffer);
      return 0;
    }
    ret = drm_client_modeset_commit_locked(client);
    drm_master_internal_release(dev);
    if (ret) {
      kprintf("[I915] drm_client modeset_commit_locked failed ret=%d\n", ret);
      drm_client_buffer_vunmap(buffer);
      iosys_map_clear(&con->map);
      con->buffer = NULL;
      drm_client_framebuffer_delete(buffer);
      return ret;
    }
    if (linuxkpi_i915_panic_save)
      linuxkpi_i915_panic_save(dev, buffer->fb);
  } else {
    /* Commit before vmap so TTM drivers (amdgpu/bochs) migrate and pin the
     * dumb buffer into its final VRAM scanout location before mapping it. */
    ret = drm_client_modeset_commit_locked(client);
    if (ret) {
      drm_client_framebuffer_delete(buffer);
      return ret;
    }

    ret = drm_client_buffer_vmap(buffer, &map);
    if (ret) {
      drm_client_framebuffer_delete(buffer);
      return ret;
    }

    con->buffer = buffer;
    con->map = map;
    con->width = fb_w;
    con->height = fb_h;
    con->pitch = buffer->pitch;

    kpi_drm_console_sync_full(con);
  }
  spin_lock_irqsave(&kpi_console_lock, flags);
  con->active = true;
  if (!kpi_console_client ||
      (dev->driver && !strcmp(dev->driver->name, "amdgpu")))
    kpi_console_client = con;
  spin_unlock_irqrestore(&kpi_console_lock, flags);

  kprintf("[OK] LinuxKPI: drm_client fb console ready for %s (%ux%u pitch=%u)\n",
        dev->driver ? dev->driver->name : "drm", fb_w, fb_h, buffer->pitch);
  return 0;
}

static int kpi_drm_client_update(struct drm_client_dev *client) {
  struct kpi_drm_console *con = container_of(client, struct kpi_drm_console, client);
  struct drm_device *dev = client->dev;
  bool is_i915 = dev->driver && dev->driver->name &&
                 !strcmp(dev->driver->name, "i915");
  int ret;

  /* Leave the framebuffer intact while a userspace master owns the display.
   * For i915 initial setup (con->buffer == NULL), release master_mutex before
   * probing/allocating/vmapping so userspace open("/dev/dri/card0") never
   * deadlocks behind a slow connector probe; commit re-acquires it. */
  if (!drm_master_internal_acquire(dev))
    return 0;
  if (is_i915 && !con->buffer) {
    drm_master_internal_release(dev);
    return kpi_drm_client_setup_modeset(con);
  }

  ret = kpi_drm_client_setup_modeset(con);
  drm_master_internal_release(dev);
  return ret;
}

static void kpi_drm_client_unregister(struct drm_client_dev *client) {
  struct kpi_drm_console *con = container_of(client, struct kpi_drm_console, client);
  unsigned long flags;

  spin_lock_irqsave(&kpi_console_lock, flags);
  con->active = false;
  if (kpi_console_client == con)
    kpi_console_client = NULL;
  spin_unlock_irqrestore(&kpi_console_lock, flags);

  if (con->buffer) {
    if (con->clflush && linuxkpi_i915_panic_forget)
      linuxkpi_i915_panic_forget(client->dev);
    if (!iosys_map_is_null(&con->map)) {
      drm_client_buffer_vunmap(con->buffer);
      iosys_map_clear(&con->map);
    }
    drm_client_framebuffer_delete(con->buffer);
    con->buffer = NULL;
  }
  drm_client_release(client);
  kfree(con);
}

static const struct drm_client_funcs kpi_drm_client_funcs = {
    .owner = THIS_MODULE,
    .unregister = kpi_drm_client_unregister,
    .restore = kpi_drm_client_update,
    .hotplug = kpi_drm_client_update,
};

void drm_client_setup(struct drm_device *dev,
                      const struct drm_format_info *format) {
  struct kpi_drm_console *con;
  int ret;

  (void)format;
  if (!dev || !dev->driver || !dev->driver->dumb_create ||
      !drm_core_check_feature(dev, DRIVER_MODESET))
    return;

  if (dev->driver->name && !strcmp(dev->driver->name, "vkms"))
    return;

  /* Do not steal the EFIFB console on virtual-only devices (e.g. amdgpu_vkms
   * on displayless dGPUs); keep console output on the real firmware FB. */
  {
    struct drm_connector_list_iter conn_iter;
    struct drm_connector *conn;
    bool has_real = false;
    drm_connector_list_iter_begin(dev, &conn_iter);
    drm_for_each_connector_iter(conn, &conn_iter) {
      if (conn->connector_type != DRM_MODE_CONNECTOR_VIRTUAL) {
        has_real = true;
        break;
      }
    }
    drm_connector_list_iter_end(&conn_iter);
    if (!has_real)
      return;
  }

  con = kzalloc(sizeof(*con), GFP_KERNEL);
  if (!con)
    return;

  ret = drm_client_init(dev, &con->client, "avoryfb", &kpi_drm_client_funcs);
  if (ret) {
    kfree(con);
    return;
  }

  drm_client_register(&con->client);
}

void drm_client_setup_with_fourcc(struct drm_device *dev, u32 fourcc) {
  (void)fourcc;
  drm_client_setup(dev, NULL);
}

void drm_client_setup_with_color_mode(struct drm_device *dev,
                                      unsigned int color_mode) {
  (void)color_mode;
  drm_client_setup(dev, NULL);
}

static bool kpi_drm_console_can_blit(const struct kpi_drm_console *con) {
  _Bool is_gfx = 0;

  if (!con || !con->active)
    return false;

  (void)linuxkpi_native_fb_snapshot(NULL, NULL, NULL, NULL, &is_gfx);
  return !is_gfx &&
         __atomic_load_n(&con->client.dev->master, __ATOMIC_RELAXED) == NULL;
}

_Bool linuxkpi_drm_console_owns_scanout(void) {
  unsigned long flags;
  bool owns;

  /* Once a LinuxKPI DRM console client has taken over scanout, fb_draw.c must
   * never fall back to the legacy GOP front buffer (which can alias reclaimed
   * VRAM). Actual console blits are still gated on kpi_drm_console_can_blit()
   * inside linuxkpi_drm_console_blit_rect(). */
  spin_lock_irqsave(&kpi_console_lock, flags);
  owns = (kpi_console_client != NULL && kpi_console_client->active);
  spin_unlock_irqrestore(&kpi_console_lock, flags);
  return owns;
}

void linuxkpi_drm_console_enter_graphics(void) {
  struct kpi_drm_console *con;
  unsigned long flags;

  /* The VT switched to KD_GRAPHICS (Xorg/SDDM take the display): blank the
   * console scanout buffer so the display server's initial copy of it
   * (-background none) is black, not stale console text. Only this switch
   * blanks: a plain open() of the card node (udev, logind, Mesa probes) must
   * not, or every short-lived opener flashes the TTY black. Console blits stay
   * off in KD_GRAPHICS; KD_TEXT redraws through console_redraw_all(). */
  spin_lock_irqsave(&kpi_console_lock, flags);
  con = kpi_console_client;
  if (con && con->active && con->buffer && !iosys_map_is_null(&con->map)) {
    iosys_map_memset(&con->map, 0, 0, (size_t)con->pitch * con->height);
    kpi_drm_console_flush(con, 0, (size_t)con->pitch * con->height);
    wmb();
  }
  spin_unlock_irqrestore(&kpi_console_lock, flags);
}

void linuxkpi_drm_console_blit_rect(const void *src_base, unsigned int src_w,
                                    unsigned int src_h, unsigned int src_pitch,
                                    unsigned int src_y_off,
                                    unsigned int dst_x, unsigned int dst_y,
                                    unsigned int w, unsigned int h) {
  struct kpi_drm_console *con;
  unsigned long flags;

  spin_lock_irqsave(&kpi_console_lock, flags);
  con = kpi_console_client;
  if (kpi_drm_console_can_blit(con)) {
    kpi_drm_console_blit(con, src_base, src_w, src_h, src_pitch, src_y_off,
                        dst_x, dst_y, w, h);
    /* Drain the WC stores before the writer can unmap the aperture. */
    wmb();
  }
  spin_unlock_irqrestore(&kpi_console_lock, flags);
}

/* The panic path reads the console without its lock: a stopped CPU may hold it,
 * and every other CPU is halted. */
_Bool linuxkpi_drm_panic_begin(unsigned int *w, unsigned int *h,
                               unsigned int *pitch, void **vaddr) {
  struct kpi_drm_console *con =
      __atomic_load_n(&kpi_console_client, __ATOMIC_ACQUIRE);
  if (!con || !con->active || !con->clflush || !con->buffer ||
      iosys_map_is_null(&con->map) || !linuxkpi_i915_panic_show)
    return 0;
  *w = con->width;
  *h = con->height;
  if (!linuxkpi_i915_panic_show(con->client.dev, w, h, KPI_PANIC_CHECK))
    return 0;
  *pitch = con->pitch;
  *vaddr = kpi_drm_console_dst(con);
  return 1;
}

static void kpi_drm_panic_commit(enum kpi_panic_op op) {
  struct kpi_drm_console *con =
      __atomic_load_n(&kpi_console_client, __ATOMIC_ACQUIRE);
  if (!con)
    return;
  unsigned int w = con->width, h = con->height;
  wmb();
  kpi_drm_console_flush(con, 0, (size_t)con->pitch * con->height);
  linuxkpi_i915_panic_show(con->client.dev, &w, &h, op);
}

void linuxkpi_drm_panic_show(void) { kpi_drm_panic_commit(KPI_PANIC_FINAL); }

static struct drm_scanout_buffer ld_drm_sb;
/* i915 plane whose panic_flush() must follow the current direct draw. */
static struct drm_plane *ld_drm_flush_plane;
/* CPU mapping to clflush after drawing: the display does not snoop. */
static void *ld_drm_flush_vaddr;
static size_t ld_drm_flush_len;
static bool ld_drm_plane_dirty;
/* Drawing into the console's own buffer, shown by linuxkpi_drm_direct_flush(). */
static bool ld_drm_private;

_Bool linuxkpi_drm_direct_is_private(void) { return ld_drm_private; }

_Bool linuxkpi_drm_direct_begin(unsigned int *w, unsigned int *h,
                                unsigned int *pitch, void **vaddr_out) {
  struct kpi_drm_console *con =
      __atomic_load_n(&kpi_console_client, __ATOMIC_ACQUIRE);
  ld_drm_flush_plane = NULL;
  ld_drm_flush_vaddr = NULL;
  if (!con || !con->client.dev)
    return 0;

  /* Not the buffer of the newest commit below: in a game its flip may still
   * wait for the GPU, or never come, and the GPU may paint over it. */
  unsigned int pw = 0, ph = 0, ppitch = 0;
  void *pvaddr = NULL;
  ld_drm_private = linuxkpi_drm_panic_begin(&pw, &ph, &ppitch, &pvaddr);
  if (ld_drm_private) {
    memset(&ld_drm_sb, 0, sizeof(ld_drm_sb));
    if (w) *w = pw;
    if (h) *h = ph;
    if (pitch) *pitch = ppitch;
    if (vaddr_out) *vaddr_out = pvaddr;
    return 1;
  }

  struct drm_plane *plane;
  drm_for_each_plane(plane, con->client.dev) {
    if (plane->type != DRM_PLANE_TYPE_PRIMARY || !plane->helper_private ||
        !plane->helper_private->get_scanout_buffer)
      continue;
    memset(&ld_drm_sb, 0, sizeof(ld_drm_sb));
    if (plane->helper_private->get_scanout_buffer(plane, &ld_drm_sb) == 0 &&
        ld_drm_sb.width > 0 && ld_drm_sb.height > 0) {
      /* i915 expects linear pixels here and turns off scanout tiling in
       * panic_flush(); con->clflush marks the i915 console. */
      if (con->clflush && plane->helper_private->panic_flush)
        ld_drm_flush_plane = plane;
      /* set_pixel takes precedence over map (see struct drm_scanout_buffer). */
      if (!ld_drm_sb.set_pixel && !iosys_map_is_null(&ld_drm_sb.map[0])) {
        if (con->clflush && !ld_drm_sb.map[0].is_iomem) {
          ld_drm_flush_vaddr = ld_drm_sb.map[0].vaddr;
          ld_drm_flush_len = (size_t)ld_drm_sb.pitch[0] * ld_drm_sb.height;
        }
        if (w) *w = ld_drm_sb.width;
        if (h) *h = ld_drm_sb.height;
        if (pitch) *pitch = ld_drm_sb.pitch[0];
        if (vaddr_out) {
          *vaddr_out = ld_drm_sb.map[0].is_iomem
                           ? (void __force *)ld_drm_sb.map[0].vaddr_iomem
                           : ld_drm_sb.map[0].vaddr;
        }
        return 1;
      }
      if (ld_drm_sb.set_pixel) {
        if (w) *w = ld_drm_sb.width;
        if (h) *h = ld_drm_sb.height;
        if (pitch) *pitch = ld_drm_sb.pitch[0];
        if (vaddr_out) *vaddr_out = NULL;
        return 1;
      }
    }
  }

  if (con->active && !iosys_map_is_null(&con->map) && con->width > 0 &&
      con->height > 0) {
    memset(&ld_drm_sb, 0, sizeof(ld_drm_sb));
    if (w) *w = con->width;
    if (h) *h = con->height;
    if (pitch) *pitch = con->pitch;
    if (vaddr_out) *vaddr_out = kpi_drm_console_dst(con);
    if (con->clflush && !con->map.is_iomem) {
      ld_drm_flush_vaddr = con->map.vaddr;
      ld_drm_flush_len = (size_t)con->pitch * con->height;
    }
    return 1;
  }

  return 0;
}

void linuxkpi_drm_direct_put_pixel(unsigned int x, unsigned int y,
                                   unsigned int rgb) {
  if (ld_drm_sb.set_pixel)
    ld_drm_sb.set_pixel(&ld_drm_sb, x, y, rgb);
}

void linuxkpi_drm_direct_flush(void) {
  if (ld_drm_private) {
    kpi_drm_panic_commit(KPI_PANIC_SHOW);
    __atomic_store_n(&ld_drm_plane_dirty, true, __ATOMIC_RELEASE);
    return;
  }
  wmb();
  if (ld_drm_flush_vaddr)
    drm_clflush_virt_range(ld_drm_flush_vaddr, ld_drm_flush_len);
  if (ld_drm_flush_plane) {
    /* Flushes and frees the per-draw page list, then scans out linearly.
     * Plain register writes: safe with IRQs off and CPUs stuck. */
    ld_drm_flush_plane->helper_private->panic_flush(ld_drm_flush_plane);
    __atomic_store_n(&ld_drm_plane_dirty, true, __ATOMIC_RELEASE);
  }
  ld_drm_flush_plane = NULL;
  ld_drm_flush_vaddr = NULL;
}

void linuxkpi_drm_direct_hold(void) {
  struct kpi_drm_console *con =
      __atomic_load_n(&kpi_console_client, __ATOMIC_ACQUIRE);
  unsigned int w = 0, h = 0;
  if (ld_drm_private && con && con->active)
    linuxkpi_i915_panic_show(con->client.dev, &w, &h, KPI_PANIC_HOLD);
}

/* Re-commit what each plane shows: i915 rewrites the whole plane control
 * register, tiling included. */
static void ld_drm_restore_fn(struct work_struct *work) {
  struct drm_device *dev = NULL;
  struct drm_plane *plane;
  unsigned long flags;

  (void)work;
  if (!__atomic_exchange_n(&ld_drm_plane_dirty, false, __ATOMIC_ACQ_REL))
    return;
  spin_lock_irqsave(&kpi_console_lock, flags);
  if (kpi_console_client) {
    dev = kpi_console_client->client.dev;
    /* On a text console the report was drawn over the text itself. */
    if (kpi_drm_console_can_blit(kpi_console_client))
      kpi_drm_console_sync_full(kpi_console_client);
  }
  spin_unlock_irqrestore(&kpi_console_lock, flags);
  if (!dev || !drm_drv_uses_atomic_modeset(dev))
    return;

  drm_for_each_plane(plane, dev) {
    struct drm_framebuffer *fb = NULL;

    if (plane->type != DRM_PLANE_TYPE_PRIMARY)
      continue;
    drm_modeset_lock(&plane->mutex, NULL);
    if (plane->state && plane->state->fb) {
      fb = plane->state->fb;
      drm_framebuffer_get(fb);
    }
    drm_modeset_unlock(&plane->mutex);
    if (!fb)
      continue;
    drm_atomic_helper_dirtyfb(fb, NULL, 0, 0, NULL, 0);
    drm_framebuffer_put(fb);
  }
}

void linuxkpi_drm_direct_end(void) {
  /* Called from the keyboard interrupt. The delay lets a refresh already
   * running on another CPU finish first. */
  if (__atomic_load_n(&ld_drm_plane_dirty, __ATOMIC_ACQUIRE))
    schedule_delayed_work(&ld_drm_restore_work, msecs_to_jiffies(50));
}
