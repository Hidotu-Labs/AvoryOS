#ifndef ASCENSION_FAULT_KPF_DUMP_H
#define ASCENSION_FAULT_KPF_DUMP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct registers;

// Report a kernel-mode page fault that the paging engine refused, going
// straight to the serial port without taking a single lock. Called before the
// panic screen is written directly to the cached framebuffer scanout.
void kpf_dump_page_fault(struct registers *regs, uint64_t cr2);

// Capture an unguarded kernel access before the pager terminates its thread.
// This does not consume the fatal-panic report guard or change fault handling.
void kpf_dump_thread_fault(struct registers *regs, uint64_t cr2);

// Compact lock-free register and control-state record for #DF. It avoids page
// walks, thread lookups, and the ordinary panic/console machinery.
void kpf_dump_double_fault(struct registers *regs);

// Full lock-free dump for exceptions that never reach the paging engine
// (#UD, #GP, #SS, unhandled vectors): machine state, thread context, a page
// walk for RIP, the code bytes there, a stack scan and the RBP chain.
void kpf_dump_exception(const char *reason, struct registers *regs);

// One lock-free line announcing that a panic started, in case later reporting
// fails before the serial dump or direct scanout has finished.
void kpf_dump_panic_entry(const char *reason, struct registers *regs);

// Panic on top of a panic that was still printing. Keep this path compact and
// lock-free, then halt without attempting a second report.
void kpf_dump_panic_recursion(const char *reason, struct registers *regs);

// Read one byte through the faulting address space's page tables; false when
// the address does not translate. Safe to call from the panic path.
bool kpf_peek_byte(uint64_t vaddr, uint8_t *out_byte);

// Collect up to `max` stack words from `sp` that point into the kernel image
// just after a call instruction (likely return addresses), for the panic
// screen. Uses the same bounds as the serial stack scan.
size_t kpf_collect_return_addresses(uint64_t sp, uint64_t *out, size_t max);

#endif /* ASCENSION_FAULT_KPF_DUMP_H */
