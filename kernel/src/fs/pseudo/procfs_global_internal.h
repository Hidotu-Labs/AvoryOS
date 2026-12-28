/* Shared by procfs_global.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_PSEUDO_PROCFS_GLOBAL_INTERNAL_H
#define SRC_FS_PSEUDO_PROCFS_GLOBAL_INTERNAL_H

#include <ascension/drivers/cpu/cpu_drivers.h>
#include "procfs_internal.h"

/* The real Limine command line (kernel/src/kernel.c), matching upstream
 * /proc/cmdline.  Session helpers parse it (drm-pick.sh looks for the
 * kpi_emu_sink boot parameter); it used to be a hard-coded "Xfbdev" string. */
extern const char *kernel_boot_cmdline;

uint32_t procfs_tlbstats_read(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer);

/* linuxkpi/src/gpu_frames.c, absent without amdgpu */
extern unsigned int linuxkpi_gpu_frames_read(unsigned int, unsigned int,
                                             unsigned char *) __attribute__((weak));
extern unsigned int linuxkpi_gpu_frames_write(unsigned int, const unsigned char *)
    __attribute__((weak));

/* linuxkpi/src/workqueue.c */
extern unsigned int linuxkpi_kworkers_read(unsigned int, unsigned int,
                                           unsigned char *) __attribute__((weak));

#endif
