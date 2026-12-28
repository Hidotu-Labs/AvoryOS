#include "process_internal.h"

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

static void elf_meta_close(struct elf_meta_entry *e) {
  if (!e)
    return;
  spinlock_acquire(&elf_meta_lock);
  e->valid = e->complete;
  e->users--;
  spinlock_release(&elf_meta_lock);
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
      uint64_t phys = vmm_vdso32_phys;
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
  // pairs) Auxv entries (19 real pairs + 1 NULL pair, AT_SYSINFO for i386)
  size_t auxv_pairs = elf_info ? 20 + compat32 : 1;
  size_t stack_entry_count =
      1 + (size_t)argc + 1 + (size_t)envc + 1 + auxv_pairs * 2;
  size_t pointer_bytes = stack_entry_count * (compat32 ? sizeof(uint32_t) : sizeof(uint64_t));

  // 3. Layout the areas from high to low address:
  // [stack_top]
  // Strings Area (aligned)
  // Pointers/Auxv Area (aligned)
  // [final_sp]

  /* Start up to 8 KiB below the top, as Linux does. With one fixed address a
   * program whose stack happens to conflict with its other data in the CPU's
   * caches is slow on every run. */
  struct {
    uint8_t at_random[16];
    uint32_t stack_shift;
  } rnd;
  csprng_get_bytes(&rnd, sizeof(rnd));
  uint64_t string_area_top = stack_top - (rnd.stack_shift % 8192 & ~0xFU);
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

  // AT_RANDOM data (16 bytes): libc derives its stack and pointer guards from it
  current_string = (current_string + 15) & ~15ULL;
  uint64_t at_random_addr = current_string;
  process_copy_to_user(&writer, current_string, rnd.at_random, 16);
  current_string += 16;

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
    stack_entries[idx++] = AT_HWCAP2;
    stack_entries[idx++] = cpu_has_fsgsbase_fast() ? HWCAP2_FSGSBASE : 0;
    stack_entries[idx++] = AT_CLKTCK;
    stack_entries[idx++] = 100;
    if (compat32) {
      /* glibc jumps here for system calls whenever it is given a vDSO. */
      stack_entries[idx++] = AT_SYSINFO;
      stack_entries[idx++] = ELF32_SIGRETURN_PAGE + vmm_vdso32_entry;
    }
    stack_entries[idx++] = AT_SYSINFO_EHDR;
    stack_entries[idx++] = compat32 ? ELF32_SIGRETURN_PAGE : VDSO_USER_BASE;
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
    current_thread->files->fds[0] = console_node;
    current_thread->files->fds[1] = console_node;
    current_thread->files->fds[2] = console_node;
    current_thread->files->next_fd = 3;
    current_thread->files->max_fd = 3;
    current_thread->files->fd_offsets[0] = 0;
    current_thread->files->fd_offsets[1] = 0;
    current_thread->files->fd_offsets[2] = 0;
    current_thread->files->fd_flags[0] = 0;
    current_thread->files->fd_flags[1] = 1;
    current_thread->files->fd_flags[2] = 1;
    fd_path_set(current_thread, 0, "/dev/console");
    fd_path_dup(current_thread, 1, 0);
    fd_path_dup(current_thread, 2, 0);

    for (uint32_t i = 3; i < thread_fd_capacity(current_thread); i++) {
      current_thread->files->fds[i] = NULL;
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
