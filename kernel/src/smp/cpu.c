#include "smp/cpu.h"
#include "hal/hal.h"
#include "acpi/acpi.h"
#include "apic/lapic.h"
#include "apic/lapic_timer.h"
#include "console/console.h"
#include "console/debug.h"
#include "console/klog.h"
#include "cpu/features.h"
#include "cpu/fault.h"
#include "cpu/fpu.h"
#include <ascension/arch/x86_64/gdt.h>
#include <ascension/arch/x86_64/idt.h>
#include "cpu/isr.h"
#include "cpu/tsc.h"
#include "drivers/timer/pit.h"
#include <ascension/io/io.h>
#include "lib/string.h"
#include "lib/tsc.h"
#include "mm/pmm.h"
#include "mm/numa.h"
#include "mm/pcid.h"
#include "mm/vmm.h"
#include "syscalls/syscall.h"
#include "sched/sched.h"
#include <stdbool.h>
#include <stddef.h>

// External Trampoline Symbols
extern uint8_t trampoline_start[];
extern uint8_t trampoline_end[];
extern uint8_t trampoline_wake_entry[];
extern uint8_t trampoline_data_cr3[];
extern uint8_t trampoline_data_rip[];
extern uint8_t trampoline_data_ap_count[];
extern uint8_t trampoline_data_mode[];
extern uint8_t trampoline_data_resume_rsp[];
extern uint8_t trampoline_data_resume_rip[];
extern uint8_t trampoline_data_resume_cr4[];
extern uint8_t trampoline_data_resume_cr0[];
extern uint8_t trampoline_data_resume_efer[];
extern uint8_t trampoline_ap_records[];
extern uint8_t trampoline_ap_records_end[];

// Storage
static struct cpu_info cpus[MAX_CPUS];
static uint32_t cpu_count = 0;
static bool trampoline_ready;
static int s3_park_vector = -1;
static volatile bool s3_park_requested;
static volatile uint64_t s3_park_ack_mask;
static bool s3_aps_quiesced;
static uint64_t s3_saved_bsp_cr3;
static uint64_t s3_saved_fs_base;
static uint64_t s3_saved_kernel_gs_base;
static uint64_t s3_saved_apic_base;

#define MSR_MTRRCAP 0xFEU
#define MSR_MTRR_DEF_TYPE 0x2FFU
#define MSR_MTRR_PHYSBASE(i) (0x200U + 2U * (uint32_t)(i))
#define MSR_MTRR_PHYSMASK(i) (0x201U + 2U * (uint32_t)(i))
#define CPU_MAX_VAR_MTRRS 16U

static const uint32_t s3_fixed_mtrr_msrs[11] = {
    0x250U, 0x258U, 0x259U,
    0x268U, 0x269U, 0x26AU, 0x26BU,
    0x26CU, 0x26DU, 0x26EU, 0x26FU,
};
static bool s3_mtrr_saved;
static bool s3_mtrr_fixed_valid;
static uint32_t s3_mtrr_vcnt;
static uint64_t s3_mtrr_def_type;
static uint64_t s3_mtrr_fixed[11];
static uint64_t s3_mtrr_var_base[CPU_MAX_VAR_MTRRS];
static uint64_t s3_mtrr_var_mask[CPU_MAX_VAR_MTRRS];
/* These early routines also publish shared feature caches and ISR state. */
static volatile uint32_t ap_shared_init_lock;

// Helpers

static void print_uint32(uint32_t num) {
  if (num == 0) {
    console_putchar('0');
    return;
  }
  char buf[10];
  int i = 0;
  while (num > 0) {
    buf[i++] = '0' + (num % 10);
    num /= 10;
  }
  while (i > 0) {
    console_putchar(buf[--i]);
  }
}

static void print_hex32(uint32_t num) {
  const char *hex = "0123456789ABCDEF";
  for (int i = 28; i >= 0; i -= 4) {
    console_putchar(hex[(num >> i) & 0xF]);
  }
}

// MSR helpers for GS base

// IA32_GS_BASE = 0xC0000101  (the actual GS.base used by the CPU)
// IA32_KERNEL_GS_BASE = 0xC0000102  (swapped in/out by SWAPGS)
#define MSR_GS_BASE 0xC0000101
#define MSR_KERNEL_GS_BASE 0xC0000102
#define MSR_TSC_AUX 0xC0000103

static inline void wrmsr(uint32_t msr, uint64_t value) {
  uint32_t lo = (uint32_t)(value & 0xFFFFFFFF);
  uint32_t hi = (uint32_t)(value >> 32);
  __asm__ volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi));
}

static inline uint64_t rdmsr(uint32_t msr) {
  uint32_t lo, hi;
  __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
  return ((uint64_t)hi << 32) | lo;
}

/* ── Cross-CPU TSC synchronisation ─────────────────────────────────────────
 *
 * Every clock in the kernel and the vDSO is "raw TSC of the current CPU minus
 * the BSP's boot_tsc". Firmware does not always start the cores' TSCs
 * together: on an AMD Stoney laptop the second core ran ~74 ms behind the
 * BSP, so CLOCK_MONOTONIC jumped backwards whenever a thread migrated. Xorg
 * timestamps input on one thread and checks grab times on another, so
 * xfwm4's XUngrabPointer() at the end of a window move was rejected as
 * stale and the pointer stayed grabbed with the move cursor.
 *
 * Each AP measures its offset from the BSP with a ping-pong over a shared
 * cache line, keeping the sample with the shortest round trip (error is at
 * most half of it), and corrects its own TSC. This runs on every AP start,
 * including S3 resume, which re-INITs the APs through cpu_init_aps(). */
#define MSR_IA32_TSC 0x10
#define MSR_IA32_TSC_ADJUST 0x3B
#define TSC_SYNC_SAMPLES 64
#define TSC_SYNC_ROUNDS 3
#define TSC_SYNC_NONE 0xFFFFFFFFu

static struct {
  uint32_t target;  // cpu_id the BSP is serving, TSC_SYNC_NONE otherwise
  uint32_t req;     // AP: number of the sample it is asking for
  uint32_t ack;     // BSP: number of the sample answered in bsp_tsc
  uint32_t done;    // AP: finished, the BSP may move on
  uint64_t bsp_tsc;
} __attribute__((aligned(64))) tsc_sync = {.target = TSC_SYNC_NONE};

static inline uint64_t tsc_sync_read(void) {
  __asm__ volatile("mfence; lfence" ::: "memory");
  uint64_t t = rdtsc();
  __asm__ volatile("lfence" ::: "memory");
  return t;
}

