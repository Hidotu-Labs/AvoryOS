/* Multiboot2 header and early 32-bit BIOS / 64-bit EFI entry trampoline.
 *
 * Keeps the kernel bootable under both Limine (via ENTRY(kmain) + .limine_requests)
 * and GRUB Multiboot2 (via .multiboot + mb2_entry_bios32 / mb2_entry_efi64).
 */

#define MB2_HEADER_MAGIC        0xE85250D6
#define MB2_HEADER_ARCH_X86     0

#define MB2_TAG_END             0
#define MB2_TAG_INFO_REQ        1
#define MB2_TAG_ENTRY_ADDR      3
#define MB2_TAG_FRAMEBUFFER     5
#define MB2_TAG_MODULE_ALIGN    6
#define MB2_TAG_EFI64_ENTRY     9
#define MB2_TAG_RELOCATABLE     10

#define MB2_INFO_CMDLINE        1
#define MB2_INFO_MODULE         3
#define MB2_INFO_MMAP           6
#define MB2_INFO_FRAMEBUFFER    8
#define MB2_INFO_ACPI_OLD       14
#define MB2_INFO_ACPI_NEW       15

.section .multiboot, "aw"
.balign 8
mb2_header_start:
    .long MB2_HEADER_MAGIC
    .long MB2_HEADER_ARCH_X86
    .long mb2_header_end - mb2_header_start
    /* Two's-complement checksum mod 2^32: (2^32 - MB2_HEADER_MAGIC) = 0x17ADAF2A */
    .long (0x17ADAF2A - (mb2_header_end - mb2_header_start))

    /* Tag 1: Information request */
    .balign 8
    .word MB2_TAG_INFO_REQ
    .word 0
    .long 32
    .long MB2_INFO_CMDLINE
    .long MB2_INFO_MODULE
    .long MB2_INFO_MMAP
    .long MB2_INFO_FRAMEBUFFER
    .long MB2_INFO_ACPI_OLD
    .long MB2_INFO_ACPI_NEW

    /* Tag 3: Legacy BIOS 32-bit protected-mode entry */
    .balign 8
    .word MB2_TAG_ENTRY_ADDR
    .word 0
    .long 12
    .long __mb2_entry_bios32_phys

    /* Tag 5: Preferred linear RGB framebuffer (optional) */
    .balign 8
    .word MB2_TAG_FRAMEBUFFER
    .word 1
    .long 20
    .long 1280
    .long 720
    .long 32

    /* Tag 6: Page-align loaded modules */
    .balign 8
    .word MB2_TAG_MODULE_ALIGN
    .word 0
    .long 8

    /* Tag 9: EFI amd64 64-bit entry (GRUB calls ExitBootServices since Tag 7 is absent) */
    .balign 8
    .word MB2_TAG_EFI64_ENTRY
    .word 0
    .long 12
    .long __mb2_entry_efi64_phys

    /* Tag 10: Relocatable kernel (2 MiB aligned, anywhere below 1 GiB) */
    .balign 8
    .word MB2_TAG_RELOCATABLE
    .word 1
    .long 24
    .long 0x00200000
    .long 0x40000000
    .long 0x00200000
    .long 1

    /* End tag */
    .balign 8
    .word MB2_TAG_END
    .word 0
    .long 8
mb2_header_end:

.section .multiboot.text, "ax"
.global mb2_stub_base
.global mb2_entry_bios32
.global mb2_entry_efi64

mb2_stub_base:

.balign 8
.global mb2_gdt64
mb2_gdt64:
    .quad 0x0000000000000000 /* 0x00: Null */
    .quad 0x00AF9A000000FFFF /* 0x08: 64-bit kernel code */
    .quad 0x00AF92000000FFFF /* 0x10: 64-bit kernel data */

/* --------------------------------------------------------------------------
 * Legacy BIOS / 32-bit protected mode entry (EBX = MBI physical address)
 * -------------------------------------------------------------------------- */
