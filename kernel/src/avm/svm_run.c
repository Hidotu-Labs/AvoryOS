#include "svm_internal.h"

#define RFLAGS_IF (1ull << 9)
#define RFLAGS_TF (1ull << 8)
/* Each CPU's host FPU/SIMD save area, used around every VMRUN.  Static rather
 * than from the page allocator, to tell an allocator fault from a stray write:
 * the page was seen holding kernel pointers. */
static uint8_t host_xsave_area[MAX_CPUS][4096] __attribute__((aligned(4096)));

/* The general registers VMRUN reads from the VMCB.  RAX, RSP, RIP and RFLAGS
 * are copied here; the other GPRs go through svm_run_vcpu. */
static void gprs_in(struct avm_vcpu *vcpu) {
  uint8_t *v = hhdm(vcpu->vmcb_pa);
  bool db_trap = vcpu->singlestep || vcpu->nmi_singlestep;
  VQ(v, VMCB_SAVE_RAX) = vcpu->regs.rax;
  VQ(v, VMCB_SAVE_RSP) = vcpu->regs.rsp;
  VQ(v, VMCB_SAVE_RIP) = vcpu->regs.rip;
  /* Single-step sets TF and traps each instruction (#DB, intercepted).  The
   * VMM never sees TF in the registers it reads back. */
  VQ(v, VMCB_SAVE_RFLAGS) = vcpu->regs.rflags | 2 | (db_trap ? RFLAGS_TF : 0);
  VD(v, VMCB_INTERCEPT_EXC) = db_trap ? EXCP_DB_INTERCEPT : 0;
}

static void gprs_out(struct avm_vcpu *vcpu) {
  uint8_t *v = hhdm(vcpu->vmcb_pa);
  bool db_trap = vcpu->singlestep || vcpu->nmi_singlestep;
  vcpu->regs.rax = VQ(v, VMCB_SAVE_RAX);
  vcpu->regs.rsp = VQ(v, VMCB_SAVE_RSP);
  vcpu->regs.rip = VQ(v, VMCB_SAVE_RIP);
  vcpu->regs.rflags = VQ(v, VMCB_SAVE_RFLAGS) & ~(db_trap ? RFLAGS_TF : 0);
}

/* Puts a value from the VMM's IN reply into the low bytes of RAX.  A 32-bit
 * IN zero-extends, as on hardware. */
