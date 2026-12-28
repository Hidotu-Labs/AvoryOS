/* Shared by svm.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_AVM_SVM_INTERNAL_H
#define SRC_AVM_SVM_INTERNAL_H

#include "svm.h"
#include "avm_cpuid.h"
#include "avm_ioeventfd.h"
#include "avm_irq.h"
#include "avm_lapic.h"
#include "avm_mmio.h"
#include "avm_msr.h"
#include "avm_smp.h"
#include "../apic/lapic_timer.h"
#include "../console/klog.h"
#include <ascension/sched/sched.h>
#include <ascension/cpu/features.h>
#include <ascension/cpu/msr.h>
#include "../hal/hal.h"
#include "../include/linux/errno.h"
#include "../lib/string.h"
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include "../smp/smp.h"

#define CR4_OSXSAVE (1ull << 18)

/* Where IN/OUT data sits inside the kvm_run page: past the fixed header and
 * the exit union. */
#define AVM_IO_DATA_OFFSET 2048

/* IOIO exit information. */
#define IOIO_IN (1ull << 0)
#define IOIO_STRING (1ull << 2)
#define IOIO_REP (1ull << 3)
#define IOIO_SIZE8 (1ull << 4)

#define VQ(v, off) (*(volatile uint64_t *)((uint8_t *)(v) + (off)))
#define VD(v, off) (*(volatile uint32_t *)((uint8_t *)(v) + (off)))
#define VW(v, off) (*(volatile uint16_t *)((uint8_t *)(v) + (off)))
#define VB(v, off) (*(volatile uint8_t *)((uint8_t *)(v) + (off)))

#define AVM_STR_ERROR (-1)
#define AVM_STR_IN_KERNEL 1

/* Implemented in svm_run.asm.  Interrupts must be off on entry. */
void svm_run_vcpu(uint64_t guest_vmcb_pa, uint64_t host_vmcb_pa,
                  struct kvm_regs *gprs);

extern uint64_t host_vmcb_pa[MAX_CPUS];
extern bool cpu_ready[MAX_CPUS];
bool svm_supported(void);
int svm_cpu_enable(void);
void state_in(struct avm_vcpu *vcpu);
int fill_string_io(struct avm_vcpu *vcpu, uint8_t *v, uint64_t info);
void handle_xsetbv(struct avm_vcpu *vcpu, uint8_t *v);
uint32_t avm_xsave_pages_needed(void);

static inline uint8_t *hhdm(uint64_t pa) {
  return (uint8_t *)(pa + pmm_get_hhdm_offset());
}

#endif
