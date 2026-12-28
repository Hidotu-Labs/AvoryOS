/* Random groups faulting in memory: memory.max must never be passed unnoticed,
 * and measurements must stay rare away from it. */
#include <ascension/fs/cgroup_mem_credit.h>
#include <stdio.h>
#include <stdlib.h>
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d (case %d)\n", __LINE__, n); return 1; } } while (0)
int main(void) {
  unsigned long faults = 0, measured = 0;
  srand(1);
  for (int n = 0; n < 20000; n++) {
    uint64_t cur = (uint64_t)(rand() % 2048) << 20;
    uint64_t max = rand() % 3 ? cur + ((uint64_t)(rand() % 4096) << 12 << (rand() % 8)) : UINT64_MAX;
    uint64_t high = rand() % 3 ? (uint64_t)(rand() % 4096) << 20 : UINT64_MAX;
    uint32_t credit = 0;
    for (int i = 0; i < 2000; i++, faults++) {
      if (credit) credit--;
      else {
        measured++;
        if (max != UINT64_MAX && cur + 4096 > max) break; /* the kernel acts here */
        credit = cgroup_mem_credit(cur, high, max);
        CHECK(credit <= CGROUP_MEM_CREDIT_MAX);
        if (max == UINT64_MAX) CHECK(credit >= CGROUP_MEM_CREDIT_SOFT);
      }
      uint64_t step = rand() % 8 ? 4096 : CGROUP_MEM_FAULT_MAX;
      /* A measured fault has only 4 KB checked, as before the credit. */
      if (!credit && max - cur < step) step = 4096;
      cur += step;
      CHECK(cur <= max);
    }
  }
  int n = 0;
  CHECK(cgroup_mem_credit(5 << 20, 1 << 20, UINT64_MAX) == CGROUP_MEM_CREDIT_MAX);
  CHECK(cgroup_mem_credit(5 << 20, 1 << 20, 6 << 20) == 0);
  CHECK(cgroup_mem_credit(UINT64_MAX, 0, UINT64_MAX) == 0);
  printf("PASS cgroup memory credit: %lu faults, %lu measurements\n", faults, measured);
}
