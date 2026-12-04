.section .text, "ax"
.global _start
_start:
    // Linux AArch64 process entry stack starts with argc and argv.
    ldp x0, x1, [sp]
    cmp x0, #1
    b.ne fail
    ldrb w0, [x1]
    cmp w0, #'/'
    b.ne fail
    ldp x0, x1, [sp, #16]
    orr x0, x0, x1
    cbnz x0, fail

    add x2, sp, #32
auxv:
    ldp x0, x1, [x2], #16
    cbz x0, fail
    cmp x0, #6 // AT_PAGESZ
    b.ne auxv
    cmp x1, #4096
    b.ne fail

    adr x3, bss_probe
    ldr x0, [x3]
    cbnz x0, fail
    mov x0, #42
    str x0, [x3]
    ldr x1, [x3]
    cmp x0, x1
    b.ne fail

    mov x8, #0xffff
    svc #0
    cmn x0, #38
    b.ne fail

    mov x8, #64
    mov x0, #1
    mov x1, #0x09000000 // Kernel-only PL011 mapping.
    mov x2, #1
    svc #0
    cmn x0, #14
    b.ne fail

    mov x8, #64
    mov x0, #1
    adr x1, message
    mov x2, #message_end - message
    svc #0
    cmp x0, #message_end - message
    b.ne fail

    sub sp, sp, #32
    mov x0, sp
    mov x1, #0
    mov x2, #0
    mov x8, #168 // getcpu
    svc #0
    cbnz x0, fail
    ldr w24, [sp]
    cbz w24, no_pipes
    mov x0, sp
    mov x1, #0
    mov x8, #59 // pipe2
    svc #0
    cbnz x0, fail
    ldp w20, w21, [sp]
    mov x0, sp
    mov x1, #0
    mov x8, #59
    svc #0
    cbnz x0, fail
    ldp w22, w23, [sp]
no_pipes:
    add sp, sp, #32
    mov x19, #3
process_round:
    mov x9, #0x1234
    msr tpidr_el0, x9
    mov x9, #0x5678
    fmov d0, x9
    mov x8, #220 // clone(SIGCHLD, 0, 0, 0, 0)
    mov x0, #17
    mov x1, #0
    mov x2, #0
    mov x3, #0
    mov x4, #0
    svc #0
    cbz x0, child
    cmp x0, #2
    b.ne fail

    cbz w24, no_parent_barrier
    sub sp, sp, #16
    strb w24, [sp]
    mov w0, w21
    mov x1, sp
    mov x2, #1
    mov x8, #64
    svc #0
    cmp x0, #1
    b.ne fail
    mov w0, w22
    mov x1, sp
    mov x2, #1
    mov x8, #63
    svc #0
    cmp x0, #1
    b.ne fail
    ldrb w0, [sp]
    add sp, sp, #16
    cbz w0, fail
    cmp w0, w24
    b.eq fail
    mov x0, #2
no_parent_barrier:

    // Change parent state after cloning. The child sees the earlier values.
    mov x9, #0x4321
    msr tpidr_el0, x9
    mov x9, #0x8765
    fmov d0, x9
    sub sp, sp, #16
    mov x1, sp
    mov x2, #0
    mov x3, #0
    mov x8, #260 // wait4
    svc #0
    cmp x0, #2
    b.ne fail
    ldr w0, [sp]
    add sp, sp, #16
    cmp w0, #0x700
    b.ne fail
    adr x3, bss_probe
    ldr x0, [x3]
    cmp x0, #42
    b.ne fail
    mrs x0, tpidr_el0
    mov x1, #0x4321
    cmp x0, x1
    b.ne fail
    fmov x0, d0
    mov x1, #0x8765
    cmp x0, x1
    b.ne fail
    subs x19, x19, #1
    b.ne process_round
    cbz w24, no_close_pipes
    mov w0, w20
    mov x8, #57
    svc #0
    mov w0, w21
    svc #0
    mov w0, w22
    svc #0
    mov w0, w23
    svc #0
    mov x0, #1
    adr x1, concurrent_message
    mov x2, #concurrent_message_end - concurrent_message
    mov x8, #64
    svc #0
no_close_pipes:
    mov x0, #1
    adr x1, process_message
    mov x2, #process_message_end - process_message
    mov x8, #64
    svc #0
    sub sp, sp, #32
    adr x9, signal_handler
    mov x10, #0x04000000
    orr x10, x10, #4
    stp x9, x10, [sp]
    adr x9, signal_return
    stp x9, xzr, [sp, #16]
    mov x0, #10
    mov x1, sp
    mov x2, #0
    mov x3, #8
    mov x8, #134 // rt_sigaction
    svc #0
    cbnz x0, fail
    add sp, sp, #32
    mov x0, #1
    mov x1, #10
    mov x8, #129 // kill
    svc #0
    cbnz x0, fail
    adr x9, signal_seen
    ldr x0, [x9]
    cmp x0, #10
    b.ne fail
    fmov x0, d0
    mov x1, #0x8765
    cmp x0, x1
    b.ne fail
    mov x0, #1
    adr x1, signal_message
    mov x2, #signal_message_end - signal_message
    mov x8, #64
    svc #0
    mov x0, #17
    mov x1, #0
    mov x2, #0
    mov x3, #0
    mov x4, #0
    mov x8, #220
    svc #0
    cbz x0, protection_child
    cmp x0, #2
    b.ne fail
    sub sp, sp, #16
    mov x1, sp
    mov x2, #0
    mov x3, #0
    mov x8, #260
    svc #0
    cmp x0, #2
    b.ne fail
    ldr w0, [sp]
    add sp, sp, #16
    cmp w0, #11 // The child died with SIGSEGV.
    b.ne fail
    mov x0, #1
    adr x1, protection_message
    mov x2, #protection_message_end - protection_message
    mov x8, #64
    svc #0
    mov x0, #0
    b exit
protection_child:
    adr x0, _start
    str wzr, [x0]
    b fail

signal_handler:
    ldr w9, [x1]
    cmp w0, w9
    b.ne fail
    adr x9, signal_seen
    str x0, [x9]
    fmov d0, xzr
    ret
signal_return:
    mov x8, #139
    svc #0
    brk #0

child:
    cbz w24, no_child_barrier
    sub sp, sp, #16
    mov w0, w20
    mov x1, sp
    mov x2, #1
    mov x8, #63
    svc #0
    cmp x0, #1
    b.ne fail
    ldrb w0, [sp]
    cmp w0, w24
    b.ne fail
    mov x0, sp
    mov x1, #0
    mov x2, #0
    mov x8, #168
    svc #0
    cbnz x0, fail
    mov w0, w23
    mov x1, sp
    mov x2, #1
    mov x8, #64
    svc #0
    cmp x0, #1
    b.ne fail
    add sp, sp, #16
no_child_barrier:
    mrs x0, tpidr_el0
    mov x1, #0x1234
    cmp x0, x1
    b.ne fail
    fmov x0, d0
    mov x1, #0x5678
    cmp x0, x1
    b.ne fail
    adr x3, bss_probe
    mov x0, #99
    str x0, [x3]
    sub sp, sp, #16
    adr x0, hello_path
    stp x0, xzr, [sp]
    mov x1, sp
    mov x2, #0
    mov x8, #221 // execve
    svc #0

fail:
    mov x0, #1
exit:
    mov x8, #93
    svc #0
    brk #0

.section .rodata, "a"
message:
    .ascii "AArch64 EL0 write: PASS\n"
message_end:
process_message:
    .ascii "AArch64 clone/exec/wait TLS and SIMD: PASS\n"
process_message_end:
concurrent_message:
    .ascii "AArch64 simultaneous EL0 processes: PASS\n"
concurrent_message_end:
signal_message:
    .ascii "AArch64 signal and rt_sigreturn: PASS\n"
signal_message_end:
protection_message:
    .ascii "AArch64 EL0 text protection: PASS\n"
protection_message_end:
hello_path:
    .asciz "/bin/hello"

.section .bss, "aw", %nobits
.balign 8
bss_probe:
    .skip 8
signal_seen:
    .skip 8

.section .note.GNU-stack, "", @progbits
