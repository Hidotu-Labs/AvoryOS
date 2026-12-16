/*
 * drm_fb.c — Full ADDFB2 implementation with multi-planar formats + modifiers
 *
 * Supports:
 *   - Single-plane packed formats (XRGB8888, ARGB8888, RGB565, etc.)
 *   - Multi-planar YUV formats (NV12, YUV420, etc.) — up to 3 planes
 *   - Format modifiers (LINEAR, INVALID/opaque)
 *   - Per-plane GEM handles, pitches, offsets
 *
 * The resulting drm_framebuffer_full is registered as a KMS object and
 * can be used with both legacy SETCRTC and atomic commits.
 */

#include "drm.h"
#include "drivers/gpu/virtio_gpu/virtio_gpu.h"
#include "../../../console/klog.h"
#include <ascension/mm/heap.h>
#include "../../../lib/string.h"

extern struct drm_gem_object *ascentdrm_file_gem_lookup(struct drm_file *file,
                                                  uint32_t handle);
extern struct drm_gem_object *ascentdrm_file_gem_lookup_get(struct drm_file *file,
                                                  uint32_t handle);
extern void ascentdrm_mode_object_init(struct drm_device *dev,
                                 struct drm_mode_object *obj, uint32_t type);

/* ── Format descriptor table ─────────────────────────────────────────────── */

struct drm_format_info {
    uint32_t format;        /* fourcc */
    uint8_t  num_planes;
    uint8_t  cpp[4];        /* bytes per pixel per plane (0 = sub-sampled) */
    uint8_t  hsub;          /* horizontal chroma subsampling */
    uint8_t  vsub;          /* vertical chroma subsampling */
    const char *name;
};

static const struct drm_format_info drm_formats[] = {
    /* Packed RGB */
    { 0x34325258, 1, {4,0,0,0}, 1, 1, "XRGB8888" },
    { 0x34325241, 1, {4,0,0,0}, 1, 1, "ARGB8888" },
    { 0x34324258, 1, {4,0,0,0}, 1, 1, "XBGR8888" },
    { 0x34324241, 1, {4,0,0,0}, 1, 1, "ABGR8888" },
    { 0x36314752, 1, {3,0,0,0}, 1, 1, "RGB888"   },
    { 0x36314742, 1, {3,0,0,0}, 1, 1, "BGR888"   },
    { 0x36314752, 1, {3,0,0,0}, 1, 1, "RGB888"   },
    { 0x36315652, 1, {2,0,0,0}, 1, 1, "RGB565"   },
    { 0x36314742, 1, {2,0,0,0}, 1, 1, "BGR565"   },
    /* Packed YUV */
    { 0x56595559, 1, {2,0,0,0}, 2, 1, "YUYV"     },
    { 0x59565955, 1, {2,0,0,0}, 2, 1, "UYVY"     },
    /* Semi-planar YUV (NV12 / NV21) */
    { 0x3231564e, 2, {1,2,0,0}, 2, 2, "NV12"     },
    { 0x3132564e, 2, {1,2,0,0}, 2, 2, "NV21"     },
    /* Planar YUV (YUV420 / YVU420) */
    { 0x32315559, 3, {1,1,1,0}, 2, 2, "YUV420"   },
    { 0x32315659, 3, {1,1,1,0}, 2, 2, "YVU420"   },
};

#define NUM_FORMATS (sizeof(drm_formats) / sizeof(drm_formats[0]))

static const struct drm_format_info *drm_format_lookup(uint32_t fourcc) {
    for (size_t i = 0; i < NUM_FORMATS; i++) {
        if (drm_formats[i].format == fourcc)
            return &drm_formats[i];
    }
    return NULL;
}

/* ── Validation ──────────────────────────────────────────────────────────── */

