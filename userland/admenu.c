// SPDX-License-Identifier: GPL-3.0-or-later
// ADmenu: framebuffer boot/session selector for AvoryOS (SDDM, sDesktop, Xorg, Console)

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

/* ── Linux UAPI Framebuffer & Input ABI (self-contained for musl/glibc) ─── */

#define FBIOGET_VSCREENINFO 0x4600
#define FBIOGET_FSCREENINFO 0x4602
#define FBIOPAN_DISPLAY     0x4606
#define FBIODIRTYRECT       0x4620
#define KDSETMODE           0x4B3A
#define KD_TEXT             0x00
#define KD_GRAPHICS         0x01

struct fb_bitfield_uapi {
    uint32_t offset;
    uint32_t length;
    uint32_t msb_right;
};

struct fb_var_screeninfo_uapi {
    uint32_t xres;
    uint32_t yres;
    uint32_t xres_virtual;
    uint32_t yres_virtual;
    uint32_t xoffset;
    uint32_t yoffset;
    uint32_t bits_per_pixel;
    uint32_t grayscale;
    struct fb_bitfield_uapi red;
    struct fb_bitfield_uapi green;
    struct fb_bitfield_uapi blue;
    struct fb_bitfield_uapi transp;
    uint32_t nonstd;
    uint32_t activate;
    uint32_t height;
    uint32_t width;
    uint32_t accel_flags;
    uint32_t pixclock;
    uint32_t left_margin;
    uint32_t right_margin;
    uint32_t upper_margin;
    uint32_t lower_margin;
    uint32_t hsync_len;
    uint32_t vsync_len;
    uint32_t sync;
    uint32_t vmode;
    uint32_t rotate;
    uint32_t colorspace;
    uint32_t reserved[4];
};

struct fb_fix_screeninfo_uapi {
    char id[16];
    unsigned long smem_start;
    uint32_t smem_len;
    uint32_t type;
    uint32_t type_aux;
    uint32_t visual;
    uint16_t xpanstep;
    uint16_t ypanstep;
    uint16_t ywrapstep;
    uint32_t line_length;
    unsigned long mmio_start;
    uint32_t mmio_len;
    uint32_t accel;
    uint16_t capabilities;
    uint16_t reserved[2];
};

struct fb_copyarea_uapi {
    uint32_t dx;
    uint32_t dy;
    uint32_t width;
    uint32_t height;
    uint32_t sx;
    uint32_t sy;
};

_Static_assert(offsetof(struct fb_fix_screeninfo_uapi, line_length) == 0x30,
               "fb_fix_screeninfo.line_length must be at offset 0x30");
_Static_assert(offsetof(struct fb_var_screeninfo_uapi, red) == 0x20,
               "fb_var_screeninfo.red must be at offset 0x20");

struct input_event_uapi {
    uint64_t tv_sec;
    uint64_t tv_usec;
    uint16_t type;
    uint16_t code;
    int32_t value;
};

_Static_assert(sizeof(struct input_event_uapi) == 24,
               "x86_64 input_event must be 24 bytes");

#define EV_SYN       0x00
#define EV_KEY       0x01
#define KEY_ESC      1
#define KEY_1        2
#define KEY_9        10
#define KEY_TAB      15
#define KEY_Q        16
#define KEY_W        17
#define KEY_ENTER    28
#define KEY_A        30
#define KEY_S        31
#define KEY_J        36
#define KEY_K        37
#define KEY_SPACE    57
#define KEY_KPENTER  96
#define KEY_HOME     102
#define KEY_UP       103
#define KEY_PAGEUP   104
#define KEY_END      107
#define KEY_DOWN     108
#define KEY_PAGEDOWN 109
#define KEY_MAX_CNT  0x300

#define EVIOCGBIT(ev, len) (0x80004520U | (((uint32_t)(len) & 0x3FFFU) << 16) | ((uint32_t)(ev) & 0xFFU))

/* ── Classic 8x8 ASCII Bitmap Font (LSB = leftmost pixel) ─────────────────── */

