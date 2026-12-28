#ifndef FS_PSEUDO_PROCFS_INTERNAL_H
#define FS_PSEUDO_PROCFS_INTERNAL_H

#include <ascension/mm/zram.h>
#include "build_info.h"
#include <ascension/sched/capability.h>
#include <ascension/sched/net_namespace.h>
#include <ascension/sched/pid_namespace.h>
#include <ascension/sched/user_namespace.h>
#include <ascension/fs/inotify_limits.h>
#include <ascension/fs/cgroupfs.h>
#include <ascension/fs/procfs.h>
#include <ascension/fs/mount_namespace.h>
#include "console/klog.h"
#include "apic/lapic_timer.h"
#include "apic/lapic.h"
#include "drivers/storage/block.h"
#include "drivers/gpu/drm/drm.h"
#include "drivers/gpu/virtio_gpu/virtio_gpu.h"
#include "drivers/timer/rtc.h"
#include "drivers/usb/usb.h"
#include <ascension/cpu/tsc.h>
#include "lib/tsc.h"
#include <ascension/cpu/isr.h>
#include <ascension/fs/ramfs.h>
#include <ascension/fs/vfs.h>
#include <ascension/fs/ext3/ext3.h>
#include "lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/numa.h>
#include <ascension/mm/mempolicy.h>
#include <ascension/mm/vmm.h>
#include "mm/vmm/vmm_internal.h"
#include <ascension/mm/tlb_shootdown.h>
#include <ascension/mm/ksm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/namespace.h>
#include "hal/hal.h"
#include "smp/smp.h"
#include <ascension/syscalls/syscall.h>
#include <stdint.h>
#include <linuxkpi/gpu_diag.h>

#define PROC_SUPER_MAGIC 0x9fa0

/* Cross-TU declarations (handlers/helpers shared between the
 * procfs topic files). */
/* procfs.c */
vfs_node_t *make_pid_dir(uint32_t pid);
void procfs_node_init(vfs_node_t *node);
/* procfs_global.c */
const char *procfs_mount_src(const char *src, char *out, size_t out_sz);
size_t procfs_mount_buffer_size(int count);
uint32_t procfs_boot_kernel_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_bootlog_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_cgroups_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_cmdline_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_diskstats_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_drmstalls_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_drmstats_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_sys_thp_enabled_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_sys_thp_enabled_write(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_kworkers_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_gpu_frames_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_sysrq_write(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_gpu_frames_write(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_gpu_debug_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_gpu_debug_write(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_heapinfo_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_interrupts_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_klog_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_loadavg_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_numainfo_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_sched_debug_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_storage_perf_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_sysdiag_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_tlbstats_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_usb_mouse_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_usb_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_usb_xhci_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_virglstats_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_vmstat_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_zoneinfo_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_zram_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
vfs_mount_info_t *procfs_mount_snapshot(uint32_t pid, int *count);
void procfs_mount_options(uint64_t flags, char options[80]);
/* procfs_pid.c */
int procfs_pid_cwd_readlink(vfs_node_t *node, char *buf, uint32_t size);
int procfs_pid_exe_readlink(vfs_node_t *node, char *buf, uint32_t size);
int procfs_pid_root_readlink(vfs_node_t *node, char *buf, uint32_t size);
int procfs_thread_self_readlink(vfs_node_t *node, char *buf, uint32_t size);
struct dirent *procfs_pid_fd_readdir(vfs_node_t *node, uint64_t index);
struct dirent *procfs_pid_fdinfo_readdir(vfs_node_t *node, uint64_t index);
struct dirent *procfs_pid_ns_readdir(vfs_node_t *node, uint64_t index);
struct dirent *procfs_task_readdir(vfs_node_t *node, uint64_t index);
uint32_t procfs_pid_auxv_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_cgroup_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_cmdline_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_comm_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_comm_write(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_id_map_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_id_map_write(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_io_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_maps_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_smaps_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_mountinfo_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_mountstats_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_numa_maps_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_oom_score_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_oom_score_adj_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_oom_score_adj_write(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_setgroups_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_setgroups_write(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_stat_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_statm_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_status_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_syscall_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_sysprof_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_sysprof_write(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer);
uint32_t procfs_task_nlink(vfs_node_t *node);
uint32_t str_to_pid(const char *s);
void procfs_make_pid_ramfs_ephemeral(vfs_node_t *dir);
vfs_node_t *procfs_get_pid_dir(uint32_t pid);
vfs_node_t *procfs_pid_fd_finddir(vfs_node_t *node, char *name);
vfs_node_t *procfs_pid_fdinfo_finddir(vfs_node_t *node, char *name);
vfs_node_t *procfs_pid_mountinfo_open(vfs_node_t *metadata);
vfs_node_t *procfs_pid_ns_finddir(vfs_node_t *node, char *name);
vfs_node_t *procfs_task_finddir(vfs_node_t *node, char *name);

#endif /* FS_PSEUDO_PROCFS_INTERNAL_H */
