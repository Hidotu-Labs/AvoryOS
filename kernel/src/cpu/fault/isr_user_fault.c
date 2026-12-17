#include <ascension/cpu/isr.h>
#include "../isr/isr_internal.h"
#include "../../console/klog.h"
#include <ascension/mm/pmm.h>
#include <ascension/mm/vma.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/socket/socket.h>
#include <ascension/syscalls/syscall.h>
#include "../../apic/lapic_timer.h"
#include <ascension/fault/fault.h>
#include <ascension/cpu/features.h>
#include <ascension/cpu/ktrack.h>

static void klog_print_yes_no(const char *name, bool value) {
  kprintf("%s", (name));
  kprintf("%s", (value ? "=1 " : "=0 "));
}

static void klog_rflags_decoded(uint64_t rflags) {
  kprintf("%s", ("RFLAGS: "));
  kprintf("0x%016llX", (unsigned long long)(rflags));
  kprintf("%s", ("\n  [ "));
  klog_print_yes_no("CF", (rflags >> 0) & 1);
  klog_print_yes_no("PF", (rflags >> 2) & 1);
  klog_print_yes_no("AF", (rflags >> 4) & 1);
  klog_print_yes_no("ZF", (rflags >> 6) & 1);
  klog_print_yes_no("SF", (rflags >> 7) & 1);
  klog_print_yes_no("TF", (rflags >> 8) & 1);
  klog_print_yes_no("IF", (rflags >> 9) & 1);
  klog_print_yes_no("DF", (rflags >> 10) & 1);
  klog_print_yes_no("OF", (rflags >> 11) & 1);
  kprintf("%s", ("IOPL="));
  kprintf("%llu", (unsigned long long)((rflags >> 12) & 0x3));
  kprintf("%s", (" "));
  klog_print_yes_no("NT", (rflags >> 14) & 1);
  klog_print_yes_no("RF", (rflags >> 16) & 1);
  klog_print_yes_no("VM", (rflags >> 17) & 1);
  klog_print_yes_no("AC", (rflags >> 18) & 1);
  klog_print_yes_no("VIF", (rflags >> 19) & 1);
  klog_print_yes_no("VIP", (rflags >> 20) & 1);
  klog_print_yes_no("ID", (rflags >> 21) & 1);
  kprintf("%s", ("]\n"));
}

/* Translate a user address into a kernel-readable HHDM pointer for the fault
 * report.  The direct map does not necessarily cover every frame a user PTE
 * can name (device memory, stale entries, boot-time holes), and this code runs
 * inside the exception path: dereferencing phys + hhdm unvalidated turns a
 * user fault report into a nested #PF and a triple-fault reset.  Validating
 * the direct-map entry first keeps the report alive. */
static bool klog_user_kaddr(uint64_t *pml4, uint64_t uaddr, uint64_t *kaddr_out) {
    uint64_t phys;

    if (!pml4)
        return false;
    phys = vmm_virt_to_phys(pml4, uaddr);
    if (!phys)
        return false;
    if (!vmm_virt_to_phys(pml4, phys + pmm_get_hhdm_offset()))
        return false;
    *kaddr_out = phys + pmm_get_hhdm_offset();
    return true;
}

/* Resolve runtime addresses to the mapped image and file offset without doing
 * filesystem I/O or faulting in pages from the exception path. */
static void klog_resolve_fault_address(struct thread *current, uint64_t addr) {
    if (addr >= 0xFFFFFFFF80000000ULL) {
        kprintf("%s", (" [kernel-image+"));
        kprintf("0x%016llX", (unsigned long long)(addr - 0xFFFFFFFF80000000ULL));
        kprintf("%s", ("]"));
        return;
    }
    if (addr >= 0x0000800000000000ULL) {
        kprintf("%s", (" [non-canonical]"));
        return;
    }
    if (!current || !current->mm)
        return;

    struct vma *v = vma_find(&current->mm->vmas, addr);
    if (!v) {
        kprintf("%s", (" [no VMA]"));
        return;
    }
    kprintf("%s", (" ["));
    if (v->file_node) {
        vfs_node_t *node = (vfs_node_t *)v->file_node;
        kprintf("%s", (node->name[0] ? node->name : "file"));
        kprintf("%s", ("+file-offset="));
        kprintf("0x%016llX", (unsigned long long)(v->offset + (addr - v->start)));
    } else {
        kprintf("%s", ("anonymous+"));
        kprintf("0x%016llX", (unsigned long long)(addr - v->start));
    }
    kprintf("%s", (", vma=")); kprintf("0x%016llX", (unsigned long long)(v->start)); kprintf("%s", ("-"));
    kprintf("0x%016llX", (unsigned long long)(v->end)); kprintf("%s", (", prot=")); kprintf("0x%016llX", (unsigned long long)(v->prot));
    kprintf("%s", (", flags=")); kprintf("0x%016llX", (unsigned long long)(v->flags)); kprintf("%s", ("]"));
}

static void klog_page_fault_bits(uint64_t err) {
    kprintf("%s", ("  Page-fault bits: "));
    kprintf("%s", ((err & 1) ? "P=protection " : "P=not-present "));
    kprintf("%s", ((err & 2) ? "W=write " : "W=read "));
    kprintf("%s", ((err & 4) ? "U=user " : "U=supervisor "));
    if (err & 8) kprintf("%s", ("RSVD=1 "));
    if (err & 16) kprintf("%s", ("I=instruction-fetch "));
    if (err & 32) kprintf("%s", ("PK=1 "));
    if (err & 64) kprintf("%s", ("SS=1 "));
    if (err & 128) kprintf("%s", ("SGX=1 "));
    kprintf("%s", ("\n"));
}

static void klog_dump_ptr(struct thread *current, const char *reg_name,
                          uint64_t val) {
    if (val < 0x10000) return; // likely small constant or null
    if (val >= 0x0000800000000000ULL && val < 0xFFFF800000000000ULL) {
        kprintf("%s", ("  *")); kprintf("%s", (reg_name)); kprintf("%s", (" ("));
        kprintf("0x%016llX", (unsigned long long)(val)); kprintf("%s", ("): <non-canonical pointer>\n"));
        return;
    }
    if (val >= 0xFFFF800000000000ULL) {
        kprintf("%s", ("  *")); kprintf("%s", (reg_name)); kprintf("%s", (" ("));
        kprintf("0x%016llX", (unsigned long long)(val)); kprintf("%s", ("): "));
        klog_resolve_fault_address(current, val);
        kprintf("%s", (" <not dereferenced>\n"));
        return;
    }
    
    uint64_t *pml4 = vmm_get_active_pml4();
    uint64_t hhdm_addr;
    if (klog_user_kaddr(pml4, val, &hhdm_addr)) {
        kprintf("%s", ("  *")); kprintf("%s", (reg_name)); kprintf("%s", (" (")); kprintf("0x%016llX", (unsigned long long)(val)); kprintf("%s", ("): "));
        klog_resolve_fault_address(current, val);
        kprintf("%s", (" "));
        // Dump 32 bytes or until page boundary
        uint64_t offset_in_page = val & 0xFFF;
        uint32_t to_dump = 32;
        if (offset_in_page + to_dump > 0x1000) to_dump = 0x1000 - offset_in_page;
        
        uint8_t *ptr = (uint8_t*)hhdm_addr;
        const char *_h = "0123456789ABCDEF";
        for (uint32_t i = 0; i < to_dump; i++) {
            kprintf("%c", (_h[(ptr[i] >> 4) & 0xF]));
            kprintf("%c", (_h[ptr[i] & 0xF]));
            kprintf("%c", (' '));
        }
        kprintf("%s", ("\n"));
    } else {
        kprintf("%s", ("  *")); kprintf("%s", (reg_name)); kprintf("%s", (" (")); kprintf("0x%016llX", (unsigned long long)(val));
        kprintf("%s", ("): <user address not backed by a readable frame>\n"));
  }
}

/* GLib fatal errors often reach #BP only after their original arguments have
 * been copied into a GError on the user stack. Recover the formatted UUID
 * diagnostic from a bounded set of stack locals/registers so the fault log
 * can show the offending value without a broad process-memory scan. */