static const uint8_t font8x8_ascii[96][8] = {
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, /* 0x20 ' ' */
    {0x18, 0x3C, 0x3C, 0x18, 0x18, 0x00, 0x18, 0x00}, /* 0x21 '!' */
    {0x36, 0x36, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00}, /* 0x22 '"' */
    {0x36, 0x36, 0x7F, 0x36, 0x7F, 0x36, 0x36, 0x00}, /* 0x23 '#' */
    {0x0C, 0x3E, 0x03, 0x1E, 0x30, 0x1F, 0x0C, 0x00}, /* 0x24 '$' */
    {0x00, 0x63, 0x33, 0x18, 0x0C, 0x66, 0x63, 0x00}, /* 0x25 '%' */
    {0x1C, 0x36, 0x1C, 0x6E, 0x3B, 0x33, 0x6E, 0x00}, /* 0x26 '&' */
    {0x06, 0x06, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00}, /* 0x27 '\'' */
    {0x18, 0x0C, 0x06, 0x06, 0x06, 0x0C, 0x18, 0x00}, /* 0x28 '(' */
    {0x06, 0x0C, 0x18, 0x18, 0x18, 0x0C, 0x06, 0x00}, /* 0x29 ')' */
    {0x00, 0x66, 0x3C, 0xFF, 0x3C, 0x66, 0x00, 0x00}, /* 0x2A '*' */
    {0x00, 0x0C, 0x0C, 0x3F, 0x0C, 0x0C, 0x00, 0x00}, /* 0x2B '+' */
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C, 0x06}, /* 0x2C ',' */
    {0x00, 0x00, 0x00, 0x3F, 0x00, 0x00, 0x00, 0x00}, /* 0x2D '-' */
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C, 0x00}, /* 0x2E '.' */
    {0x60, 0x30, 0x18, 0x0C, 0x06, 0x03, 0x01, 0x00}, /* 0x2F '/' */
    {0x3E, 0x63, 0x73, 0x7B, 0x6F, 0x67, 0x3E, 0x00}, /* 0x30 '0' */
    {0x0C, 0x0E, 0x0C, 0x0C, 0x0C, 0x0C, 0x3F, 0x00}, /* 0x31 '1' */
    {0x1E, 0x33, 0x30, 0x1C, 0x06, 0x33, 0x3F, 0x00}, /* 0x32 '2' */
    {0x1E, 0x33, 0x30, 0x1C, 0x30, 0x33, 0x1E, 0x00}, /* 0x33 '3' */
    {0x38, 0x3C, 0x36, 0x33, 0x7F, 0x30, 0x78, 0x00}, /* 0x34 '4' */
    {0x3F, 0x03, 0x1F, 0x30, 0x30, 0x33, 0x1E, 0x00}, /* 0x35 '5' */
    {0x1C, 0x06, 0x03, 0x1F, 0x33, 0x33, 0x1E, 0x00}, /* 0x36 '6' */
    {0x3F, 0x33, 0x30, 0x18, 0x0C, 0x0C, 0x0C, 0x00}, /* 0x37 '7' */
    {0x1E, 0x33, 0x33, 0x1E, 0x33, 0x33, 0x1E, 0x00}, /* 0x38 '8' */
    {0x1E, 0x33, 0x33, 0x3E, 0x30, 0x18, 0x0E, 0x00}, /* 0x39 '9' */
    {0x00, 0x0C, 0x0C, 0x00, 0x00, 0x0C, 0x0C, 0x00}, /* 0x3A ':' */
    {0x00, 0x0C, 0x0C, 0x00, 0x00, 0x0C, 0x0C, 0x06}, /* 0x3B ';' */
    {0x18, 0x0C, 0x06, 0x03, 0x06, 0x0C, 0x18, 0x00}, /* 0x3C '<' */
    {0x00, 0x00, 0x3F, 0x00, 0x00, 0x3F, 0x00, 0x00}, /* 0x3D '=' */
    {0x06, 0x0C, 0x18, 0x30, 0x18, 0x0C, 0x06, 0x00}, /* 0x3E '>' */
    {0x1E, 0x33, 0x30, 0x18, 0x0C, 0x00, 0x0C, 0x00}, /* 0x3F '?' */
    {0x3E, 0x63, 0x7B, 0x7B, 0x7B, 0x03, 0x1E, 0x00}, /* 0x40 '@' */
    {0x0C, 0x1E, 0x33, 0x33, 0x3F, 0x33, 0x33, 0x00}, /* 0x41 'A' */
    {0x3F, 0x66, 0x66, 0x3E, 0x66, 0x66, 0x3F, 0x00}, /* 0x42 'B' */
    {0x3C, 0x66, 0x03, 0x03, 0x03, 0x66, 0x3C, 0x00}, /* 0x43 'C' */
    {0x1F, 0x36, 0x66, 0x66, 0x66, 0x36, 0x1F, 0x00}, /* 0x44 'D' */
    {0x7F, 0x46, 0x16, 0x1E, 0x16, 0x46, 0x7F, 0x00}, /* 0x45 'E' */
    {0x7F, 0x46, 0x16, 0x1E, 0x16, 0x06, 0x0F, 0x00}, /* 0x46 'F' */
    {0x3C, 0x66, 0x03, 0x03, 0x73, 0x66, 0x7C, 0x00}, /* 0x47 'G' */
    {0x33, 0x33, 0x33, 0x3F, 0x33, 0x33, 0x33, 0x00}, /* 0x48 'H' */
    {0x1E, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x1E, 0x00}, /* 0x49 'I' */
    {0x78, 0x30, 0x30, 0x30, 0x33, 0x33, 0x1E, 0x00}, /* 0x4A 'J' */
    {0x67, 0x66, 0x36, 0x1E, 0x36, 0x66, 0x67, 0x00}, /* 0x4B 'K' */
    {0x0F, 0x06, 0x06, 0x06, 0x46, 0x66, 0x7F, 0x00}, /* 0x4C 'L' */
    {0x63, 0x77, 0x7F, 0x7F, 0x6B, 0x63, 0x63, 0x00}, /* 0x4D 'M' */
    {0x63, 0x67, 0x6F, 0x7B, 0x73, 0x63, 0x63, 0x00}, /* 0x4E 'N' */
    {0x1C, 0x36, 0x63, 0x63, 0x63, 0x36, 0x1C, 0x00}, /* 0x4F 'O' */
    {0x3F, 0x66, 0x66, 0x3E, 0x06, 0x06, 0x0F, 0x00}, /* 0x50 'P' */
    {0x1E, 0x33, 0x33, 0x33, 0x3B, 0x1E, 0x38, 0x00}, /* 0x51 'Q' */
    {0x3F, 0x66, 0x66, 0x3E, 0x36, 0x66, 0x67, 0x00}, /* 0x52 'R' */
    {0x1E, 0x33, 0x07, 0x0E, 0x38, 0x33, 0x1E, 0x00}, /* 0x53 'S' */
    {0x3F, 0x2D, 0x0C, 0x0C, 0x0C, 0x0C, 0x1E, 0x00}, /* 0x54 'T' */
    {0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x3F, 0x00}, /* 0x55 'U' */
    {0x33, 0x33, 0x33, 0x33, 0x33, 0x1E, 0x0C, 0x00}, /* 0x56 'V' */
    {0x63, 0x63, 0x63, 0x6B, 0x7F, 0x77, 0x63, 0x00}, /* 0x57 'W' */
    {0x63, 0x63, 0x36, 0x1C, 0x1C, 0x36, 0x63, 0x00}, /* 0x58 'X' */
    {0x33, 0x33, 0x33, 0x1E, 0x0C, 0x0C, 0x1E, 0x00}, /* 0x59 'Y' */
    {0x7F, 0x63, 0x31, 0x18, 0x4C, 0x66, 0x7F, 0x00}, /* 0x5A 'Z' */
    {0x1E, 0x06, 0x06, 0x06, 0x06, 0x06, 0x1E, 0x00}, /* 0x5B '[' */
    {0x03, 0x06, 0x0C, 0x18, 0x30, 0x60, 0x40, 0x00}, /* 0x5C '\\' */
    {0x1E, 0x18, 0x18, 0x18, 0x18, 0x18, 0x1E, 0x00}, /* 0x5D ']' */
    {0x08, 0x1C, 0x36, 0x63, 0x00, 0x00, 0x00, 0x00}, /* 0x5E '^' */
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF}, /* 0x5F '_' */
    {0x0C, 0x0C, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00}, /* 0x60 '`' */
    {0x00, 0x00, 0x1E, 0x30, 0x3E, 0x33, 0x6E, 0x00}, /* 0x61 'a' */
    {0x07, 0x06, 0x06, 0x3E, 0x66, 0x66, 0x3B, 0x00}, /* 0x62 'b' */
    {0x00, 0x00, 0x1E, 0x33, 0x03, 0x33, 0x1E, 0x00}, /* 0x63 'c' */
    {0x38, 0x30, 0x30, 0x3E, 0x33, 0x33, 0x6E, 0x00}, /* 0x64 'd' */
    {0x00, 0x00, 0x1E, 0x33, 0x3F, 0x03, 0x1E, 0x00}, /* 0x65 'e' */
    {0x1C, 0x36, 0x06, 0x0F, 0x06, 0x06, 0x0F, 0x00}, /* 0x66 'f' */
    {0x00, 0x00, 0x6E, 0x33, 0x33, 0x3E, 0x30, 0x1F}, /* 0x67 'g' */
    {0x07, 0x06, 0x36, 0x6E, 0x66, 0x66, 0x67, 0x00}, /* 0x68 'h' */
    {0x0C, 0x00, 0x0E, 0x0C, 0x0C, 0x0C, 0x1E, 0x00}, /* 0x69 'i' */
    {0x30, 0x00, 0x30, 0x30, 0x30, 0x33, 0x33, 0x1E}, /* 0x6A 'j' */
    {0x07, 0x06, 0x66, 0x36, 0x1E, 0x36, 0x67, 0x00}, /* 0x6B 'k' */
    {0x0E, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x1E, 0x00}, /* 0x6C 'l' */
    {0x00, 0x00, 0x33, 0x7F, 0x7F, 0x6B, 0x63, 0x00}, /* 0x6D 'm' */
    {0x00, 0x00, 0x1F, 0x33, 0x33, 0x33, 0x33, 0x00}, /* 0x6E 'n' */
    {0x00, 0x00, 0x1E, 0x33, 0x33, 0x33, 0x1E, 0x00}, /* 0x6F 'o' */
    {0x00, 0x00, 0x3B, 0x66, 0x66, 0x3E, 0x06, 0x0F}, /* 0x70 'p' */
    {0x00, 0x00, 0x6E, 0x33, 0x33, 0x3E, 0x30, 0x78}, /* 0x71 'q' */
    {0x00, 0x00, 0x3B, 0x6E, 0x66, 0x06, 0x0F, 0x00}, /* 0x72 'r' */
    {0x00, 0x00, 0x3E, 0x03, 0x1E, 0x30, 0x1F, 0x00}, /* 0x73 's' */
    {0x08, 0x0C, 0x3E, 0x0C, 0x0C, 0x2C, 0x18, 0x00}, /* 0x74 't' */
    {0x00, 0x00, 0x33, 0x33, 0x33, 0x33, 0x6E, 0x00}, /* 0x75 'u' */
    {0x00, 0x00, 0x33, 0x33, 0x33, 0x1E, 0x0C, 0x00}, /* 0x76 'v' */
    {0x00, 0x00, 0x63, 0x6B, 0x7F, 0x7F, 0x36, 0x00}, /* 0x77 'w' */
    {0x00, 0x00, 0x63, 0x36, 0x1C, 0x36, 0x63, 0x00}, /* 0x78 'x' */
    {0x00, 0x00, 0x33, 0x33, 0x33, 0x3E, 0x30, 0x1F}, /* 0x79 'y' */
    {0x00, 0x00, 0x3F, 0x19, 0x0C, 0x26, 0x3F, 0x00}, /* 0x7A 'z' */
    {0x38, 0x0C, 0x0C, 0x07, 0x0C, 0x0C, 0x38, 0x00}, /* 0x7B '{' */
    {0x18, 0x18, 0x18, 0x00, 0x18, 0x18, 0x18, 0x00}, /* 0x7C '|' */
    {0x07, 0x0C, 0x0C, 0x38, 0x0C, 0x0C, 0x07, 0x00}, /* 0x7D '}' */
    {0x6E, 0x3B, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, /* 0x7E '~' */
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}  /* 0x7F DEL */
};

