.section .text.entry, "ax"
.global _start
.type _start, %function
_start:
    // Switch to our own EL1h stack before installing exception vectors.
    msr spsel, #1
    adrp x9, boot_stack_top
    add x9, x9, :lo12:boot_stack_top
    mov sp, x9
    msr tpidr_el1, xzr
    bl aarch64_boot
1:
    wfe
    b 1b
.size _start, . - _start

// Limine supplies the AP handoff record in x0. Switch to the
// secondary CPU's kernel stack before installing its vectors.
.global arm_secondary_entry
.type arm_secondary_entry, %function
arm_secondary_entry:
    ldr x9, [x0, #32]
    ldr x9, [x9]
    msr spsel, #1
    mov sp, x9
    msr tpidr_el1, xzr
    bl arm_secondary_main
1:
    wfe
    b 1b
.size arm_secondary_entry, . - arm_secondary_entry

.section .bss, "aw", %nobits
.balign 16
boot_stack:
    .skip 32768
boot_stack_top:

.section .note.GNU-stack, "", @progbits
