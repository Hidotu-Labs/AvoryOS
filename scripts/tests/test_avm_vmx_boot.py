"""Exercise VMX MSR ioctls, XSAVE, EPT, AP enablement, and guest exits."""

from boot_probe import run_probe


INIT = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <unistd.h>

#define KVMIO 0xAE
#define KVM_IOC(dir,type,nr,size) (((uint32_t)(dir)<<30)|((uint32_t)(size)<<16)|((uint32_t)(type)<<8)|(uint32_t)(nr))
#define KVM_CREATE_VM KVM_IOC(0,KVMIO,0x01,0)
#define KVM_CREATE_VCPU KVM_IOC(0,KVMIO,0x41,0)
#define KVM_SET_USER_MEMORY_REGION KVM_IOC(1,KVMIO,0x46,sizeof(struct kvm_userspace_memory_region))
#define KVM_RUN KVM_IOC(0,KVMIO,0x80,0)
#define KVM_GET_REGS KVM_IOC(2,KVMIO,0x81,sizeof(struct kvm_regs))
#define KVM_GET_SREGS KVM_IOC(2,KVMIO,0x83,sizeof(struct kvm_sregs))
#define KVM_SET_REGS KVM_IOC(1,KVMIO,0x82,sizeof(struct kvm_regs))
#define KVM_SET_SREGS KVM_IOC(1,KVMIO,0x84,sizeof(struct kvm_sregs))
#define KVM_SET_MSRS KVM_IOC(1,KVMIO,0x89,8)
#define KVM_SET_XSAVE KVM_IOC(1,KVMIO,0xA5,4096)

#define KVM_EXIT_IO 2
#define KVM_EXIT_HLT 5
#define KVM_EXIT_FAIL_ENTRY 9
#define KVM_EXIT_DEBUG 4
#define KVM_EXIT_IO_IN 0

struct kvm_userspace_memory_region {
    uint32_t slot, flags;
    uint64_t guest_phys_addr, memory_size, userspace_addr;
};
struct kvm_xsave { uint32_t region[1024]; };
struct kvm_msrs { uint32_t nmsrs, pad; };
struct kvm_msr_entry { uint32_t index, reserved; uint64_t data; };
struct kvm_msr_batch {
    struct kvm_msrs header;
    struct kvm_msr_entry entry;
};
struct kvm_regs {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rsp, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15, rip, rflags;
};
struct kvm_segment {
    uint64_t base;
    uint32_t limit;
    uint16_t selector;
    uint8_t type, present, dpl, db, s, l, g, avl, unusable, padding;
};
struct kvm_dtable { uint64_t base; uint16_t limit; uint16_t padding[3]; };
struct kvm_sregs {
    struct kvm_segment cs, ds, es, fs, gs, ss, tr, ldt;
    struct kvm_dtable gdt, idt;
    uint64_t cr0, cr2, cr3, cr4, cr8, efer, apic_base;
    uint64_t interrupt_bitmap[4];
};
struct kvm_run {
    uint8_t request_interrupt_window, immediate_exit, padding1[6];
    uint32_t exit_reason;
    uint8_t ready_for_interrupt_injection, if_flag;
    uint16_t flags;
    uint64_t cr8, apic_base;
    union {
        struct {
            uint8_t direction, size;
            uint16_t port;
            uint32_t count;
            uint64_t data_offset;
        } io;
        struct { uint64_t hardware_exit_reason; } hw;
        struct { uint64_t hardware_entry_failure_reason; uint32_t cpu; } fail_entry;
        struct { uint32_t suberror, ndata; uint64_t data[16]; } internal;
        uint8_t pad[256];
    };
};

static struct kvm_segment seg(uint16_t sel, uint64_t base,
                              uint32_t limit, uint8_t type,
                              uint8_t present, uint8_t dpl,
                              uint8_t db, uint8_t s, uint8_t l) {
    struct kvm_segment x;
    memset(&x, 0, sizeof(x));
    x.selector=sel; x.base=base; x.limit=limit;
    x.type=type; x.present=present; x.dpl=dpl;
    x.db=db; x.s=s; x.l=l;
    x.g=1;
    return x;
}

