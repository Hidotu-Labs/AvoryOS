/* Shared by test_phase6_dcn.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_TESTS_LINUXKPI_LINUX_TEST_PHASE6_DCN_INTERNAL_H
#define SRC_TESTS_LINUXKPI_LINUX_TEST_PHASE6_DCN_INTERNAL_H

#include <drm/drm.h>
#include <drm/drm_connector.h>
#include <drm/drm_device.h>
#include <drm/drm_edid.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linuxkpi/log.h>
#include <linuxkpi/native_mm.h>
#include <linuxkpi/native_vfs.h>

/* Scratch user VA (distinct from the P3 suite's 0x10000000).  Layout:
 *   0x000  ioctl argument struct
 *   0x100  u32 id arrays (crtcs at +0, connectors at +0x40)
 *   0x1c0  u32 property id array
 *   0x300  u64 property value array
 *   0x600  DRM version name buffer (32 bytes)
 *   0x800  drm_event_vblank read buffer
 *   0x1000 mode list (48 * sizeof(drm_mode_modeinfo))
 *   0x1d00 atomic request arrays
 */
#define P6D_VA 0x0000000020000000ULL

#define P6D_OFF_STRUCT 0x000
#define P6D_OFF_IDS 0x100

#define P6D_STRUCT(s) ((void *)((char *)(s)->kva + P6D_OFF_STRUCT))
#define P6D_IDS(s) ((uint32_t *)((char *)(s)->kva + P6D_OFF_IDS))

struct p6d_scratch {
  void *phys;
  void *kva;
};

extern struct drm_device *linuxkpi_drm_find_dev(const char *name);
extern int drm_edid_override_set(struct drm_connector *connector,
                                 const void *edid, size_t size);
extern int drm_edid_override_reset(struct drm_connector *connector);

extern bool kpi_emu_sink;
void *p6d_find_card(struct p6d_scratch *s, int *card_out);
struct drm_connector *p6d_find_connector(struct drm_device *dev);
void p6d_build_edid(u8 *e);
int p6d_get_resources(void *node, struct p6d_scratch *s,
                             uint32_t *crtcs, uint32_t *n_crtcs,
                             uint32_t *conns, uint32_t *n_conns);
int p6d_pick_connector(void *node, struct p6d_scratch *s,
                              const uint32_t *conns, uint32_t n_conns,
                              uint32_t *conn_out,
                              struct drm_mode_modeinfo *mode_out,
                              uint32_t *nmodes_out);

static inline int p6d_ioctl(void *node, unsigned int request) {
  return asc_vfs_kernel_ioctl(node, request, P6D_VA);
}

#endif
