/* Shared by kpf_dump.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_CPU_FAULT_KPF_DUMP_INTERNAL_H
#define SRC_CPU_FAULT_KPF_DUMP_INTERNAL_H

#include <ascension/cpu/isr.h>
#include <ascension/fault/kpf_dump.h>
#include "../../drivers/serial.h"
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include "../../smp/smp.h"
#include <ascension/syscalls/syscall.h>
#include "arch/x86_64/extable.h"
#include <ascension/fault/panic_screen.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The image is linked at 0xffffffff80000000 (linker-scripts/x86_64.lds), which
 * exports no _text/_end, so "could be kernel code" is a range test from there. */
#define KERNEL_IMAGE_BASE 0xFFFFFFFF80000000ULL

void kpf_dump_out(const char *s, size_t len);
void out_dec(uint64_t v);
void *kpf_dump_xlate(uint64_t vaddr);
void out_str(const char *s);
const char *region_of(uint64_t addr);
void dump_walk(uint64_t cr2, uint64_t err_code);

/* For our own literals only: they live in .rodata, so scanning them is safe. */
static inline void out_lit(const char *s) {
  size_t len = 0;
  while (len < 256 && s[len])
    len++;
  kpf_dump_out(s, len);
}

static inline void out_hexn(uint64_t v, unsigned digits) {
  const char *hex = "0123456789ABCDEF";
  char buf[18];
  for (unsigned i = 0; i < digits; i++)
    buf[i] = hex[(v >> (((digits - 1) - i) * 4)) & 0xF];
  kpf_dump_out(buf, digits);
}

static inline void out_hex(uint64_t v) {
  out_lit("0x");
  out_hexn(v, 16);
}

static inline bool readable(uint64_t vaddr, uint64_t len) {
  if (len == 0 || kpf_dump_xlate(vaddr) == NULL)
    return false;
  uint64_t last = vaddr + len - 1;
  if ((last & ~0xFFFULL) != (vaddr & ~0xFFFULL) && kpf_dump_xlate(last) == NULL)
    return false;
  return true;
}

static inline void out_flag(uint64_t entry, unsigned bit, const char *name) {
  out_lit(name);
  out_lit(((entry >> bit) & 1) ? "=1 " : "=0 ");
}

#endif
