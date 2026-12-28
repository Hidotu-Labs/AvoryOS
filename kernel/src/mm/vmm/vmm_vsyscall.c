#include "vmm_fault_internal.h"

void vmm_map_signal_trampoline(uint64_t *pml4) {
  extern uint64_t signal_trampoline_phys;
  if (signal_trampoline_phys == 0)
    return;
  vmm_map_page(pml4, 0x00007FFFFFFFF000ULL, signal_trampoline_phys,
               PAGE_FLAG_USER);
}

// ─────────────────────────────────────────────────────────────────────────────
// vsyscall page — mapped at 0xFFFFFFFFFF600000 in every user process.
// Linux maps this fixed page so glibc/JVM can call gettimeofday, time, and
// getcpu without a full syscall.  HotSpot specifically hard-codes a read/call
// to 0xFFFFFFFFFF600800 (getcpu) to determine the CPU number for TLAB
// allocation.  Without this mapping the JVM crashes with SIGSEGV.
// ─────────────────────────────────────────────────────────────────────────────
#define VSYSCALL_BASE 0xFFFFFFFFFF600000ULL

enum vsyscall_mode_t {
  VSYSCALL_EMULATE = 0,
  VSYSCALL_NONE = 1,
  VSYSCALL_NATIVE = 2,
};

uint64_t vmm_vdso_phys, vmm_vdso32_phys;
uint32_t vmm_vdso32_entry;
static enum vsyscall_mode_t vsyscall_mode = VSYSCALL_EMULATE;

static bool cmdline_tok_eq(const char *tok, size_t tok_len, const char *lit) {
  size_t i = 0;
  while (i < tok_len && lit[i] != '\0' && tok[i] == lit[i])
    i++;
  return i == tok_len && lit[i] == '\0';
}

static enum vsyscall_mode_t vsyscall_parse_cmdline(const char *cmdline) {
  enum vsyscall_mode_t mode = VSYSCALL_EMULATE;
  if (!cmdline)
    return mode;
  const char *p = cmdline;
  while (*p) {
    while (*p == ' ' || *p == '\t' || *p == '\n')
      p++;
    if (!*p)
      break;
    const char *start = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\n')
      p++;
    size_t len = (size_t)(p - start);
    if (cmdline_tok_eq(start, len, "vsyscall=none"))
      mode = VSYSCALL_NONE;
    else if (cmdline_tok_eq(start, len, "vsyscall=native"))
      mode = VSYSCALL_NATIVE;
    else if (cmdline_tok_eq(start, len, "vsyscall=emulate"))
      mode = VSYSCALL_EMULATE;
  }
  return mode;
}

#define VDSO_DATA_OFFSET 0xE00 /* also in vdso.c and vdso32.c */

void vmm_update_vdso_data(void) {
  if (vmm_vdso_phys == 0)
    return;

  extern uint64_t tsc_get_freq_khz(void);
  extern uint64_t lapic_timer_get_boot_tsc(void);
  extern uint64_t lapic_timer_get_boot_mono_ns(void);
  extern uint64_t rtc_get_boot_timestamp(void);

  uint64_t khz = tsc_get_freq_khz();
  uint64_t boot_tsc = lapic_timer_get_boot_tsc();
  /* The base the kernel adds to (tsc - boot_tsc), not the current time. Using
   * lapic_timer_get_ns() here counted the time elapsed before this call twice,
   * so vDSO CLOCK_MONOTONIC/REALTIME ran ahead of the syscall clock, DRM flip
   * timestamps and every kernel deadline by however late in boot the vDSO
   * page was built: absolute timerfd/clock_nanosleep deadlines fired that
   * much late and compositors saw presentation times as stale. */
  uint64_t boot_mono_ns = lapic_timer_get_boot_mono_ns();
  uint64_t boot_sec = rtc_get_boot_timestamp();
  uint64_t tsc_hz = khz * 1000ULL;

  uint32_t sec_shift = 20;
  uint64_t sec_mult = 0;
  uint64_t mult_rem_ns = 0;
  uint64_t mult_rem_us = 0;

  if (tsc_hz > 0) {
    __uint128_t num = ((__uint128_t)1 << (64 + sec_shift));
    sec_mult = (uint64_t)(num / tsc_hz) + 1;
    mult_rem_ns = (1000000000ULL << 32) / tsc_hz;
    mult_rem_us = (1000000ULL << 32) / tsc_hz;
  }

  extern bool cpu_has_rdpid(void);
  extern bool cpu_has_rdtscp(void);
  uint64_t getcpu_mode = cpu_has_rdpid() ? 2ULL : (cpu_has_rdtscp() ? 1ULL : 0ULL);

  const uint64_t data[] = {
      boot_tsc,
      khz,
      boot_sec,
      tsc_hz,
      sec_mult,
      sec_shift,
      mult_rem_ns,
      mult_rem_us,
      getcpu_mode,
      boot_mono_ns,
      boot_mono_ns / 1000000000ULL,
      boot_mono_ns % 1000000000ULL,
  };
  memcpy((uint8_t *)PHYS_TO_VIRT(vmm_vdso_phys) + VDSO_DATA_OFFSET, data,
         sizeof(data));
  if (vmm_vdso32_phys)
    memcpy((uint8_t *)PHYS_TO_VIRT(vmm_vdso32_phys) + VDSO_DATA_OFFSET, data,
           sizeof(data));
}