static bool klog_user_read_u64(uint64_t *pml4, uint64_t addr, uint64_t *out) {
  if ((addr & 0xFFF) <= 0xFF8) {
    uint64_t kaddr;
    if (!klog_user_kaddr(pml4, addr, &kaddr))
      return false;
    *out = *(uint64_t *)kaddr;
    return true;
  }
  uint64_t value = 0;
  for (uint32_t i = 0; i < sizeof(value); i++) {
    uint64_t kaddr;
    if (addr > UINT64_MAX - i ||
        !klog_user_kaddr(pml4, addr + i, &kaddr))
      return false;
    value |= (uint64_t)*(uint8_t *)kaddr << (i * 8);
  }
  *out = value;
  return true;
}

static bool klog_is_uuid_error_message(uint64_t *pml4, uint64_t addr) {
  static const char prefix[] = "Invalid UUID string '";
  if (addr < 0x10000 || addr >= 0x0000800000000000ULL)
    return false;
  for (uint32_t i = 0; i < sizeof(prefix) - 1; i++) {
    uint64_t kaddr;
    if (addr > UINT64_MAX - i ||
        !klog_user_kaddr(pml4, addr + i, &kaddr) ||
        *(uint8_t *)kaddr != (uint8_t)prefix[i])
      return false;
  }
  return true;
}

static bool klog_is_uuid_error_format(uint64_t *pml4, uint64_t addr) {
  static const char format[] = "Invalid UUID string '%s'";
  for (uint32_t i = 0; i < sizeof(format) - 1; i++) {
    uint64_t kaddr;
    if (addr > UINT64_MAX - i ||
        !klog_user_kaddr(pml4, addr + i, &kaddr) ||
        *(uint8_t *)kaddr != (uint8_t)format[i])
      return false;
  }
  return true;
}

static void klog_uuid_fault_value(struct registers *regs) {
  uint64_t *pml4 = vmm_get_active_pml4();
  uint64_t candidates[16] = {
      regs->rax, regs->rbx, regs->rcx, regs->rdx,
      regs->rsi, regs->rdi, regs->rbp, regs->r8,
      regs->r9, regs->r10, regs->r11, regs->r12,
      regs->r13, regs->r14, regs->r15, 0};
  uint64_t message = 0;
  bool uuid_fatal = false;

  /* In the observed GLib path, UDisks passes this literal as the format
   * string, preceded by its log-domain string in the same read-only segment. */
  for (uint32_t i = 0; i < 15 && !uuid_fatal; i++) {
    if (candidates[i] < 0x10000 ||
        candidates[i] >= 0x0000800000000000ULL)
      continue;
    for (uint32_t off = 0; off < 16; off++) {
      uint64_t addr = candidates[i] + off, kaddr;
      if (addr < candidates[i] || !klog_user_kaddr(pml4, addr, &kaddr))
        break;
      if (*(uint8_t *)kaddr == 'I' &&
          klog_is_uuid_error_format(pml4, addr)) {
        uuid_fatal = true;
        break;
      }
    }
  }
  if (!uuid_fatal)
    return;

  for (uint32_t i = 0; i < 16 && !message; i++) {
    uint64_t candidate = candidates[i];
    if (klog_is_uuid_error_message(pml4, candidate)) {
      message = candidate;
      break;
    }
    uint64_t message_ptr = 0;
    /* GError layout: domain (4), code (4), message pointer (8). */
    if (candidate >= 0x10000 && candidate < 0x0000800000000000ULL &&
        candidate <= UINT64_MAX - 8 &&
        klog_user_read_u64(pml4, candidate + 8, &message_ptr) &&
        klog_is_uuid_error_message(pml4, message_ptr))
      message = message_ptr;
  }

  /* The UDisks logger keeps its GError local in the caller frame. Scan only
   * the first 1 KiB of the interrupted stack for that local pointer. */
  for (uint32_t i = 0; i < 128 && !message; i++) {
    uint64_t slot = regs->rsp + (uint64_t)i * sizeof(uint64_t);
    uint64_t candidate = 0, message_ptr = 0;
    if (slot < regs->rsp ||
        !klog_user_read_u64(pml4, slot, &candidate))
      break;
    if (klog_is_uuid_error_message(pml4, candidate)) {
      message = candidate;
      break;
    }
    if (candidate >= 0x10000 && candidate < 0x0000800000000000ULL &&
        candidate <= UINT64_MAX - 8 &&
        klog_user_read_u64(pml4, candidate + 8, &message_ptr) &&
        klog_is_uuid_error_message(pml4, message_ptr))
      message = message_ptr;
  }

  kprintf("%s", ("  UUID value: "));
  if (!message) {
    kprintf("%s", ("<not recoverable from saved registers/stack>\n"));
    return;
  }

  static const char prefix[] = "Invalid UUID string '";
  for (uint32_t i = 0; i < sizeof(prefix) - 1; i++) {
    uint64_t kaddr;
    if (!klog_user_kaddr(pml4, message + i, &kaddr)) {
      kprintf("%s", ("<unreadable>\n"));
      return;
    }
  }
  bool closed = false;
  for (uint32_t i = sizeof(prefix) - 1; i < 128; i++) {
    uint64_t kaddr;
    if (message > UINT64_MAX - i ||
        !klog_user_kaddr(pml4, message + i, &kaddr))
      break;
    uint8_t ch = *(uint8_t *)kaddr;
    if (ch == '\'') {
      closed = true;
      break;
    }
    if (ch == 0)
      break;
    if (ch < 0x20 || ch > 0x7e) {
      kprintf("%c", ('?'));
      continue;
    }
    kprintf("%c", ((char)ch));
  }
  if (!closed)
    kprintf("%s", ("<truncated>"));
  kprintf("%s", ("\n"));
}

static const char *get_signal_name(int sig) {
  switch (sig) {
    case 1: return "SIGHUP";
    case 2: return "SIGINT";
    case 3: return "SIGQUIT";
    case 4: return "SIGILL";
    case 5: return "SIGTRAP";
    case 6: return "SIGABRT";
    case 7: return "SIGBUS";
    case 8: return "SIGFPE";
    case 9: return "SIGKILL";
    case 10: return "SIGUSR1";
    case 11: return "SIGSEGV";
    case 12: return "SIGUSR2";
    case 13: return "SIGPIPE";
    case 14: return "SIGALRM";
    case 15: return "SIGTERM";
    case 16: return "SIGSTKFLT";
    case 31: return "SIGSYS";
    default: return "UNKNOWN";
  }
}

static const char *thread_state_name(thread_state_t state) {
  switch (state) {
    case THREAD_RUNNING: return "RUNNING";
    case THREAD_READY:   return "READY";
    case THREAD_BLOCKED: return "BLOCKED";
    case THREAD_SLEEPING: return "SLEEPING";
    case THREAD_DEAD:    return "DEAD";
    case THREAD_ZOMBIE:  return "ZOMBIE";
    default:             return "?";
  }
}

static volatile uint32_t user_fault_detail_count;

/* Serializes the multi-line fault dumps. Concurrent faults from several
 * threads (llvmpipe workers, JVM GC threads) otherwise interleave klog
 * fragments into unreadable soup. try_acquire only: kfence-style, never
 * block in the fault path — losers skip logging but still queue delivery
 * and record /dev/faults. */
/* This is a try-only diagnostic gate, never a blocking raw lock. Preserve
 * the caller's interrupt state: masking IRQs across the entire dump delays
 * TLB acknowledgements for hundreds of milliseconds during a userspace
 * abort. A preempted reporter is safe because contenders simply skip it. */
static rawspinlock_t user_fault_log_lock = RAWSPINLOCK_INIT;

/* ── Fault-address VMA neighborhood diagnostics ──────────────────────────
 * A bare "[no VMA]" on CR2/RSP cannot tell a genuine stack overflow from a
 * truncated mapping, so snapshot the surrounding VMAs while holding mm->lock
 * and print after releasing it (klog can take console locks). */
