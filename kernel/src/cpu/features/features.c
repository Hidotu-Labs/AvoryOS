#include <ascension/cpu/features.h>
#include <ascension/cpu/msr.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define IA32_PAT_MSR 0x277
#define MSR_EFER 0xc0000080U
#define EFER_AUTOIBRS (1ULL << 21)

static inline void cpuid(uint32_t leaf, uint32_t subleaf, uint32_t *eax,
                         uint32_t *ebx, uint32_t *ecx, uint32_t *edx) {
  uint32_t a = 0, b = 0, c = 0, d = 0;
  __asm__ volatile("cpuid"
                   : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                   : "a"(leaf), "c"(subleaf)
                   : "memory");
  if (eax) *eax = a;
  if (ebx) *ebx = b;
  if (ecx) *ecx = c;
  if (edx) *edx = d;
}

/* Cached CPUID feature bits.  CPUID is serializing and, under KVM, a VM exit;
 * the predicates below are called from hot paths - context switches
 * (fsgsbase), uaccess (smap), the TLB shootdown path (pcid/invpcid) - so they
 * must not re-execute it.  cpu_features_init() probes once per CPU; a caller
 * that arrives even earlier triggers the same one-shot probe. */
static uint32_t feat_max_leaf;
static uint32_t feat_1_ecx;
static uint32_t feat_7_0_eax;
static uint32_t feat_7_0_ebx;
static uint32_t feat_7_0_ecx;
static uint32_t feat_7_0_edx;
static uint32_t feat_7_1_eax;
static uint32_t feat_d_1_eax;
static uint32_t feat_ext_max_leaf;
static uint32_t feat_80000001_edx;
static uint32_t feat_80000008_ebx;
static uint64_t feat_xstate_mask;
static bool feat_probed;

static void features_probe(void) {
  cpuid(0, 0, &feat_max_leaf, NULL, NULL, NULL);
  cpuid(1, 0, NULL, NULL, &feat_1_ecx, NULL);
  if (feat_max_leaf >= 7) {
    cpuid(7, 0, &feat_7_0_eax, &feat_7_0_ebx, &feat_7_0_ecx, &feat_7_0_edx);
    if (feat_7_0_eax >= 1)
      cpuid(7, 1, &feat_7_1_eax, NULL, NULL, NULL);
  }
  if (feat_max_leaf >= 0xD) {
    uint32_t xstate_lo = 0, xstate_hi = 0;
    cpuid(0xD, 0, &xstate_lo, NULL, NULL, &xstate_hi);
    feat_xstate_mask = ((uint64_t)xstate_hi << 32) | xstate_lo;
    cpuid(0xD, 1, &feat_d_1_eax, NULL, NULL, NULL);
  }
  cpuid(0x80000000U, 0, &feat_ext_max_leaf, NULL, NULL, NULL);
  if (feat_ext_max_leaf >= 0x80000001U)
    cpuid(0x80000001U, 0, NULL, NULL, NULL, &feat_80000001_edx);
  if (feat_ext_max_leaf >= 0x80000008U)
    cpuid(0x80000008U, 0, NULL, &feat_80000008_ebx, NULL, NULL);
  __atomic_store_n(&feat_probed, true, __ATOMIC_RELEASE);
}

static inline void features_ensure_probed(void) {
  if (!__atomic_load_n(&feat_probed, __ATOMIC_ACQUIRE))
    features_probe();
}

bool cpu_has_rdtscp(void) {
  features_ensure_probed();
  return (feat_80000001_edx & (1U << 27)) != 0; // CPUID.80000001H:EDX.RDTSCP[bit 27]
}

bool cpu_has_rdpid(void) {
  features_ensure_probed();
  if (feat_max_leaf < 7)
    return false;
  return (feat_7_0_ecx & (1U << 22)) != 0; // CPUID.07H:ECX.RDPID[bit 22]
}

bool cpu_has_pcid(void) {
  features_ensure_probed();
  return (feat_1_ecx & (1U << 17)) != 0; // CPUID.01H:ECX.PCID[bit 17]
}

bool cpu_has_invpcid(void) {
  features_ensure_probed();
  if (feat_max_leaf < 7)
    return false;
  return (feat_7_0_ebx & (1U << 10)) != 0; // CPUID.07H:EBX.INVPCID[bit 10]
}


bool cpu_has_fsgsbase(void) {
  features_ensure_probed();
  if (feat_max_leaf < 7)
    return false;
  return (feat_7_0_ebx & (1U << 0)) != 0; // CPUID.07H:EBX.FSGSBASE[bit 0]
}

bool cpu_has_smep(void) {
  features_ensure_probed();
  if (feat_max_leaf < 7)
    return false;
  return (feat_7_0_ebx & (1U << 7)) != 0; // CPUID.07H:EBX.SMEP[bit 7]
}

