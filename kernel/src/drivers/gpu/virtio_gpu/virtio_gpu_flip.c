#include "virtio_gpu_internal.h"
/* Preserve full-snapshot coalescing for uncapped single-output PRIME
 * producers. Multi-output commits are never discarded by another head. */
static uint64_t gpu_prime_enter_seq;
static uint32_t gpu_prime_waiters;
static struct {
    struct drm_framebuffer framebuffer;
    struct drm_file *file;
    struct vfs_node *node;
    uint32_t crtc, head;
    uint64_t cookie, submit_ns;
    bool event;
    bool async_flip;
} gpu_async_flip;

static void virtio_gpu_commit_damage(struct drm_device *dev,
                                     const struct drm_clip_rect *clips,
                                     uint32_t n, uint32_t target) {
    uint32_t head = 0;
    bool snapshot_committed = false;
    struct virtio_gpu_rect view;
    struct drm_framebuffer snapshot;
    uint64_t entered = __atomic_add_fetch(&gpu_prime_enter_seq, 1, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&gpu_prime_waiters, 1, __ATOMIC_ACQ_REL);
    gpu_scanout_acquire();
    __atomic_sub_fetch(&gpu_prime_waiters, 1, __ATOMIC_ACQ_REL);
    struct drm_framebuffer *fb = virtio_gpu_active_fb(dev, target, &head, &view, &snapshot);
    if (!fb || !fb->gem_obj)
        goto release_scanout;
    if (head >= virtio_gpu_gpu.num_scanouts || head >= VIRTIO_GPU_MAX_SCANOUTS || fb->bpp != 32)
        goto release_gem;
    bool coalesce = virtio_gpu_gpu.num_scanouts == 1 && fb->gem_obj->prime_buffer;
    if (coalesce && (__atomic_load_n(&gpu_prime_waiters, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gpu_prime_enter_seq, __ATOMIC_ACQUIRE) != entered))
        goto release_gem;

    struct vgpu_scanout_damage damage = {0};
    bool have_damage = false;
    if (clips && n && n <= 4096) {
        uint32_t left = view.width, top = view.height, right = 0, bottom = 0;
        for (uint32_t index = 0; index < n; index++) {
            uint32_t x1 = clips[index].x1 > view.x ? clips[index].x1 : view.x;
            uint32_t y1 = clips[index].y1 > view.y ? clips[index].y1 : view.y;
            uint32_t x2 = clips[index].x2 < view.x + view.width ? clips[index].x2 : view.x + view.width;
            uint32_t y2 = clips[index].y2 < view.y + view.height ? clips[index].y2 : view.y + view.height;
            if (x1 >= x2 || y1 >= y2)
                continue;
            x1 -= view.x;
            y1 -= view.y;
            x2 -= view.x;
            y2 -= view.y;
            if (x1 < left) left = x1;
            if (y1 < top) top = y1;
            if (x2 > right) right = x2;
            if (y2 > bottom) bottom = y2;
            have_damage = true;
        }
        if (have_damage)
            damage = (struct vgpu_scanout_damage){left, top, right - left, bottom - top};
    }
    if (virtio_gpu_virgl_resource_id(fb->gem_obj)) {
        struct virtio_gpu_rect flush = view;
        if (have_damage) {
            flush.x += damage.x;
            flush.y += damage.y;
            flush.width = damage.width;
            flush.height = damage.height;
        }
        snapshot_committed = virtio_gpu_present_virgl(head, fb, &view, &flush);
        goto release_gem;
    }
    struct vgpu_scanout_source source = {
        .pixels = fb->gem_obj->virt_addr,
        .sg_pages = fb->gem_obj->sg_pages,
        .hhdm = pmm_get_hhdm_offset(),
        .size = fb->gem_obj->size,
        .offset = fb->backing_offset, .width = fb->width, .height = fb->height,
        .pitch = fb->pitch, .x = view.x, .y = view.y,
        .view_width = view.width, .view_height = view.height,
    };
    if (!vgpu_scanout_source_valid(&source))
        goto release_gem;
    struct vgpu_scanout_image *image = vgpu_scanout_prepare(&scanout_heads[head],
        &scanout_ops, head, view.width, view.height);
    if (!image)
        goto release_gem;
    uint64_t sync_start = lapic_timer_get_ns();
    if (ascentdrm_gem_begin_cpu(fb->gem_obj))
        goto release_gem;
    uint64_t copy_start = lapic_timer_get_ns();
    uint64_t sync_ns = copy_start - sync_start;
    /* Only this copy holds the producer reservation. QEMU reads independent,
     * tightly packed staging after the reservation is released. Both native
     * and imported framebuffers use exactly the same publication engine. */
    bool copied = vgpu_scanout_copy_damage(&scanout_heads[head], image, &source,
        fb->base.id, have_damage ? &damage : NULL);
    uint64_t copy_end = lapic_timer_get_ns();
    ascentdrm_gem_end_cpu(fb->gem_obj);
    sync_ns += lapic_timer_get_ns() - copy_end;
    if (!copied)
        goto release_gem;
    if (coalesce && __atomic_load_n(&gpu_prime_enter_seq, __ATOMIC_ACQUIRE) != entered)
        goto release_gem;
    uint64_t start = lapic_timer_get_ms();
    uint64_t present_start = lapic_timer_get_ns();
    bool ok = vgpu_scanout_publish(&scanout_heads[head], &scanout_ops, head, image);
    /* Retry an immutable snapshot once. A flush retry never re-uploads a
     * selected image; a timed-out transfer prevents any retry until returned. */
    if (!ok && gpu_control_ready())
        ok = vgpu_scanout_publish(&scanout_heads[head], &scanout_ops, head, image);
    uint64_t elapsed = lapic_timer_get_ms() - start;
    uint64_t present_ns = lapic_timer_get_ns() - present_start;
    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    virtio_gpu_gpu.stats.present_batches++;
    virtio_gpu_gpu.stats.producer_sync_ns += sync_ns;
    virtio_gpu_gpu.stats.snapshot_copy_ns += copy_end - copy_start;
    virtio_gpu_gpu.stats.transport_wait_ns += present_ns;
    virtio_gpu_gpu.stats.present_wait_ms += elapsed;
    if (elapsed > virtio_gpu_gpu.stats.max_present_wait_ms)
        virtio_gpu_gpu.stats.max_present_wait_ms = elapsed;
    if (ok) {
        snapshot_committed = true;
        virtio_gpu_gpu.stats.frames_presented++;
        virtio_gpu_gpu.stats.damage_pixels += (uint64_t)image->upload.width * image->upload.height;
        virtio_gpu_gpu.stats.scanout_pixels += (uint64_t)view.width * view.height;
        virtio_gpu_gpu.stats.compared_pixels += image->compared_pixels;
        if (!image->upload.width)
            virtio_gpu_gpu.stats.unchanged_frames++;
    } else {
        virtio_gpu_gpu.stats.present_failures++;
    }
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
release_gem:
    if (!snapshot_committed && head < VIRTIO_GPU_MAX_SCANOUTS)
        vgpu_scanout_invalidate(&scanout_heads[head]);
    virtio_gpu_complete_flip(head);
    gpu_scanout_release();
    if (ascentdrm_gem_put_last(fb->gem_obj))
        ascentdrm_gem_object_free(dev, fb->gem_obj);
    return;
release_scanout:
    virtio_gpu_complete_flip(head);
    gpu_scanout_release();
}
static int virtio_gpu_submit_flip(struct drm_file *file, struct vfs_node *node,
                                  uint32_t crtc, struct drm_framebuffer *framebuffer,
                                  uint64_t cookie, bool event, bool async_flip) {
    if (!gpu_flip_worker_started || !framebuffer || !framebuffer->gem_obj)
        return -95;
    {
        struct thread *submitter = sched_get_current();
        if (submitter)
            __atomic_store_n(&gpu_flip_owner_tid, submitter->tid, __ATOMIC_RELAXED);
    }
    uint32_t head = ascentdrm_crtc_scanout_id(crtc);
    struct vgpu_scanout_source source = {
        .pixels = framebuffer->gem_obj->virt_addr, .size = framebuffer->gem_obj->size,
        .offset = framebuffer->backing_offset, .width = framebuffer->width,
        .height = framebuffer->height, .pitch = framebuffer->pitch,
        .view_width = framebuffer->width, .view_height = framebuffer->height,
    };
    /* A virgl framebuffer is presented as its host texture: the worker never
     * reads guest pixels, so it needs no CPU mapping to be flippable. */
    bool virgl = virtio_gpu_virgl_resource_id(framebuffer->gem_obj) != 0;
    if (head >= virtio_gpu_gpu.num_scanouts || head >= VIRTIO_GPU_MAX_SCANOUTS ||
        framebuffer->bpp != 32 || (!virgl && !vgpu_scanout_source_valid(&source)))
        return -22;
    uint32_t available = 0;
    if (!__atomic_compare_exchange_n(&gpu_async_flip_state, &available, 3, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        __atomic_add_fetch(&virtio_gpu_gpu.stats.flip_busy, 1, __ATOMIC_RELAXED);
        return -16;
    }
    gpu_async_flip.submit_ns = lapic_timer_get_ns();
    gpu_async_flip.framebuffer = *framebuffer;
    ascentdrm_gem_get(framebuffer->gem_obj);
    vfs_node_ref(node);
    gpu_async_flip.file = file;
    gpu_async_flip.node = node;
    gpu_async_flip.crtc = crtc;
    gpu_async_flip.head = head;
    gpu_async_flip.cookie = cookie;
    gpu_async_flip.event = event;
    gpu_async_flip.async_flip = async_flip;
    __atomic_store_n(&gpu_async_flip_state, 1, __ATOMIC_RELEASE);
    wait_queue_wake_all(&gpu_flip_wait);
    return 0;
}

void virtio_gpu_flip_worker(void) {
    struct thread *self = sched_get_current();
    wait_queue_entry_t entry = {.thread = self};
    for (;;) {
        /* Publish the wait atomically with respect to local preemption.
         * Finish ready-path cleanup before making the CPU preemptible again. */
        hal_irq_state_t irq_flags = hal_irq_save();
        self->wakeup_ticks = 0;
        self->state = THREAD_BLOCKED;
        wait_queue_add(&gpu_flip_wait, &entry);
        if (__atomic_load_n(&gpu_async_flip_state, __ATOMIC_ACQUIRE) != 1) {
            hal_irq_restore(irq_flags);
            sched_yield();
            irq_flags = hal_irq_save();
        }
        wait_queue_remove(&gpu_flip_wait, &entry);
        self->state = THREAD_RUNNING;
        hal_irq_restore(irq_flags);
        if (__atomic_load_n(&gpu_async_flip_state, __ATOMIC_ACQUIRE) != 1)
            continue;
        __atomic_store_n(&gpu_async_flip_state, 2, __ATOMIC_RELEASE);
        /* The next job may be submitted as soon as its predecessor's event
         * becomes readable on another CPU. Keep all completion ownership local. */
        __typeof__(gpu_async_flip) flip = gpu_async_flip;
        struct drm_framebuffer *framebuffer = &flip.framebuffer;
        struct drm_gem_object *object = framebuffer->gem_obj;
        struct vgpu_scanout_source source = {
            .pixels = object->virt_addr,
            .sg_pages = object->sg_pages,
            .hhdm = pmm_get_hhdm_offset(),
            .size = object->size,
            .offset = framebuffer->backing_offset, .width = framebuffer->width,
            .height = framebuffer->height, .pitch = framebuffer->pitch,
            .view_width = framebuffer->width, .view_height = framebuffer->height,
        };
        ascentdrm_console_takeover();
        gpu_scanout_acquire();
        bool published = false;
        if (virtio_gpu_virgl_resource_id(object)) {
            struct virtio_gpu_rect view = {0, 0, framebuffer->width, framebuffer->height};
            published = virtio_gpu_present_virgl(flip.head, framebuffer, &view, &view);
        } else {
            struct vgpu_scanout_image *image = vgpu_scanout_prepare(
                &scanout_heads[flip.head], &scanout_ops, flip.head,
                framebuffer->width, framebuffer->height);
            if (image && !ascentdrm_gem_begin_cpu(object)) {
                bool copied = vgpu_scanout_copy(image, &source);
                ascentdrm_gem_end_cpu(object);
                if (copied)
                    published = vgpu_scanout_publish(&scanout_heads[flip.head],
                        &scanout_ops, flip.head, image);
            }
        }
        gpu_scanout_release();
        struct drm_event_vblank event = {0};
        if (published && flip.event) {
            /* Hardware latches a flip at the first vblank after it is queued.
             * Pace the event to that boundary, measured from submission, not
             * from when the present finished: the render-fence wait and host
             * round trip above otherwise push every event a full extra frame,
             * and a compositor's frame clock drops to every other vblank. If
             * the present already ran past the boundary, deliver now. */
            uint64_t vb_start = lapic_timer_get_ns();
            uint32_t target = vblank_sequence_at(flip.submit_ns) + 1;
            if (!flip.async_flip && vblank_sequence() < target)
                vblank_wait_for(target);
            uint64_t now = lapic_timer_get_ns();
            __atomic_add_fetch(&virtio_gpu_gpu.stats.flip_events, 1, __ATOMIC_RELAXED);
            gpu_stat_add(&virtio_gpu_gpu.stats.flip_vblank_wait_ns, NULL, now - vb_start);
            gpu_stat_add(&virtio_gpu_gpu.stats.flip_latency_ns, &virtio_gpu_gpu.stats.flip_latency_max_ns,
                         now - flip.submit_ns);
            if (gpu_last_flip_event_ns) {
                uint64_t interval = now - gpu_last_flip_event_ns;
                __atomic_store_n(&gpu_last_flip_interval_ns, interval, __ATOMIC_RELAXED);
                /* Count gaps only while frames stream (under 250 ms apart). */
                if (interval < 250000000ULL) {
                    gpu_stat_add(&virtio_gpu_gpu.stats.flip_interval_ns, NULL, interval);
                    if (interval > vblank_period_ns() * 3 / 2)
                        __atomic_add_fetch(&virtio_gpu_gpu.stats.flip_interval_slow, 1, __ATOMIC_RELAXED);
                }
            }
            gpu_last_flip_event_ns = now;
            event.base.type = DRM_EVENT_FLIP_COMPLETE;
            event.base.length = sizeof(event);
            event.user_data = flip.cookie;
            event.sequence = flip.async_flip ? vblank_sequence() : target;
            vblank_timestamp(event.sequence, &event.tv_sec, &event.tv_usec);
            event.crtc_id = flip.crtc;
        }
        if (!published) {
            kprintf("%s", ("[FAIL] VirtIO asynchronous flip publication failed\n"));
            if (flip.event) {
                event.base.type = DRM_EVENT_FLIP_COMPLETE;
                event.base.length = sizeof(event);
                event.user_data = flip.cookie;
                event.sequence = vblank_sequence();
                vblank_timestamp(event.sequence, &event.tv_sec, &event.tv_usec);
                event.crtc_id = flip.crtc;
            }
        }
        if (ascentdrm_gem_put_last(object))
            ascentdrm_gem_object_free(flip.file->dev, object);
        /* Publish queue availability before waking the event reader. After
         * this store only the local snapshot may be touched: submission can
         * already be replacing the global slot on a different CPU. */
        __atomic_store_n(&gpu_async_flip_state, 0, __ATOMIC_RELEASE);
        if (flip.event)
            ascentdrm_file_send_event(flip.file, &event, flip.node);
        vfs_close(flip.node);
    }
}

static uint32_t gpu_append_dec(char *buf, uint32_t pos, uint32_t cap, uint32_t v) {
    char t[12];
    uint32_t n = 0;
    if (!v)
        t[n++] = 48;
    while (v) {
        t[n++] = (char)(48 + v % 10);
        v /= 10;
    }
    while (n && pos + 1 < cap)
        buf[pos++] = t[--n];
    return pos;
}
uint32_t virtio_gpu_scanout_count(void) {
    return virtio_gpu_gpu.initialized ? virtio_gpu_gpu.num_scanouts : 0;
}
bool virtio_gpu_scanout_summary(uint32_t scanout, bool *enabled, char *modes, uint32_t capacity) {
    if (scanout >= VIRTIO_GPU_MAX_SCANOUTS || !enabled)
        return false;
    struct virtio_gpu_scanout_state *s = &virtio_gpu_gpu.scanouts[scanout];
    *enabled = s->enabled;
    if (!modes || !capacity)
        return true;
    uint32_t pos = 0;
    for (uint32_t i = 0; i < s->mode_count; i++) {
        pos = gpu_append_dec(modes, pos, capacity, s->modes[i].width);
        if (pos + 1 < capacity)
            modes[pos++] = 120;
        pos = gpu_append_dec(modes, pos, capacity, s->modes[i].height);
        if (pos + 1 < capacity)
            modes[pos++] = 10;
    }
    modes[pos < capacity ? pos : capacity - 1] = 0;
    return true;
}
static char *gpu_dec(char *p, uint32_t v) {
    char t[12];
    uint32_t n = 0;
    if (!v)
        t[n++] = 48;
    while (v) {
        t[n++] = (char)(48 + v % 10);
        v /= 10;
    }
    while (n)
        *p++ = t[--n];
    return p;
}
static void virtio_gpu_get_modes(uint32_t connector, struct drm_mode_modeinfo *m, uint32_t *count) {
    if (!count)
        return;
    uint32_t scanout = ascentdrm_connector_scanout_id(connector);
    if (scanout >= VIRTIO_GPU_MAX_SCANOUTS) {
        *count = 0;
        return;
    }
    struct virtio_gpu_scanout_state *s = &virtio_gpu_gpu.scanouts[scanout];
    uint32_t cap = *count, total = s->enabled ? s->mode_count : 0;
    if (!m) {
        *count = total;
        return;
    }
    uint32_t fill = cap < total ? cap : total;
    for (uint32_t i = 0; i < fill; i++) {
        struct virtio_gpu_mode *m0 = &s->modes[i];
        struct drm_mode_modeinfo *o = &m[i];
        memset(o, 0, sizeof(*o));
        o->hdisplay = m0->width;
        o->hsync_start = o->hdisplay + 8;
        o->hsync_end = o->hdisplay + 16;
        o->htotal = o->hdisplay + 32;
        o->vdisplay = m0->height;
        o->vsync_start = o->vdisplay + 4;
        o->vsync_end = o->vdisplay + 8;
        o->vtotal = o->vdisplay + 12;
        o->vrefresh = m0->refresh;
        o->clock = (uint32_t)(((uint64_t)o->htotal * o->vtotal * o->vrefresh) / 1000ULL);
        o->type = 0x40 | (m0->preferred ? 8 : 0);
        char *p = gpu_dec(o->name, m0->width);
        *p++ = 120;
        p = gpu_dec(p, m0->height);
        *p = 0;
    }
    *count = total;
}
bool virtio_gpu_phase4_bind_drm(void) {
    if (!virtio_gpu_gpu.initialized)
        return false;
    ascentdrm_register_scanout_backend(virtio_gpu_create_dumb,
                                 virtio_gpu_commit_damage,
                                 virtio_gpu_get_modes,
                                 virtio_gpu_queue_flip);
    ascentdrm_register_async_flip(virtio_gpu_submit_flip);
    kprintf("%s", ("[VIRTIO-GPU] Phase 4 DRM/GEM backend bound; GOP retained until first KMS commit\n"));
    return true;
}
bool virtio_gpu_phase4_stress_test(uint32_t cycles, uint32_t damages) {
    if (!virtio_gpu_gpu.initialized || !cycles || !damages)
        return false;
    for (uint32_t i = 0; i < cycles; i++) {
        struct drm_gem_object *obj = NULL;
        if (virtio_gpu_create_dumb(&global_ascentdrm_dev, 64, 64, 32, &obj))
            return false;
        ascentdrm_gem_object_free(&global_ascentdrm_dev, obj);
    }
    struct drm_gem_object *obj = NULL;
    if (virtio_gpu_create_dumb(&global_ascentdrm_dev, 128, 128, 32, &obj))
        return false;
    struct vgpu_scanout_source source = {
        .pixels = obj->virt_addr, .size = obj->size, .width = 128, .height = 128,
        .pitch = 512, .view_width = 128, .view_height = 128,
    };
    bool ok = true;
    gpu_scanout_acquire();
    for (uint32_t i = 0; i < damages && ok; i++) {
        memset(obj->virt_addr, (int)(i & 255), 128 * 128 * 4);
        struct vgpu_scanout_image *image = vgpu_scanout_prepare(&scanout_heads[0],
            &scanout_ops, 0, 128, 128);
        ok = image && vgpu_scanout_copy(image, &source) &&
             vgpu_scanout_publish(&scanout_heads[0], &scanout_ops, 0, image);
    }
    ok = vgpu_scanout_detach(&scanout_heads[0], &scanout_ops, 0) && ok;
    gpu_scanout_release();
    ascentdrm_gem_object_free(&global_ascentdrm_dev, obj);
    kprintf("%s", (ok ? "[VIRTIO-GPU] PASS: source GEM lifetimes, immutable full-frame publication and teardown\n"
                : "[VIRTIO-GPU] FAIL: scanout engine stress\n"));
    return ok;
}

bool virtio_gpu_is_initialized(void) {
    return virtio_gpu_gpu.initialized;
}
const struct pci_device *virtio_gpu_pci_device(void) {
    return virtio_gpu_gpu.initialized ? virtio_gpu_gpu.transport.pci : NULL;
}
void virtio_gpu_get_stats(struct virtio_gpu_stats *out) {
    if (out) {
        *out = virtio_gpu_gpu.stats;
        out->interrupt_mode = (uint64_t)gpu_irq_mode;
        out->frames_in_flight = gpu_render_pending + (virtio_gpu_gpu.command_busy ? 1U : 0U);
        out->cursor_runtime_ms =
            cursor_phase7_started_ms ? lapic_timer_get_ms() - cursor_phase7_started_ms : 0;
        out->pending_flip = __atomic_load_n(&virtio_gpu_gpu.pending_flip, __ATOMIC_RELAXED) ? 1U : 0U;
        out->async_flip_state = __atomic_load_n(&gpu_async_flip_state, __ATOMIC_RELAXED);
    }
}

/* Metadata and explicitly waited operations share fenced control DMA with
 * KMS. Render submissions below retain independent DMA until completion. */
bool virtio_gpu_control(const void *request, uint32_t request_size,
                        void *response, uint32_t response_size, uint32_t *type) {
    return gpu_command(request, request_size, response, response_size, type);
}
uint32_t virtio_gpu_resource_id(void) {
    return __atomic_add_fetch(&virtio_gpu_gpu.next_resource_id, 1, __ATOMIC_RELAXED);
}

/* Blob resources need both the negotiated feature and the host-visible shm
 * window found by virtio_pci_init(). */
bool virtio_gpu_blob_supported(void) {
    return virtio_gpu_gpu.initialized &&
           (virtio_gpu_gpu.negotiated_features & VIRTIO_GPU_F_RESOURCE_BLOB) &&
           virtio_gpu_gpu.transport.shm_present;
}

uint64_t virtio_gpu_shm_size(void) {
    return virtio_gpu_blob_supported() ? virtio_gpu_gpu.transport.shm_size : 0;
}

uint64_t virtio_gpu_shm_phys(void) {
    return virtio_gpu_blob_supported() ? virtio_gpu_gpu.transport.shm_phys : 0;
}
