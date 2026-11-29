"""Verify AVM multi-vCPU LAPIC ICR IPIs, NMI/IRET, and SVM exception/shutdown paths."""

from boot_probe import run_probe


INIT = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <unistd.h>

/* Minimal KVM UAPI definitions matching kernel/src/avm/avm_uapi.h */
#define KVMIO 0xAE
#define KVM_IOC(dir, type, nr, size) \
    (((uint32_t)(dir) << 30) | ((uint32_t)(size) << 16) | \
     ((uint32_t)(type) << 8) | (uint32_t)(nr))
#define KVM_IOC_NONE  0u
#define KVM_IOC_WRITE 1u
#define KVM_IOC_READ  2u

#define KVM_CREATE_VM              KVM_IOC(KVM_IOC_NONE, KVMIO, 0x01, 0)
#define KVM_CREATE_VCPU            KVM_IOC(KVM_IOC_NONE, KVMIO, 0x41, 0)
#define KVM_SET_USER_MEMORY_REGION KVM_IOC(KVM_IOC_WRITE, KVMIO, 0x46, sizeof(struct kvm_userspace_memory_region))
#define KVM_CREATE_IRQCHIP         KVM_IOC(KVM_IOC_NONE, KVMIO, 0x60, 0)
#define KVM_RUN                    KVM_IOC(KVM_IOC_NONE, KVMIO, 0x80, 0)
#define KVM_SET_REGS               KVM_IOC(KVM_IOC_WRITE, KVMIO, 0x82, sizeof(struct kvm_regs))
#define KVM_SET_SREGS              KVM_IOC(KVM_IOC_WRITE, KVMIO, 0x84, sizeof(struct kvm_sregs))
#define KVM_GET_LAPIC              KVM_IOC(KVM_IOC_READ, KVMIO, 0x8E, sizeof(struct kvm_lapic_state))
#define KVM_SET_LAPIC              KVM_IOC(KVM_IOC_WRITE, KVMIO, 0x8F, sizeof(struct kvm_lapic_state))

#define KVM_EXIT_EXCEPTION      1
#define KVM_EXIT_IO             2
#define KVM_EXIT_DEBUG          4
#define KVM_EXIT_HLT            5
#define KVM_EXIT_MMIO           6
#define KVM_EXIT_SHUTDOWN       8
#define KVM_EXIT_FAIL_ENTRY     9
#define KVM_EXIT_INTR           10
#define KVM_EXIT_INTERNAL_ERROR 17

struct kvm_userspace_memory_region {
    uint32_t slot;
    uint32_t flags;
    uint64_t guest_phys_addr;
    uint64_t memory_size;
    uint64_t userspace_addr;
};

struct kvm_regs {
    uint64_t rax, rbx, rcx, rdx;
    uint64_t rsi, rdi, rsp, rbp;
    uint64_t r8, r9, r10, r11;
    uint64_t r12, r13, r14, r15;
    uint64_t rip, rflags;
};

struct kvm_segment {
    uint64_t base;
    uint32_t limit;
    uint16_t selector;
    uint8_t type;
    uint8_t present, dpl, db, s, l, g, avl;
    uint8_t unusable;
    uint8_t padding;
};

struct kvm_dtable {
    uint64_t base;
    uint16_t limit;
    uint16_t padding[3];
};

struct kvm_sregs {
    struct kvm_segment cs, ds, es, fs, gs, ss;
    struct kvm_segment tr, ldt;
    struct kvm_dtable gdt, idt;
    uint64_t cr0, cr2, cr3, cr4, cr8;
    uint64_t efer;
    uint64_t apic_base;
    uint64_t interrupt_bitmap[4];
};

struct kvm_lapic_state {
    char regs[0x400];
};

struct kvm_run {
    uint8_t request_interrupt_window;
    uint8_t immediate_exit;
    uint8_t padding1[6];
    uint32_t exit_reason;
    uint8_t ready_for_interrupt_injection;
    uint8_t if_flag;
    uint16_t flags;
    uint64_t cr8;
    uint64_t apic_base;
    union {
        struct { uint64_t hardware_exit_reason; } hw;
        struct { uint64_t hardware_entry_failure_reason; uint32_t cpu; } fail_entry;
        struct { uint32_t exception; uint32_t error_code; } ex;
        struct { uint32_t suberror; uint32_t ndata; uint64_t data[16]; } internal;
        uint8_t pad[256];
    };
};

