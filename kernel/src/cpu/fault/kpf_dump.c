/* Fatal kernel page-fault reporter.
 *
 * When the demand pager refuses a ring-0 fault, all the kernel used to say was
 *
 *     [VMM] KERNEL-mode fault could not be handled by paging engine!
 *
 * and then went quiet: isr_panic() tried to print through the lock-taking
 * console and only drained the serial ring buffer at the very end.
 * Two properties of this kernel turn that silence into a debugging dead end:
 *
 *   - klog_* funnels into serial_write(), which takes serial_lock, and the
 *     console path takes the framebuffer lock. Both are ticket spinlocks with
 *     no owner tracking, so if the fault landed while this CPU already held one
 *     of them (quite possible - the fault may have happened *inside* logging),
 *     reporting the panic through those paths re-acquires a lock nobody will
 *     ever release and the box hangs with an empty log.
 *   - an allocation, VMA lookup or file operation in a report can fault again
 *     and turn a #PF into a double fault.
 *
 * So every byte below is pushed straight to the 16550 by serial_write_sync()
 * (no lock, no ring buffer, bounded per-byte wait), every memory read is
 * translated in the faulting address space before it is touched, and nothing is
 * allocated. Fatal paths stop online peer CPUs with targeted NMIs before
 * entering this reporter, so peers cannot race another kernel logger on UART.
 */

#include "kpf_dump_internal.h"

// Output primitives

void kpf_dump_out(const char *s, size_t len) { serial_write_sync(s, len); }

void out_dec(uint64_t v) {
  char buf[24];
  int i = (int)sizeof(buf);
  do {
    buf[--i] = (char)('0' + (v % 10));
    v /= 10;
  } while (v != 0 && i > 0);
  kpf_dump_out(&buf[i], (size_t)(sizeof(buf) - (size_t)i));
}

// Safe reads
//
// Reading anything the fault may have corrupted faults again, so every access
// is first translated in the *faulting* address space: if the walk does not
// resolve, the byte is unreportable and we say so instead of touching it.

void *kpf_dump_xlate(uint64_t vaddr) {
  /* Raw walk rather than vmm_virt_to_phys(): this runs while reporting a
   * fault that may have corrupted the very page tables the normal walker
   * would chase, and a #GP/#PF inside the reporter turns one dump into a
   * double fault.  The raw walk refuses to follow non-RAM frames. */
  uint64_t phys = vmm_debug_walk((uint64_t)(uintptr_t)vmm_get_active_pml4(),
                                 vaddr, NULL);
  if (phys == 0)
    return NULL;
  return (void *)(uintptr_t)(phys + pmm_get_hhdm_offset());
}

/* Strings handed to us by other subsystems (thread names, __FILE__ pointers)
 * can be the corrupted thing themselves or end at an unmapped page. Translate
 * each page before reading it: checking only the first byte lets the reporter
 * fault again when a string crosses a page boundary. */
void out_str(const char *s) {
  if (!s) {
    out_lit("-");
    return;
  }
  uint64_t addr = (uint64_t)(uintptr_t)s;
  size_t n = 0;
  while (n < 256) {
    if (addr > UINT64_MAX - n) {
      out_lit("<address-overflow>");
      return;
    }
    uint64_t current = addr + n;
    void *p = kpf_dump_xlate(current);
    if (!p) {
      out_lit(n ? "<unmapped>" : "<unreadable>");
      return;
    }
    unsigned char c = *(volatile unsigned char *)p;
    if (c == 0)
      return;
    if (c < 0x20 || c >= 0x7F) {
      out_lit("<non-text>");
      return;
    }
    kpf_dump_out((const char *)&c, 1);
    n++;
  }
  out_lit("...");
}

const char *region_of(uint64_t addr) {
  if (addr <= USER_SPACE_LIMIT)
    return "user space";
  if (addr < HHDM_BASE)
    return "canonical hole (wild pointer?)";
  if (addr < VMAP_BASE)
    return "HHDM direct map";
  if (addr < KERNEL_HEAP_BASE)
    return "vmmap";
  if (addr < KERNEL_IMAGE_BASE)
    return "kernel heap/slab";
  return "kernel image";
}

/* Only follow a page-table entry whose frame could really be RAM: chasing a
 * corrupted entry is how a diagnostic turns into a double fault. Boot-time
 * tables are not always marked managed, hence the size fallback. */
static bool frame_is_ram(uint64_t phys) {
  if (phys == 0 || (phys & 0xFFF) != 0)
    return false;
  if (pmm_is_managed(phys))
    return true;
  uint64_t total = pmm_get_total_memory();
  return total >= PAGE_SIZE && phys <= total - PAGE_SIZE;
}