bool cpu_has_smap(void) {
  features_ensure_probed();
  if (feat_max_leaf < 7)
    return false;
  return (feat_7_0_ebx & (1U << 20)) != 0; // CPUID.07H:EBX.SMAP[bit 20]
}

bool cpu_has_umip(void) {
  features_ensure_probed();
  if (feat_max_leaf < 7)
    return false;
  return (feat_7_0_ecx & (1U << 2)) != 0; // CPUID.07H:ECX.UMIP[bit 2]
}

bool cpu_has_pku(void) {
  features_ensure_probed();
  if (feat_max_leaf < 7)
    return false;
  return (feat_7_0_ecx & (1U << 3)) != 0; // CPUID.07H:ECX.PKU[bit 3]
}

bool cpu_has_fred(void) {
  features_ensure_probed();
  if (feat_max_leaf < 7 || feat_7_0_eax < 1)
    return false;
  return (feat_7_1_eax & (1U << 17)) != 0; // CPUID.(07H,01H):EAX.FRED[bit 17]
}

bool cpu_has_lkgs(void) {
  features_ensure_probed();
  if (feat_max_leaf < 7 || feat_7_0_eax < 1)
    return false;
  return (feat_7_1_eax & (1U << 18)) != 0; // CPUID.(07H,01H):EAX.LKGS[bit 18]
}

bool cpu_has_x2apic(void) {
  features_ensure_probed();
  return (feat_1_ecx & (1U << 21)) != 0; // CPUID.01H:ECX.x2APIC[bit 21]
}

bool cpu_has_tsc_deadline(void) {
  features_ensure_probed();
  return (feat_1_ecx & (1U << 24)) != 0; // CPUID.01H:ECX.TSC-Deadline[bit 24]
}

bool cpu_has_xsave(void) {
  features_ensure_probed();
  return (feat_1_ecx & (1U << 26)) != 0; // CPUID.01H:ECX.XSAVE[bit 26]
}

bool cpu_has_xsaveopt(void) {
  features_ensure_probed();
  if (feat_max_leaf < 0xD)
    return false;
  return (feat_d_1_eax & (1U << 0)) != 0; // CPUID.0DH:EAX.XSAVEOPT[bit 0]
}

bool cpu_has_avx(void);
bool cpu_has_avx(void) {
  features_ensure_probed();
  return (feat_1_ecx & (1U << 28)) != 0; // CPUID.01H:ECX.AVX[bit 28]
}

bool cpu_has_avx2(void) {
  features_ensure_probed();
  if (feat_max_leaf < 7)
    return false;
  bool feat = (feat_7_0_ebx & (1U << 5)) != 0; // CPUID.07H:EBX.AVX2[bit 5]
  uint64_t xmask = __atomic_load_n(&cpu_xsave_mask, __ATOMIC_ACQUIRE);
  return feat && ((xmask & 6ULL) == 6ULL); // Requires XCR0 bits 1 & 2 (SSE + AVX)
}

bool cpu_has_avx512(void) {
  features_ensure_probed();
  if (feat_max_leaf < 7)
    return false;
  bool feat = (feat_7_0_ebx & (1U << 16)) != 0; // CPUID.07H:EBX.AVX512F[bit 16]
  const uint64_t avx512_state = (1ULL << 5) | (1ULL << 6) | (1ULL << 7);
  uint64_t xmask = __atomic_load_n(&cpu_xsave_mask, __ATOMIC_ACQUIRE);
  return feat && ((xmask & avx512_state) == avx512_state);
}

bool cpu_has_erms(void) {
  features_ensure_probed();
  if (feat_max_leaf < 7)
    return false;
  return (feat_7_0_ebx & (1U << 9)) != 0; // CPUID.07H:EBX.ERMS[bit 9]
}

bool cpu_has_ibrs(void) {
  features_ensure_probed();
  if (feat_max_leaf >= 7 && (feat_7_0_edx & (1U << 26)))
    return true;
  return feat_ext_max_leaf >= 0x80000008U && (feat_80000008_ebx & (1U << 14)) != 0;
}

bool cpu_has_ibpb(void) {
  features_ensure_probed();
  if (feat_max_leaf >= 7 && (feat_7_0_edx & (1U << 26)))
    return true;
  return feat_ext_max_leaf >= 0x80000008U && (feat_80000008_ebx & (1U << 12)) != 0;
}

bool cpu_has_stibp(void) {
  features_ensure_probed();
  if (feat_max_leaf >= 7 && (feat_7_0_edx & (1U << 27)))
    return true;
  return feat_ext_max_leaf >= 0x80000008U && (feat_80000008_ebx & (1U << 15)) != 0;
}

