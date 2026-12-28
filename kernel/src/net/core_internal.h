/* Shared by core.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_NET_CORE_INTERNAL_H
#define SRC_NET_CORE_INTERNAL_H

#include "net/core.h"
#include "apic/lapic_timer.h"
#include "console/klog.h"
#include "hal/hal.h"
#include "lib/string.h"
#include "lock/spinlock.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include "net/tcp.h"
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include "smp/smp.h"

extern uint32_t active_packets;
extern uint32_t queue_depth;
extern struct net_deferred_work *work_head, *work_tail;
extern uint32_t work_depth, work_running;
extern spinlock_t core_lock_impl;
extern wait_queue_t worker_wait;
extern bool core_ready;
void net_worker(void);
void net_timer_worker(void);

#endif
