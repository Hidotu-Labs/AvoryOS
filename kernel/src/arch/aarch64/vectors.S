.section .text, "ax"

.macro slot target
    .balign 128
    b \target
.endm

.balign 2048
.global arm_vector_table
arm_vector_table:
    slot unexpected
    slot unexpected
    slot unexpected
    slot unexpected
    slot sync_el1
    slot irq_el1
    slot unexpected
    slot unexpected
    slot sync_el1
    slot unexpected
    slot unexpected
    slot unexpected
    slot unexpected
    slot unexpected
    slot unexpected
    slot unexpected
    .balign 2048

.macro save_frame
    sub sp, sp, #272
    stp x0, x1, [sp, #0]
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x19, [sp, #144]
    stp x20, x21, [sp, #160]
    stp x22, x23, [sp, #176]
    stp x24, x25, [sp, #192]
    stp x26, x27, [sp, #208]
    stp x28, x29, [sp, #224]
    mrs x0, elr_el1
    stp x30, x0, [sp, #240]
    mrs x0, spsr_el1
    str x0, [sp, #256]
    mov x0, sp
.endm

sync_el1:
    save_frame
    bl arm_handle_sync
    b restore

irq_el1:
    save_frame
    bl arm_handle_irq
    b restore

unexpected:
    msr daifset, #0xf
    bl arm_unexpected_exception
1:
    wfe
    b 1b

.global arm_enter_user
.type arm_enter_user, %function
arm_enter_user:
    msr sp_el0, x1
    sub sp, sp, #272
    mov x2, sp
    add x3, sp, #272
1:
    stp xzr, xzr, [x2], #16
    cmp x2, x3
    b.ne 1b
    str x0, [sp, #248]
    mov x1, #0x3c0 // EL0t, with interrupts masked for the init probe.
    str x1, [sp, #256]
    mov x0, sp
    b restore
.size arm_enter_user, . - arm_enter_user

// Enter an independent user task and leave a kernel continuation on
// the worker stack. x1 points to the per-CPU continuation slot.
.global arm_run_user_frame
.type arm_run_user_frame, %function
arm_run_user_frame:
    sub sp, sp, #96
    stp x19, x20, [sp, #0]
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    mov x2, sp
    str x2, [x1]
    sub sp, sp, #272
    mov x1, sp
    add x2, sp, #272
1:
    ldp x3, x4, [x0], #16
    stp x3, x4, [x1], #16
    cmp x1, x2
    b.ne 1b
    mov x0, sp
    b restore
.size arm_run_user_frame, . - arm_run_user_frame

.global arm_resume_kernel
.type arm_resume_kernel, %function
arm_resume_kernel:
    mov sp, x0
    ldp x19, x20, [sp, #0]
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    add sp, sp, #96
    ret
.size arm_resume_kernel, . - arm_resume_kernel

restore:
    mov sp, x0
    ldp x30, x0, [sp, #240]
    ldr x1, [sp, #256]
    msr elr_el1, x0
    msr spsr_el1, x1
    ldp x0, x1, [sp, #0]
    ldp x2, x3, [sp, #16]
    ldp x4, x5, [sp, #32]
    ldp x6, x7, [sp, #48]
    ldp x8, x9, [sp, #64]
    ldp x10, x11, [sp, #80]
    ldp x12, x13, [sp, #96]
    ldp x14, x15, [sp, #112]
    ldp x16, x17, [sp, #128]
    ldp x18, x19, [sp, #144]
    ldp x20, x21, [sp, #160]
    ldp x22, x23, [sp, #176]
    ldp x24, x25, [sp, #192]
    ldp x26, x27, [sp, #208]
    ldp x28, x29, [sp, #224]
    add sp, sp, #272
    eret

.global arm_probe_store
.global arm_probe_store_pc
arm_probe_store:
arm_probe_store_pc:
    str x1, [x0]
    ret

.global arm_probe_load
.global arm_probe_load_pc
arm_probe_load:
arm_probe_load_pc:
    ldr x0, [x0]
    ret

.global arm_probe_exec
arm_probe_exec:
    br x0

.global arm_save_user_fp
.type arm_save_user_fp, %function
arm_save_user_fp:
    stp q0, q1, [x0, #0]
    stp q2, q3, [x0, #32]
    stp q4, q5, [x0, #64]
    stp q6, q7, [x0, #96]
    stp q8, q9, [x0, #128]
    stp q10, q11, [x0, #160]
    stp q12, q13, [x0, #192]
    stp q14, q15, [x0, #224]
    stp q16, q17, [x0, #256]
    stp q18, q19, [x0, #288]
    stp q20, q21, [x0, #320]
    stp q22, q23, [x0, #352]
    stp q24, q25, [x0, #384]
    stp q26, q27, [x0, #416]
    stp q28, q29, [x0, #448]
    stp q30, q31, [x0, #480]
    mrs x1, fpsr
    mrs x2, fpcr
    str x1, [x0, #512]
    str x2, [x0, #520]
    ret
.size arm_save_user_fp, . - arm_save_user_fp

.global arm_restore_user_fp
.type arm_restore_user_fp, %function
arm_restore_user_fp:
    ldp q0, q1, [x0, #0]
    ldp q2, q3, [x0, #32]
    ldp q4, q5, [x0, #64]
    ldp q6, q7, [x0, #96]
    ldp q8, q9, [x0, #128]
    ldp q10, q11, [x0, #160]
    ldp q12, q13, [x0, #192]
    ldp q14, q15, [x0, #224]
    ldp q16, q17, [x0, #256]
    ldp q18, q19, [x0, #288]
    ldp q20, q21, [x0, #320]
    ldp q22, q23, [x0, #352]
    ldp q24, q25, [x0, #384]
    ldp q26, q27, [x0, #416]
    ldp q28, q29, [x0, #448]
    ldp q30, q31, [x0, #480]
    ldr x1, [x0, #512]
    ldr x2, [x0, #520]
    msr fpsr, x1
    msr fpcr, x2
    ret
.size arm_restore_user_fp, . - arm_restore_user_fp

.section .note.GNU-stack, "", @progbits
