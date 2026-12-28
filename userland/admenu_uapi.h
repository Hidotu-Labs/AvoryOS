/* Framebuffer and input ABI used by admenu. */
#ifndef ADMENU_UAPI_H
#define ADMENU_UAPI_H

#include <stdint.h>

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

#endif