int main(void) {
    int fd=open("/dev/kvm", O_RDWR);
    if (fd<0) { puts("VMX_OPEN_FAILED"); return 1; }
    int vm=ioctl(fd,KVM_CREATE_VM,0);
    if (vm<0) { puts("VMX_CREATE_VM_FAILED"); return 1; }

    void *ram=mmap(NULL,4096,PROT_READ|PROT_WRITE,
                    MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if (ram==MAP_FAILED) { puts("VMX_RAM_FAILED"); return 1; }
    uint8_t *code=(uint8_t*)ram;
    code[0]=0x0f;
    code[1]=0xa2;
    code[2]=0xe4;
    code[3]=0x80;
    code[4]=0xf4;

    struct kvm_userspace_memory_region mr;
    memset(&mr,0,sizeof(mr));
    mr.slot=0; mr.guest_phys_addr=0x1000;
    mr.memory_size=4096; mr.userspace_addr=(uint64_t)ram;
    if (ioctl(vm,KVM_SET_USER_MEMORY_REGION,&mr)<0) {
        puts("VMX_SET_MEM_FAILED"); return 1;
    }

    int vcpu=ioctl(vm,KVM_CREATE_VCPU,0);
    if (vcpu<0) { puts("VMX_CREATE_VCPU_FAILED"); return 1; }
    int vcpu1=ioctl(vm,KVM_CREATE_VCPU,1);
    if (vcpu1<0) { puts("VMX_CREATE_SECOND_VCPU_FAILED"); return 1; }

    cpu_set_t affinity;
    CPU_ZERO(&affinity);
    CPU_SET(1,&affinity);
    if (sched_setaffinity(0,sizeof(affinity),&affinity)<0) {
        perror("sched_setaffinity to VMX-uninitialized CPU");
        puts("VMX_AP_AFFINITY_FAILED"); return 1;
    }

    struct kvm_msr_batch msrs;
    memset(&msrs,0,sizeof(msrs));
    msrs.header.nmsrs=1;
    msrs.entry.index=0xC0000080;
    msrs.entry.data=0;
    if (ioctl(vcpu,KVM_SET_MSRS,&msrs)!=1) {
        puts("VMX_SET_MSRS_FAILED"); return 1;
    }

    struct kvm_xsave xsave;
    memset(&xsave,0,sizeof(xsave));
    if (ioctl(vcpu,KVM_SET_XSAVE,&xsave)<0) {
        puts("VMX_SET_XSAVE_FAILED"); return 1;
    }

    struct kvm_regs regs;
    memset(&regs,0,sizeof(regs));
    regs.rsp=0x1000; regs.rip=0x1000; regs.rflags=2;
    regs.r10=0x1122334455667788ull;
    if (ioctl(vcpu,KVM_SET_REGS,&regs)<0) {
        puts("VMX_SET_REGS_FAILED"); return 1;
    }

    struct kvm_sregs sregs;
    memset(&sregs,0,sizeof(sregs));
    sregs.cs=seg(8,0,0xffff,11,1,0,0,1,0);
    sregs.ds=seg(16,0,0xffff,3,1,0,0,1,0);
    sregs.es=seg(16,0,0xffff,3,1,0,0,1,0);
    sregs.fs=seg(16,0,0xffff,3,1,0,0,1,0);
    sregs.gs=seg(16,0,0xffff,3,1,0,0,1,0);
    sregs.ss=seg(16,0,0xffff,3,1,0,0,1,0);
    sregs.tr=seg(0x50,0,0xffff,11,1,0,0,0,0);
    sregs.cr0=0x60000030;
    sregs.cr3=0;
    sregs.cr4=0x2000;
    sregs.efer=0;
    sregs.gdt.limit=0xff; sregs.gdt.base=0;
    sregs.idt.limit=0; sregs.idt.base=0;
    if (ioctl(vcpu,KVM_SET_SREGS,&sregs)<0) {
        puts("VMX_SET_SREGS_FAILED"); return 1;
    }

    struct kvm_run *run=mmap(NULL,4096,PROT_READ|PROT_WRITE,
                             MAP_SHARED,vcpu,0);
    if (run==MAP_FAILED) {
        puts("VMX_RUN_MMAP_FAILED"); return 1;
    }
    memset(run,0,4096);
    int rc=ioctl(vcpu,KVM_RUN,0);
    if (run->exit_reason==KVM_EXIT_IO) {
        struct kvm_regs after_io;
        if (run->io.direction!=KVM_EXIT_IO_IN || run->io.size!=1 ||
            run->io.port!=0x80 || run->io.count!=1 ||
            ioctl(vcpu,KVM_GET_REGS,&after_io)<0 ||
            after_io.r10!=0x1122334455667788ull) {
            puts("VMX_IO_EXIT_OR_GPR_STATE_FAILED");
            fflush(stdout);
            reboot(RB_POWER_OFF);
            return 1;
        }
        struct kvm_sregs after_exit;
        if (ioctl(vcpu,KVM_GET_SREGS,&after_exit)<0 ||
            after_exit.efer!=0) {
            puts("VMX_GET_SREGS_FAILED");
            fflush(stdout);
            reboot(RB_POWER_OFF);
            return 1;
        }
        ((uint8_t*)run)[run->io.data_offset]=0;
        rc=ioctl(vcpu,KVM_RUN,0);
    } else {
        puts("VMX_IO_EXIT_MISSING");
        fflush(stdout);
        reboot(RB_POWER_OFF);
        return 1;
    }
    if (run->exit_reason==KVM_EXIT_HLT) {
        puts("VMX_PROTECTED_MODE_HLT_OK");
    } else {
        printf("VMX_VCPU_EXIT rc=%d errno=%d reason=%u\n",
               rc,errno,run->exit_reason);
        if (run->exit_reason==KVM_EXIT_FAIL_ENTRY)
            printf("VMX_FAIL_ENTRY reason=0x%llx cpu=%u\n",
                   (unsigned long long)run->fail_entry.hardware_entry_failure_reason,
                   run->fail_entry.cpu);
        fflush(stdout);
        reboot(RB_POWER_OFF);
        return 1;
    }

    /* QEMU starts a boot vCPU in reset real mode with CR0.PE/PG and CR4 clear. */
    struct kvm_regs reset_regs;
    memset(&reset_regs,0,sizeof(reset_regs));
    reset_regs.rsp=0x1000; reset_regs.rip=0x1000; reset_regs.rflags=2;
    struct kvm_sregs reset_sregs;
    memset(&reset_sregs,0,sizeof(reset_sregs));
    reset_sregs.cs=seg(0,0,0xffff,11,1,0,0,1,0);
    reset_sregs.ds=seg(0,0,0xffff,3,1,0,0,1,0);
    reset_sregs.cs.g=0;
    reset_sregs.ds.g=0;
    reset_sregs.es=reset_sregs.ds;
    reset_sregs.fs=reset_sregs.ds;
    reset_sregs.gs=reset_sregs.ds;
    reset_sregs.ss=reset_sregs.ds;
    reset_sregs.tr=seg(0,0,0,0,0,0,0,0,0);
    reset_sregs.tr.unusable=1;
    reset_sregs.ldt=seg(0,0,0,0,0,0,0,0,0);
    reset_sregs.ldt.unusable=1;
    reset_sregs.cr0=0x60000010;
    reset_sregs.cr3=0;
    reset_sregs.cr4=0;
    reset_sregs.efer=0;
    reset_sregs.gdt.limit=0xffff;
    reset_sregs.idt.limit=0x3ff;
    if (ioctl(vcpu,KVM_SET_REGS,&reset_regs)<0 ||
        ioctl(vcpu,KVM_SET_SREGS,&reset_sregs)<0) {
        puts("VMX_RESET_STATE_FAILED");
        fflush(stdout);
        reboot(RB_POWER_OFF);
        return 1;
    }
    memset(run,0,4096);
    rc=ioctl(vcpu,KVM_RUN,0);
    if (run->exit_reason!=KVM_EXIT_IO) {
        printf("VMX_RESET_MODE_IO_MISSING rc=%d errno=%d reason=%u\n",
               rc,errno,run->exit_reason);
        if (run->exit_reason==KVM_EXIT_FAIL_ENTRY)
            printf("VMX_RESET_MODE_FAIL_ENTRY reason=0x%llx cpu=%u\n",
                   (unsigned long long)run->fail_entry.hardware_entry_failure_reason,
                   run->fail_entry.cpu);
        fflush(stdout);
        reboot(RB_POWER_OFF);
        return 1;
    }
    struct kvm_sregs reset_after_exit;
    if (ioctl(vcpu,KVM_GET_SREGS,&reset_after_exit)<0 ||
        !reset_after_exit.tr.unusable) {
        puts("VMX_RESET_TR_STATE_LEAKED");
        fflush(stdout);
        reboot(RB_POWER_OFF);
        return 1;
    }
    ((uint8_t*)run)[run->io.data_offset]=0;
    rc=ioctl(vcpu,KVM_RUN,0);
    if (run->exit_reason!=KVM_EXIT_HLT) {
        printf("VMX_RESET_MODE_HLT_MISSING rc=%d errno=%d reason=%u\n",
               rc,errno,run->exit_reason);
        fflush(stdout);
        reboot(RB_POWER_OFF);
        return 1;
    }
    puts("VMX_REALMODE_ENTRY_OK");
    puts("VMX_VCPU_HLT_OK");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
"""


if __name__ == "__main__":
    run_probe(
        "avm-vmx-vcpu",
        INIT,
        "VMX_VCPU_HLT_OK",
        cpus=2,
        accel="kvm",
        memory="1G",
    )
