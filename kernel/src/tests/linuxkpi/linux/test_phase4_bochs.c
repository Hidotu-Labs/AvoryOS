/* Phase 4 C5 — bochs TTM canary kernel test.
 *
 * bochs is the first real TTM-backed driver under LinuxKPI.  The driver binds
 * during initcalls; this suite runs after them and exercises the live card
 * through /dev/dri/cardN:
 *
 *   1. discover the bochs card by DRM_IOCTL_VERSION name (never by minor
 *      number), then discover CRTC/connector/plane and property IDs.
 *   2. CREATE_DUMB (64x64 XRGB8888) -> vmap write a pixel pattern -> ADDFB2 ->
 *      MODE_CREATEPROPBLOB -> MODE_ATOMIC enable.
 *   3. after the synchronous commit, read the VBE XRES/YRES/ENABLE registers
 *      through the driver's BAR2 MMIO mapping and compare with the mode.
 *   4. look the GEM object up from the DRM file, take its VRAM offset
 *      (drm_gem_vram_offset() requires the plane commit's pin), read the
 *      pattern back through the BAR0 framebuffer mapping and compare.  This
 *      proves the SYSTEM -> VRAM move preserved contents.
 *   5. disable commit, then a warm-up + two measured 128-iteration VRAM BO
 *      create/vmap/pin/unpin/free loop with PMM and TTM VRAM-manager usage
 *      invariants (the second pass must be exactly stable).
 *
 * Like the Phase 3 tests it maps a scratch region into the user range of the
 * active PML4, because DRM ioctls copy arguments with copy_from_user(). */

#include "test_phase4_bochs_internal.h"
#define P4B_OFF_PROPS 0x1c0
#define P4B_OFF_VALS 0x280
#define P4B_OFF_NAME 0x800

#define P4B_MODE_CAP 48
#define P4B_MODES(s) \
  ((struct drm_mode_modeinfo *)((char *)(s)->kva + P4B_OFF_MODE))

/* ── scratch / ioctl plumbing ───────────────────────────────────────────── */

int p4b_scratch_alloc(struct p4b_scratch *s) {
  __UINT64_TYPE__ *pml4 = asc_vmm_get_active_pml4();

  s->phys = asc_pmm_alloc_pages(2);
  if (!s->phys)
    return -1;
  s->kva = (void *)((uint64_t)s->phys + asc_pmm_get_hhdm_offset());
  memset(s->kva, 0, 8192);

  if (!asc_vmm_map_page(pml4, P4B_VA, (uint64_t)s->phys,
                        ASC_PAGE_PRESENT | ASC_PAGE_RW | ASC_PAGE_USER)) {
    asc_pmm_free_pages(s->phys, 2);
    return -1;
  }
  if (!asc_vmm_map_page(pml4, P4B_VA + 4096, (uint64_t)s->phys + 4096,
                        ASC_PAGE_PRESENT | ASC_PAGE_RW | ASC_PAGE_USER)) {
    asc_vmm_unmap_page(pml4, P4B_VA);
    asc_invlpg(P4B_VA);
    asc_pmm_free_pages(s->phys, 2);
    return -1;
  }
  return 0;
}

void p4b_scratch_free(struct p4b_scratch *s) {
  __UINT64_TYPE__ *pml4 = asc_vmm_get_active_pml4();

  asc_vmm_unmap_page(pml4, P4B_VA);
  asc_vmm_unmap_page(pml4, P4B_VA + 4096);
  asc_invlpg(P4B_VA);
  asc_invlpg(P4B_VA + 4096);
  asc_pmm_free_pages(s->phys, 2);
}

/* Open card0..card6, read DRM_IOCTL_VERSION.name and return the bochs one. */
void *p4b_find_bochs(int *minor_out) {
  for (int minor = 0; minor <= 6; minor++) {
    char path[32];
    char name[32];
    struct p4b_scratch s;
    struct drm_version *ver;
    void *node;

    snprintf(path, sizeof(path), "/dev/dri/card%d", minor);
    node = asc_vfs_kernel_open(path);
    if (!node)
      continue;
    if (p4b_scratch_alloc(&s)) {
      asc_vfs_kernel_close(node);
      continue;
    }

    ver = P4B_STRUCT(&s);
    memset(ver, 0, sizeof(*ver));
    ver->name = (char *)(uintptr_t)(P4B_VA + P4B_OFF_NAME);
    ver->name_len = sizeof(name);
    if (p4b_ioctl(node, DRM_IOCTL_VERSION) == 0) {
      memcpy(name, (char *)s.kva + P4B_OFF_NAME, sizeof(name));
      name[sizeof(name) - 1] = '\0';
      if (strncmp(name, "bochs", 5) == 0) {
        if (minor_out)
          *minor_out = minor;
        p4b_scratch_free(&s);
        return node;
      }
    }
    p4b_scratch_free(&s);
    asc_vfs_kernel_close(node);
  }
  return NULL;
}