static bool tsc_sync_has_adjust(void) {
  uint32_t max_leaf, ebx, ecx, edx;
  __asm__ volatile("cpuid"
                   : "=a"(max_leaf), "=b"(ebx), "=c"(ecx), "=d"(edx)
                   : "a"(0), "c"(0));
  if (max_leaf < 7)
    return false;
  uint32_t eax;
  __asm__ volatile("cpuid"
                   : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                   : "a"(7), "c"(0));
  return (ebx & (1u << 1)) != 0;
}

/* Offsets within this are measurement noise and are left alone. */
static uint64_t tsc_sync_tolerance(void) {
  uint64_t khz = tsc_get_freq_khz();
  return khz ? khz / 500 : 4000; // 2 us
}

/* BSP side: answer sample requests from one AP until it reports done. */
static void tsc_sync_serve(uint32_t cpu_id) {
  __atomic_store_n(&tsc_sync.req, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&tsc_sync.ack, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&tsc_sync.done, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&tsc_sync.target, cpu_id, __ATOMIC_RELEASE);

  uint64_t khz = tsc_get_freq_khz();
  uint64_t start = rdtsc();
  uint64_t limit = khz ? khz * 1000 : 0; // 1 s
  uint32_t served = 0;
  hal_irq_state_t flags = hal_irq_save();
  for (uint64_t spins = 0;
       !__atomic_load_n(&tsc_sync.done, __ATOMIC_ACQUIRE); spins++) {
    uint32_t r = __atomic_load_n(&tsc_sync.req, __ATOMIC_ACQUIRE);
    if (r != served) {
      __atomic_store_n(&tsc_sync.bsp_tsc, tsc_sync_read(), __ATOMIC_RELAXED);
      __atomic_store_n(&tsc_sync.ack, r, __ATOMIC_RELEASE);
      served = r;
      continue;
    }
    if ((limit && rdtsc() - start > limit) || (!limit && spins > 500000000ULL))
      break;
    hal_cpu_relax();
  }
  hal_irq_restore(flags);
  __atomic_store_n(&tsc_sync.target, TSC_SYNC_NONE, __ATOMIC_RELEASE);
}

/* AP side: one batch of samples. *offset = BSP TSC - this CPU's TSC. */
static bool tsc_sync_measure(uint32_t *seq, int64_t *offset, uint64_t *rtt_out) {
  uint64_t best_rtt = UINT64_MAX;
  int64_t best = 0;
  for (uint32_t i = 0; i < TSC_SYNC_SAMPLES; i++) {
    uint32_t n = ++*seq;
    uint64_t t0 = tsc_sync_read();
    __atomic_store_n(&tsc_sync.req, n, __ATOMIC_RELEASE);
    uint64_t spins = 0;
    while (__atomic_load_n(&tsc_sync.ack, __ATOMIC_ACQUIRE) != n) {
      if (++spins > 100000000ULL)
        return false; // BSP gave up on us
      hal_cpu_relax();
    }
    uint64_t bsp = __atomic_load_n(&tsc_sync.bsp_tsc, __ATOMIC_RELAXED);
    uint64_t t1 = tsc_sync_read();
    uint64_t rtt = t1 - t0;
    if (rtt < best_rtt) {
      best_rtt = rtt;
      best = (int64_t)(bsp - (t0 + rtt / 2));
    }
  }
  *offset = best;
  *rtt_out = best_rtt;
  return true;
}

static void tsc_sync_ap(struct cpu_info *cpu) {
  /* Wait for the BSP to reach this CPU (it serves APs one at a time once
   * they are all online). Bounded so a BSP that never comes cannot wedge
   * the AP; spins rather than TSC because the TSC is what is in question. */
  for (uint64_t spins = 0;
       __atomic_load_n(&tsc_sync.target, __ATOMIC_ACQUIRE) != cpu->cpu_id;
       spins++) {
    if (spins > 500000000ULL) {
      kprintf("[TSC] CPU %u: BSP never started sync; TSC left as is\n",
              cpu->cpu_id);
      return;
    }
    hal_cpu_relax();
  }

  bool adjust = tsc_sync_has_adjust();
  int64_t tol = (int64_t)tsc_sync_tolerance();
  uint32_t seq = 0;
  int64_t first = 0, off = 0;
  uint64_t rtt = 0;
  int corrections = 0;
  bool ok = true;

  hal_irq_state_t flags = hal_irq_save();
  for (int round = 0; round < TSC_SYNC_ROUNDS; round++) {
    if (!tsc_sync_measure(&seq, &off, &rtt)) {
      ok = false;
      break;
    }
    if (round == 0)
      first = off;
    if (off >= -tol && off <= tol)
      break;
    if (adjust)
      wrmsr(MSR_IA32_TSC_ADJUST, rdmsr(MSR_IA32_TSC_ADJUST) + (uint64_t)off);
    else
      wrmsr(MSR_IA32_TSC, rdtsc() + (uint64_t)off);
    corrections++;
  }
  if (ok && corrections)
    ok = tsc_sync_measure(&seq, &off, &rtt);
  __atomic_store_n(&tsc_sync.done, 1, __ATOMIC_RELEASE);
  hal_irq_restore(flags);

  uint64_t khz = tsc_get_freq_khz();
  long long first_us = khz ? (long long)(first * 1000 / (int64_t)khz) : 0;
  if (!ok) {
    kprintf("[TSC] CPU %u: sync with BSP timed out (offset %lld cycles)\n",
            cpu->cpu_id, (long long)first);
  } else if (!corrections) {
    kprintf("[TSC] CPU %u: in sync with BSP (offset %lld cycles, rtt %llu)\n",
            cpu->cpu_id, (long long)first, (unsigned long long)rtt);
  } else {
    bool good = off >= -tol && off <= tol;
    kprintf("[TSC] CPU %u: was %lld cycles (%lld us) off the BSP; corrected "
            "via %s, residual %lld cycles%s\n",
            cpu->cpu_id, (long long)first, first_us,
            adjust ? "TSC_ADJUST" : "TSC write", (long long)off,
            good ? "" : " (STILL OUT OF SYNC)");
  }
}

static bool cpu_supports_mtrr(void) {
  uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
  __asm__ volatile("cpuid"
                   : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                   : "a"(1), "c"(0)
                   : "memory");
  return (edx & (1U << 12)) != 0;
}

