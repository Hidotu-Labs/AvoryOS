#include "svm_internal.h"

/* Permission maps are physically contiguous.  The buddy allocator takes an
 * exact page count here, so these are the sizes the hardware needs. */
#define IOPM_PAGES 3   /* 12 KB */
#define MSRPM_PAGES 2  /* 8 KB */

#define VMCB_SAVE_CR2 0x540
#define RFLAGS_DF (1ull << 10)
#define IOIO_SIZE16 (1ull << 5)
#define IOIO_ADDR16 (1ull << 7)
#define IOIO_ADDR32 (1ull << 8)
#define IOIO_SEG_SHIFT 10

static uint64_t host_save_pa[MAX_CPUS];
uint64_t host_vmcb_pa[MAX_CPUS];
bool cpu_ready[MAX_CPUS];

bool svm_supported(void) {
  uint32_t a, b, c, d;

  svm_cpuid(0x80000000u, 0, &a, &b, &c, &d);
  if (a < 0x8000000Au) {
    kprintf("%s", ("[AVM] CPUID lacks SVM leaves; SVM unavailable\n"));
    return false;
  }

  svm_cpuid(0x80000001u, 0, &a, &b, &c, &d);
  if (!(c & CPUID_80000001_ECX_SVM)) {
    kprintf("%s", ("[AVM] CPU does not report SVM\n"));
    return false;
  }

  svm_cpuid(0x8000000Au, 0, &a, &b, &c, &d);
  if (!(d & CPUID_8000000A_EDX_NRIPS)) {
    kprintf("%s", ("[AVM] CPU lacks next-RIP save; SVM unavailable\n"));
    return false;
  }
  avm_smp_set_asid_count(b);  /* EBX: number of ASIDs */

  uint64_t vm_cr = rdmsr(MSR_VM_CR);
  if (vm_cr & VM_CR_SVMDIS) {
    kprintf("%s", ((vm_cr & VM_CR_LOCK)
                  ? "[AVM] SVM disabled and locked by firmware (VM_CR)\n"
                  : "[AVM] SVM disabled by VM_CR.SVMDIS\n"));
    return false;
  }

  return true;
}

int svm_cpu_enable(void) {
  if (!svm_supported())
    return -EOPNOTSUPP;

  uint32_t id = cpu_get_current()->cpu_id;
  if (id >= MAX_CPUS)
    return -EINVAL;
  if (cpu_ready[id])
    return 0;

  /* Each CPU owns its host save page and its VMSAVE/VMLOAD page. */
  if (!host_save_pa[id]) {
    uint64_t pa = (uint64_t)pmm_alloc();
    if (!pa)
      return -ENOMEM;
    memset(hhdm(pa), 0, PAGE_SIZE);
    host_save_pa[id] = pa;
  }
  if (!host_vmcb_pa[id]) {
    uint64_t pa = (uint64_t)pmm_alloc();
    if (!pa)
      return -ENOMEM;
    memset(hhdm(pa), 0, PAGE_SIZE);
    host_vmcb_pa[id] = pa;
  }
  /* The static area holds one page, which is enough for the XSAVE state. */
  if (avm_xsave_pages_needed() > 1)
    return -EINVAL;

  wrmsr(MSR_VM_HSAVE_PA, host_save_pa[id]);
  wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_SVME);
  cpu_ready[id] = true;
  return 0;
}

