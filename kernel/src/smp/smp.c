#include "smp_internal.h"

// Storage
struct cpu_info smp_cpus[MAX_CPUS];
uint32_t cpu_count = 0;
volatile bool s3_park_requested;
volatile uint64_t s3_park_ack_mask;

const uint32_t s3_fixed_mtrr_msrs[11] = {
    0x250U, 0x258U, 0x259U,
    0x268U, 0x269U, 0x26AU, 0x26BU,
    0x26CU, 0x26DU, 0x26EU, 0x26FU,
};
bool s3_mtrr_saved;
bool s3_mtrr_fixed_valid;
uint32_t s3_mtrr_vcnt;
uint64_t s3_mtrr_def_type;
uint64_t s3_mtrr_fixed[11];
uint64_t s3_mtrr_var_base[CPU_MAX_VAR_MTRRS];
uint64_t s3_mtrr_var_mask[CPU_MAX_VAR_MTRRS];
/* These early routines also publish shared feature caches and ISR state. */
volatile uint32_t ap_shared_init_lock;

// Helpers

void print_uint32(uint32_t num) {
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

// MSR helpers for GS base

// IA32_GS_BASE = 0xC0000101  (the actual GS.base used by the CPU)
// IA32_KERNEL_GS_BASE = 0xC0000102  (swapped in/out by SWAPGS)
#define MSR_GS_BASE 0xC0000101
#define MSR_TSC_AUX 0xC0000103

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
void tsc_sync_serve(uint32_t cpu_id) {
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

void cpu_restore_s3_mtrrs(void) {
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

void cpu_s3_park_ipi(struct registers *regs) { (void)regs; }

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
   * timer ticks (sched_tick / eevdf) cannot run during snapshot or sleep. */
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

__attribute__((no_stack_protector)) void
cpu_early_init_bsp_canary(uint64_t canary) {
  smp_cpus[0].self = &smp_cpus[0];
  smp_cpus[0].stack_canary = canary;
  wrmsr(MSR_GS_BASE, (uint64_t)&smp_cpus[0]);
}

// Set GS base and IA32_TSC_AUX (Linux x86-64 ABI: (node_id << 12) | cpu_id)
// for the current CPU so user-mode RDTSCP/RDPID and __vdso_getcpu work
// without entering ring 0.
__attribute__((no_stack_protector)) void
cpu_set_gs_base(struct cpu_info *info) {
  if (info) {
    size_t idx = (size_t)(info - &smp_cpus[0]);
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
  return &smp_cpus[cpu_id];
}

__attribute__((no_stack_protector)) struct cpu_info *cpu_get_bsp(void) {
  return &smp_cpus[0];
}

static void cpu_cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4]) {
  __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
                   : "a"(leaf), "c"(sub));
}

/* How many low bits of an APIC ID number the hardware threads of one core. */
static uint32_t cpu_smt_shift(void) {
  uint32_t r[4], max_leaf, threads = 1;
  cpu_cpuid(0, 0, r);
  max_leaf = r[0];
  bool amd = r[1] == 0x68747541U || r[1] == 0x6F677948U; /* "Auth", "Hygo" */

  if (max_leaf >= 0xB) {
    cpu_cpuid(0xB, 0, r);
    if ((r[1] & 0xFFFFU) && ((r[2] >> 8) & 0xFFU) == 1)
      return r[0] & 0x1FU;
  }
  if (amd) {
    cpu_cpuid(0x80000000U, 0, r);
    if (r[0] >= 0x8000001EU) {
      cpu_cpuid(0x80000001U, 0, r);
      if (r[2] & (1U << 22)) { /* topology extensions */
        cpu_cpuid(0x8000001EU, 0, r);
        threads = ((r[1] >> 8) & 0xFFU) + 1;
      }
    }
  } else if (max_leaf >= 4) {
    cpu_cpuid(1, 0, r);
    if (r[3] & (1U << 28)) {
      uint32_t logical = (r[1] >> 16) & 0xFFU;
      cpu_cpuid(4, 0, r);
      threads = logical / ((r[0] >> 26) + 1);
    }
  }
  uint32_t shift = 0;
  while ((1U << shift) < threads)
    shift++;
  return shift;
}

/* sched_smt=off: schedule as if every hardware thread were a whole core. Set
 * from the command line before cpu_init(). */
bool cpu_smt_aware = true;

static void cpu_find_siblings(void) {
  if (!cpu_smt_aware)
    return;
  uint32_t shift = cpu_smt_shift();
  for (uint32_t i = 0; i < cpu_count && i < 64; i++) {
    uint64_t mask = 0;
    for (uint32_t j = 0; j < cpu_count && j < 64; j++)
      if (j != i && (smp_cpus[i].apic_id >> shift) == (smp_cpus[j].apic_id >> shift))
        mask |= 1ULL << j;
    smp_cpus[i].smt_siblings = mask;
  }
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

  /* APs now enter concurrently. Serialize the routines that publish shared
   * feature caches and LAPIC handler state; CPU-local setup can still overlap. */
  while (__atomic_exchange_n(&ap_shared_init_lock, 1, __ATOMIC_ACQUIRE))
    hal_cpu_relax();
  cpu_features_init();
  struct cpu_info *current = cpu_get_current();

  // 1.5 Switch to the kernel page tables (trampoline.asm already entered
  // ap_main on current->stack_top, so calling cpu_switch_stack() here would
  // reset RSP to stack_top mid-frame and push ap_main's locals above it).

  cpu_set_active_cr3(current->kernel_cr3);
  __asm__ volatile("mov %0, %%cr3" ::"r"(current->kernel_cr3) : "memory");
  cpu_pcid_invalidate_all(current);

  // 2. Initialize the LAPIC for this core (needs the HHDM base mapping)
  lapic_init((uint64_t)acpi_get_lapic_base());
  __atomic_store_n(&ap_shared_init_lock, 0, __ATOMIC_RELEASE);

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

  // 4.5. Line this core's TSC up with the BSP's before anything here uses
  // time (TSC-deadline timer, scheduler, user clock_gettime via the vDSO).
  tsc_sync_ap(current);

  // 5. Initialize the LAPIC timer for this core after boot/resume logging so
  // scheduler ticks do not preempt ap_main() mid-klog.
  lapic_timer_init_ap();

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
    if (pmm_zero_pool_needs_refill())
      pmm_zero_pool_refill(32);
    bool zero_refill = pmm_zero_pool_needs_refill();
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
        uint64_t due = rb_entry(due_node, struct thread, deadline_node)->deadline_ns / 1000000ULL + 1;
        if (due < arm_ms)
            arm_ms = due;
    }
    lapic_timer_rearm_if_earlier(arm_ms);
    cpu_power_idle();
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
      smp_cpus[0].cpu_id = 0;
      smp_cpus[0].apic_id = id;
      smp_cpus[0].status = CPU_STATUS_BSP;
      smp_cpus[0].self = &smp_cpus[0];
      bsp_found = true;
    } else if (id != bsp_apic_id) {
      if (ap_index < MAX_CPUS) {
        smp_cpus[ap_index].cpu_id = ap_index;
        smp_cpus[ap_index].apic_id = id;
        smp_cpus[ap_index].status = CPU_STATUS_OFFLINE;
        smp_cpus[ap_index].self = &smp_cpus[ap_index];
        ap_index++;
      }
    }
  }

  if (!bsp_found) {
    console_puts(KLOG_CLR_YELLOW
                 "[ WARN ]" KLOG_CLR_RESET
                 " BSP APIC ID not found in MADT; forcing CPU 0 as BSP.\n");
    smp_cpus[0].cpu_id = 0;
    smp_cpus[0].apic_id = bsp_apic_id;
    smp_cpus[0].status = CPU_STATUS_BSP;
    smp_cpus[0].self = &smp_cpus[0];
  }
  cpu_count = ap_index;
  cpu_find_siblings();

  // Register all discovered CPUs with NUMA subsystem
  for (uint32_t i = 0; i < cpu_count; i++) {
    numa_register_cpu(smp_cpus[i].cpu_id, smp_cpus[i].apic_id);
  }

  // Step 3: Allocate kernel stacks
  for (uint32_t i = 0; i < cpu_count; i++) {
    smp_cpus[i].stack_top = alloc_cpu_stack();
    if (smp_cpus[i].stack_top == 0) {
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
    smp_cpus[i].kernel_cr3 = cr3;
    if (i > 0)
      smp_cpus[i].stack_canary = stack_chk_gen_canary();
  }
  // The BSP is running on the kernel CR3 right now; APs publish their own
  // when they load it in ap_main().
  smp_cpus[0].active_cr3 = cr3;

  // Step 5: Set GS base for the BSP
  // We do this EARLY in cpu_init so that any early interrupts or code that
  // depends on cpu_get_current() (e.g. loggers or the early scheduler) works.
  cpu_set_gs_base(&smp_cpus[0]);

  // Report
  console_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                              " Per-CPU structures initialized.\n");
  console_puts("     Total CPUs: ");
  print_uint32(cpu_count);
  console_puts("\n");

  for (uint32_t i = 0; i < cpu_count; i++) {
    console_puts("     CPU ");
    print_uint32(smp_cpus[i].cpu_id);
    console_puts(": APIC ID=0x");
    print_hex32(smp_cpus[i].apic_id);
    console_puts(", Stack=0x");
    print_hex32((uint32_t)(smp_cpus[i].stack_top >> 32));
    console_puts(", Node ");
    print_uint32((uint32_t)numa_cpu_to_node(smp_cpus[i].cpu_id));
    if (smp_cpus[i].smt_siblings) {
      console_puts(", shares core with CPU ");
      print_uint32((uint32_t)__builtin_ctzll(smp_cpus[i].smt_siblings));
    }
    if (smp_cpus[i].status == CPU_STATUS_BSP) {
      console_puts(" [BSP]");
    } else {
      console_puts(" [OFFLINE]");
    }
    console_puts("\n");
  }

  // Step 6: Verify GS base works
  struct cpu_info *current = cpu_get_current();
  if (current && current == &smp_cpus[0] && current->status == CPU_STATUS_BSP) {
    console_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                                " GS base self-pointer verified for BSP.\n");
  } else {
    console_puts(KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                              " GS base verification " KLOG_CLR_RED
                              "FAILED!" KLOG_CLR_RESET "\n");
  }
}
