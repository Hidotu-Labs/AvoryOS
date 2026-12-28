/* Shared by smp.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SMP_SMP_INTERNAL_H
#define SRC_SMP_SMP_INTERNAL_H

#include "smp/smp.h"
#include "hal/hal.h"
#include <ascension/acpi/acpi.h>
#include "apic/lapic.h"
#include "apic/lapic_timer.h"
#include "console/console.h"
#include "console/klog.h"
#include <ascension/cpu/features.h>
#include <ascension/fault/fault.h>
#include <ascension/cpu/fpu.h>
#include <ascension/arch/x86_64/gdt.h>
#include <ascension/arch/x86_64/idt.h>
#include <ascension/cpu/isr.h>
#include <ascension/cpu/tsc.h>
#include "drivers/timer/pit.h"
#include <ascension/drivers/cpu/cpu_drivers.h>
#include <ascension/io/io.h>
#include "lib/string.h"
#include "lib/tsc.h"
#include <ascension/mm/pmm.h>
#include <ascension/mm/numa.h>
#include <ascension/mm/pcid.h>
#include <ascension/mm/vmm.h>
#include <ascension/syscalls/syscall.h>
#include <ascension/sched/sched.h>
#include <stdbool.h>
#include <stddef.h>

#define MSR_MTRRCAP 0xFEU
#define MSR_MTRR_DEF_TYPE 0x2FFU
#define MSR_MTRR_PHYSBASE(i) (0x200U + 2U * (uint32_t)(i))
#define MSR_MTRR_PHYSMASK(i) (0x201U + 2U * (uint32_t)(i))
#define CPU_MAX_VAR_MTRRS 16U
#define MSR_KERNEL_GS_BASE 0xC0000102

// External Trampoline Symbols
extern uint8_t trampoline_start[];
extern uint8_t trampoline_end[];
extern uint8_t trampoline_wake_entry[];
extern uint8_t trampoline_data_cr3[];
extern uint8_t trampoline_data_rip[];
extern uint8_t trampoline_data_ap_count[];
extern uint8_t trampoline_data_mode[];
extern uint8_t trampoline_data_resume_rsp[];
extern uint8_t trampoline_data_resume_rip[];
extern uint8_t trampoline_data_resume_cr4[];
extern uint8_t trampoline_data_resume_cr0[];
extern uint8_t trampoline_data_resume_efer[];
extern uint8_t trampoline_ap_records[];
extern uint8_t trampoline_ap_records_end[];

extern uintptr_t __stack_chk_guard;

extern struct cpu_info smp_cpus[MAX_CPUS];
extern uint32_t cpu_count;
extern volatile bool s3_park_requested;
extern volatile uint64_t s3_park_ack_mask;
extern const uint32_t s3_fixed_mtrr_msrs[11];
extern bool s3_mtrr_saved;
extern bool s3_mtrr_fixed_valid;
extern uint32_t s3_mtrr_vcnt;
extern uint64_t s3_mtrr_def_type;
extern uint64_t s3_mtrr_fixed[11];
extern uint64_t s3_mtrr_var_base[CPU_MAX_VAR_MTRRS];
extern uint64_t s3_mtrr_var_mask[CPU_MAX_VAR_MTRRS];
extern volatile uint32_t ap_shared_init_lock;
void print_uint32(uint32_t num);
void tsc_sync_serve(uint32_t cpu_id);
void cpu_restore_s3_mtrrs(void);
void cpu_s3_park_ipi(struct registers *regs);
extern volatile bool cpu_gs_installed;
__attribute__((no_stack_protector)) void
cpu_set_gs_base(struct cpu_info *info);
__attribute__((no_stack_protector)) void ap_main(struct cpu_info *bootstrap);

static inline void print_hex32(uint32_t num) {
  const char *hex = "0123456789ABCDEF";
  for (int i = 28; i >= 0; i -= 4) {
    console_putchar(hex[(num >> i) & 0xF]);
  }
}

static inline void wrmsr(uint32_t msr, uint64_t value) {
  uint32_t lo = (uint32_t)(value & 0xFFFFFFFF);
  uint32_t hi = (uint32_t)(value >> 32);
  __asm__ volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi));
}

static inline uint64_t rdmsr(uint32_t msr) {
  uint32_t lo, hi;
  __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
  return ((uint64_t)hi << 32) | lo;
}

static inline bool cpu_supports_mtrr(void) {
  uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
  __asm__ volatile("cpuid"
                   : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                   : "a"(1), "c"(0)
                   : "memory");
  return (edx & (1U << 12)) != 0;
}

#endif
