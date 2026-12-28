/* What the rest of the kernel links against when LOCKDIAG is off. */
#include "lockdiag.h"
#include <ascension/mm/vmm.h>

#if !LOCKDIAG

void lockdiag_init(void) {}
void lockdiag_tick(void) {}
void lockdiag_keyboard_event(uint16_t code, bool pressed) {
  (void)code;
  (void)pressed;
}
void lockdiag_keyboard_scancode(uint8_t scancode, bool extended, bool release) {
  (void)scancode;
  (void)extended;
  (void)release;
}
void lockdiag_dump_all(const char *reason) { (void)reason; }
uint64_t lockdiag_probe_cpus(uint32_t timeout_ms) {
  (void)timeout_ms;
  return 0;
}
bool lockdiag_self_holds_vmm_lock(uint32_t self_id) {
  return vmm_cpu_holds_lock(self_id);
}
void lockdiag_spot_take(int id, uint64_t wait_cycles, uint64_t ip) {
  (void)id;
  (void)wait_cycles;
  (void)ip;
}
void lockdiag_spot_drop(int id) { (void)id; }
bool lockdiag_spot_held_by_self(int id) {
  (void)id;
  return false;
}
lockdiag_stats_t *lockdiag_stats(void) { return (lockdiag_stats_t *)0; }
const char *lockdiag_spot_name(int id) {
  (void)id;
  return "lock";
}
lockdiag_spot_t *lockdiag_spot(int id) {
  (void)id;
  return (lockdiag_spot_t *)0;
}
#endif
