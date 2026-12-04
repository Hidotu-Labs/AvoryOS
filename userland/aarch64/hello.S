.section .text, "ax"
.global _start
_start:
    // execve starts an independent program with cleared TLS and SIMD state.
    mrs x0, tpidr_el0
    fmov x1, d0
    orr x0, x0, x1
    cbnz x0, fail
    ldp x0, x1, [sp]
    cmp x0, #1
    b.ne fail
    ldrb w0, [x1, #5]
    cmp w0, #'h'
    b.ne fail

#ifdef AVORY_SHARED_PROBE
    bl avory_probe_value
    mov x9, #0xabcd
    cmp x0, x9
    b.ne fail
#endif
    mov x0, #1
#ifdef AVORY_DYNAMIC_PROBE
    adr x1, message_pointer
    ldr x1, [x1]
#else
    adr x1, message
#endif
    mov x2, #message_end - message
    mov x8, #64
    svc #0
    cmp x0, #message_end - message
    b.ne fail
    mov x0, #7
    b exit

fail:
    mov x0, #1
exit:
    mov x8, #93
    svc #0
    brk #0

.section .rodata, "a"
message:
#ifdef AVORY_SHARED_PROBE
    .ascii "AArch64 shared-library PLT call: PASS\n"
#elif defined(AVORY_DYNAMIC_PROBE)
    .ascii "AArch64 dynamically relocated ELF: PASS\n"
#else
    .ascii "AArch64 external ELF executed\n"
#endif
message_end:

#ifdef AVORY_DYNAMIC_PROBE
.section .data, "aw"
.balign 8
message_pointer:
    .quad message
#endif

.section .bss, "aw", %nobits
    .skip 8

.section .note.GNU-stack, "", @progbits
