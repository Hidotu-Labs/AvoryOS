#ifndef ASCENSION_FAULT_FAULT_H
#define ASCENSION_FAULT_FAULT_H

#include <stdint.h>

struct registers;

void fault_init(void);
void fault_log_add(struct registers *regs, int sig, uint64_t cr2);
void fault_init_exceptions(void);
void isr_report_user_fault(struct registers *regs, int sig, uint64_t addr);
void stack_chk_init(void);
uint64_t stack_chk_gen_canary(void);

#endif /* ASCENSION_FAULT_FAULT_H */
