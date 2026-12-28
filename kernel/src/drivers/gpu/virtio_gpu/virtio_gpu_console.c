#include "virtio_gpu_internal.h"
static bool virgl_scanout_pin(uint32_t head, struct drm_gem_object *object) {
    for (struct virgl_scanout_ref *p = virgl_scanout_refs[head]; p; p = p->next)
        if (p->object == object) return true;
    struct virgl_scanout_ref *p = kmalloc(sizeof(*p));
    if (!p) return false;
    ascentdrm_gem_get(object);
    *p = (struct virgl_scanout_ref){object, virgl_scanout_refs[head]};
    virgl_scanout_refs[head] = p;
    return true;
}

bool virtio_gpu_phase7_start(void) {
    if (!virtio_gpu_gpu.initialized || !gpu_worker_started)
        return false;
    /* A virtual cursor is positioned by the host pointer, rather than drawn
     * into the scanout. With relative input the frontend captures/hides that
     * pointer; it cannot represent an independently positioned guest cursor.
     * Leave the cursor backend unavailable so DRM clients use their normal
     * software cursor path, including hiding it for relative camera capture.
     * USB enumeration precedes this initialization. */
    if (!mouse_has_absolute_axes()) {
        ascentdrm_register_cursor_backend(NULL);
        kprintf("%s", ("[VIRTIO-GPU] Relative pointer: framebuffer cursor required\n"));
        return true;
    }
    cursor_shape_dma = dma_alloc(GPU_CURSOR_IMAGE_BYTES, DMA_FLAG_32BIT);
    cursor_command_dma = dma_alloc(PAGE_SIZE, DMA_FLAG_32BIT);
    if (!cursor_shape_dma || !cursor_command_dma) {
        if (cursor_shape_dma)
            dma_free(cursor_shape_dma);
        if (cursor_command_dma)
            dma_free(cursor_command_dma);
        return false;
    }
    cursor_resource_id = __atomic_add_fetch(&virtio_gpu_gpu.next_resource_id, 1, __ATOMIC_RELAXED);
    bool created = create_2d_format(cursor_resource_id, 64, 64, VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM);
    if (!created ||
        !attach_backing(cursor_resource_id, cursor_shape_dma->phys, GPU_CURSOR_IMAGE_BYTES)) {
        if (created)
            unref_resource(cursor_resource_id);
        cursor_resource_id = 0;
        dma_free(cursor_shape_dma);
        dma_free(cursor_command_dma);
        cursor_shape_dma = NULL;
        cursor_command_dma = NULL;
        return false;
    }
    cursor_phase7_started_ms = lapic_timer_get_ms();
    ascentdrm_register_cursor_backend(virtio_gpu_cursor_update);
    kprintf("%s", ("[VIRTIO-GPU] Phase 7 hardware cursor active: 64x64 ARGB, fenced uploads, "
              "independent cursorq\n"));
    return true;
}

