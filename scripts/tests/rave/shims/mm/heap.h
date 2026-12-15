#ifndef MM_HEAP_H
#define MM_HEAP_H
#include "host_compat.h"
static inline void *kmalloc(size_t s) { return host_kmalloc(s); }
static inline void kfree(void *p) { host_kfree(p); }
#endif
