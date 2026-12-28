#ifndef VMM_INTERNAL_H
#define VMM_INTERNAL_H

#include <ascension/mm/vmm.h>
#include <ascension/mm/pmm.h>
#include "lock/spinlock.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PHYS_TO_VIRT(p) ((void *)((uint64_t)(p) + pmm_get_hhdm_offset()))

void vmm_dbg_out(const char *s);
void vmm_dbg_hex(uint64_t v);
uint64_t *vmm_get_pte_ptr(uint64_t *pml4_phys, uint64_t virtual_addr);

struct vma;
struct mm_struct;
/* First VMA that ends above va. Caller holds mm->lock. */
struct vma *vmm_vma_after(struct vma *root, uint64_t va);
/* Pin the live mm with the lowest address above `after` (compared only) and
 * return its page table in *cr3. Release it with mm_put(). */
struct mm_struct *vmm_pin_next_mm(struct mm_struct *after, uint64_t *cr3);
/* A user write fault at addr in anonymous memory. True when the 2 MB around it
 * became one page, so the fault is done. Call without locks, interrupts on. */
bool vmm_collapse_on_fault(struct mm_struct *mm, uint64_t cr3, uint64_t addr);
bool vmm_thp_memory_plentiful(void);
/* True for an entry that can be dropped: a fault maps the same page again. */
bool vmm_pte_can_refault(uint64_t pte, struct vma *vma, uint64_t vaddr);

/* `old` with the rights of `prot`, keeping its other bits. In a private mapping
 * a page that others may share becomes copy-on-write, never writable. Caller
 * holds the page-table lock. */
uint64_t vmm_entry_with_prot(uint64_t old, uint64_t prot, bool private_map);

struct thread;
struct registers;

int pf_reject_record(uint64_t cr2, uint64_t error_code,
                     const struct registers *regs,
                     const struct thread *current, const char *reason,
                     const char *file, uint32_t line, uint64_t detail,
                     uint64_t detail2);

#define PF_REJECT(reason, detail, detail2)                                     \
  pf_reject_record(cr2, error_code, regs, current, (reason), __FILE__,         \
                   __LINE__, (uint64_t)(detail), (uint64_t)(detail2))

#endif
