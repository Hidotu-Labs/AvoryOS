/* Eager save of live owners: an off-CPU task's buffer is always authoritative,
 * including on migration. Threads that keep using the FPU are restored at the
 * switch, the others on their first use (#NM).
 *
 * A departing thread's registers stay in place behind CR0.TS where that is
 * safe, and are reused if it is the next one to need them here. CPUs that can
 * read them speculatively past CR0.TS (LazyFP, CVE-2018-3665) scrub them
 * before another user task runs; idle and kernel threads never need that. */
#include <ascension/cpu/fpu.h>
#include <ascension/cpu/features.h>
#include <ascension/sched/sched.h>
#include "../smp/smp.h"
#include "../hal/hal.h"
#include "../lib/string.h"
#include "../console/klog.h"

/* Deterministic architectural defaults; do not snapshot the creator's XMM
 * registers or execute FNINIT while creating a task. XSTATE_BV selects the
 * legacy defaults below; absent extended components restore to init state. */
static const uint8_t initial_fpu_state[4096] __attribute__((aligned(64))) = {
    [0] = 0x7f, [1] = 0x03,             /* x87 control word */
    [24] = 0x80, [25] = 0x1f,          /* MXCSR */
    [28] = 0xff, [29] = 0xff,          /* MXCSR_MASK */
    [512] = 3,                        /* XSTATE_BV: x87 + SSE */
};

static inline void cr0_clear_ts(void) {
    __asm__ volatile("clts" ::: "memory");
}

static inline void cr0_set_ts(void) {
    uint64_t cr0;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %0, %%cr0" :: "r"(cr0 | 8) : "memory");
}

static void save_state(void *area) {
    uint64_t mask = __atomic_load_n(&cpu_xsave_mask, __ATOMIC_ACQUIRE) & ~(1ULL << 9);
    if (cpu_has_xsaveopt_fast()) {
        __asm__ volatile("xsaveopt64 (%0)" :: "r"(area), "a"((uint32_t)mask),
                         "d"((uint32_t)(mask >> 32)) : "memory");
    } else if (cpu_has_xsave_flag) {
        __asm__ volatile("xsave64 (%0)" :: "r"(area), "a"((uint32_t)mask),
                         "d"((uint32_t)(mask >> 32)) : "memory");
    } else {
        __asm__ volatile("fxsave64 (%0)" :: "r"(area) : "memory");
    }
}

static void restore_state(const void *area) {
    if (cpu_has_xsave_flag) {
        uint64_t mask = __atomic_load_n(&cpu_xsave_mask, __ATOMIC_ACQUIRE) & ~(1ULL << 9);
        __asm__ volatile("xrstor64 (%0)" :: "r"(area), "a"((uint32_t)mask),
                         "d"((uint32_t)(mask >> 32)) : "memory");
    } else {
        __asm__ volatile("fxrstor64 (%0)" :: "r"(area) : "memory");
    }
}

static bool fpu_lazyfp_safe; /* set once at boot, before user space */

static inline uint16_t fpu_cpu_tag(const struct cpu_info *cpu) {
    return (uint16_t)(cpu->cpu_id + 1);
}

/* Caller has cleared CR0.TS and masked IRQs. The registers are still @t's if
 * nobody loaded others here since, nor @t's elsewhere or into memory. */
static void fpu_load(struct cpu_info *cpu, struct thread *t) {
    if (cpu->fpu_loaded != t || t->fpu_cpu != fpu_cpu_tag(cpu)) {
        restore_state(t->fpu_state);
        cpu->fpu_loaded = t;
        t->fpu_cpu = fpu_cpu_tag(cpu);
    }
    cpu->fpu_owner = t;
}

void fpu_state_modified(struct thread *t) {
    t->fpu_cpu = 0;
}

void fpu_init_thread(struct thread *t) {
    t->fpu_cpu = 0;
    memcpy(t->fpu_state, initial_fpu_state, cpu_fpu_area_size);
}

bool fpu_validate_legacy(const uint8_t fx[512], const uint8_t *cur_fpu_state) {
    uint32_t mxcsr = 0, mxcsr_mask = 0;
    memcpy(&mxcsr, fx + 24, sizeof(mxcsr));
    if (cur_fpu_state)
        memcpy(&mxcsr_mask, cur_fpu_state + 28, sizeof(mxcsr_mask));
    if (!mxcsr_mask)
        mxcsr_mask = 0x0000ffbfU;
    return (mxcsr & ~mxcsr_mask) == 0;
}

void fpu_sanitize_xstate(uint8_t *state, size_t state_size,
                         const uint8_t *cur_fpu_state) {
    if (!state || state_size < 32)
        return;
    uint32_t mxcsr = 0, mxcsr_mask = 0;
    memcpy(&mxcsr, state + 24, sizeof(mxcsr));
    if (cur_fpu_state)
        memcpy(&mxcsr_mask, cur_fpu_state + 28, sizeof(mxcsr_mask));
    if (!mxcsr_mask)
        mxcsr_mask = 0x0000ffbfU;
    mxcsr &= mxcsr_mask;
    memcpy(state + 24, &mxcsr, sizeof(mxcsr));

    if (cpu_has_xsave_flag && state_size >= 576) {
        uint64_t allowed = __atomic_load_n(&cpu_xsave_mask, __ATOMIC_ACQUIRE) & ~(1ULL << 9);
        uint64_t xstate_bv = 0;
        memcpy(&xstate_bv, state + 512, sizeof(xstate_bv));
        xstate_bv &= allowed;
        memcpy(state + 512, &xstate_bv, sizeof(xstate_bv));
        memset(state + 520, 0, 56); /* Clear xcomp_bv and reserved XSAVE header bytes */
    }
}

