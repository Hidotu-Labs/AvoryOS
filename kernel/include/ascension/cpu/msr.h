#ifndef CPU_MSR_H
#define CPU_MSR_H

#include <stdbool.h>
#include <stdint.h>

#define IA32_SPEC_CTRL        0x00000048U
#define SPEC_CTRL_IBRS        (1ULL << 0)
#define SPEC_CTRL_STIBP       (1ULL << 1)
#define SPEC_CTRL_SSBD        (1ULL << 2)
#define IA32_PRED_CMD         0x00000049U
#define PRED_CMD_IBPB         (1ULL << 0)
#define IA32_ARCH_CAPABILITIES 0x0000010AU
#define ARCH_CAP_MDS_NO       (1ULL << 5)
#define ARCH_CAP_TAA_NO       (1ULL << 8)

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

/* Fault-protected MSR access for model-specific registers that may not exist
 * on the current CPU (or may be blocked by a hypervisor).  A #GP lands on the
 * exception-table fixup label, so callers get false instead of a kernel panic. */
static inline bool rdmsr_safe(uint32_t msr, uint64_t *value) {
    uint32_t lo = 0, hi = 0, ok = 1;
    __asm__ volatile(
        "1:\n\t"
        "rdmsr\n\t"
        "jmp 2f\n\t"
        "3:\n\t"
        "xor %k0, %k0\n\t"
        "2:\n\t"
        ".pushsection __ex_table,\"a\"\n\t"
        ".align 8\n\t"
        ".quad 1b, 3b\n\t"
        ".popsection\n\t"
        : "+&r"(ok), "=a"(lo), "=d"(hi)
        : "c"(msr)
        : "memory");
    if (!ok)
        return false;
    if (value)
        *value = ((uint64_t)hi << 32) | lo;
    return true;
}

static inline bool wrmsr_safe(uint32_t msr, uint64_t value) {
    uint32_t lo = (uint32_t)(value & 0xFFFFFFFFU);
    uint32_t hi = (uint32_t)(value >> 32);
    uint32_t ok = 1;
    __asm__ volatile(
        "1:\n\t"
        "wrmsr\n\t"
        "jmp 2f\n\t"
        "3:\n\t"
        "xor %k0, %k0\n\t"
        "2:\n\t"
        ".pushsection __ex_table,\"a\"\n\t"
        ".align 8\n\t"
        ".quad 1b, 3b\n\t"
        ".popsection\n\t"
        : "+&r"(ok)
        : "c"(msr), "a"(lo), "d"(hi)
        : "memory");
    return ok != 0;
}

#endif
