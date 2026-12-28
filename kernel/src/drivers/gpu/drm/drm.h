#ifndef DRM_H
#define DRM_H

#include <ascension/fs/vfs.h>
#include "../../../lib/list.h"
#include "../../../lib/string.h"
#include "../../../lock/spinlock.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef DRM_DEBUG_LOGGING
#define DRM_DEBUG_LOGGING 0
#endif

#include "drm_uapi.h"
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>

/* Per-object property value slot — declared early, used by drm_mode_object */
struct drm_prop_value {
  uint32_t prop_id;
  uint64_t value;
};

#define DRM_MAX_OBJ_PROPS 16

struct drm_stats {
  uint64_t commits;
  uint64_t full_commits;
  uint64_t damage_commits;
  uint64_t direct_scanout_commits;
  uint64_t empty_commits;
  uint64_t copy_batches;
  uint64_t bytes_copied;
  uint64_t copy_cycles;
  uint64_t max_copy_cycles;
  /* Damage-shape accounting: how many clip rectangles a frame reported, and
   * how many bytes the old bounding-box upload would have copied for them.
   * bbox_bytes / bytes_copied is the precision the clip list bought. */
  uint64_t damage_clips;
  uint64_t bbox_bytes;
};

struct drm_device {
  const char *name;
  uint32_t minor;
  spinlock_t lock;
  struct list_head gem_objects;
  struct list_head kms_objects;
  struct list_head event_queue; /* legacy global queue (kept for compat) */
  struct list_head blob_objects;
  struct list_head file_list; /* all open drm_file instances */
  wait_queue_t event_wq;
  uint32_t next_gem_handle;
  uint32_t next_kms_id;
  uint32_t next_blob_id;
  uint32_t next_prime_id;
  uint32_t client_caps; /* global caps (legacy path) */

  /* Damage from the latest atomic request, consumed by drm.c immediately. */
  uint8_t pending_damage_valid;
  struct drm_clip_rect pending_damage;
};

struct drm_mode_object {
  uint32_t id;
  uint32_t type;
  struct list_head list;
  /* Property values attached to this object */
  struct drm_prop_value props[DRM_MAX_OBJ_PROPS];
  uint32_t prop_count;
};

struct drm_plane {
  struct drm_mode_object base;
  uint32_t possible_crtcs;
  uint32_t formats[8];
  int format_count;
  struct drm_framebuffer *fb;
  uint32_t src_x;
  uint32_t src_y;
  uint32_t src_w;
  uint32_t src_h;
  int32_t crtc_x;
  int32_t crtc_y;
  uint32_t crtc_w;
  uint32_t crtc_h;
  int32_t hotspot_x;
  int32_t hotspot_y;
};

struct drm_crtc {
  struct drm_mode_object base;
  uint32_t scanout_id;
  struct drm_plane *primary;
  struct drm_plane *cursor;
  struct drm_framebuffer *fb;
  struct drm_mode_modeinfo mode;
  uint32_t x, y;
  bool mode_set;
  bool mode_valid;
  /* Legacy cursor state belongs to this CRTC and owns its GEM reference. */
  struct drm_framebuffer *legacy_cursor_fb;
};

/* Caller holds the device lock; NULL clears the configured mode. */
void ascentdrm_crtc_set_mode(struct drm_crtc *crtc,
                            const struct drm_mode_modeinfo *mode);

/* Upper bound on the DIRTYFB clip rectangles retained per framebuffer.
 * Xorg's damage region is a short list of disjoint rectangles; keeping them
 * separate lets the software blit skip the gaps between them.  The cap
 * matches the blit's per-scanline span capacity; past it the closest pair of
 * clips is merged instead of collapsing the whole list, so a fragmented
 * region degrades gradually rather than into one huge box. */
#define DRM_MAX_DAMAGE_CLIPS 64

struct drm_file;

struct drm_framebuffer {
  struct drm_mode_object base;
  struct drm_file *owner_file;
  uint8_t closed;
  uint8_t destroying;
  uint8_t is_full;
  uint32_t width, height;
  uint32_t pitch, bpp;
  uint32_t pixel_format; /* DRM_FORMAT_* fourcc; important for cursor alpha */
  struct drm_gem_object *gem_obj;

  /* Byte offset of plane zero within the source GEM. Host scanout backing
   * is owned by the backend, so this belongs to the framebuffer layout. */
  uint32_t backing_offset;

