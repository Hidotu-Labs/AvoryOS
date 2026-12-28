/* Shared by framebuffer.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FB_FRAMEBUFFER_INTERNAL_H
#define SRC_FB_FRAMEBUFFER_INTERNAL_H

#include "framebuffer.h"
#include "fb.h"
#include "terminal.h"
#include "../console/console.h"
#include "../console/klog.h"
#include "../drivers/input/keyboard.h"
#include <ascension/fs/devfs.h>
#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/ramfs.h>
#include <ascension/fs/vfs.h>
#include "../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/jobctl.h>
#include <ascension/sched/pid_namespace.h>
#include <ascension/sched/wait.h>
#include <ascension/socket/epoll.h>
#include "../include/arch/uaccess.h"
#define VT_COUNT 12

extern struct fb_ops fb_default_ops;
extern struct termios console_termios;

/* ── Console VFS Node Implementation ───────────────────────────────────────── */

extern uint32_t console_foreground_pgid;

void console_input_ready(void);

/* Forward declarations from fb_ops.c */
extern uint32_t fb_dev_read(struct vfs_node *node, uint32_t offset, uint32_t size, uint8_t *buffer);
extern uint32_t fb_dev_write(struct vfs_node *node, uint32_t offset, uint32_t size, uint8_t *buffer);
extern uint64_t fb_dev_mmap(struct vfs_node *node, uint64_t addr, uint64_t length, uint64_t prot, uint64_t flags, uint64_t offset);
extern void fb_mmap_demand_register(struct vfs_node *node);
extern int fb_dev_ioctl(struct vfs_node *node, uint32_t cmd, uint64_t arg);
extern void fb_dev_open(struct vfs_node *node);
extern void fb_dev_close(struct vfs_node *node);
extern int fb_dev_poll(struct vfs_node *node, int events);

/* LinuxKPI DRM console (i915/amdgpu fb client); weak so native-only builds
 * still link. */
extern void linuxkpi_drm_console_enter_graphics(void) __attribute__((weak));

extern struct fb_info fb_global;
extern vfs_node_t tty_vt_nodes[VT_COUNT];
uint32_t console_dev_read(struct vfs_node *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t console_dev_write(struct vfs_node *node, uint32_t offset, uint32_t size, uint8_t *buffer);
int console_dev_poll(struct vfs_node *node, int events);
int console_dev_ioctl(struct vfs_node *node, uint32_t cmd, uint64_t arg);
uint32_t fb_get_width(void);
uint32_t fb_get_height(void);
int fb_get_kd_mode(void);
void fb_set_kd_mode(int mode);
void console_input_ready(void);

#endif
