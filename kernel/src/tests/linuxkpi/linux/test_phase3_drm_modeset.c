/* Phase 3 DRM canary completion: atomic modeset, vblank and page-flip events.
 *
 * This is the kernel-side half of C4:
 *
 *   1. enable the DRM atomic client capability, then discover the vkms
 *      connector/CRTC/plane object IDs and the CRTC_ID / MODE_ID / ACTIVE /
 *      FB_ID property IDs (GETRESOURCES, GETPLANERESOURCES, GETCONNECTOR,
 *      MODE_OBJ_GETPROPERTIES + MODE_GETPROPERTY).
 *   2. CREATE_DUMB -> ADDFB2 (XRGB8888) -> MODE_CREATEPROPBLOB from the
 *      connector's first mode.
 *   3. MODE_ATOMIC with DRM_MODE_ATOMIC_ALLOW_MODESET + PAGE_FLIP_EVENT:
 *      connector CRTC_ID, CRTC MODE_ID/ACTIVE=1, plane FB_ID/CRTC_ID/rects.
 *   4. the pending-flip event must arrive through the Phase 2 poll bridge:
 *      asc_vfs_kernel_poll() sees POLLIN and asc_vfs_kernel_read() consumes the
 *      struct drm_event_vblank from drm_read().
 *   5. DRM_IOCTL_WAIT_VBLANK (relative, 1) must return, proving vkms's
 *      drm_crtc_vblank_on()/hrtimer vblank path is live.
 *   6. a 256-iteration GEM create/map/close loop with live-handle uniqueness
 *      and a stable PMM free-page count.
 *   7. a second commit disables the CRTC (ACTIVE=0, plane detached), then the
 *      blob/FB/handle are torn down.
 *
 * Like test_phase3_drm.c this runs from a kernel thread and maps a scratch
 * region into the user range of the active PML4 because DRM's ioctl wrapper
 * copies arguments and pointed-to arrays with copy_from_user()/put_user().
 * Two contiguous pages are mapped: GETCONNECTOR only copies the mode list when
 * the caller's capacity covers it, and vkms exposes 34 modes.
 */

#include "test_phase3_drm_modeset_internal.h"
#define P3M_OFF_PROPS 0x1c0
#define P3M_OFF_VALS 0x280

#define P3M_MODE_CAP 48
#define P3M_MODES(s) \
  ((struct drm_mode_modeinfo *)((char *)(s)->kva + P3M_OFF_MODE))

int p3m_get_resources(void *node, struct p3m_scratch *s,
                             uint32_t *crtc_id, uint32_t *connector_id) {
  struct drm_mode_card_res *res = P3M_STRUCT(s);
  uint32_t *ids = P3M_IDS(s);
  uint32_t ncrtc, nconn;
  int ret;

  memset(res, 0, sizeof(*res));
  ret = p3m_ioctl(node, DRM_IOCTL_MODE_GETRESOURCES);
  if (ret || !res->count_crtcs || !res->count_connectors)
    return ret ? ret : -1;
  ncrtc = res->count_crtcs;
  nconn = res->count_connectors;

  memset(res, 0, sizeof(*res));
  res->crtc_id_ptr = P3M_VA + P3M_OFF_IDS;
  res->connector_id_ptr = P3M_VA + P3M_OFF_IDS + 0x40;
  res->count_crtcs = ncrtc > 8 ? 8 : ncrtc;
  res->count_connectors = nconn > 8 ? 8 : nconn;
  ret = p3m_ioctl(node, DRM_IOCTL_MODE_GETRESOURCES);
  if (ret)
    return ret;

  *crtc_id = ids[0];
  *connector_id = ids[16];
  return (*crtc_id && *connector_id) ? 0 : -1;
}

int p3m_connector_modes(void *node, struct p3m_scratch *s,
                               uint32_t connector_id,
                               struct drm_mode_modeinfo *mode,
                               uint32_t *mode_count) {
  struct drm_mode_get_connector *con = P3M_STRUCT(s);
  uint32_t nmodes;
  int ret;

  memset(con, 0, sizeof(*con));
  con->connector_id = connector_id;
  ret = p3m_ioctl(node, DRM_IOCTL_MODE_GETCONNECTOR);
  if (ret || !con->count_modes)
    return ret ? ret : -1;
  nmodes = con->count_modes;

  memset(con, 0, sizeof(*con));
  con->connector_id = connector_id;
  con->count_modes = nmodes > P3M_MODE_CAP ? P3M_MODE_CAP : nmodes;
  con->modes_ptr = P3M_VA + P3M_OFF_MODE;
  ret = p3m_ioctl(node, DRM_IOCTL_MODE_GETCONNECTOR);
  if (ret)
    return ret;

  memcpy(mode, P3M_MODES(s), sizeof(*mode));
  *mode_count = nmodes;
  return 0;
}