bool virtio_gpu_phase8_start(void) {
    if (!virtio_gpu_gpu.initialized || !gpu_worker_started)
        return false;
    uint8_t malformed[128];
    memset(malformed, 0, sizeof(malformed));
    if (gpu_edid_valid(malformed, sizeof(malformed)))
        return false;
    for (uint32_t i = 0; i < virtio_gpu_gpu.num_scanouts && i < VIRTIO_GPU_MAX_SCANOUTS; i++)
        if (virtio_gpu_gpu.scanouts[i].enabled && !virtio_gpu_gpu.scanouts[i].mode_count)
            return false;
    gpu_phase8_started = true;
    gpu_phase8_started_ms = lapic_timer_get_ms();
    ascentdrm_ensure_outputs(&global_ascentdrm_dev, virtio_gpu_gpu.num_scanouts);
    for (uint32_t i = 0; i < virtio_gpu_gpu.num_scanouts && i < VIRTIO_GPU_MAX_SCANOUTS; i++) {
        ascentdrm_update_output_state(&global_ascentdrm_dev, i, virtio_gpu_gpu.scanouts[i].enabled);
        char modes[512];
        bool enabled = false;
        virtio_gpu_scanout_summary(i, &enabled, modes, sizeof(modes));
        sysfs_gpu_update_connector(i, enabled, modes);
    }
    uint32_t pending = __atomic_load_n(&virtio_gpu_gpu.config->events_read, __ATOMIC_ACQUIRE);
    if (pending & VIRTIO_GPU_EVENT_DISPLAY)
        gpu_handle_config_event(false);
    kprintf("%s", ("[VIRTIO-GPU] Phase 8 display management active: EDID modes, config hotplug, "
              "multihead connectors\n"));
    for (uint32_t i = 0; i < virtio_gpu_gpu.num_scanouts && i < VIRTIO_GPU_MAX_SCANOUTS; i++) {
        kprintf("%s", ("[VIRTIO-GPU] head "));
        kprintf("%llu", (unsigned long long)(i));
        kprintf("%s", (virtio_gpu_gpu.scanouts[i].enabled ? " connected modes=" : " disconnected modes="));
        kprintf("%llu", (unsigned long long)(virtio_gpu_gpu.scanouts[i].mode_count));
        kprintf("%s", (virtio_gpu_gpu.scanouts[i].edid_valid ? " EDID=valid\n" : " EDID=fallback\n"));
    }
    return true;
}
bool virtio_gpu_restore_console_scanout_locked(void) {
    /* -vga none: no VGA fallback, so disabling leaves "Display output is
     * not active". Re-present a native fbcon resource instead, seeded
     * from the GOP fb (already redrawn with the login prompt). Phase3
     * init never runs on this config, so allocate the native resource
     * on demand the first time Plymouth quits. */
    if (!virtio_gpu_gpu.initialized)
        return false;
    if (!fbcon_scanout_id) {
        uint32_t dw = fb_get_width(), dh = fb_get_height();
        if (!dw || !dh || dw > 8192 || dh > 8192) {
            dw = virtio_gpu_gpu.scanout_width;
            dh = virtio_gpu_gpu.scanout_height;
        }
        if (!dw || !dh || dw > 8192 || dh > 8192)
            return false;
        uint64_t bytes = (uint64_t)dw * dh * 4ULL;
        if (!bytes || bytes > 0xFFFFFFFFULL)
            return false;
        dma_buffer_t *dma = dma_alloc((size_t)bytes, DMA_FLAG_32BIT);
        if (!dma)
            return false;
        uint32_t id = __atomic_add_fetch(&virtio_gpu_gpu.next_resource_id, 1, __ATOMIC_RELAXED);
        if (!create_2d(id, dw, dh) ||
            !attach_backing(id, dma->phys, (uint32_t)bytes)) {
            if (virtio_gpu_gpu.resources_live)
                unref_resource(id);
            return false;
        }
        virtio_gpu_gpu.scanout_dma = dma;
        virtio_gpu_gpu.scanout_width = dw;
        virtio_gpu_gpu.scanout_height = dh;
        fbcon_scanout_id = id;
    }
    if (!virtio_gpu_gpu.scanout_dma || !virtio_gpu_gpu.scanout_dma->virt)
        return false;
    void *base = fb_get_base();
    uint32_t fw = fb_get_width(), fh = fb_get_height(), pitch = fb_get_pitch();
    uint32_t sw = virtio_gpu_gpu.scanout_width, sh = virtio_gpu_gpu.scanout_height;
    if (!base || !fw || !fh || !pitch || !sw || !sh)
        return false;
    uint32_t w = fw < sw ? fw : sw;
    uint32_t h = fh < sh ? fh : sh;
    uint8_t *dst = (uint8_t *)virtio_gpu_gpu.scanout_dma->virt;
    uint8_t *src = (uint8_t *)base;
    uint32_t dst_pitch = sw * 4;
    for (uint32_t y = 0; y < h; y++)
        memcpy(dst + (uint64_t)y * dst_pitch, src + (uint64_t)y * pitch,
               (size_t)w * 4);
    __asm__ volatile("" ::: "memory");
    if (!transfer_2d(fbcon_scanout_id, sw, sh)) {
        kprintf("%s", ("[VIRTIO-GPU] console restore: transfer-to-host failed\n"));
        return false;
    }
    if (!set_scanout(0, fbcon_scanout_id, sw, sh)) {
        kprintf("%s", ("[VIRTIO-GPU] console restore: SET_SCANOUT failed\n"));
        return false;
    }
    if (!flush_resource(fbcon_scanout_id, sw, sh)) {
        kprintf("%s", ("[VIRTIO-GPU] console restore: resource flush failed\n"));
        return false;
    }
    virtio_gpu_gpu.head_resource[0] = fbcon_scanout_id;
    virtio_gpu_gpu.queued_head_resource[0] = fbcon_scanout_id;
    virtio_gpu_gpu.scanout_resource_id = fbcon_scanout_id;
    virtio_gpu_gpu.queued_scanout_resource_id = fbcon_scanout_id;
    virtio_gpu_gpu.owns_scanout = true;
    return true;
}
void virtio_gpu_restore_console_scanout(void) {
    gpu_scanout_acquire();
    if (!vgpu_scanout_detach(&scanout_heads[0], &scanout_ops, 0)) {
        gpu_scanout_release();
        return;
    }
    (void)virtio_gpu_restore_console_scanout_locked();
    gpu_scanout_release();
}
/* Live console mirror: fb_swap just copied back->front (GOP). While the
 * fbcon resource is scanned out (post-Plymouth text login), copy the same
 * dirty rect front->scanout_dma and present it, so typing/scrolling shows.
 * Skipped when a DRM master (Plymouth splash, SDDM, Weston) owns the head —
 * those present themselves. */
