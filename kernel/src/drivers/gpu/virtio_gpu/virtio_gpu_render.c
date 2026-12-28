#include "virtio_gpu_internal.h"
static bool gpu_render_growing;

static int gpu_render_wait_fence(uint64_t target, bool nowait) {
    uint64_t start = lapic_timer_get_ms();
    for (;;) {
        LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
        gpu_reap_control_locked();
        bool ready = !gpu_sync_command_pending || gpu_sync_command_pending > target;
        for (uint32_t i = 0; i < GPU_BATCH_COMMANDS; i++)
            if ((gpu_batch_pending & (1U << i)) && gpu_batch_fences[i] <= target)
                ready = false;
        for (uint32_t i = 0; i < GPU_RENDER_JOBS; i++)
            if (gpu_render_jobs[i].state == 1 && gpu_render_jobs[i].fence <= target)
                ready = false;
        bool failed = gpu_render_failed;
        LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
        gpu_wake_worker_if_reclaim_pending();
        if (ready) return failed ? -5 : 0;
        if (nowait) return -16;
        if (lapic_timer_get_ms() - start >= GPU_TIMEOUT_MS) return -5;
        gpu_wait_for_control(start);
    }
}

int virtio_gpu_wait_idle(bool nowait) {
    /* Snapshot the submitted prefix; later clients cannot extend the wait. */
    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    uint64_t target = __atomic_load_n(&virtio_gpu_gpu.next_fence_id, __ATOMIC_RELAXED);
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    return gpu_render_wait_fence(target, nowait);
}

static int gpu_render_wait_objects(struct drm_gem_object **objects, uint32_t count,
                                  uint32_t context, bool nowait) {
    uint64_t fences[GPU_RENDER_JOBS] = {0};
    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    gpu_reap_control_locked();
    /* Every active slot owns BO references and one bit in each referenced BO.
     * Unioning these masks finds exact dependencies without allocation or
     * scanning the BO arrays of unrelated submissions. Bits are cleared only
     * after a validated completion, before the slot can be reused. */
    uint32_t candidates = 0;
    for (uint32_t i = 0; i < GPU_RENDER_JOBS; i++)
        if (gpu_render_jobs[i].state == 1 &&
            (!context || gpu_render_jobs[i].context != context))
            candidates |= 1U << i;
    uint32_t pending = 0;
    /* No foreign producer means there are no BO dependencies to inspect.
     * Once all candidate slots are covered, later BOs cannot add a wait. */
    for (uint32_t n = 0; n < count && (pending & candidates) != candidates; n++)
        pending |= objects[n]->virgl_pending_jobs;
    for (uint32_t i = 0; i < GPU_RENDER_JOBS; i++) {
        struct gpu_render_job *job = &gpu_render_jobs[i];
        if (!(pending & candidates & (1U << i)))
            continue;
        fences[i] = job->fence;
    }
    uint64_t completed;
    bool failed = gpu_render_failed;
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    gpu_wake_worker_if_reclaim_pending();
    if (failed) return -5;
    if (!(pending & candidates)) return 0;
    if (nowait) {
        /* Linux answers a nowait wait with EBUSY at once. A 1-tick sleep here
         * made every "busy?" query cost ~1 ms, and Mesa's virgl buffer cache
         * asks it of each cached candidate when looking for a reusable BO:
         * as the cache filled during play, every lookup cost one tick per
         * busy entry and frame rate slid from 60 to single digits with all
         * CPUs idle. Yield instead: a thread that re-polls in a loop still
         * hands the CPU to runnable work, but an uncontended query returns
         * immediately. */
        struct thread *self = sched_get_current();
        if (self && !self->is_idle && hal_irq_enabled())
            sched_yield();
        return -16;
    }
    uint64_t start = lapic_timer_get_ms();
    /* A BO wait covers its producers, not an entire device fence prefix.
     * Snapshot fence identities as well as slots: completion/cleanup can
     * immediately reuse a slot for unrelated work while this caller sleeps. */
    for (;;) {
        LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
        gpu_reap_control_locked();
        bool ready = true;
        for (uint32_t i = 0; i < GPU_RENDER_JOBS; i++)
            if (fences[i] && gpu_render_jobs[i].state == 1 &&
                gpu_render_jobs[i].fence == fences[i])
                ready = false;
        failed = gpu_render_failed;
        completed = virtio_gpu_gpu.stats.commands_completed;
        LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
        gpu_wake_worker_if_reclaim_pending();
        if (failed) return -5;
        if (ready) return 0;
        if (lapic_timer_get_ms() - start >= GPU_TIMEOUT_MS) return -5;
        /* A worker may reap the producer before waiter registration while
         * unrelated jobs remain pending. Detect that progress after enqueue
         * so this wait cannot sleep until an unrelated job or the watchdog. */
        gpu_wait_for_control_progress(start, &completed);
    }
}

