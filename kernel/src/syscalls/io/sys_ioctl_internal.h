/* Shared by sys_ioctl.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SYSCALLS_IO_SYS_IOCTL_INTERNAL_H
#define SRC_SYSCALLS_IO_SYS_IOCTL_INTERNAL_H

#include "../../console/klog.h"
#include <ascension/cpu/features.h>
#include "../../fb/framebuffer.h"
#include "../../drivers/pty.h"
#include "../../font/font.h"
#include <ascension/fs/vfs.h>
#include <ascension/fs/fat.h>
#include "arch/uaccess.h"
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/jobctl.h>
#include <ascension/sched/pid_namespace.h>
#include <ascension/syscalls/sys_io_shared.h>
#include <ascension/syscalls/syscall.h>
#include <ascension/syscalls/sysdiag.h>
#include <stdint.h>

extern struct termios console_termios;
extern uint32_t console_foreground_pgid;
void ioctl_log_unhandled(struct thread *thread, uint64_t fd,
                                uint32_t request, uint64_t arg,
                                vfs_node_t *node, bool handler_called);

#endif
