#include "test_phase3_drm_modeset_internal.h"
#define P3M_OFF_EVENT 0x800
#define P3M_OFF_ATOMIC 0x1d00

struct p3m_atomic_buf {
  uint32_t objs[4];
  uint32_t counts[4];
  uint32_t props[24];
  uint64_t values[24];
};

static int p3m_scratch_alloc(struct p3m_scratch *s) {
  __UINT64_TYPE__ *pml4 = asc_vmm_get_active_pml4();

  s->phys = asc_pmm_alloc_pages(2);
  if (!s->phys)
    return -1;
  s->kva = (void *)((uint64_t)s->phys + asc_pmm_get_hhdm_offset());
  memset(s->kva, 0, 8192);

  if (!asc_vmm_map_page(pml4, P3M_VA, (uint64_t)s->phys,
                        ASC_PAGE_PRESENT | ASC_PAGE_RW | ASC_PAGE_USER)) {
    asc_pmm_free_pages(s->phys, 2);
    return -1;
  }
  if (!asc_vmm_map_page(pml4, P3M_VA + 4096, (uint64_t)s->phys + 4096,
                        ASC_PAGE_PRESENT | ASC_PAGE_RW | ASC_PAGE_USER)) {
    asc_vmm_unmap_page(pml4, P3M_VA);
    asc_invlpg(P3M_VA);
    asc_pmm_free_pages(s->phys, 2);
    return -1;
  }
  return 0;
}

static void p3m_scratch_free(struct p3m_scratch *s) {
  __UINT64_TYPE__ *pml4 = asc_vmm_get_active_pml4();

  asc_vmm_unmap_page(pml4, P3M_VA);
  asc_vmm_unmap_page(pml4, P3M_VA + 4096);
  asc_invlpg(P3M_VA);
  asc_invlpg(P3M_VA + 4096);
  asc_pmm_free_pages(s->phys, 2);
}

/* ── object / property discovery ────────────────────────────────────────── */

static int p3m_set_atomic_cap(void *node, struct p3m_scratch *s) {
  struct drm_set_client_cap *cap = P3M_STRUCT(s);

  memset(cap, 0, sizeof(*cap));
  cap->capability = DRM_CLIENT_CAP_ATOMIC;
  cap->value = 1;
  return p3m_ioctl(node, DRM_IOCTL_SET_CLIENT_CAP);
}

static int p3m_get_planes(void *node, struct p3m_scratch *s,
                          uint32_t *plane_ids, uint32_t *count) {
  struct drm_mode_get_plane_res *pr = P3M_STRUCT(s);
  uint32_t *ids = P3M_IDS(s);
  int ret;

  memset(pr, 0, sizeof(*pr));
  pr->plane_id_ptr = P3M_VA + P3M_OFF_IDS;
  pr->count_planes = 8;
  ret = p3m_ioctl(node, DRM_IOCTL_MODE_GETPLANERESOURCES);
  if (ret)
    return ret;

  *count = pr->count_planes > 8 ? 8 : pr->count_planes;
  for (uint32_t i = 0; i < *count; i++)
    plane_ids[i] = ids[i];
  return *count ? 0 : -1;
}

static int p3m_prop_find(void *node, struct p3m_scratch *s,
                         const struct p3m_prop_set *set, const char *name,
                         uint32_t *id_out, uint64_t *value_out) {
  struct drm_mode_get_property *p = P3M_STRUCT(s);

  for (uint32_t i = 0; i < set->count; i++) {
    memset(p, 0, sizeof(*p));
    p->prop_id = set->ids[i];
    if (p3m_ioctl(node, DRM_IOCTL_MODE_GETPROPERTY))
      return -1;
    if (strncmp(p->name, name, 32) == 0) {
      if (id_out)
        *id_out = set->ids[i];
      if (value_out)
        *value_out = set->values[i];
      return 0;
    }
  }
  return -1;
}

/* ── atomic commit + event/wait plumbing ────────────────────────────────── */

