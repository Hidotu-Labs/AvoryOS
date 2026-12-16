#include "early.h"

#include <limine.h>
#include <stddef.h>
#include "hal/hal.h"
#include <ascension/mm/pmm.h>
#include "smp/smp.h"

#define SMP_CPUS 4
#define SMP_SGI 1
#define GICR_STRIDE 0x20000
#define GICR_SGI_PAGE 0x10000
#define SMP_PROBE_VA 0x21000000UL
#define SMP_STACK_BYTES (8 * ARM_PAGE_SIZE)

struct secondary {
    uintptr_t stack_top;
    struct cpu_info cpu;
    uintptr_t redistributor;
    unsigned affinity;
    uint32_t timer_irq;
    unsigned online;
    unsigned pending;
    unsigned completed;
    uint64_t observed;
    bool mapping_ok;
};

_Static_assert(offsetof(struct limine_mp_info, extra_argument) == 32, "AP entry argument");
_Static_assert(offsetof(struct secondary, stack_top) == 0, "AP entry stack");

static _Alignas(16) uint8_t stacks[SMP_CPUS - 1][SMP_STACK_BYTES];
static struct secondary secondaries[SMP_CPUS - 1];
static unsigned online_count;
static unsigned generation;

extern void arm_secondary_entry(struct limine_mp_info *info);

static volatile uint32_t *mmio(uintptr_t address) {
    return (volatile uint32_t *)address;
}

static bool before_deadline(uint64_t start, uint64_t timeout) {
    return hal_cpu_cycle_count() - start < timeout;
}

static uint64_t frequency(void) {
    uint64_t value;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(value));
    return value;
}

static bool map_private_page(unsigned cpu_id, unsigned round) {
    uintptr_t va = SMP_PROBE_VA + (cpu_id + 1) * ARM_PAGE_SIZE;
    uintptr_t frame = (uintptr_t)pmm_alloc_page();
    if (!frame)
        return false;
    if (!arm_map_page(va, frame, ARM_PAGE_WRITE)) {
        pmm_free_page((void *)frame);
        return false;
    }
    volatile uint64_t *slot = (volatile uint64_t *)va;
    uint64_t value = ((uint64_t)round << 32) | cpu_id;
    *slot = value;
    bool matched = *slot == value;
    if (!arm_unmap_page(va))
        return false;
    pmm_free_page((void *)frame);
    return matched;
}

void arm_secondary_main(struct limine_mp_info *info) {
    struct secondary *ap = (struct secondary *)info->extra_argument;
    arm_set_cpu(&ap->cpu);
    arm_vm_secondary_init();
    arm_vectors_init();
    asm volatile("msr cntv_ctl_el0, xzr" ::: "memory");
    if (arm_gic_cpu_init(ap->redistributor, ap->timer_irq,
                         (1U << SMP_SGI) | (1U << ARM_RESCHEDULE_SGI))) {
        __atomic_store_n(&ap->online, 1, __ATOMIC_RELEASE);
        hal_irq_enable();
    }
    unsigned handled = 0;
    for (;;) {
        arm_kthread_idle();
        unsigned work = __atomic_load_n(&ap->pending, __ATOMIC_ACQUIRE);
        if (work != handled) {
            ap->observed = *(volatile uint64_t *)SMP_PROBE_VA;
            ap->mapping_ok = map_private_page(ap->cpu.cpu_id, work);
            handled = work;
            __atomic_store_n(&ap->completed, work, __ATOMIC_RELEASE);
        }
        asm volatile("wfe");
    }
}

unsigned arm_smp_cpu_count(void) {
    return online_count + 1;
}

struct cpu_info *arm_smp_cpu(unsigned id) {
    if (!id)
        return cpu_get_bsp();
    if (id > online_count)
        return NULL;
    struct secondary *ap = &secondaries[id - 1];
    return __atomic_load_n(&ap->online, __ATOMIC_ACQUIRE) ? &ap->cpu : NULL;
}

void arm_smp_kick(unsigned cpu_id) {
    if (cpu_id > online_count)
        return;
    unsigned affinity = cpu_id ? secondaries[cpu_id - 1].affinity : 0;
    uint64_t sgi = ((uint64_t)ARM_RESCHEDULE_SGI << 24) | (1UL << affinity);
    asm volatile("dsb ishst\nmsr icc_sgi1r_el1, %0\nisb" :: "r"(sgi) : "memory");
}

bool arm_smp_irq(uint64_t irq) {
    if (irq == ARM_RESCHEDULE_SGI) {
        arm_timer_start();
        return true;
    }
    struct cpu_info *cpu = cpu_get_current();
    if (irq != SMP_SGI || !cpu->cpu_id || cpu->cpu_id >= SMP_CPUS)
        return false;
    struct secondary *ap = &secondaries[cpu->cpu_id - 1];
    unsigned work = __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
    __atomic_store_n(&ap->pending, work, __ATOMIC_RELEASE);
    asm volatile("sev" ::: "memory");
    return true;
}

