/* Shared by file.c and the files split from it. Not for use elsewhere. */
#ifndef LINUXKPI_SRC_FILE_INTERNAL_H
#define LINUXKPI_SRC_FILE_INTERNAL_H

#include <linux/fs.h>
#include <linux/file.h>
#include <linux/fdtable.h>
#include <linux/anon_inodes.h>
#include <linux/mount.h>
#include <linux/pseudo_fs.h>
#include <linux/seq_file.h>
#include <linux/poll.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/vmalloc.h>
#include <linux/slab.h>
#include <linux/stdarg.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <linux/err.h>
#include <linux/log2.h>
#include <linuxkpi/native_vfs.h>
#include <linuxkpi/native_prime.h>
#include <linuxkpi/native_sched.h>
#include <linuxkpi/log.h>
#include <linuxkpi/gpu_diag.h>
#include <linux/uaccess.h>
#include <drm/drm_file.h>
#include <drm/drm_drv.h>
#include <drm/drm_ioctl.h>
#include <uapi/drm/amdgpu_drm.h>

/* AMDGPU wraps drm_ioctl; observing its public entry point does not modify
 * vendor code. Weak linkage also permits builds without that driver. */
extern long amdgpu_drm_ioctl(struct file *, unsigned int, unsigned long)
    __attribute__((weak));

struct file *get_file(struct file *file);
void fput(struct file *file);

#endif
