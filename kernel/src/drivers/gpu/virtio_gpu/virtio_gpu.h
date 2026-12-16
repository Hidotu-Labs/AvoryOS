#ifndef DRIVERS_GPU_VIRTIO_GPU_H
#define DRIVERS_GPU_VIRTIO_GPU_H
#include "drivers/gpu/virtio_gpu/virtio_gpu_proto.h"
#include <ascension/drivers/virtio/virtio.h>
#include "drivers/virtio/virtio_pci.h"
#include <ascension/mm/dma_alloc.h>
#include <stdbool.h>
#include <stdint.h>
struct drm_file;
struct drm_gem_object;
struct vfs_node;
#define VIRTIO_GPU_MAX_MODES 32
struct virtio_gpu_mode {
    uint16_t width, height;
    uint16_t refresh;
    uint8_t preferred;
};
struct virtio_gpu_scanout_state {
    bool enabled, edid_valid;
    uint16_t mode_count;
    uint32_t edid_size;
    uint8_t edid[1024];
    struct virtio_gpu_mode modes[VIRTIO_GPU_MAX_MODES];
};

struct virtio_gpu_stats {
    uint64_t commands_submitted, commands_completed, commands_timed_out;
    uint64_t host_errors, invalid_responses;
    uint64_t present_batches, frames_presented, damage_pixels;
    uint64_t scanout_pixels, compared_pixels, unchanged_frames;
    uint64_t producer_sync_ns, snapshot_copy_ns, transport_wait_ns;
    uint64_t present_wait_ms, max_present_wait_ms, present_failures;
    uint64_t interrupt_mode, interrupts, msix_interrupts, intx_interrupts;
    uint64_t control_interrupts, cursor_interrupts, config_interrupts, watchdog_polls;
    uint64_t async_submitted, async_completed, async_dropped;
    uint64_t cursor_commands, cursor_completions, cursor_moves, cursor_updates;
    uint64_t cursor_hides, cursor_coalesced, cursor_failures, cursor_max_in_flight;
    uint64_t cursor_runtime_ms;
    uint64_t frames_in_flight, max_frames_in_flight;
    uint64_t config_events, display_refreshes, hotplug_events;
    uint64_t edid_reads, edid_failures, edid_modes;
    uint64_t pending_flip, async_flip_state;
    /* Per-stage cost of the virgl page-flip path (nanoseconds). */
    uint64_t virgl_presents, virgl_render_wait_ns, virgl_render_wait_max_ns;
    uint64_t virgl_selects, virgl_select_ns, virgl_select_max_ns;
    uint64_t virgl_flushes, virgl_flush_ns, virgl_flush_max_ns;
    uint64_t flip_events, flip_latency_ns, flip_latency_max_ns, flip_vblank_wait_ns;
    uint64_t flip_interval_ns, flip_interval_slow, flip_busy;
    uint64_t atomic_vblank_elapsed;
};

struct virtio_gpu_device {
    struct virtio_pci_device transport;
    struct virtqueue controlq, cursorq;
    volatile struct virtio_gpu_config *config;
    dma_buffer_t *command_dma;
    dma_buffer_t *present_dma;
    dma_buffer_t *scanout_dma;
    uint64_t negotiated_features, next_fence_id;
    uint32_t num_scanouts, num_capsets;
    uint32_t next_resource_id, scanout_resource_id, queued_scanout_resource_id, resources_live;
    uint32_t head_resource[VIRTIO_GPU_MAX_SCANOUTS], queued_head_resource[VIRTIO_GPU_MAX_SCANOUTS];
    uint32_t scanout_width, scanout_height;
    struct drm_file *pending_flip_file;
    struct vfs_node *pending_flip_node;
    uint64_t pending_flip_user_data;
    uint32_t pending_flip_crtc_id, flip_sequence;
    bool pending_flip;
    bool initialized, command_busy;
    bool owns_scanout;
    struct virtio_gpu_resp_display_info display_info;
    struct virtio_gpu_scanout_state scanouts[VIRTIO_GPU_MAX_SCANOUTS];
    struct virtio_gpu_stats stats;
};

bool virtio_gpu_init(void);
bool virtio_gpu_is_initialized(void);
const struct pci_device *virtio_gpu_pci_device(void);
int virtio_gpu_prepare_prime_fb(struct drm_gem_object *obj, uint32_t width,
                                uint32_t height, uint32_t pitch, uint32_t offset);
