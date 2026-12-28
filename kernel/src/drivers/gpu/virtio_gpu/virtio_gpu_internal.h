/* Shared by virtio_gpu.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_GPU_VIRTIO_GPU_VIRTIO_GPU_INTERNAL_H
#define SRC_DRIVERS_GPU_VIRTIO_GPU_VIRTIO_GPU_INTERNAL_H

#include "drivers/gpu/virtio_gpu/virtio_gpu.h"
#include "drivers/gpu/virtio_gpu/virtio_gpu_scanout.h"
#include "../../../lock/lockdiag.h"
#include "../../../fb/vblank.h"
#include "../../../fb/framebuffer.h"
#include "apic/lapic_timer.h"
#include <ascension/cpu/irq.h>
#include "smp/smp.h"
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include "console/klog.h"
#include "drivers/pci/pci.h"
#include "drivers/manager/device.h"
#include "drivers/gpu/drm/drm.h"
#include "drivers/input/mouse.h"
#include <ascension/mm/heap.h>
#include "lib/string.h"
#include "lib/tsc.h"
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/socket/af_netlink.h>
#include <ascension/fs/sysfs.h>
#include <ascension/fs/vfs.h>
#include <stdint.h>
#define GPU_TIMEOUT_MS 1000
#define GPU_CURSOR_IMAGE_BYTES (64U * 64U * 4U)
#define REQ_OFF        0
#define REQ_CAP        (1024U * 1024U + 32U)
#define RESP_OFF       ((REQ_CAP + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1))
#define RESP_CAP       (64U * 1024U)
/* Host textures remain pinned until a successful replacement. A failed
 * SET_SCANOUT can still complete later, so retain uncertain selections too. */
struct virgl_scanout_ref { struct drm_gem_object *object; struct virgl_scanout_ref *next; };
enum gpu_irq_mode { GPU_IRQ_POLL, GPU_IRQ_INTX, GPU_IRQ_MSIX };
#define GPU_WORK_CONTROL (1U << 0)
#define GPU_WORK_CONFIG  (1U << 2)
#define GPU_WORK_RESUME_REFRESH (1U << 3)
#define GPU_WORK_RESUME_CURSOR  (1U << 4)
/* Protected by gpu_poll_lock. A timeout does not return DMA ownership: the
 * host may still read the request or write the response. Keep the shared
 * command pages unavailable until every submitted descriptor is returned. */
/* Render batches own independent DMA and resource references until their
 * fenced response is returned. Resource destruction runs outside the IRQ
 * lock, because it can itself submit a control command. */
/* 2 preallocated 2 MiB slots (4 MiB) guarantee forward progress even under
 * fragmentation; slots 2..GPU_RENDER_JOBS-1 grow on demand without dma_free. */
#define GPU_RENDER_JOBS 8U
#define GPU_RENDER_PREALLOC 2U
struct gpu_render_job {
    dma_buffer_t *dma;
    struct drm_gem_object **objects;
    uint32_t count, response_offset, context, state; /* 0 free, 1 submitted, 2 done, 3 reserved, 4 quarantined */
    uint64_t fence;
    void (*notify)(void *, int);
    void *notify_data;
};
#define GPU_BATCH_COMMANDS 3U

extern uint64_t evdev_input_events;
extern uint64_t evdev_last_input_ns;
extern uint64_t xhci_irq_total;
extern uint64_t usb_mouse_reports_total;
static void gpu_drain_completions(void);

