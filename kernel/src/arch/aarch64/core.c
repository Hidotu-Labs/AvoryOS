#include "early.h"

#include <ascension/acpi/acpi.h>
#include "hal/hal.h"
#include "lib/string.h"
#include "mm/pmm/pmm_internal.h"
#include "smp/smp.h"

static struct cpu_info bsp;

struct cpu_info *cpu_get_bsp(void) {
    return &bsp;
}

struct cpu_info *cpu_get_current_slow(void) {
    struct cpu_info *cpu;
    asm volatile("mrs %0, tpidr_el1" : "=r"(cpu));
    return cpu ? cpu : &bsp;
}

void arm_set_cpu(struct cpu_info *cpu) {
    asm volatile("msr tpidr_el1, %0\nisb" :: "r"(cpu) : "memory");
}

void hal_cpu_relax(void) {
    asm volatile("yield" ::: "memory");
}

void hal_cpu_halt(void) {
    asm volatile("wfe" ::: "memory");
}

uint64_t hal_cpu_cycle_count(void) {
    uint64_t value;
    asm volatile("mrs %0, cntvct_el0" : "=r"(value));
    return value;
}

void hal_irq_enable(void) {
    asm volatile("msr daifclr, #2" ::: "memory");
}

void hal_irq_disable(void) {
    asm volatile("msr daifset, #2" ::: "memory");
}

hal_irq_state_t hal_irq_save(void) {
    hal_irq_state_t state;
    asm volatile("mrs %0, daif\nmsr daifset, #2" : "=r"(state) :: "memory");
    return state;
}

void hal_irq_restore(hal_irq_state_t state) {
    asm volatile("msr daif, %0" :: "r"(state) : "memory");
}

// The single-CPU DTB boot has no IPIs or VFS RCU participants yet.
void tlb_shootdown_poll(void) {}
void vfs_rcu_poll(void) {}

// Use the shared buddy allocator directly until per-CPU caches are wired up.
void *pmm_pcp_alloc_page(void) { return NULL; }
void *pmm_pcp_steal_page(void) { return NULL; }
bool pmm_pcp_free_page(void *ptr) { (void)ptr; return false; }
size_t pmm_pcp_total_cached(void) { return 0; }
size_t pmm_zero_pool_total_cached(void) { return 0; }

// The DTB boot has no ACPI tables; mm/numa.c falls back to one node.
void *acpi_find_table(const char *signature) {
    (void)signature;
    return NULL;
}

void *memset(void *dest, int value, size_t size) {
    unsigned char *bytes = dest;
    for (size_t i = 0; i < size; ++i)
        bytes[i] = (unsigned char)value;
    return dest;
}

void *memcpy(void *dest, const void *src, size_t size) {
    unsigned char *out = dest;
    const unsigned char *in = src;
    for (size_t i = 0; i < size; ++i)
        out[i] = in[i];
    return dest;
}

int strncmp(const char *a, const char *b, size_t size) {
    for (size_t i = 0; i < size; ++i) {
        unsigned char left = a[i], right = b[i];
        if (left != right || !left)
            return left - right;
    }
    return 0;
}

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return (unsigned char)*a - (unsigned char)*b;
}