int p3m_obj_props(void *node, struct p3m_scratch *s, uint32_t obj_id,
                         uint32_t obj_type, struct p3m_prop_set *out) {
  struct drm_mode_obj_get_properties *p = P3M_STRUCT(s);
  uint32_t total;
  int ret;

  memset(p, 0, sizeof(*p));
  p->obj_id = obj_id;
  p->obj_type = obj_type;
  ret = p3m_ioctl(node, DRM_IOCTL_MODE_OBJ_GETPROPERTIES);
  if (ret)
    return ret;
  total = p->count_props;
  if (!total)
    return -1;

  memset(p, 0, sizeof(*p));
  p->obj_id = obj_id;
  p->obj_type = obj_type;
  p->count_props = total > P3M_PROP_CAP ? P3M_PROP_CAP : total;
  p->props_ptr = P3M_VA + P3M_OFF_PROPS;
  p->prop_values_ptr = P3M_VA + P3M_OFF_VALS;
  ret = p3m_ioctl(node, DRM_IOCTL_MODE_OBJ_GETPROPERTIES);
  if (ret)
    return ret;

  out->count = total > P3M_PROP_CAP ? P3M_PROP_CAP : total;
  memcpy(out->ids, (char *)s->kva + P3M_OFF_PROPS, out->count * 4);
  memcpy(out->values, (char *)s->kva + P3M_OFF_VALS, out->count * 8);
  return 0;
}

/* ── dumb buffer + framebuffer ──────────────────────────────────────────── */

int p3m_dumb_create(void *node, struct p3m_scratch *s,
                           uint32_t *handle, uint32_t *pitch) {
  struct drm_mode_create_dumb *cd = P3M_STRUCT(s);
  int ret;

  memset(cd, 0, sizeof(*cd));
  cd->width = 64;
  cd->height = 64;
  cd->bpp = 32;
  ret = p3m_ioctl(node, DRM_IOCTL_MODE_CREATE_DUMB);
  if (ret || !cd->handle || !cd->pitch || !cd->size)
    return ret ? ret : -1;
  *handle = cd->handle;
  *pitch = cd->pitch;
  return 0;
}

static int p3m_dumb_map(void *node, struct p3m_scratch *s, uint32_t handle) {
  struct drm_mode_map_dumb *md = P3M_STRUCT(s);
  int ret;

  memset(md, 0, sizeof(*md));
  md->handle = handle;
  ret = p3m_ioctl(node, DRM_IOCTL_MODE_MAP_DUMB);
  return (ret || !md->offset) ? (ret ? ret : -1) : 0;
}

/* PMM free-count trace, bounded and failure-only in output: every measured
 * pass records one sample per iteration plus a 10 ms-resolution settle
 * window.  Classification: see p3m_gem_pass(); a recovered asymmetry dumps the nonzero steps and the allocator
 * component counters so the straggler can be attributed without a second
 * build.  The extended settle below is observed only on an already-failed
 * pass and also leaves the pass/fail outcome untouched. */
#define P3M_TRACE_CAP (512 + 128)

static unsigned long p3m_pmm_trace[P3M_TRACE_CAP];
static size_t p3m_pmm_trace_len;

static void p3m_pmm_sample(void) {
  if (p3m_pmm_trace_len < P3M_TRACE_CAP)
    p3m_pmm_trace[p3m_pmm_trace_len++] = asc_pmm_get_free_pages_total();
}

static void p3m_pmm_trace_reset(void) {
  p3m_pmm_trace_len = 0;
}

static void p3m_pmm_trace_dump(const char *tag) {
  uint64_t zero_hits, zero_misses, zero_refill;
  size_t zero_cached;

  kprintf("[INFO] LinuxKPI: vkms GEM %s PMM trace n=%zu pcp=%zu "
        "zero_pool=%zu\n",
        tag, p3m_pmm_trace_len, pmm_pcp_total_cached(),
        (pmm_zero_pool_stats(&zero_hits, &zero_misses, &zero_refill,
                             &zero_cached),
         zero_cached));
  for (size_t i = 1; i < p3m_pmm_trace_len; i++) {
    long delta = (long)p3m_pmm_trace[i] - (long)p3m_pmm_trace[i - 1];

    if (delta)
      kprintf("[INFO] LinuxKPI: vkms GEM %s trace[%zu]=%+ld (free=%lu)\n",
            tag, i, delta, p3m_pmm_trace[i]);
  }
  if (p3m_pmm_trace_len)
    kprintf("[INFO] LinuxKPI: vkms GEM %s trace end free=%lu\n", tag,
          p3m_pmm_trace[p3m_pmm_trace_len - 1]);
}

/* One measured pass: `loops` create/map/close cycles with two live buffers
 * each.  Handles must be distinct while both are open; the PMM free-page
 * count is sampled immediately (slab pages may still be in flight) and after
 * a short settle.  Returns <0 on a loop error, 0 when the count returned to
 * within a page of the pass baseline, 1 when more is missing.  One page can
 * stay in a slab whose free objects sit in another CPU's cache; the smallest
 * leak, 32 bytes per iteration, takes two. */
