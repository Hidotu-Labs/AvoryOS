/* Shared by sys_process_clone.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SYSCALLS_PROCESS_SYS_PROCESS_CLONE_INTERNAL_H
#define SRC_SYSCALLS_PROCESS_SYS_PROCESS_CLONE_INTERNAL_H

#include <ascension/sched/capability.h>
// Process syscall implementation.
#include "../../acpi/acpi.h"
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/arch/x86_64/gdt.h>
#include <ascension/cpu/fpu.h>
#include <ascension/cpu/msr.h>
#include "../../drivers/storage/nvme.h"
#include "../../drivers/net/e1000.h"
#include "../../drivers/timer/rtc.h"
#include "../../hal/hal.h"
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/numa.h>
#include <ascension/mm/pcid.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vma.h>
#include <ascension/mm/tlb_shootdown.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/namespace.h>
#include <ascension/sched/pid_namespace.h>
#include <ascension/sched/seccomp.h>
#include <ascension/sched/net_namespace.h>
#include <ascension/sched/user_namespace.h>
#include <ascension/fs/cgroupfs.h>
#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/tmpfs.h>
#include <ascension/sched/wait.h>
#include "../../smp/smp.h"
#include <ascension/syscalls/sys_io_shared.h>
#include <ascension/syscalls/sys_ptrace.h>
#include <ascension/syscalls/syscall.h>
#include <ascension/syscalls/sysdiag.h>
#include "../../lib/tsc.h"
#include <stdint.h>
#include <stddef.h>
#ifdef LINUXKPI_LINUX_IMPORTED
#include <linuxkpi/native_pci.h>
#endif
#include <ascension/syscalls/sys_process_internal.h>

extern void fork_return_to_userspace(struct syscall_regs *regs)
    __attribute__((noreturn));

int process_namespace_inherit(struct thread *child, struct thread *parent,
                                      struct mount_namespace *mount,
                                      struct pid_namespace *pid, uint64_t flags);
void process_inherit_scheduler(struct thread *child,
                                       const struct thread *parent);
void vfork_wait_for_child(struct thread *parent);
void fork_child_entry(void);
void fork_unlock(uint64_t *pml4, struct mm_struct *mm, bool threaded);
uint64_t fork_lock_and_clone(uint64_t *pml4, struct mm_struct *mm,
                                    bool *threaded);
void mm_copy_program_identity(struct mm_struct *child,
                                     const struct mm_struct *parent);
uint64_t sys_fork(struct syscall_regs *regs);

#endif
