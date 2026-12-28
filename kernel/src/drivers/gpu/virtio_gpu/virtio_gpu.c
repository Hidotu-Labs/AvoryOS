#include "virtio_gpu_internal.h"
struct virtio_gpu_device virtio_gpu_gpu;
spinlock_t gpu_cursor_lock, gpu_cursor_shape_lock;
volatile bool gpu_pm_quiescing;
bool gpu_pm_suspended;
bool gpu_pm_command_gate_held;
uint32_t cursor_resource_id;
dma_buffer_t *cursor_shape_dma;
uint32_t fbcon_scanout_id = 0;
spinlock_t gpu_poll_lock;
spinlock_t gpu_present_lock;
/* Task-context presentation gate. Native and imported producer GEMs share
 * each head's immutable staging pair, SET_SCANOUT and front-resource state.
 * Acquire before taking a framebuffer snapshot and retain through publication.
 * Contending task contexts park on gpu_scanout_wait; IRQ/completion paths do
 * not take this gate, so they can make progress while a presenter owns it. */
uint32_t gpu_scanout_busy;
wait_queue_t gpu_scanout_wait;
struct vgpu_scanout_head scanout_heads[VIRTIO_GPU_MAX_SCANOUTS];
struct virgl_scanout_ref *virgl_scanout_refs[VIRTIO_GPU_MAX_SCANOUTS];

/* Wait for a task-context gate without keeping the waiter runnable. The
 * post-enqueue try closes the release-before-park race; release wakes one
 * waiter after publishing the free state. */
static void gpu_gate_wait_acquire(volatile uint32_t *gate,
                                  wait_queue_t *waiters,
                                  struct thread *self) {
    wait_queue_entry_t entry = {.thread = self};
    for (;;) {
        if (gpu_gate_try_acquire(gate))
            return;

        hal_irq_state_t flags = hal_irq_save();
        if (gpu_gate_try_acquire(gate)) {
            hal_irq_restore(flags);
            return;
        }

        self->wakeup_ticks = 0;
        self->state = THREAD_BLOCKED;
        wait_queue_add_tail(waiters, &entry);
        bool acquired = gpu_gate_try_acquire(gate);
        if (!acquired) {
            hal_irq_restore(flags);
            sched_yield();
            flags = hal_irq_save();
        }
        wait_queue_remove(waiters, &entry);
        self->wakeup_ticks = 0;
        if (self->state == THREAD_BLOCKED)
            self->state = THREAD_RUNNING;
        hal_irq_restore(flags);
        if (acquired)
            return;
    }
}

void gpu_scanout_acquire(void) {
    if (gpu_gate_try_acquire(&gpu_scanout_busy))
        return;

    struct thread *self = sched_get_current();
    if (self && !self->is_idle && hal_irq_enabled()) {
        gpu_gate_wait_acquire(&gpu_scanout_busy, &gpu_scanout_wait, self);
        return;
    }

    /* Early boot and IRQ-disabled callers cannot park. Preserve their old
     * progress path; normal graphics task contexts use the wait queue above. */
    while (!gpu_gate_try_acquire(&gpu_scanout_busy)) {
        if (hal_irq_enabled())
            sched_yield();
        else
            __asm__ volatile("pause" ::: "memory");
    }
}
wait_queue_t gpu_worker_wait;
bool gpu_worker_started;
uint32_t gpu_async_flip_state;
bool gpu_flip_worker_started;
wait_queue_t gpu_flip_wait;
uint64_t gpu_last_flip_event_ns;
/* Frame-stall watcher inputs: the compositor thread that issues PAGE_FLIP and
 * the gap before the latest flip event (streaming when well under 40 ms). */
uint32_t gpu_flip_owner_tid;
uint64_t gpu_last_flip_interval_ns;
bool gpu_irq_installed;
enum gpu_irq_mode gpu_irq_mode;
volatile uint32_t gpu_pending_work;
bool gpu_phase8_started, gpu_phase8_reported;
uint64_t gpu_phase8_started_ms;
_Static_assert(GPU_RENDER_JOBS <= 32, "render slot mask width");
_Static_assert(GPU_RENDER_PREALLOC <= GPU_RENDER_JOBS, "prealloc count");
struct gpu_render_job gpu_render_jobs[GPU_RENDER_JOBS];
uint32_t gpu_render_capacity;
uint32_t gpu_render_pending;
uint32_t gpu_render_reclaim_pending;
bool gpu_render_failed;
bool handle_render_completion(void *cookie, uint32_t used) {
    for (uint32_t i = 0; i < GPU_RENDER_JOBS; i++) {
        struct gpu_render_job *job = &gpu_render_jobs[i];
        if (cookie != job || job->state != 1)
            continue;
        struct virtio_gpu_ctrl_hdr *reply =
            (void *)((uint8_t *)job->dma->virt + job->response_offset);
        bool valid = used == sizeof(*reply) && (reply->flags & VIRTIO_GPU_FLAG_FENCE) &&
            reply->fence_id == job->fence && reply->type == VIRTIO_GPU_RESP_OK_NODATA;
        if (!valid) {
            gpu_render_failed = true;
            virtio_gpu_gpu.stats.host_errors++;
        }
        /* A returned descriptor without a valid GPU fence does not prove
         * rendering finished. Quarantine its BO references on device error. */
        job->state = valid ? 2 : 4;
        if (valid)
            for (uint32_t n = 0; n < job->count; n++)
                job->objects[n]->virgl_pending_jobs &= ~(1U << i);
        if (valid || job->notify) {
            __atomic_add_fetch(&gpu_render_reclaim_pending, 1, __ATOMIC_RELEASE);
            __atomic_fetch_or(&gpu_pending_work, GPU_WORK_CONTROL, __ATOMIC_RELEASE);
        }
        gpu_render_pending--;
        virtio_gpu_gpu.stats.commands_completed++;
        virtio_gpu_gpu.stats.async_completed++;
        return true;
    }
    return false;
}
uint64_t gpu_sync_command_pending;
#define GPU_BATCH_SLOT_SIZE 256U
#define GPU_BATCH_RESP_OFF 128U
uint64_t gpu_batch_fences[GPU_BATCH_COMMANDS];
uint32_t gpu_batch_pending;
bool gpu_batch_waiter, gpu_batch_failed;
bool handle_batch_completion(void *cookie, uint32_t used) {
    for (uint32_t index = 0; index < GPU_BATCH_COMMANDS; index++) {
        uint32_t bit = 1U << index;
        if (!(gpu_batch_pending & bit) || cookie != &gpu_batch_fences[index])
            continue;
        struct virtio_gpu_ctrl_hdr *response = (void *)((uint8_t *)virtio_gpu_gpu.present_dma->virt +
            index * GPU_BATCH_SLOT_SIZE + GPU_BATCH_RESP_OFF);
        if (used != sizeof(*response) || !(response->flags & VIRTIO_GPU_FLAG_FENCE) ||
            response->fence_id != gpu_batch_fences[index] ||
            response->type != VIRTIO_GPU_RESP_OK_NODATA) {
            gpu_batch_failed = true;
            if (used == sizeof(*response) && response->type >= VIRTIO_GPU_RESP_ERR_UNSPEC &&
                response->type <= VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                virtio_gpu_gpu.stats.host_errors++;
            else
                virtio_gpu_gpu.stats.invalid_responses++;
        }
        gpu_batch_pending &= ~bit;
        virtio_gpu_gpu.stats.commands_completed++;
        if (!gpu_batch_pending && !gpu_batch_waiter)
            virtio_gpu_gpu.command_busy = false;
        return true;
    }
    return false;
}
uint32_t gpu_sync_command_used;
bool gpu_sync_command_waiter;
uint32_t gpu_command_owner;
wait_queue_t gpu_command_owner_wait;
wait_queue_t gpu_command_wait;

bool handle_sync_completion(void *cookie, uint32_t used) {
    uintptr_t tag = (uintptr_t)cookie;
    if (gpu_sync_command_pending && tag == gpu_sync_command_pending)
        gpu_sync_command_pending = 0;
    else
        return false;
    virtio_gpu_gpu.stats.commands_completed++;
    gpu_sync_command_used = used;
    if (!gpu_sync_command_waiter)
        virtio_gpu_gpu.command_busy = false;
    return true;
}
bool gpu_control_ready(void) {
    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    if (virtio_gpu_gpu.command_busy)
        gpu_reap_control_locked();
    bool ready = !virtio_gpu_gpu.command_busy;
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    gpu_wake_worker_if_reclaim_pending();
    return ready;
}
void gpu_wait_for_control_progress(uint64_t start, const uint64_t *completed) {
    struct thread *self = sched_get_current();
    if (!self || self->is_idle || !hal_irq_enabled()) {
        __asm__ volatile("pause");
        return;
    }
    wait_queue_entry_t entry = {.thread = self};
    uint64_t elapsed = lapic_timer_get_ms() - start;
    if (elapsed >= GPU_TIMEOUT_MS)
        return;
    hal_irq_state_t irq_flags = hal_irq_save();
    self->wakeup_ticks = lapic_timer_get_ticks() +
        (gpu_irq_installed ? GPU_TIMEOUT_MS - elapsed : 1);
    self->state = THREAD_BLOCKED;
    wait_queue_add(&gpu_command_wait, &entry);
    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    bool ready = (completed && virtio_gpu_gpu.stats.commands_completed != *completed) ||
        (!gpu_sync_command_pending && !gpu_batch_pending && !gpu_render_pending) ||
        virtio_gpu_gpu.controlq.last_used_idx != virtio_gpu_gpu.controlq.used->idx ||
        lapic_timer_get_ms() - start >= GPU_TIMEOUT_MS;
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    if (ready) {
        wait_queue_remove(&gpu_command_wait, &entry);
        if (self->state == THREAD_BLOCKED)
            self->state = THREAD_RUNNING;
        self->wakeup_ticks = 0;
        hal_irq_restore(irq_flags);
    } else {
        hal_irq_restore(irq_flags);
        sched_yield();
        wait_queue_remove(&gpu_command_wait, &entry);
        if (self->state == THREAD_BLOCKED)
            self->state = THREAD_RUNNING;
    }
    self->wakeup_ticks = 0;
}
/* The controlq notify is a VM exit, and QEMU's virtio-gpu (virgl) processes
 * the queue inside that exit, under its global lock. While the host GPU or
 * QEMU's main loop is busy the write blocks for tens of ms. Doing it under
 * gpu_poll_lock - an IRQ-masking spinlock every GPU path takes - stalled all
 * submitters and IPIs behind one exit (max-hold 43 ms: dropped frames, slow
 * TLB acks). Descriptors are published under the lock; the doorbell rings
 * after it is dropped. Caller holds gpu_poll_lock; it is held again on return.
 * Notifying late is safe: the device consumes everything published so far. */
static void gpu_kick_unlocked(void) {
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    virtq_kick(&virtio_gpu_gpu.controlq);
    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
}
static bool gpu_command_locked(
    const void *req, uint32_t req_len, void *resp, uint32_t resp_len, uint32_t *resp_type) {
    if (virtio_gpu_gpu.command_busy)
        gpu_reap_control_locked();
    if (__atomic_load_n(&gpu_pm_quiescing, __ATOMIC_ACQUIRE) ||
        !virtio_gpu_gpu.initialized || !virtio_gpu_gpu.command_dma || !req || !resp || virtio_gpu_gpu.command_busy ||
        req_len < sizeof(struct virtio_gpu_ctrl_hdr) || req_len > REQ_CAP ||
        resp_len < sizeof(struct virtio_gpu_ctrl_hdr) || resp_len > RESP_CAP)
        return false;
    virtio_gpu_gpu.command_busy = true;
    uint8_t *base = (uint8_t *)virtio_gpu_gpu.command_dma->virt;
    memset(base + REQ_OFF, 0, req_len);
    memset(base + RESP_OFF, 0, resp_len);
    memcpy(base + REQ_OFF, req, req_len);
    uint64_t seq = __atomic_add_fetch(&virtio_gpu_gpu.next_fence_id, 1, __ATOMIC_RELAXED);
    struct virtio_gpu_ctrl_hdr *wire = (struct virtio_gpu_ctrl_hdr *)(base + REQ_OFF);
    wire->flags |= VIRTIO_GPU_FLAG_FENCE;
    wire->fence_id = seq;
    struct virtq_iov out = {virtio_gpu_gpu.command_dma->phys + REQ_OFF, req_len};
    struct virtq_iov in = {virtio_gpu_gpu.command_dma->phys + RESP_OFF, resp_len};
    if (virtq_submit_deferred(&virtio_gpu_gpu.controlq, &out, 1, &in, 1,
                              (void *)(uintptr_t)seq) < 0) {
        virtio_gpu_gpu.command_busy = false;
        return false;
    }
    gpu_sync_command_pending = seq;
    gpu_sync_command_waiter = true;
    gpu_sync_command_used = 0;
    virtio_gpu_gpu.stats.commands_submitted++;
    /* Never notify under gpu_poll_lock: see gpu_kick_unlocked(). */
    gpu_kick_unlocked();

    uint64_t start = lapic_timer_get_ms();
    for (;;) {
        gpu_reap_control_locked();
        if (!gpu_sync_command_pending) {
            uint32_t used_len = gpu_sync_command_used;
            gpu_sync_command_waiter = false;
            if (used_len < sizeof(struct virtio_gpu_ctrl_hdr) || used_len > resp_len) {
                virtio_gpu_gpu.stats.invalid_responses++;
                virtio_gpu_gpu.command_busy = false;
                return false;
            }
            struct virtio_gpu_ctrl_hdr *h = (struct virtio_gpu_ctrl_hdr *)(base + RESP_OFF);
            if (!response_valid(h->type) || !(h->flags & VIRTIO_GPU_FLAG_FENCE) ||
                h->fence_id != seq) {
                virtio_gpu_gpu.stats.invalid_responses++;
                virtio_gpu_gpu.command_busy = false;
                return false;
            }
            memcpy(resp, h, used_len);
            if (used_len < resp_len)
                memset((uint8_t *)resp + used_len, 0, resp_len - used_len);
            if (resp_type)
                *resp_type = h->type;
            if (h->type >= VIRTIO_GPU_RESP_ERR_UNSPEC)
                virtio_gpu_gpu.stats.host_errors++;
            virtio_gpu_gpu.command_busy = false;
            return true;
        }
        if (lapic_timer_get_ms() - start >= GPU_TIMEOUT_MS) {
            virtio_gpu_gpu.stats.commands_timed_out++;
            gpu_sync_command_waiter = false;
            return false;
        }
        LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
        gpu_wait_for_control(start);
        LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    }
}
bool
gpu_command(const void *req, uint32_t req_len, void *resp, uint32_t resp_len, uint32_t *resp_type) {
    while (!gpu_gate_try_acquire(&gpu_command_owner)) {
        /* Console flushing holds its IRQ-saving lock. An earlier command
         * may have parked on this CPU waiting for a control-queue interrupt;
         * spinning here would prevent both its wakeup and its resumption.
         * IRQ-masked callers are atomic and must retry later. */
        if (!hal_irq_enabled())
            return false;
        struct thread *self = sched_get_current();
        if (self && !self->is_idle) {
            gpu_gate_wait_acquire(&gpu_command_owner, &gpu_command_owner_wait,
                                  self);
            break;
        }
        __asm__ volatile("pause" ::: "memory");
    }
    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    bool ok = gpu_command_locked(req, req_len, resp, resp_len, resp_type);
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    gpu_wake_worker_if_reclaim_pending();
    __atomic_store_n(&gpu_command_owner, 0, __ATOMIC_RELEASE);
    wait_queue_wake_one(&gpu_command_owner_wait);
    return ok;
}
bool gpu_command_batch(const void *const *requests, const uint32_t *lengths,
                               uint32_t count) {
    while (!gpu_gate_try_acquire(&gpu_command_owner)) {
        if (!hal_irq_enabled())
            return false;
        struct thread *self = sched_get_current();
        if (self && !self->is_idle) {
            gpu_gate_wait_acquire(&gpu_command_owner, &gpu_command_owner_wait,
                                  self);
            break;
        }
        __asm__ volatile("pause" ::: "memory");
    }
    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    gpu_reap_control_locked();
    bool ok = false;
    if (__atomic_load_n(&gpu_pm_quiescing, __ATOMIC_ACQUIRE) ||
        !virtio_gpu_gpu.initialized || !virtio_gpu_gpu.present_dma || virtio_gpu_gpu.command_busy ||
        !count || count > GPU_BATCH_COMMANDS)
        goto release;
    for (uint32_t index = 0; index < count; index++)
        if (!requests[index] || lengths[index] < sizeof(struct virtio_gpu_ctrl_hdr) ||
            lengths[index] > GPU_BATCH_RESP_OFF)
            goto release;
    virtio_gpu_gpu.command_busy = true;
    gpu_batch_waiter = true;
    gpu_batch_failed = false;
    uint32_t submitted = 0;
    for (uint32_t index = 0; index < count; index++) {
        uint8_t *slot = (uint8_t *)virtio_gpu_gpu.present_dma->virt + index * GPU_BATCH_SLOT_SIZE;
        memset(slot, 0, GPU_BATCH_SLOT_SIZE);
        memcpy(slot, requests[index], lengths[index]);
        struct virtio_gpu_ctrl_hdr *header = (void *)slot;
        gpu_batch_fences[index] = __atomic_add_fetch(&virtio_gpu_gpu.next_fence_id, 1, __ATOMIC_RELAXED);
        header->flags |= VIRTIO_GPU_FLAG_FENCE;
        header->fence_id = gpu_batch_fences[index];
        struct virtq_iov outgoing = {virtio_gpu_gpu.present_dma->phys + index * GPU_BATCH_SLOT_SIZE, lengths[index]};
        struct virtq_iov incoming = {virtio_gpu_gpu.present_dma->phys + index * GPU_BATCH_SLOT_SIZE +
                                    GPU_BATCH_RESP_OFF, sizeof(*header)};
        if (virtq_submit_deferred(&virtio_gpu_gpu.controlq, &outgoing, 1, &incoming, 1,
                                  &gpu_batch_fences[index]) < 0)
            break;
        gpu_batch_pending |= 1U << index;
        submitted++;
        virtio_gpu_gpu.stats.commands_submitted++;
    }
    if (submitted)
        gpu_kick_unlocked();
    uint64_t start = lapic_timer_get_ms();
    for (;;) {
        gpu_reap_control_locked();
        if (!gpu_batch_pending) {
            ok = submitted == count && !gpu_batch_failed;
            gpu_batch_waiter = false;
            virtio_gpu_gpu.command_busy = false;
            break;
        }
        if (lapic_timer_get_ms() - start >= GPU_TIMEOUT_MS) {
            virtio_gpu_gpu.stats.commands_timed_out++;
            gpu_batch_waiter = false;
            break;
        }
        LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
        gpu_wait_for_control(start);
        LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    }
release:
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    gpu_wake_worker_if_reclaim_pending();
    __atomic_store_n(&gpu_command_owner, 0, __ATOMIC_RELEASE);
    wait_queue_wake_one(&gpu_command_owner_wait);
    return ok;
}
int virtio_gpu_pm_probe(struct device *dev) {
    if (!virtio_gpu_gpu.initialized || !virtio_gpu_gpu.transport.pci ||
        virtio_gpu_gpu.transport.pci->kernel_device != dev)
        return -1;
    dev->driver_data = virtio_gpu_gpu.transport.pci;
    return 0;
}
void read_config(void) {
    uint8_t a, b;
    do {
        a = virtio_gpu_gpu.transport.common->config_generation;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        virtio_gpu_gpu.num_scanouts = virtio_gpu_gpu.config->num_scanouts;
        virtio_gpu_gpu.num_capsets = virtio_gpu_gpu.config->num_capsets;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        b = virtio_gpu_gpu.transport.common->config_generation;
    } while (a != b);
}
bool virtio_gpu_get_display_info(struct virtio_gpu_resp_display_info *out) {
    if (!virtio_gpu_gpu.initialized || !out)
        return false;
    struct virtio_gpu_ctrl_hdr req;
    memset(&req, 0, sizeof(req));
    req.type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO;
    struct virtio_gpu_resp_display_info resp;
    uint32_t type = 0;
    if (!gpu_command(&req, sizeof(req), &resp, sizeof(resp), &type) ||
        type != VIRTIO_GPU_RESP_OK_DISPLAY_INFO)
        return false;
    *out = resp;
    return true;
}

static void gpu_mode_add(
    struct virtio_gpu_scanout_state *s, uint32_t w, uint32_t h, uint32_t refresh, bool preferred) {
    if (!s || !w || !h || w > 8192 || h > 8192)
        return;
    if (!refresh)
        refresh = 60;
    for (uint32_t i = 0; i < s->mode_count; i++)
        if (s->modes[i].width == w && s->modes[i].height == h && s->modes[i].refresh == refresh) {
            if (preferred)
                s->modes[i].preferred = 1;
            return;
        }
    if (s->mode_count >= VIRTIO_GPU_MAX_MODES)
        return;
    struct virtio_gpu_mode *m = &s->modes[s->mode_count++];
    m->width = (uint16_t)w;
    m->height = (uint16_t)h;
    m->refresh = (uint16_t)refresh;
    m->preferred = preferred ? 1 : 0;
}
static void gpu_parse_dtd(struct virtio_gpu_scanout_state *s, const uint8_t *d) {
    uint32_t clock = (uint32_t)(d[0] | ((uint32_t)d[1] << 8)) * 10000U;
    if (!clock)
        return;
    uint32_t w = d[2] | ((uint32_t)(d[4] & 0xF0) << 4);
    uint32_t hb = d[3] | ((uint32_t)(d[4] & 0x0F) << 8);
    uint32_t h = d[5] | ((uint32_t)(d[7] & 0xF0) << 4);
    uint32_t vb = d[6] | ((uint32_t)(d[7] & 0x0F) << 8);
    uint64_t total = (uint64_t)(w + hb) * (h + vb);
    gpu_mode_add(s, w, h, total ? (uint32_t)((clock + total / 2) / total) : 60, false);
}
bool gpu_edid_valid(const uint8_t *e, uint32_t size) {
    static const uint8_t header[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    if (size < 128 || memcmp(e, header, 8))
        return false;
    uint32_t blocks = 1U + e[126];
    if (blocks > size / 128U)
        return false;
    for (uint32_t b = 0; b < blocks; b++) {
        uint8_t sum = 0;
        for (uint32_t i = 0; i < 128; i++)
            sum = (uint8_t)(sum + e[b * 128U + i]);
        if (sum)
            return false;
    }
    return true;
}
static bool gpu_read_edid(uint32_t scanout, struct virtio_gpu_scanout_state *s) {
    if (!(virtio_gpu_gpu.negotiated_features & VIRTIO_GPU_F_EDID) || !s)
        return false;
    struct virtio_gpu_get_edid req;
    struct virtio_gpu_resp_edid resp;
    memset(&req, 0, sizeof(req));
    req.hdr.type = VIRTIO_GPU_CMD_GET_EDID;
    req.scanout = scanout;
    uint32_t type = 0;
    virtio_gpu_gpu.stats.edid_reads++;
    if (!gpu_command(&req, sizeof(req), &resp, sizeof(resp), &type) ||
        type != VIRTIO_GPU_RESP_OK_EDID || resp.size > sizeof(resp.edid) ||
        !gpu_edid_valid(resp.edid, resp.size)) {
        virtio_gpu_gpu.stats.edid_failures++;
        return false;
    }
    s->edid_valid = true;
    s->edid_size = resp.size;
    memcpy(s->edid, resp.edid, resp.size);
    for (uint32_t off = 54; off + 18 <= 126; off += 18)
        gpu_parse_dtd(s, resp.edid + off);
    for (uint32_t off = 38; off < 54; off += 2) {
        uint8_t a = resp.edid[off], b = resp.edid[off + 1];
        if (a == 1 && b == 1)
            continue;
        uint32_t w = (a + 31U) * 8U, h;
        switch (b >> 6) {
        case 0:
            h = w * 10U / 16U;
            break;
        case 1:
            h = w * 3U / 4U;
            break;
        case 2:
            h = w * 4U / 5U;
            break;
        default:
            h = w * 9U / 16U;
            break;
        }
        gpu_mode_add(s, w, h, (b & 63U) + 60U, false);
    }
    uint32_t blocks = 1U + resp.edid[126];
    for (uint32_t block = 1; block < blocks; block++) {
        const uint8_t *x = resp.edid + block * 128U;
        if (x[0] != 0x02)
            continue;
        uint32_t end = x[2];
        if (end < 4 || end > 127)
            continue;
        for (uint32_t off = end; off + 18 <= 127; off += 18)
            gpu_parse_dtd(s, x + off);
    }
    virtio_gpu_gpu.stats.edid_modes += s->mode_count;
    return true;
}
bool gpu_refresh_displays(void) {
    struct virtio_gpu_resp_display_info info;
    if (!virtio_gpu_get_display_info(&info))
        return false;
    virtio_gpu_gpu.display_info = info;
    virtio_gpu_gpu.stats.display_refreshes++;
    for (uint32_t i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++) {
        struct virtio_gpu_scanout_state *s = &virtio_gpu_gpu.scanouts[i];
        memset(s, 0, sizeof(*s));
        struct virtio_gpu_display_one *d = &info.pmodes[i];
        s->enabled = d->enabled && d->r.width && d->r.height;
        if (!s->enabled)
            continue;
        gpu_mode_add(s, d->r.width, d->r.height, 60, true);
        gpu_read_edid(i, s);
    }
    return true;
}
