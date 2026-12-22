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

#define CPUID_1_ECX_VMX (1u << 5)

#define MSR_IA32_FEATURE_CONTROL 0x3Au
#define FEATURE_CONTROL_LOCK (1ull << 0)
#define FEATURE_CONTROL_VMX_OUTSIDE_SMX (1ull << 2)

#define MSR_IA32_VMX_BASIC 0x480u
#define MSR_IA32_VMX_PROCBASED_CTLS 0x482u
#define MSR_IA32_VMX_CR0_FIXED0 0x486u
#define MSR_IA32_VMX_CR0_FIXED1 0x487u
#define MSR_IA32_VMX_CR4_FIXED0 0x488u
#define MSR_IA32_VMX_CR4_FIXED1 0x489u
#define MSR_IA32_VMX_TRUE_PROCBASED_CTLS 0x48Eu
#define MSR_IA32_VMX_PROCBASED_CTLS2 0x48Bu
#define MSR_IA32_VMX_EPT_VPID_CAP 0x48Cu
#define VMX_BASIC_REVISION(value) ((uint32_t)(value) & 0x7FFFFFFFu)

#define VMX_BASIC_REGION_SIZE(value) (((value) >> 32) & 0x1FFFu)
#define VMX_BASIC_MEMORY_TYPE(value) (((value) >> 50) & 0xFu)
#define VMX_BASIC_32BIT_PHYSICAL_ADDRESS (1ull << 48)
#define VMX_BASIC_TRUE_CONTROLS (1ull << 55)

#define VMX_PRIMARY_SECONDARY_CONTROLS (1u << 31)
#define VMX_PROC_MSR_BITMAPS (1u << 28)
#define VMX_PROC_IO_BITMAPS (1u << 25)
#define VMX_SECONDARY_EPT (1u << 1)
#define VMX_SECONDARY_UNRESTRICTED_GUEST (1u << 7)
#define CR4_VMXE (1ull << 13)
#define CR0_PE (1ull << 0)
#define CR0_PG (1ull << 31)
#define CR0_UNRESTRICTED_GUEST_RELAXED (CR0_PE | CR0_PG)

#define EPT_CAP_WALK_LENGTH_4 (1ull << 6)
#define EPT_CAP_MEMORY_TYPE_WB (1ull << 14)
#define EPT_CAP_INVEPT (1ull << 20)
#define EPT_CAP_INVEPT_SINGLE_CONTEXT (1ull << 25)
#define EPT_CAP_INVEPT_ALL_CONTEXTS (1ull << 26)

struct vmx_cpu_state {
  uint64_t vmxon_pa;
  uint64_t restore_cr0_mask;
  uint64_t restore_cr4_mask;
  bool active;
};

static struct vmx_cpu_state vmx_cpus[MAX_CPUS];

static inline void vmx_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t *a,
                             uint32_t *b, uint32_t *c, uint32_t *d) {
  __asm__ volatile("cpuid"
                   : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                   : "a"(leaf), "c"(subleaf));
}

static bool vmx_controls_allow(uint64_t capability, uint32_t bits) {
  return ((uint32_t)(capability >> 32) & bits) == bits;
}

static bool vmx_on(uint64_t region_pa, uint8_t *carry, uint8_t *zero) {
  uint64_t operand = region_pa;
  __asm__ volatile("vmxon %2\n\tsetc %0\n\tsetz %1"
                   : "=qm"(*carry), "=qm"(*zero)
                   : "m"(operand)
                   : "cc", "memory");
  return *carry == 0 && *zero == 0;
}

static bool vmx_off(void) {
  uint8_t failed;
  __asm__ volatile("vmxoff\n\tsetna %0"
                   : "=qm"(failed)
                   :
                   : "cc", "memory");
  return failed == 0;
}

int vmx_cpu_enable(void) {
  hal_irq_state_t flags = hal_irq_save();
  uint32_t cpu = cpu_get_current()->cpu_id;
  if (cpu >= MAX_CPUS) {
    hal_irq_restore(flags);
    return -EINVAL;
  }
  if (vmx_cpus[cpu].active) {
    hal_irq_restore(flags);
    return 0;
  }
  if (!vmx_prerequisites_supported()) {
    hal_irq_restore(flags);
    return -EOPNOTSUPP;
  }

  uint64_t region_pa = (uint64_t)pmm_alloc();
  if (!region_pa) {
    hal_irq_restore(flags);
    return -ENOMEM;
  }
  uint64_t region_va = region_pa + pmm_get_hhdm_offset();
  if (!vmm_map_page(vmm_get_active_pml4(), region_va, region_pa,
                    PAGE_FLAG_PRESENT | PAGE_FLAG_RW)) {
    pmm_free((void *)region_pa);
    hal_irq_restore(flags);
    return -ENOMEM;
  }

  uint64_t basic = rdmsr(MSR_IA32_VMX_BASIC);
  uint8_t *region = (uint8_t *)region_va;
  memset(region, 0, 4096);
  *(uint32_t *)region = VMX_BASIC_REVISION(basic);

  uint64_t cr0_fixed0 = rdmsr(MSR_IA32_VMX_CR0_FIXED0);
  uint64_t cr0_fixed1 = rdmsr(MSR_IA32_VMX_CR0_FIXED1);
  uint64_t cr4_fixed0 = rdmsr(MSR_IA32_VMX_CR4_FIXED0);
  uint64_t cr4_fixed1 = rdmsr(MSR_IA32_VMX_CR4_FIXED1);
  uint64_t cr0, cr4;
  __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
  __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
  uint64_t vmx_cr0 = cr0 | cr0_fixed0;
  uint64_t vmx_cr4 = cr4 | cr4_fixed0 | CR4_VMXE;
  if ((vmx_cr0 & ~cr0_fixed1) || (vmx_cr4 & ~cr4_fixed1)) {
    pmm_free((void *)region_pa);
    hal_irq_restore(flags);
    return -EOPNOTSUPP;
  }
  uint64_t restore_cr0_mask = cr0_fixed0 & ~cr0;
  uint64_t restore_cr4_mask = (cr4_fixed0 | CR4_VMXE) & ~cr4;
  __asm__ volatile("mov %0, %%cr0" : : "r"(vmx_cr0) : "memory");
  __asm__ volatile("mov %0, %%cr4" : : "r"(vmx_cr4) : "memory");

  uint8_t vmxon_carry = 0, vmxon_zero = 0;
  if (!vmx_on(region_pa,
              &vmxon_carry, &vmxon_zero)) {
    kprintf("%s", "[AVM] VMXON failed on CPU=");
    kprintf("%llu", (unsigned long long)cpu);
    kprintf("%s", " basic=");
    kprintf("0x%016llX", (unsigned long long)basic);
    kprintf("%s", " cr4=");
    kprintf("0x%016llX", (unsigned long long)vmx_cr4);
    kprintf("%s", " region_pa=");
    kprintf("0x%016llX", (unsigned long long)region_pa);
    kprintf("%s", " cf=");
    kprintf("%llu", (unsigned long long)vmxon_carry);
    kprintf("%s", " zf=");
    kprintf("%llu", (unsigned long long)vmxon_zero);
    kprintf("%s", " translated=");
    kprintf("0x%016llX", (unsigned long long)
            vmm_virt_to_phys(vmm_get_active_pml4(),
                             region_pa + pmm_get_hhdm_offset()));
    uint64_t *leaf =
        vmm_get_leaf_entry_ptr(vmm_get_active_pml4(),
                               region_pa + pmm_get_hhdm_offset());
    kprintf("%s", " pte=");
    kprintf("0x%016llX", (unsigned long long)(leaf ? *leaf : ~0ull));
    kprintf("%s", "\n");
    cr0 &= ~restore_cr0_mask;
    cr4 &= ~restore_cr4_mask;
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0) : "memory");
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr4) : "memory");
    pmm_free((void *)region_pa);
    hal_irq_restore(flags);
    return -EIO;
  }

  vmx_cpus[cpu].vmxon_pa = region_pa;
  vmx_cpus[cpu].restore_cr0_mask = restore_cr0_mask;
  vmx_cpus[cpu].restore_cr4_mask = restore_cr4_mask;
  vmx_cpus[cpu].active = true;
  hal_irq_restore(flags);
  return 0;
}

