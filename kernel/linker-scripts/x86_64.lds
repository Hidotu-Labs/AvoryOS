OUTPUT_FORMAT(elf64-x86-64)
ENTRY(kmain)

KERNEL_VIRT_BASE  = 0xffffffff80000000;
KERNEL_PHYS_BASE  = 0x200000;
KERNEL_VMA_OFFSET = KERNEL_VIRT_BASE - KERNEL_PHYS_BASE;

PHDRS {
    requests PT_LOAD FLAGS(6); /* PF_R | PF_W */
    text     PT_LOAD FLAGS(5); /* PF_R | PF_X */
    rodata   PT_LOAD FLAGS(4); /* PF_R */
    data     PT_LOAD FLAGS(6); /* PF_R | PF_W */
}

SECTIONS {
    . = KERNEL_VIRT_BASE;
    __kernel_start = .;

    .limine_requests : AT(ADDR(.limine_requests) - KERNEL_VMA_OFFSET) {
        . = ALIGN(8);
        KEEP(*(.multiboot))
        KEEP(*(.limine_requests_start))
        KEEP(*(.limine_requests))
        KEEP(*(.limine_requests_end))
    } :requests

    . = ALIGN(0x1000);

    .text : AT(ADDR(.text) - KERNEL_VMA_OFFSET) {
        KEEP(*(.multiboot.text))
        __kernel_text_start = .;
        *(.text .text.*)
        __kernel_text_end = .;
    } :text

    . = ALIGN(0x1000);

    .rodata : AT(ADDR(.rodata) - KERNEL_VMA_OFFSET) {
        *(.rodata .rodata.*)
        . = ALIGN(8);
        __start___ex_table = .;
        KEEP(*(__ex_table))
        __stop___ex_table = .;
    } :rodata

    /* LinuxKPI module parameters and __setup/early_param handlers.  The
     * parser in linuxkpi/src/params.c walks these when applying the boot
     * command line.  KEEP is mandatory: --gc-sections would discard the
     * entries (and their referenced variables/functions) otherwise. */
    .kpi_params : AT(ADDR(.kpi_params) - KERNEL_VMA_OFFSET) ALIGN(8) {
        __kpi_param_start = .;
        KEEP(*(.kpi_params))
        __kpi_param_end = .;
    } :rodata

    .kpi_setups : AT(ADDR(.kpi_setups) - KERNEL_VMA_OFFSET) ALIGN(8) {
        __kpi_setup_start = .;
        KEEP(*(.kpi_setups))
        __kpi_setup_end = .;
    } :rodata

    . = ALIGN(0x1000);

    /* LinuxKPI initcalls (module_init and friends).  Upstream Linux places
     * these function pointers in .initcall<level>.init sections.  The walker
     * in kernel/src/linuxkpi/init.c iterates __initcall_start..__initcall_end
     * in link order; the per-level symbols mirror what Linux's do_initcalls()
     * expects if we ever import it.  KEEP is mandatory: --gc-sections would
     * otherwise discard the sections and their referenced functions. */
    .initcall : AT(ADDR(.initcall) - KERNEL_VMA_OFFSET) ALIGN(16) {
        __initcall_start = .;
        __initcall0_start = .;
        KEEP(*(.initcall0.init))
        KEEP(*(.initcall0s.init))
        __initcall1_start = .;
        KEEP(*(.initcall1.init))
        KEEP(*(.initcall1s.init))
        __initcall2_start = .;
        KEEP(*(.initcall2.init))
        KEEP(*(.initcall2s.init))
        __initcall3_start = .;
        KEEP(*(.initcall3.init))
        KEEP(*(.initcall3s.init))
        __initcall4_start = .;
        KEEP(*(.initcall4.init))
        KEEP(*(.initcall4s.init))
        __initcall5_start = .;
        KEEP(*(.initcall5.init))
        KEEP(*(.initcall5s.init))
        __initcall6_start = .;
        KEEP(*(.initcall6.init))
        KEEP(*(.initcall6s.init))
        __initcall7_start = .;
        KEEP(*(.initcall7.init))
        KEEP(*(.initcall7s.init))
        __initcall_end = .;
    } :data

    .bug_table : AT(ADDR(.bug_table) - KERNEL_VMA_OFFSET) ALIGN(8) {
        __start___bug_table = .;
        KEEP(*(__bug_table))
        __stop___bug_table = .;
    } :data

    .data : AT(ADDR(.data) - KERNEL_VMA_OFFSET) {
        . = ALIGN(0x1000);
        __kpi_percpu_start = .;
        KEEP(*(.kpi_percpu .data..percpu .data..percpu.*))
        . = ALIGN(0x1000);
        __kpi_percpu_end = .;
        *(.data .data.*)
    } :data

    .bss : AT(ADDR(.bss) - KERNEL_VMA_OFFSET) {
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(0x1000);
        __kpi_percpu_copies = .;
        /* Native MAX_CPUS=64: CPU zero uses the initialized template. */
        . += (__kpi_percpu_end - __kpi_percpu_start) * 63;
    } :data

    . = ALIGN(0x1000);
    __kernel_end = .;

    __mb2_entry_bios32_phys = mb2_entry_bios32 - KERNEL_VMA_OFFSET;
    __mb2_entry_efi64_phys  = mb2_entry_efi64  - KERNEL_VMA_OFFSET;
    __mb2_stub_vma_offset   = mb2_stub_base    - KERNEL_VIRT_BASE;
    __mb2_pml4_off          = mb2_pml4         - KERNEL_VIRT_BASE;
    __mb2_hhdm_pdpt_off     = mb2_hhdm_pdpt    - KERNEL_VIRT_BASE;
    __mb2_hhdm_pd_off       = mb2_hhdm_pd      - KERNEL_VIRT_BASE;
    __mb2_kern_pdpt_off     = mb2_kern_pdpt    - KERNEL_VIRT_BASE;
    __mb2_kern_pd_off       = mb2_kern_pd      - KERNEL_VIRT_BASE;
    __mb2_gdt64_off         = mb2_gdt64        - KERNEL_VIRT_BASE;

    /DISCARD/ : {
        *(.eh_frame*)
        *(.note .note.*)
        *(.comment)
    }
}