static bool exercise_mapping(uint64_t *pages, unsigned count) {
    for (unsigned round = 1; round <= 16; ++round) {
        if (round > 1 && !arm_unmap_page(SMP_PROBE_VA))
            return false;
        if (!arm_map_page(SMP_PROBE_VA, pages[round & 1], ARM_PAGE_WRITE))
            return false;
        __atomic_store_n(&generation, round, __ATOMIC_RELEASE);
        // GICv3 IRM sends the Group 1 SGI to all other CPUs.
        uint64_t sgi = (1UL << 40) | ((uint64_t)SMP_SGI << 24);
        asm volatile("dsb ishst\nmsr icc_sgi1r_el1, %0\nisb"
                     :: "r"(sgi) : "memory");
        if (!map_private_page(0, round))
            return false;
        uint64_t start = hal_cpu_cycle_count(), limit = frequency();
        for (unsigned i = 0; i < count; ++i) {
            struct secondary *ap = &secondaries[i];
            while (__atomic_load_n(&ap->completed, __ATOMIC_ACQUIRE) != round) {
                if (!before_deadline(start, limit))
                    return false;
                hal_cpu_relax();
            }
            if (!ap->mapping_ok || ap->observed != (round & 1))
                return false;
        }
    }
    return arm_unmap_page(SMP_PROBE_VA);
}

static unsigned scheduled[SMP_CPUS - 1][2];

static void scheduled_worker(void *argument) {
    uintptr_t target = (uintptr_t)argument;
    unsigned cpu = (target / 2) + 1, index = target % 2;
    if (cpu_get_current()->cpu_id != cpu)
        return;
    __atomic_store_n(&scheduled[cpu - 1][index], 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&scheduled[cpu - 1][index ^ 1], __ATOMIC_ACQUIRE))
        hal_cpu_relax();
}

static bool exercise_scheduler(void) {
    struct arm_kthread *tasks[SMP_CPUS - 1][2];
    size_t free_before = pmm_get_free_pages();
    for (unsigned i = 0; i < online_count; ++i) {
        for (unsigned j = 0; j < 2; ++j) {
            tasks[i][j] = arm_kthread_create_on(&secondaries[i].cpu, scheduled_worker,
                                                (void *)(uintptr_t)(2 * i + j));
            if (!tasks[i][j])
                return false;
        }
    }

    uint64_t start = hal_cpu_cycle_count(), limit = frequency();
    for (unsigned i = 0; i < online_count; ++i) {
        for (unsigned j = 0; j < 2; ++j) {
            while (!arm_kthread_done(tasks[i][j])) {
                if (!before_deadline(start, limit))
                    return false;
                hal_cpu_relax();
            }
            arm_kthread_reap(tasks[i][j]);
            if (!scheduled[i][j])
                return false;
        }
    }
    return pmm_get_free_pages() == free_before;
}

static unsigned balanced_mask;
static unsigned balanced_cpu[4];

static void balanced_worker(void *arg) {
    unsigned cpu = cpu_get_current()->cpu_id;
    balanced_cpu[(uintptr_t)arg] = cpu;
    __atomic_fetch_or(&balanced_mask, 1U << cpu, __ATOMIC_ACQ_REL);
    // Every worker must be placed on a different CPU to clear the barrier.
    while (__atomic_load_n(&balanced_mask, __ATOMIC_ACQUIRE) != (1U << SMP_CPUS) - 1)
        hal_cpu_relax();
}

static bool exercise_balancing(void) {
    struct arm_kthread *tasks[SMP_CPUS];
    size_t free_before = pmm_get_free_pages();
    for (unsigned i = 0; i < SMP_CPUS; ++i) {
        tasks[i] = arm_kthread_create_balanced(balanced_worker, (void *)(uintptr_t)i);
        if (!tasks[i])
            return false;
    }
    uint64_t start = hal_cpu_cycle_count(), limit = frequency();
    hal_irq_state_t state = hal_irq_save();
    arm_timer_start();
    hal_irq_enable();
    for (unsigned i = 0; i < SMP_CPUS; ++i) {
        while (!arm_kthread_done(tasks[i])) {
            arm_kthread_idle();
            if (!before_deadline(start, limit)) {
                hal_irq_restore(state);
                return false;
            }
            hal_cpu_relax();
        }
        arm_kthread_reap(tasks[i]);
    }
    hal_irq_restore(state);
    unsigned mask = 0;
    for (unsigned i = 0; i < SMP_CPUS; ++i)
        mask |= 1U << balanced_cpu[i];
    return mask == (1U << SMP_CPUS) - 1 && pmm_get_free_pages() == free_before;
}

static unsigned steal_cpu[2];