int vmx_cpu_disable(void) {
  hal_irq_state_t flags = hal_irq_save();
  uint32_t cpu = cpu_get_current()->cpu_id;
  if (cpu >= MAX_CPUS) {
    hal_irq_restore(flags);
    return -EINVAL;
  }
  struct vmx_cpu_state *state = &vmx_cpus[cpu];
  if (!state->active) {
    hal_irq_restore(flags);
    return 0;
  }
  if (!vmx_off()) {
    hal_irq_restore(flags);
    return -EIO;
  }

  uint64_t cr0, cr4;
  __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
  __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
  cr0 &= ~state->restore_cr0_mask;
  cr4 &= ~state->restore_cr4_mask;
  __asm__ volatile("mov %0, %%cr0" : : "r"(cr0) : "memory");
  __asm__ volatile("mov %0, %%cr4" : : "r"(cr4) : "memory");
  pmm_free((void *)state->vmxon_pa);
  memset(state, 0, sizeof(*state));
  hal_irq_restore(flags);
  return 0;
}

bool vmx_prerequisites_supported(void) {
  uint32_t max_leaf, b, c, d;
  vmx_cpuid(0, 0, &max_leaf, &b, &c, &d);
  if (max_leaf < 1) {
    kprintf("%s", "[AVM] VMX unavailable: CPUID leaf 1 is absent\n");
    return false;
  }

  uint32_t a;
  vmx_cpuid(1, 0, &a, &b, &c, &d);
  if (!(c & CPUID_1_ECX_VMX)) {
    kprintf("%s", "[AVM] VMX unavailable: CPUID does not report VMX\n");
    return false;
  }

  /* IA32_FEATURE_CONTROL is only accessed after CPUID has confirmed VMX. */
  uint64_t feature_control = rdmsr(MSR_IA32_FEATURE_CONTROL);
  if ((feature_control & (FEATURE_CONTROL_LOCK |
                          FEATURE_CONTROL_VMX_OUTSIDE_SMX)) !=
      (FEATURE_CONTROL_LOCK | FEATURE_CONTROL_VMX_OUTSIDE_SMX)) {
    kprintf("%s", "[AVM] VMX unavailable: feature-control is unlocked or "
                  "VMX outside SMX is disabled\n");
    return false;
  }

  uint64_t cr0_fixed0 = rdmsr(MSR_IA32_VMX_CR0_FIXED0);
  uint64_t cr0_fixed1 = rdmsr(MSR_IA32_VMX_CR0_FIXED1);
  uint64_t cr4_fixed0 = rdmsr(MSR_IA32_VMX_CR4_FIXED0);
  uint64_t cr4_fixed1 = rdmsr(MSR_IA32_VMX_CR4_FIXED1);
  uint64_t cr0, cr4;
  __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
  __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
  uint64_t vmx_cr0 = cr0 | cr0_fixed0;
  uint64_t vmx_cr4 = cr4 | cr4_fixed0 | CR4_VMXE;
  if ((vmx_cr0 & ~cr0_fixed1) || (vmx_cr4 & ~cr4_fixed1)) {
    kprintf("%s", "[AVM] VMX unavailable: current CR0/CR4 state violates "
                  "VMX fixed-bit requirements\n");
    kprintf("%s", "[AVM]   CR0=");
    kprintf("0x%016llX", (unsigned long long)cr0);
    kprintf("%s", " fixed0=");
    kprintf("0x%016llX", (unsigned long long)cr0_fixed0);
    kprintf("%s", " fixed1=");
    kprintf("0x%016llX", (unsigned long long)cr0_fixed1);
    kprintf("%s", "\n[AVM]   CR4=");
    kprintf("0x%016llX", (unsigned long long)cr4);
    kprintf("%s", " VMXE=");
    kprintf("0x%016llX", (unsigned long long)vmx_cr4);
    kprintf("%s", " fixed0=");
    kprintf("0x%016llX", (unsigned long long)cr4_fixed0);
    kprintf("%s", " fixed1=");
    kprintf("0x%016llX", (unsigned long long)cr4_fixed1);
    kprintf("%s", "\n");
    return false;
  }

  uint64_t basic = rdmsr(MSR_IA32_VMX_BASIC);
  uint32_t vmcs_size = (uint32_t)VMX_BASIC_REGION_SIZE(basic);
  uint32_t memory_type = (uint32_t)VMX_BASIC_MEMORY_TYPE(basic);
  if (!vmcs_size || vmcs_size > 4096 || memory_type != 6 ||
      (basic & VMX_BASIC_32BIT_PHYSICAL_ADDRESS)) {
    kprintf("%s", "[AVM] VMX unavailable: unusable VMCS size, memory type, "
                  "or physical-address constraint\n");
    return false;
  }

  uint32_t primary_msr = (basic & VMX_BASIC_TRUE_CONTROLS)
                             ? MSR_IA32_VMX_TRUE_PROCBASED_CTLS
                             : MSR_IA32_VMX_PROCBASED_CTLS;
  uint64_t primary = rdmsr(primary_msr);
  uint32_t required_primary = VMX_PRIMARY_SECONDARY_CONTROLS |
                              VMX_PROC_MSR_BITMAPS | VMX_PROC_IO_BITMAPS;
  if (!vmx_controls_allow(primary, required_primary)) {
    kprintf("%s", "[AVM] VMX unavailable: secondary, MSR-bitmap, or "
                  "I/O-bitmap controls cannot be enabled\n");
    return false;
  }

  uint64_t secondary = rdmsr(MSR_IA32_VMX_PROCBASED_CTLS2);
  uint32_t required_secondary =
      VMX_SECONDARY_EPT | VMX_SECONDARY_UNRESTRICTED_GUEST;
  if (!vmx_controls_allow(secondary, required_secondary)) {
    kprintf("%s", "[AVM] VMX unavailable: EPT or unrestricted guest is "
                  "unsupported\n");
    return false;
  }

  uint64_t ept_vpid = rdmsr(MSR_IA32_VMX_EPT_VPID_CAP);
  uint64_t required_ept = EPT_CAP_WALK_LENGTH_4 |
                          EPT_CAP_MEMORY_TYPE_WB |
                          EPT_CAP_INVEPT;
  if ((ept_vpid & required_ept) != required_ept ||
      !(ept_vpid & EPT_CAP_INVEPT_SINGLE_CONTEXT)) {
    kprintf("%s", "[AVM] VMX unavailable: required EPT walk, WB, or INVEPT "
                  "capability is absent\n");
    return false;
  }

  kprintf("%s", "[AVM] VMX/EPT prerequisites verified; VMX execution backend "
                "is available\n");
  return true;
}

#define MSR_IA32_VMX_PINBASED_CTLS 0x481u
#define MSR_IA32_VMX_EXIT_CTLS 0x483u
#define MSR_IA32_VMX_ENTRY_CTLS 0x484u
#define MSR_IA32_VMX_TRUE_PINBASED_CTLS 0x48Du
#define MSR_IA32_VMX_TRUE_EXIT_CTLS 0x48Fu
#define MSR_IA32_VMX_TRUE_ENTRY_CTLS 0x490u
#define MSR_IA32_PAT 0x277u
#define MSR_IA32_EFER 0xC0000080u
#define MSR_IA32_FS_BASE 0xC0000100u
#define MSR_IA32_GS_BASE 0xC0000101u
#define MSR_IA32_KERNEL_GS_BASE 0xC0000102u
#define MSR_IA32_SYSENTER_CS 0x174u
#define MSR_IA32_SYSENTER_ESP 0x175u
#define MSR_IA32_SYSENTER_EIP 0x176u
#define MSR_STAR 0xC0000081u
#define MSR_LSTAR 0xC0000082u
#define MSR_CSTAR 0xC0000083u
#define MSR_SFMASK 0xC0000084u

#define VMX_PIN_EXT_INTR  (1u << 0)
#define VMX_PIN_NMI_EXIT  (1u << 3)
#define VMX_EXIT_HOST_64  (1u << 9)
#define VMX_EXIT_ACK_INTR (1u << 15)
#define VMX_EXIT_SAVE_EFER (1u << 20)
#define VMX_EXIT_LOAD_EFER (1u << 21)
#define VMX_EXIT_SAVE_PAT (1u << 18)
#define VMX_EXIT_LOAD_PAT (1u << 19)
#define VMX_ENTRY_IA32E (1u << 9)
#define VMX_ENTRY_LOAD_EFER (1u << 15)
#define VMX_ENTRY_LOAD_PAT (1u << 14)
#define VMX_PROC_HLT_EXIT (1u << 7)
#define VMX_PROC_SECONDARY VMX_PRIMARY_SECONDARY_CONTROLS
#define VMX_PROC_CR3_LOAD (1u << 15)
#define VMX_PROC_CR3_STORE (1u << 16)

