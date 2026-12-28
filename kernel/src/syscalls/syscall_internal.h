/* Shared by syscall.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SYSCALLS_SYSCALL_INTERNAL_H
#define SRC_SYSCALLS_SYSCALL_INTERNAL_H

#include <ascension/syscalls/syscall.h>
#include "../apic/lapic_timer.h"
#include <ascension/syscalls/sysdiag.h>
#include <ascension/syscalls/sys_ptrace.h>
#include "../console/klog.h"
#include <ascension/cpu/ktrack.h>
#include <ascension/cpu/msr.h>
#include "../lib/string.h"
#include "../lib/tsc.h"
#include <ascension/sched/cputime.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/seccomp.h>
#include <ascension/sched/pid_namespace.h>
#include "../smp/smp.h"
#include "arch/uaccess.h"
#include <stdint.h>

extern void syscall_entry(void);

void syscall_register_aio(void);
void syscall_register_timer(void);
void syscall_register_kcmp(void);

extern syscall_handler_t syscall_table[MAX_SYSCALL];
extern syscall_raw_handler_t raw_syscall_table[MAX_SYSCALL];
const char *syscall_get_name(uint64_t num);
bool syscall_log_allowed(const struct thread *t);

#endif