static int p3m_atomic_commit(void *node, struct p3m_scratch *s,
                             struct p3m_atomic_buf *ab, uint32_t n_objs,
                             uint32_t n_props, uint32_t flags) {
  struct drm_mode_atomic *at = P3M_STRUCT(s);

  memset(at, 0, sizeof(*at));
  at->flags = flags;
  at->count_objs = n_objs;
  at->objs_ptr = P3M_VA + P3M_OFF_ATOMIC +
                 __builtin_offsetof(struct p3m_atomic_buf, objs);
  at->count_props_ptr = P3M_VA + P3M_OFF_ATOMIC +
                        __builtin_offsetof(struct p3m_atomic_buf, counts);
  at->props_ptr = P3M_VA + P3M_OFF_ATOMIC +
                  __builtin_offsetof(struct p3m_atomic_buf, props);
  at->prop_values_ptr = P3M_VA + P3M_OFF_ATOMIC +
                        __builtin_offsetof(struct p3m_atomic_buf, values);
  (void)n_props;
  return p3m_ioctl(node, DRM_IOCTL_MODE_ATOMIC);
}

/* Bounded wait for the page-flip event; returns the event sequence or 0. */
static uint32_t p3m_wait_flip_event(void *node, struct p3m_scratch *s) {
  struct drm_event_vblank ev;
  unsigned int waited = 0;
  int revents = 0;

  while (waited < 500) {
    revents = asc_vfs_kernel_poll(node, 0x1 /* POLLIN */);
    if (revents & 0x1)
      break;
    msleep(10);
    waited += 10;
  }
  if (!(revents & 0x1))
    return 0;

  /* drm_read() copy_to_user()s into the scratch page's user VA. */
  memset((char *)s->kva + P3M_OFF_EVENT, 0, sizeof(ev));
  if (asc_vfs_kernel_read(node, 0, sizeof(ev),
                          (unsigned char *)(P3M_VA + P3M_OFF_EVENT)) !=
      sizeof(ev))
    return 0;
  memcpy(&ev, (char *)s->kva + P3M_OFF_EVENT, sizeof(ev));
  if (ev.base.type != DRM_EVENT_FLIP_COMPLETE)
    return 0;
  return ev.sequence ? ev.sequence : 1;
}

static int p3m_wait_vblank(void *node, struct p3m_scratch *s) {
  union drm_wait_vblank *vbl = P3M_STRUCT(s);

  memset(vbl, 0, sizeof(*vbl));
  vbl->request.type = _DRM_VBLANK_RELATIVE;
  vbl->request.sequence = 1;
  return p3m_ioctl(node, DRM_IOCTL_WAIT_VBLANK);
}

/* ── main ───────────────────────────────────────────────────────────────── */

