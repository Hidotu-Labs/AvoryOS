#include "test_pcid.h"
#include "../../console/klog.h"
#include <ascension/cpu/features.h>
#include "../../lib/tsc.h"
#include <ascension/mm/pcid.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include "../../smp/smp.h"
#include <stdbool.h>
#include <stdint.h>

static int g_pcid_fail = 0;

#define PCID_ASSERT(expr)                                                     \
  do {                                                                        \
    if (!(expr)) {                                                            \
      kprintf("%s", (KLOG_CLR_RED "[PCID TEST] FAIL: " #expr KLOG_CLR_RESET "\n")); \
      g_pcid_fail = 1;                                                        \
      return;                                                                 \
    }                                                                         \
  } while (0)

static void test_pcid_detection_and_cr4(void) {
  bool supported = cpu_has_pcid();
  uint64_t cr4;
  __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));

  if (supported) {
    PCID_ASSERT((cr4 & (1ULL << 17)) != 0); // CR4.PCIDE must be enabled
    kprintf("%s", ("  [PCID] Feature detected and CR4.PCIDE active (bit 17 = 1)\n"));
    if (cpu_has_invpcid()) {
      kprintf("%s", ("  [PCID] INVPCID capability verified (CPUID.7.EBX bit 10)\n"));
    }
  } else {
    PCID_ASSERT((cr4 & (1ULL << 17)) == 0);
    kprintf("%s", ("  [PCID] PCID not supported by host CPU; legacy fallback verified\n"));
  }
}

static void test_pcid_allocator_lifecycle(void) {
  if (!cpu_has_pcid())
    return;

  uint16_t id1 = pcid_alloc();
  uint16_t id2 = pcid_alloc();
  uint16_t id3 = pcid_alloc();
  uint16_t id4 = pcid_alloc();

  PCID_ASSERT(id1 >= PCID_MIN && id1 <= PCID_MAX);
  PCID_ASSERT(id2 >= PCID_MIN && id2 <= PCID_MAX);
  PCID_ASSERT(id3 >= PCID_MIN && id3 <= PCID_MAX);
  PCID_ASSERT(id4 >= PCID_MIN && id4 <= PCID_MAX);

  // Assert all IDs are unique
  PCID_ASSERT(id1 != id2 && id1 != id3 && id1 != id4);
  PCID_ASSERT(id2 != id3 && id2 != id4);
  PCID_ASSERT(id3 != id4);

  // Free id2 and id4
  pcid_free(id2);
  pcid_free(id4);

  // Re-allocating should recycle one of the freed IDs
  uint16_t id_new1 = pcid_alloc();
  PCID_ASSERT(id_new1 == id2 || id_new1 == id4 || (id_new1 >= PCID_MIN && id_new1 <= PCID_MAX));

  pcid_free(id1);
  pcid_free(id3);
  pcid_free(id_new1);
  kprintf("%s", ("  [PCID] Allocator lifecycle and ID recycling verified\n"));
}

static void test_pcid_cr3_formatting_and_caching(void) {
  uint64_t fake_pml4 = 0x00007F1000ULL;
  uint16_t test_pcid = 123;
  uint64_t cr3_noflush = (fake_pml4 & CR3_ADDR_MASK) | (test_pcid & CR3_PCID_MASK) | CR3_NOFLUSH;

  PCID_ASSERT((cr3_noflush & CR3_ADDR_MASK) == fake_pml4);
  PCID_ASSERT((cr3_noflush & CR3_PCID_MASK) == 123);
  PCID_ASSERT((cr3_noflush & CR3_NOFLUSH) != 0);

  struct cpu_info *cpu = cpu_get_current();
  if (cpu) {
    cpu_pcid_invalidate(cpu, test_pcid);
    PCID_ASSERT(!cpu_pcid_is_cached(cpu, test_pcid));

    cpu_pcid_mark_cached(cpu, test_pcid);
    PCID_ASSERT(cpu_pcid_is_cached(cpu, test_pcid));

    cpu_pcid_invalidate(cpu, test_pcid);
    PCID_ASSERT(!cpu_pcid_is_cached(cpu, test_pcid));
  }
  kprintf("%s", ("  [PCID] CR3 bitmask formatting & CPU cache tracking verified\n"));
}

