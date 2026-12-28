#include "tlb_shootdown_internal.h"

/* -------------------------------------------------------------------------
 * do_shootdown — core implementation
 *
 * 1. Determine which remote CPUs need the shootdown (CR3 filter).
 * 2. Write the address into each target's per-CPU slot.
 * 3. Flush locally (overlap with the IPI round-trip).
 * 4. Send IPIs to all targets in one burst.
 * 5. Spin until all targets ack (they should all be finishing concurrently).
 * ------------------------------------------------------------------------- */
/* PCID currently loaded on this CPU, or PCID_KERNEL when PCID is unused. */
static uint16_t local_pcid(void) {
    if (!cpu_has_pcid())
        return PCID_KERNEL;
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    return (uint16_t)(cr3 & CR3_PCID_MASK);
}

/* This CPU's loaded pml4 physical address. */
static uint64_t local_pml4(void) {
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    return cr3 & CR3_ADDR_MASK;
}

void tlb_shootdown_page(uint64_t addr) {
    /*
     * Assumes the affected address space is the one loaded on this CPU, which
     * is true for the fault path and for every syscall touching its own mm.
     * Anything manipulating another address space must use
     * tlb_shootdown_page_for(), or remote CPUs will be told to flush the wrong
     * PCID.
     */
    do_shootdown(addr, local_pcid(), local_pml4(),
                 (uint64_t)__builtin_return_address(0));
}

bool tlb_flush_page_if_local(uint64_t addr) {
    /* Same test, and same order of PTE store and test, as the lockless part
     * of do_shootdown(). CPUs that ran the address space before get their
     * cached PCID retired by it, so they start with a flush. */
    if (hal_irq_enabled() || addr == 0 || addr > USER_SPACE_LIMIT)
        return false;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    struct cpu_info *self = cpu_get_current();
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    uint16_t pcid = cpu_has_pcid() ? (uint16_t)(cr3 & CR3_PCID_MASK)
                                   : PCID_KERNEL;
    uint64_t pml4 = cr3 & CR3_ADDR_MASK;
    uint32_t cpu_count = cpu_get_count();
    for (uint32_t i = 0; i < cpu_count && i < MAX_CPUS; i++)
        if (cpu_needs_shootdown(cpu_get_info(i), self, addr, pcid, pml4))
            return false;
    /* INVLPG covers the loaded PCID and is cheaper than INVPCID. */
    __asm__ volatile("invlpg (%0)" ::"r"(addr) : "memory");
    return true;
}

void tlb_shootdown_page_for(uint64_t addr, uint64_t pml4) {
    /* When the address space is not the one loaded here the caller is tearing
     * down an address space that is not loaded on this CPU, and we genuinely
     * do not know which PCID owns the stale entries: pcid_for_pml4() returns
     * PCID_KERNEL and every target behaves conservatively. */
    do_shootdown(addr, pcid_for_pml4(pml4), pml4 & CR3_ADDR_MASK,
                 (uint64_t)__builtin_return_address(0));
}

void tlb_shootdown_page_for_pcid(uint64_t addr, uint64_t pml4,
                                 uint16_t pcid) {
    if (!cpu_has_pcid() || pcid == PCID_KERNEL || pcid > PCID_MAX ||
        addr > USER_SPACE_LIMIT) {
        tlb_shootdown_page_for(addr, pml4);
        return;
    }
    do_shootdown(addr, pcid, pml4 & CR3_ADDR_MASK,
                 (uint64_t)__builtin_return_address(0));
}

void tlb_shootdown_context_for(uint64_t pml4) {
    do_shootdown(TLB_SHOOTDOWN_CONTEXT, pcid_for_pml4(pml4),
                 pml4 & CR3_ADDR_MASK,
                 (uint64_t)__builtin_return_address(0));
}

void tlb_shootdown_context_for_pcid(uint64_t pml4, uint16_t pcid) {
    if (!cpu_has_pcid() || pcid == PCID_KERNEL || pcid > PCID_MAX) {
        tlb_shootdown_context_for(pml4);
        return;
    }
    do_shootdown(TLB_SHOOTDOWN_CONTEXT, pcid, pml4 & CR3_ADDR_MASK,
                 (uint64_t)__builtin_return_address(0));
}

void tlb_shootdown_all(void) {
    do_shootdown(TLB_SHOOTDOWN_ALL, PCID_KERNEL, 0,
                 (uint64_t)__builtin_return_address(0));
}