extern struct virtio_gpu_device virtio_gpu_gpu;
extern spinlock_t gpu_cursor_lock, gpu_cursor_shape_lock;
extern volatile bool gpu_pm_quiescing;
extern bool gpu_pm_suspended;
extern bool gpu_pm_command_gate_held;
extern uint32_t cursor_resource_id;
extern dma_buffer_t *cursor_shape_dma;
extern uint32_t fbcon_scanout_id;
extern spinlock_t gpu_poll_lock;
extern spinlock_t gpu_present_lock;
extern uint32_t gpu_scanout_busy;
extern wait_queue_t gpu_scanout_wait;
extern struct vgpu_scanout_head scanout_heads[VIRTIO_GPU_MAX_SCANOUTS];
extern struct virgl_scanout_ref *virgl_scanout_refs[VIRTIO_GPU_MAX_SCANOUTS];
extern const struct vgpu_scanout_ops scanout_ops;
void gpu_scanout_acquire(void);
extern wait_queue_t gpu_worker_wait;
extern bool gpu_worker_started;
extern uint32_t gpu_async_flip_state;
extern bool gpu_flip_worker_started;
extern wait_queue_t gpu_flip_wait;
extern uint64_t gpu_last_flip_event_ns;
extern uint32_t gpu_flip_owner_tid;
extern uint64_t gpu_last_flip_interval_ns;
extern bool gpu_irq_installed;
extern enum gpu_irq_mode gpu_irq_mode;
extern volatile uint32_t gpu_pending_work;
extern bool gpu_phase8_started, gpu_phase8_reported;
extern uint64_t gpu_phase8_started_ms;
extern struct gpu_render_job gpu_render_jobs[GPU_RENDER_JOBS];
extern uint32_t gpu_render_capacity;
extern uint32_t gpu_render_pending;
extern uint32_t gpu_render_reclaim_pending;
extern bool gpu_render_failed;
bool handle_render_completion(void *cookie, uint32_t used);
extern uint64_t gpu_sync_command_pending;
extern uint64_t gpu_batch_fences[GPU_BATCH_COMMANDS];
extern uint32_t gpu_batch_pending;
extern bool gpu_batch_waiter, gpu_batch_failed;
bool handle_batch_completion(void *cookie, uint32_t used);
extern uint32_t gpu_sync_command_used;
extern bool gpu_sync_command_waiter;
extern uint32_t gpu_command_owner;
extern wait_queue_t gpu_command_owner_wait;
extern wait_queue_t gpu_command_wait;
bool handle_sync_completion(void *cookie, uint32_t used);
bool gpu_control_ready(void);
void gpu_wait_for_control_progress(uint64_t start, const uint64_t *completed);
bool
gpu_command(const void *req, uint32_t req_len, void *resp, uint32_t resp_len, uint32_t *resp_type);
bool gpu_command_batch(const void *const *requests, const uint32_t *lengths,
                               uint32_t count);
int virtio_gpu_pm_probe(struct device *dev);
void read_config(void);
bool virtio_gpu_get_display_info(struct virtio_gpu_resp_display_info *out);
bool gpu_edid_valid(const uint8_t *e, uint32_t size);
bool gpu_refresh_displays(void);
bool virtio_gpu_setup_irq(void);
bool virtio_gpu_restore_msix_routes(void);
bool virtio_gpu_restart_after_reset(void);
bool create_2d_format(uint32_t id, uint32_t w, uint32_t h, uint32_t format);
bool create_2d(uint32_t id, uint32_t w, uint32_t h);
bool attach_backing(uint32_t id, uint64_t phys, uint32_t len);
bool unref_resource(uint32_t id);
bool transfer_2d(uint32_t id, uint32_t w, uint32_t h);
bool transfer_2d_rect(uint32_t id, uint32_t x, uint32_t y, uint32_t w,
                             uint32_t h, uint64_t off);
bool flush_rect(uint32_t id, uint32_t x, uint32_t y, uint32_t w,
                       uint32_t h);
bool flush_resource(uint32_t id, uint32_t w, uint32_t h);
bool set_scanout(uint32_t scanout, uint32_t id, uint32_t w, uint32_t h);
uint32_t scanout_resource_id(void);
void scanout_record_selection(uint32_t head, uint32_t id);
void draw_pattern(uint32_t frame);
extern dma_buffer_t *cursor_command_dma;
extern uint64_t cursor_phase7_started_ms;
int virtio_gpu_pm_suspend(struct device *dev);
int virtio_gpu_pm_resume(struct device *dev);
void gpu_handle_config_event(bool force_refresh);
void virtio_gpu_cursor_update(uint32_t crtc_id,
                                     struct drm_gem_object *gem,
                                     uint32_t width,
                                     uint32_t height,
                                     uint32_t pitch,
                                     int32_t x,
                                     int32_t y,
                                     int32_t hot_x,
                                     int32_t hot_y,
                                     uint32_t flags);
