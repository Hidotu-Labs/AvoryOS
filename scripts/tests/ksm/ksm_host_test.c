/* Host test for kernel/src/mm/ksm/ksm.c. "Physical" addresses are host
 * pointers (HHDM offset 0). Only kernel headers are included. */
#include "mm/vmm/vmm_internal.h"
#include <ascension/mm/ksm.h>
#include <ascension/mm/vma.h>
#include <ascension/sched/sched.h>
#include "smp/smp.h"

extern void *aligned_alloc(size_t, size_t), *malloc(size_t);
extern void *memset(void *, int, size_t), *memcpy(void *, const void *, size_t);
extern int memcmp(const void *, const void *, size_t);
extern void free(void *), exit(int) __attribute__((noreturn));
extern int printf(const char *, ...), rand(void);
#define CHECK(c)                                                               \
  do {                                                                         \
    if (!(c)) {                                                                \
      printf("FAIL line %d: %s\n", __LINE__, #c);                              \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

const char *kernel_boot_cmdline = "";
volatile bool cpu_gs_installed = false;
static struct cpu_info host_cpu;
struct cpu_info *cpu_get_current_slow(void) { return &host_cpu; }
static int locks;
hal_irq_state_t hal_irq_save(void) { return 0; }
void hal_irq_restore(hal_irq_state_t s) { (void)s; }
void hal_irq_enable(void) {}
void hal_irq_disable(void) {}
bool hal_irq_enabled(void) { return true; }
void tlb_shootdown_poll(void) {}
void vfs_rcu_poll(void) {}
void lockdiag_spin_begin(const void *l, uint64_t ip) { (void)l; (void)ip; }
void lockdiag_spin_end(const void *l) { (void)l; }
void sched_yield(void) {}
void sched_wakeup(struct thread *t) { (void)t; }
static struct thread daemon_stub;
struct thread *sched_create_kernel_thread(void (*f)(void), struct cpu_info *a, bool b) { return &daemon_stub; }
bool sched_set_priority(struct thread *t, uint8_t p, int8_t n) { return true; }
int kprintf(const char *f, ...) { (void)f; return 0; }
void *kmalloc_fallback(size_t n) { return malloc(n); }
void kfree(void *p) { free(p); }
struct thread *global_thread_list;
spinlock_t tid_lock = SPINLOCK_INIT;
/* Every look at the clock takes a second; the CPUs idle for idle_ms of it. */
static uint64_t clock_ms, idle_total, idle_ms;
static bool pressure;
uint64_t lapic_timer_get_ms(void) { idle_total += idle_ms; return clock_ms += 1000; }
uint64_t lapic_timer_get_ticks(void) { return 0; }
uint32_t cpu_get_count(void) { return 4; }
void sched_get_cpu_times(uint32_t c, uint64_t *u, uint64_t *s, uint64_t *i) { *i = idle_total; }
bool zram_under_pressure(void) { return pressure; }
uint64_t pmm_get_hhdm_offset(void) { return 0; }
size_t pmm_get_free_pages(void) { return 1 << 20; }
void mm_put(struct mm_struct *mm, uint64_t cr3) { mm->ref_count--; }

#define NFRAMES 4096
static uint8_t *frames;
static uint16_t refs[NFRAMES]; /* frame 0 is the zero page */
static unsigned nfree;
static uint32_t no(uint64_t p) {
  uint64_t i = (p - (uint64_t)frames) / 4096;
  CHECK(i < NFRAMES);
  return i;
}
uint64_t pmm_get_zero_page_phys(void) { return (uint64_t)frames; }
uint64_t vmm_vdso_phys, vmm_vdso32_phys;
bool pmm_is_managed(uint64_t p) { return true; }
uint16_t pmm_get_ref(void *p) { return refs[no((uint64_t)p)]; }
void pmm_incref(void *p) { if (no((uint64_t)p)) refs[no((uint64_t)p)]++; }
void pmm_decref(void *p) {
  uint32_t i = no((uint64_t)p);
  if (!i)
    return;
  CHECK(refs[i] > 0);
  if (!--refs[i]) { /* poison: nothing may read or map it from now on */
    memset(frames + i * 4096ULL, 0xEE, 4096);
    nfree++;
  }
}
void pmm_free_page(void *p) { pmm_decref(p); }
static uint32_t frame_new(void) {
  for (uint32_t i = 1; i < NFRAMES; i++)
    if (!refs[i]) {
      refs[i] = 1;
      return i;
    }
  CHECK(!"out of frames");
}

static spinlock_t ptl = SPINLOCK_INIT;
void vmm_lock_acquire_at_for(uint64_t *p, uint64_t va, uint64_t ip) { spinlock_acquire(&ptl); }
void vmm_lock_release(void) { spinlock_release(&ptl); }
static uint64_t *walk(uint64_t *t, uint64_t va, bool make) {
  for (int s = 39; s > 12; s -= 9) {
    uint64_t *e = &t[(va >> s) & 511];
    if (!*e) {
      if (!make)
        return NULL;
      void *n = aligned_alloc(4096, 4096);
      memset(n, 0, 4096);
      *e = (uint64_t)n | PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_RW;
    }
    t = (uint64_t *)(*e & PAGE_MASK);
  }
  return &t[(va >> 12) & 511];
}
uint64_t *vmm_get_pte_ptr(uint64_t *p, uint64_t va) { return walk(p, va, false); }
struct vma *vma_find(struct vma_list *l, uint64_t va) {
  struct vma *v = l->root;
  while (v && !(va >= v->start && va < v->end))
    v = va < v->start ? v->left : v->right;
  return v;
}
#include "refault.inc"

#define NPROC 4
#define NPAGE 600
#define BASE 0x7f0000100000ULL
#define ANON (PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_RW | PAGE_FLAG_NX)
struct proc {
  struct mm_struct mm;
  struct thread t;
  struct vma v;
  uint64_t *pml4;
};
static struct proc *P[NPROC];
static uint64_t want[NPROC][NPAGE]; /* what each program last wrote */
static uint64_t *pte(int p, int i) { return walk(P[p]->pml4, BASE + i * 4096ULL, true); }
static void fill(uint8_t *page, uint64_t tag) {
  for (int i = 0; i < 512; i++)
    ((uint64_t *)page)[i] = tag ? tag * 0x9E3779B97F4A7C15ULL + (tag & 0xFF) * i : 0;
}
static uint8_t *data(int p, int i) { return (uint8_t *)(*pte(p, i) & PAGE_MASK); }
/* A program writes a page: the kernel's copy-on-write rules. */
static void cpu_write(int p, int i, uint64_t tag) {
  uint64_t *e = pte(p, i);
  if (!(*e & PAGE_FLAG_RW)) {
    CHECK(*e & PAGE_FLAG_COW);
    uint64_t old = *e & PAGE_MASK;
    uint64_t keep = (*e & ~PAGE_MASK & ~PAGE_FLAG_COW) | PAGE_FLAG_RW;
    if (no(old) == 0 || refs[no(old)] > 1) {
      uint32_t f = frame_new();
      memcpy(frames + f * 4096ULL, (void *)old, 4096);
      *e = (uint64_t)(frames + f * 4096ULL) | keep;
      pmm_decref((void *)old);
    } else {
      *e = old | keep;
    }
  }
  *e |= PAGE_FLAG_A;
  fill(data(p, i), tag);
  want[p][i] = tag;
}
/* The flush is where other CPUs act. A stale writable entry may still write
 * the frame directly just before it is dropped. */
static int chaos;
void tlb_shootdown_context_for(uint64_t cr3) {
  for (int n = 0; n < chaos; n++) {
    int p = rand() % NPROC, i = rand() % NPAGE;
    cpu_write(p, i, rand() % 3 ? rand() % 40 : 0);
  }
}
void tlb_shootdown_context_for_pcid(uint64_t cr3, uint16_t pcid) {
  (void)pcid;
  tlb_shootdown_context_for(cr3);
}
static void (*race)(void);
static void verify(void) {
  static uint16_t seen[NFRAMES];
  static uint8_t page[4096];
  memset(seen, 0, sizeof(seen));
  CHECK(refs[0] == 0xFFFF);
  for (int i = 0; i < 4096; i++)
    CHECK(!frames[i]);
  for (int p = 0; p < NPROC; p++) {
    CHECK(P[p]->mm.ref_count == 1);
    for (int i = 0; i < NPAGE; i++) {
      uint64_t e = *pte(p, i);
      CHECK(e & PAGE_FLAG_PRESENT);
      fill(page, want[p][i]);
      CHECK(!memcmp((void *)(e & PAGE_MASK), page, 4096));
      seen[no(e & PAGE_MASK)]++;
      if (no(e & PAGE_MASK) == 0 || refs[no(e & PAGE_MASK)] > 1)
        CHECK(!(e & PAGE_FLAG_RW));
    }
  }
  for (int i = 1; i < NFRAMES; i++)
    CHECK(refs[i] == seen[i]); /* no reference leaked or lost */
}
static unsigned used(void) {
  unsigned n = 0;
  for (int i = 1; i < NFRAMES; i++)
    n += refs[i] != 0;
  return n;
}
static void setup(void) {
  global_thread_list = NULL;
  memset(refs, 0, sizeof(refs));
  memset(frames, 0, 4096);
  refs[0] = 0xFFFF;
  for (int p = 0; p < NPROC; p++) {
    struct proc *q = P[p] = aligned_alloc(4096, (sizeof(*q) + 4095) & ~4095ULL);
    memset(q, 0, sizeof(*q));
    q->pml4 = aligned_alloc(4096, 4096);
    memset(q->pml4, 0, 4096);
    q->mm.ref_count = 1;
    q->v.start = BASE;
    q->v.end = BASE + NPAGE * 4096ULL;
    q->v.prot = PROT_READ | PROT_WRITE;
    q->v.flags = MAP_PRIVATE | MAP_ANONYMOUS;
    q->mm.vmas.root = &q->v;
    q->t.mm = &q->mm;
    q->t.cr3 = (uint64_t)q->pml4;
    q->t.global_next = global_thread_list;
    global_thread_list = &q->t;
    for (int i = 0; i < NPAGE; i++) {
      /* 100 zero pages, 200 equal in all programs, 300 unique */
      uint64_t tag = i < 100 ? 0 : i < 300 ? 1000 + i : 100000 + p * 1000 + i;
      *pte(p, i) = (uint64_t)(frames + frame_new() * 4096ULL) | ANON;
      cpu_write(p, i, tag);
    }
  }
}

int main(void) {
  frames = aligned_alloc(4096, NFRAMES * 4096ULL);
  ksm_init();

  setup();
  CHECK(used() == NPROC * NPAGE);
  CHECK(ksm_scan_pass() == 0); /* everything was just used */
  verify();
  for (int i = 0; i < 10; i++)
    *pte(1, 150 + i) |= PAGE_FLAG_A; /* in use: must be left alone */
  *pte(2, 200) |= PAGE_FLAG_MLOCKED;
  refs[no(*pte(3, 201) & PAGE_MASK)]++; /* pinned by a driver */
  uint64_t pinned = *pte(3, 201);
  uint64_t merged = ksm_scan_pass();
  CHECK(*pte(3, 201) == pinned);
  refs[no(pinned & PAGE_MASK)]--;
  verify();
  /* zero pages all go, each shared content keeps one frame */
  CHECK(merged == NPROC * 100 + (NPROC - 1) * 200 - 12);
  CHECK(used() == NPROC * NPAGE - merged);
  for (int i = 0; i < 10; i++)
    CHECK(*pte(1, 150 + i) & PAGE_FLAG_RW);
  int prot = 0;
  for (int p = 0; p < NPROC; p++)
    for (int i = 300; i < NPAGE; i++)
      prot += !(*pte(p, i) & PAGE_FLAG_RW);
  CHECK(prot < 8); /* unique pages stay writable: no extra faults */

  /* Programs write merged pages: only their own copy changes. */
  cpu_write(0, 5, 77);
  cpu_write(1, 250, 78);
  verify();

  /* Locked programs are skipped. */
  setup();
  for (int p = 0; p < NPROC; p++)
    P[p]->mm.mlockall_future = true;
  ksm_scan_pass();
  CHECK(ksm_scan_pass() == 0);
  verify();

  /* The daemon stops early while programs use the CPUs, without leaking a
   * reference, also when memory is short. */
  host_cpu.current_thread = &daemon_stub;
  for (int mode = 0; mode < 3; mode++) {
    setup();
    idle_ms = mode == 0 ? 100 : mode == 1 ? 900 : 0;
    pressure = mode == 2;
    ksm_scan_pass(); /* settles the clock, may start the aging */
    for (int p = 0; p < NPROC; p++)
      for (int i = 0; i < NPAGE; i++)
        *pte(p, i) &= ~PAGE_FLAG_A;
    struct ksm_stats before, after;
    ksm_get_stats(&before);
    uint64_t got = ksm_scan_pass();
    ksm_get_stats(&after);
    uint64_t looked = after.pages_scanned - before.pages_scanned;
    if (mode != 1)
      CHECK(!got && looked <= 256 && after.scan_cycles == before.scan_cycles);
    else
      CHECK(got == NPROC * 100 + (NPROC - 1) * 200 && looked == NPROC * NPAGE);
    verify();
  }
  host_cpu.current_thread = NULL;

  /* Writes at every flush, few distinct contents, many cycles. */
  setup();
  chaos = 60;
  uint64_t total = 0;
  for (int n = 0; n < 300; n++) {
    total += ksm_scan_pass();
    verify();
  }
  CHECK(total > 1000);
  printf("ksm: PASS (%lu merges under writes)\n", (unsigned long)total);
  return 0;
}
