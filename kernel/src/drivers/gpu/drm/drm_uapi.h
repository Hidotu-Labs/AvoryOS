/* DRM ioctl numbers and the structures user space passes with them. */
#ifndef DRM_UAPI_H
#define DRM_UAPI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DRM_MAJOR 226

/* i386 mmap2 has a 32-bit page offset, hence a 44-bit byte offset. */
#define DRM_GEM_MMAP_TAG (1ULL << 60)
#define DRM_GEM_MMAP_COMPAT_TAG (1ULL << 43)
uint64_t ascentdrm_gem_mmap_offset(uint64_t phys);

// KMS Object types
#define DRM_MODE_OBJECT_CRTC 0xcccccccc
#define DRM_MODE_OBJECT_PLANE 0xeeeeeeee
#define DRM_MODE_OBJECT_CONNECTOR 0x000000c0
#define DRM_MODE_OBJECT_ENCODER 0xeec0ffee
#define DRM_MODE_OBJECT_FB 0xfbfbfbfb

// Standard DRM IOCTLs (simplified)
#define DRM_IOCTL_VERSION 0xC0406400
#define DRM_IOCTL_GET_UNIQUE 0xC0106401
#define DRM_IOCTL_SET_VERSION 0xC0106407
#define DRM_IOCTL_GET_CAP 0xC010640C
/* Ascent private GEM stress-test ioctl; Linux 0x6401 is GET_UNIQUE. */
#define DRM_IOCTL_GEM_CREATE 0xC01064E0
#define DRM_IOCTL_GEM_FREE 0x40086402
#define DRM_IOCTL_GEM_MMAP 0xC0106403
#define DRM_IOCTL_GEM_CLOSE 0x40086409
#define DRM_IOCTL_WAIT_VBLANK 0xC018643A
#define DRM_IOCTL_CRTC_GET_SEQUENCE 0xC018643B
#define DRM_IOCTL_CRTC_QUEUE_SEQUENCE 0xC018643C

#define DRM_CRTC_SEQUENCE_RELATIVE 0x00000001
#define DRM_CRTC_SEQUENCE_NEXT_ON_MISS 0x00000002

#define DRM_IOCTL_SET_MASTER 0x0000641E
#define DRM_IOCTL_DROP_MASTER 0x0000641F

#define DRM_IOCTL_MODE_GETRESOURCES 0xC04064A0
#define DRM_IOCTL_MODE_GETCRTC 0xC06864A1
#define DRM_IOCTL_MODE_SETCRTC 0xC06864A2
#define DRM_IOCTL_MODE_GETCONNECTOR 0xC05064A7
#define DRM_IOCTL_MODE_GETENCODER 0xC01464A6
#define DRM_IOCTL_MODE_CURSOR 0xC01C64A3
#define DRM_IOCTL_MODE_GETGAMMA 0xC02064A4
#define DRM_IOCTL_MODE_SETGAMMA 0xC02064A5
#define DRM_IOCTL_MODE_CURSOR2 0xC02464BB
#define DRM_IOCTL_MODE_ADDFB 0xC01C64AE
#define DRM_IOCTL_MODE_RMFB 0xC00464AF
#define DRM_IOCTL_MODE_CLOSEFB 0xC00864D0
#define DRM_IOCTL_MODE_PAGE_FLIP 0xC01864B0
#define DRM_IOCTL_MODE_CREATE_DUMB 0xC02064B2
#define DRM_IOCTL_MODE_MAP_DUMB 0xC01064B3
#define DRM_IOCTL_MODE_DESTROY_DUMB 0xC00464B4
#define DRM_IOCTL_SET_CLIENT_CAP 0x4010640D
#define DRM_IOCTL_MODE_GETPROPERTY 0xC04064AA
#define DRM_IOCTL_MODE_GETPLANERESOURCES 0xC01064B5
#define DRM_IOCTL_MODE_OBJ_GETPROPERTIES 0xC02064B9
#define DRM_IOCTL_MODE_OBJ_SETPROPERTY 0xC01864BA
#define DRM_IOCTL_MODE_ATOMIC 0xC03864BC
#define DRM_IOCTL_MODE_CREATEPROPBLOB 0xC01064BD
#define DRM_IOCTL_MODE_DESTROYPROPBLOB 0xC00464BE
#define DRM_IOCTL_MODE_ADDFB2 0xC06864B8
#define DRM_IOCTL_MODE_CREATE_LEASE 0xC01864C6
#define DRM_IOCTL_MODE_LIST_LESSEES 0xC01064C7
#define DRM_IOCTL_MODE_SETPROPERTY 0xC01064AB
#define DRM_IOCTL_MODE_DIRTYFB 0xC01864B1
#define DRM_IOCTL_MODE_DIRTYFB_LEGACY 0x401064B1

