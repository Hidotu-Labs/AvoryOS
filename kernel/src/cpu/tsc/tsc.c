#include <ascension/cpu/tsc.h>
#include "lib/recip.h"
#include "../lib/tsc.h"
#include "hal/hal.h"
#include "../drivers/timer/hpet.h"
#include <ascension/io/io.h>
#include "../console/klog.h"
#include "../lib/string.h"
#include "../lock/spinlock.h"
#include <ascension/mm/heap.h>

#define PIT_CMD_PORT   0x43
#define PIT_DATA_PORT0 0x40
#define PIT_BASE_FREQ  1193182
#define CALIBRATION_MS 10

/* Upper bound on PIT latch polls.  A 10 ms window needs a few thousand polls;
 * a latch that returns a constant or garbage value must not spin forever. */
#define PIT_MAX_LATCH_POLLS 200000U

/* Upper bound on the HPET-referenced busy waits, in raw TSC cycles.  A 10 ms
 * window is ~38M cycles at 3.8 GHz, so 1e9 leaves ample margin while keeping
 * a stalled HPET counter to ~0.25 s instead of the ~26 s a 1e11 cap gives. */
#define HPET_CAL_MAX_TSC_CYCLES 1000000000ULL

uint64_t tsc_freq_khz = 0;
uint64_t tsc_khz_recip = 0;
static bool tsc_known_from_cpuid = false;
static tsc_probe_t g_probes[TSC_PROBE_MAX];
static int g_probe_count = 0;
static spinlock_t g_probe_lock = SPINLOCK_INIT;

static void tsc_set_khz(uint64_t khz) {
    tsc_freq_khz = khz;
    tsc_khz_recip = recip_make((uint32_t)khz);
}

static inline void tsc_cpuid(uint32_t leaf, uint32_t *eax, uint32_t *ebx,
                             uint32_t *ecx, uint32_t *edx) {
    uint32_t a = leaf, b = 0, c = 0, d = 0;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(a), "c"(0));
    if (eax) *eax = a;
    if (ebx) *ebx = b;
    if (ecx) *ecx = c;
    if (edx) *edx = d;
}

static uint64_t tsc_detect_cpuid_khz(void) {
    uint32_t max_leaf = 0, ecx = 0;
    tsc_cpuid(0, &max_leaf, NULL, NULL, NULL);
    tsc_cpuid(1, NULL, NULL, &ecx, NULL);

    /* Hypervisor paravirt timing leaf (KVM/VMware 0x40000010 -> EAX = TSC kHz). */
    if (ecx & (1U << 31)) {
        uint32_t hv_max = 0;
        tsc_cpuid(0x40000000U, &hv_max, NULL, NULL, NULL);
        if (hv_max >= 0x40000010U && hv_max <= 0x400000FFU) {
            uint32_t khz = 0;
            tsc_cpuid(0x40000010U, &khz, NULL, NULL, NULL);
            if (khz >= 100000U && khz <= 100000000U)
                return (uint64_t)khz;
        }
    }

    /* Intel CPUID leaf 0x15: TSC = crystal_hz * EBX / EAX. */
    if (max_leaf >= 0x15U) {
        uint32_t denom = 0, numer = 0, crystal_hz = 0;
        tsc_cpuid(0x15U, &denom, &numer, &crystal_hz, NULL);
        if (denom != 0 && numer != 0 && crystal_hz != 0) {
            uint64_t khz = ((uint64_t)crystal_hz * (uint64_t)numer) /
                           (uint64_t)denom / 1000ULL;
            if (khz >= 100000ULL && khz <= 100000000ULL)
                return khz;
        }
    }

    return 0;
}

static void pit_calibration_sleep_ms(uint32_t ms) {
    uint32_t divisor = (PIT_BASE_FREQ * ms) / 1000;
    if (divisor > 0xFFFF) divisor = 0xFFFF;

    // Channel 0, lobyte/hibyte access, mode 0, binary
    outb(PIT_CMD_PORT, 0x30);
    outb(PIT_DATA_PORT0, (uint8_t)(divisor & 0xFF));
    outb(PIT_DATA_PORT0, (uint8_t)((divisor >> 8) & 0xFF));

    uint16_t prev = (uint16_t)divisor;
    for (uint32_t polls = 0; polls < PIT_MAX_LATCH_POLLS; polls++) {
        // Latch channel 0 counter
        outb(PIT_CMD_PORT, 0x00);
        uint8_t lo = inb(PIT_DATA_PORT0);
        uint8_t hi = inb(PIT_DATA_PORT0);
        uint16_t curr = (uint16_t)hi << 8 | lo;

        if (curr > prev || curr == 0) break;
        prev = curr;
    }
}