#define GUEST_MEM_SIZE (256 * 1024)
#define SHARED_GPA     0x10000u

/* Shared mailbox in guest RAM (at 0x10000). */
struct mailbox {
    volatile uint32_t ap1_ready;
    volatile uint32_t ap2_ready;
    volatile uint32_t bsp_self_ipi;
    volatile uint32_t ap1_fixed;
    volatile uint32_t ap1_xapic_log;
    volatile uint32_t ap2_xapic_log;
    volatile uint32_t ap1_x2_log;
    volatile uint32_t ap2_x2_log;
    volatile uint32_t ap1_lowprio;
    volatile uint32_t ap2_lowprio;
    volatile uint32_t ap1_nmi;
    volatile uint32_t ap2_restarted;
    volatile uint32_t ap1_stop;
    volatile uint32_t ap2_halt_now;
    volatile uint32_t gp_count;
};

struct vcpu_arg {
    int vcpu_fd;
    struct kvm_run *run;
    int id;
    volatile int done;
    int hlt_seen;
};

static void *vcpu_thread(void *p) {
    struct vcpu_arg *a = p;
    for (;;) {
        int r = ioctl(a->vcpu_fd, KVM_RUN, 0);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "vcpu %d KVM_RUN err=%d\n", a->id, errno);
            break;
        }
        if (a->run->exit_reason == KVM_EXIT_HLT) {
            a->hlt_seen = 1;
            break;
        }
        fprintf(stderr, "vcpu %d exit_reason=%u\n", a->id, a->run->exit_reason);
        break;
    }
    a->done = 1;
    return NULL;
}

static void init_real_sregs(struct kvm_sregs *s, uint16_t cs_sel) {
    memset(s, 0, sizeof(*s));
    s->cs.selector = cs_sel;
    s->cs.base = (uint64_t)cs_sel << 4;
    s->cs.limit = 0xFFFF;
    s->cs.type = 0xB;
    s->cs.present = 1;
    s->cs.s = 1;
    s->ds.limit = 0xFFFF;
    s->ds.type = 3;
    s->ds.present = 1;
    s->ds.s = 1;
    s->es = s->ss = s->fs = s->gs = s->ds;
    s->tr.limit = 0xFFFF;
    s->tr.type = 0xB;
    s->tr.present = 1;
    s->ldt.unusable = 1;
    s->gdt.limit = 0xFFFF;
    s->idt.limit = 0x3FF;
    s->cr0 = 0x10;
}

struct emit {
    uint8_t *buf;
    size_t pos;
};

static void e8(struct emit *e, uint8_t b) { e->buf[e->pos++] = b; }
static void e16(struct emit *e, uint16_t w) {
    e->buf[e->pos++] = w & 0xFF;
    e->buf[e->pos++] = (w >> 8) & 0xFF;
}
static void e32(struct emit *e, uint32_t d) {
    e8(e, d & 0xFF);
    e8(e, (d >> 8) & 0xFF);
    e8(e, (d >> 16) & 0xFF);
    e8(e, (d >> 24) & 0xFF);
}

static void emit_wrmsr(struct emit *e, uint32_t msr, uint32_t lo, uint32_t hi) {
    e8(e, 0x66); e8(e, 0xB8); e32(e, lo);   /* mov eax, lo */
    e8(e, 0x66); e8(e, 0xB9); e32(e, msr);  /* mov ecx, msr */
    e8(e, 0x66); e8(e, 0xBA); e32(e, hi);   /* mov edx, hi */
    e8(e, 0x0F); e8(e, 0x30);               /* wrmsr */
}

static void emit_inc_mb(struct emit *e, uint16_t off) {
    e8(e, 0x64); e8(e, 0x66); e8(e, 0xFF); e8(e, 0x06); e16(e, off);
}

static void emit_set_mb(struct emit *e, uint16_t off, uint32_t val) {
    e8(e, 0x64); e8(e, 0x66); e8(e, 0xC7); e8(e, 0x06); e16(e, off); e32(e, val);
}

