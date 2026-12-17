#include "../../console/console.h"
#include "../../console/klog.h"
#include <ascension/arch/x86_64/gdt.h>
#include <ascension/cpu/fpu.h>
#include <ascension/cpu/isr.h>
#include <ascension/cpu/msr.h>
#include "../../fb/framebuffer.h"
#include <ascension/fs/vfs.h>
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include "smp/smp.h"
#include <ascension/syscalls/syscall.h>
#define TSC_PROBES_ENABLE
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

static void process_copy_to_user(struct process_stack_writer *writer,
                                 uint64_t dest_user_va,
                                 const void *src_kern_va, size_t size) {
  size_t done = 0;
  while (done < size) {
    uint64_t va = dest_user_va + done;
    uint64_t page = va & ~(uint64_t)(PAGE_SIZE - 1);
    uint64_t offset = va & (PAGE_SIZE - 1);
    size_t to_copy = PAGE_SIZE - offset;
    if (to_copy > size - done)
      to_copy = size - done;

    if (!writer->page_phys || writer->page_va != page) {
      uint64_t phys = vmm_virt_to_phys(writer->pml4, page);
      if (!phys) {
        void *new_phys = pmm_alloc_zeroed_page();
        bool zeroed = (new_phys != NULL);
        if (!new_phys)
          new_phys = pmm_alloc();
        if (!new_phys)
          return;
        pmm_mark_anon(new_phys, 1);
        if (!zeroed)
          memset((void *)((uint64_t)new_phys + writer->hhdm), 0, PAGE_SIZE);
        if (!vmm_map_page(writer->pml4, page, (uint64_t)new_phys,
                          PAGE_FLAG_USER | PAGE_FLAG_RW | PAGE_FLAG_PRESENT)) {
          pmm_free(new_phys);
          return;
        }
        phys = (uint64_t)new_phys;
      }
      writer->page_va = page;
      writer->page_phys = phys;
    }
    memcpy((void *)(writer->page_phys + offset + writer->hhdm),
           (const uint8_t *)src_kern_va + done, to_copy);
    done += to_copy;
  }
}

// Removed process_return_ctx as we now use restart_main_session

// MSR constants for TLS base registers
#define IA32_KERNEL_GS_BASE 0xC0000102
#define IA32_FS_BASE 0xC0000100

extern void mm_reset_mmap_state(struct thread *t);

// Inline assembly to perform sysret transition.
// Note: sysret loads CS from STAR MSR and SS from STAR MSR + 8.
// We must clear unnecessary registers to prevent info leaks.
// Set `proc_dump` on the kernel cmdline to re-enable the exec hexdumps below.
// They cost ~10us per serial character (~1ms+ per exec) and sit inside the
// execve_stack probe, so they are off by default. Follows the existing
// `strstr(kernel_boot_cmdline, ...)` pattern used for vfs_selftest/tlb_bench.
static bool proc_dump_enabled(void) {
  extern const char *kernel_boot_cmdline;
  return kernel_boot_cmdline && strstr(kernel_boot_cmdline, "proc_dump") != NULL;
}

void process_jump_usermode(uint64_t rip, uint64_t user_rsp, uint64_t pml4) {
  uint64_t hhdm = pmm_get_hhdm_offset();

  // DEBUG: Hexdump the entry point
  if (proc_dump_enabled()) {
    uint64_t rip_phys = vmm_virt_to_phys((uint64_t *)pml4, rip);
    if (rip_phys) {
      uint8_t *code = (uint8_t *)(rip_phys + hhdm);
      kprintf("%s", ("[PROC] RIP Dump: "));
      for (int i = 0; i < 128; i++) {
        uint8_t b = code[i];
        const char *hex = "0123456789ABCDEF";
        kprintf("%c", (hex[(b >> 4) & 0xF]));
        kprintf("%c", (hex[b & 0xF]));
        kprintf("%c", (' '));
      }
      kprintf("%s", ("\n"));
    }
  }

  // DEBUG: Hexdump the stack
  if (proc_dump_enabled()) {
    uint64_t rsp_phys = vmm_virt_to_phys((uint64_t *)pml4, user_rsp);
    if (rsp_phys) {
      uint64_t *stack = (uint64_t *)(rsp_phys + hhdm);
      kprintf("%s", ("[PROC] RSP Dump: "));
      for (int i = 0; i < 32; i++) {
        kprintf("%llu", (unsigned long long)(stack[i]));
        kprintf("%c", (' '));
      }
      kprintf("%s", ("\n"));
    }
  }

  // Reset user TLS to 0
  wrmsr(IA32_KERNEL_GS_BASE, 0);
  wrmsr(IA32_FS_BASE, 0);
  struct thread *cur = sched_get_current();
  if (cur) {
    cur->fs_base = 0;
    cur->gs_base = 0;
    memset(cur->compat_tls, 0, sizeof(cur->compat_tls));
    cur->compat_fs = cur->compat_gs = 0;
  }

  if (cur && cur->mm && cur->mm->compat32) {
    struct syscall_regs frame = { .rip=rip, .rsp=user_rsp, .rflags=0x202,
                                  .user_cs=0x23 };
    extern void fork_return_to_userspace(struct syscall_regs *)
        __attribute__((noreturn));
    fork_return_to_userspace(&frame);
  }

  extern bool cpu_has_fred_flag;
  if (cpu_has_fred_flag) {
    struct syscall_regs frame = { .rip=rip, .rsp=user_rsp, .rflags=0x202,
                                  .user_cs=0x33 };
    extern void fork_return_to_userspace(struct syscall_regs *)
        __attribute__((noreturn));
    fork_return_to_userspace(&frame);
  }

  register uint64_t asm_rip asm("rcx") = rip;
  register uint64_t asm_rflags asm("r11") = 0x202;
  register uint64_t asm_rsp asm("rdi") =
      user_rsp; // Use rdi temporarily to hold stack

  __asm__ volatile(".intel_syntax noprefix\n"
                   "mov ax, 0x2b\n"
                   "mov ds, ax\n"
                   "mov es, ax\n"
                   "mov rsp, %[usr_stack]\n"

                   // Clear remaining general-purpose registers
                   "xor rax, rax\n"
                   "xor rbx, rbx\n"
                   "xor rdx, rdx\n"
                   "xor rdi, rdi\n"
                   "xor rsi, rsi\n"
                   "xor r8, r8\n"
                   "xor r9, r9\n"
                   "xor r10, r10\n"
                   "xor r12, r12\n"
                   "xor r13, r13\n"
                   "xor r14, r14\n"
                   "xor r15, r15\n"
                   "xor rbp, rbp\n"

                   "swapgs\n" // Put user's GS base (0) into active GS, and save
                              // kernel GS base

                   // Jump to user space!
                   "sysretq\n"
                   ".att_syntax prefix\n"
                   :
                   : "c"(asm_rip), "r"(asm_rflags), [usr_stack] "r"(asm_rsp)
                   : "memory");
  while (1)
    ;
}

#define PAGE_SIZE 4096
#define ELF_PIE_BASE 0x0000000000400000ULL
#define ELF_INTERP_BASE 0x0000400000000000ULL

// Permissions are applied lazily: do_elf_load() records each PT_LOAD's p_flags
// as VMA prot, and vmm_fault.c materializes PTE flags (RW/NX) on first fault
// via dp_build_flags().  There is deliberately no eager page-table rewrite at
// load.  PT_GNU_RELRO is left writable here; ld.so's later mprotect() tightens
// it after relocations, which is the standard Linux flow.

