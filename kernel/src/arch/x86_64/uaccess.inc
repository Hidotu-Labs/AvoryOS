; Shared by the uaccess*.asm files.

extern cpu_has_smap_flag

; Open a user-access window for one routine, and close it again only if it was
; closed before: an outer window (AC already set by the caller) stays open.
; The caller's RFLAGS are kept on the stack for that. Do not restore them with
; popfq, which takes longer than copying a few hundred bytes; AC is the only
; flag these routines change that a caller can rely on.
; stac and clac are #UD on CPUs without SMAP, hence the runtime gate.
%define RFLAGS_AC 0x40000

%macro USER_ACCESS_BEGIN 0
    pushfq
    cmp byte [rel cpu_has_smap_flag], 0
    je %%smap_done
    stac
%%smap_done:
%endmacro

; Keeps every register, and changes only the arithmetic flags.
%macro USER_ACCESS_END 0
    test dword [rsp], RFLAGS_AC
    jnz %%keep_open
    cmp byte [rel cpu_has_smap_flag], 0
    je %%keep_open
    clac
%%keep_open:
    lea rsp, [rsp + 8]
%endmacro