/* A zeroed page that starts with a vDSO image, or 0. */
static uint64_t vdso_page_create(const uint8_t *blob, size_t len) {
  void *page = pmm_alloc_page();
  if (!page)
    return 0;
  /* Mappings of this frame are not counted. With a plain count of 1, one
   * munmap or swap-out freed code that every other process still runs. */
  pmm_pin_forever(page);
  uint8_t *v = (uint8_t *)PHYS_TO_VIRT(page);
  memset(v, 0, PAGE_SIZE);
  memcpy(v, blob, len < VDSO_DATA_OFFSET ? len : VDSO_DATA_OFFSET);
  return (uint64_t)page;
}

void vmm_init_vsyscall_page(void) {
  vsyscall_mode = vsyscall_parse_cmdline(kernel_boot_cmdline);
  if (vmm_vdso_phys != 0)
    return; // already done

  size_t blob_len = (size_t)(vdso_blob_end - vdso_blob_start);
  vmm_vdso_phys = vdso_page_create(vdso_blob_start, blob_len);
  if (!vmm_vdso_phys)
    return;
  uint8_t *v = (uint8_t *)PHYS_TO_VIRT(vmm_vdso_phys);

  /* The vDSO lives on one page and 0xE00+ holds the data area, so a section
   * header table past the copied blob would point at clobbered bytes or off
   * the mapping. Userspace (NVIDIA libGL scanning for SHT_NOTE) walks it, so
   * drop it unless it fits; PT_LOAD/PT_DYNAMIC are all loaders need. */
  if (blob_len >= 64 && v[0] == 0x7F && v[1] == 'E' && v[2] == 'L' && v[3] == 'F') {
    uint64_t shoff;
    uint16_t shentsize, shnum;
    memcpy(&shoff, v + 0x28, 8);
    memcpy(&shentsize, v + 0x3A, 2);
    memcpy(&shnum, v + 0x3C, 2);
    if (shoff + (uint64_t)shentsize * shnum > VDSO_DATA_OFFSET) {
      memset(v + 0x28, 0, 8);  /* e_shoff */
      memset(v + 0x3A, 0, 6);  /* e_shentsize, e_shnum, e_shstrndx */
    }
  }

  /* 32-bit programs map this page at ELF32_SIGRETURN_PAGE. The same section
   * header rule applies; the linker script limits the code itself. */
  size_t blob32_len = (size_t)(vdso32_blob_end - vdso32_blob_start);
  vmm_vdso32_phys = vdso_page_create(vdso32_blob_start, blob32_len);
  if (vmm_vdso32_phys) {
    v = (uint8_t *)PHYS_TO_VIRT(vmm_vdso32_phys);
    Elf32_Ehdr *ehdr = (Elf32_Ehdr *)v;
    vmm_vdso32_entry = ehdr->e_entry; /* __kernel_vsyscall */
    if (blob32_len > VDSO_DATA_OFFSET) {
      ehdr->e_shoff = 0;
      ehdr->e_shentsize = ehdr->e_shnum = ehdr->e_shstrndx = 0;
    }
    /* i386 fallback restorers live on this read-only executable shared page,
     * never on an executable user stack. Legacy sigreturn pops the signal
     * argument before entering the kernel; rt_sigreturn does not. */
    static const uint8_t compat_return[] = {0x58, 0xb8, 119, 0, 0, 0, 0xcd, 0x80};
    static const uint8_t compat_rt_return[] = {0xb8, 173, 0, 0, 0, 0xcd, 0x80};
    memcpy(v + (ELF32_SIGRETURN & 0xFFF), compat_return, sizeof(compat_return));
    memcpy(v + (ELF32_RT_SIGRETURN & 0xFFF), compat_rt_return,
           sizeof(compat_rt_return));
  }

  vmm_update_vdso_data();
}

void vmm_map_vsyscall_page(uint64_t *pml4) {
  if (vmm_vdso_phys == 0)
    return;
  if (vsyscall_mode == VSYSCALL_NATIVE) {
    // Only map the fixed legacy vsyscall page when explicitly opted in.
    vmm_map_page(pml4, VSYSCALL_BASE, vmm_vdso_phys, PAGE_FLAG_USER);
  }
  // Always map the standard ELF vDSO page (0x700000000000) for musl/glibc.
  vmm_map_page(pml4, VDSO_USER_BASE, vmm_vdso_phys, PAGE_FLAG_USER);
}