int svm_vcpu_init(struct avm_vcpu *vcpu) {
  if (!svm_supported())
    return -EOPNOTSUPP;

  uint64_t vmcb = (uint64_t)pmm_alloc();
  uint64_t iopm = (uint64_t)pmm_alloc_pages(IOPM_PAGES);
  uint64_t msrpm = (uint64_t)pmm_alloc_pages(MSRPM_PAGES);
  if (!vmcb || !iopm || !msrpm) {
    if (vmcb)
      pmm_free((void *)vmcb);
    if (iopm)
      pmm_free_pages((void *)iopm, IOPM_PAGES);
    if (msrpm)
      pmm_free_pages((void *)msrpm, MSRPM_PAGES);
    return -ENOMEM;
  }

  memset(hhdm(vmcb), 0, PAGE_SIZE);
  /* All bits set: every port and MSR exits to the hypervisor. */
  memset(hhdm(iopm), 0xFF, IOPM_PAGES * PAGE_SIZE);
  memset(hhdm(msrpm), 0xFF, MSRPM_PAGES * PAGE_SIZE);

  uint8_t *v = hhdm(vmcb);
  VD(v, VMCB_INTERCEPT_MISC1) = INTERCEPT_INTR | INTERCEPT_NMI | INTERCEPT_CPUID |
                                INTERCEPT_HLT | INTERCEPT_IOIO |
                                INTERCEPT_MSR | INTERCEPT_SHUTDOWN;
  VD(v, VMCB_INTERCEPT_MISC2) = INTERCEPT_VMRUN | INTERCEPT_XSETBV;
  VQ(v, VMCB_IOPM_BASE_PA) = iopm;
  VQ(v, VMCB_MSRPM_BASE_PA) = msrpm;
  VD(v, VMCB_GUEST_ASID) = vcpu->vm->asid;
  VQ(v, VMCB_NP_ENABLE) = 1;
  VQ(v, VMCB_N_CR3) = vcpu->vm->npt_root;
  VD(v, VMCB_CLEAN_BITS) = 0;
  /* The guest's PAT starts at the reset value. */
  VQ(v, VMCB_SAVE_G_PAT) = 0x0007040600070406ull;

  uint32_t xpages = avm_xsave_pages_needed();
  uint64_t xsave = 0;
  if (xpages) {
    xsave = (uint64_t)pmm_alloc_pages(xpages);
    if (!xsave) {
      pmm_free((void *)vmcb);
      pmm_free_pages((void *)iopm, IOPM_PAGES);
      pmm_free_pages((void *)msrpm, MSRPM_PAGES);
      return -ENOMEM;
    }
    memset(hhdm(xsave), 0, xpages * PAGE_SIZE);
  }

  vcpu->vmcb_pa = vmcb;
  vcpu->iopm_pa = iopm;
  vcpu->msrpm_pa = msrpm;
  vcpu->xsave_pa = xsave;
  vcpu->xcr0 = 1;  /* x87 only, as after reset */
  vcpu->last_apic_id = 0xFFFFFFFFu;
  vcpu->state_dirty = true;
  return 0;
}

void svm_vcpu_destroy(struct avm_vcpu *vcpu) {
  if (vcpu->vmcb_pa)
    pmm_free((void *)vcpu->vmcb_pa);
  if (vcpu->iopm_pa)
    pmm_free_pages((void *)vcpu->iopm_pa, IOPM_PAGES);
  if (vcpu->msrpm_pa)
    pmm_free_pages((void *)vcpu->msrpm_pa, MSRPM_PAGES);
  if (vcpu->xsave_pa)
    pmm_free_pages((void *)vcpu->xsave_pa, avm_xsave_pages_needed());
  vcpu->vmcb_pa = vcpu->iopm_pa = vcpu->msrpm_pa = vcpu->xsave_pa = 0;
}

/* Writes one segment in VMCB format: selector, 12-bit attributes (type,
 * S, DPL, P, AVL, L, DB, G), limit, base. */
static void seg_in(uint8_t *v, uint32_t off, const struct kvm_segment *s) {
  uint16_t attrib = 0;
  if (!s->unusable)
    attrib = (uint16_t)((s->type & 0xF) | (s->s << 4) | ((s->dpl & 3) << 5) |
                        (s->present << 7) | (s->avl << 8) | (s->l << 9) |
                        (s->db << 10) | (s->g << 11));
  VW(v, off) = s->selector;
  VW(v, off + 2) = attrib;
  VD(v, off + 4) = s->limit;
  VQ(v, off + 8) = s->base;
}

static void dt_in(uint8_t *v, uint32_t off, const struct kvm_dtable *d) {
  VD(v, off + 4) = d->limit;
  VQ(v, off + 8) = d->base;
}

/* Writes the full guest state from the vCPU's saved registers and special
 * registers.  Runs only after KVM_SET_REGS or KVM_SET_SREGS. */