/* ── Framebuffer Backend ────────────────────────────────────────────────── */

struct fb_ctx {
    int fd;
    struct fb_var_screeninfo_uapi var;
    struct fb_fix_screeninfo_uapi fix;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
    uint32_t bytes_per_pixel;
    size_t fb_size;
    uint8_t *vram;
    uint8_t *back;
};

static int fb_init(struct fb_ctx *fb) {
    memset(fb, 0, sizeof(*fb));
    fb->fd = -1;

    for (int tries = 0; tries < 40 && fb->fd < 0; tries++) {
        fb->fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
        if (fb->fd < 0)
            usleep(50000);
    }
    if (fb->fd < 0) {
        fprintf(stderr, "ADmenu: failed to open /dev/fb0: %s\n", strerror(errno));
        return -1;
    }

    if (ioctl(fb->fd, FBIOGET_VSCREENINFO, &fb->var) < 0) {
        fprintf(stderr, "ADmenu: FBIOGET_VSCREENINFO failed: %s\n", strerror(errno));
        close(fb->fd);
        fb->fd = -1;
        return -1;
    }

    if (ioctl(fb->fd, FBIOGET_FSCREENINFO, &fb->fix) < 0) {
        fprintf(stderr, "ADmenu: FBIOGET_FSCREENINFO failed: %s\n", strerror(errno));
        close(fb->fd);
        fb->fd = -1;
        return -1;
    }

    fb->width = fb->var.xres;
    fb->height = fb->var.yres;
    fb->bpp = fb->var.bits_per_pixel;
    if (fb->bpp != 16 && fb->bpp != 24 && fb->bpp != 32) {
        fprintf(stderr, "ADmenu: unsupported framebuffer bpp %u\n", fb->bpp);
        close(fb->fd);
        fb->fd = -1;
        return -1;
    }

    fb->bytes_per_pixel = (fb->bpp + 7U) / 8U;
    /* Guard against zero line_length in non-standard fbdev drivers. */
    fb->pitch = fb->fix.line_length ? fb->fix.line_length
                                    : (fb->width * fb->bytes_per_pixel);
    fb->fb_size = (size_t)fb->pitch * fb->height;
    if (fb->fix.smem_len > fb->fb_size)
        fb->fb_size = fb->fix.smem_len;

    void *mapped = mmap(NULL, fb->fb_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                        fb->fd, 0);
    fb->vram = (mapped == MAP_FAILED) ? NULL : (uint8_t *)mapped;

    fb->back = calloc(1, (size_t)fb->pitch * fb->height);
    if (!fb->back) {
        if (fb->vram)
            munmap(fb->vram, fb->fb_size);
        close(fb->fd);
        fb->fd = -1;
        return -1;
    }

    fprintf(stderr, "ADmenu: fb %ux%u bpp=%u pitch=%u size=%zu (%s)\n",
            fb->width, fb->height, fb->bpp, fb->pitch, fb->fb_size,
            fb->vram ? "mmap" : "write");
    return 0;
}