void tsc_init(void) {
    uint64_t cpuid_khz = tsc_detect_cpuid_khz();
    if (cpuid_khz != 0) {
        tsc_set_khz(cpuid_khz);
        tsc_known_from_cpuid = true;
        kprintf("[CPU] TSC frequency from CPUID: %llu.%03llu MHz (%llu kHz)\n",
                (unsigned long long)(tsc_freq_khz / 1000),
                (unsigned long long)(tsc_freq_khz % 1000),
                (unsigned long long)tsc_freq_khz);
        return;
    }

    kprintf("%s", ("[CPU] Calibrating TSC against PIT...\n"));

    uint64_t tsc_start = rdtsc();
    pit_calibration_sleep_ms(CALIBRATION_MS);
    uint64_t tsc_end = rdtsc();

    uint64_t tsc_elapsed = tsc_end - tsc_start;
    tsc_set_khz(tsc_elapsed / CALIBRATION_MS);

    kprintf("%s", ("     TSC Frequency: "));
    kprintf("%llu", (unsigned long long)(tsc_freq_khz / 1000));
    kprintf("%s", ("."));
    uint64_t mhz_frac = (tsc_freq_khz % 1000);
    if (mhz_frac < 100) kprintf("%s", ("0"));
    if (mhz_frac < 10) kprintf("%s", ("0"));
    kprintf("%llu", (unsigned long long)(mhz_frac));
    kprintf("%s", (" MHz ("));
    kprintf("%llu", (unsigned long long)(tsc_freq_khz));
    kprintf("%s", (" kHz)\n"));

    if (tsc_freq_khz < 100000) {
        kprintf("%s", (KLOG_CLR_RED
                  "[WARN] TSC calibration is implausible; waiting for the "
                  "HPET to re-measure it." KLOG_CLR_RESET "\n"));
    }
}

/* The PIT-based calibration above runs before ACPI has brought the HPET up,
 * and on some chipsets the PIT channel-0 latch read is not reliable enough
 * for timing: the measured TSC rate comes out zero or orders of magnitude
 * off.  monotonic_ms() then freezes or runs at the wrong speed, which breaks
 * every timeout, sleep and the console's deferred-swap throttle.  Once the
 * HPET is available, re-measure the TSC against its main counter. */
void tsc_recalibrate_hpet(void) {
    if (tsc_known_from_cpuid)
        return;
    if (!hpet_is_available())
        return;

    uint64_t hz = hpet_get_frequency();
    if (hz < 1000)
        return;

    uint64_t wait = hz / 500; // ~2 ms (200,000 ticks at 100 MHz HPET)
    if (wait == 0)
        wait = 1;

    uint64_t h0 = hpet_read_counter();
    uint64_t t0 = rdtsc();
    /* Bound the wait with a raw cycle cap (HPET_CAL_MAX_TSC_CYCLES), so a
     * stuck HPET cannot hang boot here.  The ratio below uses the measured
     * deltas, so an early exit still yields a usable rate. */
    while ((hpet_read_counter() - h0) < wait) {
        if (rdtsc() - t0 > HPET_CAL_MAX_TSC_CYCLES)
            break;
        hal_cpu_relax();
    }
    uint64_t t1 = rdtsc();
    uint64_t h1 = hpet_read_counter();

    uint64_t hpet_delta = h1 - h0;
    uint64_t tsc_delta = t1 - t0;
    if (hpet_delta == 0 || tsc_delta == 0)
        return;

    /* A bogus firmware clk_period can make hz astronomically large;
     * rejecting here keeps tsc_delta*hz from wrapping into the
     * accepted khz range below and poisoning every timer. */
    if (tsc_delta > UINT64_MAX / hz)
        return;
    uint64_t khz = (tsc_delta * hz) / hpet_delta / 1000;
    /* Reject obviously broken ratios instead of poisoning every timer. */
    if (khz < 100000 || khz > 100000000)
        return;

    tsc_set_khz(khz);

    kprintf("%s", ("[CPU] TSC re-calibrated against HPET: "));
    kprintf("%llu", (unsigned long long)(khz / 1000));
    kprintf("%s", ("."));
    uint64_t frac = khz % 1000;
    if (frac < 100) kprintf("%s", ("0"));
    if (frac < 10) kprintf("%s", ("0"));
    kprintf("%llu", (unsigned long long)(frac));
    kprintf("%s", (" MHz\n"));
}

uint64_t tsc_get_freq_khz(void) {
    return tsc_freq_khz;
}

uint64_t tsc_get_mhz(void) {
    return tsc_freq_khz / 1000;
}

void tsc_set_mhz(uint64_t mhz) {
    if (mhz)
        tsc_set_khz(mhz * 1000);
}

