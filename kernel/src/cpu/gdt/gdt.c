#include <ascension/arch/x86_64/gdt.h>
#include <ascension/cpu/features.h>
#include <ascension/cpu/fred.h>
#include <ascension/cpu/msr.h>
#include "../lib/string.h"
#include "../smp/smp.h"

struct gdt_entry {
  uint16_t limit_low;
  uint16_t base_low;
  uint8_t base_middle;
  uint8_t access;
  uint8_t granularity;
  uint8_t base_high;
} __attribute__((packed));

struct gdt_ptr {
  uint16_t limit;
  uint64_t base;
} __attribute__((packed));

struct tss_entry {
  uint32_t reserved0;
  uint64_t rsp0;
  uint64_t rsp1;
  uint64_t rsp2;
  uint64_t reserved1;
  uint64_t ist1;
  uint64_t ist2;
  uint64_t ist3;
  uint64_t ist4;
  uint64_t ist5;
  uint64_t ist6;
  uint64_t ist7;
  uint64_t reserved2;
  uint16_t reserved3;
  uint16_t iopb_offset;
} __attribute__((packed));

// 0: Null, 1: KCode, 2: KData, 3: UCode32, 4: UData, 5: UCode64,
// 6..: one 16-byte TSS descriptor per logical CPU.
//
// The TSS is NOT global state: RSP0 is the kernel stack the CPU switches to
// when an interrupt arrives from Ring 3, so every core must have its own.
// With a single shared TSS, a Ring-3 interrupt on one core pushes its frame
// onto whichever kernel stack another core happened to write RSP0 last, and
// the two cores then interleave frames on the same stack.  The visible
// symptom is a wild return (e.g. RIP=0x23, the user SS selector) long after
// the corrupting interrupt.
#define GDT_TSS_BASE 10
#define GDT_ENTRIES (GDT_TSS_BASE + 2 * MAX_CPUS)

static struct gdt_entry gdt[GDT_ENTRIES];
static struct gdt_ptr gp[MAX_CPUS];
static struct gdt_entry cpu_gdt[MAX_CPUS][GDT_ENTRIES];
static struct tss_entry tss_table[MAX_CPUS];

/* #DF must run on a stack that is still valid even when the faulting kernel
 * stack is not (overflow, corruption during a nested fault).  Each CPU gets
 * its own stack, wired through the TSS IST1 field; idt.c sets IST1 for
 * vector 8.  Without this a nested fault triple-faults and the box resets
 * with nothing on the serial line. */
static uint8_t df_stack[MAX_CPUS][8192] __attribute__((aligned(16)));

/* NMI runs on TSS IST2 for the same reason: an NMI can arrive while the CPU is
 * on a user stack (the syscall entry and exit windows), and the NMI handler
 * must not push onto that stack.  idt.c sets IST2 for vector 2. */
uint8_t gdt_nmi_stack[MAX_CPUS][8192] __attribute__((aligned(16)));

/* #DB runs on TSS IST3 so a user-triggered debug trap (e.g. TF into SYSCALL
 * or SYSRET) cannot push onto a user or uninitialized stack. */
static uint8_t db_stack[MAX_CPUS][8192] __attribute__((aligned(16)));

extern void gdt_flush(uint64_t);

static inline uint16_t tss_selector(uint32_t cpu_id) {
  return (uint16_t)((GDT_TSS_BASE + 2 * cpu_id) * 8);
}

static inline void ltr(uint16_t sel) {
  __asm__ volatile("ltr %0" : : "r"(sel));
}

static void gdt_set_gate(int num, uint64_t base, uint64_t limit, uint8_t access,
                         uint8_t gran) {
  gdt[num].base_low = (base & 0xFFFF);
  gdt[num].base_middle = (base >> 16) & 0xFF;
  gdt[num].base_high = (base >> 24) & 0xFF;

  gdt[num].limit_low = (limit & 0xFFFF);
  gdt[num].granularity = ((limit >> 16) & 0x0F);

  gdt[num].granularity |= (gran & 0xF0);
  gdt[num].access = access;
}

static void gdt_set_tss(int num, uint64_t base, uint32_t limit) {
  gdt_set_gate(num, base, limit, 0x89, 0x00);
  gdt[num + 1].limit_low = (uint16_t)(base >> 32);
  gdt[num + 1].base_low = (uint16_t)(base >> 48);
  gdt[num + 1].base_middle = 0;
  gdt[num + 1].access = 0;
  gdt[num + 1].granularity = 0;
  gdt[num + 1].base_high = 0;
}

void tss_set_rsp0(uint64_t rsp0) {
  // Identify the calling CPU from the Task Register instead of GS: the TSS is
  // loaded before per-CPU GS data exists, and GS-based lookup would be wrong
  // (or fault) if this is ever called during that window.
  uint16_t sel;
  __asm__ volatile("str %0" : "=r"(sel));
  uint32_t index = (uint32_t)(sel >> 3);
  if (index < GDT_TSS_BASE)
    return;
  uint32_t cpu_id = (index - GDT_TSS_BASE) >> 1;
  if (cpu_id >= MAX_CPUS)
    return;
  tss_table[cpu_id].rsp0 = rsp0;
  if (cpu_has_fred_flag) {
    wrmsr(IA32_FRED_RSP0, rsp0 & ~0x3FULL);
  }
}