static void cpu_save_s3_mtrrs(void) {
  s3_mtrr_saved = false;
  s3_mtrr_fixed_valid = false;
  s3_mtrr_vcnt = 0;
  if (!cpu_supports_mtrr())
    return;
  uint64_t cap = rdmsr(MSR_MTRRCAP);
  s3_mtrr_def_type = rdmsr(MSR_MTRR_DEF_TYPE);
  if (cap & (1ULL << 8)) {
    s3_mtrr_fixed_valid = true;
    for (size_t i = 0; i < 11; i++)
      s3_mtrr_fixed[i] = rdmsr(s3_fixed_mtrr_msrs[i]);
  }
  uint32_t vcnt = (uint32_t)(cap & 0xFFU);
  if (vcnt > CPU_MAX_VAR_MTRRS)
    vcnt = CPU_MAX_VAR_MTRRS;
  s3_mtrr_vcnt = vcnt;
  for (uint32_t i = 0; i < vcnt; i++) {
    s3_mtrr_var_base[i] = rdmsr(MSR_MTRR_PHYSBASE(i));
    s3_mtrr_var_mask[i] = rdmsr(MSR_MTRR_PHYSMASK(i));
  }
  s3_mtrr_saved = true;
}

static void cpu_restore_s3_mtrrs(void) {
  if (!s3_mtrr_saved || !(s3_mtrr_def_type & (1ULL << 11)) ||
      !cpu_supports_mtrr())
    return;
  uint64_t cap = rdmsr(MSR_MTRRCAP);
  uint32_t vcnt = (uint32_t)(cap & 0xFFU);
  if (vcnt > s3_mtrr_vcnt)
    vcnt = s3_mtrr_vcnt;
  wrmsr(MSR_MTRR_DEF_TYPE, s3_mtrr_def_type & ~(1ULL << 11));
  if (s3_mtrr_fixed_valid && (cap & (1ULL << 8))) {
    for (size_t i = 0; i < 11; i++)
      wrmsr(s3_fixed_mtrr_msrs[i], s3_mtrr_fixed[i]);
  }
  for (uint32_t i = 0; i < vcnt; i++) {
    wrmsr(MSR_MTRR_PHYSBASE(i), s3_mtrr_var_base[i]);
    wrmsr(MSR_MTRR_PHYSMASK(i), s3_mtrr_var_mask[i]);
  }
  wrmsr(MSR_MTRR_DEF_TYPE, s3_mtrr_def_type);
}

static void cpu_s3_park_ipi(struct registers *regs) { (void)regs; }

static bool cpu_ap_park_if_idle(struct cpu_info *cpu) {
  if (!cpu || cpu->cpu_id == 0 ||
      !__atomic_load_n(&s3_park_requested, __ATOMIC_ACQUIRE))
    return false;

  hal_irq_state_t irq = hal_irq_save();
  spinlock_acquire(&cpu->queue_lock);
  bool may_park = cpu->current_thread == cpu->idle_thread &&
                  cpu->runnable_count == 0 && cpu->status == CPU_STATUS_ONLINE;
  if (may_park)
    __atomic_store_n(&cpu->status, CPU_STATUS_OFFLINE, __ATOMIC_RELEASE);
  spinlock_release(&cpu->queue_lock);
  if (!may_park) {
    hal_irq_restore(irq);
    return false;
  }

  /* Each processor must push its dirty cache lines before the BSP asks the
   * platform to enter S3/S4. Keep local interrupts masked while parked so
   * timer ticks (sched_tick / eevfd) cannot run during snapshot or sleep. */
  __asm__ volatile("wbinvd" ::: "memory");
  __atomic_fetch_or(&s3_park_ack_mask, 1ULL << cpu->cpu_id, __ATOMIC_RELEASE);
  while (__atomic_load_n(&s3_park_requested, __ATOMIC_ACQUIRE))
    hal_cpu_relax();
  __atomic_store_n(&cpu->status, CPU_STATUS_ONLINE, __ATOMIC_RELEASE);
  hal_irq_restore(irq);
  return true;
}

/* Before every CPU has installed its own GS base, cpu_get_current() must use
 * RDMSR. This is one global fast-path gate, so it is enabled only after AP
 * startup finishes; setting it in cpu_set_gs_base() would let the BSP's flag
 * make a later-starting AP dereference its still-uninitialized GS base. */
volatile bool cpu_gs_installed = false;
uint64_t cpu_gs_table[MAX_CPUS];

extern uintptr_t __stack_chk_guard;

__attribute__((no_stack_protector)) void
cpu_early_init_bsp_canary(uint64_t canary) {
  cpus[0].self = &cpus[0];
  cpus[0].stack_canary = canary;
  wrmsr(MSR_GS_BASE, (uint64_t)&cpus[0]);
}

// Set GS base and IA32_TSC_AUX (Linux x86-64 ABI: (node_id << 12) | cpu_id)
// for the current CPU so user-mode RDTSCP/RDPID and __vdso_getcpu work
// without entering ring 0.
static __attribute__((no_stack_protector)) void
cpu_set_gs_base(struct cpu_info *info) {
  if (info) {
    size_t idx = (size_t)(info - &cpus[0]);
    if (idx < MAX_CPUS)
      cpu_gs_table[idx] = (uint64_t)info;
    if (info->stack_canary == 0)
      info->stack_canary = (uint64_t)__stack_chk_guard;
  }
  wrmsr(MSR_GS_BASE, (uint64_t)info);
  wrmsr(MSR_KERNEL_GS_BASE, (uint64_t)info);
  if (info && (cpu_has_rdtscp() || cpu_has_rdpid())) {
    uint32_t node = (uint32_t)numa_cpu_to_node(info->cpu_id);
    uint64_t tsc_aux = ((uint64_t)(node & 0xFFFU) << 12) | (info->cpu_id & 0xFFFU);
    wrmsr(MSR_TSC_AUX, tsc_aux);
  }
}

// Allocate a kernel stack (returns HHDM virtual address of top)
static uint64_t alloc_cpu_stack(void) {
  // We need CPU_STACK_SIZE bytes = multiple pages
  size_t pages = CPU_STACK_SIZE / PAGE_SIZE;
  void *phys = pmm_alloc_blocks(pages);
  if (!phys)
    return 0;

  // Convert to HHDM virtual address and return the TOP (stacks grow down)
  uint64_t virt_base = (uint64_t)phys + pmm_get_hhdm_offset();
  return virt_base + CPU_STACK_SIZE;
}

// Public API

/* Slow fallback for early boot before cpu_gs_installed is published. */
struct cpu_info *cpu_get_current_slow(void) {
  if (cpu_gs_installed) {
    struct cpu_info *info;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(info));
    return info;
  }
  return (struct cpu_info *)rdmsr(MSR_GS_BASE);
}

uint32_t cpu_get_count(void) { return cpu_count; }

struct cpu_info *cpu_get_info(uint32_t cpu_id) {
  if (cpu_id >= cpu_count)
    return NULL;
  return &cpus[cpu_id];
}

__attribute__((no_stack_protector)) struct cpu_info *cpu_get_bsp(void) {
  return &cpus[0];
}

