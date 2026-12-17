#ifndef ASCENSION_CPU_SMP_CALL_H
#define ASCENSION_CPU_SMP_CALL_H

#include <stdint.h>

/*
 * Run a short, interrupt-safe callback on a specific logical CPU.
 *
 * Used by the native CPU device drivers (/dev/cpu/N/cpuid, msr and the
 * per-core temperature readers) so multi-socket/multi-core MSRs and CPUID
 * leaves are read on the CPU the caller asked for.  The callback runs with
 * interrupts disabled on the target CPU and must not sleep or take locks.
 *
 * Returns 0 after the callback completed, -EINVAL for a bad argument,
 * -ENODEV when the CPU is absent/offline, or -ENOSYS if APIC IPI delivery is
 * unavailable.
 */
typedef void (*smp_call_fn_t)(void *ctx);
int smp_call_single(uint32_t cpu_id, smp_call_fn_t fn, void *ctx);

#endif