#define DRM_CLIENT_CAP_STEREO_3D 1
#define DRM_CLIENT_CAP_UNIVERSAL_PLANES 2
#define DRM_CLIENT_CAP_ATOMIC 3
#define DRM_CLIENT_CAP_ASPECT_RATIO 4
#define DRM_CLIENT_CAP_WRITEBACK_CONNECTORS 5
#define DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT 6

#define DRM_FILE_CAP_STEREO_3D (1U << DRM_CLIENT_CAP_STEREO_3D)
#define DRM_FILE_CAP_UNIVERSAL_PLANES (1U << DRM_CLIENT_CAP_UNIVERSAL_PLANES)
#define DRM_FILE_CAP_ATOMIC (1U << DRM_CLIENT_CAP_ATOMIC)
#define DRM_FILE_CAP_ASPECT_RATIO (1U << DRM_CLIENT_CAP_ASPECT_RATIO)
#define DRM_FILE_CAP_WRITEBACK_CONNECTORS                                      \
  (1U << DRM_CLIENT_CAP_WRITEBACK_CONNECTORS)
#define DRM_FILE_CAP_CURSOR_PLANE_HOTSPOT                                      \
  (1U << DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT)

#define DRM_CAP_DUMB_BUFFER 1
#define DRM_CAP_VBLANK_HIGH_CRTC 2
#define DRM_CAP_DUMB_PREFER_SHADOW 4
#define DRM_CAP_PRIME 5
#define DRM_CAP_TIMESTAMP_MONOTONIC 6
#define DRM_CAP_ASYNC_PAGE_FLIP 7
#define DRM_CAP_CURSOR_WIDTH 8
#define DRM_CAP_CURSOR_HEIGHT 9
#define DRM_CAP_ATOMIC 0x0A
#define DRM_CAP_ADDFB2_MODIFIERS 0x10

/* Atomic commit flags */
#define DRM_MODE_ATOMIC_TEST_ONLY 0x0100
#define DRM_MODE_ATOMIC_NONBLOCK 0x0200
#define DRM_MODE_ATOMIC_ALLOW_MODESET 0x0400
#define DRM_MODE_PAGE_FLIP_ASYNC 0x02

struct drm_mode_card_res {
  uint64_t fb_id_ptr;
  uint64_t crtc_id_ptr;
  uint64_t connector_id_ptr;
  uint64_t encoder_id_ptr;
  uint32_t count_fbs;
  uint32_t count_crtcs;
  uint32_t count_connectors;
  uint32_t count_encoders;
  uint32_t min_width, max_width;
  uint32_t min_height, max_height;
};

struct drm_mode_modeinfo {
  uint32_t clock;
  uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
  uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
  uint32_t vrefresh;
  uint32_t flags;
  uint32_t type;
  char name[32];
};

struct drm_mode_get_crtc {
  uint64_t set_connectors_ptr;
  uint32_t count_connectors;
  uint32_t crtc_id;
  uint32_t fb_id;
  uint32_t x, y;
  uint32_t gamma_size;
  uint32_t mode_valid;
  struct drm_mode_modeinfo mode;
};

struct drm_mode_crtc {
  uint64_t set_connectors_ptr;
  uint32_t count_connectors;
  uint32_t crtc_id;
  uint32_t fb_id;
  uint32_t x, y;
  uint32_t gamma_size;
  uint32_t mode_valid;
  struct drm_mode_modeinfo mode;
};

_Static_assert(sizeof(struct drm_mode_crtc) == 104, "drm_mode_crtc ABI size");
_Static_assert(offsetof(struct drm_mode_crtc, mode) == 36, "drm_mode_crtc ABI mode offset");

struct drm_mode_fb_cmd {
  uint32_t fb_id;
  uint32_t width;
  uint32_t height;
  uint32_t pitch;
  uint32_t bpp;
  uint32_t depth;
  uint32_t handle;
};

struct drm_mode_closefb {
  uint32_t fb_id;
  uint32_t pad;
};
_Static_assert(sizeof(struct drm_mode_closefb) == 8,
               "drm_mode_closefb ABI size");

struct drm_mode_crtc_page_flip {
  uint32_t crtc_id;
  uint32_t fb_id;
  uint32_t flags;
  uint32_t reserved;
  uint64_t user_data;
};

struct drm_clip_rect { uint16_t x1, y1, x2, y2; };
struct drm_mode_fb_dirty_cmd {
  uint32_t fb_id, flags, color, num_clips;
  uint64_t clips_ptr;
};

#define DRM_MODE_PAGE_FLIP_EVENT 0x01
#define DRM_VBLANK_ABSOLUTE 0x0U
#define DRM_VBLANK_RELATIVE 0x1U
#define DRM_VBLANK_NEXTONMISS 0x08000000U
#define DRM_VBLANK_EVENT 0x04000000U