static inline uint32_t get_bsp_apic_id(void) {
  uint64_t apic_base = rdmsr(0x1B);
  if (apic_base & (1ULL << 11)) {
    if (apic_base & (1ULL << 10))
      return (uint32_t)rdmsr(0x802);
    uint64_t phys = apic_base & 0xFFFFF000ULL;
    if (phys == 0)
      phys = acpi_get_lapic_base();
    if (phys == 0)
      phys = 0xFEE00000ULL;
    volatile uint32_t *lapic_mmio =
        (volatile uint32_t *)(phys + pmm_get_hhdm_offset());
    return lapic_mmio[LAPIC_ID / 4] >> 24;
  }

  uint32_t max_leaf = 0, eax = 0, ebx = 0, ecx = 0, edx = 0;
  __asm__ volatile("cpuid"
                   : "=a"(max_leaf), "=b"(ebx), "=c"(ecx), "=d"(edx)
                   : "a"(0), "c"(0));
  if (max_leaf >= 0x1F) {
    __asm__ volatile("cpuid"
                     : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                     : "a"(0x1F), "c"(0));
    if ((ebx & 0xFFFFU) != 0)
      return edx;
  }
  if (max_leaf >= 0x0B) {
    __asm__ volatile("cpuid"
                     : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                     : "a"(0x0B), "c"(0));
    if ((ebx & 0xFFFFU) != 0)
      return edx;
  }
  __asm__ volatile("cpuid" : "=b"(ebx) : "a"(1), "c"(0) : "edx");
  return ebx >> 24;
}

// AP Entry Point

__attribute__((no_stack_protector)) void ap_main(struct cpu_info *bootstrap) {
  // We are now in 64-bit Long Mode!

  // 0. Load the proper full kernel GDT (replaces the temporary trampoline GDT)
  // This must be done FIRST because gdt_flush zeroes data segments like GS,
  // and we depend on the 64-bit code segment for subsequent interrupt handling.
  // Each AP also loads its own TSS so TSS.RSP0 is private to this core.
  gdt_load_ap(bootstrap ? bootstrap->cpu_id : 0);

  /* S3 INIT/SIPI resets AP MSRs while the BSP's GS fast path remains
   * published. Install this AP's base and IDT before restoring MTRRs, logging,
   * or touching LAPIC/x2APIC MSRs so early faults never triple-fault. */
  cpu_set_gs_base(bootstrap);
  idt_load();
  cpu_restore_s3_mtrrs();
  kprintf("%s", ("AP IN MAIN!\n"));
  DBG("[AP] entered long mode\n");

  /* APs now enter concurrently. Serialize the routines that publish shared
   * feature caches and LAPIC handler state; CPU-local setup can still overlap. */
  while (__atomic_exchange_n(&ap_shared_init_lock, 1, __ATOMIC_ACQUIRE))
    hal_cpu_relax();
  cpu_features_init();
  DBG("[AP] gdt + cpu features ok\n");

  struct cpu_info *current = cpu_get_current();

  // 1.5 Switch to the kernel page tables (trampoline.asm already entered
  // ap_main on current->stack_top, so calling cpu_switch_stack() here would
  // reset RSP to stack_top mid-frame and push ap_main's locals above it).

  cpu_set_active_cr3(current->kernel_cr3);
  __asm__ volatile("mov %0, %%cr3" ::"r"(current->kernel_cr3) : "memory");
  cpu_pcid_invalidate_all(current);
  DBG("[AP] cpu %u: cr3 + kernel stack ok\n", current->cpu_id);

  // 2. Initialize the LAPIC for this core (needs the HHDM base mapping)
  lapic_init((uint64_t)acpi_get_lapic_base());
  __atomic_store_n(&ap_shared_init_lock, 0, __ATOMIC_RELEASE);
  DBG("[AP] cpu %u: lapic ok\n", current->cpu_id);

  // 3. Initialize FPU on this core
  fpu_init_cpu();

  // 3.5. Program this core's SYSCALL/SYSRET MSRs.  They are per-CPU: without
  // this, a user thread scheduled here executes `syscall` with EFER.SCE clear
  // and takes a #UD (observed as a SIGILL in radeonsi's compiler threads).
  syscall_init_cpu();
  extern void fred_init_cpu(void);
  fred_init_cpu();

  // 4. Enable interrupts locally on this core
  hal_irq_enable();

  // Mark as online to unblock the BSP's boot loop
  __atomic_store_n(&current->status, CPU_STATUS_ONLINE, __ATOMIC_RELEASE);

  kprintf("%s", ("     AP Woke up! CPU "));
  kprintf("%llu", (unsigned long long)(current->cpu_id));
  kprintf("%s", (" (APIC ID "));
  kprintf("0x%08X", (unsigned)(current->apic_id));
  kprintf("%s", (") ONLINE.\n"));
  DBG("[AP] cpu %u: ONLINE, entering idle\n", current->cpu_id);

  // 4.5. Line this core's TSC up with the BSP's before anything here uses
  // time (TSC-deadline timer, scheduler, user clock_gettime via the vDSO).
  tsc_sync_ap(current);

  // 5. Initialize the LAPIC timer for this core after boot/resume logging so
  // scheduler ticks do not preempt ap_main() mid-klog.
  lapic_timer_init_ap();
  DBG("[AP] cpu %u: timer ok\n", current->cpu_id);

  // Endless loop, waiting for IPIs or scheduler interrupts.
  //
  // The LAPIC is one-shot and only armed when this CPU has a deadline, so an
  // idle AP used to park in hlt forever and take exactly one tick ever.  That
  // made the BSP the only core running the hang detector (and the only core
  // polling the serial trigger): if the BSP stalled, the machine went silent
  // with no report at all.  Re-arming a slow deadline keeps every core taking
  // one tick a second, which is enough for all of them to notice a hang and
  // enough for any of them to read the serial console.
  while (1) {
    if (cpu_ap_park_if_idle(current))
      continue;
    sched_try_idle_steal();
    extern void sched_reap_orphaned_zombies(void);
    sched_reap_orphaned_zombies();
    /* rearm_if_earlier(), not arm_at(): a sleeping thread's deadline may have
     * been armed by sched_arm_next_deadline() on the way into this idle loop,
     * and a plain rearm here would push that wakeup out to a full second. */
    /* Deferred address-space teardown (execve / process reaper) drains here:
     * this core would be halted anyway, so turning a dead process's page
     * tables into free frames costs nothing.  While a backlog exists, tick at
     * 1 ms (the same trick as the BSP's serial-pending idle tick) so the
     * drain outruns producers; otherwise keep a slow tick for hang
     * detection.  The pending check is lock-free: an empty queue must not pay
     * a spinlock acquire/release (and its cache-line bounce) on every wake. */
    bool defer_pending = vmm_defer_pending() != 0;
    if (defer_pending)
      vmm_defer_drain(VMM_DEFER_IDLE_NODES);
    /* Pre-zero pool refill on otherwise-dead CPU time (see BSP idle loop):
     * fault paths pop zeroed frames instead of paying memset. */
    bool zero_refill = pmm_zero_pool_needs_refill();
    if (zero_refill)
      pmm_zero_pool_refill(32);
    /* Slow tick at 2 s: lockdiag flags a CPU hung after 3 s
     * (LOCKDIAG_HUNG_CPU_MS), so 2 s still reports promptly while halving
     * idle wakeups vs the old 1 s. Phase 8G: when recovering from a stale
     * timer_deadline (dropped tick), rearm_if_earlier(now+2000) would arm a
     * full 2 s even with an overdue sleeper queued on this CPU (observed:
     * nanosleep(1ms) occasionally taking 2000ms). Arm at the earliest
     * queued sleeper deadline instead when one is sooner. */
    uint64_t arm_ms = lapic_timer_get_ms() + ((defer_pending || zero_refill) ? 1 : 2000);
    struct rb_node *due_node =
        __atomic_load_n(&current->deadline_leftmost, __ATOMIC_ACQUIRE);
    if (due_node) {
        uint64_t due = rb_entry(due_node, struct thread, deadline_node)->wakeup_ticks;
        if (due < arm_ms)
            arm_ms = due;
    }
    lapic_timer_rearm_if_earlier(arm_ms);
    hal_cpu_halt();
  }
}

