/* Shared by sched_reap.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SCHED_CORE_SCHED_REAP_INTERNAL_H
#define SRC_SCHED_CORE_SCHED_REAP_INTERNAL_H

#include <ascension/mm/tlb_shootdown.h>
#include <ascension/sched/sched.h>
#include "../../lib/tsc.h"
#include <ascension/sched/sched_internal.h>
#include <ascension/sched/namespace.h>
#include <ascension/sched/seccomp.h>
#include <ascension/sched/pid_namespace.h>
#include <ascension/sched/net_namespace.h>
#include <ascension/sched/user_namespace.h>
#include <ascension/fs/mount_namespace.h>
#include "../../lib/string.h"
#include <ascension/sched/wait.h>
#include "hal/hal.h"
#include "../../apic/lapic.h"
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/cpu/fpu.h>
#include "../../drivers/storage/ahci.h"
#include <ascension/fs/procfs.h>
#include <ascension/fs/vfs.h>
#include <ascension/socket/epoll.h>
#include "lock/spinlock.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pcid.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include "smp/smp.h"

// Futex waiter records are stack-resident and must be detached before a
// forced-exit thread stack is released.
bool futex_remove_thread_waiters(struct thread *thread);

// Wakes poll()/waitid(P_PIDFD) waiters; see sys_process.c.
void pidfd_wake_waiters(void);
void pidfd_notify_exit(uint32_t pid);
void signal_notify_parent_exit(struct thread *child);

void sched_queue_reap(struct thread *t);
void sched_kick_reaper(void);
void sched_request_zombie_memory(void);

#endif