static void emit_wait_mb(struct emit *e, uint16_t off, uint32_t val) {
    size_t loop = e->pos;
    e8(e, 0x64); e8(e, 0x66); e8(e, 0x81); e8(e, 0x3E); e16(e, off); e32(e, val);
    int8_t rel = (int8_t)((ssize_t)loop - (ssize_t)(e->pos + 2));
    e8(e, 0x72); e8(e, (uint8_t)rel);
}

static void set_ivt(uint8_t *mem, uint8_t vec, uint16_t off, uint16_t seg) {
    uint32_t *ivt = (uint32_t *)mem;
    ivt[vec] = ((uint32_t)seg << 16) | off;
}

static uint16_t emit_isr(uint8_t *mem, size_t *pos, uint16_t mb_off, int send_eoi) {
    uint16_t addr = (uint16_t)*pos;
    struct emit e = { .buf = mem, .pos = *pos };
    e8(&e, 0x66); e8(&e, 0x50); /* push eax */
    e8(&e, 0x66); e8(&e, 0x51); /* push ecx */
    e8(&e, 0x66); e8(&e, 0x52); /* push edx */
    emit_inc_mb(&e, mb_off);
    if (send_eoi)
        emit_wrmsr(&e, 0x80B, 0, 0);
    e8(&e, 0x66); e8(&e, 0x5A); /* pop edx */
    e8(&e, 0x66); e8(&e, 0x59); /* pop ecx */
    e8(&e, 0x66); e8(&e, 0x58); /* pop eax */
    e8(&e, 0xCF);               /* iret */
    *pos = e.pos;
    return addr;
}

static void emit_xapic_write(struct emit *e, uint16_t reg_off, uint32_t val) {
    e8(e, 0x65); e8(e, 0x66); e8(e, 0xC7); e8(e, 0x06); e16(e, reg_off); e32(e, val);
}

/* Unreal GS (base=0, limit=4GB) using GDT at GPA 0x1800 and GDTR at GPA 0x1820 */
static void emit_unreal_gs_32(struct emit *e, uint32_t addr, uint32_t val) {
    /* First time helper not needed inline; emit unreal switch once per AP */
    (void)addr; (void)val;
}

static void emit_enable_unreal_gs(struct emit *e) {
    /* lgdt [0x1820] (DS=0) */
    e8(e, 0x0F); e8(e, 0x01); e8(e, 0x16); e16(e, 0x1820);
    /* mov eax, cr0; or al, 1; mov cr0, eax */
    e8(e, 0x0F); e8(e, 0x20); e8(e, 0xC0);
    e8(e, 0x0C); e8(e, 0x01);
    e8(e, 0x0F); e8(e, 0x22); e8(e, 0xC0);
    /* mov bx, 8; mov gs, bx */
    e8(e, 0xBB); e16(e, 0x0008);
    e8(e, 0x8E); e8(e, 0xEB);
    /* and al, 0xFE; mov cr0, eax */
    e8(e, 0x24); e8(e, 0xFE);
    e8(e, 0x0F); e8(e, 0x22); e8(e, 0xC0);
}

static void emit_gs_write32(struct emit *e, uint32_t addr32, uint32_t val) {
    /* 65 67 66 C7 05 addr32 val -> mov dword ptr [gs:addr32], val */
    e8(e, 0x65); e8(e, 0x67); e8(e, 0x66); e8(e, 0xC7); e8(e, 0x05);
    e32(e, addr32); e32(e, val);
}