bool cpu_has_md_clear(void) {
  features_ensure_probed();
  return feat_max_leaf >= 7 && (feat_7_0_edx & (1U << 10)) != 0;
}

bool cpu_has_arch_capabilities(void) {
  features_ensure_probed();
  return feat_max_leaf >= 7 && (feat_7_0_edx & (1U << 29)) != 0;
}

static inline void __attribute__((unused)) xsetbv(uint32_t index, uint64_t value) {
  uint32_t eax = (uint32_t)value;
  uint32_t edx = (uint32_t)(value >> 32);
  __asm__ volatile("xsetbv" : : "c"(index), "a"(eax), "d"(edx) : "memory");
}

// Set up PAT (Page Attribute Table) to define memory types.
// We configure PA7 to be Write-Combining (01h).
static void cpu_pat_init(void) {
  uint64_t pat = rdmsr(IA32_PAT_MSR);
  // Default PAT: 0x0007040600070406 (PA0:WB, PA1:WT, PA2:UC-, PA3:UC, PA4:WB, PA5:WT, PA6:UC-, PA7:UC)
  // We want to set PA7 (bits 56-63) to 0x01 (WC).
  pat &= ~(0xFFULL << 56);
  pat |= (0x01ULL << 56);
  wrmsr(IA32_PAT_MSR, pat);
}

bool cpu_has_xsave_flag = false;
bool cpu_has_xsaveopt_flag = false;
/* x87 + SSE are the architectural baseline once OSXSAVE is enabled. */
uint64_t cpu_xsave_mask = 3ULL;
uint32_t cpu_fpu_area_size = CPU_FPU_AREA_MAX;
static bool fpu_area_sized;
bool cpu_has_smap_flag = false;
bool cpu_has_fsgsbase_flag = false;
bool cpu_has_fred_flag = false;
bool cpu_has_pku_flag = false;
bool cpu_has_ibrs_flag = false;
bool cpu_has_ibpb_flag = false;
bool cpu_ibpb_always = false;
bool cpu_has_stibp_flag = false;
uint8_t cpu_md_clear_active = 0;
uint16_t cpu_verw_ds = 0x10;

/* AMD CPUID Fn8000_0021_EAX[8] advertises automatic IBRS. Like Linux,
 * select this mode in EFER on each CPU, including after resume. Keep
 * legacy IBRS if the feature is absent or the enable bit did not stick. */
static bool enable_auto_ibrs(void) {
  uint32_t max_ext, features;
  cpuid(0x80000000U, 0, &max_ext, NULL, NULL, NULL);
  if (max_ext < 0x80000021U)
    return false;
  cpuid(0x80000021U, 0, &features, NULL, NULL, NULL);
  if (!(features & (1U << 8)))
    return false;

  uint64_t efer = rdmsr(MSR_EFER);
  if (!(efer & EFER_AUTOIBRS))
    wrmsr(MSR_EFER, efer | EFER_AUTOIBRS);
  return (rdmsr(MSR_EFER) & EFER_AUTOIBRS) != 0;
}