uint64_t gdt_get_df_stack_top(uint32_t cpu_id) {
  if (cpu_id >= MAX_CPUS)
    return 0;
  return (uint64_t)(df_stack[cpu_id] + sizeof(df_stack[cpu_id])) & ~0x3FULL;
}

__attribute__((no_stack_protector)) void gdt_init(void) {


  // 0: Null descriptor
  gdt_set_gate(0, 0, 0, 0, 0);

  // 1: Kernel Code descriptor (0x08)
  gdt_set_gate(1, 0, 0xFFFFFFFF, 0x9A, 0xAF);

  // 2: Kernel Data descriptor (0x10)
  gdt_set_gate(2, 0, 0xFFFFFFFF, 0x92, 0xCF);

  // 3: Unused / reserved (0x18)
  gdt_set_gate(3, 0, 0, 0, 0);

  // 4: User Code 32-bit (compatibility mode) (0x23)
  gdt_set_gate(4, 0, 0xFFFFFFFF, 0xFA, 0xCF);

  // 5: User Data descriptor (0x2B)   - DPL 3, Data R/W
  gdt_set_gate(5, 0, 0xFFFFFFFF, 0xF2, 0xCF);

  // 6: User Code descriptor (0x33)   - DPL 3, Code Exec/Read, 64-bit
  gdt_set_gate(6, 0, 0xFFFFFFFF, 0xFA, 0xAF);

  // One TSS per CPU: CPU i uses descriptor (GDT_TSS_BASE + 2*i), i.e. selector
  // (GDT_TSS_BASE*8) + 16*i (0x50 + 16*i with GDT_TSS_BASE == 10).
  for (uint32_t i = 0; i < MAX_CPUS; i++) {
    memset(&tss_table[i], 0, sizeof(struct tss_entry));
    tss_table[i].iopb_offset = sizeof(struct tss_entry);
    tss_table[i].ist1 =
        (uint64_t)(df_stack[i] + sizeof(df_stack[i])) & ~0xFULL;
    tss_table[i].ist2 =
        (uint64_t)(gdt_nmi_stack[i] + sizeof(gdt_nmi_stack[i])) & ~0xFULL;
    tss_table[i].ist3 =
        (uint64_t)(db_stack[i] + sizeof(db_stack[i])) & ~0xFULL;
    gdt_set_tss(GDT_TSS_BASE + 2 * (int)i, (uint64_t)&tss_table[i],
                sizeof(struct tss_entry) - 1);
  }

  for (uint32_t i = 0; i < MAX_CPUS; i++) {
    memcpy(cpu_gdt[i], gdt, sizeof(gdt));
    gp[i].limit = sizeof(gdt) - 1;
    gp[i].base = (uint64_t)cpu_gdt[i];
  }
  gdt_flush((uint64_t)&gp[0]);
  ltr(tss_selector(0));
}

__attribute__((no_stack_protector)) void gdt_load_ap(uint32_t cpu_id) {
  if (cpu_id >= MAX_CPUS) return;
  /* INIT/SIPI after S3 clears TR, but the per-CPU GDT survives in RAM with
   * the TSS descriptor's busy bit set by the previous LTR.  Loading that
   * busy descriptor again raises #GP before the AP has installed its IDT.
   * Make it available before reloading the GDT and task register. */
  cpu_gdt[cpu_id][GDT_TSS_BASE + 2 * cpu_id].access = 0x89;
  gdt_flush((uint64_t)&gp[cpu_id]);
  if (cpu_id < MAX_CPUS)
    ltr(tss_selector(cpu_id));
}

/* ACPI S3 does not preserve the processor's GDTR/TR state. Reuse the BSP's
 * existing GDT and TSS without clearing its live RSP0/IST stacks. LTR marks
 * the TSS descriptor busy, so make it available again before reloading TR. */
__attribute__((no_stack_protector)) void gdt_reload_bsp(void) {
  cpu_gdt[0][GDT_TSS_BASE].access = 0x89;
  gdt_flush((uint64_t)&gp[0]);
  ltr(tss_selector(0));
}

/* Called with interrupts masked: TLS descriptors belong to this CPU's
 * incoming thread, never to a GDT shared with another CPU. */
void gdt_set_compat_tls(const uint64_t entries[3]) {
  uint16_t tr;
  __asm__ volatile("str %0" : "=r"(tr));
  unsigned cpu = ((tr >> 3) - GDT_TSS_BASE) / 2;
  if (cpu >= MAX_CPUS) return;
  memcpy(&cpu_gdt[cpu][7], entries, 3 * sizeof(uint64_t));
}
