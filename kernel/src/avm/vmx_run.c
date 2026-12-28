#include "vmx_internal.h"
#define MSR_IA32_EFER 0xC0000080u
#define MSR_IA32_KERNEL_GS_BASE 0xC0000102u
#define MSR_STAR 0xC0000081u
#define MSR_LSTAR 0xC0000082u
#define MSR_CSTAR 0xC0000083u
#define MSR_SFMASK 0xC0000084u
#define VMCS_EXIT_REASON 0x00004402u
#define VMCS_EXIT_INTR_INFO 0x00004404u
#define VMCS_EXIT_INTR_ERROR 0x00004406u
#define VMCS_EXIT_QUALIFICATION 0x00006400u
#define VMCS_EXIT_INSTRUCTION_LEN 0x0000440cu
#define VMCS_VM_INSTRUCTION_ERROR 0x00004400u
#define VMCS_GUEST_PHYSICAL_ADDRESS 0x00002400u

#define VMX_EXIT_EXTERNAL_INTERRUPT 1u
#define VMX_EXIT_TRIPLE_FAULT 2u
#define VMX_EXIT_CPUID 10u
#define VMX_EXIT_HLT 12u
#define VMX_EXIT_VMCALL 18u
#define VMX_EXIT_IO_INSTRUCTION 30u
#define VMX_EXIT_MSR_READ 31u
#define VMX_EXIT_MSR_WRITE 32u
#define VMX_EXIT_EPT_VIOLATION 48u
#define VMX_EXIT_EPT_MISCONFIG 49u
#define VMX_EXIT_EXCEPTION 0u

static void vmx_log_entry_field(const char *name, uint64_t field) {
  uint64_t value = 0;
  vmx_vmread(field, &value);
  kprintf("%s", "[AVM] VMX entry state ");
  kprintf("%s", name);
  kprintf("%s", "=");
  kprintf("0x%016llX", (unsigned long long)value);
  kprintf("%s", "\n");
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