// Enable SSE/SSE2, PCID, FSGSBASE, AVX/XSAVE, SMEP and SMAP for long mode.
void cpu_features_init(void) {
  /* Publish the cached CPUID bits before any of the predicates below runs;
   * the lazy probe makes this redundant but keeps the "probed on every CPU
   * before anything else" property obvious. */
  features_ensure_probed();

  uint64_t cr0;
  __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
  cr0 &= ~((1ULL << 2) | (1ULL << 29) | (1ULL << 30)); // Clear EM, NW, and CD
  cr0 |= (1ULL << 1);  // MP — monitor coprocessor (with TS, matches PC behavior)
  __asm__ volatile("mov %0, %%cr0" : : "r"(cr0) : "memory");

  uint64_t cr4;
  __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
  cr4 |= (1ULL << 9);  // OSFXSR — allow FXSAVE/FXRSTOR + SSE in user mode
  cr4 |= (1ULL << 10); // OSXMMEXCPT — #XF for unmasked SIMD exceptions

  // Enable FSGSBASE (wrfsbase / rdfsbase) if supported by the CPU
  if (cpu_has_fsgsbase()) {
    cpu_has_fsgsbase_flag = true;
    cr4 |= (1ULL << 16); // CR4.FSGSBASE (bit 16)
  }

  // Enable PCID (Process-Context Identifiers) if supported by the CPU
  if (cpu_has_pcid()) {
    cr4 |= (1ULL << 17); // CR4.PCIDE (bit 17)
  }

  // Enable OSXSAVE if supported by CPU (required for AVX / AVX2 / XSAVE)
  if (cpu_has_xsave()) {
    cr4 |= (1ULL << 18); // CR4.OSXSAVE (bit 18)
    cpu_has_xsave_flag = true;
    if (cpu_has_xsaveopt()) {
      cpu_has_xsaveopt_flag = true;
    }
  }

  // Enable SMEP: supervisor mode may not execute user-mapped pages.
  if (cpu_has_smep()) {
    cr4 |= (1ULL << 20); // CR4.SMEP (bit 20)
  }

  // Enable SMAP: supervisor mode may not access user-mapped pages unless
  // RFLAGS.AC is set.  Publish the flag before CR4 changes so any uaccess
  // path that starts between the store and the CR4 write already knows to
  // issue stac.
  if (cpu_has_smap()) {
    cpu_has_smap_flag = true;
    cr4 |= (1ULL << 21); // CR4.SMAP (bit 21)
  }

  // Enable UMIP: block user-mode SGDT/SIDT/SLDT/SMSW/STR (#GP).
  if (cpu_has_umip()) {
    cr4 |= (1ULL << 11); // CR4.UMIP (bit 11)
  }

  // Enable PKU (Memory Protection Keys) if supported along with XSAVE.
  if (cpu_has_pku() && cpu_has_xsave()) {
    cpu_has_pku_flag = true;
    cr4 |= (1ULL << 22); // CR4.PKE (bit 22)
  }

  __asm__ volatile("mov %0, %%cr4" : : "r"(cr4) : "memory");

  // Initialize XCR0 with x87, SSE, and AVX state components. AVX-512
  // instructions also require opmask and ZMM state (XCR0 bits 5-7). The CPU
  // may advertise AVX-512 directly to user mode, so leaving those components
  // disabled makes otherwise valid userspace AVX-512 code raise #UD/SIGILL.
  if (cpu_has_xsave()) {
    uint64_t xcr0 = 1ULL | 2ULL; // x87 (bit 0) | SSE (bit 1)
    if (cpu_has_avx()) {
      xcr0 |= 4ULL; // AVX (bit 2)
    }
    const uint64_t avx512_state = (1ULL << 5) | (1ULL << 6) | (1ULL << 7);
    const bool avx512f = feat_max_leaf >= 7 && (feat_7_0_ebx & (1U << 16));
    if (avx512f && cpu_has_avx() &&
        (feat_xstate_mask & avx512_state) == avx512_state) {
      xcr0 |= avx512_state;
    }
    if (cpu_has_pku_flag && (feat_xstate_mask & (1ULL << 9))) {
      xcr0 |= (1ULL << 9); // PKRU state component
    }
    /* Publish the exact enabled state set before any thread context can use
     * XSAVE/XRSTOR.  Requesting all bits in those instructions is not valid:
     * the mask must be a subset of XCR0 or the CPU raises #GP. */
    xsetbv(0, xcr0);
    __atomic_store_n(&cpu_xsave_mask, xcr0, __ATOMIC_RELEASE);
    if (!fpu_area_sized) {
      /* Leaf 0xD EBX: XSAVE area size for the features enabled just now. */
      uint32_t area = 0;
      cpuid(0xD, 0, NULL, &area, NULL, NULL);
      area = (area + 63) & ~63U;
      if (area >= 576 && area <= CPU_FPU_AREA_MAX)
        cpu_fpu_area_size = area;
      fpu_area_sized = true;
    }
  }

  __asm__ volatile("fninit");
  cpu_pat_init();

  /* Hardware transient-execution mitigations (Spectre v2 / MDS / TAA). */
  cpu_has_ibrs_flag = cpu_has_ibrs();
  cpu_has_ibpb_flag = cpu_has_ibpb();
  cpu_has_stibp_flag = cpu_has_stibp();

  uint64_t spec_ctrl = 0;
  if (cpu_has_ibrs_flag && !enable_auto_ibrs())
    spec_ctrl |= SPEC_CTRL_IBRS;
  if (cpu_has_stibp_flag)
    spec_ctrl |= SPEC_CTRL_STIBP;
  if (spec_ctrl != 0)
    wrmsr(IA32_SPEC_CTRL, spec_ctrl);

  if (cpu_has_md_clear()) {
    bool immune = false;
    if (cpu_has_arch_capabilities()) {
      uint64_t arch_cap = rdmsr(IA32_ARCH_CAPABILITIES);
      if ((arch_cap & (ARCH_CAP_MDS_NO | ARCH_CAP_TAA_NO)) ==
          (ARCH_CAP_MDS_NO | ARCH_CAP_TAA_NO)) {
        immune = true;
      }
    }
    cpu_md_clear_active = immune ? 0 : 1;
  } else {
    cpu_md_clear_active = 0;
  }
}