#define VMCS_PIN_CONTROL 0x00004000u
#define VMCS_PROC_CONTROL 0x00004002u
#define VMCS_EXIT_CONTROL 0x0000400cu
#define VMCS_ENTRY_CONTROL 0x00004012u
#define VMCS_CR0_MASK 0x00006000u
#define VMCS_CR4_MASK 0x00006002u
#define VMCS_CR0_SHADOW 0x00006004u
#define VMCS_CR4_SHADOW 0x00006006u
#define VMCS_EXCEPTION_BITMAP 0x00004004u
#define VMCS_IO_BITMAP_A 0x00002000u
#define VMCS_IO_BITMAP_B 0x00002002u
#define VMCS_MSR_BITMAP 0x00002004u
#define VMCS_EPT_POINTER 0x0000201au
#define VMCS_ENTRY_INTR_INFO 0x00004016u
#define VMCS_ENTRY_EXCEPTION_ERROR 0x00004018u
#define VMCS_ENTRY_INSTRUCTION_LEN 0x0000401au
#define VMCS_SECONDARY_CONTROL 0x0000401eu
#define VMCS_EXIT_REASON 0x00004402u
#define VMCS_EXIT_INTR_INFO 0x00004404u
#define VMCS_EXIT_INTR_ERROR 0x00004406u
#define VMCS_EXIT_QUALIFICATION 0x00006400u
#define VMCS_EXIT_INSTRUCTION_LEN 0x0000440cu
#define VMCS_VM_INSTRUCTION_ERROR 0x00004400u
#define VMCS_GUEST_PHYSICAL_ADDRESS 0x00002400u
#define VMCS_GUEST_ES_SELECTOR 0x00000800u
#define VMCS_GUEST_CS_SELECTOR 0x00000802u
#define VMCS_GUEST_SS_SELECTOR 0x00000804u
#define VMCS_GUEST_DS_SELECTOR 0x00000806u
#define VMCS_GUEST_FS_SELECTOR 0x00000808u
#define VMCS_GUEST_GS_SELECTOR 0x0000080au
#define VMCS_GUEST_LDTR_SELECTOR 0x0000080cu
#define VMCS_GUEST_TR_SELECTOR 0x0000080eu
#define VMCS_HOST_ES_SELECTOR 0x00000c00u
#define VMCS_HOST_CS_SELECTOR 0x00000c02u
#define VMCS_HOST_SS_SELECTOR 0x00000c04u
#define VMCS_HOST_DS_SELECTOR 0x00000c06u
#define VMCS_HOST_FS_SELECTOR 0x00000c08u
#define VMCS_HOST_GS_SELECTOR 0x00000c0au
#define VMCS_HOST_TR_SELECTOR 0x00000c0cu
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
#define VMCS_GUEST_INTERRUPTIBILITY 0x00004824u
#define VMCS_GUEST_ACTIVITY 0x00004826u
#define VMCS_GUEST_SYSENTER_CS 0x0000482au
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
#define VMCS_GUEST_DR7 0x0000681au
#define VMCS_GUEST_RSP 0x0000681cu
#define VMCS_GUEST_RIP 0x0000681eu
#define VMCS_GUEST_RFLAGS 0x00006820u
#define VMCS_GUEST_PENDING_DBG 0x00006822u
#define VMCS_GUEST_SYSENTER_ESP 0x00006824u
#define VMCS_GUEST_SYSENTER_EIP 0x00006826u
#define VMCS_GUEST_CR0 0x00006800u
#define VMCS_GUEST_CR3 0x00006802u
#define VMCS_GUEST_CR4 0x00006804u
#define VMCS_GUEST_DEBUGCTL 0x00002802u
#define VMCS_GUEST_PAT 0x00002804u
#define VMCS_GUEST_EFER 0x00002806u
#define VMCS_HOST_FS_BASE 0x00006c06u
#define VMCS_HOST_GS_BASE 0x00006c08u
#define VMCS_HOST_TR_BASE 0x00006c0au
#define VMCS_HOST_GDTR_BASE 0x00006c0cu
#define VMCS_HOST_IDTR_BASE 0x00006c0eu
#define VMCS_HOST_SYSENTER_ESP 0x00006c10u
#define VMCS_HOST_SYSENTER_EIP 0x00006c12u
#define VMCS_HOST_SYSENTER_CS 0x00004c00u
#define VMCS_HOST_CR0 0x00006c00u
#define VMCS_HOST_CR3 0x00006c02u
#define VMCS_HOST_CR4 0x00006c04u
#define VMCS_HOST_PAT 0x00002c00u
#define VMCS_HOST_EFER 0x00002c02u
#define VMCS_HOST_RSP 0x00006c14u
#define VMCS_HOST_RIP 0x00006c16u
#define VMCS_LINK_POINTER 0x00002800u

#define VMX_EXIT_EXTERNAL_INTERRUPT 1u
#define VMX_EXIT_TRIPLE_FAULT 2u
#define VMX_EXIT_CPUID 10u
#define VMX_EXIT_HLT 12u
#define VMX_EXIT_VMCALL 18u
#define VMX_EXIT_CR_ACCESS 28u
#define VMX_EXIT_IO_INSTRUCTION 30u
#define VMX_EXIT_MSR_READ 31u
#define VMX_EXIT_MSR_WRITE 32u
#define VMX_EXIT_EPT_VIOLATION 48u
#define VMX_EXIT_EPT_MISCONFIG 49u
#define VMX_EXIT_EXCEPTION 0u

extern int vmx_run_vcpu(uint64_t vmcs_pa, struct kvm_regs *gprs,
                        bool resume);
extern void vmx_vmexit_stub(void);

static inline bool vmx_vmclear(uint64_t pa) {
  uint8_t failed;
  uint64_t operand = pa;
  __asm__ volatile("vmclear %1\n\tsetna %0"
                   : "=qm"(failed)
                   : "m"(operand)
                   : "cc", "memory");
  return failed == 0;
}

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

static uint32_t vmx_control_value(uint32_t msr, uint32_t desired,
                                  uint32_t true_msr) {
  uint64_t cap = rdmsr(msr);
  if (true_msr && rdmsr(MSR_IA32_VMX_BASIC) & VMX_BASIC_TRUE_CONTROLS)
    cap = rdmsr(true_msr);
  uint32_t fixed0 = (uint32_t)cap;
  uint32_t fixed1 = (uint32_t)(cap >> 32);
  return (desired & fixed1) | fixed0;
}

static uint32_t vmx_segment_ar(const struct kvm_segment *s) {
  if (s->unusable || !s->present)
    return 1u << 16;
  return (uint32_t)(s->type & 0xf) |
         ((uint32_t)s->s << 4) |
         ((uint32_t)s->dpl << 5) |
         ((uint32_t)s->present << 7) |
         ((uint32_t)s->avl << 12) |
         ((uint32_t)s->l << 13) |
         ((uint32_t)s->db << 14) |
         ((uint32_t)s->g << 15);
}

static void vmx_write_segment(uint32_t sel, uint32_t limit, uint32_t ar,
                              uint64_t base, uint32_t sel_field,
                              uint32_t limit_field, uint32_t ar_field,
                              uint32_t base_field) {
  vmx_vmwrite(sel_field, sel);
  vmx_vmwrite(limit_field, limit);
  vmx_vmwrite(ar_field, ar);
  vmx_vmwrite(base_field, base);
}

static uint64_t vmx_host_tr_base(uint16_t tr) {
  struct __attribute__((packed)) {
    uint16_t limit;
    uint64_t base;
  } gdtr;
  __asm__ volatile("sgdt %0" : "=m"(gdtr));
  if (!gdtr.base)
    return 0;
  uint64_t *gdt = (uint64_t *)(gdtr.base);
  unsigned index = tr >> 3;
  uint64_t lo = gdt[index];
  uint64_t hi = gdt[index + 1];
  uint64_t base = ((lo >> 16) & 0xffffull) |
                  (((lo >> 32) & 0xffull) << 16) |
                  (((lo >> 56) & 0xffull) << 24) |
                  ((hi & 0xffffffffull) << 32);
  return base;
}

