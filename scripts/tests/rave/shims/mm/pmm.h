#ifndef MM_PMM_H
#define MM_PMM_H
#include <stdbool.h>
#include <stdint.h>
static inline bool pmm_kernel_ptr_is_managed(const void *ptr) {
  return ptr != NULL && (((uintptr_t)ptr & 7ULL) == 0);
}
#endif