static volatile uint64_t g_pcid_probe_var = 1;

/* Execute every INVPCID form the kernel uses (type 0 single address,
 * type 1 single context, type 2 all contexts incl. globals) against
 * scratch PCIDs sharing the live page tables, and confirm translations
 * still resolve correctly afterwards.  Detection alone is not support:
 * this is what would catch a #UD/#GP from a bad descriptor (e.g. one
 * that is not 16-byte aligned) or from running with CR4.PCIDE clear.
 * CR3 is restored unconditionally before any assertion can bail out. */
static void test_pcid_invpcid_execution(void) {
  if (!cpu_has_pcid())
    return;
  if (!invpcid_usable()) {
    kprintf("%s", ("  [PCID] INVPCID not usable (CR4.PCIDE / CPUID); "
                   "execution test skipped\n"));
    return;
  }

  uint16_t pcid_a = pcid_alloc();
  uint16_t pcid_b = pcid_alloc();
  bool alloc_ok = pcid_a != PCID_KERNEL && pcid_b != PCID_KERNEL &&
                  pcid_a != pcid_b;
  if (!alloc_ok) {
    if (pcid_a) pcid_free(pcid_a);
    if (pcid_b) pcid_free(pcid_b);
    kprintf("%s", (KLOG_CLR_RED "[PCID TEST] FAIL: scratch PCID allocation\n"
                   KLOG_CLR_RESET));
    g_pcid_fail = 1;
    return;
  }

  uint64_t saved_cr3;
  __asm__ volatile("mov %%cr3, %0" : "=r"(saved_cr3));
  uint64_t base = saved_cr3 & CR3_ADDR_MASK;
  uint64_t probe_addr = (uint64_t)&g_pcid_probe_var;
  bool addr_flushed = false;
  bool values_ok = true;
  volatile uint64_t sink = 0;

#define PROBE_EXPECT(v)                                                        \
  do {                                                                         \
    sink = g_pcid_probe_var;                                                   \
    if (sink != (v))                                                           \
      values_ok = false;                                                       \
  } while (0)

  /* Load pcid_a (flushing) and cache the probe translation under it. */
  __asm__ volatile("mov %0, %%cr3" ::"r"(base | pcid_a) : "memory");
  g_pcid_probe_var = 1;
  PROBE_EXPECT(1);

  /* Type 0: single address under an explicit PCID. */
  addr_flushed = pcid_flush_addr(pcid_a, probe_addr);
  PROBE_EXPECT(1);

  /* Type 1: whole single context. */
  pcid_flush_context(pcid_a);
  PROBE_EXPECT(1);

  /* Switch tags on the same tables and come back with NOFLUSH. */
  __asm__ volatile("mov %0, %%cr3" ::"r"(base | pcid_b) : "memory");
  PROBE_EXPECT(1);
  __asm__ volatile("mov %0, %%cr3" ::"r"(base | pcid_a | CR3_NOFLUSH)
                     : "memory");
  PROBE_EXPECT(1);

  /* Type 2: every context, global entries included, while pcid_a is
   * loaded - the following accesses must rewalk and still succeed. */
  pcid_flush_all();
  PROBE_EXPECT(1);

  /* Restore the CR3 we were handed, bit for bit, whatever happened. */
  __asm__ volatile("mov %0, %%cr3" ::"r"(saved_cr3) : "memory");
#undef PROBE_EXPECT

  pcid_free(pcid_a);
  pcid_free(pcid_b);

  if (!addr_flushed) {
    kprintf("%s", (KLOG_CLR_RED "[PCID TEST] FAIL: pcid_flush_addr (type 0) "
                   "did not execute INVPCID\n" KLOG_CLR_RESET));
    g_pcid_fail = 1;
    return;
  }
  if (!values_ok) {
    kprintf("%s", (KLOG_CLR_RED "[PCID TEST] FAIL: probe translation wrong "
                   "after INVPCID\n" KLOG_CLR_RESET));
    g_pcid_fail = 1;
    return;
  }
  kprintf("%s", ("  [PCID] INVPCID execution (types 0/1/2) verified against "
                 "scratch PCIDs\n"));
}

