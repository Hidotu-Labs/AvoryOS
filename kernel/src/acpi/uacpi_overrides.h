/* Force-included into every uACPI source file (see GNUmakefile). */
#pragma once

/* uACPI flushes caches right before writing SLP_EN; firmware loses dirty
 * lines across S3/S4 otherwise. */
#if defined(__x86_64__)
#define UACPI_ARCH_FLUSH_CPU_CACHE() __asm__ volatile("wbinvd" ::: "memory")
#endif