static int drm_fb_validate(struct drm_file *file,
                           struct drm_mode_fb_cmd2 *cmd,
                           const struct drm_format_info *info) {
    if (cmd->width == 0 || cmd->height == 0) {
        kprintf("%s", ("[DRM] ADDFB2: zero dimensions\n"));
        return -1;
    }
    if (cmd->width > 4096 || cmd->height > 4096) {
        kprintf("%s", ("[DRM] ADDFB2: dimensions exceed 4096\n"));
        return -1;
    }

    for (int p = 0; p < info->num_planes; p++) {
        if (cmd->handles[p] == 0) {
            kprintf("%s", ("[DRM] ADDFB2: missing handle for plane "));
            kprintf("%llu", (unsigned long long)(p));
            kprintf("%s", ("\n"));
            return -1;
        }
        if (cmd->pitches[p] == 0) {
            kprintf("%s", ("[DRM] ADDFB2: zero pitch for plane "));
            kprintf("%llu", (unsigned long long)(p));
            kprintf("%s", ("\n"));
            return -1;
        }
        /* Verify the gem handle exists */
        if (!ascentdrm_file_gem_lookup(file, cmd->handles[p])) {
            kprintf("%s", ("[DRM] ADDFB2: invalid gem handle for plane "));
            kprintf("%llu", (unsigned long long)(p));
            kprintf("%s", ("\n"));
            return -1;
        }
    }

    /* Scanout reads linear bytes; silently treating a tiled AMD modifier as
     * linear would corrupt offloaded frames. */
    if ((cmd->flags & 2) && cmd->modifier[0] != DRM_FORMAT_MOD_LINEAR)
        return -1;

    /* Modifier sanity: we support LINEAR and INVALID (opaque/driver-specific) */
    for (int p = 0; p < info->num_planes; p++) {
        uint64_t mod = cmd->modifier[p];
        if (mod != DRM_FORMAT_MOD_LINEAR && mod != DRM_FORMAT_MOD_INVALID) {
            kprintf("%s", ("[DRM] ADDFB2: unsupported modifier "));
            kprintf("0x%08X", (unsigned)((uint32_t)(mod >> 32)));
            kprintf("0x%08X", (unsigned)((uint32_t)mod));
            kprintf("%s", (" (treating as LINEAR)\n"));
            /* Non-fatal: fall back to linear */
        }
    }

    return 0;
}

/* ── Public API ──────────────────────────────────────────────────────────── */

/*
 * drm_framebuffer_create_full — full ADDFB2 path.
 *
 * Allocates a drm_framebuffer_full, validates all planes, registers it as
 * a KMS object, and returns a pointer to the embedded drm_framebuffer for
 * use by the rest of the KMS stack.
 */
struct drm_framebuffer *ascentdrm_framebuffer_create_full(struct drm_file *file,
                                                    struct drm_device *dev,
                                                    struct drm_mode_fb_cmd2 *cmd) {
    const struct drm_format_info *info = drm_format_lookup(cmd->pixel_format);
    if (!info) {
        kprintf("%s", ("[DRM] ADDFB2: unknown pixel format "));
        kprintf("0x%08X", (unsigned)(cmd->pixel_format));
        kprintf("%s", ("\n"));
        return NULL;
    }

    if (drm_fb_validate(file, cmd, info) != 0)
        return NULL;

    struct drm_gem_object *prime = ascentdrm_file_gem_lookup_get(file, cmd->handles[0]);
    if (!prime)
        return NULL;
    int prime_ret = 0;
    if (prime->prime_buffer && virtio_gpu_is_initialized()) {
        /* The VirtIO X8 scanout ignores byte 3, so imported ARGB8888 has
         * the same B,G,R byte layout as XRGB8888 and is safe to copy. */
        if (info->num_planes != 1 ||
            (cmd->pixel_format != 0x34325258 &&
             cmd->pixel_format != 0x34325241))
            prime_ret = -22;
        else {
            prime_ret = ascentdrm_gem_begin_cpu(prime);
            if (!prime_ret) {
                prime_ret = virtio_gpu_prepare_prime_fb(prime, cmd->width, cmd->height,
                                                    cmd->pitches[0], cmd->offsets[0]);
                ascentdrm_gem_end_cpu(prime);
            }
        }
    }
    if (ascentdrm_gem_put_last(prime))
        ascentdrm_gem_object_free(dev, prime);
    if (prime_ret)
        return NULL;

    struct drm_framebuffer_full *fb = kmalloc(sizeof(struct drm_framebuffer_full));
    if (!fb) return NULL;
    memset(fb, 0, sizeof(struct drm_framebuffer_full));

    fb->base_fb.width = cmd->width;
    fb->base_fb.height = cmd->height;
    fb->base_fb.owner_file = file;
    fb->base_fb.is_full = 1;
    fb->base_fb.pixel_format = cmd->pixel_format;
    fb->width        = cmd->width;
    fb->height       = cmd->height;
    fb->pixel_format = cmd->pixel_format;
    fb->modifier     = cmd->modifier[0]; /* primary plane modifier */
    fb->flags        = cmd->flags;

    /* Legacy compat: derive bpp from format info */
    fb->base_fb.bpp = info->cpp[0] * 8;
    fb->base_fb.pitch = cmd->pitches[0];
    fb->base_fb.backing_offset = cmd->offsets[0];
    fb->bpp   = fb->base_fb.bpp;
    fb->pitch = fb->base_fb.pitch;

    for (int p = 0; p < info->num_planes; p++) {
        fb->gem_obj[p] = ascentdrm_file_gem_lookup_get(file, cmd->handles[p]);
        fb->pitches[p] = cmd->pitches[p];
        fb->offsets[p] = cmd->offsets[p];
    }

    fb->base_fb.gem_obj = fb->gem_obj[0];

    ascentdrm_mode_object_init(dev, &fb->base_fb.base, DRM_MODE_OBJECT_FB);

    if (KLOG_RATELIMITED("DRM ADDFB2")) {
        kprintf("%s", ("[DRM] ADDFB2: created fb id="));
        kprintf("%llu", (unsigned long long)(fb->base_fb.base.id));
        kprintf("%s", (" fmt="));
        kprintf("%s", (info->name));
        kprintf("%s", (" "));
        kprintf("%llu", (unsigned long long)(cmd->width));
        kprintf("%s", ("x"));
        kprintf("%llu", (unsigned long long)(cmd->height));
        kprintf("%s", (" planes="));
        kprintf("%llu", (unsigned long long)(info->num_planes));
        kprintf("%s", (" mod="));
        kprintf("0x%08X", (unsigned)((uint32_t)cmd->modifier[0]));
        kprintf("%s", ("\n"));
    }

    /* Return as drm_framebuffer* — the base is the first member */
    return &fb->base_fb;
}