static uint32_t pending_cx = 0, pending_cy = 0, pending_cw = 0, pending_ch = 0;
static bool console_commit_pending = false;

void virtio_gpu_console_commit(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!virtio_gpu_gpu.initialized || !fbcon_scanout_id || !virtio_gpu_gpu.scanout_dma ||
        !virtio_gpu_gpu.scanout_dma->virt)
        return;
    if (virtio_gpu_gpu.head_resource[0] != fbcon_scanout_id)
        return;
    void *base = fb_get_base();
    uint32_t fw = fb_get_width(), fh = fb_get_height(), pitch = fb_get_pitch();
    uint32_t sw = virtio_gpu_gpu.scanout_width, sh = virtio_gpu_gpu.scanout_height;
    if (!base || !fw || !fh || !pitch || !sw || !sh || !w || !h)
        return;
    if (x >= fw || y >= fh || x >= sw || y >= sh)
        return;
    if (x + w > fw) w = fw - x;
    if (y + h > fh) h = fh - y;
    if (x + w > sw) w = sw - x;
    if (y + h > sh) h = sh - y;
    if (!w || !h)
        return;

    if (!console_commit_pending) {
        pending_cx = x;
        pending_cy = y;
        pending_cw = w;
        pending_ch = h;
        console_commit_pending = true;
    } else {
        uint32_t x1 = pending_cx < x ? pending_cx : x;
        uint32_t y1 = pending_cy < y ? pending_cy : y;
        uint32_t x2 = (pending_cx + pending_cw) > (x + w) ? (pending_cx + pending_cw) : (x + w);
        uint32_t y2 = (pending_cy + pending_ch) > (y + h) ? (pending_cy + pending_ch) : (y + h);
        pending_cx = x1;
        pending_cy = y1;
        pending_cw = x2 - x1;
        pending_ch = y2 - y1;
    }

    /* The console already coalesces writes before copying to the frontbuffer.
     * A second time gate here stranded the final rect: no timer serviced it,
     * so a newline/password prompt appeared only after another input event
     * caused a later commit. Every submitted console rect must be presented. */
    uint32_t cx = pending_cx, cy = pending_cy, cw = pending_cw, ch = pending_ch;
    console_commit_pending = false;

    uint8_t *dst = (uint8_t *)virtio_gpu_gpu.scanout_dma->virt;
    uint8_t *src = (uint8_t *)base;
    uint32_t dst_pitch = sw * 4;
    for (uint32_t r = 0; r < ch; r++)
        memcpy(dst + (uint64_t)(cy + r) * dst_pitch + (uint64_t)cx * 4,
               src + (uint64_t)(cy + r) * pitch + (uint64_t)cx * 4,
               (size_t)cw * 4);
    __asm__ volatile("" ::: "memory");
    uint64_t off = (uint64_t)cy * dst_pitch + (uint64_t)cx * 4;
    if (!transfer_2d_rect(fbcon_scanout_id, cx, cy, cw, ch, off) ||
        !flush_rect(fbcon_scanout_id, cx, cy, cw, ch)) {
        /* A command owner can be asleep while this IRQ-masked console
         * flush runs. Keep the damage for the next console commit. */
        pending_cx = cx;
        pending_cy = cy;
        pending_cw = cw;
        pending_ch = ch;
        console_commit_pending = true;
    }
}

static uint32_t ld_vgpu_res_id;
static uint32_t ld_vgpu_w;
static uint32_t ld_vgpu_h;
static struct vgpu_scanout_image *ld_vgpu_image;

