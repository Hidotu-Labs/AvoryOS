/* Shared by drm.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_GPU_DRM_DRM_INTERNAL_H
#define SRC_DRIVERS_GPU_DRM_DRM_INTERNAL_H

#include "drm.h"
#include <linuxkpi/native_prime.h>
#include "drivers/gpu/virtio_gpu/virtio_gpu.h"
#include "../../../apic/lapic_timer.h"
#include "../../../console/klog.h"
#include <ascension/cpu/tsc.h>
#include "../../../fb/framebuffer.h"
#include "../../../fb/vblank.h"
#include <ascension/fs/ramfs.h>
#include "../../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include "arch/uaccess.h"
#include <linuxkpi/native_vfs.h>
#include <linuxkpi/native_sysfs.h>

struct drm_mode_list_lessees_uapi {
  uint32_t count_lessees;
  uint32_t pad;
  uint64_t lessees_ptr;
};

typedef void (*drm_set_fb_fn_t)(uint32_t crtc_id, struct drm_framebuffer *fb);

/* ── External symbols ────────────────────────────────────────────────────── */
extern struct drm_gem_object *ascentdrm_gem_object_create(struct drm_device *dev,
                                                    size_t size);
extern struct drm_gem_object *ascentdrm_gem_object_create_sg(struct drm_device *dev,
                                                       size_t size);
extern void ascentdrm_gem_object_free(struct drm_device *dev,
                                struct drm_gem_object *obj);
extern struct drm_gem_object *ascentdrm_gem_find_by_handle(struct drm_device *dev,
                                                     uint32_t handle);
extern void ascentdrm_kms_init(struct drm_device *dev);
extern struct drm_framebuffer *ascentdrm_framebuffer_create_for_file(
    struct drm_file *file, struct drm_device *dev,
    struct drm_mode_fb_cmd *cmd);
extern void ascentdrm_framebuffer_free(struct drm_device *dev,
                                 struct drm_framebuffer *fb);
extern void epoll_notify_event(struct vfs_node *node, uint32_t events);

/* drm_prop.c */
extern int ascentdrm_ioctl_obj_getprops(struct drm_device *dev, uint64_t arg);
extern int ascentdrm_ioctl_getproperty(struct drm_device *dev, uint64_t arg);
extern int ascentdrm_ioctl_obj_setproperty(struct drm_device *dev, uint64_t arg);
extern int ascentdrm_ioctl_atomic(struct vfs_node *node, struct drm_file *file,
                            struct drm_device *dev, uint64_t arg);
extern struct drm_prop_blob *ascentdrm_blob_create(struct drm_device *dev,
                                             const void *data, uint32_t length);
extern struct drm_prop_blob *ascentdrm_blob_find(struct drm_device *dev, uint32_t id);
extern void ascentdrm_blob_destroy(struct drm_device *dev, uint32_t id);

/* drm_file.c */
extern struct drm_file *ascentdrm_file_alloc(struct drm_device *dev);
extern void ascentdrm_file_free(struct drm_file *file);
extern uint32_t ascentdrm_file_gem_register(struct drm_file *file,
                                      struct drm_gem_object *obj);
extern struct drm_gem_object *ascentdrm_file_gem_lookup(struct drm_file *file,
                                                  uint32_t handle);
extern struct drm_gem_object *ascentdrm_file_gem_lookup_get(struct drm_file *file,
                                                  uint32_t handle);
extern void ascentdrm_file_gem_release(struct drm_file *file, uint32_t handle);
extern void ascentdrm_file_send_event(struct drm_file *file,
                                struct drm_event_vblank *ev,
                                struct vfs_node *node);

/* drm_fb.c */
extern int ascentdrm_ioctl_addfb2(struct drm_file *file, struct drm_device *dev,
                            uint64_t arg);
/* virtio-gpu: deliver flip events no scanout commit completed. */
extern void virtio_gpu_flush_flips(void) __attribute__((weak));

uint64_t ascentdrm_gem_mmap_offset(uint64_t phys);
void ascentdrm_crtc_set_mode(struct drm_crtc *crtc,
                            const struct drm_mode_modeinfo *mode);
