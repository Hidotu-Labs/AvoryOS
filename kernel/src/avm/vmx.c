#include "vmx_internal.h"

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
#define VMCS_EXCEPTION_BITMAP 0x00004004u
#define VMCS_IO_BITMAP_A 0x00002000u
#define VMCS_IO_BITMAP_B 0x00002002u
#define VMCS_MSR_BITMAP 0x00002004u
#define VMCS_EPT_POINTER 0x0000201au
#define VMCS_ENTRY_EXCEPTION_ERROR 0x00004018u
#define VMCS_ENTRY_INSTRUCTION_LEN 0x0000401au
#define VMCS_SECONDARY_CONTROL 0x0000401eu
#define VMCS_HOST_ES_SELECTOR 0x00000c00u
#define VMCS_HOST_CS_SELECTOR 0x00000c02u
#define VMCS_HOST_SS_SELECTOR 0x00000c04u
#define VMCS_HOST_DS_SELECTOR 0x00000c06u
#define VMCS_HOST_FS_SELECTOR 0x00000c08u
#define VMCS_HOST_GS_SELECTOR 0x00000c0au
#define VMCS_HOST_TR_SELECTOR 0x00000c0cu
#define VMCS_GUEST_INTERRUPTIBILITY 0x00004824u
#define VMCS_GUEST_ACTIVITY 0x00004826u
#define VMCS_GUEST_SYSENTER_CS 0x0000482au
#define VMCS_GUEST_DR7 0x0000681au
#define VMCS_GUEST_PENDING_DBG 0x00006822u
#define VMCS_GUEST_SYSENTER_ESP 0x00006824u
#define VMCS_GUEST_SYSENTER_EIP 0x00006826u
#define VMCS_GUEST_DEBUGCTL 0x00002802u
#define VMCS_GUEST_PAT 0x00002804u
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
#define VMX_EXIT_CR_ACCESS 28u

static inline bool vmx_vmclear(uint64_t pa) {
  uint8_t failed;
  uint64_t operand = pa;
  __asm__ volatile("vmclear %1\n\tsetna %0"
                   : "=qm"(failed)
                   : "m"(operand)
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

bool vmx_vmcs_setup(struct avm_vcpu *vcpu) {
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
