#include "test_page_ops.h"
#include "console/klog.h"
#include "lib/string.h"
#include "lib/tsc.h"
#include <ascension/mm/page_ops.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include "mm/vmm/vmm_internal.h"
#include <ascension/cpu/features.h>
#include <stdint.h>
#include <stdbool.h>

static void print_speedup(uint64_t base, uint64_t opt) {
  if (!opt) return;
  uint64_t scaled = (base * 10 + opt / 2) / opt;
  kprintf("%s", (" ("));
  kprintf("%llu", (unsigned long long)(scaled / 10));
  kprintf("%s", ("."));
  kprintf("%llu", (unsigned long long)(scaled % 10));
  kprintf("%s", ("X)"));
}

void test_page_ops(void) {
  kprintf("%s", ("[TEST] Running Hardware-Accelerated Page Operations Test Suite...\n"));

  void *p1_phys = pmm_alloc_page();
  void *p2_phys = pmm_alloc_page();
  if (!p1_phys || !p2_phys) {
    kprintf("%s", (KLOG_CLR_RED "[FAIL] test_page_ops: failed to allocate test pages\n" KLOG_CLR_RESET));
    if (p1_phys) pmm_free_page(p1_phys);
    if (p2_phys) pmm_free_page(p2_phys);
    return;
  }

  uint8_t *page1 = (uint8_t *)PHYS_TO_VIRT((uint64_t)p1_phys);
  uint8_t *page2 = (uint8_t *)PHYS_TO_VIRT((uint64_t)p2_phys);

  // 1. Correctness: page_zero_nt
  memset(page1, 0x5A, 4096);
  page_zero_nt(page1);

  bool zero_ok = true;
  for (size_t i = 0; i < 4096; i++) {
    if (page1[i] != 0) {
      zero_ok = false;
      break;
    }
  }

  if (!zero_ok) {
    kprintf("%s", (KLOG_CLR_RED "[FAIL] test_page_ops: page_zero_nt failed to zero entire 4KB page\n" KLOG_CLR_RESET));
    pmm_free_page(p1_phys);
    pmm_free_page(p2_phys);
    return;
  }

  // Correctness: page_zero_erms
  memset(page1, 0xA5, 4096);
  page_zero_erms(page1);
  for (size_t i = 0; i < 4096; i++) {
    if (page1[i] != 0) {
      zero_ok = false;
      break;
    }
  }
  if (!zero_ok) {
    kprintf("%s", (KLOG_CLR_RED "[FAIL] test_page_ops: page_zero_erms failed to zero entire 4KB page\n" KLOG_CLR_RESET));
    pmm_free_page(p1_phys);
    pmm_free_page(p2_phys);
    return;
  }

  // Correctness: page_zero_nt_batch
  memset(page1, 0x3C, 4096);
  memset(page2, 0xC3, 4096);
  void *batch_pages[2] = { page1, page2 };
  page_zero_nt_batch(batch_pages, 2);
  for (size_t i = 0; i < 4096; i++) {
    if (page1[i] != 0 || page2[i] != 0) {
      zero_ok = false;
      break;
    }
  }
  if (!zero_ok) {
    kprintf("%s", (KLOG_CLR_RED "[FAIL] test_page_ops: page_zero_nt_batch failed to zero batch pages\n" KLOG_CLR_RESET));
    pmm_free_page(p1_phys);
    pmm_free_page(p2_phys);
    return;
  }

  // Correctness: page_zero_avx2 & page_zero_avx2_batch
  if (cpu_has_avx2()) {
    memset(page1, 0x5A, 4096);
    page_zero_avx2(page1);
    for (size_t i = 0; i < 4096; i++) {
      if (page1[i] != 0) {
        zero_ok = false;
        break;
      }
    }
    if (!zero_ok) {
      kprintf("%s", (KLOG_CLR_RED "[FAIL] test_page_ops: page_zero_avx2 failed to zero entire 4KB page\n" KLOG_CLR_RESET));
      pmm_free_page(p1_phys);
      pmm_free_page(p2_phys);
      return;
    }

    memset(page1, 0x3C, 4096);
    memset(page2, 0xC3, 4096);
    page_zero_avx2_batch(batch_pages, 2);
    for (size_t i = 0; i < 4096; i++) {
      if (page1[i] != 0 || page2[i] != 0) {
        zero_ok = false;
        break;
      }
    }
    if (!zero_ok) {
      kprintf("%s", (KLOG_CLR_RED "[FAIL] test_page_ops: page_zero_avx2_batch failed to zero batch pages\n" KLOG_CLR_RESET));
      pmm_free_page(p1_phys);
      pmm_free_page(p2_phys);
      return;
    }
  }
  kprintf("%s", ("  [PAGE_OPS] page_zero (NT, ERMS, Batched NT & AVX2) 4KB byte-level verification passed\n"));

  // 2. Correctness: page_copy_nt
  for (size_t i = 0; i < 4096; i++) {
    page1[i] = (uint8_t)(i * 37 + 13);
  }
  memset(page2, 0, 4096);
  page_copy_nt(page2, page1);

  bool copy_ok = true;
  for (size_t i = 0; i < 4096; i++) {
    if (page2[i] != page1[i]) {
      copy_ok = false;
      break;
    }
  }

  if (!copy_ok) {
    kprintf("%s", (KLOG_CLR_RED "[FAIL] test_page_ops: page_copy_nt content mismatch\n" KLOG_CLR_RESET));
    pmm_free_page(p1_phys);
    pmm_free_page(p2_phys);
    return;
  }

  // Correctness: page_copy_erms
  memset(page2, 0, 4096);
  page_copy_erms(page2, page1);
  for (size_t i = 0; i < 4096; i++) {
    if (page2[i] != page1[i]) {
      copy_ok = false;
      break;
    }
  }
  if (!copy_ok) {
    kprintf("%s", (KLOG_CLR_RED "[FAIL] test_page_ops: page_copy_erms content mismatch\n" KLOG_CLR_RESET));
    pmm_free_page(p1_phys);
    pmm_free_page(p2_phys);
    return;
  }
  kprintf("%s", ("  [PAGE_OPS] page_copy (NT & ERMS) 4KB pattern integrity verified\n"));

  // 3. Micro-benchmark (1,000 iterations each)
  const uint32_t iters = 1000;
  uint64_t t0, t1;

  // Benchmark page_zero_nt
  t0 = rdtsc();
  for (uint32_t i = 0; i < iters; i++) {
    page_zero_nt(page1);
  }
  t1 = rdtsc();
  uint64_t zero_nt_cycles = (t1 - t0) / iters;

  // Benchmark page_zero_erms
  t0 = rdtsc();
  for (uint32_t i = 0; i < iters; i++) {
    page_zero_erms(page1);
  }
  t1 = rdtsc();
  uint64_t zero_erms_cycles = (t1 - t0) / iters;

  // Benchmark standard memset
  t0 = rdtsc();
  for (uint32_t i = 0; i < iters; i++) {
    memset(page1, 0, 4096);
  }
  t1 = rdtsc();
  uint64_t memset_cycles = (t1 - t0) / iters;

  // Benchmark page_zero_avx2
  uint64_t zero_avx2_cycles = 0;
  if (cpu_has_avx2()) {
    t0 = rdtsc();
    for (uint32_t i = 0; i < iters; i++) {
      page_zero_avx2(page1);
    }
    t1 = rdtsc();
    zero_avx2_cycles = (t1 - t0) / iters;
  }

  // Benchmark page_copy_nt
  t0 = rdtsc();
  for (uint32_t i = 0; i < iters; i++) {
    page_copy_nt(page2, page1);
  }
  t1 = rdtsc();
  uint64_t copy_nt_cycles = (t1 - t0) / iters;

  // Benchmark page_copy_erms
  t0 = rdtsc();
  for (uint32_t i = 0; i < iters; i++) {
    page_copy_erms(page2, page1);
  }
  t1 = rdtsc();
  uint64_t copy_erms_cycles = (t1 - t0) / iters;

  // Benchmark standard memcpy
  t0 = rdtsc();
  for (uint32_t i = 0; i < iters; i++) {
    memcpy(page2, page1, 4096);
  }
  t1 = rdtsc();
  uint64_t memcpy_cycles = (t1 - t0) / iters;

  kprintf("%s", ("  [BENCH] page_zero_nt: "));
  kprintf("%llu", (unsigned long long)(zero_nt_cycles));
  kprintf("%s", (" cycles"));
  print_speedup(memset_cycles, zero_nt_cycles);
  kprintf("%s", (" | erms: "));
  kprintf("%llu", (unsigned long long)(zero_erms_cycles));
  kprintf("%s", (" cycles"));
  print_speedup(memset_cycles, zero_erms_cycles);
  kprintf("%s", (" | memset: "));
  kprintf("%llu", (unsigned long long)(memset_cycles));
  kprintf("%s", (" cycles (baseline)"));
  if (cpu_has_avx2()) {
    kprintf("%s", (" | avx2: "));
    kprintf("%llu", (unsigned long long)(zero_avx2_cycles));
    kprintf("%s", (" cycles"));
    print_speedup(memset_cycles, zero_avx2_cycles);
  }
  kprintf("%s", ("\n"));

  kprintf("%s", ("  [BENCH] page_copy_nt: "));
  kprintf("%llu", (unsigned long long)(copy_nt_cycles));
  kprintf("%s", (" cycles"));
  print_speedup(memcpy_cycles, copy_nt_cycles);
  kprintf("%s", (" | erms: "));
  kprintf("%llu", (unsigned long long)(copy_erms_cycles));
  kprintf("%s", (" cycles"));
  print_speedup(memcpy_cycles, copy_erms_cycles);
  kprintf("%s", (" | memcpy: "));
  kprintf("%llu", (unsigned long long)(memcpy_cycles));
  kprintf("%s", (" cycles (baseline)\n"));

  pmm_free_page(p1_phys);
  pmm_free_page(p2_phys);

  kprintf("%s", (KLOG_CLR_GREEN "[PASS] Hardware-Accelerated Page Operations tests PASSED successfully!\n" KLOG_CLR_RESET));
}
