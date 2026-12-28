/* Phase 6 C6 — amdgpu DCN KMS self-test (kernel-side).
 *
 * Runs after the P6 link suite on every C6 boot, so the KMS path gets
 * evidence without an interactive session (QEMU-only validation).  It mirrors
 * the userland `bin/test_kpi_amdgpu` KMS section through the kernel VFS
 * bridge:
 *
 *   1. discover the amdgpu card node by DRM_IOCTL_VERSION name (card2 in the
 *      current vkms/vgem layout, discovered rather than hard-coded);
 *   2. force an HDMI/DP connector on through the DRM 6.6 RW `status` sysfs
 *      attribute ("on" -> forced probe + noedid modes) when no sink is
 *      attached, remembering the path to restore "detect" afterwards;
 *   3. SET_CLIENT_CAP(ATOMIC), GETRESOURCES/GETPLANERESOURCES, pick the
 *      connector that now has modes and its largest mode, then discover the
 *      connector/CRTC/primary/cursor property IDs;
 *   4. CREATE_DUMB x2 -> ADDFB2 at the mode size -> MODE_CREATEPROPBLOB;
 *      atomic enable (ALLOW_MODESET | PAGE_FLIP_EVENT), consume the flip
 *      event through the Phase 2 poll/read bridge, flip to the second FB and
 *      consume the second event, then DRM_IOCTL_WAIT_VBLANK;
 *   5. cursor plane on/off (64x64 ARGB) and the atomic disable commit;
 *   6. teardown and connector unforce.
 *
 * `kpi_emu_sink=1` (default 0) keeps the EDID override + force in place after
 * the suite, so a desktop session started later in the same boot can run on
 * amdgpu's card with no physical monitor attached (C7: Xorg/Weston/KWin on
 * card2).  The default path restores the connector exactly as C6 did.
 *
 * Like the Phase 3 modeset suite, arguments and pointed-to arrays live in a
 * scratch region mapped into the user range of the active PML4, because the
 * DRM ioctl wrapper copies them with copy_from_user()/put_user().
 */

#include "test_phase6_dcn_internal.h"

/* C7: keep the emulated sink after the suite so the desktop session (Xorg /
 * Weston / KWin) can start on amdgpu's card without a physical monitor.
 * Default 0 keeps the C6 behavior (connector restored after the suite). */
bool kpi_emu_sink;
module_param(kpi_emu_sink, bool, 0);
#define P6D_OFF_NAME 0x600
#define P6D_OFF_MODE 0x1000

#define P6D_MODE_CAP 48
#define P6D_MODES(s) \
  ((struct drm_mode_modeinfo *)((char *)(s)->kva + P6D_OFF_MODE))

/* ── card + connector discovery ─────────────────────────────────────────── */

/* Open /dev/dri/cardN and keep it when DRM_IOCTL_VERSION says "amdgpu".
 * Returns the node or NULL; *card_out gets N. */
void *p6d_find_card(struct p6d_scratch *s, int *card_out) {
  struct drm_version *ver = P6D_STRUCT(s);

  for (int i = 0; i <= 5; i++) {
    char path[32];
    char name[32];
    void *node;

    snprintf(path, sizeof(path), "/dev/dri/card%d", i);
    node = asc_vfs_kernel_open(path);
    if (!node)
      continue;

    memset(ver, 0, sizeof(*ver));
    ver->name = (char *)(uintptr_t)(P6D_VA + P6D_OFF_NAME);
    ver->name_len = 31;
    if (p6d_ioctl(node, DRM_IOCTL_VERSION) == 0) {
      memcpy(name, (char *)s->kva + P6D_OFF_NAME, sizeof(name));
      name[31] = '\0';
      if (strcmp(name, "amdgpu") == 0) {
        if (card_out)
          *card_out = i;
        return node;
      }
    }
    asc_vfs_kernel_close(node);
  }
  return NULL;
}

/* Force an HDMI/DP connector on with an EDID override, the igt-style
 * headless combination: amdgpu DM refuses `force=on` without an EDID, but
 * with `connector->edid_override` set `amdgpu_dm_connector_funcs_force()`
 * copies it into `aconnector->edid` and `handle_edid_mgmt()` builds an
 * emulated sink, so modes exist without a physical monitor.  Returns the
 * connector (to unforce later) or NULL. */
/* Prefer a connector with a physical sink attached, then any HDMI, then DP.
 * Callers fall back to the EDID-override + force path only when the chosen
 * connector reports disconnected. */
struct drm_connector *p6d_find_connector(struct drm_device *dev) {
  struct drm_connector *connector, *hdmi = NULL, *dp = NULL;
  struct drm_connector *conn_hdmi = NULL, *conn_dp = NULL;
  struct drm_connector_list_iter iter;

  drm_connector_list_iter_begin(dev, &iter);
  drm_for_each_connector_iter(connector, &iter) {
    bool connected = connector->status == connector_status_connected;

    if (connector->connector_type == DRM_MODE_CONNECTOR_HDMIA) {
      if (!hdmi)
        hdmi = connector;
      if (connected && !conn_hdmi)
        conn_hdmi = connector;
    } else if (connector->connector_type == DRM_MODE_CONNECTOR_DisplayPort) {
      if (!dp)
        dp = connector;
      if (connected && !conn_dp)
        conn_dp = connector;
    }
  }
  drm_connector_list_iter_end(&iter);

  if (conn_hdmi)
    return conn_hdmi;
  if (conn_dp)
    return conn_dp;
  return hdmi ? hdmi : dp;
}