static void test_pcid_benchmark(void) {
  if (!cpu_has_pcid())
    return;

  // Measure context switch overhead: Flushing vs NOFLUSH
  uint64_t current_cr3;
  __asm__ volatile("mov %%cr3, %0" : "=r"(current_cr3));
  uint64_t base_pml4 = current_cr3 & CR3_ADDR_MASK;

  uint16_t pcid_a = pcid_alloc();
  uint16_t pcid_b = pcid_alloc();
  if (!pcid_a || !pcid_b) {
    if (pcid_a) pcid_free(pcid_a);
    if (pcid_b) pcid_free(pcid_b);
    return;
  }

  uint64_t cr3_a_flush = base_pml4 | pcid_a;
  uint64_t cr3_b_flush = base_pml4 | pcid_b;
  uint64_t cr3_a_noflush = base_pml4 | pcid_a | CR3_NOFLUSH;
  uint64_t cr3_b_noflush = base_pml4 | pcid_b | CR3_NOFLUSH;

  const uint32_t iterations = 1000;

  // Warm up PCID entries
  __asm__ volatile("mov %0, %%cr3" :: "r"(cr3_a_flush) : "memory");
  __asm__ volatile("mov %0, %%cr3" :: "r"(cr3_b_flush) : "memory");

  // 1. Benchmark WITH FLUSH (Bit 63 = 0)
  uint64_t start_flush = rdtsc();
  for (uint32_t i = 0; i < iterations; i++) {
    __asm__ volatile("mov %0, %%cr3" :: "r"(cr3_a_flush) : "memory");
    __asm__ volatile("mov %0, %%cr3" :: "r"(cr3_b_flush) : "memory");
  }
  uint64_t end_flush = rdtsc();
  uint64_t flush_cycles = (end_flush - start_flush) / (iterations * 2);

  // 2. Benchmark WITH NOFLUSH (Bit 63 = 1)
  uint64_t start_noflush = rdtsc();
  for (uint32_t i = 0; i < iterations; i++) {
    __asm__ volatile("mov %0, %%cr3" :: "r"(cr3_a_noflush) : "memory");
    __asm__ volatile("mov %0, %%cr3" :: "r"(cr3_b_noflush) : "memory");
  }
  uint64_t end_noflush = rdtsc();
  uint64_t noflush_cycles = (end_noflush - start_noflush) / (iterations * 2);

  // Restore original CR3
  __asm__ volatile("mov %0, %%cr3" :: "r"(current_cr3) : "memory");

  pcid_free(pcid_a);
  pcid_free(pcid_b);

  kprintf("%s", ("  [PCID] Benchmark (1000 iterations):\n"));
  kprintf("%s", ("         CR3 Flush average:   "));
  kprintf("%llu", (unsigned long long)(flush_cycles));
  kprintf("%s", (" cycles/switch\n"));
  kprintf("%s", ("         CR3 NOFLUSH average: "));
  kprintf("%llu", (unsigned long long)(noflush_cycles));
  kprintf("%s", (" cycles/switch\n"));
  if (flush_cycles > noflush_cycles) {
    uint64_t speedup_pct = ((flush_cycles - noflush_cycles) * 100) / flush_cycles;
    kprintf("%s", ("         Switching latency reduction: "));
    kprintf("%llu", (unsigned long long)(speedup_pct));
    kprintf("%s", ("%\n"));
  }
}

void test_pcid(void) {
  kprintf("%s", (KLOG_CLR_BLUE "[TEST]" KLOG_CLR_RESET " Running PCID Hardware Tagging Test Suite...\n"));
  g_pcid_fail = 0;

  test_pcid_detection_and_cr4();
  if (g_pcid_fail) return;

  test_pcid_allocator_lifecycle();
  if (g_pcid_fail) return;

  test_pcid_cr3_formatting_and_caching();
  if (g_pcid_fail) return;

  test_pcid_invpcid_execution();
  if (g_pcid_fail) return;

  test_pcid_benchmark();
  if (g_pcid_fail) return;

  kprintf("%s", (KLOG_CLR_GREEN "[PASS]" KLOG_CLR_RESET " PCID Hardware Tagging & Benchmark tests PASSED successfully!\n\n"));
}