/*
 * drm_framebuffer_free_full — release a full framebuffer.
 */
void ascentdrm_framebuffer_free_full(struct drm_device *dev,
                               struct drm_framebuffer *fb_base) {
    struct drm_framebuffer_full *fb = (struct drm_framebuffer_full *)fb_base;

    ascentdrm_framebuffer_unlink(dev, fb_base);

    for (int p = 0; p < DRM_MAX_FB_PLANES; p++) {
        struct drm_gem_object *gem = fb->gem_obj[p];
        fb->gem_obj[p] = NULL;
        if (!gem) continue;
        /* One put per plane reference taken at create time. put_last is
         * true exactly once system-wide, so concurrent frees cannot both
         * reach pmm_free_blocks. */
        if (ascentdrm_gem_put_last(gem))
            ascentdrm_gem_object_free(dev, gem);
    }
    kfree(fb);
}

/*
 * drm_ioctl_addfb2 — handle DRM_IOCTL_MODE_ADDFB2.
 *
 * Supports both single-plane (legacy compat) and multi-planar paths.
 * Also handles the DRM_MODE_FB_MODIFIERS flag.
 */
int ascentdrm_ioctl_addfb2(struct drm_file *file, struct drm_device *dev, uint64_t arg) {
    struct drm_mode_fb_cmd2 *cmd = (struct drm_mode_fb_cmd2 *)arg;

#if KLOG_VERBOSE
    kprintf("%s", ("[DRM] ADDFB2 in width="));
    kprintf("%llu", (unsigned long long)(cmd->width));
    kprintf("%s", (" height="));
    kprintf("%llu", (unsigned long long)(cmd->height));
    kprintf("%s", (" fmt="));
    kprintf("0x%08X", (unsigned)(cmd->pixel_format));
    kprintf("%s", (" flags="));
    kprintf("0x%08X", (unsigned)(cmd->flags));
    kprintf("%s", (" h0="));
    kprintf("%llu", (unsigned long long)(cmd->handles[0]));
    kprintf("%s", (" pitch0="));
    kprintf("%llu", (unsigned long long)(cmd->pitches[0]));
    kprintf("%s", (" off0="));
    kprintf("%llu", (unsigned long long)(cmd->offsets[0]));
    kprintf("%s", (" mod0="));
    kprintf("0x%016llX", (unsigned long long)(cmd->modifier[0]));
    kprintf("%s", ("\n"));
#endif

    struct drm_framebuffer *fb = ascentdrm_framebuffer_create_full(file, dev, cmd);
    if (!fb) {
        kprintf("%s", ("[DRM] ADDFB2 failed\n"));
        return -22; /* EINVAL */
    }

    cmd->fb_id = fb->base.id;
#if KLOG_VERBOSE
    kprintf("%s", ("[DRM] ADDFB2 out fb_id="));
    kprintf("%llu", (unsigned long long)(cmd->fb_id));
    kprintf("%s", ("\n"));
#endif
    return 0;
}