/* One 128-byte EDID: 1920x1080@60 DTD (preferred) plus 640x480@60 and
 * 1024x768@60 established timings. */
void p6d_build_edid(u8 *e) {
  static const u8 dtd_1080p[18] = {
      0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58,
      0x2c, 0x45, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1e,
  };
  static const u8 dtd_480p[18] = {
      0xd5, 0x09, 0x80, 0xa0, 0x20, 0xe0, 0x2d, 0x10, 0x10,
      0x60, 0xa2, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1e,
  };
  u32 sum = 0;

  memset(e, 0, 128);
  e[0] = 0x00;
  memset(&e[1], 0xff, 6);
  e[7] = 0x00;
  e[8] = 0x04; /* mfg id */
  e[9] = 0x21;
  e[10] = 0x34; /* product code */
  e[11] = 0x12;
  e[16] = 0x00; /* week/year (2020) */
  e[17] = 0x1e;
  e[18] = 0x01; /* EDID 1.3 */
  e[19] = 0x03;
  e[20] = 0x80; /* digital input */
  e[21] = 16;   /* h size cm */
  e[22] = 10;   /* v size cm */
  e[23] = 120;  /* gamma 2.2 */
  e[24] = 0x02; /* preferred timing in the first DTD */
  e[35] = 0x20; /* established: 640x480@60 */
  e[36] = 0x08; /* established: 1024x768@60 */
  memcpy(&e[54], dtd_1080p, sizeof(dtd_1080p));
  memcpy(&e[72], dtd_480p, sizeof(dtd_480p));
  for (int i = 0; i < 127; i++)
    sum += e[i];
  e[127] = (u8)(0 - sum);
}

int p6d_get_resources(void *node, struct p6d_scratch *s,
                             uint32_t *crtcs, uint32_t *n_crtcs,
                             uint32_t *conns, uint32_t *n_conns) {
  struct drm_mode_card_res *res = P6D_STRUCT(s);
  uint32_t count_crtcs, count_conns;
  uint32_t *ids = P6D_IDS(s);
  int ret;

  memset(res, 0, sizeof(*res));
  ret = p6d_ioctl(node, DRM_IOCTL_MODE_GETRESOURCES);
  if (ret || !res->count_crtcs || !res->count_connectors)
    return ret ? ret : -1;
  count_crtcs = res->count_crtcs;
  count_conns = res->count_connectors;

  memset(res, 0, sizeof(*res));
  res->crtc_id_ptr = P6D_VA + P6D_OFF_IDS;
  res->connector_id_ptr = P6D_VA + P6D_OFF_IDS + 0x40;
  res->count_crtcs = count_crtcs > 8 ? 8 : count_crtcs;
  res->count_connectors = count_conns > 8 ? 8 : count_conns;
  ret = p6d_ioctl(node, DRM_IOCTL_MODE_GETRESOURCES);
  if (ret)
    return ret;

  *n_crtcs = res->count_crtcs;
  *n_conns = res->count_connectors;
  for (uint32_t i = 0; i < *n_crtcs; i++)
    crtcs[i] = ids[i];
  for (uint32_t i = 0; i < *n_conns; i++)
    conns[i] = ids[16 + i];
  return 0;
}

/* Pick the connector with modes (prefer connection == connected) and its
 * largest mode.  The first GETCONNECTOR call probes the connector when its
 * mode count is zero. */
int p6d_pick_connector(void *node, struct p6d_scratch *s,
                              const uint32_t *conns, uint32_t n_conns,
                              uint32_t *conn_out,
                              struct drm_mode_modeinfo *mode_out,
                              uint32_t *nmodes_out) {
  struct drm_mode_get_connector *con = P6D_STRUCT(s);
  uint32_t best_conn = 0, best_modes = 0;
  struct drm_mode_modeinfo best_mode;
  int have_connected = 0;

  memset(&best_mode, 0, sizeof(best_mode));

  for (uint32_t i = 0; i < n_conns; i++) {
    uint32_t nmodes, cap, best = 0;
    uint64_t best_area = 0;
    int connected;

    memset(con, 0, sizeof(*con));
    con->connector_id = conns[i];
    if (p6d_ioctl(node, DRM_IOCTL_MODE_GETCONNECTOR) || !con->count_modes)
      continue;
    nmodes = con->count_modes;
    connected = con->connection == 1;

    memset(con, 0, sizeof(*con));
    con->connector_id = conns[i];
    con->count_modes = nmodes > P6D_MODE_CAP ? P6D_MODE_CAP : nmodes;
    con->modes_ptr = P6D_VA + P6D_OFF_MODE;
    if (p6d_ioctl(node, DRM_IOCTL_MODE_GETCONNECTOR))
      continue;
    cap = con->count_modes;

    for (uint32_t m = 0; m < cap; m++) {
      uint64_t area = (uint64_t)P6D_MODES(s)[m].hdisplay *
                      P6D_MODES(s)[m].vdisplay;

      if (area > best_area) {
        best_area = area;
        best = m;
      }
    }
    (void)best;

    if (!best_modes || (connected && !have_connected)) {
      best_conn = conns[i];
      best_modes = nmodes;
      best_mode = P6D_MODES(s)[best];
      have_connected = connected;
    }
    if (connected)
      break;
  }

  if (!best_modes)
    return -1;
  *conn_out = best_conn;
  *mode_out = best_mode;
  *nmodes_out = best_modes;
  return 0;
}
