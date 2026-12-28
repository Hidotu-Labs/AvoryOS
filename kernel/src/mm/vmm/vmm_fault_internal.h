/* Shared by vmm_fault.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_MM_VMM_VMM_FAULT_INTERNAL_H
#define SRC_MM_VMM_VMM_FAULT_INTERNAL_H

#include <ascension/fs/cgroupfs.h>
#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/tmpfs.h>
#include <ascension/mm/zram.h>
#include "../apic/lapic_timer.h"
#include "../arch/x86_64/extable.h"
#include "../console/klog.h"
#include <ascension/fault/kpf_dump.h>
#include <ascension/cpu/msr.h>
#include <ascension/fs/vfs.h>
#include "../hal/hal.h"
#include "../lib/string.h"
#include "../lib/tsc.h"
#include <ascension/sched/sched.h>
#include <ascension/sched/seccomp.h>
#include "../smp/smp.h"
#include <ascension/syscalls/syscall.h>
#include "../drivers/timer/rtc.h"
#include "arch/uaccess.h"
#include <ascension/mm/pmm.h>
#include <ascension/mm/numa.h>
#include <ascension/mm/mempolicy.h>
#include <ascension/mm/page_ops.h>
#include <ascension/cpu/features.h>
#include "../linuxkpi/fpu.h"
#include <ascension/mm/tlb_shootdown.h>
#include <ascension/mm/vma.h>
#include <ascension/mm/vmm.h>
#include "vmm_internal.h"
#include <ascension/mm/shm.h>
#include <stddef.h>
#include <stdint.h>

#ifndef PROT_NONE
#define PROT_NONE 0x0
#define PROT_READ 0x1
#define PROT_WRITE 0x2
#define PROT_EXEC 0x4
#endif

/* What the helpers of the page-fault handler return besides its results. */
enum pf_step {
  PF_CONTINUE = 1,
  PF_WAIT_FOR_MEMORY,
  PF_RETRY_INSTRUCTION,
};

/* The parts of a VMA a file fault needs, copied while mm->lock was held. */
struct pf_area {
  void *driver_vma;
  uint64_t offset;
  uint64_t start;
  uint64_t end;
  uint64_t flags;
  uint64_t prot;
  uint64_t file_size;
  int numa_policy;
  uint64_t numa_nodemask;
  int numa_preferred_node;
};

/* The frame a file fault should map, and how. */
struct pf_frame {
  void *frame;
  bool cow;
  bool refault;
};

extern const char *kernel_boot_cmdline;

extern uint8_t vdso_blob_start[];
extern uint8_t vdso_blob_end[];
extern uint8_t vdso32_blob_start[];
extern uint8_t vdso32_blob_end[];

static inline void *vmm_alloc_page_numa_raw(int vma_numa_policy, uint64_t vma_numa_nodemask,
                                            int vma_numa_preferred_node, uint64_t vaddr);

static inline void *vmm_alloc_huge_page_numa_raw(int vma_numa_policy, uint64_t vma_numa_nodemask,
                                                 int vma_numa_preferred_node, uint64_t vaddr);

/* Escalated-pressure hooks.  The generic heap and the LinuxKPI shrinker
 * registry are linked into this image; weak declarations keep the mm layer
 * independently linkable (same pattern as heap_slab.c's file-cache hook). */
extern void heap_oom_reclaim(void) __attribute__((weak));
extern unsigned long linuxkpi_shrink_reclaim(unsigned int gfp,
                                             unsigned long needed)
    __attribute__((weak));
extern size_t thread_stack_cache_reclaim(size_t max_reclaim)
    __attribute__((weak));
extern size_t ext2_buffer_cache_shrink(size_t max_buffers)
    __attribute__((weak));
extern size_t pty_shrink_unused_buffers(void)
    __attribute__((weak));