static void steal_worker(void *arg) {
    unsigned cpu = cpu_get_current()->cpu_id;
    __atomic_store_n(&steal_cpu[(uintptr_t)arg], cpu + 1, __ATOMIC_RELEASE);
}

static bool exercise_stealing(void) {
    size_t free_before = pmm_get_free_pages();
    struct arm_kthread *a = arm_kthread_create_hint(cpu_get_bsp(), steal_worker, (void *)0);
    struct arm_kthread *b = arm_kthread_create_hint(cpu_get_bsp(), steal_worker, (void *)1);
    if (!a || !b)
        return false;
    uint64_t start = hal_cpu_cycle_count(), limit = frequency();
    // The BSP timer stays stopped until an idle AP takes a queued task.
    while (__atomic_load_n(&steal_cpu[0], __ATOMIC_ACQUIRE) <= 1 &&
           __atomic_load_n(&steal_cpu[1], __ATOMIC_ACQUIRE) <= 1) {
        if (!before_deadline(start, limit))
            return false;
        hal_cpu_relax();
    }

    hal_irq_state_t state = hal_irq_save();
    arm_timer_start();
    hal_irq_enable();
    while (!arm_kthread_done(a) || !arm_kthread_done(b)) {
        arm_kthread_idle();
        if (!before_deadline(start, limit)) {
            hal_irq_restore(state);
            return false;
        }
        hal_cpu_relax();
    }
    hal_irq_restore(state);
    arm_kthread_reap(a);
    arm_kthread_reap(b);
    return pmm_get_free_pages() == free_before;
}

bool arm_smp_probe(const struct limine_mp_response *mp, const struct arm_platform *platform) {
    if (!mp || (mp->cpu_count != 1 && mp->cpu_count != SMP_CPUS))
        return false;
    if (mp->cpu_count == 1)
        return true;

    for (uint64_t i = 0; i < mp->cpu_count; ++i) {
        struct limine_mp_info *info = mp->cpus[i];
        if (info->mpidr == mp->bsp_mpidr)
            continue;
        // The pinned virt profile uses one cluster and contiguous Aff0 IDs.
        if (!info->mpidr || info->mpidr >= SMP_CPUS || online_count >= SMP_CPUS - 1)
            return false;
        struct secondary *ap = &secondaries[online_count++];
        ap->cpu.cpu_id = online_count;
        ap->stack_top = (uintptr_t)(stacks[online_count - 1] + SMP_STACK_BYTES);
        ap->timer_irq = platform->timer_irq;
        ap->affinity = info->mpidr;
        ap->redistributor = platform->gicr + info->mpidr * GICR_STRIDE;
        uintptr_t sgi = ap->redistributor + GICR_SGI_PAGE;
        if (!arm_map_page(ap->redistributor, ap->redistributor, ARM_PAGE_DEVICE | ARM_PAGE_WRITE) ||
            !arm_map_page(sgi, sgi, ARM_PAGE_DEVICE | ARM_PAGE_WRITE) ||
            *mmio(ap->redistributor + 0x0c) != info->mpidr)
            return false;
        info->extra_argument = (uintptr_t)ap;
        __atomic_store_n(&info->goto_address, arm_secondary_entry, __ATOMIC_RELEASE);
    }
    if (online_count != SMP_CPUS - 1)
        return false;
    uint64_t start = hal_cpu_cycle_count(), limit = frequency();
    for (unsigned i = 0; i < online_count; ++i) {
        while (!__atomic_load_n(&secondaries[i].online, __ATOMIC_ACQUIRE)) {
            if (!before_deadline(start, limit))
                return false;
            hal_cpu_relax();
        }
    }
    arm_log("AArch64 secondary CPUs online: PASS\n");

    // Instantiate the shared L3 table before measuring frame lifetimes.
    if (!map_private_page(0, 0))
        return false;
    size_t free_before = pmm_get_free_pages();
    uint64_t frames[2] = { (uintptr_t)pmm_alloc_page(), (uintptr_t)pmm_alloc_page() };
    if (!frames[0] || !frames[1])
        return false;
    for (unsigned i = 0; i < 2; ++i)
        *(uint64_t *)(frames[i] + pmm_get_hhdm_offset()) = i;
    if (!exercise_mapping(frames, online_count))
        return false;
    for (unsigned i = 0; i < 2; ++i)
        pmm_free_page((void *)frames[i]);
    if (pmm_get_free_pages() != free_before)
        return false;
    arm_log("AArch64 concurrent PMM and mappings: PASS\n");
    arm_log("AArch64 cross-CPU SGI and TLB invalidation: PASS\n");
    if (!exercise_scheduler())
        return false;
    arm_log("AArch64 secondary CPU EEVDF scheduling: PASS\n");
    if (!exercise_balancing())
        return false;
    arm_log("AArch64 automatic kernel thread placement: PASS\n");
    if (!exercise_stealing())
        return false;
    arm_log("AArch64 idle CPU work stealing: PASS\n");
    return true;
}