/* Called locally after GS and IDT exist, before this CPU dispatches tasks. */
void fpu_init_cpu(void) {
    hal_irq_state_t flags = hal_irq_save();
    cr0_clear_ts();
    restore_state(initial_fpu_state);
    cpu_get_current()->fpu_owner = NULL;
    cpu_get_current()->fpu_loaded = NULL;
    cr0_set_ts();
    hal_irq_restore(flags);
}

/* IRQs are disabled. Saves the owner and leaves no thread's registers behind,
 * for the suspend paths. */
void fpu_on_context_switch(void) {
    struct cpu_info *cpu = cpu_get_current();
    if (!cpu->fpu_owner && !cpu->fpu_loaded)
        return; /* TS is set and the hardware is clean */
    cr0_clear_ts();
    if (cpu->fpu_owner)
        save_state(cpu->fpu_owner->fpu_state);
    restore_state(initial_fpu_state);
    cpu->fpu_owner = NULL;
    cpu->fpu_loaded = NULL;
    cr0_set_ts();
}

/* Slices in a row that must use the FPU before it is loaded at the switch,
 * and how many switches that is trusted for before one lazy slice checks it. */
#define FPU_EAGER_STREAK 2u
#define FPU_EAGER_SLICES 64u

/* The #NM trap, CLTS and restore cost about 500 ns, right when a woken thread
 * starts to run, so a thread that uses the FPU in every slice gets its
 * registers here. Integer-only slices are cheaper lazily (two tasks passing
 * bytes through a pipe), so a lazy slice without a trap resets the streak.
 * IRQs are disabled, current_thread still names the departing thread. */
void fpu_switch_to(struct thread *next) {
    struct cpu_info *cpu = cpu_get_current();
    struct thread *prev = cpu->current_thread;
    struct thread *owner = cpu->fpu_owner;
    bool user = !next->is_idle && !next->is_kthread;
    if (prev && owner != prev)
        prev->fpu_streak = 0;
    if (owner)
        save_state(owner->fpu_state); /* an owner has TS clear */

    if (user && next->fpu_streak >= FPU_EAGER_STREAK) {
        if (!owner)
            cr0_clear_ts();
        fpu_load(cpu, next);
        if (++next->fpu_streak >= FPU_EAGER_STREAK + FPU_EAGER_SLICES)
            next->fpu_streak = FPU_EAGER_STREAK - 1; /* one trap re-arms it */
        return;
    }

    cpu->fpu_owner = NULL;
    if (user && !fpu_lazyfp_safe && cpu->fpu_loaded &&
        cpu->fpu_loaded != next) {
        if (!owner)
            cr0_clear_ts();
        restore_state(initial_fpu_state);
        cpu->fpu_loaded = NULL;
        cr0_set_ts();
    } else if (owner) {
        cr0_set_ts();
    }
}

void fpu_ensure_loaded(const struct thread *t) {
    hal_irq_state_t flags = hal_irq_save();
    struct cpu_info *cpu = cpu_get_current();
    cr0_clear_ts();
    if (cpu && t && cpu->fpu_owner != t)
        fpu_load(cpu, (struct thread *)t);
    hal_irq_restore(flags);
}

void fpu_nm_handler(struct registers *regs) {
    (void)regs;
    struct thread *t = sched_get_current();
    if (t && t->fpu_streak < FPU_EAGER_STREAK)
        t->fpu_streak++;
    fpu_ensure_loaded(t);
}

/* Snapshot a running parent's state without making an integer-only parent
 * an FPU owner. Child is not runnable yet. */
void fpu_copy_thread(struct thread *child, const struct thread *parent) {
    hal_irq_state_t flags = hal_irq_save();
    struct cpu_info *cpu = cpu_get_current();
    if (cpu->fpu_owner == parent) {
        cr0_clear_ts();
        save_state(cpu->fpu_owner->fpu_state);
    }
    memcpy(child->fpu_state, parent->fpu_state, cpu_fpu_area_size);
    child->fpu_cpu = 0;
    hal_irq_restore(flags);
}

void fpu_reset_current(void) {
    hal_irq_state_t flags = hal_irq_save();
    struct cpu_info *cpu = cpu_get_current();
    if (cpu->fpu_owner) {
        cr0_clear_ts();
        restore_state(initial_fpu_state);
        cpu->fpu_owner = NULL;
        cpu->fpu_loaded = NULL;
    }
    fpu_init_thread(cpu->current_thread);
    cr0_set_ts();
    hal_irq_restore(flags);
}

void fpu_forget_thread(struct thread *t) {
    /* Reaping requires the task to be off-CPU. The switch-out has already
     * dropped ownership; no remote CPU's live registers may be touched here. */
    (void)t;
}

void fpu_init(void) {
    cr0_clear_ts(); /* Early boot has no GS/current thread yet. */
    uint32_t a = 0, b, c = 0, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    /* AMD and Hygon check CR0.TS before forwarding register contents. */
    fpu_lazyfp_safe = b == 0x68747541u /* "Auth" */ || b == 0x6f677948u /* "Hygo" */;
    register_interrupt_handler(7, fpu_nm_handler);
    klog_debug_puts("[FPU] Adaptive restore initialized\n");
}
