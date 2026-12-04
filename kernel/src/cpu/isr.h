#ifndef CPU_ISR_H
#define CPU_ISR_H

#include <stdbool.h>
#include <stdint.h>

struct registers {
  uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
  uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
  uint64_t int_no, err_code;
  uint64_t rip, cs, rflags, rsp, ss;
};

typedef void (*isr_t)(struct registers *);
void register_interrupt_handler(uint8_t n, isr_t handler);
int interrupt_vector_alloc(isr_t handler);
/* The handler currently installed for a vector (diagnostics). */
isr_t interrupt_vector_handler(uint8_t vector);
void interrupt_vector_free(uint8_t vector);

/* Number of interrupt deliveries for a CPU and IDT vector. */
uint64_t isr_get_vector_count(uint32_t cpu_id, uint32_t vector);

void isr_handler(struct registers *regs);

void isr_init_exceptions(void);
void signal_deliver(struct registers *regs);
void isr_report_user_fault(struct registers *regs, int sig, uint64_t addr);

// Switch ISR EOI routing from legacy PIC to Local APIC mode.
void isr_set_apic_mode(bool enabled);

#endif