void state_in(struct avm_vcpu *vcpu) {
  uint8_t *v = hhdm(vcpu->vmcb_pa);
  const struct kvm_sregs *s = &vcpu->sregs;

  seg_in(v, VMCB_SAVE_ES, &s->es);
  seg_in(v, VMCB_SAVE_CS, &s->cs);
  seg_in(v, VMCB_SAVE_SS, &s->ss);
  seg_in(v, VMCB_SAVE_DS, &s->ds);
  seg_in(v, VMCB_SAVE_FS, &s->fs);
  seg_in(v, VMCB_SAVE_GS, &s->gs);
  seg_in(v, VMCB_SAVE_TR, &s->tr);
  seg_in(v, VMCB_SAVE_LDTR, &s->ldt);
  dt_in(v, VMCB_SAVE_GDTR, &s->gdt);
  dt_in(v, VMCB_SAVE_IDTR, &s->idt);

  VB(v, VMCB_SAVE_CPL) = (uint8_t)(s->cs.dpl & 3);
  /* VMRUN rejects a guest without SVME in its EFER. */
  VQ(v, VMCB_SAVE_EFER) = s->efer | EFER_SVME;
  VQ(v, VMCB_SAVE_CR0) = s->cr0;
  VQ(v, VMCB_SAVE_CR2) = s->cr2;
  VQ(v, VMCB_SAVE_CR3) = s->cr3;
  VQ(v, VMCB_SAVE_CR4) = s->cr4;
  VQ(v, VMCB_SAVE_DR6) = 0xFFFF0FF0ull;
  VQ(v, VMCB_SAVE_DR7) = 0x400;
  VD(v, VMCB_INT_STATE) = 0;
  VD(v, VMCB_EXITINTINFO) = 0;
}

static void seg_out(uint8_t *v, uint32_t off, struct kvm_segment *s) {
  uint16_t attrib = VW(v, off + 2);
  s->selector = VW(v, off);
  s->type = attrib & 0xF;
  s->s = (attrib >> 4) & 1;
  s->dpl = (attrib >> 5) & 3;
  s->present = (attrib >> 7) & 1;
  s->avl = (attrib >> 8) & 1;
  s->l = (attrib >> 9) & 1;
  s->db = (attrib >> 10) & 1;
  s->g = (attrib >> 11) & 1;
  s->unusable = attrib == 0;
  s->padding = 0;
  s->limit = VD(v, off + 4);
  s->base = VQ(v, off + 8);
}

static void dt_out(uint8_t *v, uint32_t off, struct kvm_dtable *d) {
  d->limit = (uint16_t)VD(v, off + 4);
  d->base = VQ(v, off + 8);
  d->padding[0] = 0;
  d->padding[1] = 0;
  d->padding[2] = 0;
}

/* The special registers as the guest left them: the VMCB holds them after
 * each exit.  Only valid once the vCPU has entered and has no state pending. */
void svm_sregs_out(struct avm_vcpu *vcpu, struct kvm_sregs *s) {
  uint8_t *v = hhdm(vcpu->vmcb_pa);

  seg_out(v, VMCB_SAVE_ES, &s->es);
  seg_out(v, VMCB_SAVE_CS, &s->cs);
  seg_out(v, VMCB_SAVE_SS, &s->ss);
  seg_out(v, VMCB_SAVE_DS, &s->ds);
  seg_out(v, VMCB_SAVE_FS, &s->fs);
  seg_out(v, VMCB_SAVE_GS, &s->gs);
  seg_out(v, VMCB_SAVE_TR, &s->tr);
  seg_out(v, VMCB_SAVE_LDTR, &s->ldt);
  dt_out(v, VMCB_SAVE_GDTR, &s->gdt);
  dt_out(v, VMCB_SAVE_IDTR, &s->idt);

  s->cr0 = VQ(v, VMCB_SAVE_CR0);
  s->cr2 = VQ(v, VMCB_SAVE_CR2);
  s->cr3 = VQ(v, VMCB_SAVE_CR3);
  s->cr4 = VQ(v, VMCB_SAVE_CR4);
  s->cr8 = 0;
  s->efer = VQ(v, VMCB_SAVE_EFER) & ~EFER_SVME;
  memset(s->interrupt_bitmap, 0, sizeof(s->interrupt_bitmap));

  avm_irq_lock(vcpu->vm);
  uint64_t base = 0;
  if (avm_lapic_rdmsr(vcpu, MSR_APIC_BASE, &base) == 0)
    s->apic_base = base;
  avm_irq_unlock(vcpu->vm);
}