bool virtio_gpu_direct_begin(unsigned int *w, unsigned int *h,
                             unsigned int *pitch, void **vaddr_out) {
    ld_vgpu_res_id = 0;
    ld_vgpu_w = 0;
    ld_vgpu_h = 0;
    ld_vgpu_image = NULL;

    if (!virtio_gpu_gpu.initialized)
        return false;

    uint32_t res_id = __atomic_load_n(&virtio_gpu_gpu.head_resource[0], __ATOMIC_ACQUIRE);
    struct vgpu_scanout_surface *surf =
        __atomic_load_n(&scanout_heads[0].current, __ATOMIC_ACQUIRE);
    if (surf) {
        uint32_t match_id = res_id ? res_id :
            __atomic_load_n(&scanout_heads[0].selected_id, __ATOMIC_ACQUIRE);
        struct vgpu_scanout_image *image = NULL;
        for (unsigned i = 0; i < 2; i++) {
            if (surf->images[i].resource_id &&
                (!match_id || surf->images[i].resource_id == match_id)) {
                image = &surf->images[i];
                break;
            }
        }
        if (!image) {
            for (unsigned i = 0; i < 2; i++) {
                if (surf->images[i].resource_id) {
                    image = &surf->images[i];
                    break;
                }
            }
        }
        if (image && image->pixels &&
            image->width && image->height) {
            ld_vgpu_res_id = image->resource_id;
            ld_vgpu_w = image->width;
            ld_vgpu_h = image->height;
            ld_vgpu_image = image;
            if (w) *w = image->width;
            if (h) *h = image->height;
            if (pitch) *pitch = image->width * 4u;
            if (vaddr_out) *vaddr_out = image->pixels;
            return true;
        }
    }

    if (fbcon_scanout_id && (res_id == fbcon_scanout_id || res_id == 0) &&
        virtio_gpu_gpu.scanout_dma && virtio_gpu_gpu.scanout_dma->virt &&
        virtio_gpu_gpu.scanout_width && virtio_gpu_gpu.scanout_height) {
        ld_vgpu_res_id = fbcon_scanout_id;
        ld_vgpu_w = virtio_gpu_gpu.scanout_width;
        ld_vgpu_h = virtio_gpu_gpu.scanout_height;
        ld_vgpu_image = NULL;
        if (w) *w = virtio_gpu_gpu.scanout_width;
        if (h) *h = virtio_gpu_gpu.scanout_height;
        if (pitch) *pitch = virtio_gpu_gpu.scanout_width * 4u;
        if (vaddr_out) *vaddr_out = virtio_gpu_gpu.scanout_dma->virt;
        return true;
    }

    return false;
}

static bool virtio_gpu_direct_submit_locked(const void *req, uint32_t req_len,
                                            uint64_t timeout_cycles) {
    if (virtio_gpu_gpu.command_busy)
        gpu_reap_control_locked();
    if (__atomic_load_n(&gpu_pm_quiescing, __ATOMIC_ACQUIRE) ||
        !virtio_gpu_gpu.initialized || !virtio_gpu_gpu.command_dma || !req || virtio_gpu_gpu.command_busy ||
        req_len < sizeof(struct virtio_gpu_ctrl_hdr) || req_len > REQ_CAP)
        return false;

    virtio_gpu_gpu.command_busy = true;
    uint8_t *base = (uint8_t *)virtio_gpu_gpu.command_dma->virt;
    memset(base + REQ_OFF, 0, req_len);
    memset(base + RESP_OFF, 0, sizeof(struct virtio_gpu_ctrl_hdr));
    memcpy(base + REQ_OFF, req, req_len);

    uint64_t seq = __atomic_add_fetch(&virtio_gpu_gpu.next_fence_id, 1, __ATOMIC_RELAXED);
    struct virtio_gpu_ctrl_hdr *wire =
        (struct virtio_gpu_ctrl_hdr *)(base + REQ_OFF);
    wire->flags |= VIRTIO_GPU_FLAG_FENCE;
    wire->fence_id = seq;

    struct virtq_iov out = {virtio_gpu_gpu.command_dma->phys + REQ_OFF, req_len};
    struct virtq_iov in = {virtio_gpu_gpu.command_dma->phys + RESP_OFF,
                           sizeof(struct virtio_gpu_ctrl_hdr)};
    if (virtq_submit_deferred(&virtio_gpu_gpu.controlq, &out, 1, &in, 1,
                              (void *)(uintptr_t)seq) < 0) {
        virtio_gpu_gpu.command_busy = false;
        return false;
    }

    gpu_sync_command_pending = seq;
    gpu_sync_command_waiter = true;
    gpu_sync_command_used = 0;
    virtio_gpu_gpu.stats.commands_submitted++;
    virtq_kick(&virtio_gpu_gpu.controlq);

    uint64_t start_tsc = rdtsc();
    for (;;) {
        gpu_reap_control_locked();
        if (!gpu_sync_command_pending) {
            uint32_t used_len = gpu_sync_command_used;
            gpu_sync_command_waiter = false;
            if (used_len < sizeof(struct virtio_gpu_ctrl_hdr)) {
                virtio_gpu_gpu.stats.invalid_responses++;
                virtio_gpu_gpu.command_busy = false;
                return false;
            }
            struct virtio_gpu_ctrl_hdr *h =
                (struct virtio_gpu_ctrl_hdr *)(base + RESP_OFF);
            if (!response_valid(h->type) ||
                !(h->flags & VIRTIO_GPU_FLAG_FENCE) || h->fence_id != seq) {
                virtio_gpu_gpu.stats.invalid_responses++;
                virtio_gpu_gpu.command_busy = false;
                return false;
            }
            if (h->type >= VIRTIO_GPU_RESP_ERR_UNSPEC)
                virtio_gpu_gpu.stats.host_errors++;
            virtio_gpu_gpu.command_busy = false;
            return h->type == VIRTIO_GPU_RESP_OK_NODATA;
        }
        if (rdtsc() - start_tsc >= timeout_cycles) {
            virtio_gpu_gpu.stats.commands_timed_out++;
            gpu_sync_command_waiter = false;
            return false;
        }
        __asm__ volatile("pause" ::: "memory");
    }
}