static void vmx_host_state(void) {
  uint64_t cr0, cr2, cr3, cr4, rflags;
  (void)cr2;
  __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
  __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
  __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
  __asm__ volatile("pushfq; pop %0" : "=r"(rflags));
  (void)rflags;

  uint16_t cs, ss, ds, es, fs, gs, tr;
  __asm__ volatile("mov %%cs, %0" : "=r"(cs));
  __asm__ volatile("mov %%ss, %0" : "=r"(ss));
  __asm__ volatile("mov %%ds, %0" : "=r"(ds));
  __asm__ volatile("mov %%es, %0" : "=r"(es));
  __asm__ volatile("mov %%fs, %0" : "=r"(fs));
  __asm__ volatile("mov %%gs, %0" : "=r"(gs));
  __asm__ volatile("str %0" : "=r"(tr));

  vmx_vmwrite(VMCS_HOST_CR0, cr0);
  vmx_vmwrite(VMCS_HOST_CR3, cr3 & PAGE_MASK);
  vmx_vmwrite(VMCS_HOST_CR4, cr4);
  vmx_vmwrite(VMCS_HOST_ES_SELECTOR, 0);
  vmx_vmwrite(VMCS_HOST_CS_SELECTOR, cs);
  vmx_vmwrite(VMCS_HOST_SS_SELECTOR, ss);
  vmx_vmwrite(VMCS_HOST_DS_SELECTOR, 0);
  vmx_vmwrite(VMCS_HOST_FS_SELECTOR, 0);
  vmx_vmwrite(VMCS_HOST_GS_SELECTOR, 0);
  vmx_vmwrite(VMCS_HOST_TR_SELECTOR, tr);
  vmx_vmwrite(VMCS_HOST_FS_BASE, rdmsr(MSR_IA32_FS_BASE));
  vmx_vmwrite(VMCS_HOST_GS_BASE, rdmsr(MSR_IA32_GS_BASE));
  vmx_vmwrite(VMCS_HOST_TR_BASE, vmx_host_tr_base(tr));

  struct __attribute__((packed)) {
    uint16_t limit;
    uint64_t base;
  } gdtr, idtr;
  __asm__ volatile("sgdt %0" : "=m"(gdtr));
  __asm__ volatile("sidt %0" : "=m"(idtr));
  vmx_vmwrite(VMCS_HOST_GDTR_BASE, gdtr.base);
  vmx_vmwrite(VMCS_HOST_IDTR_BASE, idtr.base);
  vmx_vmwrite(VMCS_HOST_SYSENTER_CS, rdmsr(MSR_IA32_SYSENTER_CS));
  vmx_vmwrite(VMCS_HOST_SYSENTER_ESP, rdmsr(MSR_IA32_SYSENTER_ESP));
  vmx_vmwrite(VMCS_HOST_SYSENTER_EIP, rdmsr(MSR_IA32_SYSENTER_EIP));
  vmx_vmwrite(VMCS_HOST_PAT, rdmsr(MSR_IA32_PAT));
  vmx_vmwrite(VMCS_HOST_EFER, 0x0000000000000D01ull | (1ull << 8) | (1ull << 10));
}

static void vmx_guest_state(struct avm_vcpu *vcpu) {
  struct kvm_sregs *s = &vcpu->sregs;
  struct kvm_segment guest_tr = s->tr;
  uint64_t cr0_fixed0 = rdmsr(MSR_IA32_VMX_CR0_FIXED0);
  uint64_t cr0_fixed1 = rdmsr(MSR_IA32_VMX_CR0_FIXED1);
  uint64_t cr4_fixed0 = rdmsr(MSR_IA32_VMX_CR4_FIXED0);
  uint64_t cr4_fixed1 = rdmsr(MSR_IA32_VMX_CR4_FIXED1);
  /* Unrestricted guests may clear PE/PG; the other fixed bits still apply. */
  uint64_t guest_cr0 =
      ((s->cr0 | (cr0_fixed0 & ~CR0_UNRESTRICTED_GUEST_RELAXED)) &
       cr0_fixed1);
  guest_cr0 = (guest_cr0 & ~CR0_UNRESTRICTED_GUEST_RELAXED) |
              (s->cr0 & CR0_UNRESTRICTED_GUEST_RELAXED);
  s->cr0 = guest_cr0;
  uint64_t guest_cr4 = (s->cr4 | cr4_fixed0) & cr4_fixed1;
  /* VM-entry requires a usable TR even when userspace marks it unusable. */
  if (guest_tr.unusable || !guest_tr.present) {
    guest_tr.base = 0;
    guest_tr.limit = 0xffff;
    guest_tr.type = 11;
    guest_tr.present = 1;
    guest_tr.dpl = 0;
    guest_tr.db = 0;
    guest_tr.s = 0;
    guest_tr.l = 0;
    guest_tr.g = 0;
    guest_tr.avl = 0;
    guest_tr.unusable = 0;
  }
  vmx_write_segment(s->es.selector, s->es.limit, vmx_segment_ar(&s->es),
                    s->es.base, VMCS_GUEST_ES_SELECTOR,
                    VMCS_GUEST_ES_LIMIT, VMCS_GUEST_ES_AR, VMCS_GUEST_ES_BASE);
  vmx_write_segment(s->cs.selector, s->cs.limit, vmx_segment_ar(&s->cs),
                    s->cs.base, VMCS_GUEST_CS_SELECTOR,
                    VMCS_GUEST_CS_LIMIT, VMCS_GUEST_CS_AR, VMCS_GUEST_CS_BASE);
  vmx_write_segment(s->ss.selector, s->ss.limit, vmx_segment_ar(&s->ss),
                    s->ss.base, VMCS_GUEST_SS_SELECTOR,
                    VMCS_GUEST_SS_LIMIT, VMCS_GUEST_SS_AR, VMCS_GUEST_SS_BASE);
  vmx_write_segment(s->ds.selector, s->ds.limit, vmx_segment_ar(&s->ds),
                    s->ds.base, VMCS_GUEST_DS_SELECTOR,
                    VMCS_GUEST_DS_LIMIT, VMCS_GUEST_DS_AR, VMCS_GUEST_DS_BASE);
  vmx_write_segment(s->fs.selector, s->fs.limit, vmx_segment_ar(&s->fs),
                    s->fs.base, VMCS_GUEST_FS_SELECTOR,
                    VMCS_GUEST_FS_LIMIT, VMCS_GUEST_FS_AR, VMCS_GUEST_FS_BASE);
  vmx_write_segment(s->gs.selector, s->gs.limit, vmx_segment_ar(&s->gs),
                    s->gs.base, VMCS_GUEST_GS_SELECTOR,
                    VMCS_GUEST_GS_LIMIT, VMCS_GUEST_GS_AR, VMCS_GUEST_GS_BASE);
  vmx_write_segment(s->ldt.selector, s->ldt.limit, vmx_segment_ar(&s->ldt),
                    s->ldt.base, VMCS_GUEST_LDTR_SELECTOR,
                    VMCS_GUEST_LDTR_LIMIT, VMCS_GUEST_LDTR_AR,
                    VMCS_GUEST_LDTR_BASE);
  vmx_write_segment(guest_tr.selector, guest_tr.limit,
                    vmx_segment_ar(&guest_tr), guest_tr.base,
                    VMCS_GUEST_TR_SELECTOR,
                    VMCS_GUEST_TR_LIMIT, VMCS_GUEST_TR_AR, VMCS_GUEST_TR_BASE);

  vmx_vmwrite(VMCS_GUEST_GDTR_LIMIT, s->gdt.limit);
  vmx_vmwrite(VMCS_GUEST_GDTR_BASE, s->gdt.base);
  vmx_vmwrite(VMCS_GUEST_IDTR_LIMIT, s->idt.limit);
  vmx_vmwrite(VMCS_GUEST_IDTR_BASE, s->idt.base);
  vmx_vmwrite(VMCS_GUEST_CR0, guest_cr0);
  vmx_vmwrite(VMCS_GUEST_CR3, s->cr3);
  vmx_vmwrite(VMCS_GUEST_CR4, guest_cr4);
  vmx_vmwrite(VMCS_GUEST_DR7, 0x400);
  vmx_vmwrite(VMCS_GUEST_DEBUGCTL, 0);
  vmx_vmwrite(VMCS_GUEST_PAT, vcpu->vmx_pat);
  vmx_vmwrite(VMCS_GUEST_EFER, s->efer);
  vmx_vmwrite(VMCS_GUEST_RSP, vcpu->regs.rsp);
  vmx_vmwrite(VMCS_GUEST_RIP, vcpu->regs.rip);
  vmx_vmwrite(VMCS_GUEST_RFLAGS, vcpu->regs.rflags | 2);
  vmx_vmwrite(VMCS_GUEST_ACTIVITY, 0);
  vmx_vmwrite(VMCS_GUEST_INTERRUPTIBILITY, 0);
  vmx_vmwrite(VMCS_GUEST_PENDING_DBG, 0);
  vmx_vmwrite(VMCS_GUEST_SYSENTER_CS, vcpu->vmx_sysenter_cs);
  vmx_vmwrite(VMCS_GUEST_SYSENTER_ESP, vcpu->vmx_sysenter_esp);
  vmx_vmwrite(VMCS_GUEST_SYSENTER_EIP, vcpu->vmx_sysenter_eip);
  vmx_vmwrite(VMCS_LINK_POINTER, ~0ull);
  vmx_vmwrite(VMCS_ENTRY_INTR_INFO, 0);
  vmx_vmwrite(VMCS_ENTRY_EXCEPTION_ERROR, 0);
  vmx_vmwrite(VMCS_ENTRY_INSTRUCTION_LEN, 0);
}