static uint32_t fb_pack_color(const struct fb_ctx *fb, uint32_t xrgb) {
    uint32_t r = (xrgb >> 16) & 0xFFU;
    uint32_t g = (xrgb >> 8) & 0xFFU;
    uint32_t b = xrgb & 0xFFU;

    if (fb->bpp == 32 && fb->var.red.offset == 16 &&
        fb->var.green.offset == 8 && fb->var.blue.offset == 0) {
        return xrgb;
    }

    uint32_t r_val = fb->var.red.length
        ? ((r * ((1U << fb->var.red.length) - 1U) + 127U) / 255U) << fb->var.red.offset
        : 0;
    uint32_t g_val = fb->var.green.length
        ? ((g * ((1U << fb->var.green.length) - 1U) + 127U) / 255U) << fb->var.green.offset
        : 0;
    uint32_t b_val = fb->var.blue.length
        ? ((b * ((1U << fb->var.blue.length) - 1U) + 127U) / 255U) << fb->var.blue.offset
        : 0;
    return r_val | g_val | b_val;
}

static void fb_put_pixel(struct fb_ctx *fb, int x, int y, uint32_t packed) {
    if (x < 0 || y < 0 || (uint32_t)x >= fb->width || (uint32_t)y >= fb->height)
        return;

    size_t off = (size_t)y * fb->pitch + (size_t)x * fb->bytes_per_pixel;
    uint8_t *dst = fb->back + off;

    if (fb->bytes_per_pixel == 4) {
        *(uint32_t *)dst = packed;
    } else if (fb->bytes_per_pixel == 2) {
        *(uint16_t *)dst = (uint16_t)packed;
    } else if (fb->bytes_per_pixel == 3) {
        dst[0] = (uint8_t)packed;
        dst[1] = (uint8_t)(packed >> 8);
        dst[2] = (uint8_t)(packed >> 16);
    }
}

static void fb_fill_rect(struct fb_ctx *fb, int x, int y, int w, int h, uint32_t xrgb) {
    if (w <= 0 || h <= 0)
        return;

    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w;
    int y1 = y + h;
    if (x1 > (int)fb->width) x1 = (int)fb->width;
    if (y1 > (int)fb->height) y1 = (int)fb->height;
    if (x0 >= x1 || y0 >= y1)
        return;

    uint32_t packed = fb_pack_color(fb, xrgb);
    if (fb->bytes_per_pixel == 4) {
        for (int row = y0; row < y1; row++) {
            uint32_t *dst = (uint32_t *)(fb->back + (size_t)row * fb->pitch) + x0;
            for (int col = x0; col < x1; col++)
                *dst++ = packed;
        }
        return;
    }

    for (int row = y0; row < y1; row++) {
        for (int col = x0; col < x1; col++)
            fb_put_pixel(fb, col, row, packed);
    }
}