static void phase3_drm_modeset(void) {
  struct p3m_scratch s;
  struct p3m_prop_set conn_props, crtc_props, plane_props;
  struct drm_mode_modeinfo mode;
  struct p3m_atomic_buf *ab;
  uint32_t crtc_id = 0, connector_id = 0, mode_count = 0;
  uint32_t plane_ids[8], plane_count = 0, primary_plane = 0;
  uint32_t conn_crtc_id, crtc_mode_id, crtc_active, plane_fb_id, plane_crtc_id;
  uint32_t p_src_x, p_src_y, p_src_w, p_src_h;
  uint32_t p_crtc_x, p_crtc_y, p_crtc_w, p_crtc_h;
  uint32_t dumb_handle, dumb_pitch, fb_id = 0, blob_id = 0;
  unsigned long gem_imm = 0, gem_delta = 0;
  void *node = NULL;
  int ret, gem_ret;

  if (p3m_scratch_alloc(&s)) {
    kprintf("%s", ("[ FAIL ] LinuxKPI: vkms atomic scratch allocation failed\n"));
    return;
  }
  for (int i = 0; i <= 5; i++) {
    char path[32], name[32];
    struct drm_version *ver;
    void *cand;

    snprintf(path, sizeof(path), "/dev/dri/card%d", i);
    cand = asc_vfs_kernel_open(path);
    if (!cand)
      continue;
    ver = (struct drm_version *)((char *)s.kva + P3M_OFF_STRUCT);
    memset(ver, 0, sizeof(*ver));
    ver->name = (char *)(uintptr_t)(P3M_VA + P3M_OFF_IDS);
    ver->name_len = 31;
    memset((char *)s.kva + P3M_OFF_IDS, 0, 32);
    if (p3m_ioctl(cand, DRM_IOCTL_VERSION) == 0) {
      memcpy(name, (char *)s.kva + P3M_OFF_IDS, sizeof(name));
      name[31] = '\0';
      if (strcmp(name, "vkms") == 0) {
        node = cand;
        break;
      }
    }
    asc_vfs_kernel_close(cand);
  }
  if (!node) {
    kprintf("%s", ("[SKIP] LinuxKPI: vkms atomic modeset tests (node absent)\n"));
    p3m_scratch_free(&s);
    return;
  }

  if (p3m_set_atomic_cap(node, &s)) {
    kprintf("%s", ("[ FAIL ] LinuxKPI: vkms SET_CLIENT_CAP(ATOMIC) failed\n"));
    goto out;
  }

  if (p3m_get_resources(node, &s, &crtc_id, &connector_id) ||
      p3m_get_planes(node, &s, plane_ids, &plane_count)) {
    kprintf("%s", ("[ FAIL ] LinuxKPI: vkms atomic resource discovery failed\n"));
    goto out;
  }

  if (p3m_connector_modes(node, &s, connector_id, &mode, &mode_count)) {
    kprintf("%s", ("[ FAIL ] LinuxKPI: vkms connector mode discovery failed\n"));
    goto out;
  }

  if (p3m_obj_props(node, &s, connector_id, DRM_MODE_OBJECT_CONNECTOR,
                    &conn_props) ||
      p3m_obj_props(node, &s, crtc_id, DRM_MODE_OBJECT_CRTC, &crtc_props)) {
    kprintf("%s", ("[ FAIL ] LinuxKPI: vkms connector/CRTC property query failed\n"));
    goto out;
  }
  if (p3m_prop_find(node, &s, &conn_props, "CRTC_ID", &conn_crtc_id, 0) ||
      p3m_prop_find(node, &s, &crtc_props, "MODE_ID", &crtc_mode_id, 0) ||
      p3m_prop_find(node, &s, &crtc_props, "ACTIVE", &crtc_active, 0)) {
    kprintf("%s", ("[ FAIL ] LinuxKPI: vkms connector/CRTC props not found\n"));
    goto out;
  }

  /* The primary plane is the first plane whose immutable "type" property is
   * DRM_PLANE_TYPE_PRIMARY (1); the cursor plane follows it. */
  for (uint32_t i = 0; i < plane_count; i++) {
    uint64_t type_val = 0;

    if (p3m_obj_props(node, &s, plane_ids[i], DRM_MODE_OBJECT_PLANE,
                      &plane_props))
      continue;
    if (p3m_prop_find(node, &s, &plane_props, "type", 0, &type_val))
      continue;
    /* DRM_PLANE_TYPE_PRIMARY is the kernel-internal enum; the UAPI only
     * documents the property values (Overlay 0, Primary 1, Cursor 2). */
    if (type_val == 1) {
      primary_plane = plane_ids[i];
      break;
    }
  }
  if (!primary_plane ||
      p3m_obj_props(node, &s, primary_plane, DRM_MODE_OBJECT_PLANE,
                    &plane_props) ||
      p3m_prop_find(node, &s, &plane_props, "FB_ID", &plane_fb_id, 0) ||
      p3m_prop_find(node, &s, &plane_props, "CRTC_ID", &plane_crtc_id, 0) ||
      p3m_prop_find(node, &s, &plane_props, "SRC_X", &p_src_x, 0) ||
      p3m_prop_find(node, &s, &plane_props, "SRC_Y", &p_src_y, 0) ||
      p3m_prop_find(node, &s, &plane_props, "SRC_W", &p_src_w, 0) ||
      p3m_prop_find(node, &s, &plane_props, "SRC_H", &p_src_h, 0) ||
      p3m_prop_find(node, &s, &plane_props, "CRTC_X", &p_crtc_x, 0) ||
      p3m_prop_find(node, &s, &plane_props, "CRTC_Y", &p_crtc_y, 0) ||
      p3m_prop_find(node, &s, &plane_props, "CRTC_W", &p_crtc_w, 0) ||
      p3m_prop_find(node, &s, &plane_props, "CRTC_H", &p_crtc_h, 0)) {
    kprintf("%s", ("[ FAIL ] LinuxKPI: vkms primary plane props not found\n"));
    goto out;
  }

  kprintf("[  OK  ] LinuxKPI: vkms atomic objects crtc=%u conn=%u plane=%u "
        "modes=%u (%ux%u)\n",
        crtc_id, connector_id, primary_plane, mode_count, mode.hdisplay,
        mode.vdisplay);

  /* GEM invariants first: the modeset below keeps a dumb buffer alive. */
  gem_ret = p3m_gem_loop(node, &s, &gem_imm, &gem_delta);
  if (gem_ret < 0) {
    kprintf("%s", ("[ FAIL ] LinuxKPI: vkms GEM loop create/map/close failed\n"));
    goto out;
  }
  if (gem_ret > 0)
    kprintf("[ FAIL ] LinuxKPI: vkms GEM loop PMM drift %lu pages on the warm "
          "second pass of 256 iterations (first-pass immediate %lu)\n",
          gem_delta, gem_imm);
  else
    kprintf("[  OK  ] LinuxKPI: vkms GEM loop 2x256 iterations, distinct live "
          "handles, PMM stable (first-pass immediate delta %lu)\n",
          gem_imm);

  if (p3m_dumb_create(node, &s, &dumb_handle, &dumb_pitch)) {
    kprintf("%s", ("[ FAIL ] LinuxKPI: vkms modeset CREATE_DUMB failed\n"));
    goto out;
  }

  {
    struct drm_mode_fb_cmd2 *fb = P3M_STRUCT(&s);

    memset(fb, 0, sizeof(*fb));
    fb->width = 64;
    fb->height = 64;
    fb->pixel_format = DRM_FORMAT_XRGB8888;
    fb->handles[0] = dumb_handle;
    fb->pitches[0] = dumb_pitch;
    if (p3m_ioctl(node, DRM_IOCTL_MODE_ADDFB2) || !fb->fb_id) {
      kprintf("%s", ("[ FAIL ] LinuxKPI: vkms ADDFB2 failed\n"));
      goto out;
    }
    fb_id = fb->fb_id;
  }

  {
    struct drm_mode_create_blob *cb = P3M_STRUCT(&s);

    memset(cb, 0, sizeof(*cb));
    cb->data = P3M_VA + P3M_OFF_MODE;
    cb->length = sizeof(struct drm_mode_modeinfo);
    if (p3m_ioctl(node, DRM_IOCTL_MODE_CREATEPROPBLOB) || !cb->blob_id) {
      kprintf("%s", ("[ FAIL ] LinuxKPI: vkms MODE_CREATEPROPBLOB failed\n"));
      goto out;
    }
    blob_id = cb->blob_id;
  }

  kprintf("[  OK  ] LinuxKPI: vkms dumb buffer handle=%u pitch=%u fb_id=%u "
        "blob_id=%u\n",
        dumb_handle, dumb_pitch, fb_id, blob_id);

  /* Atomic enable: connector -> CRTC, CRTC mode blob + ACTIVE=1, primary plane
   * full-surface.  PAGE_FLIP_EVENT leaves an event to read back. */
  ab = (struct p3m_atomic_buf *)((char *)s.kva + P3M_OFF_ATOMIC);
  memset(ab, 0, sizeof(*ab));
  {
    uint32_t no = 0, np = 0;

    ab->objs[no] = connector_id;
    ab->counts[no] = 1;
    ab->props[np] = conn_crtc_id;
    ab->values[np] = crtc_id;
    no++;
    np++;

    ab->objs[no] = crtc_id;
    ab->counts[no] = 2;
    ab->props[np] = crtc_mode_id;
    ab->values[np] = blob_id;
    np++;
    ab->props[np] = crtc_active;
    ab->values[np] = 1;
    np++;
    no++;

    ab->objs[no] = primary_plane;
    ab->counts[no] = 10;
    ab->props[np] = plane_fb_id;
    ab->values[np] = fb_id;
    np++;
    ab->props[np] = plane_crtc_id;
    ab->values[np] = crtc_id;
    np++;
    ab->props[np] = p_src_x;
    ab->values[np] = 0;
    np++;
    ab->props[np] = p_src_y;
    ab->values[np] = 0;
    np++;
    ab->props[np] = p_src_w;
    ab->values[np] = (uint64_t)64 << 16;
    np++;
    ab->props[np] = p_src_h;
    ab->values[np] = (uint64_t)64 << 16;
    np++;
    ab->props[np] = p_crtc_x;
    ab->values[np] = 0;
    np++;
    ab->props[np] = p_crtc_y;
    ab->values[np] = 0;
    np++;
    ab->props[np] = p_crtc_w;
    ab->values[np] = 64;
    np++;
    ab->props[np] = p_crtc_h;
    ab->values[np] = 64;
    np++;
    no++;

    ret = p3m_atomic_commit(node, &s, ab, no, np,
                            DRM_MODE_ATOMIC_ALLOW_MODESET |
                                DRM_MODE_PAGE_FLIP_EVENT);
  }
  if (ret) {
    kprintf("[ FAIL ] LinuxKPI: vkms atomic enable commit -> %d\n", ret);
    goto out;
  }
  kprintf("%s", ("[  OK  ] LinuxKPI: vkms atomic enable commit (ALLOW_MODESET)\n"));

  {
    uint32_t seq = p3m_wait_flip_event(node, &s);

    if (!seq) {
      kprintf("%s", ("[ FAIL ] LinuxKPI: vkms page-flip event poll/read failed\n"));
      goto out;
    }
    kprintf("[  OK  ] LinuxKPI: vkms page-flip event via poll/read (seq=%u)\n",
          seq);
  }

  ret = p3m_wait_vblank(node, &s);
  if (ret) {
    kprintf("[ FAIL ] LinuxKPI: vkms WAIT_VBLANK -> %d\n", ret);
    goto out;
  }
  kprintf("%s", ("[  OK  ] LinuxKPI: vkms WAIT_VBLANK relative 1 returned\n"));

  /* Atomic disable: detach the connector and plane, then clear the CRTC
   * MODE_ID/ACTIVE.  The connector must be part of the commit or
   * drm_atomic_helper_check_modeset() rejects enable=0 with a non-empty
   * connector_mask. */
  memset(ab, 0, sizeof(*ab));
  {
    uint32_t no = 0, np = 0;

    ab->objs[no] = connector_id;
    ab->counts[no] = 1;
    ab->props[np] = conn_crtc_id;
    ab->values[np] = 0;
    np++;
    no++;

    ab->objs[no] = crtc_id;
    ab->counts[no] = 2;
    ab->props[np] = crtc_mode_id;
    ab->values[np] = 0;
    np++;
    ab->props[np] = crtc_active;
    ab->values[np] = 0;
    np++;
    no++;

    ab->objs[no] = primary_plane;
    ab->counts[no] = 2;
    ab->props[np] = plane_fb_id;
    ab->values[np] = 0;
    np++;
    ab->props[np] = plane_crtc_id;
    ab->values[np] = 0;
    np++;
    no++;

    ret = p3m_atomic_commit(node, &s, ab, no, np,
                            DRM_MODE_ATOMIC_ALLOW_MODESET);
  }
  if (ret) {
    kprintf("[ FAIL ] LinuxKPI: vkms atomic disable commit -> %d\n", ret);
    goto out;
  }
  kprintf("%s", ("[  OK  ] LinuxKPI: vkms atomic disable commit\n"));

out:
  /* Teardown in reverse order; entries may not have been created. */
  if (blob_id) {
    struct drm_mode_destroy_blob *db = P3M_STRUCT(&s);

    memset(db, 0, sizeof(*db));
    db->blob_id = blob_id;
    if (p3m_ioctl(node, DRM_IOCTL_MODE_DESTROYPROPBLOB))
      kprintf("%s", ("[WARN] LinuxKPI: vkms blob destroy failed\n"));
  }
  if (fb_id) {
    uint32_t *fbid = P3M_STRUCT(&s);

    *fbid = fb_id;
    if (p3m_ioctl(node, DRM_IOCTL_MODE_RMFB))
      kprintf("%s", ("[WARN] LinuxKPI: vkms RMFB failed\n"));
  }
  if (fb_id) {
    uint32_t h = dumb_handle;

    if (p3m_gem_close(node, &s, h))
      kprintf("%s", ("[WARN] LinuxKPI: vkms mode-set GEM close failed\n"));
  }

  p3m_scratch_free(&s);
  asc_vfs_kernel_close(node);
}

void linuxkpi_test_phase3_drm_modeset(void) {
  kprintf("%s", ("[LINUXKPI] Phase 3 DRM atomic modeset/vblank self-test\n"));
  phase3_drm_modeset();
}