static void vmx_log_entry_field(const char *name, uint64_t field) {
  uint64_t value = 0;
  vmx_vmread(field, &value);
  kprintf("%s", "[AVM] VMX entry state ");
  kprintf("%s", name);
  kprintf("%s", "=");
  kprintf("0x%016llX", (unsigned long long)value);
  kprintf("%s", "\n");
}

int vmx_vcpu_init(struct avm_vcpu *vcpu) {
  if (!vmx_prerequisites_supported())
    return -EOPNOTSUPP;

  uint64_t vmcs = (uint64_t)pmm_alloc();
  uint64_t msr_bitmap = (uint64_t)pmm_alloc();
  uint64_t io_a = (uint64_t)pmm_alloc();
  uint64_t io_b = (uint64_t)pmm_alloc();
  uint32_t xsave_pages = avm_xsave_pages_needed();
  uint64_t xsave = xsave_pages
                       ? (uint64_t)pmm_alloc_pages(xsave_pages)
                       : 0;
  if (!vmcs || !msr_bitmap || !io_a || !io_b ||
      (xsave_pages && !xsave)) {
    if (vmcs) pmm_free((void *)vmcs);
    if (msr_bitmap) pmm_free((void *)msr_bitmap);
    if (io_a) pmm_free((void *)io_a);
    if (io_b) pmm_free((void *)io_b);
    if (xsave) pmm_free_pages((void *)xsave, xsave_pages);
    return -ENOMEM;
  }

  uint64_t vmcs_va = vmcs + pmm_get_hhdm_offset();
  uint64_t msr_va = msr_bitmap + pmm_get_hhdm_offset();
  uint64_t ioa_va = io_a + pmm_get_hhdm_offset();
  uint64_t iob_va = io_b + pmm_get_hhdm_offset();
  if (!vmm_map_page(vmm_get_active_pml4(), vmcs_va, vmcs,
                    PAGE_FLAG_PRESENT | PAGE_FLAG_RW) ||
      !vmm_map_page(vmm_get_active_pml4(), msr_va, msr_bitmap,
                    PAGE_FLAG_PRESENT | PAGE_FLAG_RW) ||
      !vmm_map_page(vmm_get_active_pml4(), ioa_va, io_a,
                    PAGE_FLAG_PRESENT | PAGE_FLAG_RW) ||
      !vmm_map_page(vmm_get_active_pml4(), iob_va, io_b,
                    PAGE_FLAG_PRESENT | PAGE_FLAG_RW)) {
    pmm_free((void *)vmcs);
    pmm_free((void *)msr_bitmap);
    pmm_free((void *)io_a);
    pmm_free((void *)io_b);
    if (xsave) pmm_free_pages((void *)xsave, xsave_pages);
    return -ENOMEM;
  }

  uint8_t *vmcs_v = (uint8_t *)(vmcs + pmm_get_hhdm_offset());
  memset(vmcs_v, 0, 4096);
  *(uint32_t *)vmcs_v = VMX_BASIC_REVISION(rdmsr(MSR_IA32_VMX_BASIC));
  memset((void *)(msr_bitmap + pmm_get_hhdm_offset()), 0xff, 4096);
  memset((void *)(io_a + pmm_get_hhdm_offset()), 0xff, 4096);
  memset((void *)(io_b + pmm_get_hhdm_offset()), 0xff, 4096);
  if (xsave)
    memset((void *)(xsave + pmm_get_hhdm_offset()), 0,
           xsave_pages * PAGE_SIZE);

  vcpu->vmcs_pa = vmcs;
  vcpu->vmx_msr_bitmap_pa = msr_bitmap;
  vcpu->vmx_io_bitmap_a_pa = io_a;
  vcpu->vmx_io_bitmap_b_pa = io_b;
  vcpu->xsave_pa = xsave;
  vcpu->xcr0 = 1;
  vcpu->vmx_pat = 0x0007040600070406ull;
  vcpu->vmx_efer = vcpu->sregs.efer;
  vcpu->state_dirty = true;
  vcpu->entered = false;
  return 0;
}

void vmx_vcpu_destroy(struct avm_vcpu *vcpu) {
  if (vcpu->vmcs_pa)
    pmm_free((void *)vcpu->vmcs_pa);
  if (vcpu->vmx_msr_bitmap_pa)
    pmm_free((void *)vcpu->vmx_msr_bitmap_pa);
  if (vcpu->vmx_io_bitmap_a_pa)
    pmm_free((void *)vcpu->vmx_io_bitmap_a_pa);
  if (vcpu->vmx_io_bitmap_b_pa)
    pmm_free((void *)vcpu->vmx_io_bitmap_b_pa);
  if (vcpu->xsave_pa)
    pmm_free_pages((void *)vcpu->xsave_pa, avm_xsave_pages_needed());
  vcpu->vmcs_pa = vcpu->vmx_msr_bitmap_pa = 0;
  vcpu->vmx_io_bitmap_a_pa = vcpu->vmx_io_bitmap_b_pa = 0;
  vcpu->xsave_pa = 0;
}

static bool vmx_vmcs_setup(struct avm_vcpu *vcpu) {
  if (!vmx_vmclear(vcpu->vmcs_pa) || !vmx_vmptrld(vcpu->vmcs_pa))
    return false;

  vmx_host_state();
  vmx_guest_state(vcpu);

  uint32_t pin = vmx_control_value(MSR_IA32_VMX_PINBASED_CTLS,
                                   VMX_PIN_EXT_INTR | VMX_PIN_NMI_EXIT,
                                   MSR_IA32_VMX_TRUE_PINBASED_CTLS);
  uint32_t proc = vmx_control_value(MSR_IA32_VMX_PROCBASED_CTLS,
                                   VMX_PROC_HLT_EXIT | VMX_PROC_SECONDARY |
                                       VMX_PROC_MSR_BITMAPS |
                                       VMX_PROC_IO_BITMAPS,
                                   MSR_IA32_VMX_TRUE_PROCBASED_CTLS);
  uint32_t secondary = vmx_control_value(MSR_IA32_VMX_PROCBASED_CTLS2,
                                         VMX_SECONDARY_EPT |
                                         VMX_SECONDARY_UNRESTRICTED_GUEST,
                                         0);
  uint32_t exitc = vmx_control_value(MSR_IA32_VMX_EXIT_CTLS,
                                     VMX_EXIT_HOST_64 | VMX_EXIT_ACK_INTR |
                                     VMX_EXIT_SAVE_EFER | VMX_EXIT_LOAD_EFER |
                                     VMX_EXIT_SAVE_PAT | VMX_EXIT_LOAD_PAT,
                                     MSR_IA32_VMX_TRUE_EXIT_CTLS);
  uint32_t entry = vmx_control_value(MSR_IA32_VMX_ENTRY_CTLS,
                                     (vcpu->sregs.efer & (1ull << 10)
                                          ? VMX_ENTRY_IA32E : 0) |
                                     VMX_ENTRY_LOAD_EFER |
                                     VMX_ENTRY_LOAD_PAT,
                                     MSR_IA32_VMX_TRUE_ENTRY_CTLS);

  vmx_vmwrite(VMCS_PIN_CONTROL, pin);
  vmx_vmwrite(VMCS_PROC_CONTROL, proc);
  vmx_vmwrite(VMCS_SECONDARY_CONTROL, secondary);
  vmx_vmwrite(VMCS_EXIT_CONTROL, exitc);
  vmx_vmwrite(VMCS_ENTRY_CONTROL, entry);
  vmx_vmwrite(VMCS_EXCEPTION_BITMAP, 0);
  vmx_vmwrite(VMCS_IO_BITMAP_A, vcpu->vmx_io_bitmap_a_pa);
  vmx_vmwrite(VMCS_IO_BITMAP_B, vcpu->vmx_io_bitmap_b_pa);
  vmx_vmwrite(VMCS_MSR_BITMAP, vcpu->vmx_msr_bitmap_pa);
  vmx_vmwrite(VMCS_EPT_POINTER, avm_mem_eptp(vcpu->vm));
  vmx_vmwrite(VMCS_CR0_MASK,
              rdmsr(MSR_IA32_VMX_CR0_FIXED0) &
                  ~CR0_UNRESTRICTED_GUEST_RELAXED);
  vmx_vmwrite(VMCS_CR4_MASK, rdmsr(MSR_IA32_VMX_CR4_FIXED0));
  vmx_vmwrite(VMCS_CR0_SHADOW, vcpu->sregs.cr0);
  vmx_vmwrite(VMCS_CR4_SHADOW, vcpu->sregs.cr4);
  vmx_vmwrite(VMCS_HOST_RIP, (uint64_t)(uintptr_t)vmx_vmexit_stub);
  uint64_t host_rsp;
  __asm__ volatile("mov %%rsp, %0" : "=r"(host_rsp));
  vmx_vmwrite(VMCS_HOST_RSP, host_rsp);


  vcpu->entered = true;
  return vmx_vmptrld(vcpu->vmcs_pa);
}