void virtio_gpu_direct_flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!virtio_gpu_gpu.initialized || !ld_vgpu_res_id || !ld_vgpu_w || !ld_vgpu_h ||
        !w || !h || x >= ld_vgpu_w || y >= ld_vgpu_h)
        return;

    if (x + w > ld_vgpu_w)
        w = ld_vgpu_w - x;
    if (y + h > ld_vgpu_h)
        h = ld_vgpu_h - y;
    if (!w || !h)
        return;

    if (ld_vgpu_image) {
        ld_vgpu_image->pixels_valid = false;
        ld_vgpu_image->host_pixels_valid = false;
    }

    uint64_t mhz = tsc_get_mhz();
    if (!mhz)
        mhz = 1000;
    uint64_t lock_budget = mhz * 50000ULL;
    uint64_t cmd_budget = mhz * 250000ULL;

    uint64_t t0 = rdtsc();
    while (!gpu_gate_try_acquire(&gpu_command_owner)) {
        if (rdtsc() - t0 >= lock_budget)
            return;
        __asm__ volatile("pause" ::: "memory");
    }

    t0 = rdtsc();
    while (!spinlock_try_acquire(&gpu_poll_lock)) {
        if (rdtsc() - t0 >= lock_budget) {
            __atomic_store_n(&gpu_command_owner, 0, __ATOMIC_RELEASE);
            return;
        }
        __asm__ volatile("pause" ::: "memory");
    }

    struct virtio_gpu_transfer_to_host_2d xfer;
    memset(&xfer, 0, sizeof(xfer));
    init_hdr(&xfer.hdr, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
    xfer.r.x = x;
    xfer.r.y = y;
    xfer.r.width = w;
    xfer.r.height = h;
    xfer.offset =
        (uint64_t)y * (uint64_t)ld_vgpu_w * 4ULL + (uint64_t)x * 4ULL;
    xfer.resource_id = ld_vgpu_res_id;

    if (virtio_gpu_direct_submit_locked(&xfer, sizeof(xfer), cmd_budget)) {
        struct virtio_gpu_resource_flush fl;
        memset(&fl, 0, sizeof(fl));
        init_hdr(&fl.hdr, VIRTIO_GPU_CMD_RESOURCE_FLUSH);
        fl.r.x = x;
        fl.r.y = y;
        fl.r.width = w;
        fl.r.height = h;
        fl.resource_id = ld_vgpu_res_id;
        (void)virtio_gpu_direct_submit_locked(&fl, sizeof(fl), cmd_budget);
    }

    spinlock_release(&gpu_poll_lock);
    __atomic_store_n(&gpu_command_owner, 0, __ATOMIC_RELEASE);
}
int virtio_gpu_prepare_prime_fb(struct drm_gem_object *obj, uint32_t width,
                                uint32_t height, uint32_t pitch, uint32_t offset) {
    if (!virtio_gpu_gpu.initialized || !obj || !obj->prime_buffer)
        return -22;
    struct vgpu_scanout_source source = {
        .pixels = obj->virt_addr,
        .sg_pages = obj->sg_pages,
        .hhdm = pmm_get_hhdm_offset(),
        .size = obj->size, .offset = offset,
        .width = width, .height = height, .pitch = pitch,
        .view_width = width, .view_height = height,
    };
    /* ADDFB validates a source layout; it creates no host resources. Host
     * scanout lifetime is independent of this imported GEM and its handles. */
    return vgpu_scanout_source_valid(&source) ? 0 : -22;
}
int virtio_gpu_create_dumb(struct drm_device *dev, uint32_t width,
                                  uint32_t height, uint32_t bpp,
                                  struct drm_gem_object **out) {
    if (!virtio_gpu_gpu.initialized || !dev || !out || bpp != 32 || !width || !height ||
        width > 8192 || height > 8192)
        return -22;
    struct drm_gem_object *obj = ascentdrm_gem_object_create_sg(dev, (size_t)width * height * 4);
    if (!obj)
        return -12;
    *out = obj;
    return 0;
}
struct drm_framebuffer *virtio_gpu_active_fb(struct drm_device *dev,
                                                    uint32_t target,
                                                    uint32_t *head,
                                                    struct virtio_gpu_rect *view,
                                                    struct drm_framebuffer *snapshot) {
    struct drm_framebuffer *fb = NULL;
    if (head)
        *head = 0;
    if (view)
        memset(view, 0, sizeof(*view));
    spinlock_acquire(&dev->lock);
    struct drm_mode_object *o;
    list_for_each_entry(o, &dev->kms_objects, list) {
        if (o->type == DRM_MODE_OBJECT_CRTC) {
            struct drm_crtc *c = (struct drm_crtc *)o;
            if (c->fb && c->fb->gem_obj &&
                (!target || o->id == target || c->fb->base.id == target)) {
                /* The framebuffer may be removed while fence waits sleep.
                 * Retain the GEM and copy the metadata before dropping the
                 * KMS lock; no live framebuffer pointer leaves this lock. */
                *snapshot = *c->fb;
                fb = snapshot;
                ascentdrm_gem_get(fb->gem_obj);
                if (head)
                    *head = c->scanout_id;
                if (view) {
                    view->x = c->primary ? c->primary->src_x >> 16 : 0;
                    view->y = c->primary ? c->primary->src_y >> 16 : 0;
                    view->width =
                        c->primary && c->primary->src_w ? c->primary->src_w >> 16 : c->fb->width;
                    view->height =
                        c->primary && c->primary->src_h ? c->primary->src_h >> 16 : c->fb->height;
                    if (view->x >= c->fb->width) {
                        view->x = 0;
                        view->width = c->fb->width;
                    } else if (view->x + view->width > c->fb->width)
                        view->width = c->fb->width - view->x;
                    if (view->y >= c->fb->height) {
                        view->y = 0;
                        view->height = c->fb->height;
                    } else if (view->y + view->height > c->fb->height)
                        view->height = c->fb->height - view->y;
                    if (!view->width)
                        view->width = c->fb->width;
                    if (!view->height)
                        view->height = c->fb->height;
                }
                break;
            }
        }
    }
    spinlock_release(&dev->lock);
    return fb;
}
/* Flips waiting for their scanout commit. KWin commits from a dedicated
 * commit thread while its main thread also issues DRM work, so two commits
 * that each request DRM_MODE_PAGE_FLIP_EVENT can overlap. A single pending
 * slot let the second overwrite the first: that event was never delivered,
 * KWin blocked forever reading card0, the desktop froze, and Xwayland clients
 * (Steam's update window) hung waiting for frames. Keep a small queue and
 * complete every flip queued for a head when that head commits. */