.code32
mb2_entry_bios32:
    cli
    cld
    movl %ebx, %edi /* Preserve 32-bit MBI phys address in EDI */

    /* Compute runtime kernel physical base in ESI */
    call 1f
1:
    popl %esi
    subl $(1b - mb2_stub_base), %esi
    subl $__mb2_stub_vma_offset, %esi

    /* Zero all early page-table pages (8 * 4 KiB = 8192 dwords) */
    leal __mb2_pml4_off(%esi), %edx
    pushl %edi
    movl %edx, %edi
    xorl %eax, %eax
    movl $8192, %ecx
    rep stosl
    popl %edi

    /* Check CPUID 0x80000001 for 1 GiB page support (EDX bit 26) */
    movl $0x80000000, %eax
    cpuid
    xorl %edx, %edx
    cmpl $0x80000001, %eax
    jb .Lno_ext_cpuid_32
    movl $0x80000001, %eax
    cpuid
.Lno_ext_cpuid_32:
    movl %edx, %ebp /* Save CPUID 0x80000001 EDX (bit 20 = NX, bit 26 = PDPE1GB) */

    testl $(1 << 26), %ebp
    jz .Lhhdm_2m_32

    /* HHDM using 512 x 1 GiB huge pages (0..512 GiB) */
    leal __mb2_hhdm_pdpt_off(%esi), %ebx
    xorl %ecx, %ecx
.Lfill_1g_32:
    movl %ecx, %eax
    andl $3, %eax
    shll $30, %eax
    orl $0x83, %eax
    movl %eax, (%ebx, %ecx, 8)
    movl %ecx, %eax
    shrl $2, %eax
    movl %eax, 4(%ebx, %ecx, 8)
    incl %ecx
    cmpl $512, %ecx
    jb .Lfill_1g_32
    jmp .Lhhdm_done_32

.Lhhdm_2m_32:
    /* HHDM fallback: 4 GiB via 2048 x 2 MiB huge pages */
    leal __mb2_hhdm_pdpt_off(%esi), %ebx
    leal __mb2_hhdm_pd_off(%esi), %eax
    xorl %ecx, %ecx
.Lfill_pdpt_2m_32:
    movl %eax, %edx
    orl $0x03, %edx
    movl %edx, (%ebx, %ecx, 8)
    movl $0, 4(%ebx, %ecx, 8)
    addl $0x1000, %eax
    incl %ecx
    cmpl $4, %ecx
    jb .Lfill_pdpt_2m_32

    leal __mb2_hhdm_pd_off(%esi), %ebx
    movl $0x83, %eax
    xorl %ecx, %ecx
.Lfill_pd_2m_32:
    movl %eax, (%ebx, %ecx, 8)
    movl $0, 4(%ebx, %ecx, 8)
    addl $0x200000, %eax
    incl %ecx
    cmpl $2048, %ecx
    jb .Lfill_pd_2m_32

.Lhhdm_done_32:
    /* PML4[0] (temp low identity), PML4[256] (HHDM), PML4[511] (kernel -2 GiB) */
    leal __mb2_pml4_off(%esi), %ebx
    leal __mb2_hhdm_pdpt_off(%esi), %eax
    orl $0x03, %eax
    movl %eax, 0(%ebx)
    movl $0, 4(%ebx)
    movl %eax, (256 * 8)(%ebx)
    movl $0, (256 * 8 + 4)(%ebx)

    leal __mb2_kern_pdpt_off(%esi), %eax
    orl $0x03, %eax
    movl %eax, (511 * 8)(%ebx)
    movl $0, (511 * 8 + 4)(%ebx)

    /* Kernel PDPT[510] (0xffffffff80000000) -> mb2_kern_pd */
    leal __mb2_kern_pdpt_off(%esi), %ebx
    leal __mb2_kern_pd_off(%esi), %eax
    orl $0x03, %eax
    movl %eax, (510 * 8)(%ebx)
    movl $0, (510 * 8 + 4)(%ebx)

    /* Map 128 MiB at 0xffffffff80000000 -> kernel_phys_base (64 x 2 MiB) */
    leal __mb2_kern_pd_off(%esi), %ebx
    movl %esi, %eax
    orl $0x83, %eax
    xorl %ecx, %ecx