bool vmx_ept_invalidate(struct avm_vm *vm) {
  uint32_t cpu = cpu_get_current()->cpu_id;
  if (!vm || !vm->ept_root || cpu >= MAX_CPUS || !vmx_cpus[cpu].active)
    return false;

  uint64_t descriptor[2] = {avm_mem_eptp(vm), 0};
  uint8_t failed;
  __asm__ volatile("invept %1, %2\n\tsetna %0"
                   : "=qm"(failed)
                   : "m"(descriptor), "r"(1ull)
                   : "cc", "memory");
  return failed == 0;
}

static bool vmx_run_signal_pending(const struct avm_vcpu *vcpu) {
  struct thread *t = sched_get_current();
  if (!t)
    return false;
  uint64_t blocked = vcpu->has_sigmask ? vcpu->sigmask : t->signal_mask;
  uint64_t unmaskable = (1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1));
  uint64_t pending = t->pending_signals & (~blocked | unmaskable);
  while (pending) {
    unsigned index = (unsigned)__builtin_ctzll(pending);
    pending &= pending - 1;
    const struct k_sigaction *action = &t->signal_handlers[index];
    if (action->sa_handler == (void *)SIG_IGN)
      continue;
    unsigned sig = index + 1;
    if (action->sa_handler == (void *)SIG_DFL &&
        (sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH || sig == SIGCONT))
      continue;
    return true;
  }
  return false;
}

static void vmx_advance_rip(struct avm_vcpu *vcpu) {
  uint64_t rip, len;
  vmx_vmread(VMCS_GUEST_RIP, &rip);
  vmx_vmread(VMCS_EXIT_INSTRUCTION_LEN, &len);
  vmx_vmwrite(VMCS_GUEST_RIP, rip + len);
  vcpu->regs.rip = rip + len;
  avm_step_done(vcpu);
}

static void vmx_handle_cpuid(struct avm_vcpu *vcpu) {
  uint32_t out[4];
  avm_cpuid_lookup(vcpu, (uint32_t)vcpu->regs.rax,
                   (uint32_t)vcpu->regs.rcx, out);
  vcpu->regs.rax = out[0];
  vcpu->regs.rbx = out[1];
  vcpu->regs.rcx = out[2];
  vcpu->regs.rdx = out[3];
  vmx_advance_rip(vcpu);
}

bool vmx_msr_in_vmcb(uint32_t msr) {
  switch (msr) {
  case MSR_IA32_EFER:
  case MSR_IA32_PAT:
  case MSR_STAR:
  case MSR_LSTAR:
  case MSR_CSTAR:
  case MSR_SFMASK:
  case MSR_IA32_KERNEL_GS_BASE:
  case MSR_IA32_SYSENTER_CS:
  case MSR_IA32_SYSENTER_ESP:
  case MSR_IA32_SYSENTER_EIP:
  case MSR_IA32_FS_BASE:
  case MSR_IA32_GS_BASE:
    return true;
  default:
    return false;
  }
}

int vmx_msr_get(struct avm_vcpu *vcpu, uint32_t msr, uint64_t *val) {
  switch (msr) {
  case MSR_IA32_EFER: *val = vcpu->vmx_efer; return 0;
  case MSR_IA32_PAT: *val = vcpu->vmx_pat; return 0;
  case MSR_STAR: *val = vcpu->vmx_star; return 0;
  case MSR_LSTAR: *val = vcpu->vmx_lstar; return 0;
  case MSR_CSTAR: *val = vcpu->vmx_cstar; return 0;
  case MSR_SFMASK: *val = vcpu->vmx_sfmask; return 0;
  case MSR_IA32_KERNEL_GS_BASE: *val = vcpu->vmx_kernel_gs_base; return 0;
  case MSR_IA32_SYSENTER_CS: *val = vcpu->vmx_sysenter_cs; return 0;
  case MSR_IA32_SYSENTER_ESP: *val = vcpu->vmx_sysenter_esp; return 0;
  case MSR_IA32_SYSENTER_EIP: *val = vcpu->vmx_sysenter_eip; return 0;
  case MSR_IA32_FS_BASE:
    *val = vcpu->sregs.fs.base;
    return 0;
  case MSR_IA32_GS_BASE:
    *val = vcpu->sregs.gs.base;
    return 0;
  default: return -EINVAL;
  }
}

int vmx_msr_set(struct avm_vcpu *vcpu, uint32_t msr, uint64_t val) {
  switch (msr) {
  case MSR_IA32_EFER:
    if (val & ~0x0d01ull) return -EINVAL;
    vcpu->vmx_efer = val;
    vcpu->sregs.efer = val;
    vcpu->state_dirty = true;
    return 0;
  case MSR_IA32_PAT:
    vcpu->vmx_pat = val;
    vcpu->state_dirty = true;
    return 0;
  case MSR_STAR: vcpu->vmx_star = val; return 0;
  case MSR_LSTAR: vcpu->vmx_lstar = val; return 0;
  case MSR_CSTAR: vcpu->vmx_cstar = val; return 0;
  case MSR_SFMASK: vcpu->vmx_sfmask = val; return 0;
  case MSR_IA32_KERNEL_GS_BASE: vcpu->vmx_kernel_gs_base = val; return 0;
  case MSR_IA32_SYSENTER_CS:
    vcpu->vmx_sysenter_cs = val;
    vcpu->state_dirty = true;
    return 0;
  case MSR_IA32_SYSENTER_ESP:
    vcpu->vmx_sysenter_esp = val;
    vcpu->state_dirty = true;
    return 0;
  case MSR_IA32_SYSENTER_EIP:
    vcpu->vmx_sysenter_eip = val;
    vcpu->state_dirty = true;
    return 0;
  case MSR_IA32_FS_BASE:
    vcpu->sregs.fs.base = val;
    vcpu->state_dirty = true;
    return 0;
  case MSR_IA32_GS_BASE:
    vcpu->sregs.gs.base = val;
    vcpu->state_dirty = true;
    return 0;
  default: return -EINVAL;
  }
}

static void vmx_handle_msr(struct avm_vcpu *vcpu, bool write) {
  uint64_t qualification;
  vmx_vmread(VMCS_EXIT_QUALIFICATION, &qualification);
  (void)qualification;
  uint32_t msr = (uint32_t)vcpu->regs.rcx;
  int err;
  if (write) {
    err = vmx_msr_set(vcpu, msr,
                      vcpu->regs.rax | ((uint64_t)vcpu->regs.rdx << 32));
  } else {
    uint64_t val = 0;
    err = vmx_msr_get(vcpu, msr, &val);
    vcpu->regs.rax = (uint32_t)val;
    vcpu->regs.rdx = (uint32_t)(val >> 32);
  }
  if (err)
    vmx_vmwrite(VMCS_ENTRY_INTR_INFO,
                (1u << 31) | (3u << 8) | 13u); /* #GP */
  vmx_advance_rip(vcpu);
}

static void vmx_read_segment(struct kvm_segment *s, uint32_t sel_field,
                             uint32_t limit_field, uint32_t ar_field,
                             uint32_t base_field) {
  uint64_t v;
  vmx_vmread(sel_field, &v); s->selector = (uint16_t)v;
  vmx_vmread(limit_field, &v); s->limit = (uint32_t)v;
  vmx_vmread(ar_field, &v);
  s->type = v & 0xf;
  s->s = (v >> 4) & 1;
  s->dpl = (v >> 5) & 3;
  s->present = (v >> 7) & 1;
  s->avl = (v >> 12) & 1;
  s->l = (v >> 13) & 1;
  s->db = (v >> 14) & 1;
  s->g = (v >> 15) & 1;
  s->unusable = (v & (1ull << 16)) != 0;
  vmx_vmread(base_field, &v); s->base = v;
  s->padding = 0;
}

