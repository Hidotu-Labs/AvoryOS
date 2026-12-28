/* Shared by test_phase4_bochs.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_TESTS_LINUXKPI_LINUX_TEST_PHASE4_BOCHS_INTERNAL_H
#define SRC_TESTS_LINUXKPI_LINUX_TEST_PHASE4_BOCHS_INTERNAL_H

#include <drm/drm.h>
#include <drm/drm_client.h>
#include <drm/drm_client_event.h>
#include <drm/drm_device.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_vram_helper.h>
#include <drm/drm_mode.h>
#include <drm/ttm/ttm_device.h>
#include <drm/ttm/ttm_resource.h>
#include <drm/ttm/ttm_tt.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/pci.h>
#include <linux/string.h>
#include <linuxkpi/log.h>
#include <linuxkpi/native_mm.h>
#include <linuxkpi/native_vfs.h>

/* Scratch user VA.  Layout:
 *   0x000  ioctl argument struct (<= 128 bytes)
 *   0x100  u32 object id arrays
 *   0x1c0  u32 property id array
 *   0x280  u64 property value array
 *   0x800  DRM version name buffer
 *   0x900  mode blob source (drm_mode_modeinfo)
 *   0x1d00 atomic request arrays
 */
#define P4B_VA 0x0000000020000000ULL

#define P4B_OFF_STRUCT 0x000
#define P4B_OFF_IDS 0x100
#define P4B_OFF_MODE 0x900
#define P4B_PROP_CAP 48

#define P4B_STRUCT(s) ((void *)((char *)(s)->kva + P4B_OFF_STRUCT))
#define P4B_IDS(s) ((uint32_t *)((char *)(s)->kva + P4B_OFF_IDS))

struct p4b_scratch {
  void *phys;
  void *kva;
};

struct p4b_prop_set {
  uint32_t ids[P4B_PROP_CAP];
  uint64_t values[P4B_PROP_CAP];
  uint32_t count;
};

int p4b_scratch_alloc(struct p4b_scratch *s);
void p4b_scratch_free(struct p4b_scratch *s);
void *p4b_find_bochs(int *minor_out);
int p4b_get_resources(void *node, struct p4b_scratch *s,
                             uint32_t *crtc_id, uint32_t *connector_id);
int p4b_connector_modes(void *node, struct p4b_scratch *s,
                               uint32_t connector_id,
                               struct drm_mode_modeinfo *mode,
                               uint32_t *mode_count);
int p4b_obj_props(void *node, struct p4b_scratch *s, uint32_t obj_id,
                         uint32_t obj_type, struct p4b_prop_set *out);

static inline int p4b_ioctl(void *node, unsigned int request) {
  return asc_vfs_kernel_ioctl(node, request, P4B_VA);
}

#endif