  /* Legacy DIRTYFB damage retained until this buffer is next scanned out.
   * A new framebuffer is always uploaded in full once; afterwards a producer
   * which supplies DIRTYFB can avoid a redundant full upload on PAGE_FLIP.
   * The clips stay distinct so the blit copies only what was damaged. */
  uint8_t scanout_valid;
  uint8_t pending_damage_valid;
  uint8_t pending_damage_count;
  struct drm_clip_rect pending_damage[DRM_MAX_DAMAGE_CLIPS];
};

struct drm_encoder {
  struct drm_mode_object base;
  uint32_t scanout_id;
  uint32_t possible_crtcs;
  uint32_t encoder_type;
};

struct drm_connector {
  struct drm_mode_object base;
  uint32_t connector_type;
  uint32_t connection_status;
  uint32_t scanout_id;
  struct drm_encoder *encoder;
};

struct drm_pending_event {
  struct drm_event_vblank event;
  struct list_head list;
  bool reserved; /* one of drm_file.event_reserve[], never kfree()d */
};

/* Per-file event slots used when kmalloc() fails. A dropped flip-complete
 * event leaves a compositor waiting for "frame done" forever: KWin stops
 * presenting while the rest of the system runs (seen as a GPU hang under
 * memory pressure). A client that stops reading may still exhaust these. */
#define DRM_EVENT_RESERVE 16

/* ── Property system ─────────────────────────────────────────────────────── */

#define DRM_PROP_TYPE_RANGE (1U << 1)
#define DRM_PROP_FLAG_IMMUTABLE (1U << 2)
#define DRM_PROP_TYPE_ENUM (1U << 3)
#define DRM_PROP_TYPE_BLOB (1U << 4)
#define DRM_PROP_TYPE_BITMASK (1U << 5)
#define DRM_PROP_TYPE_OBJECT (1U << 6)
#define DRM_PROP_TYPE_SIGNED_RANGE (2U << 6)
#define DRM_PROP_EXTENDED_TYPE_MASK 0x0000ffc0U
#define DRM_PROP_FLAG_ATOMIC 0x80000000U

/* Well-known property IDs (fixed, so userland can hardcode them) */
#define DRM_PROP_ID_CRTC_ID 1
#define DRM_PROP_ID_FB_ID 2
#define DRM_PROP_ID_SRC_X 3
#define DRM_PROP_ID_SRC_Y 4
#define DRM_PROP_ID_SRC_W 5
#define DRM_PROP_ID_SRC_H 6
#define DRM_PROP_ID_CRTC_X 7
#define DRM_PROP_ID_CRTC_Y 8
#define DRM_PROP_ID_CRTC_W 9
#define DRM_PROP_ID_CRTC_H 10
#define DRM_PROP_ID_ACTIVE 11
#define DRM_PROP_ID_MODE_ID 12
#define DRM_PROP_ID_DPMS 13
#define DRM_PROP_ID_CONNECTOR_ID 14
#define DRM_PROP_ID_TYPE 15
#define DRM_PROP_ID_HOTSPOT_X 16
#define DRM_PROP_ID_HOTSPOT_Y 17
#define DRM_PROP_ID_FB_DAMAGE_CLIPS 18
#define DRM_PROP_ID_MAX 19

#define DRM_PLANE_TYPE_OVERLAY 0
#define DRM_PLANE_TYPE_PRIMARY 1
#define DRM_PLANE_TYPE_CURSOR 2

struct drm_property_def {
  uint32_t id;
  uint32_t flags;
  char name[32];
  uint64_t min_val;
  uint64_t max_val;
};

/* ── Blob objects ────────────────────────────────────────────────────────── */
struct drm_prop_blob {
  uint32_t id;
  uint32_t length;
  void *data;
  struct list_head list;
};

/* Payload used by the standard FB_DAMAGE_CLIPS blob property. */
struct drm_mode_rect {
  int32_t x1;
  int32_t y1;
  int32_t x2;
  int32_t y2;
};

/* ── Atomic ioctl structs ────────────────────────────────────────────────── */
struct drm_mode_atomic {
  uint32_t flags;
  uint32_t count_objs;
  uint64_t objs_ptr;        /* uint32_t[] of object IDs */
  uint64_t count_props_ptr; /* uint32_t[] of prop counts per object */
  uint64_t props_ptr;       /* uint32_t[] of prop IDs (flattened) */
  uint64_t prop_values_ptr; /* uint64_t[] of prop values (flattened) */
  uint64_t reserved;
  uint64_t user_data;
};

struct drm_mode_obj_get_properties {
  uint64_t props_ptr;
  uint64_t prop_values_ptr;
  uint32_t count_props;
  uint32_t obj_id;
  uint32_t obj_type;
  uint32_t pad;
};

