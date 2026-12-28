/* Shared by process.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SCHED_CORE_PROCESS_INTERNAL_H
#define SRC_SCHED_CORE_PROCESS_INTERNAL_H

#include "../../console/console.h"
#include "../../console/klog.h"
#include <ascension/arch/x86_64/gdt.h>
#include <ascension/cpu/features.h>
#include <ascension/cpu/fpu.h>
#include <ascension/cpu/isr.h>
#include <ascension/cpu/msr.h>
#include "../../fb/framebuffer.h"
#include <ascension/fs/vfs.h>
#include "../../lib/csprng.h"
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include "smp/smp.h"
#include <ascension/syscalls/syscall.h>
#include "../../lib/tsc.h"
#include "../../kinit/boot_prof.h"
#include <ascension/sched/elf.h>
#include <ascension/sched/sched.h>

/* The candidate exec address space is private to this builder. Retain the
 * last page translation across adjacent strings instead of walking all four
 * page-table levels for every short argument/environment entry. This cache
 * lives only for this build; untouched stack pages remain demand allocated. */
struct process_stack_writer {
  uint64_t *pml4;
  uint64_t hhdm;
  uint64_t page_va;
  uint64_t page_phys;
};

#define PAGE_SIZE 4096
#define ELF_INTERP_BASE 0x0000400000000000ULL
#define ELF_META_PHDR_BYTES (32 * sizeof(Elf64_Phdr))
#define ELF_META_MAX_SEGS 16

struct elf_meta_seg {
  uint64_t start_page;
  uint64_t end_page;
  uint64_t vma_offset;
  uint64_t vma_file_size;
  uint64_t seg_end;
  uint64_t prot;
  bool has_file;
};

struct elf_meta_entry {
  vfs_node_t *node;
  uint32_t length;
  uint32_t mtime;
  uint32_t users;     /* loaders pinning the slot */
  uint64_t stamp;     /* last-use counter for LRU eviction */
  bool valid;         /* usable by a hit */
  bool complete;      /* filler stored the header and the phdr table */
  bool compat32;
  bool interp_known;  /* interp[] holds the PT_INTERP name ("" if none) */
  bool layout_valid;  /* pre-validated PT_LOAD segment table is valid */
  bool layout_is_interp;
  uint32_t phdr_bytes;
  uint16_t layout_seg_count;
  uint64_t layout_requested_base;
  uint64_t layout_load_base;
  uint64_t layout_phdr_vaddr;
  uint64_t layout_dyn_vaddr;
  uint64_t layout_dyn_memsz;
  uint64_t layout_brk_end;
  Elf64_Ehdr ehdr;
  char interp[256];
  uint8_t phdrs[ELF_META_PHDR_BYTES];
  struct elf_meta_seg layout_segs[ELF_META_MAX_SEGS];
};

extern void mm_reset_mmap_state(struct thread *t);

void process_copy_to_user(struct process_stack_writer *writer,
                                 uint64_t dest_user_va,
                                 const void *src_kern_va, size_t size);
bool proc_dump_enabled(void);
void process_jump_usermode(uint64_t rip, uint64_t user_rsp, uint64_t pml4);
extern spinlock_t elf_meta_lock;
struct elf_meta_entry *elf_meta_open(vfs_node_t *file, bool *hit);
bool do_elf_load_body(vfs_node_t *file, uint64_t *pml4,
                             uint64_t requested_base, bool is_interp,
                             elf_info_t *out_info, char *interp_path,
                             size_t interp_max_len,
                             struct elf_meta_entry *meta, bool meta_hit);

#endif
