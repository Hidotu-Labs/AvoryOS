#ifndef LINUXKPI_LINUX_COMPAT_H
#define LINUXKPI_LINUX_COMPAT_H

/* CONFIG_COMPAT is set only for the DRM ioctl converters and the files naming
 * them in their file_operations (kernel/GNUmakefile, DRM_COMPAT_*). They need
 * the pointer types below. The upstream header also pulls in the compat
 * syscall layer and task stack layout, which this kernel does not have. */
#ifdef CONFIG_COMPAT

#include <linux/types.h>
#include <linuxkpi/native_sched.h>

typedef u32 compat_uptr_t;
typedef s32 compat_int_t;
typedef u32 compat_uint_t;
typedef s32 compat_long_t;
typedef u32 compat_ulong_t;
typedef u32 compat_size_t;

static inline void __user *compat_ptr(compat_uptr_t uptr) {
  return (void __user *)(unsigned long)uptr;
}

static inline compat_uptr_t ptr_to_compat(void __user *uptr) {
  return (u32)(unsigned long)uptr;
}

#define in_compat_syscall linuxkpi_current_is_compat32

#else
#include_next <linux/compat.h>
#endif

#endif
