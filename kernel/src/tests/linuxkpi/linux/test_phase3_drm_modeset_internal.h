/* Shared by test_phase3_drm_modeset.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_TESTS_LINUXKPI_LINUX_TEST_PHASE3_DRM_MODESET_INTERNAL_H
#define SRC_TESTS_LINUXKPI_LINUX_TEST_PHASE3_DRM_MODESET_INTERNAL_H

#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <linux/delay.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linuxkpi/log.h>
#include <linuxkpi/native_mm.h>
#include <linuxkpi/native_vfs.h>

/* Scratch user VA.  Layout:
 *   0x000  ioctl argument struct (<= 128 bytes)
 *   0x100  u32 object id arrays
 *   0x1c0  u32 property id array
 *   0x280  u64 property value array
 *   0x800  drm_event_vblank read buffer
 *   0x1000 mode list (48 * sizeof(drm_mode_modeinfo))
 *   0x1d00 atomic request arrays
 */
#define P3M_VA 0x0000000010000000ULL

#define P3M_OFF_STRUCT 0x000
#define P3M_OFF_IDS 0x100
#define P3M_OFF_MODE 0x1000
#define P3M_PROP_CAP 48

#define P3M_STRUCT(s) ((void *)((char *)(s)->kva + P3M_OFF_STRUCT))
#define P3M_IDS(s) ((uint32_t *)((char *)(s)->kva + P3M_OFF_IDS))

struct p3m_scratch {
  void *phys;
  void *kva;
};

struct p3m_prop_set {
  uint32_t ids[P3M_PROP_CAP];
  uint64_t values[P3M_PROP_CAP];
  uint32_t count;
};

/* kernel/src/mm/heap_slab.c per-size-class object counters (same reason). */
extern volatile int heap_slab_dbg_on;

/* kernel/src/mm/pmm_pcp.c component counters; declared locally because this
 * canary file includes only DRM/LinuxKPI-style headers. */
extern size_t pmm_pcp_total_cached(void);
extern void pmm_zero_pool_stats(uint64_t *hits, uint64_t *misses,
                                uint64_t *refilled, size_t *cached);
/* kernel/src/mm/pmm.c per-caller attribution counters (same reason). */
extern void pmm_sites_reset(void);
extern void pmm_sites_stop(void);
extern void pmm_sites_dump(const char *tag);
extern void heap_slab_dbg_reset(void);
extern void heap_slab_dbg_dump(const char *tag);

int p3m_get_resources(void *node, struct p3m_scratch *s,
                             uint32_t *crtc_id, uint32_t *connector_id);
int p3m_connector_modes(void *node, struct p3m_scratch *s,
                               uint32_t connector_id,
                               struct drm_mode_modeinfo *mode,
                               uint32_t *mode_count);
int p3m_obj_props(void *node, struct p3m_scratch *s, uint32_t obj_id,
                         uint32_t obj_type, struct p3m_prop_set *out);
int p3m_dumb_create(void *node, struct p3m_scratch *s,
                           uint32_t *handle, uint32_t *pitch);
int p3m_gem_loop(void *node, struct p3m_scratch *s,
                        unsigned long *immediate, unsigned long *settled);

static inline int p3m_ioctl(void *node, unsigned int request) {
  return asc_vfs_kernel_ioctl(node, request, P3M_VA);
}

static inline int p3m_gem_close(void *node, struct p3m_scratch *s, uint32_t handle) {
  struct drm_gem_close *gc = P3M_STRUCT(s);

  memset(gc, 0, sizeof(*gc));
  gc->handle = handle;
  return p3m_ioctl(node, DRM_IOCTL_GEM_CLOSE);
}

#endif