static void fb_hline(struct fb_ctx *fb, int x, int y, int w, uint32_t xrgb) {
    fb_fill_rect(fb, x, y, w, 1, xrgb);
}

static void fb_vline(struct fb_ctx *fb, int x, int y, int h, uint32_t xrgb) {
    fb_fill_rect(fb, x, y, 1, h, xrgb);
}

static void fb_draw_text(struct fb_ctx *fb, int x, int y, const char *text, uint32_t xrgb) {
    uint32_t packed = fb_pack_color(fb, xrgb);
    for (int i = 0; text[i] != '\0'; i++) {
        unsigned char c = (unsigned char)text[i];
        const uint8_t *glyph = (c >= 0x20 && c <= 0x7F)
            ? font8x8_ascii[c - 0x20]
            : font8x8_ascii['?' - 0x20];
        for (int row = 0; row < 8; row++) {
            uint8_t bits = glyph[row];
            for (int col = 0; col < 8; col++) {
                if ((bits >> col) & 1U)
                    fb_put_pixel(fb, x + i * 8 + col, y + row, packed);
            }
        }
    }
}

static void fb_flush(struct fb_ctx *fb) {
    size_t visible_bytes = (size_t)fb->pitch * fb->height;
    if (fb->vram) {
        size_t copy_bytes = visible_bytes;
        if (fb->var.yoffset == 0 && fb->var.xoffset == 0 && copy_bytes <= fb->fb_size) {
            uint64_t *dst = (uint64_t *)fb->vram;
            const uint64_t *src = (const uint64_t *)fb->back;
            size_t qwords = copy_bytes / 8;
            for (size_t i = 0; i < qwords; i++)
                dst[i] = src[i];
            size_t tail = copy_bytes & 7U;
            for (size_t i = 0; i < tail; i++)
                fb->vram[qwords * 8 + i] = fb->back[qwords * 8 + i];
        } else {
            for (uint32_t r = 0; r < fb->height; r++) {
                size_t dst_off = (size_t)(fb->var.yoffset + r) * fb->pitch +
                                 (size_t)fb->var.xoffset * fb->bytes_per_pixel;
                size_t row_bytes = (size_t)fb->width * fb->bytes_per_pixel;
                if (dst_off + row_bytes <= fb->fb_size) {
                    memcpy(fb->vram + dst_off, fb->back + (size_t)r * fb->pitch,
                           row_bytes);
                }
            }
        }
    } else {
        size_t written = 0;
        while (written < visible_bytes) {
            ssize_t n = pwrite(fb->fd, fb->back + written,
                               visible_bytes - written, (off_t)written);
            if (n <= 0)
                break;
            written += (size_t)n;
        }
    }

    struct fb_copyarea_uapi dirty = {
        .dx = 0,
        .dy = 0,
        .width = fb->width,
        .height = fb->height,
        .sx = 0,
        .sy = 0,
    };
    (void)ioctl(fb->fd, FBIODIRTYRECT, &dirty);
    (void)ioctl(fb->fd, FBIOPAN_DISPLAY, &fb->var);
}

static void fb_shutdown(struct fb_ctx *fb) {
    if (fb->vram) {
        munmap(fb->vram, fb->fb_size);
        fb->vram = NULL;
    }
    free(fb->back);
    fb->back = NULL;
    if (fb->fd >= 0) {
        close(fb->fd);
        fb->fd = -1;
    }
}

/* ── Desktop Entries & Launching ────────────────────────────────────────── */

enum launch_kind {
    LAUNCH_DEFAULT = 0,
    LAUNCH_SDDM,
    LAUNCH_SDESKTOP,
};

struct menu_entry {
    const char *label;
    const char *path;
    enum launch_kind kind;
};

static int discover_entries(struct menu_entry *out, int max_entries) {
    static const struct menu_entry candidates[] = {
        {"SDDM (Display Manager)", "/usr/bin/sddm", LAUNCH_SDDM},
        {"sDesktop", "/usr/local/bin/sDesktop-linux", LAUNCH_SDESKTOP},
        {"XFCE4 (Xorg)", "/usr/local/bin/startx-xfce4", LAUNCH_DEFAULT},
        {"IceWM (Xorg)", "/usr/local/bin/startx-icewm", LAUNCH_DEFAULT},
        {"Console Login", "/bin/avory-login", LAUNCH_DEFAULT},
    };

    int count = 0;
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (count < max_entries && access(candidates[i].path, X_OK) == 0)
            out[count++] = candidates[i];
    }

    if (count == 0 && count < max_entries) {
        const char *shell = access("/bin/bash", X_OK) == 0 ? "/bin/bash" : "/bin/sh";
        out[count++] = (struct menu_entry){"Shell", shell, LAUNCH_DEFAULT};
    }
    return count;
}

static int file_exists(const char *path) {
    return path && access(path, R_OK) == 0;
}

