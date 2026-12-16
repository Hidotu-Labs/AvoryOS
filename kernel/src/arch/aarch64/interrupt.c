#include "early.h"

#include <stddef.h>

#include "hal/hal.h"
#include <ascension/mm/pmm.h>
#include "smp/smp.h"

_Static_assert(offsetof(struct frame, pc) == 248, "saved ELR offset");
_Static_assert(offsetof(struct frame, pstate) == 256, "saved SPSR offset");
_Static_assert(sizeof(struct frame) == 272, "exception assembly frame size");

extern char arm_vector_table[];
extern char arm_probe_store_pc[], arm_probe_load_pc[];
extern void arm_probe_store(uintptr_t va, uint64_t value);
extern uint64_t arm_probe_load(uintptr_t va);
extern void arm_probe_exec(uintptr_t va);

enum probe_fault {
    PROBE_NONE,
    PROBE_WRITE,
    PROBE_UNMAPPED,
    PROBE_EXECUTE,
};

static const uintptr_t probe_va = 0x20000000;
static volatile enum probe_fault expected_fault;
static volatile unsigned faults;

void arm_vectors_init(void) {
    asm volatile("msr vbar_el1, %0\nisb" :: "r"(arm_vector_table) : "memory");
}

static void log_fault(uint64_t esr, uint64_t far, uint64_t pc) {
    arm_log("EL1 exception ESR=");
    arm_hex(esr);
    arm_log(" FAR=");
    arm_hex(far);
    arm_log(" PC=");
    arm_hex(pc);
    arm_log("\n");
}

void arm_unexpected_exception(void) {
    uint64_t esr, far, pc;
    asm volatile("mrs %0, esr_el1\nmrs %1, far_el1\nmrs %2, elr_el1"
                 : "=r"(esr), "=r"(far), "=r"(pc));
    log_fault(esr, far, pc);
    arm_power_off();
}

struct frame *arm_handle_sync(struct frame *frame) {
    uint64_t esr, far;
    asm volatile("mrs %0, esr_el1\nmrs %1, far_el1" : "=r"(esr), "=r"(far));
    unsigned exception_class = esr >> 26;
    if ((frame->pstate & 15) == 0) {
        if (exception_class == 0x15)
            return arm_user_syscall(frame);
        if (exception_class == 0x20 || exception_class == 0x24) {
            arm_log("AArch64 EL0 access fault\n");
            return arm_user_fault(frame);
        }
    }
    unsigned status = esr & 0x3f;
    bool permission = expected_fault == PROBE_WRITE && status == 0xf &&
                      frame->pc == (uintptr_t)arm_probe_store_pc;
    bool translation = expected_fault == PROBE_UNMAPPED && status == 7 &&
                       frame->pc == (uintptr_t)arm_probe_load_pc;
    bool execute = expected_fault == PROBE_EXECUTE && status == 0xf &&
                   frame->pc == probe_va;
    log_fault(esr, far, frame->pc);
    if ((esr >> 26) == 0x21 && far == probe_va && execute) {
        ++faults;
        frame->pc = frame->x[30];
        return frame;
    }
    if ((esr >> 26) == 0x25 && far == probe_va && (permission || translation)) {
        ++faults;
        frame->pc += 4;
        return frame;
    }
    arm_power_off();
    for (;;) asm volatile("wfe");
}

bool arm_vm_probe(uint64_t page) {
    if (!arm_map_page(probe_va, page, ARM_PAGE_WRITE))
        return false;
    // AArch64 RET instruction. If execute-never regresses, the probe returns
    // without the expected instruction abort.
    arm_probe_store(probe_va, 0xd65f03c0);
    expected_fault = PROBE_EXECUTE;
    arm_probe_exec(probe_va);
    expected_fault = PROBE_NONE;
    if (faults != 1)
        return false;

    arm_probe_store(probe_va, 42);
    if (arm_probe_load(probe_va) != 42 || !arm_protect_page(probe_va, false))
        return false;
    expected_fault = PROBE_WRITE;
    arm_probe_store(probe_va, 99);
    expected_fault = PROBE_NONE;
    if (faults != 2 || arm_probe_load(probe_va) != 42 ||
        !arm_unmap_page(probe_va))
        return false;
    expected_fault = PROBE_UNMAPPED;
    arm_probe_load(probe_va);
    expected_fault = PROBE_NONE;
    return faults == 3;
}

#define GICD_CTLR 0x0000
#define GICD_ARE_NS (1U << 4)
#define GICD_GROUP1_ENABLE (1U << 1)
#define GICD_RWP (1U << 31)
#define GICR_WAKER 0x0014
#define GICR_PROCESSOR_SLEEP (1U << 1)
#define GICR_CHILDREN_ASLEEP (1U << 2)
#define GICR_SGI_BASE 0x10000
#define GICR_IGROUPR0 0x0080
#define GICR_ISENABLER0 0x0100
#define GICR_ICENABLER0 0x0180
#define GICR_ICPENDR0 0x0280
#define GICR_ICFGR1 0x0c04
#define GICR_CTLR_RWP (1U << 3)
#define GICR_IPRIORITYR 0x0400

static uint32_t timer_irq;
static uint64_t timer_interval;
static volatile unsigned ticks[MAX_CPUS];
static volatile uint64_t worker_progress[2];

static volatile uint32_t *reg32(uintptr_t address) {
    return (volatile uint32_t *)address;
}

static void timer_rearm(void) {
    asm volatile("msr cntv_tval_el0, %0\nisb" :: "r"(timer_interval) : "memory");
}

void arm_timer_start(void) {
    timer_rearm();
    asm volatile("msr cntv_ctl_el0, %0\nisb" :: "r"(1UL) : "memory");
}