struct drm_mode_create_blob {
  uint64_t data;
  uint32_t length;
  uint32_t blob_id;
};

struct drm_mode_destroy_blob {
  uint32_t blob_id;
};

struct drm_mode_fb_cmd2 {
  uint32_t fb_id;
  uint32_t width, height;
  uint32_t pixel_format;
  uint32_t flags;
  uint32_t handles[4];
  uint32_t pitches[4];
  uint32_t offsets[4];
  uint64_t modifier[4];
};

/* ── GEM PRIME / DMA-buf ─────────────────────────────────────────────────── */
#define DRM_IOCTL_PRIME_HANDLE_TO_FD 0xC00C642D
#define DRM_IOCTL_PRIME_FD_TO_HANDLE 0xC00C642E

struct drm_prime_handle {
  uint32_t handle;
  uint32_t flags;
  int32_t fd;
};
_Static_assert(sizeof(struct drm_prime_handle) == 12, "drm_prime_handle ABI size");

/* ── Per-file (per-client) DRM state ─────────────────────────────────────── */
/* Virgl desktops retain hundreds of textures and transient render buffers. */
#define DRM_MAX_HANDLES_PER_FILE 65536
#define DRM_HANDLE_CHUNK_SHIFT 8
#define DRM_HANDLE_CHUNK_SIZE (1U << DRM_HANDLE_CHUNK_SHIFT)
#define DRM_HANDLE_CHUNKS (DRM_MAX_HANDLES_PER_FILE / DRM_HANDLE_CHUNK_SIZE)

/*
 * drm_file — allocated once per open() of /dev/dri/card0.
 * Tracks per-client GEM handle namespace, event queue, and caps.
 */
struct drm_file {
  struct drm_device *dev;

  /* Per-client GEM handle table: maps local handle → global gem object.
   * Two-level and populated on demand: a flat 64K-entry array made every
   * open() of a DRM node a 129-page physically contiguous allocation, which
   * fails under fragmentation (ENOMEM on renderD129 → Mesa llvmpipe). Read
   * slots with ascentdrm_file_handle_peek() under file->lock. */
  struct drm_gem_object **handle_chunks[DRM_HANDLE_CHUNKS];
  uint32_t next_handle; /* next local handle to assign (1-based) */
  uint32_t handle_high_water; /* one past the highest populated slot */

  /*
   * Legacy hardware FB gem object (handle 0xF0B0).
   * Stored separately; normal GEM registration reserves this handle.
   * drm_file_gem_lookup falls back to this when handle == 0xF0B0.
   */
  struct drm_gem_object *hw_fb_gem;

  /* Per-client event queue (so two clients don't steal each other's events) */
  struct list_head event_queue;
  wait_queue_t event_wq;
  struct drm_pending_event event_reserve[DRM_EVENT_RESERVE];
  uint32_t event_reserve_used; /* bitmask, under lock */

  /* Per-client capabilities */
  uint32_t client_caps; /* DRM_FILE_CAP_* */
  uint32_t is_master;

  /* Optional per-open state owned by the hardware driver. */
  void *driver_private;
  uint32_t virgl_context;
  /* CONTEXT_INIT capset for this file; 0 until initialized. Only VENUS
   * selects a non-legacy host context. */
  uint32_t virgl_capset;
  bool is_render;

  spinlock_t lock;
  struct list_head list; /* linked into drm_device.file_list */
};

/* Release a dequeued event: reserve slots go back to the file (caller holds
 * file->lock), heap events are returned in *to_free for kfree() after it. */
static inline void ascentdrm_event_release_locked(struct drm_file *file,
                                                  struct drm_pending_event *e,
                                                  struct drm_pending_event **to_free) {
  *to_free = NULL;
  if (e->reserved) {
    uint32_t slot = (uint32_t)(e - file->event_reserve);
    if (slot < DRM_EVENT_RESERVE)
      file->event_reserve_used &= ~(1u << slot);
  } else {
    *to_free = e;
  }
}

/* Caller holds file->lock. Returns NULL for out-of-range or unpopulated. */
static inline struct drm_gem_object *
ascentdrm_file_handle_peek(const struct drm_file *file, uint32_t handle) {
  if (handle >= DRM_MAX_HANDLES_PER_FILE)
    return NULL;
  struct drm_gem_object **chunk =
      file->handle_chunks[handle >> DRM_HANDLE_CHUNK_SHIFT];
  return chunk ? chunk[handle & (DRM_HANDLE_CHUNK_SIZE - 1)] : NULL;
}