#define VGPU_PENDING_FLIPS 8
static struct {
    struct drm_file *file;
    struct vfs_node *node;
    uint64_t user_data;
    uint32_t crtc_id;
    uint32_t target_vblank;
} pending_flips[VGPU_PENDING_FLIPS];
static uint32_t pending_flip_count;

static void virtio_gpu_send_flip_event(struct drm_file *file, struct vfs_node *node,
                                       uint32_t crtc_id, uint64_t user_data,
                                       uint32_t sequence) {
    struct drm_event_vblank ev;
    memset(&ev, 0, sizeof(ev));
    uint32_t sec, usec;
    vblank_timestamp(sequence, &sec, &usec);
    ev.base.type = DRM_EVENT_FLIP_COMPLETE;
    ev.base.length = sizeof(ev);
    ev.user_data = user_data;
    ev.tv_sec = sec;
    ev.tv_usec = usec;
    ev.sequence = sequence;
    ev.crtc_id = crtc_id;
    ascentdrm_file_send_event(file, &ev, node);
}

void virtio_gpu_queue_flip(
    struct drm_file *file, struct vfs_node *node, uint32_t crtc, uint32_t fb, uint64_t user_data) {
    (void)fb;
    uint32_t target = vblank_sequence() + 1;
    bool overflow = false;
    struct drm_file *old_file = NULL;
    struct vfs_node *old_node = NULL;
    uint64_t old_data = 0;
    uint32_t old_crtc = 0;
    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_PRESENT, &gpu_present_lock);
    if (pending_flip_count == VGPU_PENDING_FLIPS) {
        /* Never drop an event: complete the oldest one now. */
        overflow = true;
        old_file = pending_flips[0].file;
        old_node = pending_flips[0].node;
        old_data = pending_flips[0].user_data;
        old_crtc = pending_flips[0].crtc_id;
        memmove(&pending_flips[0], &pending_flips[1],
                sizeof(pending_flips[0]) * (VGPU_PENDING_FLIPS - 1));
        pending_flip_count--;
    }
    pending_flips[pending_flip_count].file = file;
    pending_flips[pending_flip_count].node = node;
    pending_flips[pending_flip_count].user_data = user_data;
    pending_flips[pending_flip_count].crtc_id = crtc;
    pending_flips[pending_flip_count].target_vblank = target;
    pending_flip_count++;
    virtio_gpu_gpu.pending_flip = true;
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_PRESENT, &gpu_present_lock);
    if (overflow)
        virtio_gpu_send_flip_event(old_file, old_node, old_crtc, old_data,
                                   vblank_sequence());
}
void virtio_gpu_complete_flip(uint32_t head) {
    typeof(pending_flips[0]) done[VGPU_PENDING_FLIPS];
    uint32_t ndone = 0;
    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_PRESENT, &gpu_present_lock);
    uint32_t keep = 0;
    for (uint32_t i = 0; i < pending_flip_count; i++) {
        /* An atomic commit that named no CRTC reports crtc_id 0: any head's
         * commit completes it rather than leaving it pending forever. */
        if (!pending_flips[i].crtc_id ||
            ascentdrm_crtc_scanout_id(pending_flips[i].crtc_id) == head)
            done[ndone++] = pending_flips[i];
        else
            pending_flips[keep++] = pending_flips[i];
    }
    pending_flip_count = keep;
    virtio_gpu_gpu.pending_flip = keep != 0;
    if (ndone)
        virtio_gpu_gpu.flip_sequence++;
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_PRESENT, &gpu_present_lock);
    if (!ndone)
        return;
    /* Pace the completion to the first vblank after submission. If upload
     * already crossed that boundary, waiting again adds a whole refresh
     * interval and delays KWin's next frame. */
    uint32_t target = done[0].target_vblank;
    for (uint32_t i = 1; i < ndone; i++) {
        if ((int32_t)(done[i].target_vblank - target) > 0)
            target = done[i].target_vblank;
    }
    uint32_t sequence = vblank_sequence();
    if ((int32_t)(target - sequence) > 0) {
        vblank_wait_for(target);
        sequence = vblank_sequence();
    } else {
        __atomic_add_fetch(&virtio_gpu_gpu.stats.atomic_vblank_elapsed, ndone, __ATOMIC_RELAXED);
    }
    for (uint32_t i = 0; i < ndone; i++)
        virtio_gpu_send_flip_event(done[i].file, done[i].node,
                                   done[i].crtc_id, done[i].user_data, sequence);
}
/* Called by the DRM core once a commit has finished. Any flip still queued at
 * that point had no scanout commit to complete it (a commit that changed no
 * framebuffer, or named a CRTC without one); deliver it now instead of
 * leaving the compositor blocked on card0 forever. */