/* Linear base of a segment register, from the VMCB save area. */
static uint64_t seg_base(uint8_t *v, uint32_t seg) {
  static const uint64_t save[] = {VMCB_SAVE_ES, VMCB_SAVE_CS, VMCB_SAVE_SS,
                                  VMCB_SAVE_DS, VMCB_SAVE_FS, VMCB_SAVE_GS};
  return VQ(v, save[seg] + 8);
}
#define AVM_STR_TO_VMM 0

/* String I/O (INS and OUTS, with or without REP).  One exit moves as many
 * elements as fit in the run page.  RCX (under REP), RSI or RDI advance now,
 * and RIP stays on the instruction while REP has elements left.  INS data is
 * written to guest memory on re-entry.  The kernel reads and writes guest
 * memory directly, so guest paging must be off, as it is in real mode. */
int fill_string_io(struct avm_vcpu *vcpu, uint8_t *v, uint64_t info) {
  struct kvm_run *run = vcpu->run;
  bool in = info & IOIO_IN;
  bool rep = info & IOIO_REP;
  uint64_t size = (info & IOIO_SIZE8) ? 1 : (info & IOIO_SIZE16) ? 2 : 4;
  uint64_t mask = (info & IOIO_ADDR16) ? 0xFFFFull
                  : (info & IOIO_ADDR32) ? 0xFFFFFFFFull
                                         : ~0ull;
  /* INS always writes ES:DI.  OUTS reads from the segment the SEG field names. */
  uint32_t seg = in ? 0 : (info >> IOIO_SEG_SHIFT) & 7;
  if (seg > 5)
    return AVM_STR_ERROR;
  if (VQ(v, VMCB_SAVE_CR0) & CR0_PG) {
    kprintf("%s", ("[AVM] string I/O with paging on is not emulated\n"));
    return AVM_STR_ERROR;
  }

  uint64_t *idx_reg = in ? &vcpu->regs.rdi : &vcpu->regs.rsi;
  uint64_t start = *idx_reg & mask;
  uint64_t count = rep ? (vcpu->regs.rcx & mask) : 1;
  uint64_t cap = (AVM_PAGE_SIZE - AVM_IO_DATA_OFFSET) / size;
  if (count > cap)
    count = cap;
  uint64_t rip = VQ(v, VMCB_SAVE_RIP);
  uint64_t next_rip = VQ(v, VMCB_NRIP);
  if (count == 0) {
    vcpu->regs.rip = next_rip;
    avm_step_done(vcpu);
    return AVM_STR_IN_KERNEL;
  }

  uint64_t base = seg_base(v, seg);
  uint64_t step = (VQ(v, VMCB_SAVE_RFLAGS) & RFLAGS_DF) ? 0 - size : size;
  if (!in) {
    uint8_t *data = (uint8_t *)run + AVM_IO_DATA_OFFSET;
    for (uint64_t i = 0; i < count; i++) {
      uint64_t off = (start + i * step) & mask;
      if (avm_mmio_guest_read(vcpu->vm, base + off, data + i * size, size)) {
        kprintf("%s", ("[AVM] OUTS source is not in a memslot\n"));
        return AVM_STR_ERROR;
      }
    }
  }

  avm_set_addr_reg(idx_reg, mask, start + count * step);
  if (rep)
    avm_set_addr_reg(&vcpu->regs.rcx, mask, (vcpu->regs.rcx & mask) - count);
  bool more = rep && (vcpu->regs.rcx & mask) != 0;
  vcpu->regs.rip = more ? rip : next_rip;

  run->exit_reason = KVM_EXIT_IO;
  run->io.direction = in ? KVM_EXIT_IO_IN : KVM_EXIT_IO_OUT;
  run->io.size = (uint32_t)size;
  run->io.port = (uint16_t)(info >> 16);
  run->io.count = (uint32_t)count;
  run->io.data_offset = AVM_IO_DATA_OFFSET;
  if (in) {
    vcpu->io_str_pending = true;
    vcpu->io_str_size = (uint8_t)size;
    vcpu->io_str_count = count;
    vcpu->io_str_base = base;
    vcpu->io_str_start = start;
    vcpu->io_str_step = step;
    vcpu->io_str_mask = mask;
  }
  avm_step_done(vcpu);
  return AVM_STR_TO_VMM;
}

