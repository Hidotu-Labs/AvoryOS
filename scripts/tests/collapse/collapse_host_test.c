/* Host test for kernel/src/mm/vmm/vmm_collapse.c. "Physical" addresses are
 * host pointers (HHDM offset 0). Two other CPUs with their own TLBs read, write
 * and unmap at every point where the conversion holds no lock. */
#include "mm/vmm/vmm_internal.h"
#include <ascension/mm/page_ops.h>
#include <ascension/mm/vma.h>
#include <ascension/sched/sched.h>
#include "smp/smp.h"

extern void *aligned_alloc(size_t, size_t);
extern void *malloc(size_t);
extern void free(void *);
extern void *memset(void *, int, size_t);
extern void *memcpy(void *, const void *, size_t);
extern void exit(int) __attribute__((noreturn));
extern int printf(const char *, ...);
#define CHECK(c)                                                               \
  do {                                                                         \
    if (!(c)) {                                                                \
      printf("FAIL line %d (seed %u): %s\n", __LINE__, seed, #c);              \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)
static unsigned seed, state;
static unsigned rnd(unsigned n) {
  state = state * 1664525 + 1013904223;
  return (state >> 8) % n;
}

const char *kernel_boot_cmdline = "";
volatile bool cpu_gs_installed = false;
static struct cpu_info host_cpu;
struct cpu_info *cpu_get_current_slow(void) { return &host_cpu; }
hal_irq_state_t hal_irq_save(void) { return 0; }
void hal_irq_restore(hal_irq_state_t s) {}
void hal_irq_enable(void) {}
void hal_irq_disable(void) {}
bool hal_irq_enabled(void) { return true; }
void tlb_shootdown_poll(void) {}
void vfs_rcu_poll(void) {}
void lockdiag_spin_begin(const void *l, uint64_t ip) {}
void lockdiag_spin_end(const void *l) {}
int kprintf(const char *f, ...) { return 0; }
uint64_t pmm_get_hhdm_offset(void) { return 0; }
void *kmalloc(size_t n) { return malloc(n); }
void kfree(void *p) { free(p); }

/* Frames: 2 MB blocks first, then single pages. */
#define BLOCKS 6
#define NPAGES (BLOCKS * 512 + 4096)
static uint8_t *ram;
static uint16_t refs[NPAGES];
static uint64_t zero_page;
static bool no_blocks, plentiful = true, pressure;
static uint32_t no(uint64_t p) {
  uint64_t i = (p - (uint64_t)ram) / 4096;
  CHECK(i < NPAGES);
  return i;
}
static uint64_t frame_alloc(void) {
  static unsigned at;
  for (unsigned n = 0; n < NPAGES; n++) {
    unsigned i = BLOCKS * 512 + (at++ % (NPAGES - BLOCKS * 512));
    if (!refs[i]) {
      refs[i] = 1;
      return (uint64_t)ram + i * 4096ULL;
    }
  }
  CHECK(!"out of frames");
}
uint16_t pmm_get_ref(void *p) { return refs[no((uint64_t)p)]; }
void pmm_incref(void *p) { CHECK(refs[no((uint64_t)p)]++ > 0); }
void pmm_free_page(void *p) {
  if ((uint64_t)p == zero_page)
    return;
  uint32_t i = no((uint64_t)p);
  CHECK(refs[i] > 0);
  if (!--refs[i])
    memset(p, 0xEE, 4096); /* a stale reader notices */
}
void pmm_free_pages(void *p, size_t n) {
  for (size_t i = 0; i < n; i++)
    pmm_free_page((uint8_t *)p + i * 4096);
}
void *pmm_alloc_huge_page(void) {
  for (int b = 0; b < BLOCKS && !no_blocks; b++) {
    bool used = false;
    for (int i = 0; i < 512; i++)
      used |= refs[b * 512 + i] != 0;
    if (used)
      continue;
    for (int i = 0; i < 512; i++)
      refs[b * 512 + i] = 1;
    return ram + b * (2ULL << 20);
  }
  return NULL;
}
void pmm_mark_anon(void *p, size_t n) {}
bool pmm_is_managed(uint64_t p) { return true; }
uint64_t pmm_get_zero_page_phys(void) { return zero_page; }
uint64_t vmm_vdso_phys = 1ULL << 50, vmm_vdso32_phys = 1ULL << 51;
bool zram_under_pressure(void) { return pressure; }
bool vmm_thp_memory_plentiful(void) { return plentiful; }
static int mode;
int vmm_thp_mode(void) { return mode; }
static uint64_t resident;
uint64_t vmm_user_resident_bytes(uint64_t cr3, uint64_t *s) { return resident; }

#define REGIONS 3
#define BASE 0x40000000ULL
#define M2 (2ULL << 20)
#define PAGES (REGIONS * 512)
static struct mm_struct mm;
static struct vma area;
static uint64_t *pml4;
#define CR3 ((uint64_t)pml4)
struct vma *vma_find(struct vma_list *l, uint64_t a) {
  return l->root && a >= l->root->start && a < l->root->end ? l->root : NULL;
}
struct vma *vmm_vma_after(struct vma *v, uint64_t a) { return v && v->end > a ? v : NULL; }

static uint64_t *walk(uint64_t va, bool make, bool *huge) {
  uint64_t *t = pml4;
  *huge = false;
  for (int s = 39; s > 12; s -= 9) {
    uint64_t *e = &t[(va >> s) & 511];
    if (!*e) {
      if (!make)
        return NULL;
      uint64_t n = frame_alloc();
      memset((void *)n, 0, 4096);
      *e = n | PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_RW;
    }
    if (*e & PAGE_FLAG_PS) {
      *huge = true;
      return e;
    }
    t = (uint64_t *)(*e & PAGE_MASK);
  }
  return &t[(va >> 12) & 511];
}

/* The other CPUs. want[] is the last value written to each page, in program
 * order; every read has to return it. */
static uint64_t tlbs[2][PAGES], *tlb = tlbs[0];
static uint32_t want[PAGES], side[PAGES]; /* offsets 64 and 68 */
static unsigned writes_during;
/* A page a driver has pinned. Only a copy on write may move it. */
static int pinned = -1;
static uint64_t pinned_at, pinned_frame_ref;
static void entry_load(unsigned pg, uint64_t *out) {
  bool huge;
  uint64_t *e = walk(BASE + pg * 4096ULL, false, &huge);
  *out = 0;
  if (!e || !(*e & PAGE_FLAG_PRESENT))
    return;
  *e |= PAGE_FLAG_A;
  *out = huge ? ((*e & PAGE_MASK) + (pg % 512) * 4096ULL) | (*e & ~PAGE_MASK) : *e;
}
static uint32_t cpu_read(unsigned pg) {
  if (!tlb[pg])
    entry_load(pg, &tlb[pg]);
  if (tlb[pg])
    CHECK(*(uint32_t *)((tlb[pg] & PAGE_MASK) + 68) == side[pg]);
  return tlb[pg] ? *(uint32_t *)((tlb[pg] & PAGE_MASK) + 64) : 0;
}
/* False when the kernel would make the write wait for a flush. */
static bool cpu_write(unsigned pg, uint32_t v) {
  bool huge;
  if (!(tlb[pg] & PAGE_FLAG_RW))
    entry_load(pg, &tlb[pg]);
  if (!(tlb[pg] & PAGE_FLAG_RW)) {
    uint64_t *e = walk(BASE + pg * 4096ULL, true, &huge);
    if (!*e) {
      uint64_t f = frame_alloc();
      memset((void *)f, 0, 4096);
      *e = f | PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_RW | PAGE_FLAG_NX | PAGE_FLAG_A;
    } else {
      if (mm.cow_flushes)
        return false;
      CHECK(*e & PAGE_FLAG_COW);
      uint64_t f = *e & PAGE_MASK;
      if (huge) {
        for (int i = 0; i < 512; i++)
          CHECK(refs[no(f + i * 4096ULL)] == 1);
        *e = (*e & ~PAGE_FLAG_COW) | PAGE_FLAG_RW;
      } else if (f != zero_page && refs[no(f)] == 1) {
        *e = (*e & ~PAGE_FLAG_COW) | PAGE_FLAG_RW;
      } else {
        uint64_t n = frame_alloc();
        memcpy((void *)n, (void *)f, 4096);
        /* The other CPU, if it can still write to the old frame. */
        uint64_t *other = tlb == tlbs[0] ? tlbs[1] : tlbs[0];
        if (other[pg] & PAGE_FLAG_RW)
          *(uint32_t *)((other[pg] & PAGE_MASK) + 68) = side[pg] = v;
        other[pg] = 0;
        if (pg == pinned)
          pinned_at = 0;
        *e = n | (*e & ~(PAGE_MASK | PAGE_FLAG_COW)) | PAGE_FLAG_RW;
        pmm_free_page((void *)f);
      }
    }
    entry_load(pg, &tlb[pg]);
  }
  *(uint32_t *)((tlb[pg] & PAGE_MASK) + 64) = v;
  want[pg] = v;
  return true;
}
static void unmap(unsigned pg) {
  bool huge;
  uint64_t *e = walk(BASE + pg * 4096ULL, false, &huge);
  if (!e || huge || !*e)
    return;
  uint64_t f = *e & PAGE_MASK;
  *e = 0;
  tlbs[0][pg] = tlbs[1][pg] = 0;
  want[pg] = side[pg] = 0;
  if (pg == pinned)
    pinned_at = 0;
  pmm_free_page((void *)f);
}
static int chaos; /* events per opportunity, in percent */
static bool in_lock;
static void other_cpu(void) {
  CHECK(!in_lock);
  while (rnd(100) < chaos) {
    unsigned pg = rnd(4) ? rnd(PAGES) : 17; /* one page is busy */
    bool huge;
    uint64_t *e;
    tlb = tlbs[rnd(2)];
    switch (rnd(13)) {
    case 12:
      e = walk(BASE + pg * 4096ULL, false, &huge);
      if (pinned < 0 && e && !huge && *e && (*e & PAGE_MASK) != zero_page) {
        pinned = pg;
        pinned_at = *e & PAGE_MASK;
        pmm_incref((void *)pinned_at);
        pinned_frame_ref = pinned_at;
      }
      break;
    case 0: unmap(pg); break;
    case 1: area.prot = rnd(20) ? 3 : 1; break;
    case 2: case 3: case 4: case 5:
      writes_during += cpu_write(pg, rnd(1u << 24) + 1); break;
    default: CHECK(cpu_read(pg) == want[pg]);
    }
  }
}
static spinlock_t ptl = SPINLOCK_INIT;
void vmm_lock_acquire_at_for(uint64_t *p, uint64_t va, uint64_t ip) {
  CHECK(mm.lock.locked);
  spinlock_acquire(&ptl);
  in_lock = true;
}
static unsigned huge_count;
void vmm_lock_release(void) {
  unsigned n = 0;
  for (int r = 0; r < REGIONS; r++) {
    bool huge;
    n += walk(BASE + r * M2, false, &huge) && huge;
  }
  CHECK(n == huge_count || (n == huge_count + 1 && (area.prot & 2)));
  huge_count = n;
  spinlock_release(&ptl);
  in_lock = false;
}
void tlb_shootdown_context_for(uint64_t cr3) {
  static unsigned huge_before;
  CHECK(!mm.lock.locked);
  int usual = chaos;
  if (huge_count > huge_before && seed)
    chaos = 97; /* the new page is in place, and others still see the old */
  huge_before = huge_count;
  other_cpu();
  chaos = usual;
  memset(tlbs, 0, sizeof(tlbs));
  other_cpu();
}
void tlb_shootdown_context_for_pcid(uint64_t cr3, uint16_t pcid) {
  (void)pcid;
  tlb_shootdown_context_for(cr3);
}
static void copy(void *d, const void *s) {
  memcpy(d, s, 4096);
  for (int i = 0; i < 3 && seed; i++) { /* reads do not disturb it */
    unsigned pg = rnd(2) ? 17 : rnd(PAGES);
    tlb = tlbs[rnd(2)];
    CHECK(cpu_read(pg) == want[pg]);
  }
  other_cpu();
}
static void zero(void *d) { memset(d, 0, 4096); }
void (*page_copy)(void *, const void *) = copy;
void (*page_zero)(void *) = zero;

static void start(void) {
  memset(refs, 0, sizeof(refs));
  memset(tlbs, 0, sizeof(tlbs));
  memset(want, 0, sizeof(want));
  memset(side, 0, sizeof(side));
  pinned = -1;
  huge_count = 0;
  memset(&mm, 0, sizeof(mm));
  memset(&area, 0, sizeof(area));
  zero_page = frame_alloc();
  memset((void *)zero_page, 0, 4096);
  pml4 = (uint64_t *)frame_alloc();
  memset(pml4, 0, 4096);
  area.start = BASE;
  area.end = BASE + REGIONS * M2;
  area.prot = 3;
  area.flags = MAP_PRIVATE | MAP_ANONYMOUS;
  mm.vmas.root = &area;
  resident = 1ULL << 30;
  mm.collapse_faults = 1023;
  mode = THP_MODE_MADVISE;
  no_blocks = pressure = false;
  plentiful = true;
}
static bool is_huge(int r) {
  bool huge;
  return walk(BASE + r * M2, false, &huge) && huge;
}
static void fill(int r, unsigned n) {
  for (unsigned i = 0; i < n; i++)
    CHECK(cpu_write(r * 512 + i, i + 1));
}
static bool fault(unsigned pg) {
  bool r = vmm_collapse_on_fault(&mm, CR3, BASE + pg * 4096ULL);
  CHECK(!mm.lock.locked && !ptl.locked && !mm.cow_flushes);
  return r;
}
/* Contents, and exactly one reference for each mapped frame and table. */
static void verify(void) {
  if (pinned >= 0) {
    bool huge;
    uint64_t *e = walk(BASE + pinned * 4096ULL, false, &huge);
    if (pinned_at)
      CHECK(e && !huge && (*e & PAGE_MASK) == pinned_at);
    pmm_free_page((void *)pinned_frame_ref);
    pinned = -1;
  }
  static uint16_t seen[NPAGES];
  memset(seen, 0, sizeof(seen));
  for (unsigned i = 0; i < PAGES; i++)
    CHECK(cpu_read(i) == want[i]);
  memset(tlbs, 0, sizeof(tlbs));
  for (unsigned i = 0; i < PAGES; i++) {
    CHECK(cpu_read(i) == want[i]);
    uint64_t f = tlb[i] & PAGE_MASK;
    if (f && f != zero_page)
      seen[no(f)]++;
  }
  unsigned tables = 0;
  for (unsigned i = 0; i < NPAGES; i++) {
    if (refs[i] == 1 && !seen[i])
      tables++;
    else
      CHECK(refs[i] == seen[i]);
  }
  unsigned expect = 4; /* zero page, PML4, PDPT, PD */
  for (int r = 0; r < REGIONS; r++) {
    bool huge;
    expect += walk(BASE + r * M2, false, &huge) && !huge;
  }
  CHECK(tables == expect);
}

static void rules(void) {
#define SETUP(n) start(); fill(0, n); mm.cow_flushes = 0
  SETUP(400); CHECK(fault(400) && is_huge(0)); CHECK(cpu_write(400, 9)); CHECK(cpu_write(3, 8)); verify();
  SETUP(300); CHECK(!fault(300) && !is_huge(0)); verify();
  SETUP(400); resident = 200ULL << 20; CHECK(!fault(400)); verify();
  SETUP(400); mode = THP_MODE_NEVER; CHECK(!fault(400));
  SETUP(400); plentiful = false; CHECK(!fault(400));
  SETUP(400); pressure = true; CHECK(!fault(400));
  SETUP(400); no_blocks = true; CHECK(!fault(400)); verify(); no_blocks = false;
  CHECK(!fault(400)); /* waits before it tries again */
  for (int i = 0; i < 40; i++) fault(400); CHECK(is_huge(0)); verify();
  uint64_t not[] = {MAP_NOHUGEPAGE, MAP_STACK, MAP_GROWSDOWN, MAP_SYSV_SHM, MAP_LOCKED, MAP_SHARED};
  for (int i = 0; i < 6; i++) { SETUP(400); area.flags |= not[i]; CHECK(!fault(400)); }
  SETUP(400); area.end = BASE + M2 - 4096; CHECK(!fault(400));
  SETUP(400); area.file_node = &mm; CHECK(!fault(400));
  SETUP(400); mm.mlockall_future = true; CHECK(!fault(400));
  bool h; uint64_t *e;
  uint64_t bits[] = {PAGE_FLAG_MLOCKED, PAGE_FLAG_REFAULT, PAGE_FLAG_PCD, PAGE_FLAG_NX};
  for (int i = 0; i < 4; i++) { SETUP(400); *walk(BASE + 7 * 4096, 0, &h) ^= bits[i]; CHECK(!fault(400)); }
  SETUP(400); *walk(BASE + 500 * 4096, 0, &h) = PAGE_FLAG_SWAP | 0x5000; CHECK(!fault(400)); /* swapped */
  SETUP(400); e = walk(BASE + 7 * 4096, 0, &h); refs[no(*e & PAGE_MASK)]++; CHECK(!fault(400)); /* shared */
  CHECK(*e & PAGE_FLAG_RW); /* a refusal changes nothing */
  SETUP(400); *walk(BASE + 500 * 4096, 0, &h) = zero_page | PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_COW;
  CHECK(fault(400)); CHECK(cpu_write(500, 5)); verify();
  /* Regions filled earlier follow, unless nobody uses them. */
  start(); fill(0, 512); fill(1, 512); fill(2, 20);
  for (int i = 0; i < 512; i++) *walk(BASE + M2 + i * 4096, 0, &h) &= ~PAGE_FLAG_A;
  memset(tlbs, 0, sizeof(tlbs));
  for (int i = 0; i < 200; i++) CHECK(!fault(1024 + 20));
  CHECK(is_huge(0) && !is_huge(1) && !is_huge(2)); verify();
}

int main(void) {
  ram = aligned_alloc(M2, (NPAGES * 4096ULL + M2 - 1) & ~(M2 - 1));
  rules();
  unsigned done = 0, refused = 0;
  for (seed = 1; seed <= 1500; seed++) {
    state = seed * 7919;
    chaos = 0;
    start();
    for (int r = 0; r < REGIONS; r++)
      fill(r, 384 + rnd(129));
    chaos = seed % 3 == 0 ? 60 : seed % 3 == 1 ? 1 : 0;
    /* Single events in quiet runs hit just one moment. */
    for (int i = 0; i < 6; i++) {
      unsigned pg = rnd(PAGES);
      if (fault(pg)) done++; else refused++;
      area.prot = 3;
    }
    chaos = 0;
    verify();
    for (unsigned i = 0; i < PAGES; i += 1 + rnd(9))
      CHECK(cpu_write(i, rnd(1000) + 1));
    verify();
  }
  CHECK(done > 300 && refused > 300 && writes_during > 10000);
  printf("PASS: %u converted, %u refused, %u writes meanwhile\n", done, refused, writes_during);
  return 0;
}
