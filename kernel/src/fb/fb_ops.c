#include "framebuffer.h"
#include "fb.h"
#include "terminal.h"
#include "vblank.h"
#include <ascension/fs/vfs.h>
#include <ascension/mm/vmm.h>
#include "../lib/string.h"
#include "../console/klog.h"

extern struct fb_info fb_global;
extern void virtio_gpu_console_commit(uint32_t x, uint32_t y, uint32_t w, uint32_t h);

/* Copy a byte range between a linear caller buffer and the ring-rotated
 * backbuffer.  /dev/fb0 offsets are display-relative, so translate each row
 * through the rotation instead of accessing the buffer linearly. */
static void fb_backbuffer_copy(uint8_t *linear, uint32_t offset, uint32_t size, bool from_backbuffer) {
    uint32_t pitch = fb_global.fix.line_length;
    uint8_t *bb = (uint8_t *)fb_global.backbuffer;
    if (!pitch)
        return;

    while (size) {
        uint32_t row = offset / pitch;
        uint32_t col = offset - row * pitch;
        uint32_t chunk = pitch - col;
        if (chunk > size)
            chunk = size;

        uint8_t *bb_row = bb + (uint64_t)fb_backbuffer_row(row) * pitch + col;
        if (from_backbuffer)
            memcpy(linear, bb_row, chunk);
        else
            memcpy(bb_row, linear, chunk);

        linear += chunk;
        offset += chunk;
        size -= chunk;
    }
}

uint32_t fb_dev_read(struct vfs_node *node, uint32_t offset, uint32_t size, uint8_t *buffer) {
    (void)node;
    if (!buffer || !size || offset >= fb_global.screen_size)
        return 0;

    if (offset + size > fb_global.screen_size)
        size = (uint32_t)(fb_global.screen_size - offset);

    bool from_backbuffer = fb_global.backbuffer_enabled && fb_global.backbuffer;
    void *src_base = from_backbuffer ? fb_global.backbuffer : fb_global.screen_base;
    if (!src_base)
        return 0;

    if (from_backbuffer)
        fb_backbuffer_copy(buffer, offset, size, true);
    else
        memcpy(buffer, (const uint8_t *)src_base + offset, size);
    return size;
}

uint32_t fb_dev_write(struct vfs_node *node, uint32_t offset, uint32_t size, uint8_t *buffer) {
    (void)node;
    if (!buffer || !size || offset >= fb_global.screen_size)
        return 0;

    if (offset + size > fb_global.screen_size)
        size = (uint32_t)(fb_global.screen_size - offset);

    bool to_backbuffer = fb_global.backbuffer_enabled && fb_global.backbuffer;
    void *target = to_backbuffer ? fb_global.backbuffer : fb_global.screen_base;
    if (!target)
        return 0;

    if (to_backbuffer) {
        fb_backbuffer_copy(buffer, offset, size, false);
    } else {
        uint8_t *dst = (uint8_t *)target + offset;
        const uint8_t *src = buffer;
        size_t count = size;

        while (count > 0 && (((uintptr_t)dst | (uintptr_t)src) & 7) != 0) {
            *dst++ = *src++;
            count--;
        }

        size_t qwords = count >> 3;
        uint64_t *d64 = (uint64_t *)dst;
        const uint64_t *s64 = (const uint64_t *)src;
        for (size_t q = 0; q < qwords; q++) {
            d64[q] = s64[q];
        }

        size_t rem = count & 7;
        if (rem) {
            uint8_t *drem = (uint8_t *)d64 + (qwords << 3);
            const uint8_t *srem = (const uint8_t *)s64 + (qwords << 3);
            for (size_t r = 0; r < rem; r++) {
                drem[r] = srem[r];
            }
        }
    }

    uint32_t pitch = fb_global.fix.line_length;
    if (pitch) {
        uint32_t start_y = offset / pitch;
        uint32_t end_y = (offset + size + pitch - 1) / pitch;
        if (start_y < fb_global.var.yres) {
            uint32_t h = (end_y > fb_global.var.yres ? fb_global.var.yres : end_y) - start_y;
            if (h > 0) {
                fb_mark_dirty(0, start_y, fb_global.var.xres, h);
                if (!to_backbuffer)
                    virtio_gpu_console_commit(0, start_y, fb_global.var.xres, h);
            }
        }
    }

    return size;
}