static void isr_print_vma_snapshot(const char *label,
                                   const struct vma_snapshot *s) {
  kprintf("%s", ("  "));
  kprintf("%s", (label));
  kprintf("%s", (": "));
  if (!s || !s->valid) {
    kprintf("%s", ("<none>\n"));
    return;
  }
  kprintf("0x%016llX", (unsigned long long)(s->start));
  kprintf("%s", (" - "));
  kprintf("0x%016llX", (unsigned long long)(s->end));
  kprintf("%s", (" ("));
  kprintf("%llu", (unsigned long long)(s->end - s->start));
  kprintf("%s", (" bytes, "));
  kprintf("%s", ((s->prot & 0x1) ? "r" : "-"));
  kprintf("%s", ((s->prot & 0x2) ? "w" : "-"));
  kprintf("%s", ((s->prot & 0x4) ? "x" : "-"));
  kprintf("%s", (","));
  if (s->flags & 0x01)
    kprintf("%s", ("shared,"));
  if (s->flags & 0x02)
    kprintf("%s", ("private,"));
  if (s->flags & 0x20)
    kprintf("%s", ("anon,"));
  if (s->flags & MAP_GROWSDOWN)
    kprintf("%s", ("GROWSDOWN,"));
  if (s->flags & MAP_STACK)
    kprintf("%s", ("STACK,"));
  if (s->flags & 0x100000000ULL)
    kprintf("%s", ("SYSV_SHM,"));
  if (s->flags & 0x200000000ULL)
    kprintf("%s", ("HUGEPAGE,"));
  if (s->flags & 0x400000000ULL)
    kprintf("%s", ("PAGECACHE,"));
  kprintf("%s", ("flags="));
  kprintf("0x%016llX", (unsigned long long)(s->flags));
  if (s->fd != -1) {
    kprintf("%s", (" fd="));
    kprintf("%llu", (unsigned long long)((uint64_t)s->fd));
    kprintf("%s", (" off="));
    kprintf("0x%016llX", (unsigned long long)(s->offset));
  }
  kprintf("%s", (")\n"));
}

static void isr_report_vma_neighborhood(struct thread *current, uint64_t addr,
                                        uint64_t rsp) {
  struct vma_snapshot fault_prev, fault_hit, fault_next;
  struct vma_snapshot rsp_prev, rsp_hit, rsp_next;
#define ISR_STACK_SURVEY_CAP 32
  struct vma_snapshot stacks[ISR_STACK_SURVEY_CAP];
  bool stack_guarded[ISR_STACK_SURVEY_CAP];
  uint64_t stack_guard_size[ISR_STACK_SURVEY_CAP];
  int stack_total = 0;
  int stack_shown = 0;
  bool have_grow = false;
  uint64_t grow_start = 0;

  fault_prev.valid = fault_hit.valid = fault_next.valid = false;
  rsp_prev.valid = rsp_hit.valid = rsp_next.valid = false;

  if (!current->mm)
    goto print;
  /* Never block in the fault path: the fault may have interrupted code that
   * already holds mm->lock (e.g. a nested fault during copy_to_user). */
  if (!spinlock_try_acquire(&current->mm->lock))
    goto print_locked_busy;
  vma_snapshot_neighbors(&current->mm->vmas, addr, &fault_prev, &fault_hit,
                         &fault_next);
  if (rsp != addr)
    vma_snapshot_neighbors(&current->mm->vmas, rsp, &rsp_prev, &rsp_hit,
                           &rsp_next);
  else {
    rsp_prev = fault_prev;
    rsp_hit = fault_hit;
    rsp_next = fault_next;
  }
  /* Stack-growth eligibility uses the same 8MB window as the fault handler. */
  {
    struct vma *grow =
        vma_find_growdown(&current->mm->vmas, addr, 8 * 1024 * 1024);
    if (grow) {
      have_grow = true;
      grow_start = grow->start;
    }
  }
  /* Survey every pthread stack: size outliers and missing guards explain a
   * marginal overflow (this fault missed by 568B) vs a wild RSP. */
  stack_total = vma_snapshot_stacks(&current->mm->vmas, stacks,
                                    ISR_STACK_SURVEY_CAP);
  stack_shown = stack_total < ISR_STACK_SURVEY_CAP ? stack_total
                                                   : ISR_STACK_SURVEY_CAP;
  for (int i = 0; i < stack_shown; i++) {
    stack_guarded[i] = false;
    stack_guard_size[i] = 0;
    if (!stacks[i].valid || stacks[i].start == 0)
      continue;
    struct vma *g = vma_find(&current->mm->vmas, stacks[i].start - 1);
    if (g && g->prot == 0 && g->end == stacks[i].start) {
      stack_guarded[i] = true;
      stack_guard_size[i] = g->end - g->start;
    }
  }
  spinlock_release(&current->mm->lock);

print:
  kprintf("%s", (KLOG_CLR_CYAN "VMA NEIGHBORHOOD (fault addr):\n" KLOG_CLR_RESET));
  if (!current->mm)
    kprintf("%s", ("  <no mm>\n"));
  isr_print_vma_snapshot("fault-hit ", &fault_hit);
  isr_print_vma_snapshot("fault-prev", &fault_prev);
  isr_print_vma_snapshot("fault-next", &fault_next);
  if (fault_prev.valid && addr >= fault_prev.end) {
    kprintf("%s", ("  fault is "));
    kprintf("%llu", (unsigned long long)(addr - fault_prev.end));
    kprintf("%s", (" bytes above fault-prev end\n"));
  }
  if (fault_next.valid && addr < fault_next.start) {
    kprintf("%s", ("  fault is "));
    kprintf("%llu", (unsigned long long)(fault_next.start - addr));
    kprintf("%s", (" bytes below fault-next start\n"));
  }
  if (have_grow) {
    kprintf("%s", ("  growdown candidate within 8MB at "));
    kprintf("0x%016llX", (unsigned long long)(grow_start));
    kprintf("%s", ("\n"));
  } else {
    kprintf("%s", ("  no GROWSDOWN VMA within 8MB below fault\n"));
  }
  if (rsp != addr) {
    kprintf("%s", (KLOG_CLR_CYAN "VMA NEIGHBORHOOD (RSP):\n" KLOG_CLR_RESET));
    kprintf("%s", ("  RSP="));
    kprintf("0x%016llX", (unsigned long long)(rsp));
    kprintf("%s", (rsp == addr - 8 || rsp == addr + 8 ? " (adjacent to fault: likely push/call)\n" : "\n"));
    isr_print_vma_snapshot("rsp-hit ", &rsp_hit);
    isr_print_vma_snapshot("rsp-prev", &rsp_prev);
    isr_print_vma_snapshot("rsp-next", &rsp_next);
    if (rsp_prev.valid && rsp >= rsp_prev.end) {
      kprintf("%s", ("  RSP is "));
      kprintf("%llu", (unsigned long long)(rsp - rsp_prev.end));
      kprintf("%s", (" bytes above rsp-prev end\n"));
    }
    if (rsp_next.valid && rsp < rsp_next.start) {
      kprintf("%s", ("  RSP is "));
      kprintf("%llu", (unsigned long long)(rsp_next.start - rsp));
      kprintf("%s", (" bytes below rsp-next start\n"));
    }
    if (addr + 8 == rsp || rsp + 8 == addr) {
      kprintf("%s", ("  fault == RSP-8: matches a push/call stack-store fault\n"));
    }
  }
  kprintf("%s", (KLOG_CLR_CYAN "THREAD STACKS (MAP_STACK):\n" KLOG_CLR_RESET));
  if (!current->mm) {
    kprintf("%s", ("  <no mm>\n"));
  } else {
    kprintf("%s", ("  count="));
    kprintf("%llu", (unsigned long long)((uint64_t)stack_total));
    kprintf("%s", ("\n"));
    for (int i = 0; i < stack_shown; i++) {
      if (!stacks[i].valid)
        continue;
      kprintf("%s", ("  ["));
      kprintf("%llu", (unsigned long long)((uint64_t)i));
      kprintf("%s", ("] "));
      kprintf("0x%016llX", (unsigned long long)(stacks[i].start));
      kprintf("%s", (" - "));
      kprintf("0x%016llX", (unsigned long long)(stacks[i].end));
      kprintf("%s", (" ("));
      kprintf("%llu", (unsigned long long)(stacks[i].end - stacks[i].start));
      kprintf("%s", (" bytes) guard="));
      if (stack_guarded[i]) {
        kprintf("%llu", (unsigned long long)(stack_guard_size[i]));
        kprintf("%s", ("B"));
      } else {
        kprintf("%s", ("NONE"));
      }
      if (fault_next.valid && stacks[i].start == fault_next.start &&
          fault_next.valid)
        kprintf("%s", (" <-- fault-next (this thread)"));
      kprintf("%s", ("\n"));
    }
    if (stack_total > stack_shown) {
      kprintf("%s", ("  ... truncated, "));
      kprintf("%llu", (unsigned long long)((uint64_t)(stack_total - stack_shown)));
      kprintf("%s", (" more\n"));
    }
  }
  return;

print_locked_busy:
  kprintf("%s", (KLOG_CLR_CYAN "VMA NEIGHBORHOOD:\n" KLOG_CLR_RESET
            "  <mm->lock busy; skipped>\n"));
}