bool virtio_gpu_restore_console_scanout_locked(void);
int virtio_gpu_create_dumb(struct drm_device *dev, uint32_t width,
                                  uint32_t height, uint32_t bpp,
                                  struct drm_gem_object **out);
struct drm_framebuffer *virtio_gpu_active_fb(struct drm_device *dev,
                                                    uint32_t target,
                                                    uint32_t *head,
                                                    struct virtio_gpu_rect *view,
                                                    struct drm_framebuffer *snapshot);
void virtio_gpu_queue_flip(
    struct drm_file *file, struct vfs_node *node, uint32_t crtc, uint32_t fb, uint64_t user_data);
void virtio_gpu_complete_flip(uint32_t head);
bool virtio_gpu_present_virgl(uint32_t head, struct drm_framebuffer *fb,
                                     const struct virtio_gpu_rect *view,
                                     const struct virtio_gpu_rect *damage);
void virtio_gpu_flip_worker(void);
bool virtio_gpu_scanout_summary(uint32_t scanout, bool *enabled, char *modes, uint32_t capacity);
int virtio_gpu_render_wait(struct drm_gem_object **objects, uint32_t count,
                          uint32_t context);
void gpu_render_reclaim(void);
static inline bool gpu_gate_try_acquire(volatile uint32_t *gate) {
    uint32_t expected = 0;
    return __atomic_compare_exchange_n(gate, &expected, 1, false,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static inline void gpu_scanout_release(void) {
    __atomic_store_n(&gpu_scanout_busy, 0, __ATOMIC_RELEASE);
    wait_queue_wake_one(&gpu_scanout_wait);
}
static inline void gpu_stat_add(uint64_t *total, uint64_t *max, uint64_t ns) {
    __atomic_add_fetch(total, ns, __ATOMIC_RELAXED);
    if (max && ns > __atomic_load_n(max, __ATOMIC_RELAXED))
        __atomic_store_n(max, ns, __ATOMIC_RELAXED);
}
static inline void gpu_wake_worker_if_reclaim_pending(void) {
    if (__atomic_load_n(&gpu_render_reclaim_pending, __ATOMIC_ACQUIRE) &&
        gpu_worker_started)
        wait_queue_wake_one(&gpu_worker_wait);
}

static inline void gpu_pm_release_command_gate(void) {
    if (!gpu_pm_command_gate_held)
        return;
    gpu_pm_command_gate_held = false;
    __atomic_store_n(&gpu_command_owner, 0, __ATOMIC_RELEASE);
    wait_queue_wake_one(&gpu_command_owner_wait);
}
static inline void gpu_reap_control_locked(void) {
    void *cookie;
    uint32_t used;
    while (virtq_poll_complete(&virtio_gpu_gpu.controlq, &cookie, &used))
        if (!handle_render_completion(cookie, used) &&
            !handle_batch_completion(cookie, used) && !handle_sync_completion(cookie, used))
            virtio_gpu_gpu.stats.invalid_responses++;
}
static inline bool response_valid(uint32_t t) {
    return (t >= VIRTIO_GPU_RESP_OK_NODATA && t <= VIRTIO_GPU_RESP_OK_MAP_INFO) ||
           (t >= VIRTIO_GPU_RESP_ERR_UNSPEC && t <= VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER);
}
static inline void gpu_wait_for_control(uint64_t start) {
    gpu_wait_for_control_progress(start, NULL);
}
static inline void init_hdr(struct virtio_gpu_ctrl_hdr *h, uint32_t type) {
    memset(h, 0, sizeof(*h));
    h->type = type;
}
static inline bool nodata(const void *req, uint32_t len) {
    struct virtio_gpu_ctrl_hdr resp;
    uint32_t type = 0;
    return gpu_command(req, len, &resp, sizeof(resp), &type) && type == VIRTIO_GPU_RESP_OK_NODATA;
}

static inline void gpu_drain_completions(void) {
    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    gpu_reap_control_locked();
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
}

#endif