/* Physical base of the framebuffer aperture, or 0 when unknown. */
static uint64_t fb_mmap_phys_base(uint64_t *pml4) {
    uint64_t phys_base = fb_global.phys_base;
    if (!phys_base && fb_global.screen_base) {
        phys_base = vmm_virt_to_phys(pml4, (uint64_t)fb_global.screen_base);
        if (!phys_base && (uint64_t)fb_global.screen_base >= 0xFFFF800000000000ULL) {
            phys_base = (uint64_t)fb_global.screen_base - 0xFFFF800000000000ULL;
        }
    }
    return phys_base;
}

/* Demand fault callback for framebuffer VMAs: the physical page behind one
 * byte offset of the screen.  The fault path maps it with the WC flags below. */
static uint64_t fb_mmap_phys_fault(struct vfs_node *node, uint64_t file_offset) {
    (void)node;
    if (file_offset >= fb_global.screen_size)
        return 0;
    uint64_t *pml4 = vmm_get_active_pml4();
    if (!pml4)
        return 0;
    uint64_t phys_base = fb_mmap_phys_base(pml4);
    return phys_base ? phys_base + file_offset : 0;
}

/* Write-Combining (WC) page attributes for user MMIO (PAT entry 7:
 * PAT=1, PCD=1, PWT=1). */
#define FB_MMAP_PTE_FLAGS (PAGE_FLAG_PRESENT | PAGE_FLAG_RW | PAGE_FLAG_USER | \
                           PAGE_FLAG_PAT | PAGE_FLAG_PCD | PAGE_FLAG_PWT)

static const struct vfs_node_ops fb_mmap_node_ops = {
    .mmap_phys_fault = fb_mmap_phys_fault,
};

void fb_mmap_demand_register(struct vfs_node *node) {
    node->mmap_phys_pte_flags = FB_MMAP_PTE_FLAGS;
    node->ops = &fb_mmap_node_ops;
}

uint64_t fb_dev_mmap(struct vfs_node *node, uint64_t addr, uint64_t length,
                     uint64_t prot, uint64_t flags, uint64_t offset) {
    (void)node;
    (void)prot;
    (void)flags;

    if (offset >= fb_global.screen_size)
        return (uint64_t)-22; // -EINVAL

    if (offset + length > fb_global.screen_size)
        length = fb_global.screen_size - offset;

    uint64_t *user_pml4 = vmm_get_active_pml4();
    if (!user_pml4)
        return (uint64_t)-14; // -EFAULT

    if (!fb_mmap_phys_base(user_pml4))
        return (uint64_t)-14;

    /* No PTEs here: sys_mmap() registers the VMA, and the fault path maps
     * each window of the framebuffer on first touch via fb_mmap_phys_fault(). */
    return addr;
}