/* ── `tlb_bench=1`: single-page shootdown cost ───────────────────────────────
 *
 * The dominant cost of a page invalidation is the remote part: every online
 * CPU is interrupted and must acknowledge, whether or not it ever ran the
 * address space being modified.  This measures the two shapes on the real
 * hardware path, against a scratch address space:
 *
 *  - "foreign-mm": the space is not loaded anywhere else (a single-threaded
 *    process, or a teardown on another CPU).  There is nothing for remote
 *    CPUs to invalidate;
 *  - "active-mm": the space is the one loaded on the idle CPUs (the kernel
 *    pml4), so they really do hold user-range entries and must be told.
 *
 * Each case reports cycles/op and what the /proc/tlb_stats accounting saw:
 * IPIs per op and acknowledgements per op.  Gated on the kernel command line
 * like fb_bench/serial_bench; runs once after the APs are online and frees
 * the scratch address space when it is done.
 */
#define TLB_BENCH_ITERS 4000
#define TLB_BENCH_PASSES 3

static void print_speedup(uint64_t base, uint64_t opt) {
    if (!opt) return;
    uint64_t scaled = (base * 10 + opt / 2) / opt;
    kprintf("%s", (" ("));
    kprintf("%llu", (unsigned long long)(scaled / 10));
    kprintf("%s", ("."));
    kprintf("%llu", (unsigned long long)(scaled % 10));
    kprintf("%s", ("X)"));
}

static uint64_t tlb_bench_case(const char *name, uint64_t addr, uint64_t pml4,
                               uint32_t iters) {
    uint64_t best = 0;
    tlb_shootdown_reset_stats();

    for (uint32_t pass = 0; pass < TLB_BENCH_PASSES; pass++) {
        uint64_t t0 = rdtsc_fence();
        for (uint32_t i = 0; i < iters; i++)
            tlb_shootdown_page_for(addr, pml4);
        uint64_t cycles = rdtsc_fence() - t0;
        if (best == 0 || cycles < best)
            best = cycles;
    }

    tlb_shootdown_stats_t st;
    tlb_shootdown_get_stats(&st);

    uint64_t total = (uint64_t)iters * TLB_BENCH_PASSES;
    uint64_t ns = tsc_cycles_to_ns(best);
    uint64_t cycles_per_op = best / iters;
    kprintf("%s", ("[TLB-BENCH] "));
    kprintf("%s", (name));
    kprintf("%s", (": "));
    kprintf("%llu", (unsigned long long)(cycles_per_op));
    kprintf("%s", (" cycles/op"));
    if (ns) {
        kprintf("%s", (", "));
        kprintf("%llu", (unsigned long long)(ns / iters));
        kprintf("%s", (" ns/op"));
    }
    kprintf("%s", (", IPIs/op x100="));
    kprintf("%llu", (unsigned long long)(st.ipis_sent * 100 / total));
    kprintf("%s", (", remote-acks/op x100="));
    kprintf("%llu", (unsigned long long)(st.shootdowns * 100 / total));
    kprintf("%s", ("\n"));
    return cycles_per_op;
}

void tlb_bench_maybe_run(void) {
    extern const char *kernel_boot_cmdline;
    if (!kernel_boot_cmdline || !strstr(kernel_boot_cmdline, "tlb_bench"))
        return;
    if (cpu_get_count() < 2) {
        kprintf("%s", ("[TLB-BENCH] skipped: needs at least 2 CPUs\n"));
        return;
    }

    uint64_t *scratch = vmm_create_pml4();
    void *frame = pmm_alloc();
    const uint64_t user_va = 0x400000;
    bool mapped = scratch && frame &&
                  vmm_map_page(scratch, user_va, (uint64_t)frame,
                               PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_RW);
    if (!mapped) {
        kprintf("%s", ("[TLB-BENCH] skipped: no scratch address space\n"));
        if (frame && scratch)
            pmm_free_page(frame);
        if (scratch)
            vmm_free_user_pages((uint64_t)scratch);
        return;
    }

    kprintf("%s", ("\n[TLB-BENCH] shootdown benchmark, "));
    kprintf("%llu", (unsigned long long)(cpu_get_count()));
    kprintf("%s", (" CPUs, best of "));
    kprintf("%llu", (unsigned long long)(TLB_BENCH_PASSES));
    kprintf("%s", (" x "));
    kprintf("%llu", (unsigned long long)(TLB_BENCH_ITERS));
    kprintf("%s", (" iterations\n"));

    uint64_t active;
    __asm__ volatile("mov %%cr3, %0" : "=r"(active));
    uint64_t baseline_cycles = tlb_bench_case("active-mm (baseline) ", user_va, active & CR3_ADDR_MASK,
                                               TLB_BENCH_ITERS);

    uint64_t foreign_cycles = tlb_bench_case("foreign-mm (filtered)", user_va, (uint64_t)scratch, TLB_BENCH_ITERS);

    kprintf("%s", ("[TLB-BENCH] Speedup vs broadcast: "));
    print_speedup(baseline_cycles, foreign_cycles);
    kprintf("%s", (" FASTER\n"));

    vmm_free_user_pages((uint64_t)scratch);
    kprintf("%s", ("[TLB-BENCH] done\n"));
}