// Initialization

void cpu_init(void) {
  console_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                              " Initializing per-CPU data structures...\n");

  // Step 1: Query ACPI for all CPU APIC IDs
  cpu_count = acpi_get_cpu_count();
  if (cpu_count == 0) {
    console_puts(KLOG_CLR_RED
                 "[ FAIL ]" KLOG_CLR_RESET
                 " No CPUs found in MADT, assuming 1 (BSP only).\n");
    cpu_count = 1;
  }
  if (cpu_count > MAX_CPUS) {
    console_puts(KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                              " CPU count exceeds MAX_CPUS, clamping.\n");
    cpu_count = MAX_CPUS;
  }

  // Copy APIC IDs from the ACPI module into our per-CPU array
  const uint32_t *apic_ids = acpi_get_cpu_apic_ids();
  uint32_t bsp_apic_id = get_bsp_apic_id();

  // Step 2: Populate cpu_info for each discovered CPU
  // Place BSP at index 0, APs at 1..N
  bool bsp_found = false;
  uint32_t ap_index = 1;

  for (uint32_t i = 0; i < cpu_count; i++) {
    uint32_t id = apic_ids[i];

    if (!bsp_found && id == bsp_apic_id) {
      cpus[0].cpu_id = 0;
      cpus[0].apic_id = id;
      cpus[0].status = CPU_STATUS_BSP;
      cpus[0].self = &cpus[0];
      bsp_found = true;
    } else if (id != bsp_apic_id) {
      if (ap_index < MAX_CPUS) {
        cpus[ap_index].cpu_id = ap_index;
        cpus[ap_index].apic_id = id;
        cpus[ap_index].status = CPU_STATUS_OFFLINE;
        cpus[ap_index].self = &cpus[ap_index];
        ap_index++;
      }
    }
  }

  if (!bsp_found) {
    console_puts(KLOG_CLR_YELLOW
                 "[ WARN ]" KLOG_CLR_RESET
                 " BSP APIC ID not found in MADT; forcing CPU 0 as BSP.\n");
    cpus[0].cpu_id = 0;
    cpus[0].apic_id = bsp_apic_id;
    cpus[0].status = CPU_STATUS_BSP;
    cpus[0].self = &cpus[0];
  }
  cpu_count = ap_index;

  // Register all discovered CPUs with NUMA subsystem
  for (uint32_t i = 0; i < cpu_count; i++) {
    numa_register_cpu(cpus[i].cpu_id, cpus[i].apic_id);
  }

  // Step 3: Allocate kernel stacks
  for (uint32_t i = 0; i < cpu_count; i++) {
    cpus[i].stack_top = alloc_cpu_stack();
    if (cpus[i].stack_top == 0) {
      console_puts(KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                                " Failed to allocate stack for CPU ");
      print_uint32(i);
      console_puts("!\n");
    }
  }

  // Step 4: Read the kernel CR3 for the BSP
  uint64_t cr3;
  __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
  for (uint32_t i = 0; i < cpu_count; i++) {
    cpus[i].kernel_cr3 = cr3;
    if (i > 0)
      cpus[i].stack_canary = stack_chk_gen_canary();
  }
  // The BSP is running on the kernel CR3 right now; APs publish their own
  // when they load it in ap_main().
  cpus[0].active_cr3 = cr3;

  // Step 5: Set GS base for the BSP
  // We do this EARLY in cpu_init so that any early interrupts or code that
  // depends on cpu_get_current() (e.g. loggers or the early scheduler) works.
  cpu_set_gs_base(&cpus[0]);

  // Report
  console_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                              " Per-CPU structures initialized.\n");
  console_puts("     Total CPUs: ");
  print_uint32(cpu_count);
  console_puts("\n");

  for (uint32_t i = 0; i < cpu_count; i++) {
    console_puts("     CPU ");
    print_uint32(cpus[i].cpu_id);
    console_puts(": APIC ID=0x");
    print_hex32(cpus[i].apic_id);
    console_puts(", Stack=0x");
    print_hex32((uint32_t)(cpus[i].stack_top >> 32));
    console_puts(", Node ");
    print_uint32((uint32_t)numa_cpu_to_node(cpus[i].cpu_id));
    if (cpus[i].status == CPU_STATUS_BSP) {
      console_puts(" [BSP]");
    } else {
      console_puts(" [OFFLINE]");
    }
    console_puts("\n");
  }

  // Step 6: Verify GS base works
  struct cpu_info *current = cpu_get_current();
  if (current && current == &cpus[0] && current->status == CPU_STATUS_BSP) {
    console_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                                " GS base self-pointer verified for BSP.\n");
  } else {
    console_puts(KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                              " GS base verification " KLOG_CLR_RED
                              "FAILED!" KLOG_CLR_RESET "\n");
  }
}

// ── AP startup ──────────────────────────────────────────────────────────────
//
// These helpers run before any AP is online, so they must not rely on IPIs,
// the scheduler, or the LAPIC timer (which may not have calibrated).  Delays
// are TSC busy-waits, paced with I/O port writes only if the TSC frequency is
// unknown.