static int test_smp_ipis(int kvm) {
    int vm = ioctl(kvm, KVM_CREATE_VM, 0);
    if (vm < 0) return -1;
    if (ioctl(vm, KVM_CREATE_IRQCHIP, 0) != 0) return -1;

    uint8_t *mem = mmap(NULL, GUEST_MEM_SIZE, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) return -1;
    memset(mem, 0, GUEST_MEM_SIZE);

    struct kvm_userspace_memory_region reg = {
        .slot = 0, .guest_phys_addr = 0, .memory_size = GUEST_MEM_SIZE,
        .userspace_addr = (uint64_t)mem,
    };
    if (ioctl(vm, KVM_SET_USER_MEMORY_REGION, &reg) != 0) return -1;

    int vcpu_fds[3];
    struct kvm_run *runs[3];
    for (int i = 0; i < 3; i++) {
        vcpu_fds[i] = ioctl(vm, KVM_CREATE_VCPU, i);
        if (vcpu_fds[i] < 0) return -1;
        runs[i] = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu_fds[i], 0);
        if (runs[i] == MAP_FAILED) return -1;
    }

    /* GDT at 0x1800: entry 0 = null, entry 1 (sel 0x08) = 4GB flat data */
    uint64_t *gdt = (uint64_t *)(mem + 0x1800);
    gdt[0] = 0;
    gdt[1] = 0x00CF92000000FFFFull;
    *(uint16_t *)(mem + 0x1820) = 15;
    *(uint32_t *)(mem + 0x1822) = 0x1800;

    size_t isr_pos = 0x2000;
    uint16_t isr_bsp_self  = emit_isr(mem, &isr_pos, offsetof(struct mailbox, bsp_self_ipi), 1);
    uint16_t isr_ap1_fixed = emit_isr(mem, &isr_pos, offsetof(struct mailbox, ap1_fixed), 1);
    uint16_t isr_ap1_nmi   = emit_isr(mem, &isr_pos, offsetof(struct mailbox, ap1_nmi), 0);

    set_ivt(mem, 0x41, isr_bsp_self, 0);
    set_ivt(mem, 0x42, isr_ap1_fixed, 0);
    set_ivt(mem, 2, isr_ap1_nmi, 0);

    for (int k = 0; k < 3; k++) {
        uint8_t vec = (k == 0) ? 0x43 : (k == 1) ? 0x44 : 0x45;
        uint16_t off1 = (k == 0) ? offsetof(struct mailbox, ap1_xapic_log)
                      : (k == 1) ? offsetof(struct mailbox, ap1_x2_log)
                                 : offsetof(struct mailbox, ap1_lowprio);
        uint16_t off2 = (k == 0) ? offsetof(struct mailbox, ap2_xapic_log)
                      : (k == 1) ? offsetof(struct mailbox, ap2_x2_log)
                                 : offsetof(struct mailbox, ap2_lowprio);
        uint16_t addr = (uint16_t)isr_pos;
        struct emit e = { .buf = mem, .pos = isr_pos };
        e8(&e, 0x66); e8(&e, 0x50); /* push eax */
        e8(&e, 0x66); e8(&e, 0x51); /* push ecx */
        e8(&e, 0x66); e8(&e, 0x52); /* push edx */
        e8(&e, 0x66); e8(&e, 0xB9); e32(&e, 0x802);
        e8(&e, 0x0F); e8(&e, 0x32); /* rdmsr 0x802 -> eax = apic id */
        e8(&e, 0x3C); e8(&e, 1);    /* cmp al, 1 */
        e8(&e, 0x75); size_t jne_pos = e.pos; e8(&e, 0);
        emit_inc_mb(&e, off1);
        e8(&e, 0xEB); size_t jmp_pos = e.pos; e8(&e, 0);
        e.buf[jne_pos] = (uint8_t)(e.pos - (jne_pos + 1));
        emit_inc_mb(&e, off2);
        e.buf[jmp_pos] = (uint8_t)(e.pos - (jmp_pos + 1));
        emit_wrmsr(&e, 0x80B, 0, 0); /* EOI */
        e8(&e, 0x66); e8(&e, 0x5A); /* pop edx */
        e8(&e, 0x66); e8(&e, 0x59); /* pop ecx */
        e8(&e, 0x66); e8(&e, 0x58); /* pop eax */
        e8(&e, 0xCF);               /* iret */
        isr_pos = e.pos;
        set_ivt(mem, vec, addr, 0);
    }

    /* AP1 entry at SIPI vector 0x05 -> GPA 0x5000 */
    {
        struct emit e = { .buf = mem, .pos = 0x5000 };
        e8(&e, 0xBC); e16(&e, 0x9000); /* mov sp, 0x9000 */
        e8(&e, 0xB8); e16(&e, 0x1000);
        e8(&e, 0x8E); e8(&e, 0xE0);    /* mov fs, 0x1000 */
        emit_enable_unreal_gs(&e);
        emit_gs_write32(&e, 0xFEE000D0u, 0x02000000u); /* LDR = bit 1 */
        emit_gs_write32(&e, 0xFEE000E0u, 0xF0000000u); /* DFR = flat */
        emit_wrmsr(&e, 0x80F, 0x1FF, 0);
        emit_wrmsr(&e, 0x808, 0x20, 0); /* TPR = 0x20 (below vec 0x42..0x45, above AP2's TPR=0) */
        emit_set_mb(&e, offsetof(struct mailbox, ap1_ready), 1);
        e8(&e, 0xFB); /* sti */
        emit_wait_mb(&e, offsetof(struct mailbox, ap1_x2_log), 1);
        e8(&e, 0xFA); /* cli: verify NMI arrives with IF=0 */
        emit_set_mb(&e, offsetof(struct mailbox, ap1_ready), 2);
        emit_wait_mb(&e, offsetof(struct mailbox, ap1_stop), 1);
        e8(&e, 0xF4); /* hlt */
    }

    /* AP2 entry at SIPI vector 0x06 -> GPA 0x6000 */
    {
        struct emit e = { .buf = mem, .pos = 0x6000 };
        e8(&e, 0xBC); e16(&e, 0x9400); /* mov sp, 0x9400 */
        e8(&e, 0xB8); e16(&e, 0x1000);
        e8(&e, 0x8E); e8(&e, 0xE0);    /* mov fs, 0x1000 */
        emit_enable_unreal_gs(&e);
        emit_gs_write32(&e, 0xFEE000D0u, 0x04000000u); /* LDR = bit 2 */
        emit_gs_write32(&e, 0xFEE000E0u, 0xF0000000u); /* DFR = flat */
        emit_wrmsr(&e, 0x80F, 0x1FF, 0);
        emit_wrmsr(&e, 0x808, 0x00, 0); /* TPR = 0 */
        emit_set_mb(&e, offsetof(struct mailbox, ap2_ready), 1);
        e8(&e, 0xFB); /* sti */
        emit_wait_mb(&e, offsetof(struct mailbox, ap2_halt_now), 1);
        emit_set_mb(&e, offsetof(struct mailbox, ap2_ready), 2);
        size_t hlt_loop = e.pos;
        e8(&e, 0xFB); /* sti */
        e8(&e, 0xF4); /* hlt (enters avm_irq_wait) */
        int8_t rel = (int8_t)((ssize_t)hlt_loop - (ssize_t)(e.pos + 2));
        e8(&e, 0xEB); e8(&e, (uint8_t)rel);
    }

    /* AP2 restart entry at SIPI vector 0x07 -> GPA 0x7000 */
    {
        struct emit e = { .buf = mem, .pos = 0x7000 };
        e8(&e, 0xBC); e16(&e, 0x9400); /* mov sp, 0x9400 */
        e8(&e, 0xB8); e16(&e, 0x1000);
        e8(&e, 0x8E); e8(&e, 0xE0);    /* mov fs, 0x1000 */
        emit_set_mb(&e, offsetof(struct mailbox, ap2_restarted), 1);
        e8(&e, 0xFA); /* cli */
        e8(&e, 0xF4); /* hlt */
    }

    /* BSP entry at GPA 0x4000 */
    {
        struct emit e = { .buf = mem, .pos = 0x4000 };
        emit_wrmsr(&e, 0x80F, 0x1FF, 0);
        e8(&e, 0xFB); /* sti */

        /* 1. x2APIC SELF_IPI MSR 0x83F (vector 0x41) */
        emit_wrmsr(&e, 0x83F, 0x41, 0);
        emit_wait_mb(&e, offsetof(struct mailbox, bsp_self_ipi), 1);

        /* 2. xAPIC MMIO LDR/DFR write on BSP */
        emit_xapic_write(&e, 0x0D0, 0x08000000u);
        emit_xapic_write(&e, 0x0E0, 0xF0000000u);

        /* 3. INIT + SIPI to AP1 (0x5000) and AP2 (0x6000) */
        emit_wrmsr(&e, 0x830, 0x00004500u, 1);
        emit_wrmsr(&e, 0x830, 0x00004605u, 1);
        emit_wrmsr(&e, 0x830, 0x00004500u, 2);
        emit_wrmsr(&e, 0x830, 0x00004606u, 2);
        emit_wait_mb(&e, offsetof(struct mailbox, ap1_ready), 1);
        emit_wait_mb(&e, offsetof(struct mailbox, ap2_ready), 1);

        /* 4. Fixed IPI to AP1 */
        emit_wrmsr(&e, 0x830, 0x00004042u, 1);
        emit_wait_mb(&e, offsetof(struct mailbox, ap1_fixed), 1);

        /* 5. xAPIC MMIO Logical IPI (MDA=0x06 -> AP1|AP2, vec 0x43) */
        emit_xapic_write(&e, 0x310, 0x06000000u);
        emit_xapic_write(&e, 0x300, 0x00004843u);
        emit_wait_mb(&e, offsetof(struct mailbox, ap1_xapic_log), 1);
        emit_wait_mb(&e, offsetof(struct mailbox, ap2_xapic_log), 1);

        /* 6. x2APIC Logical IPI (dest=6, vec 0x44) */
        emit_wrmsr(&e, 0x830, 0x00004844u, 6);
        emit_wait_mb(&e, offsetof(struct mailbox, ap1_x2_log), 1);
        emit_wait_mb(&e, offsetof(struct mailbox, ap2_x2_log), 1);

        /* 7. Lowest-Priority IPI (dest=6, mode=1, vec 0x45 -> AP2 only) */
        emit_wrmsr(&e, 0x830, 0x00004945u, 6);
        emit_wait_mb(&e, offsetof(struct mailbox, ap2_lowprio), 1);

        /* 8. Two NMI IPIs to AP1 with IF=0 (verifies IRET unmasking!) */
        emit_wait_mb(&e, offsetof(struct mailbox, ap1_ready), 2);
        emit_wrmsr(&e, 0x830, 0x00004400u, 1);
        emit_wait_mb(&e, offsetof(struct mailbox, ap1_nmi), 1);
        emit_wrmsr(&e, 0x830, 0x00004400u, 1);
        emit_wait_mb(&e, offsetof(struct mailbox, ap1_nmi), 2);

        /* 9. Wake halted AP2 with INIT + SIPI (0x7000) */
        emit_set_mb(&e, offsetof(struct mailbox, ap2_halt_now), 1);
        emit_wait_mb(&e, offsetof(struct mailbox, ap2_ready), 2);
        e8(&e, 0x66); e8(&e, 0xB9); e32(&e, 50000); /* mov ecx, 50000 */
        size_t dly = e.pos;
        e8(&e, 0xF3); e8(&e, 0x90); /* pause */
        e8(&e, 0x67); e8(&e, 0xE2); /* 32-bit loop */
        e8(&e, (uint8_t)((ssize_t)dly - (ssize_t)(e.pos + 1)));
        emit_wrmsr(&e, 0x830, 0x00004500u, 2); /* INIT */
        emit_wrmsr(&e, 0x830, 0x00004607u, 2); /* SIPI -> 0x7000 */
        emit_wait_mb(&e, offsetof(struct mailbox, ap2_restarted), 1);

        emit_set_mb(&e, offsetof(struct mailbox, ap1_stop), 1);
        e8(&e, 0xFA); /* cli */
        e8(&e, 0xF4); /* hlt */
    }

    struct kvm_regs r0;
    memset(&r0, 0, sizeof(r0));
    r0.rip = 0x4000;
    r0.rsp = 0x3FF0;
    r0.rflags = 2;
    if (ioctl(vcpu_fds[0], KVM_SET_REGS, &r0) != 0) return -1;

    struct kvm_sregs s0;
    init_real_sregs(&s0, 0);
    s0.fs.selector = 0x1000;
    s0.fs.base = 0x10000;
    s0.gs.base = 0xFEE00000ull;
    if (ioctl(vcpu_fds[0], KVM_SET_SREGS, &s0) != 0) return -1;

    struct vcpu_arg args[3];
    pthread_t th[3];
    for (int i = 0; i < 3; i++) {
        args[i] = (struct vcpu_arg){ .vcpu_fd = vcpu_fds[i], .run = runs[i], .id = i };
        if (pthread_create(&th[i], NULL, vcpu_thread, &args[i]) != 0) return -1;
    }

    struct mailbox *mb = (struct mailbox *)(mem + SHARED_GPA);
    for (int t = 0; t < 50; t++) {
        if (args[0].done && args[1].done && args[2].done)
            break;
        usleep(100000);
    }
    if (!args[0].done || !args[1].done || !args[2].done) {
        printf("TIMEOUT: done=%d/%d/%d ap1_r=%u ap2_r=%u self=%u fixed=%u xlog=%u/%u x2log=%u/%u lowp=%u/%u nmi=%u restart=%u\n",
               args[0].done, args[1].done, args[2].done,
               mb->ap1_ready, mb->ap2_ready,
               mb->bsp_self_ipi, mb->ap1_fixed,
               mb->ap1_xapic_log, mb->ap2_xapic_log,
               mb->ap1_x2_log, mb->ap2_x2_log,
               mb->ap1_lowprio, mb->ap2_lowprio,
               mb->ap1_nmi, mb->ap2_restarted);
        fflush(stdout);
        return -1;
    }
    for (int i = 0; i < 3; i++)
        pthread_join(th[i], NULL);

    printf("SMP_IPI: hlt=%d/%d/%d self=%u fixed=%u xlog=%u/%u x2log=%u/%u lowp=%u/%u nmi=%u restart=%u\n",
           args[0].hlt_seen, args[1].hlt_seen, args[2].hlt_seen,
           mb->bsp_self_ipi, mb->ap1_fixed,
           mb->ap1_xapic_log, mb->ap2_xapic_log,
           mb->ap1_x2_log, mb->ap2_x2_log,
           mb->ap1_lowprio, mb->ap2_lowprio,
           mb->ap1_nmi, mb->ap2_restarted);

    int ok = args[0].hlt_seen && args[1].hlt_seen && args[2].hlt_seen &&
             mb->bsp_self_ipi == 1 &&
             mb->ap1_fixed == 1 &&
             mb->ap1_xapic_log == 1 && mb->ap2_xapic_log == 1 &&
             mb->ap1_x2_log == 1 && mb->ap2_x2_log == 1 &&
             mb->ap1_lowprio == 0 && mb->ap2_lowprio == 1 &&
             mb->ap1_nmi == 2 &&
             mb->ap2_restarted == 1;

    struct kvm_lapic_state lapic0;
    if (ioctl(vcpu_fds[0], KVM_GET_LAPIC, &lapic0) != 0) ok = 0;
    uint32_t got_ldr = 0, got_dfr = 0;
    memcpy(&got_ldr, lapic0.regs + 0x0D0, 4);
    memcpy(&got_dfr, lapic0.regs + 0x0E0, 4);
    if (got_ldr != 0x08000000u || got_dfr != 0xFFFFFFFFu) {
        printf("BSP xAPIC LDR/DFR mismatch: ldr=%#x dfr=%#x\n", got_ldr, got_dfr);
        ok = 0;
    }

    for (int i = 0; i < 3; i++) {
        munmap(runs[i], 4096);
        close(vcpu_fds[i]);
    }
    munmap(mem, GUEST_MEM_SIZE);
    close(vm);
    return ok ? 0 : -1;
}