static bool elf_read_phdr(vfs_node_t *file, const Elf64_Ehdr *ehdr,
                           bool compat32, const uint8_t *table, uint16_t index,
                           Elf64_Phdr *out) {
  uint8_t raw[sizeof(Elf64_Phdr)];
  size_t size = compat32 ? sizeof(Elf32_Phdr) : sizeof(Elf64_Phdr);
  if (table)
    memcpy(raw, table + (uint32_t)index * ehdr->e_phentsize, size);
  else if (vfs_read(file, ehdr->e_phoff + (uint64_t)index * ehdr->e_phentsize,
                    size, raw) != size)
    return false;
  if (!compat32) {
    memcpy(out, raw, sizeof(*out));
  } else {
    Elf32_Phdr p;
    memcpy(&p, raw, sizeof(p));
    *out = (Elf64_Phdr){ .p_type=p.p_type, .p_flags=p.p_flags,
        .p_offset=p.p_offset, .p_vaddr=p.p_vaddr, .p_paddr=p.p_paddr,
        .p_filesz=p.p_filesz, .p_memsz=p.p_memsz, .p_align=p.p_align };
  }
  return true;
}

/* Resolves a PT_INTERP name or a direct exec.  Relative names use the caller's
 * cwd, just like the permission/shebang lookup in sys_execve.  The returned
 * node carries a reference owned by the caller. */
static vfs_node_t *elf_open_path(const char *path) {
  struct thread *current_thread = sched_get_current();
  vfs_node_t *base = path[0] == '/' ? fs_root :
      (current_thread && current_thread->cwd_node ? current_thread->cwd_node
                                                 : fs_root);
  vfs_node_t *file = vfs_resolve_path_at(base, path);
  if (!file) {
    kprintf("%s", ("[PROC] ELF load failed: File not found: "));
    kprintf("%s", (path));
    kprintf("%s", ("\n"));
  }
  return file;
}

/* ── Exec metadata cache ────────────────────────────────────────────────────
 * Parsed headers, the program-header table and the PT_INTERP name of recently
 * loaded images.  A repeat launch of the same file skips those reads.  An entry
 * matches on node pointer, length and mtime.  While cached, an entry holds a
 * reference to its node, so the pointer cannot be reused for another file.
 * A slot is published (valid) only after its filler finishes, and a slot in use
 * (users > 0) is never evicted. */
#define ELF_META_SLOTS 32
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

static struct elf_meta_entry elf_meta[ELF_META_SLOTS];
static uint64_t elf_meta_clock;
static spinlock_t elf_meta_lock = SPINLOCK_INIT;

/* Returns a pinned slot.  On a hit *hit is true and the slot is valid.  On a
 * miss the slot is claimed for filling and stays invalid until
 * elf_meta_close().  Returns NULL when every slot is pinned; the load then runs
 * uncached. */
static struct elf_meta_entry *elf_meta_open(vfs_node_t *file, bool *hit) {
  struct elf_meta_entry *pick = NULL;
  vfs_node_t *evicted = NULL;
  *hit = false;

  spinlock_acquire(&elf_meta_lock);
  for (int i = 0; i < ELF_META_SLOTS; i++) {
    struct elf_meta_entry *e = &elf_meta[i];
    if (e->valid && e->node == file && e->length == file->length &&
        e->mtime == file->mtime) {
      e->users++;
      e->stamp = ++elf_meta_clock;
      *hit = true;
      spinlock_release(&elf_meta_lock);
      return e;
    }
  }

  /* Miss.  Prefer an unpinned slot that already holds this node (its reference
   * is reused); otherwise evict the least recently used unpinned slot, empty
   * slots first. */
  for (int i = 0; i < ELF_META_SLOTS; i++) {
    struct elf_meta_entry *e = &elf_meta[i];
    if (!e->users && e->node == file) {
      pick = e;
      break;
    }
  }
  if (!pick) {
    for (int i = 0; i < ELF_META_SLOTS; i++) {
      struct elf_meta_entry *e = &elf_meta[i];
      if (e->users)
        continue;
      if (!pick || (!e->node && pick->node) ||
          (!!e->node == !!pick->node && e->stamp < pick->stamp))
        pick = e;
    }
    if (pick) {
      evicted = pick->node;
      vfs_node_ref(file);
      pick->node = file;
    }
  }
  if (!pick) {
    spinlock_release(&elf_meta_lock);
    return NULL;
  }
  pick->length = file->length;
  pick->mtime = file->mtime;
  pick->users = 1;
  pick->stamp = ++elf_meta_clock;
  pick->valid = false;
  pick->complete = false;
  pick->interp_known = false;
  pick->layout_valid = false;
  spinlock_release(&elf_meta_lock);

  if (evicted)
    vfs_close(evicted);
  return pick;
}

static void elf_meta_close(struct elf_meta_entry *e) {
  if (!e)
    return;
  spinlock_acquire(&elf_meta_lock);
  e->valid = e->complete;
  e->users--;
  spinlock_release(&elf_meta_lock);
}

void elf_meta_invalidate(void) {
  vfs_node_t *nodes[ELF_META_SLOTS];
  int n = 0;

  spinlock_acquire(&elf_meta_lock);
  for (int i = 0; i < ELF_META_SLOTS; i++) {
    struct elf_meta_entry *e = &elf_meta[i];
    if (!e->users && e->node) {
      nodes[n++] = e->node;
      e->node = NULL;
      e->valid = false;
      e->complete = false;
      e->interp_known = false;
      e->layout_valid = false;
    }
  }
  spinlock_release(&elf_meta_lock);

  for (int i = 0; i < n; i++)
    vfs_close(nodes[i]);
}

void elf_meta_drop_node(vfs_node_t *node) {
  if (!node)
    return;
  int dropped = 0;

  spinlock_acquire(&elf_meta_lock);
  for (int i = 0; i < ELF_META_SLOTS; i++) {
    struct elf_meta_entry *e = &elf_meta[i];
    if (!e->users && e->node == node) {
      e->node = NULL;
      e->valid = false;
      e->complete = false;
      e->interp_known = false;
      e->layout_valid = false;
      dropped++;
    }
  }
  spinlock_release(&elf_meta_lock);

  for (int i = 0; i < dropped; i++)
    vfs_close(node);
}

/* Consumes the caller's reference to `file`: it is closed on every return path
 * (the VMAs for PT_LOAD segments hold their own references).  `meta` is the
 * slot from elf_meta_open(); `meta_hit` says it is valid and its header, table
 * and interpreter name may be used in place of file reads. */