int fb_dev_ioctl(struct vfs_node *node, uint32_t cmd, uint64_t arg) {
    (void)node;

    switch (cmd) {
    case FBIOGET_VSCREENINFO: {
        if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(struct fb_var_screeninfo)))
            return -14; // -EFAULT
        memcpy((void *)arg, &fb_global.var, sizeof(struct fb_var_screeninfo));
        return 0;
    }
    case FBIOPUT_VSCREENINFO: {
        if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(struct fb_var_screeninfo)))
            return -14;
        struct fb_var_screeninfo *var = (struct fb_var_screeninfo *)arg;
        fb_global.var.xoffset = var->xoffset;
        fb_global.var.yoffset = var->yoffset;
        return 0;
    }
    case FBIOGET_FSCREENINFO: {
        if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(struct fb_fix_screeninfo)))
            return -14;
        memcpy((void *)arg, &fb_global.fix, sizeof(struct fb_fix_screeninfo));
        return 0;
    }
    case FBIOPAN_DISPLAY: {
        if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(struct fb_var_screeninfo)))
            return -14;
        struct fb_var_screeninfo *var = (struct fb_var_screeninfo *)arg;
        fb_global.var.xoffset = var->xoffset;
        fb_global.var.yoffset = var->yoffset;
        if (!fb_is_backbuffer_enabled())
            virtio_gpu_console_commit(0, 0, fb_global.var.xres, fb_global.var.yres);
        return 0;
    }
    case FBIOBLANK: {
        if (arg == FB_BLANK_UNBLANK) {
            fb_global.blanked = false;
            fb_swap_buffer_rect(0, 0, fb_global.var.xres, fb_global.var.yres);
        } else {
            fb_global.blanked = true;
            if (fb_global.screen_base) {
                memset(fb_global.screen_base, 0, fb_global.screen_size);
            }
        }
        return 0;
    }
    case FBIOGETCMAP:
    case FBIOPUTCMAP:
    case FBIO_CURSOR:
        return 0;

    case FBIO_WAITFORVSYNC: {
        /* Linux takes a user u32 frame count. Block until that many
         * boundaries have passed so fbdev clients pace to the refresh
         * rate instead of spinning. Previously this returned instantly,
         * which uncapped every client throttling on it. */
        uint32_t count = 1;
        if (arg) {
            if (!vmm_is_user_addr_range_valid(arg, sizeof(uint32_t)))
                return -14; // -EFAULT
            count = *(volatile uint32_t *)arg;
            if (count == 0)
                count = 1;
            if (count > 240)
                count = 240;
        }
        for (uint32_t i = 0; i < count; i++) {
            if (vblank_wait_next() != 0)
                return -4; // -EINTR
        }
        return 0;
    }

    case FBIODIRTYRECT: {
        if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(struct fb_copyarea)))
            return -14;
        struct fb_copyarea *area = (struct fb_copyarea *)arg;
        fb_mark_dirty(area->dx, area->dy, area->width, area->height);
        if (!fb_is_backbuffer_enabled())
            virtio_gpu_console_commit(area->dx, area->dy, area->width, area->height);
        return 0;
    }

    /* ── KD / VT Console Modes ───────────────────────────────────────────── */
    case KDSETMODE: {
        fb_set_kd_mode((int)arg);
        return 0;
    }
    case KDGETMODE: {
        if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(int)))
            return -14;
        *(int *)arg = fb_get_kd_mode();
        return 0;
    }
    case KDGKBMODE: {
        if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(int)))
            return -14;
        *(int *)arg = (fb_get_kd_mode() == KD_TEXT) ? 3 /* K_UNICODE */ : 0 /* K_RAW */;
        return 0;
    }
    case 0x4B33: { /* KDGKBTYPE -> KB_101 */
        if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(unsigned char)))
            return -14;
        *(unsigned char *)arg = 0x02;
        return 0;
    }
    case 0x4B64: { /* KDGKBLED -> 0 */
        if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(unsigned char)))
            return -14;
        *(unsigned char *)arg = 0;
        return 0;
    }
    case KDSKBMODE:
    case 0x4B47: /* KDSKBENT */
    case 0x4B49: /* KDSKBSENT */
    case 0x4B4B: /* KDSKBDIACR */
    case 0x4BFB: /* KDSKBDIACRUC */
        return 0;

    case VT_OPENQRY: {
        if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(int)))
            return -14;
        *(int *)arg = 1;
        return 0;
    }
    case VT_GETMODE:
    case VT_GETSTATE:
        /* The syscall fallback supplies the console query structures. */
        return -25;
    case VT_SETMODE:
    case VT_RELDISP:
    case VT_ACTIVATE:
    case VT_WAITACTIVE:
    case VT_DISALLOCATE:
        return 0;

    default:
        return -25; // -ENOTTY
    }
}

void fb_dev_open(struct vfs_node *node) {
    (void)node;
}

void fb_dev_close(struct vfs_node *node) {
    (void)node;
    if (fb_global.backbuffer_enabled && fb_global.is_dirty) {
        fb_swap_buffer();
    }
}

int fb_dev_poll(struct vfs_node *node, int events) {
    (void)node;
    return (events & (POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM));
}

struct fb_ops fb_default_ops = {
    .fb_open = (int (*)(struct fb_info *, int))fb_dev_open,
    .fb_release = (int (*)(struct fb_info *, int))fb_dev_close,
    .fb_read = (uint32_t (*)(struct fb_info *, uint32_t, uint32_t, uint8_t *))fb_dev_read,
    .fb_write = (uint32_t (*)(struct fb_info *, uint32_t, uint32_t, const uint8_t *))fb_dev_write,
    .fb_fillrect = (void (*)(struct fb_info *, const struct fb_fillrect *))fb_fill_rect,
    .fb_copyarea = (void (*)(struct fb_info *, const struct fb_copyarea *))fb_copyarea,
    .fb_imageblit = (void (*)(struct fb_info *, const struct fb_image *))fb_imageblit,
    .fb_ioctl = (int (*)(struct fb_info *, uint32_t, uint64_t))fb_dev_ioctl,
};