int tsc_probe_register(const char *name) {
    spinlock_acquire(&g_probe_lock);
    for (int i = 0; i < g_probe_count; i++) {
        if (g_probes[i].name == name) {
            spinlock_release(&g_probe_lock);
            return i;
        }
        const char *a = g_probes[i].name;
        const char *b = name;
        int same = 1;
        while (*a && *b) {
            if (*a++ != *b++) { same = 0; break; }
        }
        if (same && *a == '\0' && *b == '\0') {
            spinlock_release(&g_probe_lock);
            return i;
        }
    }

    if (g_probe_count >= TSC_PROBE_MAX) {
        spinlock_release(&g_probe_lock);
        return -1;
    }

    int idx = g_probe_count++;
    g_probes[idx].name = name;
    g_probes[idx].total_cycles = 0;
    g_probes[idx].count = 0;
    g_probes[idx].min_cycles = (uint64_t)-1;
    g_probes[idx].max_cycles = 0;
    spinlock_release(&g_probe_lock);
    return idx;
}

void tsc_probe_record(int idx, uint64_t cycles) {
    if (idx < 0)
        return;
    spinlock_acquire(&g_probe_lock);
    if (idx >= g_probe_count) {
        spinlock_release(&g_probe_lock);
        return;
    }
    tsc_probe_t *probe = &g_probes[idx];
    probe->total_cycles += cycles;
    probe->count++;
    if (cycles < probe->min_cycles) probe->min_cycles = cycles;
    if (cycles > probe->max_cycles) probe->max_cycles = cycles;
    spinlock_release(&g_probe_lock);
}

void tsc_probe_reset(void) {
    spinlock_acquire(&g_probe_lock);
    for (int i = 0; i < g_probe_count; i++) {
        g_probes[i].total_cycles = 0;
        g_probes[i].count = 0;
        g_probes[i].min_cycles = (uint64_t)-1;
        g_probes[i].max_cycles = 0;
    }
    spinlock_release(&g_probe_lock);
}

static void tsc_probe_sort_by_total(const tsc_probe_t *probes, int *order,
                                    int count) {
    for (int i = 1; i < count; i++) {
        int key = order[i];
        int j = i - 1;
        while (j >= 0 &&
               probes[order[j]].total_cycles < probes[key].total_cycles) {
            order[j + 1] = order[j];
            j--;
        }
        order[j + 1] = key;
    }
}

void tsc_probe_dump(void) {
    struct dump_buffers {
        tsc_probe_t probes[TSC_PROBE_MAX];
        int order[TSC_PROBE_MAX];
        char report[640 + TSC_PROBE_MAX * 144];
    } *buffers = kmalloc(sizeof(*buffers));
    if (!buffers) return;
    tsc_probe_t *probes = buffers->probes;
    int *order = buffers->order;
    char *report = buffers->report;
    spinlock_acquire(&g_probe_lock);
    int count = g_probe_count;
    memcpy(probes, g_probes, (size_t)count * sizeof(*probes));
    uint64_t mhz = tsc_get_mhz();
    spinlock_release(&g_probe_lock);
    if (count == 0) {
        kprintf("%s", ("[TSC] No probes recorded.\n"));
        kfree(buffers);
        return;
    }

    for (int i = 0; i < count; i++)
        order[i] = i;
    tsc_probe_sort_by_total(probes, order, count);

    size_t used = (size_t)snprintf(report, sizeof(buffers->report),
        "\n[TSC] ===== Execution Time Summary =====\n"
        "[TSC]  MHz: %llu (calibrated)\n"
        "[TSC] -------------------------------------------------------\n"
        "[TSC]  Probe                    count  total(ns)  avg(ns)  min(ns)  max(ns)\n"
        "[TSC] -------------------------------------------------------\n",
        (unsigned long long)mhz);
    for (int si = 0; si < count; si++) {
        const tsc_probe_t *probe = &probes[order[si]];
        if (probe->count == 0)
            continue;
        uint64_t total_ns = mhz ? probe->total_cycles * 1000ULL / mhz : 0;
        uint64_t min_ns = mhz ? probe->min_cycles * 1000ULL / mhz : 0;
        uint64_t max_ns = mhz ? probe->max_cycles * 1000ULL / mhz : 0;
        used += (size_t)snprintf(report + used, sizeof(buffers->report) - used,
            "[TSC]  %-24.24s %llu  %llu  %llu  %llu  %llu\n", probe->name,
            (unsigned long long)probe->count,
            (unsigned long long)total_ns,
            (unsigned long long)(total_ns / probe->count),
            (unsigned long long)min_ns,
            (unsigned long long)max_ns);
    }
    snprintf(report + used, sizeof(buffers->report) - used,
             "[TSC] ========================================\n\n");
    kprintf("%s", (report));
    kfree(buffers);
}