static void ap_delay_us(uint32_t us) {
  uint64_t khz = tsc_get_freq_khz();
  if (khz != 0) {
    uint64_t cycles = (khz * (uint64_t)us) / 1000;
    uint64_t start = rdtsc();
    while (rdtsc() - start < cycles)
      hal_cpu_relax();
    return;
  }
  // No TSC timebase.  Port 0x80 is the legacy POST port; each write is a
  // few hundred nanoseconds on real hardware.  Crude, but bounded.
  for (uint64_t i = 0; i < (uint64_t)us * 10; i++)
    outb(0x80, 0);
}

static bool ap_wait_icr_idle(uint32_t timeout_us) {
  uint64_t khz = tsc_get_freq_khz();
  if (khz != 0) {
    uint64_t cycles = (khz * (uint64_t)timeout_us) / 1000;
    uint64_t start = rdtsc();
    while (rdtsc() - start < cycles) {
      if (lapic_icr_idle())
        return true;
      hal_cpu_relax();
    }
  } else {
    for (uint64_t i = 0; i < (uint64_t)timeout_us * 100; i++) {
      if (lapic_icr_idle())
        return true;
      hal_cpu_relax();
    }
  }
  return lapic_icr_idle();
}

static bool ap_is_online(const struct cpu_info *ap) {
  return __atomic_load_n(&ap->status, __ATOMIC_ACQUIRE) == CPU_STATUS_ONLINE;
}

static bool ap_wait_all_online(uint32_t timeout_ms) {
  uint64_t khz = tsc_get_freq_khz();
  uint64_t start = rdtsc();
  uint64_t cycles = khz ? khz * (uint64_t)timeout_ms : 0;
  uint64_t fallback_iterations = (uint64_t)timeout_ms * 200000;

  for (uint64_t iteration = 0;; iteration++) {
    bool all_online = true;
    for (uint32_t i = 1; i < cpu_count; i++) {
      if (cpus[i].status != CPU_STATUS_BSP && cpus[i].stack_top &&
          !ap_is_online(&cpus[i])) {
        all_online = false;
        break;
      }
    }
    if (all_online)
      return true;
    if ((khz && rdtsc() - start >= cycles) ||
        (!khz && iteration >= fallback_iterations))
      return false;
    hal_cpu_relax();
  }
}

static inline bool cpu_is_ap_target(uint32_t i) {
  return cpus[i].status != CPU_STATUS_BSP &&
         cpus[i].apic_id != cpus[0].apic_id &&
         cpus[i].stack_top != 0;
}

// Put an AP back into wait-for-SIPI state after a timed-out batch startup.
static void ap_park(uint32_t apic_id) {
  lapic_write_icr(apic_id, LAPIC_ICR_INIT | LAPIC_ICR_LEVEL | LAPIC_ICR_ASSERT);
  (void)ap_wait_icr_idle(1000);
  ap_delay_us(10000);
  if (!lapic_is_x2apic()) {
    lapic_write_icr(apic_id, LAPIC_ICR_INIT | LAPIC_ICR_LEVEL | LAPIC_ICR_DEASSERT);
    (void)ap_wait_icr_idle(1000);
  }
}