static int p3m_gem_pass(void *node, struct p3m_scratch *s, int loops,
                        unsigned long *immediate, unsigned long *settled) {
  unsigned long before, after, later;

  p3m_pmm_trace_reset();
  before = asc_pmm_get_free_pages_total();
  p3m_pmm_sample();
  for (int i = 0; i < loops; i++) {
    uint32_t h1, h2, p1, p2;

    if (p3m_dumb_create(node, s, &h1, &p1) ||
        p3m_dumb_create(node, s, &h2, &p2))
      return -1;
    if (h1 == h2)
      return -1;
    if (p3m_dumb_map(node, s, h1) || p3m_dumb_map(node, s, h2))
      return -1;
    if (p3m_gem_close(node, s, h1) || p3m_gem_close(node, s, h2))
      return -1;
    p3m_pmm_sample();
  }
  after = asc_pmm_get_free_pages_total();
  p3m_pmm_sample();
  /* Same 200 ms settle as before, decomposed into 10 ms steps for the
   * failure dump; the count remains exactly what the loop measures. */
  for (unsigned int waited = 10; waited <= 200; waited += 10) {
    msleep(10);
    p3m_pmm_sample();
  }
  later = p3m_pmm_trace_len ? p3m_pmm_trace[p3m_pmm_trace_len - 1]
                            : asc_pmm_get_free_pages_total();
  *immediate = before >= after ? before - after : 0;
  *settled = before >= later ? before - later : 0;
  return before > later + 1 ? 1 : 0;
}

/* Two measured passes of 256 iterations after a 64-iteration warm-up.  The
 * first pass can retain one allocator slab/PCP page while the caches reach the
 * loop's steady state (the same one-page noise the Phase 4 TTM suite reports
 * as delta=-1), so it is informational; the second pass runs on warm caches
 * and must be stable to a page.  A real per-iteration leak shows up there. */
int p3m_gem_loop(void *node, struct p3m_scratch *s,
                        unsigned long *immediate, unsigned long *settled) {
  enum { WARMUP = 64, LOOPS = 256 };
  unsigned long first_immediate, first_settled, second_immediate;
  int ret;

  for (int i = 0; i < WARMUP; i++) {
    uint32_t h, p;

    if (p3m_dumb_create(node, s, &h, &p) || p3m_dumb_map(node, s, h) ||
        p3m_gem_close(node, s, h))
      return -1;
  }

  pmm_sites_reset();
  heap_slab_dbg_on = 1;
  heap_slab_dbg_reset();
  ret = p3m_gem_pass(node, s, LOOPS, &first_immediate, &first_settled);
  if (ret < 0) {
    heap_slab_dbg_on = 0;
    return -1;
  }
  pmm_sites_dump("pass 1");
  heap_slab_dbg_dump("pass 1");
  heap_slab_dbg_reset();
  ret = p3m_gem_pass(node, s, LOOPS, &second_immediate, settled);
  if (ret < 0) {
    heap_slab_dbg_on = 0;
    return -1;
  }
  pmm_sites_dump("pass 2");
  heap_slab_dbg_dump("pass 2");

  if (ret > 0) {
    /* Already-failed pass: observe for two more seconds with the same
     * sampling, then dump the PMM trace and the per-caller alloc/free
     * counters.  This only adds diagnostics; the drift verdict above stays
     * exactly as strict as before. */
    for (unsigned int waited = 0; waited < 2000; waited += 50) {
      msleep(50);
      p3m_pmm_sample();
    }
    p3m_pmm_trace_dump("drift + extended settle");
    pmm_sites_dump("gem loop drift");
    heap_slab_dbg_dump("drift");

    /* Attribution-only decomposition (never affects the verdict above):
     * short self-balanced sub-loops isolate the create/map/close steps so
     * a drifting pass can name the class whose slab arena grew. */
    static const struct {
      const char *name;
      bool do_map;
    } p3m_steps[] = {
        {"create+close", false},
        {"create+map+close", true},
    };
    for (size_t step = 0;
         step < sizeof(p3m_steps) / sizeof(p3m_steps[0]); step++) {
      heap_slab_dbg_reset();
      for (int i = 0; i < 32; i++) {
        uint32_t h, p;

        if (p3m_dumb_create(node, s, &h, &p))
          break;
        if (p3m_steps[step].do_map && p3m_dumb_map(node, s, h))
          break;
        p3m_gem_close(node, s, h);
      }
      heap_slab_dbg_dump(p3m_steps[step].name);
    }
    heap_slab_dbg_on = 0;
  }

  *immediate = first_immediate;
  kprintf("[INFO] LinuxKPI: vkms GEM pass deltas immediate/settled: "
        "first %lu/%lu, second %lu/%lu\n",
        first_immediate, first_settled, second_immediate, *settled);
  pmm_sites_dump("gem loop end");
  pmm_sites_stop();
  heap_slab_dbg_on = 0;
  return ret;
}
