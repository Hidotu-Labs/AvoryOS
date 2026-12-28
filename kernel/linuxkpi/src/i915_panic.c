/* Show the kernel panic screen and hang reports while i915 owns the display.
 *
 * A panic cannot draw into the buffer the desktop or a game is showing: the
 * newest commit may still wait for the GPU, the GPU may still paint over it,
 * and mapping it needs the heap, whose lock a stopped CPU may hold. The boot
 * console's buffer has none of that. It is linear, stays mapped, and nothing
 * draws into it once a display server runs. So it stays pinned in the GTT with
 * the plane state that showed it, and a panic writes that state back to the
 * plane registers: no locks, no allocation, no GPU. */
#ifdef AVORYOS_I915_PANIC
#include <drm/drm_modeset_lock.h>
#include <drm/drm_plane.h>

#include "i915_vma.h"
#include "intel_uncore.h"
#include "display/intel_display_core.h"
#include "display/intel_display_types.h"
#include "display/intel_fb.h"

#include <linuxkpi/i915_panic.h>
#include <linuxkpi/log.h>

/* A plain copy: only the pointers the plane hooks follow (hw.fb, ggtt_vma)
 * have to stay valid, and the console's framebuffer and our pin keep them. */
static struct intel_plane_state kpi_panic_state;
static struct drm_device *kpi_panic_dev;
/* What the last SHOW wrote. HOLD runs every few milliseconds next to live
 * commits, which free the states they replace, so it uses these copies. */
static struct {
  struct intel_plane *plane;
  struct intel_crtc_state crtc;
} kpi_panic_shown[I915_MAX_PIPES];
static unsigned int kpi_panic_nr_shown;

void linuxkpi_i915_panic_save(struct drm_device *dev,
                              struct drm_framebuffer *fb) {
  struct drm_plane *plane;

  if (kpi_panic_dev || !fb)
    return;
  /* Display page tables would have to be pinned as well. */
  if (intel_fb_uses_dpt(fb))
    return;
  drm_for_each_plane(plane, dev) {
    if (plane->type != DRM_PLANE_TYPE_PRIMARY)
      continue;
    drm_modeset_lock(&plane->mutex, NULL);
    if (plane->state && plane->state->visible) {
      struct intel_plane_state *state = to_intel_plane_state(plane->state);
      if (state->hw.fb == fb && state->ggtt_vma) {
        /* The active commit holds a pin, so this only adds one to it. */
        __i915_vma_pin(state->ggtt_vma);
        memcpy(&kpi_panic_state, state, sizeof(kpi_panic_state));
        smp_store_release(&kpi_panic_dev, dev);
      }
    }
    drm_modeset_unlock(&plane->mutex);
    if (kpi_panic_dev) {
      kprintf("[I915] panic screen ready (GTT 0x%x)\n", kpi_panic_state.surf);
      return;
    }
  }
}

/* The console's framebuffer is about to go away. */
void linuxkpi_i915_panic_forget(struct drm_device *dev) {
  if (kpi_panic_dev != dev)
    return;
  WRITE_ONCE(kpi_panic_dev, NULL);
  i915_vma_unpin(kpi_panic_state.ggtt_vma);
}

static void kpi_panic_write(struct intel_plane *plane,
                            const struct intel_crtc_state *crtc) {
  if (plane->update_noarm)
    plane->update_noarm(NULL, plane, crtc, &kpi_panic_state);
  plane->update_arm(NULL, plane, crtc, &kpi_panic_state);
}

static const struct intel_crtc_state *kpi_panic_crtc(struct drm_plane *plane,
                                                     unsigned int width,
                                                     unsigned int height) {
  if (!plane->state || !plane->state->visible || !plane->state->crtc ||
      !plane->state->crtc->state)
    return NULL;
  const struct intel_crtc_state *crtc =
      to_intel_crtc_state(plane->state->crtc->state);
  int w = drm_rect_width(&crtc->pipe_src);
  int h = drm_rect_height(&crtc->pipe_src);
  if (!crtc->hw.active || w <= 0 || h <= 0 || w > (int)width ||
      h > (int)height)
    return NULL;
  /* From gen9 on a plane has its own size, which must match the pipe. */
  if (DISPLAY_VER(to_intel_display(plane->dev)) >= 9 &&
      (w != drm_rect_width(&kpi_panic_state.uapi.dst) ||
       h != drm_rect_height(&kpi_panic_state.uapi.dst)))
    return NULL;
  return crtc;
}

/* Interrupts are off. For a panic the other CPUs are stopped; for a hang
 * report they may still run, and a page flip then replaces the buffer until
 * the report is drawn again. */
bool linuxkpi_i915_panic_show(struct drm_device *dev, unsigned int *width,
                              unsigned int *height, enum kpi_panic_op op) {
  struct drm_plane *plane;
  bool shown = false;
  bool commit = op != KPI_PANIC_CHECK, locked = false;
  unsigned int fit_w = *width, fit_h = *height;
  struct intel_uncore *uncore;

  if (smp_load_acquire(&kpi_panic_dev) != dev)
    return false;
  /* Ivy Bridge can hang when two CPUs write registers in one cache line, so
   * take the register lock, but never wait for a holder that is stuck. In a
   * panic nobody else runs. */
  uncore = to_intel_uncore(dev);
  for (int i = 0; commit && op != KPI_PANIC_FINAL && !locked && i < 100000;
       i++) {
    locked = spin_trylock(&uncore->lock);
    if (!locked)
      cpu_relax();
  }
  if (op == KPI_PANIC_HOLD) {
    for (unsigned int i = 0; locked && i < kpi_panic_nr_shown; i++)
      kpi_panic_write(kpi_panic_shown[i].plane, &kpi_panic_shown[i].crtc);
    if (locked)
      spin_unlock(&uncore->lock);
    return locked;
  }
  if (commit)
    kpi_panic_nr_shown = 0;
  drm_for_each_plane(plane, dev) {
    struct intel_plane *iplane = to_intel_plane(plane);
    const struct intel_crtc_state *crtc = kpi_panic_crtc(plane, *width, *height);
    if (!crtc)
      continue;
    if (plane->type == DRM_PLANE_TYPE_OVERLAY) {
      if (op == KPI_PANIC_FINAL)
        iplane->disable_arm(NULL, iplane, crtc);
      continue;
    }
    if (plane->type != DRM_PLANE_TYPE_PRIMARY)
      continue;
    shown = true;
    if (commit) {
      if (kpi_panic_nr_shown < ARRAY_SIZE(kpi_panic_shown)) {
        kpi_panic_shown[kpi_panic_nr_shown].plane = iplane;
        memcpy(&kpi_panic_shown[kpi_panic_nr_shown++].crtc, crtc,
               sizeof(*crtc));
      }
      kpi_panic_write(iplane, crtc);
    } else {
      fit_w = min_t(unsigned int, fit_w, drm_rect_width(&crtc->pipe_src));
      fit_h = min_t(unsigned int, fit_h, drm_rect_height(&crtc->pipe_src));
    }
  }
  if (locked)
    spin_unlock(&uncore->lock);
  if (shown && !commit) {
    *width = fit_w;
    *height = fit_h;
  }
  return shown;
}
#endif
