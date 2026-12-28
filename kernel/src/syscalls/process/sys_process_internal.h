/* Shared by sys_process.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SYSCALLS_PROCESS_SYS_PROCESS_INTERNAL_H
#define SRC_SYSCALLS_PROCESS_SYS_PROCESS_INTERNAL_H

#include <ascension/mm/zram.h>
#include <ascension/sched/capability.h>
// Process identity, credentials, scheduling, and namespace syscalls.
#include "../../acpi/acpi.h"
#include "../../apic/lapic_timer.h"
#include "../../build_info.h"
#include "../../console/klog.h"
#include <ascension/arch/x86_64/gdt.h>
#include <ascension/cpu/fpu.h>
#include <ascension/cpu/msr.h>
#include "../../drivers/storage/ahci.h"
#include "../../drivers/storage/nvme.h"
#include "../../drivers/net/e1000.h"
#include "../../drivers/usb/xhci.h"
#include "../../drivers/timer/rtc.h"
#include "../../hal/hal.h"
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/numa.h>
#include <ascension/mm/pcid.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/tlb_shootdown.h>
#include <ascension/mm/vma.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/jobctl.h>
#include <ascension/sched/cputime.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/namespace.h>
#include <ascension/sched/pid_namespace.h>
#include <ascension/sched/seccomp.h>
#include <ascension/sched/net_namespace.h>
#include <ascension/sched/user_namespace.h>
#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/ext3/ext3.h>
#include <ascension/sched/wait.h>
#include "../../smp/smp.h"
#include <ascension/syscalls/sys_io_shared.h>
#include <ascension/syscalls/sys_process_internal.h>
#include <ascension/syscalls/syscall.h>
#include <ascension/syscalls/sysdiag.h>
#include "../../lib/tsc.h"
#include <stdint.h>
#include <stddef.h>
#ifdef LINUXKPI_LINUX_IMPORTED
#include <linuxkpi/native_pci.h>
#endif

/* Highest FIFO/RR priority a thread may take without CAP_SYS_NICE. Audio
 * servers need one, and FIFO/RR is only a strong nice value here, so it cannot
 * starve a CPU as it could on Linux, where the default is 0. */
#define RTPRIO_LIMIT 95

extern spinlock_t tid_lock;
extern struct thread *global_thread_list;
extern void sys_sync_all_open_files(void);

void process_mount_cleanup(struct mount_namespace **ns);
uint64_t sys_gettid(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                           uint64_t a4, uint64_t a5);
uint64_t sys_getpid(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                           uint64_t a4, uint64_t a5);
uint64_t sys_getcwd(uint64_t buf_ptr, uint64_t size, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_chdir(uint64_t path_ptr, uint64_t a1, uint64_t a2,
                          uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_sysinfo(uint64_t info_ptr, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_sethostname(uint64_t name_ptr, uint64_t len, uint64_t a2,
                                uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_setdomainname(uint64_t name_ptr, uint64_t len, uint64_t a2,
                                  uint64_t a3, uint64_t a4, uint64_t a5);
const char *uname_policy_sysname(struct thread *t);
uint64_t sys_uname(uint64_t buf_ptr, uint64_t a1, uint64_t a2,
                          uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_getcpu(uint64_t cpu_ptr, uint64_t node_ptr, uint64_t tcache,
                            uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_uptime(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                           uint64_t a4, uint64_t a5);
uint64_t sys_prctl(uint64_t option, uint64_t arg2, uint64_t arg3,
                          uint64_t arg4, uint64_t arg5, uint64_t a5);
uint64_t sys_umask(struct syscall_regs *regs);
uint64_t sys_getuid(struct syscall_regs *regs);
uint64_t sys_getgid(struct syscall_regs *regs);
uint64_t sys_geteuid(struct syscall_regs *regs);
uint64_t sys_getegid(struct syscall_regs *regs);
uint64_t sys_getresuid(struct syscall_regs *regs);
uint64_t sys_getresgid(struct syscall_regs *regs);
uint64_t sys_setresuid(struct syscall_regs *regs);
uint64_t sys_setresgid(struct syscall_regs *regs);
uint64_t sys_setuid(struct syscall_regs *regs);
uint64_t sys_setgid(struct syscall_regs *regs);
uint64_t sys_setreuid(struct syscall_regs *regs);
uint64_t sys_setregid(struct syscall_regs *regs);
uint64_t sys_setfsuid(struct syscall_regs *regs);
uint64_t sys_setfsgid(struct syscall_regs *regs);
uint64_t sys_getgroups(struct syscall_regs *regs);
uint64_t sys_setgroups(struct syscall_regs *regs);
uint64_t sys_getppid(struct syscall_regs *regs);
uint64_t sys_setpgid(struct syscall_regs *regs);
uint64_t sys_getpgid(uint64_t pid, uint64_t a1, uint64_t a2, uint64_t a3,
                            uint64_t a4, uint64_t a5);
uint64_t sys_getsid(uint64_t pid, uint64_t a1, uint64_t a2, uint64_t a3,
                           uint64_t a4, uint64_t a5);
uint64_t sys_getpgrp(struct syscall_regs *regs);
uint64_t sys_rseq(struct syscall_regs *regs);
uint64_t sys_setsid(struct syscall_regs *regs);
uint64_t sys_setitimer(uint64_t which, uint64_t new_value_ptr,
                              uint64_t old_value_ptr, uint64_t a3, uint64_t a4,
                              uint64_t a5);
uint64_t sys_alarm(uint64_t seconds, uint64_t a1, uint64_t a2,
                          uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_getrusage(uint64_t who, uint64_t usage_ptr, uint64_t a2,
                               uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_getrlimit(uint64_t resource_arg, uint64_t rlim_ptr,
                              uint64_t a2, uint64_t a3, uint64_t a4,
                              uint64_t a5);
uint64_t sys_prlimit64(struct syscall_regs *regs);
uint64_t sys_setrlimit(uint64_t resource_arg, uint64_t rlim_ptr,
                              uint64_t a2, uint64_t a3, uint64_t a4,
                              uint64_t a5);
uint64_t sys_membarrier(uint64_t cmd_arg, uint64_t flags, uint64_t a2,
                               uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_sched_yield(uint64_t a0, uint64_t a1, uint64_t a2,
                                uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_sched_setaffinity(uint64_t pid, uint64_t len,
                                      uint64_t user_mask_ptr, uint64_t a3,
                                      uint64_t a4, uint64_t a5);

#endif
