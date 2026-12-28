#include "process_internal.h"
#define TSC_PROBES_ENABLE

void process_copy_to_user(struct process_stack_writer *writer,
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

// Inline assembly to perform sysret transition.
// Note: sysret loads CS from STAR MSR and SS from STAR MSR + 8.
// We must clear unnecessary registers to prevent info leaks.
// Set `proc_dump` on the kernel cmdline to re-enable the exec hexdumps below.
// They cost ~10us per serial character (~1ms+ per exec) and sit inside the
// execve_stack probe, so they are off by default. Follows the existing
// `strstr(kernel_boot_cmdline, ...)` pattern used for vfs_selftest/tlb_bench.
bool proc_dump_enabled(void) {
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
#define ELF_PIE_BASE 0x0000000000400000ULL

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

/* ── Exec metadata cache ────────────────────────────────────────────────────
 * Parsed headers, the program-header table and the PT_INTERP name of recently
 * loaded images.  A repeat launch of the same file skips those reads.  An entry
 * matches on node pointer, length and mtime.  While cached, an entry holds a
 * reference to its node, so the pointer cannot be reused for another file.
 * A slot is published (valid) only after its filler finishes, and a slot in use
 * (users > 0) is never evicted. */
#define ELF_META_SLOTS 32

static struct elf_meta_entry elf_meta[ELF_META_SLOTS];
static uint64_t elf_meta_clock;
spinlock_t elf_meta_lock = SPINLOCK_INIT;

/* Returns a pinned slot.  On a hit *hit is true and the slot is valid.  On a
 * miss the slot is claimed for filling and stays invalid until
 * elf_meta_close().  Returns NULL when every slot is pinned; the load then runs
 * uncached. */
struct elf_meta_entry *elf_meta_open(vfs_node_t *file, bool *hit) {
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
bool do_elf_load_body(vfs_node_t *file, uint64_t *pml4,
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
  if (!meta_hit) {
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
          load_layout.seg_end;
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