void isr_report_user_fault(struct registers *regs, int sig,
                           uint64_t addr) {
  struct thread *current = sched_get_current();
  if (current) {
    /* Serialize multi-line dumps; losers still capture/queue/record. */
    bool have_fault_log = rawspinlock_try_acquire(&user_fault_log_lock);
    /* A blocked synchronous SIGSEGV may only be delivered at a later syscall
     * boundary. Keep the exception frame so that deferred delivery and crash
     * reports describe the actual faulting instruction, not that syscall. */
    bool captured_sync_fault = false;
    bool is_sync = (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE);
    if (is_sync &&
        (regs->int_no == 13 || regs->int_no == 14 || regs->int_no == 6 ||
         regs->int_no == 0 || regs->int_no == 16) &&
        !current->fault_regs_valid) {
      current->fault_regs = *regs;
      current->fault_regs_valid = true;
      captured_sync_fault = true;
    }

    /* Synchronous faults cannot make progress while blocked: returning to the
     * faulting RIP just re-faults immediately. Linux force-kills in this
     * case. Without this, a SIGSEGV inside a SIGSEGV handler (e.g. KDE's
     * libKF6Crash handler faulting on null at +0x51C1 while SIGSEGV is
     * blocked via SA_NODEFER==0) re-queues forever and spams:
     *   [SIGNAL] Exception 11 ... comm='systemsettings' ... addr=0x0
     * The same applies to a second sync fault before sigreturn (recursive
     * handler crash): fault_regs_valid is still set from the first fault. */
    if (is_sync && sig >= 1 && sig <= 64) {
      uint64_t sig_bit = (1ULL << (sig - 1));
      bool blocked = (current->signal_mask & sig_bit) != 0;
      /* fault_regs_valid && !captured means a previous sync fault hasn't
       * sigreturned yet. That's only a recursive handler crash if the new
       * fault is at a *different* location: signal_deliver()'s DFL path
       * re-calls isr_report_user_fault() with the same regs for the detailed
       * dump, which must not be mistaken for recursion. */
      bool same_fault = current->fault_regs_valid &&
                        regs->rip == current->fault_regs.rip &&
                        addr == current->fault_addr;
      bool recursive = current->fault_regs_valid && !captured_sync_fault &&
                       !same_fault;
      if (blocked || recursive) {
        if (have_fault_log) {
          kprintf("%s", ("[SIGNAL] Sync fault "));
          kprintf("%llu", (unsigned long long)((uint64_t)sig));
          kprintf("%s", (" ("));
          kprintf("%s", (get_signal_name(sig)));
          kprintf("%s", (blocked ? ") while blocked" : ") recursive in handler"));
          kprintf("%s", (" comm='"));
          kprintf("%s", (current->comm));
          kprintf("%s", ("' tid="));
          kprintf("%llu", (unsigned long long)(current->tid));
          kprintf("%s", (" rip="));
          kprintf("0x%016llX", (unsigned long long)(regs->rip));
          klog_resolve_fault_address(current, regs->rip);
          kprintf("%s", (" addr="));
          kprintf("0x%016llX", (unsigned long long)(addr));
          if (recursive && current->fault_regs_valid) {
            kprintf("%s", (" first_rip="));
            kprintf("0x%016llX", (unsigned long long)(current->fault_regs.rip));
            klog_resolve_fault_address(current, current->fault_regs.rip);
            kprintf("%s", (" first_addr="));
            kprintf("0x%016llX", (unsigned long long)(current->fault_addr));
          }
          kprintf("%s", ("; terminating (handler would loop)\n"));
        }
        fault_log_add(regs, sig, addr);
        current->fault_addr = addr;
        current->fault_code = (uint32_t)regs->err_code;
        current->exit_status = 128 + sig;
        if (have_fault_log)
          rawspinlock_release(&user_fault_log_lock);
        sched_terminate_thread_group(current);
        process_do_exit(128 + sig);
      }
    }

    bool has_custom_handler = false;
    if (sig >= 1 && sig <= 64) {
      void *handler = (void *)current->signal_handlers[sig - 1].sa_handler;
      if (handler != NULL && handler != (void *)1) {
        has_custom_handler = true;
      }
    }

    if (has_custom_handler) {
      if (is_sync && KLOG_VERBOSE) {
        /* Rate-limit: the handler-crash loop used to spam this line
         * thousands of times (same tid/rip/addr). Dedup identical faults
         * and sample the rest. last_report_* is shared with the DFL path
         * so a custom->DFL transition doesn't reset the suppression. */
        if (current->last_report_sig == sig &&
            current->last_report_rip == regs->rip &&
            current->last_report_addr == addr) {
          /* Still queue for delivery below; just don't log again. */
        } else {
          current->last_report_sig = sig;
          current->last_report_rip = regs->rip;
          current->last_report_addr = addr;
          uint32_t seen = __atomic_add_fetch(&user_fault_detail_count, 1,
                                             __ATOMIC_RELAXED);
          if (!have_fault_log) {
            /* Another CPU/thread is dumping; delivery + /dev/faults below
             * still happen, we just don't interleave klog fragments. */
          } else if (seen <= 8 || (seen & 0xFFu) == 0) {
            kprintf("%s", ("[SIGNAL] Exception "));
            kprintf("%llu", (unsigned long long)(sig));
            kprintf("%s", (" ("));
            kprintf("%s", (get_signal_name(sig)));
            kprintf("%s", (") to custom handler comm='"));
            kprintf("%s", (current->comm));
            kprintf("%s", ("' tid="));
            kprintf("%llu", (unsigned long long)(current->tid));
            kprintf("%s", (" rip="));
            kprintf("0x%016llX", (unsigned long long)(regs->rip));
            klog_resolve_fault_address(current, regs->rip);
            kprintf("%s", (" addr="));
            kprintf("0x%016llX", (unsigned long long)(addr));
            kprintf("%s", (" count="));
            kprintf("%llu", (unsigned long long)(seen));
            kprintf("%s", ("\n"));
            /* First few custom-handler faults also get a compact
             * register/stack dump: without it a Qt/QML null-deref
             * (e.g. QV4::MemoryManager) is undebuggable from one line. */
            if (seen <= 4) {
              kprintf("%s", ("  VECTOR: ")); kprintf("%llu", (unsigned long long)(regs->int_no));
              kprintf("%s", ("  ERR: ")); kprintf("0x%016llX", (unsigned long long)(regs->err_code));
              kprintf("%s", ("  CS: ")); kprintf("0x%016llX", (unsigned long long)(regs->cs));
              kprintf("%s", ("\n"));
              if (regs->int_no == 14)
                klog_page_fault_bits(regs->err_code);
              isr_report_vma_neighborhood(current, addr, regs->rsp);
              klog_rflags_decoded(regs->rflags);
              kprintf("%s", ("REGISTERS:\n"));
              kprintf("%s", ("  RAX=")); kprintf("0x%016llX", (unsigned long long)(regs->rax)); kprintf("%s", (" RBX=")); kprintf("0x%016llX", (unsigned long long)(regs->rbx));
              kprintf("%s", (" RCX=")); kprintf("0x%016llX", (unsigned long long)(regs->rcx)); kprintf("%s", (" RDX=")); kprintf("0x%016llX", (unsigned long long)(regs->rdx));
              kprintf("%s", ("\n  RSI=")); kprintf("0x%016llX", (unsigned long long)(regs->rsi)); kprintf("%s", (" RDI=")); kprintf("0x%016llX", (unsigned long long)(regs->rdi));
              kprintf("%s", (" RBP=")); kprintf("0x%016llX", (unsigned long long)(regs->rbp)); kprintf("%s", (" RSP=")); kprintf("0x%016llX", (unsigned long long)(regs->rsp));
              kprintf("%s", ("\n  R8 =")); kprintf("0x%016llX", (unsigned long long)(regs->r8));  kprintf("%s", (" R9 =")); kprintf("0x%016llX", (unsigned long long)(regs->r9));
              kprintf("%s", (" R10=")); kprintf("0x%016llX", (unsigned long long)(regs->r10)); kprintf("%s", (" R11=")); kprintf("0x%016llX", (unsigned long long)(regs->r11));
              kprintf("%s", ("\n  R12=")); kprintf("0x%016llX", (unsigned long long)(regs->r12)); kprintf("%s", (" R13=")); kprintf("0x%016llX", (unsigned long long)(regs->r13));
              kprintf("%s", (" R14=")); kprintf("0x%016llX", (unsigned long long)(regs->r14)); kprintf("%s", (" R15=")); kprintf("0x%016llX", (unsigned long long)(regs->r15));
              kprintf("%s", ("\n"));
              uint64_t *pml4 = vmm_get_active_pml4();
              kprintf("%s", ("CODE AT RIP: "));
              for (int i = -8; i < 24; i++) {
                uint64_t vaddr = regs->rip + i;
                uint64_t kaddr;
                if (klog_user_kaddr(pml4, vaddr, &kaddr)) {
                  uint8_t b = *(uint8_t*)kaddr;
                  if (i == 0) kprintf("%s", (">"));
                  const char *_h = "0123456789ABCDEF";
                  kprintf("%c", (_h[(b >> 4) & 0xF]));
                  kprintf("%c", (_h[b & 0xF]));
                  if (i == 0) kprintf("%s", ("<"));
                  kprintf("%c", (' '));
                } else {
                  kprintf("%s", ("?? "));
                }
              }
              kprintf("%s", ("\nUSER STACK (RSP):\n"));
              /* Deep dump: ply_event_loop_stop_watching_fd buries its return
               * address ~264B above RSP (0xB8 locals + pushes + snprintf
               * temporaries). 8 entries only show logger args (file/line
               * strings like 0x11253/0x130A0), never the caller. */
              for (int i = 0; i < 40; i++) {
                uint64_t saddr = regs->rsp + (i * 8);
                uint64_t kaddr;
                kprintf("%s", ("  [")); kprintf("0x%016llX", (unsigned long long)(saddr)); kprintf("%s", ("] = "));
                if (klog_user_kaddr(pml4, saddr, &kaddr)) {
                  uint64_t val = *(uint64_t*)kaddr;
                  kprintf("0x%016llX", (unsigned long long)(val));
                  klog_resolve_fault_address(current, val);
                } else {
                  kprintf("%s", ("<unmapped>"));
                }
                kprintf("%s", ("\n"));
              }
              const char *sc_name = syscall_get_name(current->last_syscall_num);
              kprintf("%s", ("LAST SYSCALL: "));
              kprintf("%s", (sc_name ? sc_name : "unknown"));
              kprintf("%s", (" (")); kprintf("%llu", (unsigned long long)(current->last_syscall_num)); kprintf("%s", (") -> "));
              kprintf("%lld", (long long)(current->last_syscall_ret)); kprintf("%s", ("\n"));
              kprintf("%s", ("  args:"));
              for (int i = 0; i < 6; i++) {
                kprintf("%s", (" ")); kprintf("0x%016llX", (unsigned long long)(current->last_syscall_args[i]));
              }
              kprintf("%s", ("\n"));
              kprintf("%s", ("EXE: ")); kprintf("%s", (current->exe_path[0] ? current->exe_path : "?")); kprintf("%s", ("\n"));
            }
          } else if (seen == 9) {
            kprintf("%s", ("[SIGNAL] repeated custom-handler faults suppressed; "
                      "sampling every 256th (counter is global)\n"));
          }
        }
      }
    } else {
      if (current->last_report_sig == sig &&
          current->last_report_rip == regs->rip &&
          current->last_report_addr == addr) {
        if (have_fault_log)
          rawspinlock_release(&user_fault_log_lock);
        return;
      }
      current->last_report_sig = sig;
      current->last_report_rip = regs->rip;
      current->last_report_addr = addr;
      uint32_t seen = __atomic_add_fetch(&user_fault_detail_count, 1,
                                         __ATOMIC_RELAXED);
      /* Fatal runtime traps (SIGABRT/SIGTRAP) often deliberately stop in
       * g_error()/assertion code. A full stack/register/fd dump is especially
       * harmful here: exception gates run with IF=0, so serial output delays
       * pending TLB IPIs and can stall unrelated address-space teardown.
       * Keep the compact summary below for these deliberate process exits;
       * retain deep reports for the first memory/instruction faults. */
      if (sig != SIGTRAP && seen <= 4 && have_fault_log) {
      // 1. Log detailed report to kernel console
      kprintf("%s", ("\n" KLOG_CLR_RED "################################################################################" KLOG_CLR_RESET "\n"));
      kprintf("%s", (KLOG_CLR_RED "[ USER FAULT ]" KLOG_CLR_RESET " process '"));
      kprintf("%s", (current->comm));
      kprintf("%s", ("' (tid="));
      kprintf("%llu", (unsigned long long)(current->tid));
      kprintf("%s", (", tgid="));
      kprintf("%llu", (unsigned long long)(current->tgid));
      kprintf("%s", (") signal "));
      kprintf("%llu", (unsigned long long)(sig));
      kprintf("%s", (" ("));
      kprintf("%s", (get_signal_name(sig)));
      kprintf("%s", (")\n"));
      
      // Fault Reason
      kprintf("%s", ("  Fault Reason: "));
      if (regs->int_no == 3) {
        kprintf("%s", (KLOG_CLR_YELLOW "Breakpoint instruction (int3)" KLOG_CLR_RESET));
      } else if (regs->int_no == 13) {
        /* #GP error codes carry a selector, not page bits: bit 1 = IDT,
         * bit 2 = LDT (else GDT), bits 3-15 = selector index.  Without this
         * decode a DPL violation on an IDT gate looks like an NX fault,
         * because the index lands in bit 4. */
        uint64_t gerr = regs->err_code;
        if (gerr == 0) {
          kprintf("%s", (KLOG_CLR_YELLOW "General protection fault" KLOG_CLR_RESET));
        } else {
          kprintf("%s", (KLOG_CLR_YELLOW "#GP selector error: index " KLOG_CLR_RESET));
          kprintf("%llu", (unsigned long long)(gerr >> 3));
          kprintf("%s", (KLOG_CLR_YELLOW " in " KLOG_CLR_RESET));
          kprintf("%s", ((gerr & 2) ? "IDT" : ((gerr & 4) ? "LDT" : "GDT")));
          if (gerr & 1)
            kprintf("%s", (KLOG_CLR_YELLOW " (external)" KLOG_CLR_RESET));
        }
      } else if (sig == 11) {
        if (addr < 0x1000) {
          kprintf("%s", (KLOG_CLR_YELLOW "Null / near-null pointer dereference" KLOG_CLR_RESET));
        } else if (addr >= 0x0000800000000000ULL && addr < 0xFFFF800000000000ULL) {
          kprintf("%s", (KLOG_CLR_YELLOW "Non-canonical memory access" KLOG_CLR_RESET));
        } else if ((regs->err_code & 1) && (regs->err_code & 16)) {
          /* NX requires a present entry (P=1) plus an instruction fetch. */
          kprintf("%s", (KLOG_CLR_YELLOW "Execute non-executable page (NX)" KLOG_CLR_RESET));
        } else if (regs->err_code & 16) {
          kprintf("%s", (KLOG_CLR_YELLOW "Instruction fetch on an unmapped page" KLOG_CLR_RESET));
        } else if (regs->err_code & 1) {
          kprintf("%s", (KLOG_CLR_YELLOW "Page protection violation (page present)" KLOG_CLR_RESET));
        } else {
          kprintf("%s", (KLOG_CLR_YELLOW "Page fault on unmapped address" KLOG_CLR_RESET));
        }
      } else if (sig == 4) {
        kprintf("%s", (KLOG_CLR_YELLOW "Illegal instruction / invalid opcode" KLOG_CLR_RESET));
      } else if (sig == 8) {
        kprintf("%s", (KLOG_CLR_YELLOW "Floating-point / arithmetic exception" KLOG_CLR_RESET));
      } else if (sig == 7) {
        kprintf("%s", (KLOG_CLR_YELLOW "Bus error / misaligned memory access" KLOG_CLR_RESET));
      } else if (sig == 16) {
        kprintf("%s", (KLOG_CLR_YELLOW "Stack fault" KLOG_CLR_RESET));
      } else {
        kprintf("%s", (KLOG_CLR_YELLOW "Signal delivered to thread" KLOG_CLR_RESET));
      }
      kprintf("%s", ("\n"));
      if (regs->int_no == 14) {
        struct vmm_fault_reject rej;
        if (vmm_get_last_fault_reject(&rej) && rej.cr2 == addr &&
            rej.tid == current->tid && rej.reason) {
          kprintf("  PAGER VERDICT: %s (%s:%u, detail=0x%llx detail2=0x%llx)\n",
                rej.reason, rej.file ? rej.file : "-", rej.line,
                (unsigned long long)rej.detail,
                (unsigned long long)rej.detail2);
        }
      }

      kprintf("%s", ("  RIP: ")); kprintf("0x%016llX", (unsigned long long)(regs->rip));
      klog_resolve_fault_address(current, regs->rip);
      if (current->mm) {
        struct vma *rvma = vma_find(&current->mm->vmas, regs->rip);
        if (rvma) {
          kprintf("%s", (" (VMA: ")); kprintf("0x%016llX", (unsigned long long)(rvma->start)); kprintf("%s", (" - ")); kprintf("0x%016llX", (unsigned long long)(rvma->end));
          kprintf("%s", (", offset +")); kprintf("0x%016llX", (unsigned long long)(regs->rip - rvma->start)); kprintf("%s", (")"));
        }
      }
      kprintf("%s", ("\n"));
      kprintf("%s", (regs->int_no == 14 ? "  CR2: " : "  ADDR: "));
      kprintf("0x%016llX", (unsigned long long)(addr));
      klog_resolve_fault_address(current, addr);
      kprintf("%s", ("  VECTOR: ")); kprintf("%llu", (unsigned long long)(regs->int_no));
      kprintf("%s", ("  ERR: ")); kprintf("0x%016llX", (unsigned long long)(regs->err_code));
      kprintf("%s", ("  CS: ")); kprintf("0x%016llX", (unsigned long long)(regs->cs));
      kprintf("%s", ("\n"));
      if (regs->int_no == 14)
        klog_page_fault_bits(regs->err_code);

      /* Neighboring VMAs + RSP gap: distinguishes stack overflow (fault/RSP
       * just below a MAP_STACK/PROT_NONE guard) from a truncated mapping. */
      isr_report_vma_neighborhood(current, addr, regs->rsp);

      // Subsystem context
      if (current->last_subsystem || current->last_kernel_file) {
        kprintf("%s", (KLOG_CLR_CYAN "LAST KERNEL SUBSYSTEM CONTEXT:\n" KLOG_CLR_RESET));
        kprintf("%s", ("  Subsystem:  ["));
        kprintf("%s", (current->last_subsystem ? current->last_subsystem : "UNKNOWN"));
        kprintf("%s", ("]\n"));
        kprintf("%s", ("  Location:   "));
        kprintf("%s", (current->last_kernel_file ? current->last_kernel_file : "<unknown>"));
        kprintf("%s", (":"));
        kprintf("%llu", (unsigned long long)(current->last_kernel_line));
        if (current->last_kernel_func) {
          kprintf("%s", (" ("));
          kprintf("%s", (current->last_kernel_func));
          kprintf("%s", (")"));
        }
        kprintf("%s", ("\n"));
        if (current->last_error_code != 0) {
          kprintf("%s", ("  Last Error: "));
          kprintf("%lld", (long long)(current->last_error_code));
          const char *err_sc = syscall_get_name(current->last_error_syscall_num);
          kprintf("%s", (" in syscall "));
          kprintf("%s", (err_sc ? err_sc : "unknown"));
          kprintf("%s", (" ("));
          kprintf("%llu", (unsigned long long)(current->last_error_syscall_num));
          kprintf("%s", (")"));
          if (current->last_error_path[0]) {
            kprintf("%s", (" path='"));
            kprintf("%s", (current->last_error_path));
            kprintf("%s", ("'"));
          }
          kprintf("%s", ("\n"));
        }
        if (current->last_stderr[0]) {
          kprintf("%s", (KLOG_CLR_YELLOW "  Last Stderr: " KLOG_CLR_RESET));
          kprintf("%s", (current->last_stderr));
          kprintf("%s", ("\n"));
        }
      }

      // Syscall context
      const char *sc_name = syscall_get_name(current->last_syscall_num);
      kprintf("%s", (KLOG_CLR_CYAN "LAST SYSCALL CONTEXT:\n" KLOG_CLR_RESET));
      kprintf("%s", ("  Syscall:    "));
      kprintf("%s", (sc_name ? sc_name : "unknown"));
      kprintf("%s", (" ("));
      kprintf("%llu", (unsigned long long)(current->last_syscall_num));
      kprintf("%s", (") -> returned: "));
      kprintf("%lld", (long long)(current->last_syscall_ret));
      kprintf("%s", (" ("));
      kprintf("0x%016llX", (unsigned long long)((uint64_t)current->last_syscall_ret));
      kprintf("%s", (")\n"));
      kprintf("%s", ("  Arguments:  [0]="));
      kprintf("0x%016llX", (unsigned long long)(current->last_syscall_args[0]));
      kprintf("%s", (", [1]="));
      kprintf("0x%016llX", (unsigned long long)(current->last_syscall_args[1]));
      kprintf("%s", (", [2]="));
      kprintf("0x%016llX", (unsigned long long)(current->last_syscall_args[2]));
      kprintf("%s", (", [3]="));
      kprintf("0x%016llX", (unsigned long long)(current->last_syscall_args[3]));
      kprintf("%s", ("\n              [4]="));
      kprintf("0x%016llX", (unsigned long long)(current->last_syscall_args[4]));
      kprintf("%s", (", [5]="));
      kprintf("0x%016llX", (unsigned long long)(current->last_syscall_args[5]));
      kprintf("%s", ("\n"));

      // Active file descriptors / sockets
      if (current->files) {
        kprintf("%s", (KLOG_CLR_CYAN "OPEN DESCRIPTORS (FDS):\n" KLOG_CLR_RESET));
        int fd_count = 0;
        for (uint32_t fd = 0; fd < current->files->capacity && fd_count < 16; fd++) {
          vfs_node_t *node = current->files->fds[fd];
          if (node) {
            fd_count++;
            kprintf("%s", ("  fd[")); kprintf("%llu", (unsigned long long)(fd)); kprintf("%s", ("]: "));
            if (current->files->fd_paths[fd] && current->files->fd_paths[fd]->value[0]) {
              kprintf("%s", (current->files->fd_paths[fd]->value));
            } else if (node->name[0]) {
              kprintf("%s", (node->name));
            } else if ((node->flags & FS_TYPE_MASK) == FS_SOCKET) {
              socket_t *s = (socket_t *)node->device;
              if (s) {
                if (s->domain == 1) { // AF_UNIX
                  kprintf("%s", ("socket:[unix"));
                  if (s->state == SS_CONNECTED) kprintf("%s", (",connected"));
                  else if (s->state == SS_LISTENING) kprintf("%s", (",listening"));
                  else if (s->state == SS_CONNECTING) kprintf("%s", (",connecting"));
                  else if (s->state == SS_DISCONNECTING) kprintf("%s", (",disconnecting"));
                  else if (s->state == SS_UNCONNECTED) kprintf("%s", (",unconnected"));
                  kprintf("%s", ("]"));
                } else if (s->domain == 2) {
                  kprintf("%s", ("socket:[inet]"));
                } else if (s->domain == 16) {
                  kprintf("%s", ("socket:[netlink]"));
                } else {
                  kprintf("%s", ("socket"));
                }
              } else {
                kprintf("%s", ("socket"));
              }
            } else if ((node->flags & FS_TYPE_MASK) == FS_PIPE) {
              kprintf("%s", ("pipe"));
            } else if ((node->flags & FS_TYPE_MASK) == FS_CHARDEV) {
              kprintf("%s", ("chardev"));
            } else {
              kprintf("%s", ("<vfs_node>"));
            }
            kprintf("%s", (" (flags=")); kprintf("0x%016llX", (unsigned long long)(current->files->fd_flags[fd])); kprintf("%s", (")\n"));
          }
        }
        if (fd_count == 0) {
          kprintf("%s", ("  <none>\n"));
        }
      }

      /* Threads in this process: a watchdog/canary fault (WebKit's
       * WatchDogQueue is the classic one) usually means the process is trying
       * to exit while a sibling is still parked somewhere.  Show where every
       * thread is.  Trylock only - the fault handler must never wait on the
       * scheduler's tid_lock. */
      {
        extern spinlock_t tid_lock;
        if (spinlock_try_acquire(&tid_lock)) {
          int shown = 0;
          kprintf("%s", (KLOG_CLR_CYAN "PROCESS THREADS:\n" KLOG_CLR_RESET));
          for (struct thread *t = sched_get_thread_list_head(); t;
               t = t->global_next) {
            if (t->tgid != current->tgid)
              continue;
            if (shown >= 24)
              break;
            shown++;
            kprintf("%s", ("  tid="));
            kprintf("%llu", (unsigned long long)(t->tid));
            kprintf("%s", (" comm='"));
            kprintf("%s", (t->comm[0] ? t->comm : "?"));
            kprintf("%s", ("' state="));
            kprintf("%s", (thread_state_name(t->state)));
            if (t->last_syscall_num) {
              const char *sn = syscall_get_name(t->last_syscall_num);
              kprintf("%s", (" syscall="));
              kprintf("%s", (sn ? sn : "?"));
              kprintf("%s", ("#"));
              kprintf("%llu", (unsigned long long)(t->last_syscall_num));
            }
            if (t->last_kernel_func) {
              kprintf("%s", (" at "));
              kprintf("%s", (t->last_kernel_file ? t->last_kernel_file : "?"));
              kprintf("%s", (":"));
              kprintf("%llu", (unsigned long long)(t->last_kernel_line));
              kprintf("%s", (" "));
              kprintf("%s", (t->last_kernel_func));
            }
            if (t->blocked_since_ms) {
              uint64_t now_ms = lapic_timer_get_ms();
              kprintf("%s", (" parked="));
              kprintf("%llu", (unsigned long long)(now_ms > t->blocked_since_ms
                              ? now_ms - t->blocked_since_ms
                              : 0));
              kprintf("%s", ("ms"));
            }
            kprintf("%s", ("\n"));
          }
          if (shown == 0)
            kprintf("%s", ("  <none>\n"));
          spinlock_release(&tid_lock);
        } else {
          kprintf("%s", (KLOG_CLR_CYAN "PROCESS THREADS:\n" KLOG_CLR_RESET
                    "  <tid_lock busy; skipped>\n"));
        }
      }

      klog_rflags_decoded(regs->rflags);

      // Print all General Purpose Registers
      kprintf("%s", ("REGISTERS:\n"));
      kprintf("%s", ("  RAX=")); kprintf("0x%016llX", (unsigned long long)(regs->rax)); kprintf("%s", (" RBX=")); kprintf("0x%016llX", (unsigned long long)(regs->rbx));
      kprintf("%s", (" RCX=")); kprintf("0x%016llX", (unsigned long long)(regs->rcx)); kprintf("%s", (" RDX=")); kprintf("0x%016llX", (unsigned long long)(regs->rdx));
      kprintf("%s", ("\n  RSI=")); kprintf("0x%016llX", (unsigned long long)(regs->rsi)); kprintf("%s", (" RDI=")); kprintf("0x%016llX", (unsigned long long)(regs->rdi));
      kprintf("%s", (" RBP=")); kprintf("0x%016llX", (unsigned long long)(regs->rbp)); kprintf("%s", (" RSP=")); kprintf("0x%016llX", (unsigned long long)(regs->rsp));
      kprintf("%s", ("\n  R8 =")); kprintf("0x%016llX", (unsigned long long)(regs->r8));  kprintf("%s", (" R9 =")); kprintf("0x%016llX", (unsigned long long)(regs->r9));
      kprintf("%s", (" R10=")); kprintf("0x%016llX", (unsigned long long)(regs->r10)); kprintf("%s", (" R11=")); kprintf("0x%016llX", (unsigned long long)(regs->r11));
      kprintf("%s", ("\n  R12=")); kprintf("0x%016llX", (unsigned long long)(regs->r12)); kprintf("%s", (" R13=")); kprintf("0x%016llX", (unsigned long long)(regs->r13));
      kprintf("%s", (" R14=")); kprintf("0x%016llX", (unsigned long long)(regs->r14)); kprintf("%s", (" R15=")); kprintf("0x%016llX", (unsigned long long)(regs->r15));
      kprintf("%s", ("\n  FS_BASE=")); kprintf("0x%016llX", (unsigned long long)(current->fs_base));
      kprintf("%s", (" GS_BASE=")); kprintf("0x%016llX", (unsigned long long)(current->gs_base));
      if (current->mm) {
          kprintf("%s", (" BRK=")); kprintf("0x%016llX", (unsigned long long)(current->mm->brk_current));
      }
      kprintf("%s", ("\n  CR3=")); kprintf("0x%016llX", (unsigned long long)((uint64_t)vmm_get_active_pml4()));
      kprintf("%s", ("\n"));

      // Pointer-like register inspection
      kprintf("%s", ("REGISTER MEMORY INSPECTION:\n"));
      klog_dump_ptr(current, "RAX", regs->rax);
      klog_dump_ptr(current, "RBX", regs->rbx);
      klog_dump_ptr(current, "RCX", regs->rcx);
      klog_dump_ptr(current, "RDX", regs->rdx);
      klog_dump_ptr(current, "RSI", regs->rsi);
      klog_dump_ptr(current, "RDI", regs->rdi);
      klog_dump_ptr(current, "RBP", regs->rbp);
      klog_dump_ptr(current, "R8 ", regs->r8);
      klog_dump_ptr(current, "R9 ", regs->r9);
      klog_dump_ptr(current, "R10", regs->r10);
      klog_dump_ptr(current, "R11", regs->r11);
      klog_dump_ptr(current, "R12", regs->r12);
      klog_dump_ptr(current, "R13", regs->r13);
      klog_dump_ptr(current, "R14", regs->r14);
      klog_dump_ptr(current, "R15", regs->r15);

      // Hex dump of code at RIP
      uint64_t *pml4 = vmm_get_active_pml4();
      kprintf("%s", ("CODE AT RIP: "));
      for (int i = -8; i < 24; i++) {
          uint64_t vaddr = regs->rip + i;
          uint64_t kaddr;
          if (klog_user_kaddr(pml4, vaddr, &kaddr)) {
              uint8_t b = *(uint8_t*)kaddr;
              if (i == 0) kprintf("%s", (KLOG_CLR_GREEN ">"));
              const char *_h = "0123456789ABCDEF";
              kprintf("%c", (_h[(b >> 4) & 0xF]));
              kprintf("%c", (_h[b & 0xF]));
              if (i == 0) kprintf("%s", ("<" KLOG_CLR_RESET));
              kprintf("%c", (' '));
          } else {
              kprintf("%s", ("?? "));
          }
      }
      kprintf("%s", ("\n"));

      // Stack Snapshot (deep: captures callers buried under large frames)
      kprintf("%s", ("USER STACK (RSP):\n"));
      for (int i = 0; i < 48; i++) {
          uint64_t saddr = regs->rsp + (i * 8);
          uint64_t kaddr;
          kprintf("%s", ("  [")); kprintf("0x%016llX", (unsigned long long)(saddr)); kprintf("%s", ("] = "));
          if (klog_user_kaddr(pml4, saddr, &kaddr)) {
              uint64_t val = *(uint64_t*)kaddr;
              kprintf("0x%016llX", (unsigned long long)(val));
              klog_resolve_fault_address(current, val);
          } else {
              kprintf("%s", ("<unmapped>"));
          }
          kprintf("%s", ("\n"));
      }
      
      // Simple Userland Backtrace (RBP-based)
      kprintf("%s", ("USER BACKTRACE (RBP):\n"));
      uint64_t curr_rbp = regs->rbp;
      unsigned abort_pointer_dumps = 0;
      for (int i = 0; i < 16; i++) {
          if (curr_rbp < 0x1000 || curr_rbp >= 0x0000800000000000ULL) break;
          uint64_t old_rbp_kaddr, ret_addr_kaddr;
          if ((curr_rbp & 7) ||
              !klog_user_kaddr(pml4, curr_rbp, &old_rbp_kaddr) ||
              !klog_user_kaddr(pml4, curr_rbp + sizeof(uint64_t),
                               &ret_addr_kaddr))
              break;
          // [0] = old RBP, [1] = return address
          uint64_t next_rbp = *(uint64_t *)old_rbp_kaddr;
          uint64_t ret_addr = *(uint64_t *)ret_addr_kaddr;
          
          kprintf("%s", ("  #")); kprintf("%llu", (unsigned long long)(i)); kprintf("%s", (": ")); kprintf("0x%016llX", (unsigned long long)(ret_addr));
          klog_resolve_fault_address(current, ret_addr);
          kprintf("%s", ("\n"));

          /* abort() clobbers the allocator's argument registers. Preserve
           * bounded caller locals so a heap-corruption report can identify
           * the rejected chunk and arena, rather than only the abort site.
           * Read existing translations only; diagnostics must not fault in
           * arbitrary userspace memory. */
          if (sig == 6 && i < 6) {
              for (unsigned slot = 1; slot <= 8; slot++) {
                  uint64_t saddr = curr_rbp - slot * sizeof(uint64_t);
                  uint64_t kaddr;
                  if (saddr < regs->rsp ||
                      !klog_user_kaddr(pml4, saddr, &kaddr))
                      continue;
                  uint64_t val = *(uint64_t *)kaddr;
                  kprintf("%s", ("    local[")); kprintf("0x%016llX", (unsigned long long)(saddr));
                  kprintf("%s", ("] = ")); kprintf("0x%016llX", (unsigned long long)(val));
                  kprintf("%s", ("\n"));
                  struct vma *pv = current->mm
                      ? vma_find(&current->mm->vmas, val) : NULL;
                  if (abort_pointer_dumps < 8 && pv && !pv->file_node &&
                      (pv->prot & 2) && !(pv->flags & MAP_STACK) &&
                      val >= pv->start + 16 && !(val & 15)) {
                      klog_dump_ptr(current, "caller data", val);
                      klog_dump_ptr(current, "preceding bytes", val - 16);
                      abort_pointer_dumps++;
                  }
              }
          }
          
          if (next_rbp <= curr_rbp) break; // Avoid infinite loops
          curr_rbp = next_rbp;
      }

      /* Stack scan for return addresses: when RBP is corrupt (e.g. 0x40
       * wild watch in ply_event_loop_stop_watching_fd) the RBP chain is
       * empty, but return addresses remain on the stack in executable
       * VMAs. Scan the dumped range and report plausible callers. */
      kprintf("%s", ("USER STACK CALLERS (scan):\n"));
      for (int i = 0; i < 48; i++) {
          uint64_t saddr = regs->rsp + (i * 8);
          uint64_t kaddr;
          if (!klog_user_kaddr(pml4, saddr, &kaddr))
              continue;
          uint64_t val = *(uint64_t*)kaddr;
          if (val < 0x1000 || val >= 0x0000800000000000ULL)
              continue;
          struct vma *rv = NULL;
          if (current->mm)
              rv = vma_find(&current->mm->vmas, val);
          if (!rv)
              continue;
          /* Only executable mappings can be return addresses; this skips
           * rodata strings like 0x11253/0x130A0 that otherwise flood the
           * scan (they are logger file/func args, not callers). */
          if (!(rv->prot & 0x4))
              continue;
          /* Heuristic: return address must be in executable mapping and
           * 8-byte aligned Stack content; skip the faulting RIP itself. */
          if (val == regs->rip)
              continue;
          kprintf("%s", ("  [")); kprintf("0x%016llX", (unsigned long long)(saddr)); kprintf("%s", ("] ret="));
          kprintf("0x%016llX", (unsigned long long)(val));
          klog_resolve_fault_address(current, val);
          kprintf("%s", ("\n"));
      }

      // Process context extra info
      kprintf("%s", ("\nPROCESS EXTRA INFO:\n"));
      kprintf("%s", ("  EXE: ")); kprintf("%s", (current->exe_path[0] ? current->exe_path : "?")); kprintf("%s", ("\n"));
      kprintf("%s", ("  CWD: ")); kprintf("%s", (current->cwd_path)); kprintf("%s", ("\n"));
      kprintf("%s", ("  UID/GID: ")); kprintf("%llu", (unsigned long long)(current->uid)); kprintf("%s", ("/")); kprintf("%llu", (unsigned long long)(current->gid));
      kprintf("%s", ("  Pending Signals: ")); kprintf("0x%016llX", (unsigned long long)(current->pending_signals));
      kprintf("%s", ("  Signal Mask: ")); kprintf("0x%016llX", (unsigned long long)(current->signal_mask));
      kprintf("%s", ("\n"));

      kprintf("%s", (KLOG_CLR_RED "################################################################################" KLOG_CLR_RESET "\n"));
      } else if (have_fault_log && (seen <= 8 || (seen & 0xFFu) == 0)) {
        kprintf("%s", ("[USERFAULT] process='"));
        kprintf("%s", (current->comm));
        kprintf("%s", ("' tid="));
        kprintf("%llu", (unsigned long long)(current->tid));
        kprintf("%s", (" signal="));
        kprintf("%llu", (unsigned long long)(sig));
        kprintf("%s", (" rip="));
        kprintf("0x%016llX", (unsigned long long)(regs->rip));
        kprintf("%s", (" addr="));
        kprintf("0x%016llX", (unsigned long long)(addr));
        kprintf("%s", (" err="));
        kprintf("0x%016llX", (unsigned long long)(regs->err_code));
        kprintf("%s", (" sc="));
        kprintf("%s", (syscall_get_name(current->last_syscall_num)));
        kprintf("%s", ("("));
        kprintf("%llu", (unsigned long long)(current->last_syscall_num));
        kprintf("%s", (") ret="));
        kprintf("%lld", (long long)(current->last_syscall_ret));
        if (current->last_syscall_num == 262 && current->last_syscall_args[1]) {
          char pbuf[96];
          extern long strncpy_from_user(char *dst, const char *src, size_t count);
          if (strncpy_from_user(pbuf, (const char *)current->last_syscall_args[1], sizeof(pbuf)) >= 0) {
            pbuf[sizeof(pbuf) - 1] = '\0';
            kprintf("%s", (" path='"));
            kprintf("%s", (pbuf));
            kprintf("%s", ("'"));
          }
        }
        kprintf("%s", (" count="));
        kprintf("%llu", (unsigned long long)(seen));
        kprintf("%s", ("\n"));
      } else if (have_fault_log && seen == 9) {
        kprintf("%s", ("[USERFAULT] repeated detailed reports suppressed; "
                  "sampling every 256th (counter is global)\n"));
      }
      if (have_fault_log && sig == SIGTRAP && regs->int_no == 3)
        klog_uuid_fault_value(regs);
    }

    // 2. Add to /dev/faults for userland monitors
    fault_log_add(regs, sig, addr);

    // 3. Mark signal for delivery and retain fault metadata. If SIGSEGV is
    // deferred while blocked, keep the address/error paired with the first
    // saved exception frame instead of combining it with a later retry.
    if (!is_sync || captured_sync_fault || !current->fault_regs_valid) {
      current->fault_addr = addr;
      current->fault_code = (uint32_t)regs->err_code;
    }
    __atomic_or_fetch(&current->pending_signals, (1ULL << (sig - 1)), __ATOMIC_SEQ_CST);
    if (have_fault_log)
      rawspinlock_release(&user_fault_log_lock);
  } else {
    isr_panic(regs, "User fault with no thread context");
  }
}