static inline bool vsyscall_user_range_ok(uint64_t ptr, size_t len) {
  return ptr != 0 && len <= 0x0000800000000000ULL &&
         ptr <= 0x0000800000000000ULL - len;
}

bool vmm_emulate_vsyscall(uint64_t fault_addr, struct registers *regs) {
  if (!regs || vsyscall_mode != VSYSCALL_EMULATE)
    return false;
  if ((regs->cs & 3) != 3 || regs->cs != 0x33)
    return false;
  if ((regs->err_code & 0x10ULL) == 0 || regs->rip != fault_addr)
    return false;

  uint32_t nr = 0;
  switch (fault_addr) {
  case VSYSCALL_BASE + 0x000:
    nr = SYS_GETTIMEOFDAY;
    break;
  case VSYSCALL_BASE + 0x400:
    nr = SYS_TIME;
    break;
  case VSYSCALL_BASE + 0x800:
    nr = SYS_GETCPU;
    break;
  default:
    return false;
  }

  uint64_t ret_addr = 0;
  if (!vsyscall_user_range_ok(regs->rsp, sizeof(ret_addr)) ||
      copy_from_user(&ret_addr, (const void *)regs->rsp, sizeof(ret_addr)) != 0 ||
      ret_addr >= 0x0000800000000000ULL) {
    return false;
  }

  struct thread *cur = sched_get_current();
  if (cur && seccomp_mode(cur) != 0) {
    struct syscall_regs sc_regs;
    memset(&sc_regs, 0, sizeof(sc_regs));
    sc_regs.rdi = regs->rdi;
    sc_regs.rsi = regs->rsi;
    sc_regs.rdx = regs->rdx;
    sc_regs.rax = nr;
    sc_regs.rip = regs->rip;
    sc_regs.rsp = regs->rsp;
    sc_regs.rflags = regs->rflags;
    sc_regs.user_cs = regs->cs;
    uint64_t args[6] = {regs->rdi, regs->rsi, regs->rdx, 0, 0, 0};
    if (!seccomp_syscall(cur, &sc_regs, nr, 0xC000003EU /* AUDIT_ARCH_X86_64 */,
                         args)) {
      regs->rax = sc_regs.rax;
      regs->rip = ret_addr;
      regs->rsp += 8;
      return true;
    }
  }

  uint64_t ret = 0;
  if (nr == SYS_GETTIMEOFDAY) {
    uint64_t tv_ptr = regs->rdi;
    if (tv_ptr != 0) {
      if (!vsyscall_user_range_ok(tv_ptr, 16)) {
        ret = (uint64_t)-14;
      } else {
        uint64_t ns = lapic_timer_get_ns();
        uint64_t tv[2];
        tv[0] = rtc_get_boot_timestamp() + (ns / 1000000000ULL);
        tv[1] = (ns % 1000000000ULL) / 1000ULL;
        ret = copy_to_user((void *)tv_ptr, tv, sizeof(tv)) ? (uint64_t)-14 : 0;
      }
    }
  } else if (nr == SYS_TIME) {
    uint64_t tloc_ptr = regs->rdi;
    uint64_t sec = rtc_get_boot_timestamp() + (lapic_timer_get_ns() / 1000000000ULL);
    if (tloc_ptr != 0) {
      if (!vsyscall_user_range_ok(tloc_ptr, sizeof(sec)) ||
          copy_to_user((void *)tloc_ptr, &sec, sizeof(sec)) != 0) {
        ret = (uint64_t)-14;
      } else {
        ret = sec;
      }
    } else {
      ret = sec;
    }
  } else {
    /* SYS_GETCPU */
    struct cpu_info *ci = cpu_get_current();
    uint32_t cpu_id = ci ? ci->cpu_id : 0;
    uint32_t node = (uint32_t)numa_cpu_to_node(cpu_id);
    if (regs->rdi != 0 && (!vsyscall_user_range_ok(regs->rdi, sizeof(cpu_id)) ||
                           copy_to_user((void *)regs->rdi, &cpu_id, sizeof(cpu_id)) != 0)) {
      ret = (uint64_t)-14;
    } else if (regs->rsi != 0 && (!vsyscall_user_range_ok(regs->rsi, sizeof(node)) ||
                                  copy_to_user((void *)regs->rsi, &node, sizeof(node)) != 0)) {
      ret = (uint64_t)-14;
    } else {
      ret = 0;
    }
  }

  regs->rax = ret;
  regs->rip = ret_addr;
  regs->rsp += 8;
  return true;
}
