#ifndef LINUXKPI_DRM_CONSOLE_H
#define LINUXKPI_DRM_CONSOLE_H

/* Native <-> LinuxKPI console framebuffer bridge for drm_client_setup().
 *
 * Uses only standard C types so both kernel/src/fb/ and kernel/linuxkpi/src/
 * can include it cleanly. */

_Bool linuxkpi_drm_console_owns_scanout(void);
/* The VT entered KD_GRAPHICS: blank the console scanout buffer the display
 * server will inherit. */
void linuxkpi_drm_console_enter_graphics(void);

void linuxkpi_drm_console_blit_rect(const void *src_base, unsigned int src_w,
                                    unsigned int src_h, unsigned int src_pitch,
                                    unsigned int src_y_off,
                                    unsigned int dst_x, unsigned int dst_y,
                                    unsigned int w, unsigned int h);

const void *linuxkpi_native_fb_snapshot(unsigned int *w, unsigned int *h,
                                        unsigned int *pitch,
                                        unsigned int *y_origin,
                                        _Bool *is_graphics);

void linuxkpi_memcpy_to_wc(void *dst, const void *src, unsigned long n);

_Bool linuxkpi_drm_direct_begin(unsigned int *w, unsigned int *h,
                                unsigned int *pitch, void **vaddr_out);
/* The current direct draw goes to a buffer of its own, not over the picture on
 * the screen, so all of it has to be painted. */
_Bool linuxkpi_drm_direct_is_private(void);
void linuxkpi_drm_direct_put_pixel(unsigned int x, unsigned int y,
                                   unsigned int rgb);
void linuxkpi_drm_direct_flush(void);
/* Keep a private direct draw on the screen over page flips made since. */
void linuxkpi_drm_direct_hold(void);
/* The overlay was dismissed: put the display plane back as the driver had it. */
void linuxkpi_drm_direct_end(void);

/* Kernel panic, other CPUs stopped: a buffer to draw the panic screen in
 * (32-bit XRGB), then put it on the screen. Neither takes a lock nor allocates.
 * False when no DRM console can be shown this way. */
_Bool linuxkpi_drm_panic_begin(unsigned int *w, unsigned int *h,
                               unsigned int *pitch, void **vaddr);
void linuxkpi_drm_panic_show(void);

#endif /* LINUXKPI_DRM_CONSOLE_H */
