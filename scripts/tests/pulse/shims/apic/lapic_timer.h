#ifndef APIC_LAPIC_TIMER_H
#define APIC_LAPIC_TIMER_H

#include <stdint.h>

extern uint64_t host_mock_now_ns;

static inline uint64_t lapic_timer_get_ns(void) {
    return host_mock_now_ns;
}

#endif
