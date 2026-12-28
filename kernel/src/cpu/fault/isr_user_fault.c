#include "isr_user_fault_internal.h"

static void klog_print_yes_no(const char *name, bool value) {
  kprintf("%s", (name));
  kprintf("%s", (value ? "=1 " : "=0 "));
}

void klog_rflags_decoded(uint64_t rflags) {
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
bool klog_user_kaddr(uint64_t *pml4, uint64_t uaddr, uint64_t *kaddr_out) {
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
void klog_resolve_fault_address(struct thread *current, uint64_t addr) {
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

void klog_dump_ptr(struct thread *current, const char *reg_name,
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

void klog_uuid_fault_value(struct registers *regs) {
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

void isr_report_vma_neighborhood(struct thread *current, uint64_t addr,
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