void pf_shmem_put(vfs_node_t **node);
bool pf_enable_irqs_for_wait(void);
void cow_unshare_around(struct mm_struct *mm, uint64_t *pt,
                               uint64_t virt);
uint64_t dp_build_flags(uint64_t prot);
bool vmm_anon_write_cluster(struct thread *current, uint64_t cr3,
                                    uint64_t page, uint64_t start,
                                    uint64_t end, uint64_t prot,
                                    uint64_t mapping_flags);
void vmm_fault_watermark_reclaim(void);
void vmm_fault_reclaim_on_failure(void);
void vmm_map_file_cluster(uint64_t *pml4, uint64_t cr2,
                                 vfs_node_t *node, struct mm_struct *mm,
                                 uint64_t vma_start, uint64_t vma_end,
                                 uint64_t vma_offset, bool private_only);
void vmm_map_tmpfs_cluster(uint64_t *pml4, uint64_t cr2,
                                  vfs_node_t *node, struct mm_struct *mm,
                                  uint64_t vma_start, uint64_t vma_end,
                                  uint64_t vma_offset, uint64_t vma_file_size,
                                  uint64_t vma_flags, uint64_t vma_prot,
                                  void *vma_linux);
int vmm_thp_mode(void);
bool vmm_thp_memory_plentiful(void);
int pf_write_to_present(uint64_t cr2, uint64_t error_code,
                               struct registers *regs, bool user_mode,
                               struct thread *current, uint64_t target_cr3);
int pf_present_page(uint64_t cr2, uint64_t error_code,
                           struct registers *regs, bool user_mode,
                           bool write_fault, bool exec_fault,
                           struct thread *current, uint64_t target_cr3);
int pf_no_vma(uint64_t cr2, uint64_t error_code,
                     struct registers *regs, bool user_mode,
                     struct thread *current);
int pf_sysv_shm(uint64_t cr2, uint64_t error_code,
                       struct registers *regs, struct thread *current,
                       uint64_t target_cr3, void *vma_linux,
                       uint64_t vma_offset, uint64_t vma_start,
                       uint64_t vma_end);
int pf_device_window(uint64_t cr2, uint64_t error_code,
                            struct registers *regs, struct thread *current,
                            uint64_t target_cr3, void *vma_linux,
                            vfs_node_t *dev_node);
struct vma *pf_grow_stack(struct thread *current, uint64_t cr2);
int pf_file_page(const struct pf_area *area, struct pf_frame *out,
                        uint64_t cr2, uint64_t error_code,
                        struct registers *regs, bool user_mode,
                        bool write_fault, struct thread *current,
                        uint64_t target_cr3, vfs_node_t *node,
                        vfs_node_t *cache_node);

static inline void pf_restore_irqs_after_wait(bool were_enabled) {
  if (!were_enabled)
    hal_irq_disable();
}

/* True when a pre-zeroed pool page may back this fault: no NUMA bind policy
 * on the VMA and none on the current thread (pool pages are node-agnostic,
 * refilled from the local node). */
static inline bool vmm_zero_pool_usable(int vma_policy) {
  if (vma_policy != MPOL_DEFAULT)
    return false;
  struct thread *cur = sched_get_current();
  return !cur || cur->numa_policy.mode == MPOL_DEFAULT;
}

/* Frames handed to private anonymous memory (demand zero-fill, CoW copies,
 * BSS, private file/shmem copies, THP) are tagged so /proc/meminfo AnonPages
 * can count them; pmm_free_* drops the tag when the frame goes away. */
static inline void *vmm_anon_zeroed_page(void) {
  void *frame = pmm_alloc_zeroed_page();
  if (frame)
    pmm_mark_anon(frame, 1);
  return frame;
}

static inline void *vmm_alloc_page_numa(int vma_numa_policy, uint64_t vma_numa_nodemask,
                                        int vma_numa_preferred_node, uint64_t vaddr) {
  void *frame = vmm_alloc_page_numa_raw(vma_numa_policy, vma_numa_nodemask,
                                        vma_numa_preferred_node, vaddr);
  if (frame)
    pmm_mark_anon(frame, 1);
  return frame;
}

