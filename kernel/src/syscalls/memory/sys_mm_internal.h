/* Shared by sys_mm.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SYSCALLS_MEMORY_SYS_MM_INTERNAL_H
#define SRC_SYSCALLS_MEMORY_SYS_MM_INTERNAL_H

#include <ascension/mm/zram.h>
// Memory Management Syscalls: mmap, munmap, brk
#include <ascension/fs/vfs.h>
#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/tmpfs.h>
#include "../../lib/string.h"
#include <ascension/mm/pmm.h>
#include <ascension/mm/numa.h>
#include <ascension/mm/mempolicy.h>
#include <ascension/cpu/features.h>
#include <ascension/mm/numa_migrate.h>
#include <ascension/mm/vma.h>
#include <ascension/mm/vmm.h>
#include "../../mm/vmm/vmm_internal.h"
#include <ascension/mm/tlb_shootdown.h>
#include <ascension/sched/elf.h>
#include <ascension/sched/sched.h>
#include <ascension/syscalls/syscall.h>
#include <ascension/syscalls/sys_io_shared.h>
#include "arch/uaccess.h"
#include "../../console/klog.h"
#include <stdint.h>

// Linux mmap constants
#define PROT_NONE 0x0
#define PROT_READ 0x1
#define PROT_WRITE 0x2
#define PROT_EXEC 0x4

#define MAP_SHARED 0x01
#define MAP_PRIVATE 0x02
#define MAP_FIXED 0x10
#define MAP_ANONYMOUS 0x20
/* Kernel-internal MAP_HUGEPAGE — must match vma.h */
#define MAP_HUGEPAGE 0x200000000ULL /* enable 2MB demand paging for this VMA */

// Errno constants
#define E_INVAL ((uint64_t)-22)
#define E_NOMEM ((uint64_t)-12)

// Helpers

#define PAGE_ALIGN_UP(x) (((x) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1))
#define PAGE_ALIGN_DOWN(x) ((x) & ~(PAGE_SIZE - 1))
#define HHDM_OFFSET pmm_get_hhdm_offset()
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MMAP_REGION_BASE (mm_compat32() ? ELF32_MMAP_BASE : 0x7F0000000000ULL)
#define MMAP_REGION_LIMIT (mm_compat32() ? ELF32_MMAP_LIMIT : 0x7FF000000000ULL)

// LinuxKPI's native preemption pin keeps this per-CPU deferred TLB queue
// drain on the CPU that recorded it while interrupts are enabled.
extern void __kpi_preempt_disable(void);
extern void __kpi_preempt_enable(void);

uint64_t build_page_flags(uint64_t prot);
uint64_t mmap_find_gap(struct mm_struct *mm, uint64_t len);
void teardown_range(uint64_t *pml4, struct thread *t, uint64_t base,
                           uint64_t len, bool mm_locked, const char *ctx);
uint64_t sys_mmap(uint64_t addr, uint64_t length, uint64_t prot, uint64_t flags,
                  uint64_t fd, uint64_t offset);
uint64_t sys_munmap(uint64_t addr, uint64_t length, uint64_t a2, uint64_t a3,
                    uint64_t a4, uint64_t a5);
uint64_t sys_brk(uint64_t addr, uint64_t a1, uint64_t a2, uint64_t a3,
                        uint64_t a4, uint64_t a5);
uint64_t sys_mprotect_common(uint64_t addr, uint64_t len, uint64_t prot,
                                    int pkey);
uint64_t sys_mprotect(uint64_t addr, uint64_t len, uint64_t prot,
                             uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_pkey_mprotect(uint64_t addr, uint64_t len, uint64_t prot,
                                  uint64_t pkey, uint64_t a4, uint64_t a5);
uint64_t sys_pkey_alloc(uint64_t flags, uint64_t init_val, uint64_t a2,
                               uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_pkey_free(uint64_t pkey, uint64_t a1, uint64_t a2,
                              uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_mremap(uint64_t old_addr, uint64_t old_size,
                           uint64_t new_size, uint64_t flags,
                           uint64_t new_addr_hint, uint64_t a5);
uint64_t mm_alloc_mmap_region(uint64_t length);

// User-space pointer validation: reject anything above canonical user range.
static inline bool is_user_pointer(uint64_t addr) {
  return addr <= USER_ADDR_MAX;
}

// Anonymous mapping
static inline bool mm_compat32(void) {
  struct thread *t = sched_get_current();
  return t && t->mm && t->mm->compat32;
}

#endif