struct frame *arm_handle_irq(struct frame *frame) {
    uint64_t irq;
    asm volatile("mrs %0, icc_iar1_el1" : "=r"(irq));
    if (irq >= 1020 && irq <= 1023)
        return frame;
    if (arm_smp_irq(irq)) {
        asm volatile("msr icc_eoir1_el1, %0\nisb" :: "r"(irq) : "memory");
        return frame;
    }
    if (irq != timer_irq) {
        arm_log("Unexpected GIC IRQ ");
        arm_hex(irq);
        arm_log("\n");
        arm_power_off();
        return frame;
    }

    unsigned id = cpu_get_current()->cpu_id;
    unsigned tick = ++ticks[id];
    struct frame *next = arm_schedule_tick(frame, (uint64_t)tick * 10000000);
    if (!cpu_get_current_thread())
        asm volatile("msr cntv_ctl_el0, xzr\nisb" ::: "memory");
    else
        timer_rearm();
    asm volatile("msr icc_eoir1_el1, %0\nisb" :: "r"(irq) : "memory");
    return next;
}

static void worker(void *argument) {
    unsigned index = (uintptr_t)argument;
    do {
        ++worker_progress[index];
    } while (!worker_progress[index ^ 1]);
}

static bool enable_gic(const struct arm_platform *platform) {
    uintptr_t distributor = platform->gicd;
    uintptr_t redistributor = platform->gicr;
    uintptr_t sgi = redistributor + GICR_SGI_BASE;
    if (!arm_map_page(distributor, distributor, ARM_PAGE_DEVICE | ARM_PAGE_WRITE) ||
        !arm_map_page(redistributor, redistributor, ARM_PAGE_DEVICE | ARM_PAGE_WRITE) ||
        !arm_map_page(sgi, sgi, ARM_PAGE_DEVICE | ARM_PAGE_WRITE))
        return false;

    volatile uint32_t *ctlr = reg32(distributor + GICD_CTLR);
    *ctlr |= GICD_ARE_NS | GICD_GROUP1_ENABLE;
    while (*ctlr & GICD_RWP)
        asm volatile("yield");

    return arm_gic_cpu_init(redistributor, platform->timer_irq, 1U << ARM_RESCHEDULE_SGI);
}

bool arm_gic_cpu_init(uintptr_t redistributor, uint32_t ppi, unsigned sgi_mask) {
    uintptr_t sgi = redistributor + GICR_SGI_BASE;
    volatile uint32_t *waker = reg32(redistributor + GICR_WAKER);
    *waker &= ~GICR_PROCESSOR_SLEEP;
    while (*waker & GICR_CHILDREN_ASLEEP)
        asm volatile("yield");

    uint32_t irq_bit = 1U << ppi;
    *reg32(sgi + GICR_ICENABLER0) = irq_bit;
    while (*reg32(redistributor) & GICR_CTLR_RWP)
        asm volatile("yield");
    *reg32(sgi + GICR_IGROUPR0) |= irq_bit | sgi_mask;
    *reg32(sgi + GICR_ICFGR1) &= ~(2U << (2 * (ppi - 16)));
    *reg32(sgi + GICR_ICPENDR0) = irq_bit;
    *(volatile uint8_t *)(sgi + GICR_IPRIORITYR + ppi) = 0x80;
    for (unsigned irq = 0; irq < 16; ++irq)
        if (sgi_mask & (1U << irq))
            *(volatile uint8_t *)(sgi + GICR_IPRIORITYR + irq) = 0x80;
    *reg32(sgi + GICR_ISENABLER0) = irq_bit | sgi_mask;

    uint64_t sre;
    asm volatile("mrs %0, icc_sre_el1" : "=r"(sre));
    asm volatile("msr icc_sre_el1, %0\nisb" :: "r"(sre | 1) : "memory");
    asm volatile("msr icc_ctlr_el1, xzr\n"
                 "msr icc_bpr1_el1, xzr\n"
                 "msr icc_pmr_el1, %0\n"
                 "msr icc_igrpen1_el1, %1\nisb"
                 :: "r"(0xffUL), "r"(1UL) : "memory");
    return true;
}

bool arm_timer_probe(const struct arm_platform *platform) {
    timer_irq = platform->timer_irq;
    if (!enable_gic(platform))
        return false;

    size_t free_before = pmm_get_free_pages();
    struct arm_kthread *first = arm_kthread_create(worker, (void *)0);
    struct arm_kthread *second = arm_kthread_create(worker, (void *)1);
    if (!first || !second) {
        arm_kthread_reap(first);
        arm_kthread_reap(second);
        return false;
    }

    asm volatile("mrs %0, cntfrq_el0" : "=r"(timer_interval));
    timer_interval /= 100;
    if (!timer_interval) {
        arm_kthread_reap(first);
        arm_kthread_reap(second);
        return false;
    }
    hal_irq_state_t state = hal_irq_save();
    arm_timer_start();
    hal_irq_enable();
    while (!arm_kthread_done(first) || !arm_kthread_done(second)) {
        arm_kthread_idle();
        asm volatile("yield");
    }
    hal_irq_restore(state);
    arm_kthread_reap(first);
    arm_kthread_reap(second);

    arm_log("Timer IRQ ticks=");
    arm_hex(ticks[0]);
    arm_log(" worker0=");
    arm_hex(worker_progress[0]);
    arm_log(" worker1=");
    arm_hex(worker_progress[1]);
    arm_log("\n");
    return ticks[0] >= 3 && worker_progress[0] && worker_progress[1] &&
           pmm_get_free_pages() == free_before;
}
