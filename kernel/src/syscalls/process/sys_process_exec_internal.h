/* Shared by sys_process_exec.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SYSCALLS_PROCESS_SYS_PROCESS_EXEC_INTERNAL_H
#define SRC_SYSCALLS_PROCESS_SYS_PROCESS_EXEC_INTERNAL_H

#include <ascension/sched/capability.h>
// Process syscall implementation.
#include "../../acpi/acpi.h"
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/arch/x86_64/gdt.h>
#include <ascension/cpu/features.h>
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
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/namespace.h>
#include <ascension/sched/pid_namespace.h>
#include <ascension/sched/seccomp.h>
#include <ascension/sched/net_namespace.h>
#include <ascension/fs/mount_namespace.h>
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
#define EXEC_OWNED_MAX 16

struct exec_strings {
  char *arena;
  size_t used, cap;
  size_t ptr_bytes; /* argv/envp pointer slots, counted toward EXEC_ARG_MAX */
  void *owned[EXEC_OWNED_MAX];
  int nowned;
};

extern void mm_reset_mmap_state(struct thread *t);

void exec_close_cloexec(struct thread *t);
int exec_copy_user_vector(struct exec_strings *s, const char **user_vec,
                                 bool compat32, char ***out_vec,
                                 int *out_count);
bool exec_save_absolute_path(char *out, size_t capacity,
                                    const char *path, const char *cwd);

#endif