extern struct drm_device global_ascentdrm_dev;
extern struct drm_stats drm_perf_stats;
void drm_console_takeover(void);
extern drm_commit_damage_fn_t g_ascent_drm_commit_damage_fn;
extern drm_pageflip_fn_t g_ascent_drm_pageflip_fn;
extern drm_async_flip_fn_t drm_async_flip;
extern drm_cursor_fn_t g_ascent_drm_cursor_fn;
extern drm_create_dumb_fn_t g_ascent_drm_create_dumb_fn;
extern drm_set_fb_fn_t g_ascent_drm_set_fb_fn;
extern drm_get_modes_fn_t g_ascent_drm_get_modes_fn;
struct drm_mode_object *drm_drm_mode_object_find(struct drm_device *dev,
                                                    uint32_t id);
void drm_drm_open(struct vfs_node *node);
void drm_close(struct vfs_node *node);
bool drm_cursor_damage_rect(const struct drm_plane *cursor,
                                   struct drm_clip_rect *clip);
void drm_damage_add(struct drm_framebuffer *fb,
                           const struct drm_clip_rect *clip);
uint64_t drm_blit_damage(uint8_t *dst, uint32_t dst_pitch,
                                const uint8_t *src, uint32_t src_pitch,
                                uint32_t width, uint32_t height, uint32_t cpp,
                                const struct drm_clip_rect *clips,
                                uint32_t num_clips);
void drm_commit_damage(struct drm_device *dev,
                              const struct drm_clip_rect *clips,
                              uint32_t num_clips, uint32_t target_fb_id);
void drm_sync_cursor_backend(struct drm_device *dev, uint32_t flags,
                                    uint32_t target_crtc);
int ascentdrm_ioctl_legacy_cursor(struct drm_file *file, struct drm_device *dev,
                             const struct drm_mode_cursor2 *cur);
void drm_commit_flipped_crtc(struct drm_device *dev, uint32_t crtc_id);
int drm_dirtyfb(struct drm_device *dev,
                       const struct drm_mode_fb_dirty_cmd *dirty);
int drm_ioctl_version(uint64_t arg, bool compat_version);
int drm_ioctl_get_unique(uint64_t arg, bool compat_unique);
int drm_ioctl_get_cap(uint64_t arg);
int drm_ioctl_set_client_cap(struct drm_file *file, uint64_t arg);
int drm_ioctl_mode_create_dumb(struct drm_file *file, struct drm_device *dev, uint64_t arg);
int drm_ioctl_mode_getresources(struct drm_device *dev, uint64_t arg);
int drm_ioctl_mode_getplaneresources(struct drm_device *dev, uint64_t arg);
int drm_ioctl_mode_getplane(struct drm_device *dev, uint64_t arg);
int drm_ioctl_mode_getcrtc(struct drm_device *dev, uint64_t arg);
int drm_ioctl_mode_getconnector(struct drm_device *dev, uint64_t arg);
int drm_drm_ioctl(struct vfs_node *node, uint32_t request, uint64_t arg);

/* ── Helper: get drm_file from node->device ──────────────────────────────── */
/*
 * The VFS node's device pointer is set to drm_file* on open (per-client node).
 * For the template node (before first open), device points to drm_device.
 * We distinguish by checking whether the pointer is the global device.
 */
static inline struct drm_file *node_to_file(struct vfs_node *node) {
  return (struct drm_file *)node->device;
}

static inline void drm_commit_heads(struct drm_device *dev,const struct drm_clip_rect *clips,uint32_t count){uint32_t ids[16],n=0;spinlock_acquire(&dev->lock);struct drm_mode_object *o;list_for_each_entry(o,&dev->kms_objects,list)if(o->type==DRM_MODE_OBJECT_CRTC&&((struct drm_crtc*)o)->fb&&n<16)ids[n++]=o->id;spinlock_release(&dev->lock);for(uint32_t i=0;i<n;i++)drm_commit_damage(dev,clips,count,ids[i]);}

#endif