static bool do_elf_load_body(vfs_node_t *file, uint64_t *pml4,
                             uint64_t requested_base, bool is_interp,
                             elf_info_t *out_info, char *interp_path,
                             size_t interp_max_len,
                             struct elf_meta_entry *meta, bool meta_hit) {
  (void)pml4;
  struct thread *current_thread = sched_get_current();
  bool compat32 = false;
  size_t phdr_size = 0;

  TSC_BEGIN(elf_phdr);
  // Normalize the ELF32 header; the segment mapper uses 64-bit arithmetic.
  Elf64_Ehdr ehdr = {0};
#ifdef USE_RUST_ELF
  struct rust_elf_header_norm {
    bool compat32;
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
  };
  struct rust_elf_load_layout {
    uint64_t vaddr;
    uint64_t seg_end;
    uint64_t start_page;
    uint64_t end_page;
    uint64_t vma_offset;
    uint64_t vma_file_size;
  };
  extern bool rust_elf_parse_header(const uint8_t *hdr, size_t hdr_len,
                                    uint64_t file_length,
                                    struct rust_elf_header_norm *out);
  extern bool rust_elf_validate_pt_load(bool compat32, uint64_t load_base,
                                        uint64_t file_length, uint64_t p_offset,
                                        uint64_t p_vaddr, uint64_t p_filesz,
                                        uint64_t p_memsz,
                                        struct rust_elf_load_layout *out);
#endif
  if (!meta_hit) {
#ifdef USE_RUST_ELF
  uint8_t raw_ehdr[sizeof(Elf64_Ehdr)];
  int64_t ehdr_read = vfs_read(file, 0, sizeof(raw_ehdr), raw_ehdr);
  if (ehdr_read < (int64_t)sizeof(Elf32_Ehdr))
    goto bad_header;
  struct rust_elf_header_norm norm;
  if (!rust_elf_parse_header(raw_ehdr, (size_t)ehdr_read, file->length, &norm))
    goto bad_header;
  compat32 = norm.compat32;
  ehdr.e_type = norm.e_type;
  ehdr.e_machine = norm.e_machine;
  ehdr.e_version = norm.e_version;
  ehdr.e_entry = norm.e_entry;
  ehdr.e_phoff = norm.e_phoff;
  ehdr.e_ehsize = norm.e_ehsize;
  ehdr.e_phentsize = norm.e_phentsize;
  ehdr.e_phnum = norm.e_phnum;
  phdr_size = compat32 ? sizeof(Elf32_Phdr) : sizeof(Elf64_Phdr);
#else
  uint8_t ident[16];
  if (vfs_read(file, 0, sizeof(ident), ident) != sizeof(ident) ||
      ident[0] != 0x7f || ident[1] != 'E' || ident[2] != 'L' ||
      ident[3] != 'F' || (ident[4] != 1 && ident[4] != 2) ||
      ident[5] != 1 || ident[6] != 1)
    goto bad_header;
  compat32 = ident[4] == 1;
  if (compat32) {
    Elf32_Ehdr e;
    if (vfs_read(file, 0, sizeof(e), (uint8_t *)&e) != sizeof(e))
      goto bad_header;
    memcpy(ehdr.e_ident, e.e_ident, sizeof(e.e_ident));
    ehdr.e_type = e.e_type; ehdr.e_machine = e.e_machine;
    ehdr.e_version = e.e_version; ehdr.e_entry = e.e_entry;
    ehdr.e_phoff = e.e_phoff; ehdr.e_ehsize = e.e_ehsize;
    ehdr.e_phentsize = e.e_phentsize; ehdr.e_phnum = e.e_phnum;
  } else if (vfs_read(file, 0, sizeof(ehdr), (uint8_t *)&ehdr) != sizeof(ehdr)) {
    goto bad_header;
  }
  phdr_size = compat32 ? sizeof(Elf32_Phdr) : sizeof(Elf64_Phdr);
  if (ehdr.e_machine != (compat32 ? 3 : 62) || ehdr.e_version != 1 ||
      ehdr.e_ehsize != (compat32 ? sizeof(Elf32_Ehdr) : sizeof(Elf64_Ehdr)) ||
      (ehdr.e_type != ET_EXEC && ehdr.e_type != ET_DYN) ||
      ehdr.e_phnum == 0 || ehdr.e_phnum > 1024 ||
      ehdr.e_phentsize < phdr_size || ehdr.e_phoff > UINT32_MAX ||
      ehdr.e_phoff + (uint64_t)ehdr.e_phnum * ehdr.e_phentsize > file->length)
    goto bad_header;
#endif
  } else {
    ehdr = meta->ehdr;
    compat32 = meta->compat32;
    phdr_size = compat32 ? sizeof(Elf32_Phdr) : sizeof(Elf64_Phdr);
  }
  if (compat32 && is_interp)
    requested_base = ELF32_INTERP_BASE;

  // Read the whole program header table in one vfs_read() when the layout is
  // standard.  A typical binary has 10-15 headers, so this replaces that many
  // VFS round trips with one read (usually a page-cache hit); unusual
  // e_phentsize values fall back to per-header reads in the loop below.
  uint32_t phdr_tab_bytes = (uint32_t)ehdr.e_phnum * ehdr.e_phentsize;
  uint8_t *phdr_tab = NULL;
  bool phdr_tab_owned = false;
  if (meta_hit) {
    phdr_tab = meta->phdrs;
    phdr_tab_bytes = meta->phdr_bytes;
  } else if (phdr_tab_bytes > 0 && phdr_tab_bytes <= 64 * 1024 &&
             ehdr.e_phentsize == phdr_size) {
    /* A claimed slot holds the table when it fits, so a miss needs no kmalloc. */
    if (meta && phdr_tab_bytes <= sizeof(meta->phdrs)) {
      phdr_tab = meta->phdrs;
    } else {
      phdr_tab = kmalloc(phdr_tab_bytes);
      phdr_tab_owned = phdr_tab != NULL;
    }
    if (phdr_tab &&
        vfs_read(file, ehdr.e_phoff, phdr_tab_bytes, phdr_tab) !=
            phdr_tab_bytes) {
      if (phdr_tab_owned)
        kfree(phdr_tab);
      phdr_tab = NULL;
      phdr_tab_owned = false;
    }
    if (meta && phdr_tab == meta->phdrs) {
      meta->ehdr = ehdr;
      meta->compat32 = compat32;
      meta->phdr_bytes = phdr_tab_bytes;
      meta->complete = true;
    }
  }
  TSC_END(elf_phdr);

  /* A cached PT_INTERP name replaces the read in the segment loop below. */
  bool interp_from_cache = meta_hit && meta->interp_known && interp_path;
  if (interp_from_cache) {
    size_t n = strlen(meta->interp);
    if (n >= interp_max_len)
      n = interp_max_len - 1;
    memcpy(interp_path, meta->interp, n);
    interp_path[n] = '\0';
  }

  /* Fast path: reuse pre-validated PT_LOAD layout on cache hit, skipping
   * the PT_INTERP scan, phdr decoding, and segment validation loop. */
  if (meta_hit && meta->layout_valid && meta->layout_is_interp == is_interp &&
      meta->layout_requested_base == requested_base) {
    TSC_BEGIN(elf_segments);
    if (!is_interp && current_thread && current_thread->mm &&
        meta->layout_brk_end > current_thread->mm->brk_base) {
      current_thread->mm->brk_base = meta->layout_brk_end;
      current_thread->mm->brk_current = meta->layout_brk_end;
    }
    if (current_thread && current_thread->mm) {
      for (uint16_t si = 0; si < meta->layout_seg_count; si++) {
        const struct elf_meta_seg *s = &meta->layout_segs[si];
        if (vma_add(&current_thread->mm->vmas, s->start_page, s->end_page,
                    s->prot, MAP_PRIVATE | MAP_ELF_LOAD, -1,
                    s->has_file ? s->vma_offset : 0,
                    s->has_file ? file : NULL, s->vma_file_size) < 0) {
          TSC_END(elf_segments);
          vfs_close(file);
          return false;
        }
      }
    }
    TSC_END(elf_segments);
    if (out_info) {
      out_info->compat32 = compat32;
      if (is_interp) {
        out_info->interp_base = meta->layout_load_base;
        out_info->interp_entry = meta->layout_load_base + ehdr.e_entry;
      } else {
        out_info->entry = meta->layout_load_base + ehdr.e_entry;
        out_info->load_base = meta->layout_load_base;
        out_info->phdr = meta->layout_phdr_vaddr;
        out_info->phentsize = ehdr.e_phentsize;
        out_info->phnum = ehdr.e_phnum;
        out_info->dyn_vaddr = meta->layout_dyn_vaddr;
        out_info->dyn_memsz = meta->layout_dyn_memsz;
      }
    }
    vfs_close(file);
    return true;
  }

  uint64_t load_base = requested_base;
  if (!is_interp && ehdr.e_type == ET_DYN && load_base == 0) {
    /* ET_DYN without PT_INTERP is a self-loading executable (e.g. Wine's
     * preloader or ld.so invoked directly).  Keep it in the high loader
     * region: it may reserve the low address space for the program it loads.
     * Decide before mapping any PT_LOAD, since PT_INTERP can appear later
     * in the program header table. */
    bool has_interp = false;
    if (meta_hit && meta->interp_known) {
      has_interp = (meta->interp[0] != '\0');
    } else {
      for (uint16_t i = 0; i < ehdr.e_phnum; i++) {
        Elf64_Phdr phdr;
        if (!elf_read_phdr(file, &ehdr, compat32, phdr_tab, i, &phdr)) {
          if (phdr_tab_owned) kfree(phdr_tab);
          vfs_close(file);
          return false;
        }
        if (phdr.p_type == PT_INTERP) {
          has_interp = true;
          break;
        }
      }
    }
    load_base = has_interp ? ELF_PIE_BASE :
                (compat32 ? ELF32_INTERP_BASE : ELF_INTERP_BASE);
  }

  // Single pass over program headers: collect PT_INTERP, PT_PHDR, and
  // process PT_LOAD segments all at once.
  TSC_BEGIN(elf_segments);
  uint64_t phdr_vaddr = 0;
  uint64_t dyn_vaddr = 0, dyn_memsz = 0;
  uint64_t max_seg_end = 0;
  uint16_t cached_segs = 0;
  bool can_cache_layout = (meta && !meta_hit && meta->complete);
  for (uint16_t i = 0; i < ehdr.e_phnum; i++) {
    Elf64_Phdr phdr;
    if (!elf_read_phdr(file, &ehdr, compat32, phdr_tab, i, &phdr)) {
      if (phdr_tab_owned) kfree(phdr_tab);
      vfs_close(file);
      return false;
    }
#ifdef USE_RUST_ELF
    struct rust_elf_load_layout load_layout;
    if (phdr.p_type == PT_LOAD &&
        !rust_elf_validate_pt_load(compat32, load_base, file->length,
                                   phdr.p_offset, phdr.p_vaddr,
                                   phdr.p_filesz, phdr.p_memsz,
                                   &load_layout)) {
      if (phdr_tab_owned) kfree(phdr_tab);
      vfs_close(file);
      return false;
    }
#else
    uint64_t user_limit = compat32 ? ELF32_USER_LIMIT : 0x800000000000ULL;
    if (phdr.p_type == PT_LOAD &&
        (phdr.p_filesz > phdr.p_memsz || phdr.p_offset > UINT32_MAX ||
         phdr.p_filesz > file->length ||
         phdr.p_offset > file->length - phdr.p_filesz ||
         load_base + phdr.p_vaddr < load_base ||
         load_base + phdr.p_vaddr >= user_limit ||
         phdr.p_memsz > user_limit - (load_base + phdr.p_vaddr) ||
         (phdr.p_vaddr & (PAGE_SIZE - 1)) !=
             (phdr.p_offset & (PAGE_SIZE - 1)))) {
      if (phdr_tab_owned) kfree(phdr_tab);
      vfs_close(file);
      return false;
    }
#endif

    // Collect interpreter path from PT_INTERP.
    if (phdr.p_type == PT_INTERP && interp_path && !interp_from_cache) {
      uint32_t len = phdr.p_filesz;
      if (len >= interp_max_len)
        len = interp_max_len - 1;
      vfs_read(file, phdr.p_offset, len, (uint8_t *)interp_path);
      interp_path[len] = '\0';
    }

    // Track phdr table virtual address (PT_PHDR takes priority; fall back to
    // the PT_LOAD segment that contains the phdr table if PT_PHDR is absent).
    if (phdr.p_type == PT_DYNAMIC && dyn_vaddr == 0) {
      dyn_vaddr = load_base + phdr.p_vaddr;
      dyn_memsz = phdr.p_memsz;
    }
    if (phdr.p_type == PT_PHDR) {
      phdr_vaddr = load_base + phdr.p_vaddr;
    } else if (phdr.p_type == PT_LOAD && phdr_vaddr == 0 &&
               ehdr.e_phoff >= phdr.p_offset &&
               ehdr.e_phoff < phdr.p_offset + phdr.p_filesz) {
      phdr_vaddr = load_base + phdr.p_vaddr + (ehdr.e_phoff - phdr.p_offset);
    }

    // PT_GNU_RELRO / PT_GNU_STACK / PT_TLS carry no loadable bytes.  RELRO in
    // particular stays writable until ld.so's post-relocation mprotect();
    // tightening it here would be an eager page-table walk for pages that may
    // never be faulted in.
    if (phdr.p_type != PT_LOAD)
      continue;

#ifdef USE_RUST_ELF
    uint64_t memsz = phdr.p_memsz;
    uint64_t filesz = phdr.p_filesz;

    // Track uppermost loaded address for the main program brk base.
    if (!is_interp && current_thread && current_thread->mm) {
      uint64_t seg_end = load_layout.seg_end;
      if (seg_end > current_thread->mm->brk_base) {
        current_thread->mm->brk_base = seg_end;
        current_thread->mm->brk_current = seg_end;
      }
    }

    if (memsz > 0) {
      uint64_t start_page = load_layout.start_page;
      uint64_t end_page = load_layout.end_page;
      uint64_t vma_offset = load_layout.vma_offset;
      uint64_t vma_file_size = load_layout.vma_file_size;
#else
    uint64_t vaddr = load_base + phdr.p_vaddr;
    uint64_t memsz = phdr.p_memsz;
    uint64_t filesz = phdr.p_filesz;
    uint32_t file_offset = phdr.p_offset;

    // Track uppermost loaded address for the main program brk base.
    if (!is_interp && current_thread && current_thread->mm) {
      uint64_t seg_end = vaddr + memsz;
      if (seg_end > current_thread->mm->brk_base) {
        current_thread->mm->brk_base = seg_end;
        current_thread->mm->brk_current = seg_end;
      }
    }

    if (memsz > 0) {
      uint64_t start_page = vaddr & ~(PAGE_SIZE - 1);
      uint64_t end_page = (vaddr + memsz + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
      uint64_t vma_offset = file_offset - (vaddr - start_page);
      uint64_t vma_file_size = (vaddr - start_page) + filesz;
#endif

      uint64_t prot = 0;
      if (phdr.p_flags & PF_R)
        prot |= 0x1;
      if (phdr.p_flags & PF_W)
        prot |= 0x2;
      if (phdr.p_flags & PF_X)
        prot |= 0x4;

      // Register segment in VMA list for lazy demand paging via page fault.
      if (current_thread && current_thread->mm) {
        if (vma_add(&current_thread->mm->vmas, start_page, end_page, prot,
                    MAP_PRIVATE | MAP_ELF_LOAD, -1, filesz ? vma_offset : 0,
                    filesz ? file : NULL, vma_file_size) < 0) {
          if (phdr_tab_owned) kfree(phdr_tab);
          vfs_close(file);
          return false;
        }
      }
      uint64_t cur_seg_end =
#ifdef USE_RUST_ELF
          load_layout.seg_end;
#else
          vaddr + memsz;
#endif
      if (cur_seg_end > max_seg_end)
        max_seg_end = cur_seg_end;
      if (can_cache_layout) {
        if (cached_segs < ELF_META_MAX_SEGS) {
          meta->layout_segs[cached_segs++] = (struct elf_meta_seg){
              .start_page = start_page,
              .end_page = end_page,
              .vma_offset = vma_offset,
              .vma_file_size = vma_file_size,
              .seg_end = cur_seg_end,
              .prot = prot,
              .has_file = filesz != 0,
          };
        } else {
          can_cache_layout = false;
        }
      }
    }
  }
  if (phdr_tab_owned)
    kfree(phdr_tab);
  TSC_END(elf_segments);

  if (can_cache_layout) {
    meta->layout_is_interp = is_interp;
    meta->layout_requested_base = requested_base;
    meta->layout_load_base = load_base;
    meta->layout_phdr_vaddr = phdr_vaddr;
    meta->layout_dyn_vaddr = dyn_vaddr;
    meta->layout_dyn_memsz = dyn_memsz;
    meta->layout_brk_end = max_seg_end;
    meta->layout_seg_count = cached_segs;
    meta->layout_valid = true;
  }

  if (out_info) {
    out_info->compat32 = compat32;
    if (is_interp) {
      out_info->interp_base = load_base;
      out_info->interp_entry = load_base + ehdr.e_entry;
    } else {
      out_info->entry = load_base + ehdr.e_entry;
      out_info->load_base = load_base;
      out_info->phdr = phdr_vaddr;
      out_info->phentsize = ehdr.e_phentsize;
      out_info->phnum = ehdr.e_phnum;
      out_info->dyn_vaddr = dyn_vaddr;
      out_info->dyn_memsz = dyn_memsz;
    }
  }

  /* Store the PT_INTERP name read above.  Only a filling load gets here with
   * meta set; a hit reuses the stored name and never writes the slot. */
  if (meta && !meta_hit && meta->complete && interp_path) {
    size_t n = strlen(interp_path);
    if (n < sizeof(meta->interp)) {
      memcpy(meta->interp, interp_path, n + 1);
      meta->interp_known = true;
    }
  }

  vfs_close(file);
  return true;

bad_header:
  TSC_END(elf_phdr);
  vfs_close(file);
  return false;
}

/* Consumes the caller's reference to `file`, as do_elf_load_body() does. */
static bool do_elf_load(vfs_node_t *file, uint64_t *pml4,
                        uint64_t requested_base, bool is_interp,
                        elf_info_t *out_info, char *interp_path,
                        size_t interp_max_len) {
  bool hit = false;
  struct elf_meta_entry *meta = elf_meta_open(file, &hit);
  bool ok = do_elf_load_body(file, pml4, requested_base, is_interp, out_info,
                             interp_path, interp_max_len, meta, hit);
  elf_meta_close(meta);
  return ok;
}

/* `file` is an already-resolved, referenced exec target; this function takes
 * ownership of that reference and releases it before returning. */
bool elf_load(vfs_node_t *file, uint64_t *pml4, elf_info_t *out_info) {
  struct thread *current_thread = sched_get_current();
  if (current_thread && current_thread->mm) {
    current_thread->mm->brk_base = 0;
    current_thread->mm->brk_current = 0;
  }

  char interp_path[256] = {0};
  elf_info_t main_info = {0};

  if (!do_elf_load(file, pml4, 0, false, &main_info, interp_path,
                   sizeof(interp_path))) {
    return false;
  }

  if (interp_path[0] != '\0') {
    elf_info_t interp_info = {0};
    /* PT_INTERP names a different file, so it is resolved here once. */
    vfs_node_t *interp = elf_open_path(interp_path);
    if (!interp)
      return false;
    if (!do_elf_load(interp, pml4, ELF_INTERP_BASE, true, &interp_info,
                     NULL, 0)) {
      return false;
    }
    if (interp_info.compat32 != main_info.compat32)
      return false;
    if (out_info) {
      *out_info = main_info;
      out_info->interp_base = interp_info.interp_base;
      out_info->interp_entry = interp_info.interp_entry;
    }
  } else {
    if (out_info) {
      *out_info = main_info;
    }
  }

  // User stack: register the region now, map pages lazily.  The initial stack
  // builder maps whichever pages it writes through process_copy_to_user();
  // faults fill the rest as the program grows its stack (MAP_GROWSDOWN).
  uint64_t stack_top = main_info.compat32 ? ELF32_STACK_TOP : ASCENTOS_USER_STACK_TOP;
  uint64_t stack_size = 4 * PAGE_SIZE;
  uint64_t stack_bottom = stack_top - stack_size;

  // Page-align the brk base upward and set current brk.
  if (current_thread && current_thread->mm) {
    vma_add(&current_thread->mm->vmas, stack_bottom, stack_top, 0x3,
            0x22 | MAP_GROWSDOWN, -1, 0, NULL, 0);
    if (main_info.compat32) {
      uint64_t phys = vmm_get_vsyscall_page_phys();
      if (!phys || vma_add(&current_thread->mm->vmas, ELF32_SIGRETURN_PAGE,
              ELF32_SIGRETURN_PAGE + PAGE_SIZE, 0x5,
              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0, NULL, 0) < 0 ||
          !vmm_map_page(pml4, ELF32_SIGRETURN_PAGE, phys, PAGE_FLAG_USER))
        return false;
    } else
      vma_add(&current_thread->mm->vmas, VDSO_USER_BASE,
            VDSO_USER_BASE + PAGE_SIZE, 0x5, MAP_PRIVATE | MAP_ANONYMOUS, -1,
            0, NULL, 0);

    current_thread->mm->compat32 = main_info.compat32;
    current_thread->mm->brk_base =
        (current_thread->mm->brk_base + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    current_thread->mm->brk_current = current_thread->mm->brk_base;
    mm_reset_mmap_state(current_thread);
  }

  // No entry pre-fault: the first instruction fetch faults naturally and the
  // fault path (128 KB readahead + CoW/cluster mapping in vmm_fault.c) plus
  // the async prefetch worker queued above stream the text in.  Faulting here
  // synchronously would turn every execve into a disk read on the critical
  // path to save a single fault on return to userspace.

  return true;
}

uint64_t process_build_initial_stack(uint64_t stack_top, const char *path,
                                     const char **argv, const char **envp,
                                     const elf_info_t *elf_info) {
  // Create a default environment if none provided
  const char *default_envp[] = {
      "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
      "HOME=/",
      "TERM=xterm-256color",
      "USER=root",
      "PS1=\033[0;32mRoot@AvoryOS\033[0m:\\w\\$ ",
      NULL};
  if (!envp) {
    envp = default_envp;
  }

  const char *temp_argv[2] = {path, NULL};
  if (!argv) argv = temp_argv;
  bool compat32 = elf_info && elf_info->compat32;
  if (compat32) stack_top = ELF32_STACK_TOP;

  int argc = 0;
  int envc = 0;
  size_t string_bytes = 0;

  if (argv) {
    while (argv[argc] != NULL) {
      string_bytes += strlen(argv[argc]) + 1;
      argc++;
    }
  }

  if (envp) {
    while (envp[envc] != NULL) {
      string_bytes += strlen(envp[envc]) + 1;
      envc++;
    }
  }

  // Add extra padding to ensure alignment can be satisfied + AT_RANDOM (16) + AT_PLATFORM (8)
  string_bytes += 16 + 8 + 64;

  // 2. Determine number of stack entries (argc, argv ptrs, envp ptrs, auxv
  // pairs) Auxv entries (18 real pairs + 1 NULL pair)
  size_t auxv_pairs = elf_info ? 19 : 1;
  size_t stack_entry_count =
      1 + (size_t)argc + 1 + (size_t)envc + 1 + auxv_pairs * 2;
  size_t pointer_bytes = stack_entry_count * (compat32 ? sizeof(uint32_t) : sizeof(uint64_t));

  // 3. Layout the areas from high to low address:
  // [stack_top]
  // Strings Area (aligned)
  // Pointers/Auxv Area (aligned)
  // [final_sp]

  uint64_t string_area_top = stack_top;
  uint64_t string_area_bottom = string_area_top - string_bytes;
  string_area_bottom &= ~0xFULL; // Align string area start

  uint64_t pointer_area_top = string_area_bottom;
  uint64_t pointer_area_bottom = pointer_area_top - pointer_bytes;
  pointer_area_bottom &=
      ~0xFULL; // Ensure pointer area starts on 16-byte boundary

  uint64_t final_sp = pointer_area_bottom;

  /* The loader registered a small GROWSDOWN stack VMA.  A large argv/envp
   * (a Java classpath can be well over 16 KiB) must still sit inside it:
   * glibc's pthread_getattr_np() locates the main stack in /proc/self/maps,
   * and the JVM sizes its guard pages from that. */
  struct thread *stack_owner = sched_get_current();
  if (stack_owner && stack_owner->mm) {
    struct vma_list *vmas = &stack_owner->mm->vmas;
    struct vma *sv = vma_find(vmas, stack_top - 1);
    uint64_t want = (final_sp & ~(uint64_t)(PAGE_SIZE - 1)) - PAGE_SIZE;
    if (sv && (sv->flags & MAP_GROWSDOWN) && want < sv->start) {
      uint64_t end = sv->end, prot = sv->prot, flags = sv->flags;
      uint64_t old_start = sv->start;
      vma_remove(vmas, old_start, end);
      if (vma_add(vmas, want, end, prot, flags, -1, 0, NULL, 0) != 0)
        vma_add(vmas, old_start, end, prot, flags, -1, 0, NULL, 0);
    }
  }

  /* Most launches fit their pointer table in 1 KiB. Larger argv/envp
   * tables use one allocation. Fill argv/envp addresses directly into their
   * final slots, eliminating two temporary arrays and their heap traffic. */
  TSC_BEGIN(exec_stack_alloc);
  uint64_t local_entries[128];
  uint64_t *stack_entries = local_entries;
  if (stack_entry_count > sizeof(local_entries) / sizeof(local_entries[0]))
    stack_entries = kmalloc(stack_entry_count * sizeof(uint64_t));
  TSC_END(exec_stack_alloc);
  if (!stack_entries)
    return 0;
  struct process_stack_writer writer = {
      .pml4 = vmm_get_active_pml4(), .hhdm = pmm_get_hhdm_offset()};

  TSC_BEGIN(exec_stack_strings);
  uint64_t current_string = string_area_bottom;
  /* Mirror the argv strings into a kernel-side blob while they are being
   * written to the user stack, so /proc/<pid>/cmdline can report the real
   * command line later without touching user memory.  The strings are packed
   * back to back here in exactly the order Linux lays them out, so the blob is
   * byte-identical to what a reader would find between arg_start and arg_end. */
  uint32_t cmdline_len  = 0;
  uint64_t argv_bytes   = 0;
  char cmdline_buf[sizeof(((struct mm_struct *)0)->saved_cmdline)];
  bool     cmdline_fits = true;
  for (int i = 0; i < argc; i++) {
    stack_entries[1 + i] = current_string;
    size_t len = strlen(argv[i]) + 1;
    process_copy_to_user(&writer, current_string, argv[i], len);
    current_string += len;
    argv_bytes += len;
    /* Stop at the first argument that does not fit, so the blob is always a
     * whole-argument prefix of argv: a pattern must never match half a path. */
    if (!cmdline_fits || cmdline_len + len > sizeof(cmdline_buf)) {
      cmdline_fits = false;
      continue;
    }
    memcpy(cmdline_buf + cmdline_len, argv[i], len);
    cmdline_len += (uint32_t)len;
  }
  for (int i = 0; i < envc; i++) {
    stack_entries[argc + 2 + i] = current_string;
    size_t len = strlen(envp[i]) + 1;
    process_copy_to_user(&writer, current_string, envp[i], len);
    current_string += len;
  }

  // AT_RANDOM data (16 bytes)
  current_string = (current_string + 15) & ~15ULL;
  uint64_t at_random_addr = current_string;
  {
    uint8_t rnd[16];
    for (int i = 0; i < 16; i++)
      rnd[i] = (uint8_t)(i * 7 + 0xA5);
    process_copy_to_user(&writer, current_string, rnd, 16);
    current_string += 16;
  }

  // AT_PLATFORM string ("x86_64")
  current_string = (current_string + 15) & ~15ULL;
  uint64_t at_platform_addr = current_string;
  process_copy_to_user(&writer, at_platform_addr,
                       compat32 ? "i686" : "x86_64", compat32 ? 5 : 7);
  current_string += 8;

  TSC_END(exec_stack_strings);

  // 5. Complete the Pointers/Auxv Area; string addresses are already in place.
  stack_entries[0] = (uint64_t)argc;
  stack_entries[argc + 1] = 0;
  stack_entries[argc + envc + 2] = 0;
  int idx = argc + envc + 3;

  if (elf_info) {
    stack_entries[idx++] = AT_PAGESZ;
    stack_entries[idx++] = PAGE_SIZE;
    stack_entries[idx++] = AT_PHDR;
    stack_entries[idx++] = elf_info->phdr;
    stack_entries[idx++] = AT_PHENT;
    stack_entries[idx++] = elf_info->phentsize;
    stack_entries[idx++] = AT_PHNUM;
    stack_entries[idx++] = elf_info->phnum;
    stack_entries[idx++] = AT_ENTRY;
    stack_entries[idx++] = elf_info->entry;
    stack_entries[idx++] = AT_UID;
    stack_entries[idx++] = 0;
    stack_entries[idx++] = AT_EUID;
    stack_entries[idx++] = 0;
    stack_entries[idx++] = AT_GID;
    stack_entries[idx++] = 0;
    stack_entries[idx++] = AT_EGID;
    stack_entries[idx++] = 0;
    stack_entries[idx++] = AT_SECURE;
    stack_entries[idx++] = 0;
    stack_entries[idx++] = AT_RANDOM;
    stack_entries[idx++] = at_random_addr;
    stack_entries[idx++] = AT_PLATFORM;
    stack_entries[idx++] = at_platform_addr;
    stack_entries[idx++] = AT_BASE;
    stack_entries[idx++] = elf_info->interp_base;
    stack_entries[idx++] = AT_FLAGS;
    stack_entries[idx++] = 0;
    stack_entries[idx++] = AT_HWCAP;
    stack_entries[idx++] = 0;
    stack_entries[idx++] = AT_CLKTCK;
    stack_entries[idx++] = 100;
    stack_entries[idx++] = AT_SYSINFO_EHDR;
    stack_entries[idx++] = compat32 ? 0 : VDSO_USER_BASE;
    stack_entries[idx++] = AT_EXECFN;
    stack_entries[idx++] = argc > 0 ? stack_entries[1] : 0;
  }
  stack_entries[idx++] = AT_NULL;
  stack_entries[idx++] = 0;

  struct thread *cur = sched_get_current();
  if (cur && cur->mm) {
    size_t aux_start = 1 + argc + 1 + envc + 1;
    size_t aux_entries = ((size_t)idx > aux_start) ? ((size_t)idx - aux_start) : 0;
    if (aux_entries > 64)
      aux_entries = 64;
    for (size_t i = 0; i < aux_entries; i++) {
      cur->mm->saved_auxv[i] = stack_entries[aux_start + i];
    }
    cur->mm->auxv_count = (uint32_t)aux_entries;

    /* Command line for /proc/<pid>/cmdline.  If argv did not fit, keep the
     * longest whole-argument prefix rather than a truncated final token: a
     * pattern must never match against half a path. */
    memset(cur->mm->saved_cmdline, 0, sizeof(cur->mm->saved_cmdline));
    memcpy(cur->mm->saved_cmdline, cmdline_buf, cmdline_len);
    cur->mm->cmdline_len = cmdline_len;
    cur->mm->arg_start   = argc > 0 ? string_area_bottom : 0;
    cur->mm->arg_end     = string_area_bottom + argv_bytes;
  }

  // 6. Copy Pointers/Auxv to user space at final_sp
  TSC_BEGIN(exec_stack_pointers);
  if (compat32) {
    // Compact only after the kernel-side /proc auxv snapshot is recorded.
    uint32_t *words = (uint32_t *)stack_entries;
    for (int i = 0; i < idx; i++) words[i] = (uint32_t)stack_entries[i];
    process_copy_to_user(&writer, final_sp, words,
                         idx * sizeof(uint32_t));
  } else {
    process_copy_to_user(&writer, final_sp, stack_entries,
                         idx * sizeof(uint64_t));
  }

  TSC_END(exec_stack_pointers);

  /* Debug dump, gated behind `proc_dump` on the kernel cmdline: serial
   * output costs ~10us per character, so printing it on every exec made each
   * one pay ~1ms here (measured floor: 941us). Previously first-4-launches
   * only, which still taxed every boot; now off unless asked for. */
  {
    static uint32_t stack_dumps;
    if (proc_dump_enabled() && stack_dumps < 4) {
      stack_dumps++;
      kprintf("%s", ("[PROC] Stack built:\n"));
      kprintf("%s", ("  argc="));
      kprintf("%llu", (unsigned long long)(argc));
      kprintf("%s", ("  random_addr="));
      kprintf("%llu", (unsigned long long)(at_random_addr));
      kprintf("%s", ("  final_sp="));
      kprintf("%llu", (unsigned long long)(final_sp));
      kprintf("%s", ("\n"));
    }
  }

  if (stack_entries != local_entries)
    kfree(stack_entries);

  return final_sp;
}

// Fix up __libc.auxv for TCC-compiled binaries
// TCC's _start calls main() directly, skipping __libc_start_main.
// musl's mallocng reads __libc.auxv to find AT_RANDOM for its secret.
// If auxv is NULL the code crashes. This helper finds the __libc symbol
// in the binary's dynsym and writes the auxv pointer into it.
//
// musl's __libc layout (first 3 fields):
//   offset 0: char *can_do_threads (or similar)
//   offset 8: size_t *auxv              ← we populate this
//   ...
static void process_fixup_libc_auxv(uint64_t *pml4, uint64_t user_sp,
                                    const elf_info_t *elf_info) {
  if (!elf_info || elf_info->compat32) return;
  uint64_t hhdm = pmm_get_hhdm_offset();
  uint64_t load_base = elf_info->load_base;
  /* PT_DYNAMIC was recorded by do_elf_load_body(); no re-resolve or re-read. */
  uint64_t dyn_vaddr = elf_info->dyn_vaddr;
  uint64_t dyn_memsz = elf_info->dyn_memsz;
  if (!dyn_vaddr)
    return;

  // Walk the .dynamic entries (already in memory) to find SYMTAB, STRTAB,
  // SYMENT
  uint64_t symtab_va = 0, strtab_va = 0;
  uint64_t syment = 24; // default Elf64_Sym size

  // Read dynamic entries via HHDM (they're mapped in the process pages)
  for (uint64_t off = 0; off < dyn_memsz; off += 16) {
    uint64_t va = dyn_vaddr + off;
    uint64_t phys = vmm_virt_to_phys(pml4, va & ~0xFFFULL);
    if (!phys)
      continue;
    uint64_t *entry = (uint64_t *)(phys + hhdm + (va & 0xFFF));
    uint64_t d_tag = entry[0], d_val = entry[1];
    if (d_tag == 0)
      break; // DT_NULL
    if (d_tag == 6)
      symtab_va = load_base + d_val; // DT_SYMTAB
    if (d_tag == 5)
      strtab_va = load_base + d_val; // DT_STRTAB
    if (d_tag == 11)
      syment = d_val; // DT_SYMENT
  }
  if (!symtab_va || !strtab_va)
    return;

  // Walk the dynsym table looking for "__libc"
  // The dynsym is bounded by strtab (it immediately follows .dynsym in TCC
  // output)
  uint64_t sym_limit = (strtab_va > symtab_va) ? strtab_va : symtab_va + 0x1000;
  for (uint64_t sym_va = symtab_va; sym_va < sym_limit; sym_va += syment) {
    // Read st_name (first 4 bytes of Elf64_Sym)
    uint64_t phys = vmm_virt_to_phys(pml4, sym_va & ~0xFFFULL);
    if (!phys)
      continue;
    uint8_t *sym = (uint8_t *)(phys + hhdm + (sym_va & 0xFFF));
    uint32_t st_name = *(uint32_t *)sym;
    // st_value is at offset 8 in Elf64_Sym
    uint64_t st_value = *(uint64_t *)(sym + 8);

    if (st_name == 0 || st_value == 0)
      continue;

    // Read the name from strtab
    uint64_t name_va = strtab_va + st_name;
    uint64_t name_phys = vmm_virt_to_phys(pml4, name_va & ~0xFFFULL);
    if (!name_phys)
      continue;
    const char *name = (const char *)(name_phys + hhdm + (name_va & 0xFFF));

    // Check for "__libc" (6 chars + NUL)
    if (name[0] == '_' && name[1] == '_' && name[2] == 'l' && name[3] == 'i' &&
        name[4] == 'b' && name[5] == 'c' && name[6] == '\0') {

      kprintf("%s", ("[PROC] Found '__libc' symbol at value: "));
      kprintf("%llu", (unsigned long long)(st_value));
      kprintf("%s", ("\n"));

      // Found __libc at st_value. Compute auxv address from the stack.
      // Stack layout at user_sp: argc, argv[0..argc-1], NULL, envp[], NULL,
      // auxv[] Read through HHDM.
      uint64_t sp_phys = vmm_virt_to_phys(pml4, user_sp & ~0xFFFULL);
      if (!sp_phys)
        return;
      uint64_t *sp = (uint64_t *)(sp_phys + hhdm + (user_sp & 0xFFF));
      uint64_t argc_val = sp[0];
      // auxv starts after: argc + argv[argc] + NULL + envp[] + NULL
      uint64_t idx = 1 + argc_val + 1; // skip argc + argv + NULL
      // Skip envp
      while (sp[idx] != 0)
        idx++;
      idx++; // skip envp NULL terminator
      // sp[idx] is now the start of auxv
      uint64_t auxv_user_addr = user_sp + idx * sizeof(uint64_t);

      // Write auxv pointer into __libc + 8
      uint64_t libc_auxv_va = load_base + st_value + 8;

      kprintf("%s", ("[PROC] Fixed __libc.auxv at "));
      kprintf("%llu", (unsigned long long)(libc_auxv_va));
      kprintf("%s", (" -> "));
      kprintf("%llu", (unsigned long long)(auxv_user_addr));
      kprintf("%s", ("\n"));

      uint64_t libc_phys = vmm_virt_to_phys(pml4, libc_auxv_va & ~0xFFFULL);
      if (!libc_phys)
        return;
      uint64_t *libc_auxv =
          (uint64_t *)(libc_phys + hhdm + (libc_auxv_va & 0xFFF));
      *libc_auxv = auxv_user_addr;

      return;
    }
  }
}

bool process_exec_argv(const char **argv) {
  if (!argv || !argv[0])
    return false;
  boot_prof_mark("process_exec_argv_start");

  kprintf("%s", ("[PROC] Executing main session: "));
  kprintf("%s", (argv[0]));
  kprintf("%s", ("\n"));

  uint64_t *pml4 = vmm_create_pml4();
  if (!pml4) {
    kprintf("%s", ("[PROC] Failed to allocate new PML4\n"));
    return false;
  }

  // Switch to the newly created, clean address space
  struct thread *current = sched_get_current();
  if (current && current->mm) {
    current->cr3 = (uint64_t)pml4;
    cpu_set_active_cr3(current->cr3);
    __asm__ volatile("mov %0, %%cr3" ::"r"(current->cr3) : "memory");

    // Destroy old VMA tree nodes before resetting
    extern void vma_list_destroy(struct vma_list * list);
    vma_list_destroy(&current->mm->vmas);
    mm_reset_mmap_state(current);
  }

  elf_info_t elf_info = {0};

  vfs_node_t *exec_file = elf_open_path(argv[0]);
  if (!exec_file || !elf_load(exec_file, pml4, &elf_info)) {
    return false;
  }

  kprintf("%s", ("[PROC] ELF mapped successfully. Jumping to Ring 3 (RIP: "));
  kprintf("%llu", (unsigned long long)(elf_info.entry));
  kprintf("%s", (")\n"));

  // Map vsyscall page so HotSpot JVM (and glibc) can access gettimeofday,
  // time, and getcpu at the canonical Linux vsyscall address.
  vmm_map_vsyscall_page(pml4);

  // Store the basename of the executable as the thread's comm name
  {
    struct thread *ct = sched_get_current();
    if (ct) {
      ct->is_kthread = false;
      const char *base = argv[0];
      for (const char *p = argv[0]; *p; p++)
        if (*p == '/')
          base = p + 1;
      int ci = 0;
      while (base[ci] && ci < 15) {
        ct->comm[ci] = base[ci];
        ci++;
      }
      ct->comm[ci] = '\0';
    }
  }

  uint64_t user_rsp = process_build_initial_stack(
      ASCENTOS_USER_STACK_TOP, NULL, (const char **)argv, NULL, &elf_info);
  if (!user_rsp) {
    kprintf("%s", ("[PROC] Exec failed: could not build initial stack\n"));
    return false;
  }

  // Fix up __libc.auxv for binaries whose _start skips __libc_start_main
  // (e.g. TCC-compiled programs). Without this, musl's malloc crashes
  // trying to walk a NULL auxv to find AT_RANDOM.
  process_fixup_libc_auxv(pml4, user_rsp, &elf_info);

  // Initialize File Descriptors for the main thread
  struct thread *current_thread = sched_get_current();
  if (current_thread && sched_ensure_files(current_thread)) {
    // 0 = stdin, 1 = stdout, 2 = stderr.
    // First try to get the console from the device registry (preferred)
    vfs_node_t *console_node = fb_lookup_device("console");
    // Fall back to VFS lookup if not in registry
    if (!console_node) {
      console_node = vfs_resolve_path("/dev/console");
    }
    current_thread->fds[0] = console_node;
    current_thread->fds[1] = console_node;
    current_thread->fds[2] = console_node;
    current_thread->files->next_fd = 3;
    current_thread->files->max_fd = 3;
    current_thread->fd_offsets[0] = 0;
    current_thread->fd_offsets[1] = 0;
    current_thread->fd_offsets[2] = 0;
    current_thread->fd_flags[0] = 0;
    current_thread->fd_flags[1] = 1;
    current_thread->fd_flags[2] = 1;
    fd_path_set(current_thread, 0, "/dev/console");
    fd_path_dup(current_thread, 1, 0);
    fd_path_dup(current_thread, 2, 0);

    for (uint32_t i = 3; i < current_thread->fd_capacity; i++) {
      current_thread->fds[i] = NULL;
    }
  }

  // Note: removed console_clear() here so the prompt stays at current position

  // Set the TSS rsp0 to the kernel stack for hardware interrupts
  tss_set_rsp0(cpu_get_current()->stack_top);

  // Issue the jump to userspace (does not return normally)
  uint64_t actual_entry =
      elf_info.interp_base ? elf_info.interp_entry : elf_info.entry;
  fpu_reset_current();
  boot_prof_mark("exec_jump_usermode");
  boot_prof_dump();
  process_jump_usermode(actual_entry, user_rsp, (uint64_t)pml4);
  return true;
}

// ---- Core Dump System ----------------------------------------------------

#define CORE_DUMP_MAX_BYTES (4U * 1024U * 1024U)

struct core_page_record {
  uint64_t virtual_address;
  uint32_t size;
  uint32_t prot;
};

static bool core_append(vfs_node_t *file, uint32_t *offset, const void *data,
                        uint32_t size) {
  if (!file || !offset || !data || *offset > CORE_DUMP_MAX_BYTES ||
      size > CORE_DUMP_MAX_BYTES - *offset)
    return false;
  if (vfs_write(file, *offset, size, (uint8_t *)data) != size)
    return false;
  *offset += size;
  return true;
}

bool process_core_dump_enabled = false;

static void dump_vma_recursive(struct vma *v, vfs_node_t *file, uint64_t cr3,
                               uint32_t *offset, bool *truncated) {
  if (!v || *truncated)
    return;

  dump_vma_recursive(v->left, file, cr3, offset, truncated);

  // Skip device mappings or guards (PROT_NONE)
  if (v->prot != 0 && !(v->flags & MAP_SHARED)) {
    uint64_t hhdm = pmm_get_hhdm_offset();
    for (uint64_t addr = v->start; addr < v->end; addr += PAGE_SIZE) {
      uint64_t phys = vmm_virt_to_phys((uint64_t *)cr3, addr);
      if (phys != 0 && pmm_is_managed(phys)) {
        struct core_page_record record = {
            .virtual_address = addr,
            .size = PAGE_SIZE,
            .prot = v->prot,
        };
        uint32_t needed = sizeof(record) + PAGE_SIZE;
        if (*offset > CORE_DUMP_MAX_BYTES - needed ||
            !core_append(file, offset, &record, sizeof(record)) ||
            !core_append(file, offset, (void *)(phys + hhdm), PAGE_SIZE)) {
          *truncated = true;
          break;
        }
      }
    }
  }

  dump_vma_recursive(v->right, file, cr3, offset, truncated);
}

void process_dump_core(struct thread *t, struct registers *regs, int sig) {
  if (!process_core_dump_enabled || !t || !t->mm)
    return;

  char path[64];
  strcpy(path, "/tmp/core.");
  char tid_str[16];
  // Simple itoa for tid
  uint32_t val = t->tid;
  int i = 0;
  if (val == 0)
    tid_str[i++] = '0';
  else {
    while (val > 0) {
      tid_str[i++] = (val % 10) + '0';
      val /= 10;
    }
  }
  tid_str[i] = '\0';
  // Reverse tid_str
  for (int j = 0; j < i / 2; j++) {
    char tmp = tid_str[j];
    tid_str[j] = tid_str[i - j - 1];
    tid_str[i - j - 1] = tmp;
  }
  strcat(path, tid_str);

  kprintf("%s", ("[CORE] Dumping to "));
  kprintf("%s", (path));
  kprintf("%s", ("...\n"));

  vfs_node_t *tmp_dir = vfs_resolve_path("/tmp");
  if (!tmp_dir)
    return;

  if (vfs_create(tmp_dir, &path[5], 0644) != 0) {
    kprintf("%s", ("[CORE] Failed to create core file\n"));
    vfs_close(tmp_dir);
    return;
  }
  vfs_close(tmp_dir);

  vfs_node_t *file = vfs_resolve_path(path);
  if (!file)
    return;

  uint32_t file_offset = 0;
  bool truncated = false;

  // 1. Write Header / Metadata (Simplified)
  struct {
    uint32_t magic;
    uint32_t sig;
    uint32_t tid;
    char comm[16];
  } header;
  header.magic = 0x45524F43; // "CORE"
  header.sig = (uint32_t)sig;
  header.tid = t->tid;
  memcpy(header.comm, t->comm, 16);
  if (!core_append(file, &file_offset, &header, sizeof(header))) {
    truncated = true;
    goto out;
  }

  // 2. Write Register State
  if (!core_append(file, &file_offset, regs, sizeof(struct registers))) {
    truncated = true;
    goto out;
  }

  // 3. Write Memory Regions
  // Store compact page records sequentially. Never use virtual addresses as
  // ramfs offsets: high addresses overflow its 32-bit growth calculation.
  dump_vma_recursive(t->mm->vmas.root, file, t->cr3, &file_offset, &truncated);

out:
  vfs_close(file);
  if (truncated)
    kprintf("%s", ("[CORE] Dump truncated at 4 MiB\n"));
  kprintf("%s", ("[CORE] Dump complete.\n"));
}
