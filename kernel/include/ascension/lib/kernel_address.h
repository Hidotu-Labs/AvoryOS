#ifndef AVORY_KERNEL_ADDRESS_H
#define AVORY_KERNEL_ADDRESS_H

#if defined(__aarch64__)
// The 48-bit TTBR1 region includes Limine's AArch64 direct map.
#define KERNEL_ADDRESS_MIN 0xFFFF000000000000ULL
#else
#define KERNEL_ADDRESS_MIN 0xFFFF800000000000ULL
#endif

#endif
