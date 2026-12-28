/* Shared by virtio_gpu_virgl.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_GPU_VIRTIO_GPU_VIRTIO_GPU_VIRGL_INTERNAL_H
#define SRC_DRIVERS_GPU_VIRTIO_GPU_VIRTIO_GPU_VIRGL_INTERNAL_H

#include "virtio_gpu.h"
#include "drivers/gpu/drm/drm.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/vmm.h>
#include "lib/string.h"
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include "console/klog.h"
#include <linuxkpi/native_vfs.h>
#include <ascension/mm/devframe.h>
#include <ascension/mm/tlb_shootdown.h>
#include "apic/lapic_timer.h"
struct vg_caps { uint32_t id, version; uint64_t addr; uint32_t size, pad; };
struct vg_create {
    uint32_t target, format, bind, width, height, depth, array_size;
    uint32_t last_level, nr_samples, flags, bo_handle, res_handle, size, stride;
};
struct vg_transfer {
    uint32_t handle;
    struct virtio_gpu_box box;
    uint32_t level, offset, stride, layer_stride;
};
struct vg_exec {
    uint32_t flags, size;
    uint64_t command, handles;
    uint32_t count;
    int32_t fence_fd;
    uint32_t ring_idx, syncobj_stride, num_in, num_out;
    uint64_t in_syncobjs, out_syncobjs;
};
struct vg_ctx_init { uint32_t num_params, pad; uint64_t params; };
struct vg_blob {
    uint32_t blob_mem, blob_flags, bo_handle, res_handle;
    uint64_t size;
    uint32_t pad, cmd_size;
    uint64_t cmd, blob_id;
};
struct virgl_attachment { uint32_t context; struct virgl_attachment *next; };
struct virgl_resource {
    uint32_t id, width, height, depth, stride, target;
    uint32_t format, bind, array_size, last_level, nr_samples, flags;
    struct drm_gem_object *obj;
    struct virgl_attachment *attachments;
    struct virgl_resource *prev, *next;
    uint32_t blob_mem, blob_flags; /* 0 for 3D resources */
    uint64_t shm_offset;           /* HOST3D: offset in the shm window */
    bool mapped;                   /* HOST3D: shm range placed and tracked */
    bool tracked;
};
struct virgl_ctx_entry {
    uint32_t id;
    uint32_t context_init;
    struct virgl_ctx_entry *next;
};
#define VIRTIO_GPU_MAX_CAPSETS 8

struct caps_def { uint32_t version, size; };

extern int linuxkpi_virgl_fence_wait(int fd);
extern int linuxkpi_virgl_fence_export(void);
extern void *linuxkpi_virgl_fence_create(void);
extern void linuxkpi_virgl_fence_get(void *);
extern void linuxkpi_virgl_fence_put(void *);
extern void linuxkpi_virgl_fence_complete(void *, int);
extern int linuxkpi_virgl_fence_export_pending(void *);

extern struct caps_def virtio_gpu_virgl_caps[VIRTIO_GPU_MAX_CAPSETS];
extern bool virtio_gpu_virgl_enabled_impl;
extern uint32_t next_context, ioctl_owner;
extern spinlock_t virgl_track_lock;
extern struct virgl_ctx_entry *virgl_contexts_head;
extern struct virgl_resource *virgl_resources_head;
int virtio_gpu_virgl_command(const void *req, uint32_t len);
int virgl_attach_backing(uint32_t resource_id, struct drm_gem_object *obj);
void virtio_gpu_virgl_put(struct drm_gem_object *obj);
struct drm_gem_object *virtio_gpu_virgl_lookup(struct drm_file *file, uint32_t handle);
int virtio_gpu_virgl_context(struct drm_file *file);
int virtio_gpu_virgl_attach(struct drm_file *file, struct virgl_resource *res);
void free_resource(struct drm_device *dev, struct drm_gem_object *obj);
int blob_entries(struct drm_gem_object *obj, struct virtio_gpu_mem_entry **out,
                        uint32_t *count);
int virtio_gpu_blob_create(uint32_t ctx_id, uint32_t res_id, uint32_t blob_mem,
                           uint32_t blob_flags, uint64_t blob_id, uint64_t size,
                           const struct virtio_gpu_mem_entry *entries, uint32_t nr_entries);
int virtio_gpu_blob_unref(uint32_t res_id);
int virtio_gpu_blob_map(uint32_t res_id, uint64_t size, uint64_t *shm_offset, uint32_t *map_info);
int virtio_gpu_blob_unmap(uint32_t res_id, uint64_t size, uint64_t shm_offset);
void virtio_gpu_virgl_init(uint64_t features, uint32_t count);
int virtio_gpu_virgl_create(struct drm_file *file, struct vg_create *p);
int virtio_gpu_virgl_transfer(struct drm_file *file, struct vg_transfer *p, bool from);
int device_blob_map(struct drm_gem_object *obj, struct virgl_resource *res,
                           uint64_t *offset);
int blob_create(struct drm_file *file, struct vg_blob *p);
int virtio_gpu_virgl_exec(struct drm_file *file, struct vg_exec *p, uint32_t abi_size,
                bool in_fence_waited);
int context_init(struct drm_file *file, struct vg_ctx_init *p);

static inline bool user(uint64_t addr, size_t size) {
    return addr && size && vmm_is_user_addr_range_valid(addr, size);
}
static inline struct virtio_gpu_ctrl_hdr header(uint32_t type, uint32_t ctx) {
    return (struct virtio_gpu_ctrl_hdr){.type = type, .ctx_id = ctx};
}
static inline struct virgl_resource *resource(struct drm_gem_object *obj) {
    return obj ? obj->virgl_resource : NULL;
}

#endif