static void resolve_sdesktop_home(char *buf, size_t len) {
    char probe[512];
    const char *env_home = getenv("HOME");
    if (env_home && env_home[0]) {
        snprintf(probe, sizeof(probe), "%s/.config/desktop/desktop.pui", env_home);
        if (file_exists(probe)) {
            snprintf(buf, len, "%s", env_home);
            return;
        }
    }

    if (file_exists("/root/.config/desktop/desktop.pui")) {
        snprintf(buf, len, "/root");
        return;
    }

    DIR *dir = opendir("/home");
    if (dir) {
        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (de->d_name[0] == '.')
                continue;
            snprintf(probe, sizeof(probe), "/home/%s/.config/desktop/desktop.pui",
                     de->d_name);
            if (file_exists(probe)) {
                snprintf(buf, len, "/home/%s", de->d_name);
                closedir(dir);
                return;
            }
        }
        closedir(dir);
    }

    snprintf(buf, len, "%s", (env_home && env_home[0]) ? env_home : "/root");
}

static void launch_entry(const struct menu_entry *entry) {
    char *argv[] = {(char *)entry->path, NULL};
    char home_env[512];
    char *envp[8];
    int n = 0;

    envp[n++] = "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin";
    envp[n++] = "TERM=linux";

    if (entry->kind == LAUNCH_SDDM) {
        /* Unset BusyBox init's HOME=/ and XDG_* so sddm-helper resolves each user's home. */
        if (access("/run/dbus/system_bus_socket", F_OK) == 0)
            envp[n++] = "DBUS_SYSTEM_BUS_ADDRESS=unix:path=/run/dbus/system_bus_socket";
    } else if (entry->kind == LAUNCH_SDESKTOP) {
        char home_dir[480];
        resolve_sdesktop_home(home_dir, sizeof(home_dir));
        snprintf(home_env, sizeof(home_env), "HOME=%s", home_dir);
        envp[n++] = home_env;
    } else {
        const char *env_home = getenv("HOME");
        snprintf(home_env, sizeof(home_env), "HOME=%s",
                 (env_home && env_home[0]) ? env_home : "/root");
        envp[n++] = home_env;
    }

    envp[n] = NULL;
    fprintf(stderr, "ADmenu: launching %s (%s)\n", entry->label, entry->path);
    execve(entry->path, argv, envp);
    fprintf(stderr, "ADmenu: execve(%s) failed: %s\n", entry->path, strerror(errno));
}

/* ── Menu Rendering ─────────────────────────────────────────────────────── */

static void draw_button(struct fb_ctx *fb, int x, int y, int w,
                        const char *label, int selected) {
    const int h = 34;
    uint32_t bg = selected ? 0xFF245A9AU : 0xFFBFC3C7U;
    uint32_t hi = selected ? 0xFF6D9BCBU : 0xFFF4F4F4U;
    uint32_t lo = selected ? 0xFF173C69U : 0xFF505860U;
    uint32_t fg = selected ? 0xFFF4F4F4U : 0xFF202830U;

    fb_fill_rect(fb, x, y, w, h, bg);
    fb_hline(fb, x, y, w, hi);
    fb_vline(fb, x, y, h, hi);
    fb_hline(fb, x, y + h - 1, w, lo);
    fb_vline(fb, x + w - 1, y, h, lo);

    int text_w = (int)strlen(label) * 8;
    int tx = x + (w - text_w) / 2;
    int ty = y + (h - 8) / 2;
    fb_draw_text(fb, tx, ty, label, fg);
}

static void draw_menu(struct fb_ctx *fb, const struct menu_entry *entries,
                      int count, int selected, const char *status_msg) {
    int win_w = (int)fb->width - 100;
    if (win_w > 620) win_w = 620;
    if (win_w < 300) win_w = (int)fb->width - 24;

    const int btn_step = 42;
    int win_h = 148 + count * btn_step;
    if (status_msg && status_msg[0])
        win_h += 18;

    int wx = ((int)fb->width - win_w) / 2;
    int wy = ((int)fb->height - win_h) / 2;
    int btn_w = win_w - 48;

    /* Classic desktop backdrop */
    fb_fill_rect(fb, 0, 0, (int)fb->width, (int)fb->height, 0xFF557D9BU);

    /* Dialog body and 3D beveled border */
    fb_fill_rect(fb, wx, wy, win_w, win_h, 0xFFBFC3C7U);
    fb_hline(fb, wx, wy, win_w, 0xFFF4F4F4U);
    fb_vline(fb, wx, wy, win_h, 0xFFF4F4F4U);
    fb_hline(fb, wx + 1, wy + 1, win_w - 2, 0xFFD8DADDU);
    fb_vline(fb, wx + 1, wy + 1, win_h - 2, 0xFFD8DADDU);
    fb_hline(fb, wx, wy + win_h - 1, win_w, 0xFF101820U);
    fb_vline(fb, wx + win_w - 1, wy, win_h, 0xFF101820U);
    fb_hline(fb, wx + 2, wy + win_h - 2, win_w - 4, 0xFF505860U);
    fb_vline(fb, wx + win_w - 2, wy + 2, win_h - 4, 0xFF505860U);

    /* Titlebar */
    fb_fill_rect(fb, wx + 8, wy + 8, win_w - 16, 22, 0xFF244F86U);
    fb_draw_text(fb, wx + 16, wy + 15, "ADmenu", 0xFFF4F4F4U);

    /* Heading */
    fb_draw_text(fb, wx + 24, wy + 48, "Welcome to the AvoryOS desktop menu",
                 0xFF202830U);
    fb_draw_text(fb, wx + 24, wy + 68, "Here you see your options",
                 0xFF202830U);

    /* Option buttons */
    for (int i = 0; i < count; i++) {
        char line[96];
        snprintf(line, sizeof(line), "%d. %s", i + 1, entries[i].label);
        draw_button(fb, wx + 24, wy + 96 + i * btn_step, btn_w, line,
                    i == selected);
    }

    int footer_y = wy + 104 + count * btn_step;
    if (status_msg && status_msg[0]) {
        fb_draw_text(fb, wx + 24, footer_y, status_msg, 0xFF901818U);
        footer_y += 18;
    }
    fb_draw_text(fb, wx + 24, footer_y,
                 "UP/DOWN: SELECT   ENTER: START   ESC: EXIT", 0xFF505860U);

    fb_flush(fb);
}