bool virtio_gpu_get_display_info(struct virtio_gpu_resp_display_info *out);
bool virtio_gpu_phase2_stress_test(uint32_t iterations);
bool virtio_gpu_phase3_init_scanout(void);
bool virtio_gpu_phase3_stress_test(uint32_t resource_cycles, uint32_t frames);
bool virtio_gpu_phase4_bind_drm(void);
bool virtio_gpu_phase4_stress_test(uint32_t resource_cycles, uint32_t damage_cycles);
/* Plymouth quit / last DRM close while kd==GRAPHICS leaves the stale black
 * splash resource scanned out, so the TTY login runs blind. Revert head 0
 * to VGA/fbcon; fb_set_kd_mode() redraws text afterwards. */
void virtio_gpu_restore_console_scanout(void);
/* Mirror a freshly swapped fbcon rect to the display while fbcon owns it. */
void virtio_gpu_console_commit(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
/* Lock-free/non-blocking direct scanout access for crash/hang diagnostics. */
bool virtio_gpu_direct_begin(unsigned int *w, unsigned int *h,
                             unsigned int *pitch, void **vaddr_out);
void virtio_gpu_direct_flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
bool virtio_gpu_phase6_start(void);
bool virtio_gpu_phase7_start(void);
bool virtio_gpu_phase8_start(void);
uint32_t virtio_gpu_scanout_count(void);
bool virtio_gpu_scanout_summary(uint32_t scanout, bool *enabled, char *modes, uint32_t capacity);
void virtio_gpu_get_stats(struct virtio_gpu_stats *out);
bool virtio_gpu_control(const void *, uint32_t, void *, uint32_t, uint32_t *);
bool virtio_gpu_render_submit(const void *, uint32_t, struct drm_gem_object **, uint32_t);
bool virtio_gpu_render_submit_notify(const void *, uint32_t, struct drm_gem_object **,
                                    uint32_t, void (*)(void *, int), void *);
bool virtio_gpu_render_submit_parts(const void *, uint32_t, const void *, uint32_t,
                                   struct drm_gem_object **, uint32_t,
                                   void (*)(void *, int), void *);
bool virtio_gpu_render_queued(void);
int virtio_gpu_render_wait(struct drm_gem_object **, uint32_t, uint32_t);
int virtio_gpu_render_wait_bo(struct drm_gem_object *, bool);
uint32_t virtio_gpu_resource_id(void);
int virtio_gpu_wait_idle(bool nowait);
void virtio_gpu_virgl_init(uint64_t features, uint32_t capsets);
int virtio_gpu_virgl_restore_after_reset(uint64_t features, uint32_t capsets);
bool virtio_gpu_virgl_enabled(void);
int virtio_gpu_virgl_ioctl(struct drm_file *, uint32_t request, uint64_t arg);
void virtio_gpu_virgl_close(struct drm_file *);
int virtio_gpu_virgl_readback(struct drm_gem_object *);
uint32_t virtio_gpu_virgl_resource_id(struct drm_gem_object *);
/* Per-ioctl timing table for /proc/virglstats; returns bytes written. */
int virtio_gpu_virgl_stats_format(char *buf, int cap);
/* Frame-stall reports for /proc/drmstalls; returns bytes written. */
int virtio_gpu_stall_format(char *buf, int cap);
/* Venus wire protocol (Phase 2). Not yet exported through DRM uapi. */
bool virtio_gpu_blob_supported(void);
uint64_t virtio_gpu_shm_size(void);
uint64_t virtio_gpu_shm_phys(void);
int virtio_gpu_venus_ctx_create(uint32_t ctx_id);
int virtio_gpu_venus_ctx_destroy(uint32_t ctx_id);
int virtio_gpu_blob_create(uint32_t ctx_id, uint32_t res_id, uint32_t blob_mem,
                           uint32_t blob_flags, uint64_t blob_id, uint64_t size,
                           const struct virtio_gpu_mem_entry *entries, uint32_t nr_entries);
int virtio_gpu_blob_unref(uint32_t res_id);
int virtio_gpu_blob_map(uint32_t res_id, uint64_t size, uint64_t *shm_offset, uint32_t *map_info);
int virtio_gpu_blob_unmap(uint32_t res_id, uint64_t size, uint64_t shm_offset);
bool virtio_gpu_venus_wire_selftest(void);
#endif
