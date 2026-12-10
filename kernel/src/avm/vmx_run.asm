; vmx_run_vcpu(vmcs_pa, gprs, resume)
; Loads the guest GPRs, enters VMX, stores guest GPRs on VM-exit,
; and restores the host callee-saved registers.
bits 64
default rel

section .text
global vmx_run_vcpu
global vmx_vmexit_stub

vmx_run_vcpu:
    push rbp
    push rbx
    push r12
    push r13
    push r14
    push r15
    push rdx
    push rsi
    push rdi

    vmptrld [rsp]

    mov rax, 0x00006c14
    mov rdx, rsp
    vmwrite rax,rdx

    mov rax, [rsp+8]
    mov rbx, [rax+8]
    mov rcx, [rax+16]
    mov rdx, [rax+24]
    mov rbp, [rax+56]
    mov r8,  [rax+64]
    mov r9,  [rax+72]
    mov r10, [rax+80]
    mov r11, [rax+88]
    mov r12, [rax+96]
    mov r13, [rax+104]
    mov r14, [rax+112]
    mov r15, [rax+120]
    mov rsi, [rax+32]
    mov rdi, [rax+40]
    mov rax, [rax]

    cmp qword [rsp+16], 0
    je vmx_launch
    vmresume
    jmp vmx_launch_failed

vmx_launch:
    vmlaunch

vmx_launch_failed:
    mov rax, 1
    add rsp, 24
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbx
    pop rbp
    ret

vmx_vmexit_stub:
    push rax
    push r10
    mov rax, [rsp+24]
    mov r10, [rsp]
    mov [rax+80], r10
    mov r10, [rsp+8]
    mov [rax+0], r10
    mov [rax+8], rbx
    mov [rax+16], rcx
    mov [rax+24], rdx
    mov [rax+56], rbp
    mov [rax+64], r8
    mov [rax+72], r9
    mov [rax+88], r11
    mov [rax+96], r12
    mov [rax+104], r13
    mov [rax+112], r14
    mov [rax+120], r15
    mov [rax+32], rsi
    mov [rax+40], rdi

    add rsp, 40
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbx
    pop rbp
    xor eax, eax
    ret
