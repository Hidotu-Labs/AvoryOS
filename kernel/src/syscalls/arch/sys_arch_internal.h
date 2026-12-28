/* Shared by sys_arch.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SYSCALLS_ARCH_SYS_ARCH_INTERNAL_H
#define SRC_SYSCALLS_ARCH_SYS_ARCH_INTERNAL_H

#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/cpu/isr.h>
#include <ascension/cpu/msr.h>
#include "../../drivers/timer/rtc.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vma.h>
#include <ascension/mm/vmm.h>
#include "../../mm/vmm/vmm_internal.h"
#include <ascension/sched/capability.h>
#include <ascension/sched/cputime.h>
#include <ascension/sched/sched.h>
#include <ascension/syscalls/syscall.h>
#include "../../include/arch/uaccess.h"
#include <stdint.h>

uint64_t sys_arch_prctl(uint64_t code, uint64_t addr, uint64_t a2,
                               uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_clock_gettime(uint64_t clk_id, uint64_t tp_ptr, uint64_t a2,
                                  uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_clock_getres(uint64_t clk_id, uint64_t tp_ptr, uint64_t a2,
                                 uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_nanosleep(uint64_t req_ptr, uint64_t rem_ptr, uint64_t a2,
                              uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_clock_nanosleep(uint64_t clk_id, uint64_t flags,
                                    uint64_t req_ptr, uint64_t rem_ptr,
                                    uint64_t a4, uint64_t a5);
uint64_t sys_gettimeofday(uint64_t tv_ptr, uint64_t tz_ptr, uint64_t a2,
                                 uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_settimeofday(uint64_t tv_ptr, uint64_t tz_ptr, uint64_t a2,
                                 uint64_t a3, uint64_t a4, uint64_t a5);

#endif