/* APIC MSRs go to the in-kernel LAPIC.  Anything else injects #GP and leaves
 * RIP on the instruction. */

/* XSETBV.  A guest may only set XCR0 to the host's own value, which is what
 * the host CPU reports to the guest.  SVM cannot intercept XGETBV, so a guest
 * that could pick a different XCR0 would read back the host's value and see
 * the wrong one.  Anything else faults in the guest, and so does XSETBV
 * without OSXSAVE in CR4.  The host's XCR0 is never written. */
void handle_xsetbv(struct avm_vcpu *vcpu, uint8_t *v) {
  if (!(VQ(v, VMCB_SAVE_CR4) & CR4_OSXSAVE)) {
    vcpu->pending_event = SVM_EVENTINJ_UD;
    return;
  }

  uint64_t val = (vcpu->regs.rdx << 32) | (vcpu->regs.rax & 0xFFFFFFFFu);
  bool valid = vcpu->regs.rcx == 0 && val == cpu_xsave_mask;
  if (!valid) {
    vcpu->pending_event = SVM_EVENTINJ_GP;
    return;
  }

  vcpu->xcr0 = val;
  vcpu->regs.rip = VQ(v, VMCB_NRIP);
  avm_step_done(vcpu);
}

bool svm_msr_in_vmcb(uint32_t msr) {
  switch (msr) {
  case MSR_EFER:
  case MSR_IA32_CR_PAT:
  case MSR_STAR:
  case MSR_LSTAR:
  case MSR_CSTAR:
  case MSR_SFMASK:
  case MSR_KERNEL_GS_BASE:
  case MSR_IA32_SYSENTER_CS:
  case MSR_IA32_SYSENTER_ESP:
  case MSR_IA32_SYSENTER_EIP:
  case MSR_FS_BASE:
  case MSR_GS_BASE:
    return true;
  default:
    return false;
  }
}

/* An address is canonical when bits 63:47 all equal bit 47. */
static bool svm_addr_canonical(uint64_t addr) {
  return (uint64_t)((int64_t)(addr << 16) >> 16) == addr;
}

/* Each PAT entry must be a memory type the CPU has: 0, 1, 4, 5, 6 or 7.  Types
 * 2 and 3 are reserved, and the bits above the type must be clear. */
static bool svm_pat_valid(uint64_t pat) {
  for (int i = 0; i < 8; i++) {
    uint8_t e = (uint8_t)(pat >> (8 * i));
    if ((e & 0xF8) || e == 2 || e == 3)
      return false;
  }
  return true;
}

int svm_msr_get(struct avm_vcpu *vcpu, uint32_t msr, uint64_t *val) {
  uint8_t *v = hhdm(vcpu->vmcb_pa);
  switch (msr) {
  case MSR_EFER:
    /* SVME is the VMM's bit for running guests, so the guest never sees it. */
    *val = VQ(v, VMCB_SAVE_EFER) & ~EFER_SVME;
    return 0;
  case MSR_IA32_CR_PAT:
    *val = VQ(v, VMCB_SAVE_G_PAT);
    return 0;
  case MSR_STAR:
    *val = VQ(v, VMCB_SAVE_STAR);
    return 0;
  case MSR_LSTAR:
    *val = VQ(v, VMCB_SAVE_LSTAR);
    return 0;
  case MSR_CSTAR:
    *val = VQ(v, VMCB_SAVE_CSTAR);
    return 0;
  case MSR_SFMASK:
    *val = VQ(v, VMCB_SAVE_SFMASK);
    return 0;
  case MSR_KERNEL_GS_BASE:
    *val = VQ(v, VMCB_SAVE_KERNEL_GS_BASE);
    return 0;
  case MSR_IA32_SYSENTER_CS:
    *val = VQ(v, VMCB_SAVE_SYSENTER_CS);
    return 0;
  case MSR_IA32_SYSENTER_ESP:
    *val = VQ(v, VMCB_SAVE_SYSENTER_ESP);
    return 0;
  case MSR_IA32_SYSENTER_EIP:
    *val = VQ(v, VMCB_SAVE_SYSENTER_EIP);
    return 0;
  case MSR_FS_BASE:
    *val = VQ(v, VMCB_SAVE_FS + 8);
    return 0;
  case MSR_GS_BASE:
    *val = VQ(v, VMCB_SAVE_GS + 8);
    return 0;
  default:
    return -EINVAL;
  }
}

