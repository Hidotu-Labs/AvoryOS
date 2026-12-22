#ifndef MM_PCID_H
#define MM_PCID_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include <ascension/cpu/features.h>

#define PCID_KERNEL        0
#define PCID_MIN           1
#define PCID_MAX           4095
#define PCID_COUNT         4096

#define CR3_NOFLUSH        (1ULL << 63)
#define CR3_PCID_MASK      0x0000000000000FFFULL
#define CR3_ADDR_MASK      0x000FFFFFFFFFF000ULL

#define INVPCID_TYPE_INDIV_ADDR       0
#define INVPCID_TYPE_SINGLE_CTXT      1
/* Per Intel SDM and AMD APM Vol.3: type 2 invalidates all contexts
 * including global translations; type 3 invalidates all contexts
 * except global translations.  (These two were previously swapped.) */
#define INVPCID_TYPE_ALL_INCL_GLOBAL  2
#define INVPCID_TYPE_ALL_NON_GLOBAL   3

/* INVPCID descriptor operand.  The CPU requires the descriptor to be
 * 16-byte aligned (it raises #GP otherwise), so the struct carries
 * aligned(16) - a packed struct would only guarantee byte alignment and
 * could place the descriptor at any stack offset. */
struct invpcid_desc {
  uint64_t pcid : 12;
  uint64_t rsvd : 52;
  uint64_t addr;
} __attribute__((aligned(16)));

_Static_assert(sizeof(struct invpcid_desc) == 16,
               "INVPCID descriptor must be exactly 16 bytes");
_Static_assert(_Alignof(struct invpcid_desc) == 16,
               "INVPCID descriptor must be 16-byte aligned");

struct cpu_info;

// PCID Manager Initialization
void pcid_init(void);

// PCID Allocation & Lifetime
uint16_t pcid_alloc(void);
void pcid_free(uint16_t pcid);

// Per-CPU TLB Caching State
bool cpu_pcid_is_cached(struct cpu_info *cpu, uint16_t pcid);
void cpu_pcid_mark_cached(struct cpu_info *cpu, uint16_t pcid);
void cpu_pcid_invalidate(struct cpu_info *cpu, uint16_t pcid);
void cpu_pcid_invalidate_all(struct cpu_info *cpu);

// Hardware Invalidation
static inline void invpcid(uint64_t type, struct invpcid_desc *desc) {
  __asm__ volatile("invpcid (%1), %0" : : "r"(type), "r"(desc) : "memory");
}

/* True when INVPCID can actually be executed on this CPU right now: the CPU
 * enumerates both PCID and INVPCID, and CR4.PCIDE has been enabled (the
 * instruction raises #UD with PCIDE clear, which matters on APs that have
 * not run cpu_features_init() yet, and on CPUs that advertise INVPCID
 * without PCID - some AMD parts do).  Every INVPCID execution must gate on
 * this; the software fallbacks (INVLPG, flushing CR3 loads, clearing the
 * per-CPU cached-PCID bits) cover the false case. */
bool invpcid_usable(void);

/* INVPCID type 0: invalidate the translation for (pcid, addr) on this CPU.
 * Unlike INVLPG this does not require @pcid to be loaded in CR3.  Returns
 * false (and does nothing) when INVPCID is not usable or @pcid is invalid,
 * leaving the caller to fall back to INVLPG / cached-bit clearing. */
bool pcid_flush_addr(uint16_t pcid, uint64_t addr);

/* Invalidate @addr for whichever PCID is currently loaded in CR3: INVPCID
 * type 0 when usable, INVLPG otherwise.  This is the local single-page
 * invalidation primitive (see vmm_flush_tlb / asc_invlpg). */
void pcid_flush_local_page(uint64_t addr);

/* INVPCID type 1: invalidate every non-global translation for @pcid on
 * this CPU.  No-op when INVPCID is not usable. */
void pcid_flush_context(uint16_t pcid);

/* Invalidate every translation on this CPU, including global entries
 * (INVPCID type 2 when usable; the CR3-reload fallback preserves globals,
 * which is safe - eviction is always allowed, retention is not). */
void pcid_flush_all(void);

#endif
