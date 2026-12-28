/* Shared by sysdiag.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SYSCALLS_DIAGNOSTICS_SYSDIAG_INTERNAL_H
#define SRC_SYSCALLS_DIAGNOSTICS_SYSDIAG_INTERNAL_H

#include <ascension/syscalls/sysdiag.h>
#include <ascension/syscalls/sys_io_shared.h>
#include <ascension/syscalls/syscall.h>
#include "arch/uaccess.h"
#include <stdarg.h>
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include "../../drivers/serial.h"
#include <ascension/fs/vfs.h>
#include "../../lib/string.h"
#include "../../lock/spinlock.h"
#include <ascension/mm/vma.h>
#include <ascension/sched/sched.h>
#include "../../smp/smp.h"
#include <ascension/socket/socket.h>
#include <stdbool.h>
#include <stdint.h>

/*
 * Repeat filter for syscall errors.  Every key is reported (and its path
 * captured) the first time it is seen; after that a repeat only needs its
 * count.  Hot benign errors (ld.so search-path ENOENT, readlink EINVAL,
 * non-blocking EAGAIN) reached 600k+ per desktop boot, each paying severity
 * classification, two global-lock attempts and two strcmp scans of the key
 * table.  A published key is answered here lock-free with one atomic add;
 * the report folds those repeats back into the key's count.
 */
#define SYSDIAG_SEEN_SLOTS 1024

extern spinlock_t g_sysdiag_lock;
extern sysdiag_syscall_entry_t g_syscall_misses[SYSDIAG_MAX_SYSCALL_MISSES];
extern size_t g_syscall_miss_count;
extern uint64_t g_syscall_miss_total_calls;
extern sysdiag_ioctl_entry_t g_ioctl_misses[SYSDIAG_MAX_IOCTL_MISSES];
extern size_t g_ioctl_miss_count;
extern uint64_t g_ioctl_miss_total_calls;
extern sysdiag_feature_entry_t g_feature_misses[SYSDIAG_MAX_FEATURE_MISSES];
extern size_t g_feature_miss_count;
extern sysdiag_fs_entry_t g_fs_misses[SYSDIAG_MAX_FS_MISSES];
extern size_t g_fs_miss_count;
extern uint64_t g_fs_miss_total_calls;
extern sysdiag_syscall_error_t g_syscall_errors[SYSDIAG_MAX_SYSCALL_ERRORS];
extern size_t g_syscall_error_count;
extern uint64_t g_syscall_error_total_calls;
extern uint64_t g_seen_sig[SYSDIAG_SEEN_SLOTS];
extern uint64_t g_seen_repeats[SYSDIAG_SEEN_SLOTS];
extern uint64_t g_seen_total;
extern uint64_t g_syscall_error_evictions;
const char *sysdiag_lookup_errno_name(int64_t err);

static inline uint64_t sysdiag_err_sig(uint64_t num, int64_t err, const char *comm) {
  uint64_t h = 1469598103934665603ULL;
  for (const char *c = comm; *c; c++)
    h = (h ^ (uint8_t)*c) * 1099511628211ULL;
  h ^= num * 0x9E3779B97F4A7C15ULL;
  h ^= (uint64_t)err * 0xC2B2AE3D27D4EB4FULL;
  return h | 1; // 0 marks an empty slot
}

static inline uint32_t sysdiag_seen_slot(uint64_t sig) {
  return (uint32_t)(sig >> 32) & (SYSDIAG_SEEN_SLOTS - 1);
}

#endif