static void out_entry_flags(uint64_t entry, bool leaf) {
  out_flag(entry, 0, "P");
  out_flag(entry, 1, "RW");
  out_flag(entry, 2, "US");
  out_flag(entry, 5, "A");
  out_flag(entry, 6, "D");
  out_flag(entry, 7, leaf ? "PAT" : "PS");
  if (leaf) {
    out_flag(entry, 8, "G");
    out_flag(entry, 9, "COW"); /* this kernel's software copy-on-write marker */
  }
  out_flag(entry, 63, "NX");
}

// The page-table walk for CR2

static void dump_pte_context(uint64_t err_code, uint64_t *table, uint64_t index) {
  out_lit("[KPF]   neighbours ");
  for (uint64_t i = (index > 0 ? index - 1 : 0);
       i <= index + 1 && i < PAGE_SIZE / sizeof(*table); i++) {
    if (i == index)
      out_lit("<");
    out_hexn(table[i], 16);
    if (i == index)
      out_lit(">");
    out_lit(" ");
  }
  out_lit("\n");

  uint64_t pte = table[index];
  if (!(pte & PAGE_FLAG_PRESENT))
    return; /* The walk already reported that the entry is absent. */
  bool said = false;
  if ((err_code & 0x2) && !(pte & PAGE_FLAG_RW)) {
    out_lit("[KPF]   verdict: write fault, but PTE.RW=0\n");
    said = true;
  }
  if ((err_code & 0x4) && !(pte & PAGE_FLAG_USER)) {
    out_lit("[KPF]   verdict: ring-3 access, but PTE.US=0\n");
    said = true;
  }
  if ((err_code & 0x10) && (pte & PAGE_FLAG_NX)) {
    out_lit("[KPF]   verdict: instruction fetch, but PTE.NX=1\n");
    said = true;
  }
  if (pte & PAGE_FLAG_COW) {
    out_lit("[KPF]   verdict: software COW bit is set - the pager declined its "
            "own fixup\n");
    said = true;
  }
  if (!said) {
    out_lit("[KPF]   verdict: PTE is present and permissive - stale TLB, or a "
            "fault the pager declined on purpose\n");
  }
  if (pte & 0x0070000000000000ULL)
    out_lit("[KPF]   note: bits [54:48] are set in the PTE (reserved or "
            "corrupted)\n");
}

void dump_walk(uint64_t cr2, uint64_t err_code) {
  uint64_t hhdm = pmm_get_hhdm_offset();
  uint64_t cr3 = (uint64_t)(uintptr_t)vmm_get_active_pml4();

  out_lit("[KPF] PAGE WALK of ");
  out_hex(cr2);
  out_lit(" [");
  out_lit(region_of(cr2));
  out_lit("] in CR3=");
  out_hex(cr3);
  out_lit("\n");

  if (!frame_is_ram(cr3)) {
    out_lit("[KPF]   CR3 does not point at RAM - refusing to walk\n");
    return;
  }

  static const char *level_name[4] = {"PML4E", "PDPTE", "PDE", "PTE"};
  uint64_t *table = (uint64_t *)(uintptr_t)(cr3 + hhdm);

  for (unsigned level = 0; level < 4; level++) {
    uint64_t index = (cr2 >> (39 - level * 9)) & 0x1FF;
    uint64_t entry = table[index];

    out_lit("[KPF]   ");
    out_lit(level_name[level]);
    out_lit("[");
    out_dec(index);
    out_lit("] ");
    out_hex(entry);
    out_lit("  ");
    out_entry_flags(entry, level == 3);
    out_lit("\n");

    if (!(entry & PAGE_FLAG_PRESENT)) {
      out_lit("[KPF]   stopped: ");
      out_lit(level_name[level]);
      out_lit(" is not present - nothing is mapped for this address\n");
      if (level == 3)
        dump_pte_context(err_code, table, index);
      return;
    }

    if (level == 3) {
      dump_pte_context(err_code, table, index);
      return;
    }

    if (entry & PAGE_FLAG_PS) {
      if (level == 1)
        out_lit("[KPF]   mapped by a 1GB huge page\n");
      else if (level == 2)
        out_lit("[KPF]   mapped by a 2MB huge page\n");
      else
        out_lit("[KPF]   PS set at this level - page table corruption\n");
      return;
    }

    uint64_t next = entry & PAGE_MASK;
    if (!frame_is_ram(next)) {
      out_lit("[KPF]   entry frame is outside RAM - page table corruption, "
              "refusing to follow it\n");
      return;
    }
    table = (uint64_t *)(uintptr_t)(next + hhdm);
  }
}