/* ── Keyboard Discovery (evdev + tty fallback) ──────────────────────────── */

#define MAX_KBD_FDS 16

struct input_ctx {
    int evdev_fds[MAX_KBD_FDS];
    int evdev_count;
    int tty_fd;
    struct termios saved_termios;
    int tty_raw;
};

static int test_bit(const unsigned long *bits, int bit) {
    return (int)((bits[bit / (8 * (int)sizeof(unsigned long))] >>
                  (bit % (8 * (int)sizeof(unsigned long)))) & 1UL);
}

static int is_keyboard_evdev(int fd) {
    unsigned long ev_bits[4] = {0};
    unsigned long key_bits[(KEY_MAX_CNT + 8 * sizeof(unsigned long) - 1) /
                           (8 * sizeof(unsigned long))] = {0};

    if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0)
        return 0;
    if (!test_bit(ev_bits, EV_KEY))
        return 0;
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0)
        return 0;

    return test_bit(key_bits, KEY_ENTER) || test_bit(key_bits, KEY_UP) ||
           test_bit(key_bits, KEY_DOWN) || test_bit(key_bits, KEY_SPACE) ||
           test_bit(key_bits, KEY_A);
}

static void scan_evdev_keyboards(struct input_ctx *in) {
    for (int i = 0; i < in->evdev_count; i++) {
        close(in->evdev_fds[i]);
    }
    in->evdev_count = 0;

    for (int i = 0; i < 32 && in->evdev_count < MAX_KBD_FDS; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        if (is_keyboard_evdev(fd)) {
            fprintf(stderr, "ADmenu: opened keyboard %s (fd %d)\n", path, fd);
            in->evdev_fds[in->evdev_count++] = fd;
        } else {
            close(fd);
        }
    }

    if (in->evdev_count == 0) {
        int fd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            fprintf(stderr, "ADmenu: fallback keyboard /dev/input/event0 (fd %d)\n", fd);
            in->evdev_fds[in->evdev_count++] = fd;
        }
    }
}

static void input_init(struct input_ctx *in) {
    memset(in, 0, sizeof(*in));
    in->tty_fd = -1;

    scan_evdev_keyboards(in);

    if (in->evdev_count == 0 && isatty(STDIN_FILENO)) {
        struct termios raw;
        if (tcgetattr(STDIN_FILENO, &in->saved_termios) == 0) {
            raw = in->saved_termios;
            raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
            raw.c_cc[VMIN] = 0;
            raw.c_cc[VTIME] = 0;
            if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0) {
                in->tty_fd = STDIN_FILENO;
                in->tty_raw = 1;
            }
        }
    }
}

static void input_shutdown(struct input_ctx *in) {
    for (int i = 0; i < in->evdev_count; i++) {
        if (in->evdev_fds[i] >= 0)
            close(in->evdev_fds[i]);
    }
    in->evdev_count = 0;
    if (in->tty_raw && in->tty_fd >= 0) {
        tcsetattr(in->tty_fd, TCSANOW, &in->saved_termios);
        in->tty_raw = 0;
    }
}

enum menu_action {
    ACT_NONE = 0,
    ACT_UP,
    ACT_DOWN,
    ACT_HOME,
    ACT_END,
    ACT_SELECT_INDEX,
    ACT_LAUNCH,
    ACT_EXIT,
};

static enum menu_action map_evdev_key(uint16_t code, int *idx_out) {
    switch (code) {
    case KEY_UP:
    case KEY_W:
    case KEY_K:
        return ACT_UP;
    case KEY_DOWN:
    case KEY_S:
    case KEY_J:
    case KEY_TAB:
        return ACT_DOWN;
    case KEY_HOME:
    case KEY_PAGEUP:
        return ACT_HOME;
    case KEY_END:
    case KEY_PAGEDOWN:
        return ACT_END;
    case KEY_ENTER:
    case KEY_KPENTER:
    case KEY_SPACE:
        return ACT_LAUNCH;
    case KEY_ESC:
    case KEY_Q:
        return ACT_EXIT;
    default:
        if (code >= KEY_1 && code <= KEY_9) {
            *idx_out = (int)(code - KEY_1);
            return ACT_SELECT_INDEX;
        }
        return ACT_NONE;
    }
}

static enum menu_action read_tty_action(int fd, int *idx_out) {
    unsigned char buf[8];
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n <= 0)
        return ACT_NONE;

    if (buf[0] == 0x1B) {
        if (n >= 3 && buf[1] == '[') {
            if (buf[2] == 'A') return ACT_UP;
            if (buf[2] == 'B') return ACT_DOWN;
            if (buf[2] == 'H') return ACT_HOME;
            if (buf[2] == 'F') return ACT_END;
        }
        if (n == 1)
            return ACT_EXIT;
        return ACT_NONE;
    }
    if (buf[0] == '\r' || buf[0] == '\n' || buf[0] == ' ')
        return ACT_LAUNCH;
    if (buf[0] == 'w' || buf[0] == 'k')
        return ACT_UP;
    if (buf[0] == 's' || buf[0] == 'j' || buf[0] == '\t')
        return ACT_DOWN;
    if (buf[0] == 'q')
        return ACT_EXIT;
    if (buf[0] >= '1' && buf[0] <= '9') {
        *idx_out = buf[0] - '1';
        return ACT_SELECT_INDEX;
    }
    return ACT_NONE;
}

