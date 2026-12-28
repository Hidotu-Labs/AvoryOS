#ifndef ASCENTOS_HAL_H
#define ASCENTOS_HAL_H

#include <stdbool.h>
#include <stdint.h>

/* Saved architecture interrupt state returned by hal_irq_save(). */
typedef uintptr_t hal_irq_state_t;

/* HAL lifecycle and architecture information. */
bool hal_init(void);
bool hal_is_initialized(void);
const char *hal_arch_name(void);

/* CPU execution primitives. */
void hal_cpu_relax(void);
void hal_cpu_halt(void);
uint64_t hal_cpu_cycle_count(void);

/* Local CPU interrupt control. Every spinlock runs these, so the kernel has
 * them inline: a lock and unlock pair made three calls for four instructions.
 * Host tests of kernel files supply their own versions. */
#if defined(__x86_64__) && defined(__STDC_HOSTED__) && !__STDC_HOSTED__
#define HAL_IRQ_INLINE 1
#define HAL_X86_RFLAGS_IF (1UL << 9)

static inline void hal_irq_enable(void) {
  __asm__ volatile("sti" ::: "memory");
}

static inline void hal_irq_disable(void) {
  __asm__ volatile("cli" ::: "memory");
}

static inline bool hal_irq_enabled(void) {
  uintptr_t flags;
  __asm__ volatile("pushfq; pop %0" : "=r"(flags));
  return (flags & HAL_X86_RFLAGS_IF) != 0;
}

static inline hal_irq_state_t hal_irq_save(void) {
  uintptr_t flags;
  __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) : : "memory");
  return flags;
}

static inline void hal_irq_restore(hal_irq_state_t state) {
  /* Restore symmetrically: re-disable if the saved state had IF
   * clear (an enable between save and restore must not leak). */
  if (state & HAL_X86_RFLAGS_IF)
    hal_irq_enable();
  else
    hal_irq_disable();
}
#else
void hal_irq_enable(void);
void hal_irq_disable(void);
bool hal_irq_enabled(void);
hal_irq_state_t hal_irq_save(void);
void hal_irq_restore(hal_irq_state_t state);
#endif

/* Legacy port-mapped I/O. */
void hal_port_write8(uint16_t port, uint8_t value);
void hal_port_write16(uint16_t port, uint16_t value);
void hal_port_write32(uint16_t port, uint32_t value);
uint8_t hal_port_read8(uint16_t port);
uint16_t hal_port_read16(uint16_t port);
uint32_t hal_port_read32(uint16_t port);
void hal_port_read16s(uint16_t port, void *buffer, uint32_t count);
void hal_port_write16s(uint16_t port, const void *buffer, uint32_t count);
void hal_io_wait(void);

#endif