static void apply_io_in(struct avm_vcpu *vcpu) {
  uint64_t value = 0;
  memcpy(&value, (uint8_t *)vcpu->run + AVM_IO_DATA_OFFSET, vcpu->io_in_size);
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

/* A PIO write to a registered ioeventfd signals it, and the guest resumes. */
static bool try_ioeventfd_pio(struct avm_vcpu *vcpu, uint8_t *v) {
  uint64_t info = VQ(v, VMCB_EXITINFO1);
  if (info & (IOIO_STRING | IOIO_REP | IOIO_IN))
    return false;
  uint32_t size = (info & (1u << 4)) ? 1 : (info & (1u << 5)) ? 2 : 4;
  uint64_t value = VQ(v, VMCB_SAVE_RAX) & ((1ull << (size * 8)) - 1);
  if (!avm_ioeventfd_write(vcpu->vm, true, (uint16_t)(info >> 16), size, value))
    return false;
  vcpu->regs.rip = VQ(v, VMCB_NRIP);
  avm_step_done(vcpu);
  return true;
}

/* PIC and PIT ports are handled here, so the guest never exits for them.
 * Returns false for anything else, including string and REP forms. */
static bool try_inkernel_io(struct avm_vcpu *vcpu, uint8_t *v) {
  uint64_t info = VQ(v, VMCB_EXITINFO1);
  if (info & (IOIO_STRING | IOIO_REP))
    return false;
  if (!(info & IOIO_SIZE8))
    return false;

  bool in = info & IOIO_IN;
  uint16_t port = (uint16_t)(info >> 16);
  uint8_t value = in ? 0 : (uint8_t)vcpu->regs.rax;
  if (!avm_irq_io(vcpu->vm, port, in, &value))
    return false;

  if (in)
    vcpu->regs.rax = (vcpu->regs.rax & ~0xFFull) | value;
  vcpu->regs.rip = VQ(v, VMCB_NRIP);
  avm_step_done(vcpu);
  return true;
}

/* Writes the VMM's INS data into guest memory, on re-entry after the exit. */
static bool apply_string_in(struct avm_vcpu *vcpu) {
  const uint8_t *data = (const uint8_t *)vcpu->run + AVM_IO_DATA_OFFSET;
  vcpu->io_str_pending = false;
  for (uint64_t i = 0; i < vcpu->io_str_count; i++) {
    uint64_t off = (vcpu->io_str_start + i * vcpu->io_str_step) & vcpu->io_str_mask;
    if (avm_mmio_guest_write(vcpu->vm, vcpu->io_str_base + off,
                             data + i * vcpu->io_str_size, vcpu->io_str_size))
      return false;
  }
  return true;
}

static void fill_io_exit(struct avm_vcpu *vcpu, uint8_t *v) {
  struct kvm_run *run = vcpu->run;
  uint64_t info = VQ(v, VMCB_EXITINFO1);
  bool in = info & 1;
  uint8_t size = (info & (1u << 4)) ? 1 : (info & (1u << 5)) ? 2 : 4;

  run->exit_reason = KVM_EXIT_IO;
  run->io.direction = in ? KVM_EXIT_IO_IN : KVM_EXIT_IO_OUT;
  run->io.size = size;
  run->io.port = (uint16_t)(info >> 16);
  run->io.count = 1;
  run->io.data_offset = AVM_IO_DATA_OFFSET;

  if (in) {
    vcpu->io_in_pending = true;
    vcpu->io_in_size = size;
  } else {
    uint64_t value = VQ(v, VMCB_SAVE_RAX);
    memcpy((uint8_t *)run + AVM_IO_DATA_OFFSET, &value, size);
  }
  vcpu->regs.rip = VQ(v, VMCB_NRIP);
  avm_step_done(vcpu);
}

/* CPUID from the vCPU's table.  Leaf 1 ECX.OSXSAVE follows the guest's CR4,
 * as it does on hardware, because the guest only sees XSAVE once it has
 * enabled it. */
static void handle_cpuid(struct avm_vcpu *vcpu, uint8_t *v) {
  /* A leaf the table does not have reads as zero, as KVM returns it.  The
   * lookup leaves the output alone when it finds nothing. */
  uint32_t r[4] = {0, 0, 0, 0};
  uint32_t leaf = (uint32_t)vcpu->regs.rax;
  avm_cpuid_lookup(vcpu, leaf, (uint32_t)vcpu->regs.rcx, r);
  if (leaf == 1) {
    if (VQ(v, VMCB_SAVE_CR4) & CR4_OSXSAVE)
      r[2] |= 1u << 27;
    else
      r[2] &= ~(1u << 27);
  }
  vcpu->regs.rax = r[0];
  vcpu->regs.rbx = r[1];
  vcpu->regs.rcx = r[2];
  vcpu->regs.rdx = r[3];
  vcpu->regs.rip = VQ(v, VMCB_NRIP);
  avm_step_done(vcpu);
}

/* The guest's RDMSR and WRMSR.  The APIC's MSRs go to the LAPIC, and the rest
 * go through avm_msr_get and avm_msr_set, which send the VMCB's MSRs to the
 * VMCB and the others to the VMM's store.  Anything neither handles is #GP.
 * The LAPIC branch comes first because avm_msr_get takes the IRQ lock for it,
 * and handle_msr already holds that lock. */
static bool guest_msr_read(struct avm_vcpu *vcpu, uint32_t msr, uint64_t *val) {
  if (avm_lapic_owns_msr(msr))
    return avm_lapic_rdmsr(vcpu, msr, val) == 0;
  return avm_msr_get(vcpu, msr, val) == 0;
}

static bool guest_msr_write(struct avm_vcpu *vcpu, uint32_t msr, uint64_t val) {
  if (avm_lapic_owns_msr(msr))
    return avm_lapic_wrmsr(vcpu, msr, val) == 0;
  return avm_msr_set(vcpu, msr, val) == 0;
}

static void handle_msr(struct avm_vcpu *vcpu, uint8_t *v) {
  bool write = VQ(v, VMCB_EXITINFO1) & 1;
  uint32_t msr = (uint32_t)vcpu->regs.rcx;
  bool ok;

  avm_irq_lock(vcpu->vm);
  if (write && msr == X2APIC_MSR_ICR) {
    /* The ICR is handled here rather than in the LAPIC, because it sends to
     * other vCPUs.  The destination is the high dword in x2APIC mode. */
    if (!vcpu->vm->irqchip) {
      ok = false;
    } else {
      uint64_t val = (vcpu->regs.rdx << 32) | (vcpu->regs.rax & 0xFFFFFFFFu);
      avm_smp_write_icr(vcpu, (uint32_t)(val >> 32), (uint32_t)val, true);
      ok = true;
    }
  } else if (write && msr == X2APIC_MSR_SELF_IPI) {
    uint64_t val = (vcpu->regs.rdx << 32) | (vcpu->regs.rax & 0xFFFFFFFFu);
    if (!vcpu->vm->irqchip || (val & ~0xFFull)) {
      ok = false;
    } else {
      avm_smp_write_icr(vcpu, 0, (1u << 18) | (uint32_t)val, true);
      ok = true;
    }
  } else if (write) {
    uint64_t val = (vcpu->regs.rdx << 32) | (vcpu->regs.rax & 0xFFFFFFFFu);
    ok = guest_msr_write(vcpu, msr, val);
  } else {
    uint64_t val = 0;
    ok = guest_msr_read(vcpu, msr, &val);
    if (ok) {
      vcpu->regs.rax = val & 0xFFFFFFFFu;
      vcpu->regs.rdx = val >> 32;
    }
  }
  avm_irq_unlock(vcpu->vm);

  if (ok) {
    vcpu->regs.rip = VQ(v, VMCB_NRIP);
    avm_step_done(vcpu);
    return;
  }
  vcpu->pending_event = SVM_EVENTINJ_GP;
}

/* XSAVE area size in pages, for the state the CPU currently enables.  Zero
 * when the CPU has no XSAVE, and the state is then not switched. */
uint32_t avm_xsave_pages_needed(void) {
  if (!cpu_has_xsave_flag)
    return 0;
  uint32_t a, b, c, d;
  svm_cpuid(0xD, 0, &a, &b, &c, &d);
  return (b + PAGE_SIZE - 1) / PAGE_SIZE;
}

static inline void xsave_to(void *area, uint64_t mask) {
  __asm__ volatile("xsave (%0)"
                   :
                   : "r"(area), "a"((uint32_t)mask), "d"((uint32_t)(mask >> 32))
                   : "memory");
}

static inline void xrstor_from(void *area, uint64_t mask) {
  __asm__ volatile("xrstor (%0)"
                   :
                   : "r"(area), "a"((uint32_t)mask), "d"((uint32_t)(mask >> 32))
                   : "memory");
}

/* The host's FPU/SIMD state goes to this CPU's area, and the guest's comes
 * in.  The reverse happens on exit.  Interrupts are off, so the host thread
 * cannot be switched while its state is out of the registers. */
/* XRSTOR faults (#GP) on a header it does not accept.  Checks the header of an
 * area before it is restored.  A bad one is logged with its physical address,
 * then rebuilt to the initial state, so the restore cannot fault. */
static void xsave_check(uint8_t *area, uint64_t pa, const char *where) {
  uint64_t comp, bv;
  uint32_t mxcsr;
  bool bad = false;

  memcpy(&comp, area + 520, sizeof(comp));
  memcpy(&bv, area + 512, sizeof(bv));
  memcpy(&mxcsr, area + 24, sizeof(mxcsr));
  if (comp || (bv & ~cpu_xsave_mask))
    bad = true;
  for (uint32_t i = 528; i < 576 && !bad; i++)
    if (area[i])
      bad = true;
  if ((bv & 2) && (mxcsr & ~0xFFBFu))
    bad = true;
  if (!bad)
    return;

  kprintf("%s", ("[AVM] bad XSAVE header ("));
  kprintf("%s", (where));
  kprintf("%s", (") at pa="));
  kprintf("0x%016llX", (unsigned long long)(pa));
  kprintf("%s", (" xstate_bv="));
  kprintf("0x%016llX", (unsigned long long)(bv));
  kprintf("%s", (" xcomp_bv="));
  kprintf("0x%016llX", (unsigned long long)(comp));
  kprintf("%s", (" mxcsr="));
  kprintf("0x%016llX", (unsigned long long)(mxcsr));
  kprintf("%s", (" mask="));
  kprintf("0x%016llX", (unsigned long long)(cpu_xsave_mask));
  kprintf("%s", ("\n"));

  memset(area, 0, 576);
  area[0] = 0x7F;   /* FCW = 0x037F, the reset value */
  area[1] = 0x03;
  area[24] = 0x80;  /* MXCSR = 0x1F80, the reset value */
  area[25] = 0x1F;
}

void fpu_guest_enter(struct avm_vcpu *vcpu, uint32_t cpu) {
  if (!vcpu->xsave_pa || cpu >= MAX_CPUS)
    return;
  xsave_to(host_xsave_area[cpu], cpu_xsave_mask);
  xsave_check(hhdm(vcpu->xsave_pa), vcpu->xsave_pa, "guest");
  xrstor_from(hhdm(vcpu->xsave_pa), cpu_xsave_mask);
}

void fpu_guest_exit(struct avm_vcpu *vcpu, uint32_t cpu) {
  if (!vcpu->xsave_pa || cpu >= MAX_CPUS)
    return;
  xsave_to(hhdm(vcpu->xsave_pa), cpu_xsave_mask);
  xsave_check(host_xsave_area[cpu], (uint64_t)host_xsave_area[cpu], "host");
  xrstor_from(host_xsave_area[cpu], cpu_xsave_mask);
}

static void internal_error(struct avm_vcpu *vcpu, uint64_t code) {
  kprintf("%s", ("[AVM] unhandled VM exit code="));
  kprintf("0x%016llX", (unsigned long long)(code));
  kprintf("%s", ("\n"));
  vcpu->run->exit_reason = KVM_EXIT_INTERNAL_ERROR;
  vcpu->run->internal.suberror = KVM_INTERNAL_ERROR_UNEXPECTED_EXIT_REASON;
  vcpu->run->internal.ndata = 1;
  vcpu->run->internal.data[0] = code;
}

/* A signal that the run does not block ends KVM_RUN with KVM_EXIT_INTR, so the
 * VMM can handle it and enter again.  The run's mask is the one from
 * KVM_SET_SIGNAL_MASK when the VMM set one, and the thread's own mask otherwise.
 * Signals that are ignored, or that default to ignore, do not count, as in
 * thread_has_pending_signal. */
static bool run_signal_pending(const struct avm_vcpu *vcpu) {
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

/* Reports a single-step to the VMM: the next RIP, the CS base included. */
static void report_step(struct avm_vcpu *vcpu, uint8_t *v) {
  struct kvm_run *run = vcpu->run;
  run->exit_reason = KVM_EXIT_DEBUG;
  run->debug.arch.exception = 1;
  run->debug.arch.pc = VQ(v, VMCB_SAVE_CS + 8) + vcpu->regs.rip;
  run->debug.arch.dr6 = VQ(v, VMCB_SAVE_DR6);
  run->debug.arch.dr7 = VQ(v, VMCB_SAVE_DR7);
}

/* A triple fault ends the guest, and the state that led to it is the only clue.
 * Logs the CS:RIP and the bytes there, and the control registers. */
static void klog_byte(uint8_t b) {
  static const char hex[] = "0123456789ABCDEF";
  char s[3] = {hex[b >> 4], hex[b & 15], 0};
  kprintf("%s", (s));
}

static void report_shutdown(struct avm_vcpu *vcpu, uint8_t *v) {
  uint64_t cs_base = VQ(v, VMCB_SAVE_CS + 8);
  uint64_t rip = VQ(v, VMCB_SAVE_RIP);
  uint16_t cs_sel = *(volatile uint16_t *)(v + VMCB_SAVE_CS);
  uint8_t code[16];
  memset(code, 0xFF, sizeof(code));
  avm_mmio_guest_read(vcpu->vm, cs_base + rip, code, sizeof(code));
  kprintf("%s", ("[AVM] guest triple fault vcpu="));
  kprintf("%llu", (unsigned long long)(vcpu->id));
  kprintf("%s", (" cs="));
  kprintf("0x%016llX", (unsigned long long)(cs_sel));
  kprintf("%s", (" rip="));
  kprintf("0x%016llX", (unsigned long long)(rip));
  kprintf("%s", (" cs_base="));
  kprintf("0x%016llX", (unsigned long long)(cs_base));
  kprintf("%s", ("\n[AVM]   cr0="));
  kprintf("0x%016llX", (unsigned long long)(VQ(v, VMCB_SAVE_CR0)));
  kprintf("%s", (" cr3="));
  kprintf("0x%016llX", (unsigned long long)(VQ(v, VMCB_SAVE_CR3)));
  kprintf("%s", (" cr4="));
  kprintf("0x%016llX", (unsigned long long)(VQ(v, VMCB_SAVE_CR4)));
  kprintf("%s", (" efer="));
  kprintf("0x%016llX", (unsigned long long)(VQ(v, VMCB_SAVE_EFER)));
  kprintf("%s", (" rflags="));
  kprintf("0x%016llX", (unsigned long long)(VQ(v, VMCB_SAVE_RFLAGS)));
  kprintf("%s", ("\n[AVM]   code at cs:rip:"));
  for (int i = 0; i < 16; i++) {
    kprintf("%s", (" "));
    klog_byte(code[i]);
  }
  kprintf("%s", ("\n"));
}

static void report_invalid_entry(struct avm_vcpu *vcpu, uint8_t *v) {
  kprintf("%s", ("[AVM] invalid guest state (VMEXIT_INVALID) vcpu="));
  kprintf("%llu", (unsigned long long)(vcpu->id));
  kprintf("%s", (" cs="));
  kprintf("0x%016llX", (unsigned long long)(VW(v, VMCB_SAVE_CS)));
  kprintf("%s", (" rip="));
  kprintf("0x%016llX", (unsigned long long)(VQ(v, VMCB_SAVE_RIP)));
  kprintf("%s", (" cr0="));
  kprintf("0x%016llX", (unsigned long long)(VQ(v, VMCB_SAVE_CR0)));
  kprintf("%s", (" cr3="));
  kprintf("0x%016llX", (unsigned long long)(VQ(v, VMCB_SAVE_CR3)));
  kprintf("%s", (" cr4="));
  kprintf("0x%016llX", (unsigned long long)(VQ(v, VMCB_SAVE_CR4)));
  kprintf("%s", (" efer="));
  kprintf("0x%016llX", (unsigned long long)(VQ(v, VMCB_SAVE_EFER)));
  kprintf("%s", (" rflags="));
  kprintf("0x%016llX", (unsigned long long)(VQ(v, VMCB_SAVE_RFLAGS)));
  kprintf("%s", ("\n"));
}

int svm_vcpu_run(struct avm_vcpu *vcpu) {
  if (!svm_supported())
    return -EOPNOTSUPP;

  uint8_t *v = hhdm(vcpu->vmcb_pa);
  struct kvm_run *run = vcpu->run;

  /* immediate_exit is set by the VMM to return from KVM_RUN before any state
   * is consumed. */
  if (run->immediate_exit) {
    run->exit_reason = KVM_EXIT_INTR;
    return -EINTR;
  }
  if (vcpu->io_in_pending)
    apply_io_in(vcpu);
  if (vcpu->io_str_pending && !apply_string_in(vcpu)) {
    run->exit_reason = KVM_EXIT_INTERNAL_ERROR;
    run->internal.suberror = KVM_INTERNAL_ERROR_UNEXPECTED_EXIT_REASON;
    return 0;
  }
  avm_mmio_complete(vcpu);

  for (;;) {
    if (run_signal_pending(vcpu)) {
      run->exit_reason = KVM_EXIT_INTR;
      return -EINTR;
    }
    if (vcpu->step_exit) {
      vcpu->step_exit = false;
      report_step(vcpu, v);
      return 0;
    }
    /* An application processor waits here until its SIPI has arrived. */
    if (vcpu->mp_state != AVM_MP_RUNNABLE &&
        !avm_smp_wait_runnable(vcpu, run_signal_pending)) {
      run->exit_reason = KVM_EXIT_INTR;
      return -EINTR;
    }
    if (vcpu->state_dirty) {
      state_in(vcpu);
      vcpu->state_dirty = false;
    }
    gprs_in(vcpu);

    /* From here to the end of the entry, interrupts are off.  The vCPU is
     * marked in-guest before the interrupt check, so a kick queued by another
     * CPU either arrives as a physical interrupt or was already queued for
     * the check to see. */
    hal_irq_state_t flags = hal_irq_save();
    uint32_t cpu = cpu_get_current()->cpu_id;
    if (cpu >= MAX_CPUS) {
      hal_irq_restore(flags);
      return -EINVAL;
    }
    if (!cpu_ready[cpu]) {
      int err = svm_cpu_enable();
      if (err) {
        hal_irq_restore(flags);
        return err;
      }
    }
    vcpu->host_apic_id = cpu_get_current()->apic_id;
    vcpu->host_cpu = cpu;
    vcpu->last_apic_id = vcpu->host_apic_id;
    vcpu->entered = true;
    __atomic_store_n(&vcpu->in_guest, true, __ATOMIC_RELEASE);

    /* Intercept IRET only while an NMI is active so we unmask NMIs on return. */
    if (vcpu->nmi_masked)
      VD(v, VMCB_INTERCEPT_MISC1) |= INTERCEPT_IRET;
    else
      VD(v, VMCB_INTERCEPT_MISC1) &= ~INTERCEPT_IRET;

    /* Deliver an unmasked NMI first (independent of RFLAGS.IF), then the
     * highest-priority LAPIC/PIC interrupt if IF and shadow permit. */
    if (!vcpu->pending_event) {
      if (vcpu->nmi_iret_grace) {
        vcpu->nmi_iret_grace = false;
      } else if (__atomic_load_n(&vcpu->nmi_pending, __ATOMIC_ACQUIRE) &&
                 !vcpu->nmi_masked && !(VD(v, VMCB_INT_STATE) & 1)) {
        __atomic_store_n(&vcpu->nmi_pending, false, __ATOMIC_RELEASE);
        vcpu->nmi_masked = true;
        VD(v, VMCB_INTERCEPT_MISC1) |= INTERCEPT_IRET;
        vcpu->pending_event = SVM_EVENTINJ_NMI;
      }
    }

    if (!vcpu->pending_event && (vcpu->regs.rflags & RFLAGS_IF) &&
        !vcpu->block_irq && !(VD(v, VMCB_INT_STATE) & 1)) {
      int vector = avm_irq_next_vector(vcpu);
      if (vector >= 0)
        vcpu->pending_event = SVM_EVENTINJ_VALID | (uint64_t)vector;
    }

    /* Arm a host timer for the next guest deadline.  Its interrupt forces an
     * exit, and the loop delivers the guest timer then. */
    avm_irq_arm_timer(vcpu);

    VQ(v, VMCB_EVENTINJ) = vcpu->pending_event;
    vcpu->pending_event = 0;
    /* Flush the guest TLB on every entry.  Correct but slow; it means a NPT
     * change needs no more than a kick to take effect. */
    VB(v, VMCB_TLB_CONTROL) = 1;

    fpu_guest_enter(vcpu, cpu);
    __atomic_store_n(&vcpu->in_vmrun, true, __ATOMIC_SEQ_CST);
    svm_run_vcpu(vcpu->vmcb_pa, host_vmcb_pa[cpu], &vcpu->regs);
    __atomic_store_n(&vcpu->in_vmrun, false, __ATOMIC_SEQ_CST);
    fpu_guest_exit(vcpu, cpu);
    __atomic_store_n(&vcpu->in_guest, false, __ATOMIC_RELEASE);
    hal_irq_restore(flags);
    gprs_out(vcpu);
    uint64_t code = VQ(v, VMCB_EXITCODE);
    /* Preserve any hardware interrupt/exception/NMI whose IDT delivery was
     * interrupted by this exit, so it is re-injected on the next VMRUN. */
    if (!vcpu->pending_event && code != SVM_EXIT_SHUTDOWN &&
        code != SVM_EXIT_INVALID) {
      uint32_t exit_int = VD(v, VMCB_EXITINTINFO);
      uint32_t type = (exit_int >> 8) & 7;
      if ((exit_int & SVM_EVENTINJ_VALID) && type != 4) {
        uint32_t err = VD(v, VMCB_EXITINTINFO_ERR);
        vcpu->pending_event = ((uint64_t)err << 32) | exit_int;
      }
    }
    switch (code) {
    case SVM_EXIT_INTR:
    case SVM_EXIT_NMI:
    case SVM_EXIT_SMI:
    case SVM_EXIT_INIT:
      /* A host interrupt/event arrived while the guest ran.  Resume. */
      continue;
    case SVM_EXIT_IRET:
      /* NMI handler completed: unmask NMIs and let IRET execute on re-entry
       * before injecting any further NMI.  If another NMI is already queued,
       * trap right after IRET via TF so we regain control even with IF=0. */
      vcpu->nmi_masked = false;
      vcpu->nmi_iret_grace = true;
      if (__atomic_load_n(&vcpu->nmi_pending, __ATOMIC_ACQUIRE))
        vcpu->nmi_singlestep = true;
      VD(v, VMCB_INTERCEPT_MISC1) &= ~INTERCEPT_IRET;
      continue;
    case SVM_EXIT_CPUID:
      handle_cpuid(vcpu, v);
      continue;
    case SVM_EXIT_XSETBV:
      handle_xsetbv(vcpu, v);
      continue;
    case SVM_EXIT_MSR:
      handle_msr(vcpu, v);
      continue;
    case SVM_EXIT_HLT:
      vcpu->regs.rip = VQ(v, VMCB_NRIP);
      avm_step_done(vcpu);
      /* With an in-kernel interrupt controller the halt waits here, as KVM does:
       * a device interrupt raised later wakes it through an NMI kick.  Only a
       * signal returns it to the VMM.  Without one, the VMM handles the halt. */
      /* With IF clear nothing in the kernel can wake the CPU, so the VMM sees
       * the halt, as it did before.  With IF set, the halt waits here. */
      if (vcpu->vm->irqchip && (vcpu->regs.rflags & RFLAGS_IF)) {
        bool woke = avm_irq_wait(vcpu, true, run_signal_pending);
        if (woke)
          continue;
        run->exit_reason = KVM_EXIT_INTR;
        return -EINTR;
      }
      run->exit_reason = KVM_EXIT_HLT;
      return 0;
    case SVM_EXIT_IOIO: {
      uint64_t info = VQ(v, VMCB_EXITINFO1);
      if (try_ioeventfd_pio(vcpu, v) || try_inkernel_io(vcpu, v))
        continue;
      if (info & IOIO_STRING) {
        int r = fill_string_io(vcpu, v, info);
        if (r == AVM_STR_IN_KERNEL)
          continue;
        if (r == AVM_STR_ERROR) {
          run->exit_reason = KVM_EXIT_INTERNAL_ERROR;
          run->internal.suberror = KVM_INTERNAL_ERROR_UNEXPECTED_EXIT_REASON;
        }
        return 0;
      }
      fill_io_exit(vcpu, v);
      return 0;
    }
    case SVM_EXIT_SHUTDOWN:
      report_shutdown(vcpu, v);
      run->exit_reason = KVM_EXIT_SHUTDOWN;
      return 0;
    case SVM_EXIT_EXCP_DB:
      if (vcpu->nmi_singlestep) {
        vcpu->nmi_singlestep = false;
        VQ(v, VMCB_SAVE_DR6) &= ~(1ull << 14);
        if (!vcpu->singlestep)
          continue;
      }
      if (vcpu->singlestep) {
        /* A single-step trap, after the instruction, so RIP is the next one. */
        report_step(vcpu, v);
        return 0;
      }
      run->exit_reason = KVM_EXIT_EXCEPTION;
      run->ex.exception = 1;
      run->ex.error_code = (uint32_t)VQ(v, VMCB_EXITINFO1);
      return 0;
    case SVM_EXIT_INVALID:
      report_invalid_entry(vcpu, v);
      run->exit_reason = KVM_EXIT_FAIL_ENTRY;
      run->fail_entry.hardware_entry_failure_reason = code;
      run->fail_entry.cpu = vcpu->id;
      return 0;
    case SVM_EXIT_NPF:
      /* A memory access outside every memslot: a device register, or memory
       * the VMM answers.  The kernel models the APIC and IOAPIC. */
      switch (avm_mmio_fault(vcpu, VQ(v, VMCB_EXITINFO2))) {
      case AVM_MMIO_HANDLED:
        continue;
      case AVM_MMIO_TO_VMM:
        return 0;
      default:
        kprintf("%s", ("[AVM] undecodable MMIO access at gpa="));
        kprintf("0x%016llX", (unsigned long long)(VQ(v, VMCB_EXITINFO2)));
        kprintf("%s", ("\n"));
        internal_error(vcpu, code);
        return 0;
      }
    default:
      if (code >= SVM_EXIT_EXCP_BASE && code <= SVM_EXIT_EXCP_LAST) {
        run->exit_reason = KVM_EXIT_EXCEPTION;
        run->ex.exception = (uint32_t)(code - SVM_EXIT_EXCP_BASE);
        run->ex.error_code = (uint32_t)VQ(v, VMCB_EXITINFO1);
        return 0;
      }
      internal_error(vcpu, code);
      return 0;
    }
  }
}