.Lfill_kern_32:
    movl %eax, (%ebx, %ecx, 8)
    movl $0, 4(%ebx, %ecx, 8)
    addl $0x200000, %eax
    incl %ecx
    cmpl $64, %ecx
    jb .Lfill_kern_32

    /* Enable PAE (CR4.PAE = bit 5) and load CR3 */
    movl %cr4, %eax
    orl $(1 << 5), %eax
    movl %eax, %cr4

    leal __mb2_pml4_off(%esi), %eax
    movl %eax, %cr3

    /* Enable IA32_EFER.LME (bit 8), and NXE (bit 11) if supported */
    movl $0xC0000080, %ecx
    rdmsr
    orl $(1 << 8), %eax
    testl $(1 << 20), %ebp
    jz .Lno_nx_32
    orl $(1 << 11), %eax
.Lno_nx_32:
    wrmsr

    /* Enable paging + protected mode (CR0.PG | CR0.PE) */
    movl %cr0, %eax
    orl $0x80000001, %eax
    movl %eax, %cr0

    /* Load 64-bit GDT at runtime physical address */
    call 2f
2:
    popl %edx
    addl $(mb2_gdtr - 2b), %edx
    movw $23, (%edx)
    leal __mb2_gdt64_off(%esi), %eax
    movl %eax, 2(%edx)
    movl $0, 6(%edx)
    lgdt (%edx)

    /* Far jump to 64-bit code segment (still at low physical address) */
    call 3f
3:
    popl %eax
    addl $(mb2_long_mode_low - 3b), %eax
    pushl $0x08
    pushl %eax
    lret

.code64
mb2_long_mode_low:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw %ax, %fs
    movw %ax, %gs

    /* Zero-extend 32-bit EDI (mbi_phys) and ESI (kernel_phys_base) */
    movl %edi, %edi
    movl %esi, %esi
    movabs $mb2_enter_high_half, %rax
    jmp *%rax

/* --------------------------------------------------------------------------
 * EFI amd64 entry (64-bit long mode, identity mapped; EBX = MBI phys addr)
 * -------------------------------------------------------------------------- */
.code64
mb2_entry_efi64:
    cli
    cld
    movl %ebx, %r12d /* Zero-extend 32-bit MBI physical address into R12 */

    /* Compute runtime kernel physical base in R13 */
    leaq mb2_stub_base(%rip), %r13
    subq $__mb2_stub_vma_offset, %r13

    /* Zero all early page-table pages (8 * 4 KiB = 4096 qwords) */
    leaq __mb2_pml4_off(%r13), %rdi
    xorl %eax, %eax
    movl $4096, %ecx
    rep stosq

    /* Check CPUID 0x80000001 EDX bit 26 (1 GiB pages) and bit 20 (NX) */
    movl $0x80000000, %eax
    cpuid
    xorl %edx, %edx
    cmpl $0x80000001, %eax
    jb .Lno_ext_cpuid_64
    movl $0x80000001, %eax
    cpuid
.Lno_ext_cpuid_64:
    movl %edx, %r14d

    testl $(1 << 26), %r14d
    jz .Lhhdm_2m_64

    /* HHDM using 512 x 1 GiB huge pages (0..512 GiB) */
    leaq __mb2_hhdm_pdpt_off(%r13), %rbx
    xorl %ecx, %ecx
.Lfill_1g_64:
    movq %rcx, %rax
    shlq $30, %rax
    orq $0x83, %rax
    movq %rax, (%rbx, %rcx, 8)
    incq %rcx
    cmpq $512, %rcx
    jb .Lfill_1g_64
    jmp .Lhhdm_done_64

.Lhhdm_2m_64:
    /* HHDM fallback: 4 GiB via 2048 x 2 MiB huge pages */
    leaq __mb2_hhdm_pdpt_off(%r13), %rbx
    leaq __mb2_hhdm_pd_off(%r13), %rax
    xorl %ecx, %ecx