int virtio_gpu_render_wait(struct drm_gem_object **objects, uint32_t count,
                          uint32_t context) {
    return gpu_render_wait_objects(objects, count, context, false);
}

int virtio_gpu_render_wait_bo(struct drm_gem_object *object, bool nowait) {
    return gpu_render_wait_objects(&object, 1, 0, nowait);
}

void gpu_render_reclaim(void) {
    struct {
        struct drm_gem_object **objects;
        uint32_t count;
        void (*notify)(void *, int);
        void *data;
        int error;
    } completed[GPU_RENDER_JOBS];
    uint32_t count = 0;
    /* Claim all completed work in one critical section. Empty scans occur on
     * every submission and worker pass; they need only one lock acquisition.
     * Detach cleanup metadata before publishing a free slot, so callbacks or
     * another CPU may reuse its DMA without changing this cleanup's snapshot. */
    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    for (uint32_t i = 0; i < GPU_RENDER_JOBS; i++) {
        struct gpu_render_job *job = &gpu_render_jobs[i];
        if (job->state != 2 && !(job->state == 4 && job->notify))
            continue;
        bool valid = job->state == 2;
        completed[count].objects = valid ? job->objects : NULL;
        completed[count].count = valid ? job->count : 0;
        completed[count].notify = job->notify;
        completed[count].data = job->notify_data;
        completed[count].error = valid ? 0 : -5;
        count++;
        job->notify = NULL;
        job->notify_data = NULL;
        /* Invalid fences retain their DMA, references and slot in quarantine;
         * only the error callback is consumed, exactly once. */
        if (valid) {
            job->objects = NULL;
            job->count = 0;
            job->state = 0;
        }
    }
    __atomic_store_n(&gpu_render_reclaim_pending, 0, __ATOMIC_RELEASE);
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    for (uint32_t i = 0; i < count; i++) {
        struct drm_gem_object **objects = completed[i].objects;
        if (completed[i].notify)
            completed[i].notify(completed[i].data, completed[i].error);
        for (uint32_t n = 0; n < completed[i].count; n++)
            if (ascentdrm_gem_put_last(objects[n]))
                ascentdrm_gem_object_free(objects[n]->dev, objects[n]);
        kfree(objects);
    }
}

/* On success consumes the caller's reference array, including the references
 * in it. Failure leaves both owned by the caller. No shared command DMA is
 * reused while the host can still access it, even if a later wait times out. */
bool virtio_gpu_render_submit_parts(const void *request, uint32_t request_size,
                                   const void *payload, uint32_t payload_size,
                                   struct drm_gem_object **objects, uint32_t count,
                                   void (*notify)(void *, int), void *notify_data) {
    if (__atomic_load_n(&gpu_pm_quiescing, __ATOMIC_ACQUIRE) ||
        !gpu_render_capacity || !request ||
        request_size < sizeof(struct virtio_gpu_ctrl_hdr) || request_size > REQ_CAP ||
        payload_size > REQ_CAP - request_size || (payload_size && !payload))
        return false;
    uint32_t size = request_size + payload_size;
    uint64_t start = lapic_timer_get_ms();
    struct gpu_render_job *job = NULL;
    while (!job) {
        gpu_drain_completions();
        gpu_render_reclaim();
        bool try_grow = false;
        LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
        for (uint32_t i = 0; i < gpu_render_capacity; i++)
            if (!gpu_render_jobs[i].state) {
                job = &gpu_render_jobs[i];
                job->state = 3;
                break;
            }
        if (!job && gpu_render_capacity < GPU_RENDER_JOBS && !gpu_render_growing) {
            gpu_render_growing = true;
            try_grow = true;
        }
        LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
        if (try_grow) {
            uint32_t max_bytes = ((REQ_CAP + 7U) & ~7U) + sizeof(struct virtio_gpu_ctrl_hdr);
            dma_buffer_t *fresh = dma_alloc(max_bytes, DMA_FLAG_ANYWHERE);
            LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
            if (fresh && gpu_render_capacity < GPU_RENDER_JOBS) {
                job = &gpu_render_jobs[gpu_render_capacity++];
                job->dma = fresh;
                job->state = 3;
                fresh = NULL;
            }
            gpu_render_growing = false;
            LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
            if (fresh) dma_free(fresh);
        }
        if (!job) {
            if (lapic_timer_get_ms() - start >= GPU_TIMEOUT_MS) return false;
            gpu_wait_for_control(start);
        }
    }
    uint32_t offset = (size + 7U) & ~7U;
    uint32_t bytes = offset + sizeof(struct virtio_gpu_ctrl_hdr);
    if (!job->dma || job->dma->size < bytes) goto fail;
    memcpy(job->dma->virt, request, request_size);
    if (payload_size)
        memcpy((uint8_t *)job->dma->virt + request_size, payload, payload_size);
    memset((uint8_t *)job->dma->virt + offset, 0, sizeof(struct virtio_gpu_ctrl_hdr));
    struct virtio_gpu_ctrl_hdr *wire = job->dma->virt;
    wire->flags |= VIRTIO_GPU_FLAG_FENCE;
    struct virtq_iov out = {job->dma->phys, size};
    struct virtq_iov in = {job->dma->phys + offset, sizeof(*wire)};
    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    /* Fence numbering must follow descriptor submission order, including
     * synchronous KMS commands sharing this queue. */
    wire->fence_id = __atomic_add_fetch(&virtio_gpu_gpu.next_fence_id, 1, __ATOMIC_RELAXED);
    if (__atomic_load_n(&gpu_pm_quiescing, __ATOMIC_ACQUIRE) ||
        gpu_render_failed ||
        virtq_submit_deferred(&virtio_gpu_gpu.controlq, &out, 1, &in, 1, job) < 0) {
        LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
        goto fail;
    }
    job->objects = objects;
    job->count = count;
    job->context = wire->ctx_id;
    job->fence = wire->fence_id;
    job->notify = notify;
    job->notify_data = notify_data;
    job->response_offset = offset;
    job->state = 1;
    uint32_t slot_bit = 1U << (uint32_t)(job - gpu_render_jobs);
    for (uint32_t n = 0; n < count; n++)
        objects[n]->virgl_pending_jobs |= slot_bit;
    gpu_render_pending++;
    virtio_gpu_gpu.stats.commands_submitted++;
    virtio_gpu_gpu.stats.async_submitted++;
    uint64_t in_flight = gpu_render_pending + (virtio_gpu_gpu.command_busy ? 1U : 0U);
    if (in_flight > virtio_gpu_gpu.stats.max_frames_in_flight)
        virtio_gpu_gpu.stats.max_frames_in_flight = in_flight;
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    /* Doorbell outside gpu_poll_lock (gpu_kick_unlocked); the job is fully
     * recorded before the device can complete it. */
    virtq_kick(&virtio_gpu_gpu.controlq);
    return true;
fail:
    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    job->state = 0;
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    return false;
}

bool virtio_gpu_render_queued(void) {
    return gpu_render_capacity != 0;
}

bool virtio_gpu_render_submit_notify(const void *request, uint32_t size,
                                    struct drm_gem_object **objects, uint32_t count,
                                    void (*notify)(void *, int), void *notify_data) {
    return virtio_gpu_render_submit_parts(request, size, NULL, 0, objects, count,
                                          notify, notify_data);
}

bool virtio_gpu_render_submit(const void *request, uint32_t size,
                             struct drm_gem_object **objects, uint32_t count) {
    return virtio_gpu_render_submit_notify(request, size, objects, count, NULL, NULL);
}
