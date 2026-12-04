#include "tsc.h"
#include "../lib/tsc.h"
#include "hal/hal.h"
#include "../drivers/timer/hpet.h"
#include <ascension/io/io.h>
#include "../console/klog.h"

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

static uint64_t tsc_freq_khz = 0;
static bool tsc_known_from_cpuid = false;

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
        tsc_freq_khz = cpuid_khz;
        tsc_known_from_cpuid = true;
        tsc_set_mhz(tsc_freq_khz / 1000);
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
    tsc_freq_khz = tsc_elapsed / CALIBRATION_MS;

    /* Feed the calibrated MHz into the probe library so tsc_cycles_to_ns()
     * works correctly throughout the rest of boot. */
    tsc_set_mhz(tsc_freq_khz / 1000);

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

    uint64_t khz = (tsc_delta * hz) / hpet_delta / 1000;
    /* Reject obviously broken ratios instead of poisoning every timer. */
    if (khz < 100000 || khz > 100000000)
        return;

    tsc_freq_khz = khz;
    tsc_set_mhz(khz / 1000);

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