int p4b_get_resources(void *node, struct p4b_scratch *s,
                             uint32_t *crtc_id, uint32_t *connector_id) {
  struct drm_mode_card_res *res = P4B_STRUCT(s);
  uint32_t *ids = P4B_IDS(s);
  uint32_t ncrtc, nconn;
  int ret;

  memset(res, 0, sizeof(*res));
  ret = p4b_ioctl(node, DRM_IOCTL_MODE_GETRESOURCES);
  if (ret || !res->count_crtcs || !res->count_connectors)
    return ret ? ret : -1;
  ncrtc = res->count_crtcs;
  nconn = res->count_connectors;

  memset(res, 0, sizeof(*res));
  res->crtc_id_ptr = P4B_VA + P4B_OFF_IDS;
  res->connector_id_ptr = P4B_VA + P4B_OFF_IDS + 0x40;
  res->count_crtcs = ncrtc > 8 ? 8 : ncrtc;
  res->count_connectors = nconn > 8 ? 8 : nconn;
  ret = p4b_ioctl(node, DRM_IOCTL_MODE_GETRESOURCES);
  if (ret)
    return ret;

  *crtc_id = ids[0];
  *connector_id = ids[16];
  return (*crtc_id && *connector_id) ? 0 : -1;
}

int p4b_connector_modes(void *node, struct p4b_scratch *s,
                               uint32_t connector_id,
                               struct drm_mode_modeinfo *mode,
                               uint32_t *mode_count) {
  struct drm_mode_get_connector *con = P4B_STRUCT(s);
  uint32_t nmodes;
  int ret;

  memset(con, 0, sizeof(*con));
  con->connector_id = connector_id;
  ret = p4b_ioctl(node, DRM_IOCTL_MODE_GETCONNECTOR);
  if (ret || !con->count_modes)
    return ret ? ret : -1;
  nmodes = con->count_modes;

  memset(con, 0, sizeof(*con));
  con->connector_id = connector_id;
  con->count_modes = nmodes > P4B_MODE_CAP ? P4B_MODE_CAP : nmodes;
  con->modes_ptr = P4B_VA + P4B_OFF_MODE;
  ret = p4b_ioctl(node, DRM_IOCTL_MODE_GETCONNECTOR);
  if (ret)
    return ret;

  memcpy(mode, P4B_MODES(s), sizeof(*mode));
  *mode_count = nmodes;
  return 0;
}

int p4b_obj_props(void *node, struct p4b_scratch *s, uint32_t obj_id,
                         uint32_t obj_type, struct p4b_prop_set *out) {
  struct drm_mode_obj_get_properties *p = P4B_STRUCT(s);
  uint32_t total;
  int ret;

  memset(p, 0, sizeof(*p));
  p->obj_id = obj_id;
  p->obj_type = obj_type;
  ret = p4b_ioctl(node, DRM_IOCTL_MODE_OBJ_GETPROPERTIES);
  if (ret)
    return ret;
  total = p->count_props;
  if (!total)
    return -1;

  memset(p, 0, sizeof(*p));
  p->obj_id = obj_id;
  p->obj_type = obj_type;
  p->count_props = total > P4B_PROP_CAP ? P4B_PROP_CAP : total;
  p->props_ptr = P4B_VA + P4B_OFF_PROPS;
  p->prop_values_ptr = P4B_VA + P4B_OFF_VALS;
  ret = p4b_ioctl(node, DRM_IOCTL_MODE_OBJ_GETPROPERTIES);
  if (ret)
    return ret;

  out->count = total > P4B_PROP_CAP ? P4B_PROP_CAP : total;
  memcpy(out->ids, (char *)s->kva + P4B_OFF_PROPS, out->count * 4);
  memcpy(out->values, (char *)s->kva + P4B_OFF_VALS, out->count * 8);
  return 0;
}