void cpu_init_aps(void) {
  uint64_t tramp_phys = 0x8000;
  uint64_t tramp_virt = tramp_phys + pmm_get_hhdm_offset();
  size_t trampoline_size = (size_t)(trampoline_end - trampoline_start);
  if (trampoline_size > PAGE_SIZE ||
      !vmm_map_page(vmm_get_active_pml4(), tramp_phys, tramp_phys,
                    PAGE_FLAG_RW | PAGE_FLAG_PRESENT)) {
    kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
              " S3/AP low-memory trampoline setup failed.\n"));
    goto publish_gs_fastpath;
  }
  memcpy((void *)tramp_virt, trampoline_start, trampoline_size);
  trampoline_ready = true;

  // Start all APs from immutable per-CPU records. The SIPI trampoline can
  // therefore resolve each AP independently, while the BSP batches the
  // protocol's fixed waits instead of paying 10 ms per core.
  if (cpu_count > 1) {
    DBG("[SMP] cpu_init_aps: entering bring-up\n");
    console_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                                " Waking up Application Processors...\n");

    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));

    // Find offsets into the relocated low-memory copy.
    uint64_t cr3_offset = trampoline_data_cr3 - trampoline_start;
    uint64_t rip_offset = trampoline_data_rip - trampoline_start;
    uint64_t count_offset = trampoline_data_ap_count - trampoline_start;
    uint64_t records_offset = trampoline_ap_records - trampoline_start;

    volatile uint64_t *ptr_cr3 = (volatile uint64_t *)(tramp_virt + cr3_offset);
    volatile uint64_t *ptr_rip = (volatile uint64_t *)(tramp_virt + rip_offset);
    volatile uint32_t *ptr_ap_count =
        (volatile uint32_t *)(tramp_virt + count_offset);

    struct trampoline_ap_record {
      uint32_t apic_id;
      uint32_t reserved;
      uint64_t stack_top;
      uint64_t cpu_info;
    };
    _Static_assert(sizeof(struct trampoline_ap_record) == 24,
                   "trampoline AP record layout changed");
    struct trampoline_ap_record *records =
        (struct trampoline_ap_record *)(tramp_virt + records_offset);
    size_t record_capacity =
        (size_t)(trampoline_ap_records_end - trampoline_ap_records) /
        sizeof(*records);
    if (cpu_count - 1 > record_capacity) {
      kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                " AP count exceeds trampoline handoff capacity.\n"));
      goto publish_gs_fastpath;
    }

    // These two values are identical for every AP in this startup batch.
    *ptr_cr3 = cr3;
    *ptr_rip = (uint64_t)ap_main;

    uint8_t vector = tramp_phys >> 12; // 0x08

    uint32_t record_count = 0;
    for (uint32_t i = 1; i < cpu_count; i++) {
      if (!cpu_is_ap_target(i))
        continue;
      records[record_count++] = (struct trampoline_ap_record){
          .apic_id = cpus[i].apic_id,
          .reserved = 0,
          .stack_top = cpus[i].stack_top,
          .cpu_info = (uint64_t)&cpus[i],
      };
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    *ptr_ap_count = record_count;

    DBG("[SMP] %u AP(s) to start; LAPIC mode: %s; trampoline at 0x%x\n",
        record_count, lapic_is_x2apic() ? "x2APIC (MSR)" : "xAPIC (MMIO)",
        (unsigned)tramp_phys);

    uint32_t hv_eax = 0, hv_ebx = 0, hv_ecx = 0, hv_edx = 0;
    __asm__ volatile("cpuid"
                     : "=a"(hv_eax), "=b"(hv_ebx), "=c"(hv_ecx), "=d"(hv_edx)
                     : "a"(1), "c"(0));
    bool in_hypervisor = (hv_ecx & (1U << 31)) != 0;

    // INIT is asserted for every AP first. The one mandatory 10 ms wait then
    // covers the whole machine, rather than being repeated for each AP.
    for (uint32_t i = 1; i < cpu_count; i++) {
      if (!cpu_is_ap_target(i))
        continue;
      DBG("[SMP] AP %u (APIC 0x%x): batched INIT assert\n", cpus[i].cpu_id,
          cpus[i].apic_id);
      lapic_write_icr(cpus[i].apic_id,
                      LAPIC_ICR_INIT | LAPIC_ICR_LEVEL | LAPIC_ICR_ASSERT);
      if (!ap_wait_icr_idle(1000))
        DBG("[SMP] AP %u: INIT delivery status stuck busy\n", cpus[i].cpu_id);
    }
    ap_delay_us(in_hypervisor ? 100 : 10000);

    // INIT Level De-assert is only valid in xAPIC mode; Intel SDM §12.12.9
    // prohibits it in x2APIC mode.
    if (!lapic_is_x2apic()) {
      for (uint32_t i = 1; i < cpu_count; i++) {
        if (!cpu_is_ap_target(i))
          continue;
        lapic_write_icr(cpus[i].apic_id,
                        LAPIC_ICR_INIT | LAPIC_ICR_LEVEL | LAPIC_ICR_DEASSERT);
        if (!ap_wait_icr_idle(1000))
          DBG("[SMP] AP %u: INIT deassert delivery status stuck busy\n",
              cpus[i].cpu_id);
      }
      ap_delay_us(in_hypervisor ? 20 : 200);
    }

    for (uint32_t i = 1; i < cpu_count; i++) {
      if (!cpu_is_ap_target(i))
        continue;
      lapic_write_icr(cpus[i].apic_id,
                      LAPIC_ICR_STARTUP | LAPIC_ICR_EDGE | vector);
      if (!ap_wait_icr_idle(1000))
        DBG("[SMP] AP %u: first SIPI delivery status stuck busy\n",
            cpus[i].cpu_id);
    }
    ap_delay_us(in_hypervisor ? 50 : 200);

    if (!in_hypervisor || !ap_wait_all_online(2)) {
      for (uint32_t i = 1; i < cpu_count; i++) {
        if (!cpu_is_ap_target(i))
          continue;
        lapic_write_icr(cpus[i].apic_id,
                        LAPIC_ICR_STARTUP | LAPIC_ICR_EDGE | vector);
        if (!ap_wait_icr_idle(1000))
          DBG("[SMP] AP %u: second SIPI delivery status stuck busy\n",
              cpus[i].cpu_id);
      }
      ap_delay_us(in_hypervisor ? 50 : 200);

      // All APs now have private stacks and records, so they can enter together.
      // Use one timeout for the batch, then park only APs that missed it.
      (void)ap_wait_all_online(1000);
    }

    uint32_t online = 1; // the BSP
    uint32_t failed = 0;

    for (uint32_t i = 1; i < cpu_count; i++) {
      if (cpus[i].status == CPU_STATUS_BSP ||
          cpus[i].apic_id == cpus[0].apic_id)
        continue;
      if (ap_is_online(&cpus[i])) {
        online++;
      } else {
        failed++;
        if (cpus[i].stack_top)
          ap_park(cpus[i].apic_id);
        console_puts(KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET " CPU ");
        print_uint32(cpus[i].cpu_id);
        console_puts(" (APIC ID 0x");
        print_hex32(cpus[i].apic_id);
        console_puts(") did not come online.\n");
      }
    }

    /* Every AP that came up is now spinning in tsc_sync_ap(); serve them one
     * at a time. Parked (failed) APs are skipped. */
    for (uint32_t i = 1; i < cpu_count; i++) {
      if (cpu_is_ap_target(i) && ap_is_online(&cpus[i]))
        tsc_sync_serve(cpus[i].cpu_id);
    }

    if (failed > 0) {
      /* A timed-out AP may have been reset while holding the early shared
       * init lock. Every AP still below ONLINE has now been parked, so clear
       * that abandoned lock before the BSP publishes the fast GS path. */
      __atomic_store_n(&ap_shared_init_lock, 0, __ATOMIC_RELEASE);
      console_puts(KLOG_CLR_YELLOW "[ WARN ]" KLOG_CLR_RESET " ");
      print_uint32(failed);
      console_puts(" Application Processor(s) failed to start; continuing with ");
      print_uint32(online);
      console_puts(" CPU(s).\n");
    }
  }

publish_gs_fastpath:
  /* The BSP and every AP that successfully started have their own GS base.
   * Keep using RDMSR during bootstrap, then publish the safe GS:0 fast path
   * once no additional AP can still be running with the trampoline GS state. */
  __atomic_store_n(&cpu_gs_installed, true, __ATOMIC_RELEASE);
  if (cpu_count > 1 && s3_park_vector < 0)
    s3_park_vector = interrupt_vector_alloc(cpu_s3_park_ipi);
}

uint32_t cpu_s3_wake_vector(void) {
  if (!trampoline_ready)
    return 0;
  return 0x8000u + (uint32_t)(trampoline_wake_entry - trampoline_start);
}

void cpu_save_s3_context(void) {
  uint64_t cr3;
  __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
  s3_saved_bsp_cr3 = cr3;
  s3_saved_fs_base = rdmsr(0xC0000100);
  s3_saved_kernel_gs_base = rdmsr(MSR_KERNEL_GS_BASE);
  s3_saved_apic_base = rdmsr(0x1B);
  cpu_save_s3_mtrrs();
}

bool cpu_prepare_s3_wake(uint64_t resume_rsp, uint64_t resume_rip) {
  uint32_t wake_vector = cpu_s3_wake_vector();
  if (!wake_vector || !resume_rsp || !resume_rip || !s3_aps_quiesced ||
      !acpi_s3_supported())
    return false;

  uint64_t tramp_virt = 0x8000u + pmm_get_hhdm_offset();
  volatile uint32_t *mode = (volatile uint32_t *)(tramp_virt +
      (uint64_t)(trampoline_data_mode - trampoline_start));
  volatile uint64_t *cr3_slot = (volatile uint64_t *)(tramp_virt +
      (uint64_t)(trampoline_data_cr3 - trampoline_start));
  volatile uint64_t *rsp_slot = (volatile uint64_t *)(tramp_virt +
      (uint64_t)(trampoline_data_resume_rsp - trampoline_start));
  volatile uint64_t *rip_slot = (volatile uint64_t *)(tramp_virt +
      (uint64_t)(trampoline_data_resume_rip - trampoline_start));
  volatile uint64_t *cr4_slot = (volatile uint64_t *)(tramp_virt +
      (uint64_t)(trampoline_data_resume_cr4 - trampoline_start));
  volatile uint64_t *cr0_slot = (volatile uint64_t *)(tramp_virt +
      (uint64_t)(trampoline_data_resume_cr0 - trampoline_start));
  volatile uint64_t *efer_slot = (volatile uint64_t *)(tramp_virt +
      (uint64_t)(trampoline_data_resume_efer - trampoline_start));
  uint64_t cr0, cr4;
  __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
  __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
  cpu_save_s3_context();
  *mode = 0;
  *cr3_slot = cpus[0].kernel_cr3 & PAGE_MASK;
  *rsp_slot = resume_rsp;
  *rip_slot = resume_rip;
  *cr4_slot = cr4;
  *cr0_slot = cr0;
  *efer_slot = rdmsr(0xC0000080);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  if (!acpi_set_waking_vector(wake_vector)) {
    *rsp_slot = 0;
    *rip_slot = 0;
    return false;
  }
  return true;
}

