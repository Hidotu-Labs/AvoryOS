/* Shared by isr_user_fault.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_CPU_FAULT_ISR_USER_FAULT_INTERNAL_H
#define SRC_CPU_FAULT_ISR_USER_FAULT_INTERNAL_H

#include <ascension/cpu/isr.h>
#include "../isr/isr_internal.h"
#include "../../console/klog.h"
#include <ascension/mm/pmm.h>
#include <ascension/mm/vma.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/socket/socket.h>
#include <ascension/syscalls/syscall.h>
#include "../../apic/lapic_timer.h"
#include <ascension/fault/fault.h>
#include <ascension/cpu/features.h>
#include <ascension/cpu/ktrack.h>

void klog_rflags_decoded(uint64_t rflags);
bool klog_user_kaddr(uint64_t *pml4, uint64_t uaddr, uint64_t *kaddr_out);
void klog_resolve_fault_address(struct thread *current, uint64_t addr);
void klog_dump_ptr(struct thread *current, const char *reg_name,
                          uint64_t val);
void klog_uuid_fault_value(struct registers *regs);
void isr_report_vma_neighborhood(struct thread *current, uint64_t addr,
                                        uint64_t rsp);

#endif