static int test_svm_exceptions_shutdown_invalid(int kvm) {
    int vm = ioctl(kvm, KVM_CREATE_VM, 0);
    if (vm < 0) return -1;

    uint8_t *mem = mmap(NULL, 65536, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) return -1;
    memset(mem, 0, 65536);

    struct kvm_userspace_memory_region reg = {
        .slot = 0, .guest_phys_addr = 0, .memory_size = 65536,
        .userspace_addr = (uint64_t)mem,
    };
    if (ioctl(vm, KVM_SET_USER_MEMORY_REGION, &reg) != 0) return -1;

    int vcpu = ioctl(vm, KVM_CREATE_VCPU, 0);
    if (vcpu < 0) return -1;
    struct kvm_run *run = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu, 0);
    if (run == MAP_FAILED) return -1;

    uint16_t gp_isr = 0x2000;
    {
        struct emit e = { .buf = mem, .pos = gp_isr };
        e8(&e, 0x55);                 /* push bp */
        e8(&e, 0x89); e8(&e, 0xE5);   /* mov bp, sp */
        e8(&e, 0x83); e8(&e, 0x46); e8(&e, 0x02); e8(&e, 2); /* add word [bp+2], 2 */
        e8(&e, 0x5D);                 /* pop bp */
        e8(&e, 0x66); e8(&e, 0xFF); e8(&e, 0x06); e16(&e, 0x1000); /* inc dword [0x1000] */
        e8(&e, 0xCF);                 /* iret */
    }
    set_ivt(mem, 13, gp_isr, 0);
    memset(mem + 0x1100, 0, 6);

    {
        struct emit e = { .buf = mem, .pos = 0x3000 };
        e8(&e, 0x66); e8(&e, 0xB9); e32(&e, 0x12345678u);
        e8(&e, 0x0F); e8(&e, 0x32); /* rdmsr -> #GP */
        e8(&e, 0x0F); e8(&e, 0x01); e8(&e, 0x1E); e16(&e, 0x1100); /* lidt [0x1100] */
        e8(&e, 0x0F); e8(&e, 0x0B); /* ud2 -> triple fault -> SHUTDOWN */
    }

    struct kvm_regs r;
    memset(&r, 0, sizeof(r));
    r.rip = 0x3000;
    r.rsp = 0x4000;
    r.rflags = 2;
    if (ioctl(vcpu, KVM_SET_REGS, &r) != 0) return -1;

    struct kvm_sregs s;
    init_real_sregs(&s, 0);
    if (ioctl(vcpu, KVM_SET_SREGS, &s) != 0) return -1;

    if (ioctl(vcpu, KVM_RUN, 0) != 0) return -1;
    uint32_t gp_cnt = *(uint32_t *)(mem + 0x1000);
    printf("SVM_GP_SHUTDOWN: exit=%u gp_cnt=%u\n", run->exit_reason, gp_cnt);
    if (run->exit_reason != KVM_EXIT_SHUTDOWN || gp_cnt != 1)
        return -1;

    s.cr0 = (1u << 29) | 0x10; /* CR0.NW=1 with CR0.CD=0 -> VMEXIT_INVALID */
    s.efer = (1ull << 8);      /* EFER.LME=1 with CR0.PG=1 & CR4.PAE=0 also invalid */
    s.cr0 |= (1u << 31) | 1u;
    s.cr4 = 0;
    r.rip = 0x3000;
    if (ioctl(vcpu, KVM_SET_REGS, &r) != 0) return -1;
    if (ioctl(vcpu, KVM_SET_SREGS, &s) != 0) return -1;
    if (ioctl(vcpu, KVM_RUN, 0) != 0) return -1;
    printf("SVM_INVALID: exit=%u reason=%llx cpu=%u\n",
           run->exit_reason,
           (unsigned long long)run->fail_entry.hardware_entry_failure_reason,
           run->fail_entry.cpu);
    if (run->exit_reason != KVM_EXIT_FAIL_ENTRY ||
        run->fail_entry.hardware_entry_failure_reason != (uint64_t)-1 ||
        run->fail_entry.cpu != 0)
        return -1;

    munmap(run, 4096);
    close(vcpu);
    munmap(mem, 65536);
    close(vm);
    return 0;
}

int main(void) {
    int kvm = open("/dev/kvm", O_RDWR);
    if (kvm < 0) {
        perror("open /dev/kvm");
        goto poweroff;
    }
    if (test_smp_ipis(kvm) != 0) {
        puts("AVM_IPI_SVM: FAIL (smp_ipis)");
        goto poweroff;
    }
    if (test_svm_exceptions_shutdown_invalid(kvm) != 0) {
        puts("AVM_IPI_SVM: FAIL (svm_exceptions_shutdown_invalid)");
        goto poweroff;
    }
    close(kvm);
    puts("AVM_IPI_SVM: PASS");

poweroff:
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 1;
}
"""


if __name__ == '__main__':
    run_probe('avm-ipi-svm', INIT, 'AVM_IPI_SVM: PASS', cpus=4, accel='kvm')