static int set_console_kd_mode(int mode) {
    static const char *const paths[] = {"/dev/tty0", "/dev/console", "/dev/tty"};
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        int fd = open(paths[i], O_RDWR | O_CLOEXEC);
        if (fd < 0)
            continue;
        int rc = ioctl(fd, KDSETMODE, (unsigned long)mode);
        close(fd);
        if (rc == 0)
            return 0;
    }
    if (ioctl(STDIN_FILENO, KDSETMODE, (unsigned long)mode) == 0)
        return 0;
    return -1;
}

int main(void) {
    fprintf(stderr, "ADmenu: startup\n");

    struct fb_ctx fb;
    if (fb_init(&fb) < 0) {
        fprintf(stderr, "ADmenu: framebuffer initialization failed\n");
        return 1;
    }

    struct menu_entry entries[8];
    int entry_count = discover_entries(entries, 8);
    int selected = 0;

    struct input_ctx in;
    input_init(&in);

    fprintf(stderr, "ADmenu: waiting for keyboard events (%d device(s))\n",
            in.evdev_count);
    (void)set_console_kd_mode(KD_GRAPHICS);
    draw_menu(&fb, entries, entry_count, selected, NULL);

    int rescan_ticks = 0;
    for (;;) {
        struct pollfd pfds[MAX_KBD_FDS + 1];
        int nfds = 0;

        for (int i = 0; i < in.evdev_count; i++) {
            pfds[nfds++] = (struct pollfd){
                .fd = in.evdev_fds[i],
                .events = POLLIN,
                .revents = 0,
            };
        }
        int tty_pfd_idx = -1;
        if (in.evdev_count == 0 && in.tty_fd >= 0) {
            tty_pfd_idx = nfds;
            pfds[nfds++] = (struct pollfd){
                .fd = in.tty_fd,
                .events = POLLIN,
                .revents = 0,
            };
        }

        if (nfds == 0) {
            usleep(200000);
            scan_evdev_keyboards(&in);
            continue;
        }

        int pr = poll(pfds, (nfds_t)nfds, 500);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (pr == 0) {
            if (in.evdev_count == 0 && ++rescan_ticks >= 4) {
                rescan_ticks = 0;
                scan_evdev_keyboards(&in);
            }
            continue;
        }

        int need_redraw = 0;
        int need_rescan = 0;
        enum menu_action action = ACT_NONE;
        int action_idx = 0;

        for (int i = 0; i < in.evdev_count; i++) {
            if (pfds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                need_rescan = 1;
                continue;
            }
            if (!(pfds[i].revents & POLLIN))
                continue;

            struct input_event_uapi ev;
            for (;;) {
                ssize_t n = read(in.evdev_fds[i], &ev, sizeof(ev));
                if (n < 0) {
                    if (errno == EAGAIN || errno == EINTR)
                        break;
                    need_rescan = 1;
                    break;
                }
                if (n != (ssize_t)sizeof(ev))
                    break;

                if (ev.type == EV_KEY && ev.value != 0) {
                    action = map_evdev_key(ev.code, &action_idx);
                    if (action != ACT_NONE)
                        break;
                }
            }
            if (action != ACT_NONE)
                break;
        }

        if (action == ACT_NONE && tty_pfd_idx >= 0 &&
            (pfds[tty_pfd_idx].revents & POLLIN)) {
            action = read_tty_action(in.tty_fd, &action_idx);
        }

        if (need_rescan)
            scan_evdev_keyboards(&in);

        if (action == ACT_UP) {
            selected = (selected - 1 + entry_count) % entry_count;
            need_redraw = 1;
        } else if (action == ACT_DOWN) {
            selected = (selected + 1) % entry_count;
            need_redraw = 1;
        } else if (action == ACT_HOME) {
            selected = 0;
            need_redraw = 1;
        } else if (action == ACT_END) {
            selected = entry_count - 1;
            need_redraw = 1;
        } else if (action == ACT_SELECT_INDEX) {
            if (action_idx >= 0 && action_idx < entry_count) {
                selected = action_idx;
                need_redraw = 1;
            }
        } else if (action == ACT_LAUNCH) {
            fb_fill_rect(&fb, 0, 0, (int)fb.width, (int)fb.height, 0xFF000000U);
            fb_flush(&fb);
            fb_shutdown(&fb);
            input_shutdown(&in);
            (void)set_console_kd_mode(KD_TEXT);
            launch_entry(&entries[selected]);

            /* execve failed: reinitialize menu and show error */
            if (fb_init(&fb) < 0)
                return 4;
            input_init(&in);
            (void)set_console_kd_mode(KD_GRAPHICS);
            draw_menu(&fb, entries, entry_count, selected, "Failed to launch selection");
            continue;
        } else if (action == ACT_EXIT) {
            fprintf(stderr, "ADmenu: exit requested\n");
            fb_fill_rect(&fb, 0, 0, (int)fb.width, (int)fb.height, 0xFF000000U);
            fb_flush(&fb);
            break;
        }

        if (need_redraw)
            draw_menu(&fb, entries, entry_count, selected, NULL);
    }

    (void)set_console_kd_mode(KD_TEXT);
    fb_shutdown(&fb);
    input_shutdown(&in);
    return 0;
}