void virtio_gpu_flush_flips(void) {
    for (uint32_t head = 0; head < VIRTIO_GPU_MAX_SCANOUTS; head++) {
        if (!__atomic_load_n(&virtio_gpu_gpu.pending_flip, __ATOMIC_RELAXED))
            return;
        virtio_gpu_complete_flip(head);
    }
    /* Entries whose CRTC maps to no scanout at all. */
    typeof(pending_flips[0]) done[VGPU_PENDING_FLIPS];
    uint32_t ndone = 0;
    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_PRESENT, &gpu_present_lock);
    for (uint32_t i = 0; i < pending_flip_count; i++)
        done[ndone++] = pending_flips[i];
    pending_flip_count = 0;
    virtio_gpu_gpu.pending_flip = false;
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_PRESENT, &gpu_present_lock);
    for (uint32_t i = 0; i < ndone; i++)
        virtio_gpu_send_flip_event(done[i].file, done[i].node, done[i].crtc_id,
                                   done[i].user_data, vblank_sequence());
}
/* Virgl scanout is a host GL texture, not its guest transfer backing. Passing
 * that texture straight to QEMU preserves format/origin metadata and avoids
 * downloading and re-uploading every desktop frame. */
bool virtio_gpu_present_virgl(uint32_t head, struct drm_framebuffer *fb,
                                     const struct virtio_gpu_rect *view,
                                     const struct virtio_gpu_rect *damage) {
    static bool announced;
    static struct virtio_gpu_rect selected_view[VIRTIO_GPU_MAX_SCANOUTS];
    uint32_t id = virtio_gpu_virgl_resource_id(fb->gem_obj);
    if (!id || fb->backing_offset || !virgl_scanout_pin(head, fb->gem_obj)) {
        LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
        virtio_gpu_gpu.stats.present_failures++;
        LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
        return false;
    }
    /* The frontend blits from a different GL context. Finish this texture's
     * producer before exposing it, even though other render batches can queue. */
    uint64_t wait_start = lapic_timer_get_ns();
    if (virtio_gpu_render_wait(&fb->gem_obj, 1, 0)) {
        LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
        virtio_gpu_gpu.stats.present_failures++;
        LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
        return false;
    }
    uint64_t wait_end = lapic_timer_get_ns();
    __atomic_add_fetch(&virtio_gpu_gpu.stats.virgl_presents, 1, __ATOMIC_RELAXED);
    gpu_stat_add(&virtio_gpu_gpu.stats.virgl_render_wait_ns, &virtio_gpu_gpu.stats.virgl_render_wait_max_ns,
                 wait_end - wait_start);
    struct vgpu_scanout_head *state = &scanout_heads[head];
    bool ok;
    uint64_t flushed_pixels;
    if (state->selection_unknown || state->selected_id != id ||
        memcmp(&selected_view[head], view, sizeof(*view))) {
        struct virtio_gpu_set_scanout req = {0};
        init_hdr(&req.hdr, VIRTIO_GPU_CMD_SET_SCANOUT);
        req.r = *view;
        req.scanout_id = head;
        req.resource_id = id;
        struct virtio_gpu_resource_flush flush = {0};
        init_hdr(&flush.hdr, VIRTIO_GPU_CMD_RESOURCE_FLUSH);
        flush.r = *view;
        flush.resource_id = id;
        const void *requests[] = {&req, &flush};
        uint32_t lengths[] = {sizeof(req), sizeof(flush)};
        /* Both commands are ordered on controlq. Publish them with one kick
         * and wait for both fenced replies, rather than parking the caller
         * between selecting the texture and flushing it to the frontend. */
        bool batched = gpu_command_batch(requests, lengths, 2);
        __atomic_add_fetch(&virtio_gpu_gpu.stats.virgl_selects, 1, __ATOMIC_RELAXED);
        gpu_stat_add(&virtio_gpu_gpu.stats.virgl_select_ns, &virtio_gpu_gpu.stats.virgl_select_max_ns,
                     lapic_timer_get_ns() - wait_end);
        if (!batched) {
            state->selection_unknown = true;
            LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
            virtio_gpu_gpu.stats.present_failures++;
            LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
            return false;
        }
        state->selected_id = id;
        state->selection_unknown = false;
        selected_view[head] = *view;
        scanout_record_selection(head, id);
        ok = true;
        flushed_pixels = (uint64_t)view->width * view->height;
        virtio_gpu_gpu.stats.present_batches++;
    } else {
        const struct virtio_gpu_rect *flush = damage;
        if (!flush || !flush->width || !flush->height)
            flush = view;
        ok = flush_rect(id, flush->x, flush->y, flush->width, flush->height);
        __atomic_add_fetch(&virtio_gpu_gpu.stats.virgl_flushes, 1, __ATOMIC_RELAXED);
        gpu_stat_add(&virtio_gpu_gpu.stats.virgl_flush_ns, &virtio_gpu_gpu.stats.virgl_flush_max_ns,
                     lapic_timer_get_ns() - wait_end);
        flushed_pixels = (uint64_t)flush->width * flush->height;
    }
    if (ok && !announced) {
        announced = true;
        kprintf("%s", ("[VIRTIO-GPU] Direct virgl host-texture scanout active\n"));
    }
    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    if (ok) {
        virtio_gpu_gpu.stats.frames_presented++;
        virtio_gpu_gpu.stats.damage_pixels += flushed_pixels;
    }
    else virtio_gpu_gpu.stats.present_failures++;
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    return ok;
}