struct drm_wait_vblank_request {
  uint32_t type;
  uint32_t sequence;
  unsigned long signal;
};

struct drm_wait_vblank_reply {
  uint32_t type;
  uint32_t sequence;
  long tval_sec;
  long tval_usec;
};

union drm_wait_vblank {
  struct drm_wait_vblank_request request;
  struct drm_wait_vblank_reply reply;
};

/* DRM_IOCTL_CRTC_GET_SEQUENCE: current vblank count + the monotonic
 * timestamp of that vblank for a CRTC. Xorg's modesetting driver queries
 * this at startup for Present timing. `active` mirrors whether the CRTC
 * currently scans out (has an fb bound). */
struct drm_crtc_get_sequence {
  uint32_t crtc_id;
  uint32_t active;
  uint64_t sequence;
  uint64_t sequence_ns;
};

_Static_assert(sizeof(struct drm_crtc_get_sequence) == 24,
               "drm_crtc_get_sequence ABI size");
_Static_assert(offsetof(struct drm_crtc_get_sequence, sequence) == 8,
               "drm_crtc_get_sequence ABI sequence offset");

/* DRM_IOCTL_CRTC_QUEUE_SEQUENCE: arm a vblank event for a target sequence.
 * Unlike WAIT_VBLANK this never sleeps in Linux either — it just arms the
 * event and rewrites `sequence` with the queued target. */
struct drm_crtc_queue_sequence {
  uint32_t crtc_id;
  uint32_t flags; /* DRM_CRTC_SEQUENCE_* */
  uint64_t sequence; /* in: target (or offset), out: queued target */
  uint64_t user_data;
};

_Static_assert(sizeof(struct drm_crtc_queue_sequence) == 24,
               "drm_crtc_queue_sequence ABI size");

#define DRM_MODE_CURSOR_BO 0x01
#define DRM_MODE_CURSOR_MOVE 0x02

struct drm_mode_cursor {
  uint32_t flags;
  uint32_t crtc_id;
  int32_t x;
  int32_t y;
  uint32_t width;
  uint32_t height;
  uint32_t handle;
};

struct drm_mode_cursor2 {
  uint32_t flags;
  uint32_t crtc_id;
  int32_t x;
  int32_t y;
  uint32_t width;
  uint32_t height;
  uint32_t handle;
  int32_t hot_x;
  int32_t hot_y;
};

struct drm_event {
  uint32_t type;
  uint32_t length;
};

#define DRM_EVENT_VBLANK 0x01
#define DRM_EVENT_FLIP_COMPLETE 0x02

struct drm_event_vblank {
  struct drm_event base;
  uint64_t user_data;
  uint32_t tv_sec;
  uint32_t tv_usec;
  uint32_t sequence;
  uint32_t crtc_id;
};

struct drm_mode_get_connector {
  uint64_t encoders_ptr;
  uint64_t modes_ptr;
  uint64_t props_ptr;
  uint64_t prop_values_ptr;
  uint32_t count_modes;
  uint32_t count_props;
  uint32_t count_encoders;
  uint32_t encoder_id;
  uint32_t connector_id;
  uint32_t connector_type;
  uint32_t connector_type_id;
  uint32_t connection;
  uint32_t mm_width, mm_height;
  uint32_t subpixel;
  uint32_t pad;
};

struct drm_mode_get_encoder {
  uint32_t encoder_id;
  uint32_t encoder_type;
  uint32_t crtc_id;
  uint32_t possible_crtcs;
  uint32_t possible_clones;
};

struct drm_mode_create_dumb {
  uint32_t height;
  uint32_t width;
  uint32_t bpp;
  uint32_t flags;
  uint32_t handle;
  uint32_t pitch;
  uint64_t size;
};

struct drm_mode_map_dumb {
  uint32_t handle;
  uint32_t pad;
  uint64_t offset;
};

struct drm_version {
  int version_major;
  int version_minor;
  int version_patchlevel;
  size_t name_len;
  char *name;
  size_t date_len;
  char *date;
  size_t desc_len;
  char *desc;
};

struct drm_unique {
  size_t unique_len;
  char *unique;
};

struct drm_set_version {
  int drm_di_major;
  int drm_di_minor;
  int drm_dd_major;
  int drm_dd_minor;
};

struct drm_get_cap {
  uint64_t capability;
  uint64_t value;
};

struct drm_set_client_cap {
  uint64_t capability;
  uint64_t value;
};

struct drm_gem_create {
  uint64_t size;
  uint32_t handle;
  uint32_t pad;
};

struct drm_gem_free {
  uint32_t handle;
  uint32_t pad;
};

struct drm_gem_mmap {
  uint32_t handle;
  uint32_t pad;
  uint64_t offset;
  uint64_t addr;
};

#endif
