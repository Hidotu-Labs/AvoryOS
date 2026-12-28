#ifndef CGROUP_MEM_CREDIT_H
#define CGROUP_MEM_CREDIT_H

#include <stdint.h>

/* Adding up a group's memory walks the page tables of all its processes, far
 * too much for each page fault. One fault maps at most 2 MB, so after a
 * measurement this many faults cannot take the group past memory.max, and they
 * go unmeasured. Memory that arrives another way, such as a process moved into
 * the group, is seen after CGROUP_MEM_RECHECK_MS.
 *
 * memory.high is a soft limit and may be passed by a few faults. A group above
 * it pays with one round of reclaim per CGROUP_MEM_RECHECK_MS, not per fault,
 * because that reclaim takes memory from everybody. */
#define CGROUP_MEM_FAULT_MAX (2ULL << 20)
#define CGROUP_MEM_CREDIT_MAX 4096U
#define CGROUP_MEM_CREDIT_SOFT 64U
#define CGROUP_MEM_RECHECK_MS 100ULL

static inline uint32_t cgroup_mem_credit(uint64_t current, uint64_t high,
                                         uint64_t max) {
  uint64_t credit = CGROUP_MEM_CREDIT_MAX;
  if (current <= high) {
    uint64_t soft = (high - current) / CGROUP_MEM_FAULT_MAX;
    if (soft < CGROUP_MEM_CREDIT_SOFT)
      soft = CGROUP_MEM_CREDIT_SOFT;
    if (soft < credit)
      credit = soft;
  }
  uint64_t hard = max > current ? (max - current) / CGROUP_MEM_FAULT_MAX : 0;
  if (hard)
    hard--; /* the fault being measured */
  return (uint32_t)(hard < credit ? hard : credit);
}

#endif