/* Writes an MSR from svm_msr_in_vmcb.  Returns -EINVAL for a value the CPU
 * would refuse, which the guest sees as #GP.  The VMCB is the one copy of
 * the value, so this runs with the vCPU stopped, or from its own exit. */
int svm_msr_set(struct avm_vcpu *vcpu, uint32_t msr, uint64_t val) {
  uint8_t *v = hhdm(vcpu->vmcb_pa);
  switch (msr) {
  case MSR_EFER: {
    uint64_t cur = VQ(v, VMCB_SAVE_EFER);
    /* LMA is read-only, so the value's LMA is ignored, and so is its SVME. */
    if (val & ~(uint64_t)(EFER_WRITABLE | EFER_LMA | EFER_SVME))
      return -EINVAL;
    /* LME cannot change while paging is on, as on the CPU. */
    if (((cur ^ val) & EFER_LME) && (VQ(v, VMCB_SAVE_CR0) & CR0_PG))
      return -EINVAL;
    uint64_t next = (val & EFER_WRITABLE) | (cur & EFER_LMA) | EFER_SVME;
    VQ(v, VMCB_SAVE_EFER) = next;
    vcpu->sregs.efer = next & ~EFER_SVME;
    return 0;
  }
  case MSR_IA32_CR_PAT:
    if (!svm_pat_valid(val))
      return -EINVAL;
    VQ(v, VMCB_SAVE_G_PAT) = val;
    return 0;
  case MSR_STAR:
    VQ(v, VMCB_SAVE_STAR) = val;
    return 0;
  case MSR_LSTAR:
    if (!svm_addr_canonical(val))
      return -EINVAL;
    VQ(v, VMCB_SAVE_LSTAR) = val;
    return 0;
  case MSR_CSTAR:
    if (!svm_addr_canonical(val))
      return -EINVAL;
    VQ(v, VMCB_SAVE_CSTAR) = val;
    return 0;
  case MSR_SFMASK:
    VQ(v, VMCB_SAVE_SFMASK) = val;
    return 0;
  case MSR_KERNEL_GS_BASE:
    if (!svm_addr_canonical(val))
      return -EINVAL;
    VQ(v, VMCB_SAVE_KERNEL_GS_BASE) = val;
    return 0;
  case MSR_IA32_SYSENTER_CS:
    VQ(v, VMCB_SAVE_SYSENTER_CS) = val;
    return 0;
  case MSR_IA32_SYSENTER_ESP:
    VQ(v, VMCB_SAVE_SYSENTER_ESP) = val;
    return 0;
  case MSR_IA32_SYSENTER_EIP:
    VQ(v, VMCB_SAVE_SYSENTER_EIP) = val;
    return 0;
  case MSR_FS_BASE:
    if (!svm_addr_canonical(val))
      return -EINVAL;
    VQ(v, VMCB_SAVE_FS + 8) = val;
    vcpu->sregs.fs.base = val;
    return 0;
  case MSR_GS_BASE:
    if (!svm_addr_canonical(val))
      return -EINVAL;
    VQ(v, VMCB_SAVE_GS + 8) = val;
    vcpu->sregs.gs.base = val;
    return 0;
  default:
    return -EINVAL;
  }
}