__attribute__((no_stack_protector)) void cpu_restore_s3_context(void) {
  cpu_set_gs_base(&cpus[0]);
  cpu_restore_s3_mtrrs();
  cpu_set_active_cr3(s3_saved_bsp_cr3);
  __asm__ volatile("mov %0, %%cr3" : : "r"(s3_saved_bsp_cr3) : "memory");
  cpu_pcid_invalidate_all(&cpus[0]);
  wrmsr(0xC0000100, s3_saved_fs_base);
  wrmsr(MSR_KERNEL_GS_BASE, s3_saved_kernel_gs_base);
  wrmsr(0x1B, s3_saved_apic_base);
  extern void fred_init_cpu(void);
  fred_init_cpu();
}

void cpu_cancel_s3_wake(void) {
  uint64_t tramp_virt = 0x8000u + pmm_get_hhdm_offset();
  if (trampoline_ready) {
    volatile uint32_t *mode = (volatile uint32_t *)(tramp_virt +
        (uint64_t)(trampoline_data_mode - trampoline_start));
    volatile uint64_t *rsp_slot = (volatile uint64_t *)(tramp_virt +
        (uint64_t)(trampoline_data_resume_rsp - trampoline_start));
    volatile uint64_t *rip_slot = (volatile uint64_t *)(tramp_virt +
        (uint64_t)(trampoline_data_resume_rip - trampoline_start));
    *mode = 0;
    *rsp_slot = 0;
    *rip_slot = 0;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
  }
  acpi_clear_waking_vector();
}

bool cpu_quiesce_aps(uint32_t timeout_ms) {
  if (cpu_count <= 1) {
    s3_aps_quiesced = true;
    return true;
  }
  if (!timeout_ms)
    return false;
  if (s3_park_vector < 0 || !lapic_is_ready())
    return false;

  uint64_t expected = 0;
  for (uint32_t i = 1; i < cpu_count; i++) {
    if (__atomic_load_n(&cpus[i].status, __ATOMIC_ACQUIRE) == CPU_STATUS_ONLINE)
      expected |= 1ULL << i;
  }
  if (!expected) {
    s3_aps_quiesced = true;
    return true;
  }

  __atomic_store_n(&s3_park_ack_mask, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&s3_park_requested, true, __ATOMIC_RELEASE);
  for (uint32_t i = 1; i < cpu_count; i++)
    if (expected & (1ULL << i))
      lapic_send_ipi(cpus[i].apic_id, (uint8_t)s3_park_vector);

  uint64_t khz = tsc_get_freq_khz();
  uint64_t start = rdtsc();
  uint64_t cycles = khz ? khz * (uint64_t)timeout_ms : 0;
  uint64_t max_iters = (uint64_t)timeout_ms * 200000;
  for (uint64_t it = 0;; it++) {
    uint64_t acked = __atomic_load_n(&s3_park_ack_mask, __ATOMIC_ACQUIRE);
    if ((acked & expected) == expected) {
      s3_aps_quiesced = true;
      return true;
    }
    if ((khz && rdtsc() - start >= cycles) ||
        (!khz && it >= max_iters))
      break;
    hal_cpu_relax();
  }

  cpu_release_aps();
  return false;
}

void cpu_release_aps(void) {
  uint64_t acked = __atomic_load_n(&s3_park_ack_mask, __ATOMIC_ACQUIRE);
  __atomic_store_n(&s3_park_requested, false, __ATOMIC_RELEASE);
  for (uint32_t i = 1; i < cpu_count; i++)
    if ((acked & (1ULL << i)) && s3_park_vector >= 0)
      lapic_send_ipi(cpus[i].apic_id, (uint8_t)s3_park_vector);

  uint64_t khz = tsc_get_freq_khz();
  uint64_t start = rdtsc();
  uint64_t cycles = khz ? khz * 1000ULL : 0;
  for (uint64_t it = 0; it < 200000000ULL; it++) {
    bool online = true;
    for (uint32_t i = 1; i < cpu_count; i++) {
      if ((acked & (1ULL << i)) &&
          __atomic_load_n(&cpus[i].status, __ATOMIC_ACQUIRE) != CPU_STATUS_ONLINE) {
        online = false;
        break;
      }
    }
    if (online || (khz && rdtsc() - start >= cycles))
      break;
    hal_cpu_relax();
  }
  __atomic_store_n(&s3_park_ack_mask, 0, __ATOMIC_RELEASE);
  s3_aps_quiesced = false;
}

void cpu_resume_aps(void) {
  // S3 firmware leaves application processors in their boot wait state. Reuse
  // the normal INIT/SIPI bring-up and per-CPU initialization path. The BSP is
  // still executing the suspend syscall under a process CR3, so run AP startup
  // with the permanent kernel page tables and restore the caller's CR3 after.
  __atomic_store_n(&s3_park_requested, false, __ATOMIC_RELEASE);
  __atomic_store_n(&s3_park_ack_mask, 0, __ATOMIC_RELEASE);
  s3_aps_quiesced = false;
  if (cpu_count > 1) {
    uint64_t saved_cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(saved_cr3));
    uint64_t kernel_cr3 = cpus[0].kernel_cr3 & PAGE_MASK;
    bool switched = (saved_cr3 & PAGE_MASK) != kernel_cr3;
    if (switched) {
      cpu_set_active_cr3(kernel_cr3);
      __asm__ volatile("mov %0, %%cr3" : : "r"(kernel_cr3) : "memory");
    }
    cpu_init_aps();
    if (switched) {
      cpu_set_active_cr3(saved_cr3);
      __asm__ volatile("mov %0, %%cr3" : : "r"(saved_cr3) : "memory");
    }
  }
}