.Lfill_pdpt_2m_64:
    movq %rax, %rdx
    orq $0x03, %rdx
    movq %rdx, (%rbx, %rcx, 8)
    addq $0x1000, %rax
    incq %rcx
    cmpq $4, %rcx
    jb .Lfill_pdpt_2m_64

    leaq __mb2_hhdm_pd_off(%r13), %rbx
    movq $0x83, %rax
    xorl %ecx, %ecx
.Lfill_pd_2m_64:
    movq %rax, (%rbx, %rcx, 8)
    addq $0x200000, %rax
    incq %rcx
    cmpq $2048, %rcx
    jb .Lfill_pd_2m_64

.Lhhdm_done_64:
    /* PML4[0] (temp low identity), PML4[256] (HHDM), PML4[511] (kernel -2 GiB) */
    leaq __mb2_pml4_off(%r13), %rbx
    leaq __mb2_hhdm_pdpt_off(%r13), %rax
    orq $0x03, %rax
    movq %rax, 0(%rbx)
    movq %rax, (256 * 8)(%rbx)

    leaq __mb2_kern_pdpt_off(%r13), %rax
    orq $0x03, %rax
    movq %rax, (511 * 8)(%rbx)

    /* Kernel PDPT[510] (0xffffffff80000000) -> mb2_kern_pd */
    leaq __mb2_kern_pdpt_off(%r13), %rbx
    leaq __mb2_kern_pd_off(%r13), %rax
    orq $0x03, %rax
    movq %rax, (510 * 8)(%rbx)

    /* Map 128 MiB at 0xffffffff80000000 -> kernel_phys_base (64 x 2 MiB) */
    leaq __mb2_kern_pd_off(%r13), %rbx
    movq %r13, %rax
    orq $0x83, %rax
    xorl %ecx, %ecx
.Lfill_kern_64:
    movq %rax, (%rbx, %rcx, 8)
    addq $0x200000, %rax
    incq %rcx
    cmpq $64, %rcx
    jb .Lfill_kern_64

    /* Ensure IA32_EFER.NXE if supported */
    testl $(1 << 20), %r14d
    jz .Lno_nx_64
    movl $0xC0000080, %ecx
    rdmsr
    orl $(1 << 11), %eax
    wrmsr
.Lno_nx_64:

    /* Switch CR3 to our page tables (preserving identity map at PML4[0]) */
    leaq __mb2_pml4_off(%r13), %rax
    movq %rax, %cr3

    /* Load our clean 64-bit GDT */
    leaq mb2_gdtr(%rip), %rax
    movw $23, (%rax)
    leaq __mb2_gdt64_off(%r13), %rcx
    movq %rcx, 2(%rax)
    lgdt (%rax)

    movq %r12, %rdi
    movq %r13, %rsi

    pushq $0x08
    movabs $mb2_enter_high_half, %rax
    pushq %rax
    lretq

/* --------------------------------------------------------------------------
 * Common higher-half 64-bit entry (RDI = mbi_phys, RSI = kernel_phys_base)
 * -------------------------------------------------------------------------- */
.code64
mb2_enter_high_half:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw %ax, %fs
    movw %ax, %gs

    movabs $mb2_boot_stack_top, %rsp
    xorq %rbp, %rbp
    call mb2_boot_main

.Lhalt:
    cli
    hlt
    jmp .Lhalt

.section .bss
.balign 4096
.global mb2_pml4
.global mb2_hhdm_pdpt
.global mb2_hhdm_pd
.global mb2_kern_pdpt
.global mb2_kern_pd
mb2_pml4:
    .skip 4096
mb2_hhdm_pdpt:
    .skip 4096
mb2_hhdm_pd:
    .skip 4096 * 4
mb2_kern_pdpt:
    .skip 4096
mb2_kern_pd:
    .skip 4096

.balign 16
mb2_gdtr:
    .skip 16

.balign 16
mb2_boot_stack:
    .skip 32768
mb2_boot_stack_top:
