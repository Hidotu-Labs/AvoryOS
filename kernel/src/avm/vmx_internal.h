/* Shared by vmx.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_AVM_VMX_INTERNAL_H
#define SRC_AVM_VMX_INTERNAL_H

#include "vmx.h"
#include "../console/klog.h"
#include <ascension/cpu/msr.h>
#include "../hal/hal.h"
#include "../include/linux/errno.h"
#include "../lib/string.h"
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include "../smp/smp.h"
#include <ascension/sched/sched.h>
#include "../apic/lapic_timer.h"
#include "avm_internal.h"
#include "avm_cpuid.h"
#include "avm_irq.h"
#include "avm_ioeventfd.h"
#include "avm_lapic.h"
#include "avm_mmio.h"
#include "avm_msr.h"
#include "avm_smp.h"
#include "svm.h"
#include <stdint.h>
#define MSR_IA32_PAT 0x277u
#define MSR_IA32_FS_BASE 0xC0000100u
#define MSR_IA32_GS_BASE 0xC0000101u
#define MSR_IA32_SYSENTER_CS 0x174u
#define MSR_IA32_SYSENTER_ESP 0x175u
#define MSR_IA32_SYSENTER_EIP 0x176u
#define VMCS_ENTRY_CONTROL 0x00004012u
#define VMCS_CR0_MASK 0x00006000u
#define VMCS_CR4_MASK 0x00006002u
#define VMCS_CR0_SHADOW 0x00006004u
#define VMCS_CR4_SHADOW 0x00006006u
#define VMCS_ENTRY_INTR_INFO 0x00004016u
#define VMCS_GUEST_ES_SELECTOR 0x00000800u
#define VMCS_GUEST_CS_SELECTOR 0x00000802u
#define VMCS_GUEST_SS_SELECTOR 0x00000804u
#define VMCS_GUEST_DS_SELECTOR 0x00000806u
#define VMCS_GUEST_FS_SELECTOR 0x00000808u
#define VMCS_GUEST_GS_SELECTOR 0x0000080au
#define VMCS_GUEST_LDTR_SELECTOR 0x0000080cu
#define VMCS_GUEST_TR_SELECTOR 0x0000080eu
#define VMCS_GUEST_ES_LIMIT 0x00004800u
#define VMCS_GUEST_CS_LIMIT 0x00004802u
#define VMCS_GUEST_SS_LIMIT 0x00004804u
#define VMCS_GUEST_DS_LIMIT 0x00004806u
#define VMCS_GUEST_FS_LIMIT 0x00004808u
#define VMCS_GUEST_GS_LIMIT 0x0000480au
#define VMCS_GUEST_LDTR_LIMIT 0x0000480cu
#define VMCS_GUEST_TR_LIMIT 0x0000480eu
#define VMCS_GUEST_GDTR_LIMIT 0x00004810u
#define VMCS_GUEST_IDTR_LIMIT 0x00004812u
#define VMCS_GUEST_ES_AR 0x00004814u
#define VMCS_GUEST_CS_AR 0x00004816u
#define VMCS_GUEST_SS_AR 0x00004818u
#define VMCS_GUEST_DS_AR 0x0000481au
#define VMCS_GUEST_FS_AR 0x0000481cu
#define VMCS_GUEST_GS_AR 0x0000481eu
#define VMCS_GUEST_LDTR_AR 0x00004820u
#define VMCS_GUEST_TR_AR 0x00004822u
#define VMCS_GUEST_ES_BASE 0x00006806u
#define VMCS_GUEST_CS_BASE 0x00006808u
#define VMCS_GUEST_SS_BASE 0x0000680au
#define VMCS_GUEST_DS_BASE 0x0000680cu
#define VMCS_GUEST_FS_BASE 0x0000680eu
#define VMCS_GUEST_GS_BASE 0x00006810u
#define VMCS_GUEST_LDTR_BASE 0x00006812u
#define VMCS_GUEST_TR_BASE 0x00006814u
#define VMCS_GUEST_GDTR_BASE 0x00006816u
#define VMCS_GUEST_IDTR_BASE 0x00006818u
#define VMCS_GUEST_RSP 0x0000681cu
#define VMCS_GUEST_RIP 0x0000681eu
#define VMCS_GUEST_RFLAGS 0x00006820u
#define VMCS_GUEST_CR0 0x00006800u
#define VMCS_GUEST_CR3 0x00006802u
#define VMCS_GUEST_CR4 0x00006804u
#define VMCS_GUEST_EFER 0x00002806u

extern int vmx_run_vcpu(uint64_t vmcs_pa, struct kvm_regs *gprs,
                        bool resume);
extern void vmx_vmexit_stub(void);

int vmx_cpu_enable(void);
bool vmx_vmcs_setup(struct avm_vcpu *vcpu);
bool vmx_ept_invalidate(struct avm_vm *vm);

static inline bool vmx_vmptrld(uint64_t pa) {
  uint8_t failed;
  uint64_t operand = pa;
  __asm__ volatile("vmptrld %1\n\tsetna %0"
                   : "=qm"(failed)
                   : "m"(operand)
                   : "cc", "memory");
  return failed == 0;
}

static inline bool vmx_vmwrite(uint64_t field, uint64_t value) {
  uint8_t failed;
  __asm__ volatile("vmwrite %2, %1\n\tsetna %0"
                   : "=qm"(failed)
                   : "r"(field), "rm"(value)
                   : "cc", "memory");
  if (failed) {
    kprintf("%s", "[AVM] VMWRITE failed field=");
    kprintf("0x%016llX", (unsigned long long)field);
    kprintf("%s", " value=");
    kprintf("0x%016llX", (unsigned long long)value);
    kprintf("%s", "\n");
  }
  return failed == 0;
}

static inline bool vmx_vmread(uint64_t field, uint64_t *value) {
  uint8_t failed;
  __asm__ volatile("vmread %2, %0\n\tsetna %1"
                   : "=r"(*value), "=&qm"(failed)
                   : "r"(field)
                   : "cc", "memory");
  return failed == 0;
}

#endif