static void vmx_sregs_snapshot(struct avm_vcpu *vcpu, struct kvm_sregs *s) {
  struct kvm_segment virtual_tr = s->tr;
  vmx_read_segment(&s->es, VMCS_GUEST_ES_SELECTOR, VMCS_GUEST_ES_LIMIT,
                   VMCS_GUEST_ES_AR, VMCS_GUEST_ES_BASE);
  vmx_read_segment(&s->cs, VMCS_GUEST_CS_SELECTOR, VMCS_GUEST_CS_LIMIT,
                   VMCS_GUEST_CS_AR, VMCS_GUEST_CS_BASE);
  vmx_read_segment(&s->ss, VMCS_GUEST_SS_SELECTOR, VMCS_GUEST_SS_LIMIT,
                   VMCS_GUEST_SS_AR, VMCS_GUEST_SS_BASE);
  vmx_read_segment(&s->ds, VMCS_GUEST_DS_SELECTOR, VMCS_GUEST_DS_LIMIT,
                   VMCS_GUEST_DS_AR, VMCS_GUEST_DS_BASE);
  vmx_read_segment(&s->fs, VMCS_GUEST_FS_SELECTOR, VMCS_GUEST_FS_LIMIT,
                   VMCS_GUEST_FS_AR, VMCS_GUEST_FS_BASE);
  vmx_read_segment(&s->gs, VMCS_GUEST_GS_SELECTOR, VMCS_GUEST_GS_LIMIT,
                   VMCS_GUEST_GS_AR, VMCS_GUEST_GS_BASE);
  vmx_read_segment(&s->ldt, VMCS_GUEST_LDTR_SELECTOR,
                   VMCS_GUEST_LDTR_LIMIT, VMCS_GUEST_LDTR_AR,
                   VMCS_GUEST_LDTR_BASE);
  vmx_read_segment(&s->tr, VMCS_GUEST_TR_SELECTOR, VMCS_GUEST_TR_LIMIT,
                   VMCS_GUEST_TR_AR, VMCS_GUEST_TR_BASE);
  if ((virtual_tr.unusable || !virtual_tr.present) &&
      s->tr.selector == virtual_tr.selector && s->tr.base == 0 &&
      s->tr.limit == 0xffff && s->tr.type == 11 && s->tr.present &&
      !s->tr.s && !s->tr.dpl && !s->tr.db && !s->tr.l && !s->tr.g &&
      !s->tr.avl) {
    s->tr = virtual_tr;
  }
  uint64_t v;
  vmx_vmread(VMCS_GUEST_GDTR_LIMIT, &v); s->gdt.limit = (uint16_t)v;
  vmx_vmread(VMCS_GUEST_GDTR_BASE, &s->gdt.base);
  vmx_vmread(VMCS_GUEST_IDTR_LIMIT, &v); s->idt.limit = (uint16_t)v;
  vmx_vmread(VMCS_GUEST_IDTR_BASE, &s->idt.base);
  uint64_t cr0, cr0_mask, cr0_shadow;
  vmx_vmread(VMCS_GUEST_CR0, &cr0);
  vmx_vmread(VMCS_CR0_MASK, &cr0_mask);
  vmx_vmread(VMCS_CR0_SHADOW, &cr0_shadow);
  s->cr0 = (cr0 & ~cr0_mask) | (cr0_shadow & cr0_mask);
  vmx_vmread(VMCS_GUEST_CR3, &s->cr3);
  uint64_t cr4, cr4_mask, cr4_shadow;
  vmx_vmread(VMCS_GUEST_CR4, &cr4);
  vmx_vmread(VMCS_CR4_MASK, &cr4_mask);
  vmx_vmread(VMCS_CR4_SHADOW, &cr4_shadow);
  s->cr4 = (cr4 & ~cr4_mask) | (cr4_shadow & cr4_mask);
  vmx_vmread(VMCS_GUEST_EFER, &s->efer);
  s->cr2 = 0;
  s->cr8 = 0;
  s->gdt.padding[0] = s->gdt.padding[1] = s->gdt.padding[2] = 0;
  s->idt.padding[0] = s->idt.padding[1] = s->idt.padding[2] = 0;
  memset(s->interrupt_bitmap, 0, sizeof(s->interrupt_bitmap));
  avm_irq_lock(vcpu->vm);
  avm_lapic_rdmsr(vcpu, MSR_APIC_BASE, &s->apic_base);
  avm_irq_unlock(vcpu->vm);
}

int vmx_vcpu_run(struct avm_vcpu *vcpu) {
  struct kvm_run *run = vcpu->run;
  if (run->immediate_exit) {
    run->exit_reason = KVM_EXIT_INTR;
    return -EINTR;
  }
  avm_mmio_complete(vcpu);
  if (vcpu->io_in_pending) {
    uint64_t value = 0;
    memcpy(&value, (uint8_t *)run + 2048, vcpu->io_in_size);
    switch (vcpu->io_in_size) {
    case 1:
      vcpu->regs.rax = (vcpu->regs.rax & ~0xFFull) | (value & 0xFF);
      break;
    case 2:
      vcpu->regs.rax = (vcpu->regs.rax & ~0xFFFFull) | (value & 0xFFFF);
      break;
    default:
      vcpu->regs.rax = value & 0xFFFFFFFFull;
      break;
    }
    vcpu->io_in_pending = false;
  }

  for (;;) {
    if (vmx_run_signal_pending(vcpu)) {
      run->exit_reason = KVM_EXIT_INTR;
      return -EINTR;
    }
    if (vcpu->step_exit) {
      vcpu->step_exit = false;
      run->exit_reason = KVM_EXIT_DEBUG;
      run->debug.arch.pc = vcpu->regs.rip;
      return 0;
    }
    if (vcpu->mp_state != AVM_MP_RUNNABLE &&
        !avm_smp_wait_runnable(vcpu, vmx_run_signal_pending)) {
      run->exit_reason = KVM_EXIT_INTR;
      return -EINTR;
    }
    hal_irq_state_t flags = hal_irq_save();
    uint32_t cpu = cpu_get_current()->cpu_id;
    if (cpu >= MAX_CPUS) {
      hal_irq_restore(flags);
      return -EIO;
    }
    if (vmx_cpu_enable() != 0) {
      hal_irq_restore(flags);
      return -EOPNOTSUPP;
    }
    if (!vmx_ept_invalidate(vcpu->vm)) {
      hal_irq_restore(flags);
      return -EIO;
    }
    if (vcpu->state_dirty) {
      vcpu->vmx_launched = false;
      if (!vmx_vmcs_setup(vcpu)) {
        hal_irq_restore(flags);
        return -EIO;
      }
      vcpu->state_dirty = false;
    } else if (!vmx_vmptrld(vcpu->vmcs_pa)) {
      hal_irq_restore(flags);
      return -EIO;
    }

    vmx_vmwrite(VMCS_GUEST_RSP, vcpu->regs.rsp);
    vmx_vmwrite(VMCS_GUEST_RIP, vcpu->regs.rip);
    vmx_vmwrite(VMCS_GUEST_RFLAGS, vcpu->regs.rflags | 2);

    if (vcpu->nmi_pending && !vcpu->nmi_masked) {
      vcpu->nmi_pending = false;
      vcpu->nmi_masked = true;
      vmx_vmwrite(VMCS_ENTRY_INTR_INFO,
                  (1u << 31) | (2u << 8) | 2u);
    } else if ((vcpu->regs.rflags & (1ull << 9)) &&
               !vcpu->block_irq) {
      int vector = avm_irq_next_vector(vcpu);
      if (vector >= 0)
        vmx_vmwrite(VMCS_ENTRY_INTR_INFO,
                    (1u << 31) | (0u << 8) | (uint32_t)vector);
    }

    vcpu->host_apic_id = cpu_get_current()->apic_id;
    vcpu->host_cpu = cpu;
    vcpu->entered = true;
    __atomic_store_n(&vcpu->in_guest, true, __ATOMIC_RELEASE);
    avm_irq_arm_timer(vcpu);
    fpu_guest_enter(vcpu, cpu);
    __atomic_store_n(&vcpu->in_vmrun, true, __ATOMIC_SEQ_CST);
    int launched = vmx_run_vcpu(vcpu->vmcs_pa,
                                &vcpu->regs,
                                vcpu->vmx_launched);
    __atomic_store_n(&vcpu->in_vmrun, false, __ATOMIC_SEQ_CST);
    fpu_guest_exit(vcpu, cpu);
    __atomic_store_n(&vcpu->in_guest, false, __ATOMIC_RELEASE);
    uint64_t reason = 0, qualification = 0, len = 0, rip = 0, rsp = 0;
    uint64_t rflags = 0, ins_error = 0;
    if (launched != 0) {
      vmx_vmread(VMCS_EXIT_REASON, &reason);
      vmx_vmread(VMCS_VM_INSTRUCTION_ERROR, &ins_error);
    } else {
      vmx_vmread(VMCS_EXIT_REASON, &reason);
      vmx_vmread(VMCS_EXIT_QUALIFICATION, &qualification);
      vmx_vmread(VMCS_EXIT_INSTRUCTION_LEN, &len);
      vmx_vmread(VMCS_GUEST_RIP, &rip);
      vmx_vmread(VMCS_GUEST_RSP, &rsp);
      vmx_vmread(VMCS_GUEST_RFLAGS, &rflags);
      vcpu->regs.rip = rip;
      vcpu->regs.rsp = rsp;
      vcpu->regs.rflags = rflags & ~2ull;
      vmx_sregs_snapshot(vcpu, &vcpu->sregs);
    }
    if (reason & (1ull << 31))
      vmx_vmread(VMCS_VM_INSTRUCTION_ERROR, &ins_error);
    hal_irq_restore(flags);

    if (launched != 0) {
      kprintf("%s", "[AVM] VMX entry/launch failed reason=");
      kprintf("0x%016llX", (unsigned long long)reason);
      kprintf("%s", " instruction_error=");
      kprintf("0x%016llX", (unsigned long long)ins_error);
      kprintf("%s", "\n");
      run->exit_reason = KVM_EXIT_FAIL_ENTRY;
      run->fail_entry.hardware_entry_failure_reason =
          (uint32_t)reason;
      run->fail_entry.cpu = vcpu->id;
      (void)ins_error;
      return 0;
    }
    vcpu->vmx_launched = true;

    (void)len;
    if (reason & (1ull << 31)) {
      kprintf("%s", "[AVM] VMX failed VMENTRY reason=");
      kprintf("0x%016llX", (unsigned long long)reason);
      kprintf("%s", " instruction_error=");
      kprintf("0x%016llX", (unsigned long long)ins_error);
      kprintf("%s", "\n");
      vmx_log_entry_field("cr0", VMCS_GUEST_CR0);
      vmx_log_entry_field("cr3", VMCS_GUEST_CR3);
      vmx_log_entry_field("cr4", VMCS_GUEST_CR4);
      vmx_log_entry_field("efer", VMCS_GUEST_EFER);
      vmx_log_entry_field("rflags", VMCS_GUEST_RFLAGS);
      vmx_log_entry_field("entry_control", VMCS_ENTRY_CONTROL);
      vmx_log_entry_field("cs_selector", VMCS_GUEST_CS_SELECTOR);
      vmx_log_entry_field("cs_ar", VMCS_GUEST_CS_AR);
      vmx_log_entry_field("ss_selector", VMCS_GUEST_SS_SELECTOR);
      vmx_log_entry_field("ss_ar", VMCS_GUEST_SS_AR);
      vmx_log_entry_field("ds_ar", VMCS_GUEST_DS_AR);
      vmx_log_entry_field("es_ar", VMCS_GUEST_ES_AR);
      vmx_log_entry_field("fs_ar", VMCS_GUEST_FS_AR);
      vmx_log_entry_field("gs_ar", VMCS_GUEST_GS_AR);
      vmx_log_entry_field("ldtr_selector", VMCS_GUEST_LDTR_SELECTOR);
      vmx_log_entry_field("ldtr_ar", VMCS_GUEST_LDTR_AR);
      vmx_log_entry_field("tr_selector", VMCS_GUEST_TR_SELECTOR);
      vmx_log_entry_field("tr_ar", VMCS_GUEST_TR_AR);
      vmx_log_entry_field("gdtr_base", VMCS_GUEST_GDTR_BASE);
      vmx_log_entry_field("gdtr_limit", VMCS_GUEST_GDTR_LIMIT);
      vmx_log_entry_field("idtr_base", VMCS_GUEST_IDTR_BASE);
      vmx_log_entry_field("idtr_limit", VMCS_GUEST_IDTR_LIMIT);
      run->exit_reason = KVM_EXIT_FAIL_ENTRY;
      run->fail_entry.hardware_entry_failure_reason =
          (uint32_t)(reason & 0xffffu);
      run->fail_entry.cpu = vcpu->id;
      return 0;
    }
    kprintf("%s", "[AVM] VMX exit reason=");
    kprintf("0x%016llX", (unsigned long long)reason);
    kprintf("%s", " qualification=");
    kprintf("0x%016llX", (unsigned long long)qualification);
    kprintf("%s", " rip=");
    kprintf("0x%016llX", (unsigned long long)rip);
    kprintf("%s", "\n");

    switch ((uint32_t)reason & 0xffffu) {
    case VMX_EXIT_EXTERNAL_INTERRUPT:
      continue;
    case VMX_EXIT_TRIPLE_FAULT:
      run->exit_reason = KVM_EXIT_SHUTDOWN;
      return 0;
    case VMX_EXIT_CPUID:
      vmx_handle_cpuid(vcpu);
      continue;
    case VMX_EXIT_HLT:
      avm_step_done(vcpu);
      if (vcpu->vm->irqchip && (vcpu->regs.rflags & (1ull << 9))) {
        bool woke = avm_irq_wait(vcpu, true, vmx_run_signal_pending);
        if (woke)
          continue;
      }
      kprintf("%s", "[AVM] VMX HLT exit vcpu=");
      kprintf("%llu", (unsigned long long)vcpu->id);
      kprintf("%s", "\n");
      run->exit_reason = KVM_EXIT_HLT;
      return 0;
    case VMX_EXIT_IO_INSTRUCTION: {
      bool is_in = (qualification & (1ull << 3)) != 0;
      uint32_t size_code = (uint32_t)(qualification & 7ull);
      uint32_t size = size_code == 0 ? 1 : size_code == 1 ? 2 : 4;
      uint16_t port = (uint16_t)((qualification >> 16) & 0xffffu);
      uint8_t value = 0;
      if (!is_in &&
          avm_ioeventfd_write(vcpu->vm, true, port, size, vcpu->regs.rax & ((1ull << (size * 8)) - 1))) {
        vmx_advance_rip(vcpu);
        continue;
      }
      if (avm_irq_io(vcpu->vm, port, is_in, &value)) {
        if (is_in)
          vcpu->regs.rax = (vcpu->regs.rax & ~((1ull << (size * 8)) - 1)) | value;
        vmx_advance_rip(vcpu);
        continue;
      }
      run->io.direction = is_in ? KVM_EXIT_IO_IN : KVM_EXIT_IO_OUT;
      run->io.size = size;
      run->io.port = port;
      run->io.count = 1;
      run->io.data_offset = 2048;
      if (is_in) {
        vcpu->io_in_pending = true;
        vcpu->io_in_size = (uint8_t)size;
      } else {
        memcpy((uint8_t *)run + 2048,
               &vcpu->regs.rax, size);
      }
      vmx_advance_rip(vcpu);
      run->exit_reason = KVM_EXIT_IO;
      avm_step_done(vcpu);
      return 0;
    }
    case VMX_EXIT_MSR_READ:
      vmx_handle_msr(vcpu, false);
      continue;
    case VMX_EXIT_MSR_WRITE:
      vmx_handle_msr(vcpu, true);
      continue;
    case VMX_EXIT_EPT_VIOLATION:
    case VMX_EXIT_EPT_MISCONFIG: {
      uint64_t gpa;
      vmx_vmread(VMCS_GUEST_PHYSICAL_ADDRESS, &gpa);
      switch (avm_mmio_fault(vcpu, gpa)) {
      case AVM_MMIO_HANDLED:
        continue;
      case AVM_MMIO_TO_VMM:
        return 0;
      default:
        run->exit_reason = KVM_EXIT_INTERNAL_ERROR;
        run->internal.suberror = KVM_INTERNAL_ERROR_UNEXPECTED_EXIT_REASON;
        return 0;
      }
    }
    case VMX_EXIT_EXCEPTION: {
      uint64_t intr;
      uint64_t exit_qual = 0;
      vmx_vmread(VMCS_EXIT_INTR_INFO, &intr);
      vmx_vmread(VMCS_EXIT_QUALIFICATION, &exit_qual);
      kprintf("%s", "[AVM] VMX exception exit vector=");
      kprintf("%llu", (unsigned long long)(intr & 0xffu));
      kprintf("%s", " intr=");
      kprintf("0x%016llX", (unsigned long long)intr);
      kprintf("%s", " qualification=");
      kprintf("0x%016llX", (unsigned long long)exit_qual);
      kprintf("%s", "\n");
      uint32_t vector = (uint32_t)(intr & 0xffu);
      if (intr & (1ull << 31)) {
        run->exit_reason = KVM_EXIT_EXCEPTION;
        run->ex.exception = vector;
        run->ex.error_code = 0;
        uint64_t error_code = 0;
        vmx_vmread(VMCS_EXIT_INTR_ERROR, &error_code);
        run->ex.error_code = (uint32_t)error_code;
        return 0;
      }
      continue;
    }
    case VMX_EXIT_VMCALL:
      run->exit_reason = KVM_EXIT_SHUTDOWN;
      return 0;
    default:
      run->exit_reason = KVM_EXIT_INTERNAL_ERROR;
      run->internal.suberror = KVM_INTERNAL_ERROR_UNEXPECTED_EXIT_REASON;
      run->internal.ndata = 1;
      run->internal.data[0] = reason;
      return 0;
    }
  }
}