/* ── Full ADDFB2 framebuffer (multi-planar + modifiers) ──────────────────── */
#define DRM_FORMAT_MOD_INVALID (~0ULL)
#define DRM_FORMAT_MOD_LINEAR 0ULL

#define DRM_MAX_FB_PLANES 4

struct drm_framebuffer_full {
  struct drm_framebuffer base_fb;
  uint32_t width, height;
  uint32_t pixel_format; /* fourcc */
  uint64_t modifier;
  uint32_t flags;
  /* per-plane */
  struct drm_gem_object *gem_obj[DRM_MAX_FB_PLANES];
  uint32_t pitches[DRM_MAX_FB_PLANES];
  uint32_t offsets[DRM_MAX_FB_PLANES];
  /* legacy compat fields */
  uint32_t pitch, bpp;
};

void ascentdrm_init(void);
vfs_node_t *ascentdrm_create_client_node(void);
bool ascentdrm_is_card_node(vfs_node_t *node);
void ascentdrm_register_vfs(void);
void ascentdrm_register_render_vfs(void);
int ascentdrm_get_card_minor(void);
bool ascentdrm_is_card_registered(void);
void ascentdrm_stats_snapshot(struct drm_stats *out);

void ascentdrm_obj_add_prop(struct drm_mode_object *obj, uint32_t prop_id,
                      uint64_t default_val);
int ascentdrm_obj_set_prop(struct drm_mode_object *obj, uint32_t prop_id,
                     uint64_t value);
int ascentdrm_obj_get_prop(struct drm_mode_object *obj, uint32_t prop_id,
                     uint64_t *out);

enum drm_gem_cache_mode {
  DRM_GEM_CACHE_WB = 0,
  DRM_GEM_CACHE_WC,
};

// GEM internals
// refcount is accessed only with __atomic builtins (see drm_gem_get/put):
// plain int ++/-- from two threads probing the same dumb buffer (Xorg
// startup does CREATE_DUMB/ADDFB/CLOSE from several paths at once) let both
// sides observe 1, both call pmm_free_blocks on the same phys range, and the
// buddy allocator reports "double free of linked block".
struct drm_gem_object {
  struct drm_device *dev;
  uint32_t handle;
  size_t size;
  uint64_t phys_addr;
  void *virt_addr;
  uint64_t *sg_pages;
  enum drm_gem_cache_mode cache_mode;
  struct list_head list;
  struct list_head file_list;
  int refcount;
  /* Native virtio render slot mask, protected by gpu_poll_lock. Shares the
   * refcount cache line and fills its former alignment padding. */
  uint32_t virgl_pending_jobs;
  uint64_t (*get_page_phys)(struct drm_gem_object *obj, uint32_t page);
  void (*free)(struct drm_device *dev, struct drm_gem_object *obj);
  void *driver_private;
  void *virgl_resource; /* native virgl host resource metadata */
  void *prime_buffer; /* referenced Linux dma_buf for a foreign GEM import */
  void *prime_mapping; /* pinned attachment + CPU mapping */
  void *prime_reservation; /* shared implicit fences for native exports */
  /* Device range with no struct pages (host shm window). phys_addr is the
   * base; export uses the range instead of PMM pages. */
  bool device_range;
  /* Host-only device memory (a blob without USE_MAPPABLE): exported as an
   * opaque dma-buf with no CPU or DMA access, importable only as this object. */
  bool device_opaque;
  /* Runs before a dma-buf export so lazily placed device memory exists. */
  int (*prepare_export)(struct drm_gem_object *obj);
};

typedef void (*drm_commit_damage_fn_t)(struct drm_device *dev,
                                      const struct drm_clip_rect *clips,
                                      uint32_t num_clips,
                                      uint32_t target_fb_id);
typedef void (*drm_pageflip_fn_t)(struct drm_file *file, struct vfs_node *node,
                                  uint32_t crtc_id, uint32_t fb_id,
                                  uint64_t user_data);
typedef int (*drm_async_flip_fn_t)(struct drm_file *file, struct vfs_node *node,
                                  uint32_t crtc_id, struct drm_framebuffer *fb,
                                  uint64_t user_data, bool event, bool async_flip);
void ascentdrm_register_async_flip(drm_async_flip_fn_t submit);
void ascentdrm_console_takeover(void);
typedef int (*drm_create_dumb_fn_t)(struct drm_device *dev, uint32_t width,
                                   uint32_t height, uint32_t bpp,
                                   struct drm_gem_object **obj_out);