static inline void *vmm_alloc_page_numa_raw(int vma_numa_policy, uint64_t vma_numa_nodemask,
                                            int vma_numa_preferred_node, uint64_t vaddr) {
  struct thread *current = sched_get_current();
  if (__builtin_expect(vma_numa_policy == MPOL_DEFAULT &&
                       (!current || current->numa_policy.mode == MPOL_DEFAULT), 1)) {
    return pmm_alloc_page();
  }

  struct mempolicy pol;

  if (vma_numa_policy != MPOL_DEFAULT) {
    pol.mode = vma_numa_policy;
    pol.nodemask = vma_numa_nodemask;
    pol.preferred_node = vma_numa_preferred_node;
    pol.interleave_idx = 0;
  } else if (current) {
    mempolicy_copy(&pol, &current->numa_policy);
  } else {
    mempolicy_init(&pol);
  }

  int target_node = mempolicy_select_node(&pol, vaddr);
  struct cpu_info *cpu = cpu_get_current();
  int local_node = (cpu && cpu->cpu_id < MAX_CPUS) ? numa_cpu_to_node(cpu->cpu_id) : 0;

  if (target_node == local_node &&
      (pol.mode != MPOL_BIND || (pol.nodemask & (1ULL << (local_node % 64))))) {
    void *page = pmm_pcp_alloc_page();
    if (page)
      return page;
  }

  uint64_t mask = (pol.mode == MPOL_BIND) ? pol.nodemask : 0;
  return pmm_alloc_pages_nodemask(1, target_node, mask);
}

static inline void *vmm_alloc_huge_page_numa(int vma_numa_policy, uint64_t vma_numa_nodemask,
                                             int vma_numa_preferred_node, uint64_t vaddr) {
  void *frame = vmm_alloc_huge_page_numa_raw(vma_numa_policy, vma_numa_nodemask,
                                             vma_numa_preferred_node, vaddr);
  if (frame)
    pmm_mark_anon(frame, 512);
  return frame;
}

static inline void *vmm_alloc_huge_page_numa_raw(int vma_numa_policy, uint64_t vma_numa_nodemask,
                                                 int vma_numa_preferred_node, uint64_t vaddr) {
  struct thread *current = sched_get_current();
  if (__builtin_expect(vma_numa_policy == MPOL_DEFAULT &&
                       (!current || current->numa_policy.mode == MPOL_DEFAULT), 1)) {
    return pmm_alloc_huge_page();
  }

  struct mempolicy pol;

  if (vma_numa_policy != MPOL_DEFAULT) {
    pol.mode = vma_numa_policy;
    pol.nodemask = vma_numa_nodemask;
    pol.preferred_node = vma_numa_preferred_node;
    pol.interleave_idx = 0;
  } else if (current) {
    mempolicy_copy(&pol, &current->numa_policy);
  } else {
    mempolicy_init(&pol);
  }

  int target_node = mempolicy_select_node(&pol, vaddr);
  uint64_t mask = (pol.mode == MPOL_BIND) ? pol.nodemask : 0;
  void *phys = pmm_alloc_pages_nodemask(512, target_node, mask);
  if (!phys)
    return NULL;
  if ((uint64_t)phys & 0x1FFFFFULL) {
    pmm_free_pages(phys, 512);
    return NULL;
  }
  return phys;
}

/* No page could be had. Wait for reclaim or for the largest process to be
 * killed; the caller then retries the instruction. */
static inline void vmm_fault_oom(struct thread *current) {
  bool irq_state = pf_enable_irqs_for_wait();
  vmm_oom_make_room(current, vmm_fault_reclaim_on_failure);
  pf_restore_irqs_after_wait(irq_state);
}

#endif