typedef void (*drm_cursor_fn_t)(uint32_t crtc_id,
                                struct drm_gem_object *gem,
                                uint32_t width, uint32_t height, uint32_t pitch,
                                int32_t x, int32_t y,
                                int32_t hot_x, int32_t hot_y,
                                uint32_t flags);
typedef void (*drm_get_modes_fn_t)(uint32_t connector_id,
                                  struct drm_mode_modeinfo *modes,
                                  uint32_t *count);
uint32_t ascentdrm_connector_scanout_id(uint32_t connector_id);
uint32_t ascentdrm_crtc_scanout_id(uint32_t crtc_id);
void ascentdrm_ensure_outputs(struct drm_device *dev, uint32_t count);
void ascentdrm_update_output_state(struct drm_device *dev, uint32_t scanout, bool connected);
void ascentdrm_register_cursor_backend(drm_cursor_fn_t cursor);
void ascentdrm_cursor_reset(struct drm_device *dev);
int ascentdrm_ioctl_legacy_cursor(struct drm_file *file, struct drm_device *dev,
                                  const struct drm_mode_cursor2 *cur);
void ascentdrm_register_scanout_backend(drm_create_dumb_fn_t create_dumb,
                                  drm_commit_damage_fn_t commit_damage,
                                  drm_get_modes_fn_t get_modes,
                                  drm_pageflip_fn_t pageflip);
struct drm_gem_object *ascentdrm_gem_object_create(struct drm_device *dev, size_t size);
/* Lock-free leak gauges, readable from the hang report: native GEM objects
 * (and their bytes) and virgl host resources currently alive. A count that
 * only grows across reports means a reference is never dropped and the host
 * keeps the texture, which slows virgl down the longer a game runs. */
extern uint64_t ascentdrm_live_gem_objects;
extern uint64_t ascentdrm_live_gem_bytes;
extern uint64_t ascentdrm_live_virgl_resources;
struct drm_gem_object *ascentdrm_gem_object_create_sg(struct drm_device *dev, size_t size);
void ascentdrm_gem_object_free(struct drm_device *dev, struct drm_gem_object *obj);
void ascentdrm_gem_release_storage(struct drm_gem_object *obj);
int ascentdrm_prime_export(struct drm_gem_object *obj, unsigned int flags);
int ascentdrm_prime_import(struct drm_file *file, int fd, uint32_t *handle);
int ascentdrm_gem_begin_cpu(struct drm_gem_object *obj);
void ascentdrm_gem_end_cpu(struct drm_gem_object *obj);
struct drm_gem_object *ascentdrm_gem_find_by_handle_get(struct drm_device *dev, uint32_t handle);
/* Keep the two-argument constructor for in-kernel callers and selftests.
 * The ioctl path uses the file-aware variant to track framebuffer ownership. */
struct drm_framebuffer *ascentdrm_framebuffer_create(
    struct drm_device *dev, struct drm_mode_fb_cmd *cmd);
struct drm_framebuffer *ascentdrm_framebuffer_create_for_file(
    struct drm_file *file, struct drm_device *dev,
    struct drm_mode_fb_cmd *cmd);
void ascentdrm_framebuffer_unlink(struct drm_device *dev,
                                  struct drm_framebuffer *fb);
void ascentdrm_framebuffer_reap_closed(struct drm_device *dev);
void ascentdrm_framebuffer_close_file(struct drm_device *dev,
                                      struct drm_file *file);
void ascentdrm_framebuffer_drop_closed_scanout(struct drm_device *dev);
/* Atomic lifetime helpers (implemented in drm_gem.c). get() adds one
 * reference; put() drops one and returns true exactly once, when the last
 * reference went away and the caller must free the object. */
static inline void ascentdrm_gem_get(struct drm_gem_object *obj) {
  __atomic_fetch_add(&obj->refcount, 1, __ATOMIC_RELAXED);
}
static inline bool ascentdrm_gem_put_last(struct drm_gem_object *obj) {
  return __atomic_fetch_sub(&obj->refcount, 1, __ATOMIC_ACQ_REL) == 1;
}
void ascentdrm_file_send_event(struct drm_file *file, struct drm_event_vblank *ev,
                         struct vfs_node *node);
uint32_t ascentdrm_file_gem_register(struct drm_file *file, struct drm_gem_object *obj);
struct drm_gem_object *ascentdrm_file_gem_lookup(struct drm_file *file, uint32_t handle);
struct drm_gem_object *ascentdrm_file_gem_lookup_get(struct drm_file *file, uint32_t handle);
void ascentdrm_file_gem_release(struct drm_file *file, uint32_t handle);
extern struct drm_device global_ascentdrm_dev;

#endif
