/* Host test for kernel/src/mm/vmm/vmm_file_reclaim.c. "Physical" addresses are
 * host pointers (HHDM offset 0). Only kernel headers are included. */
#include "mm/vmm/vmm_internal.h"
#include <ascension/mm/vma.h>
#include <ascension/sched/sched.h>
#include "smp/smp.h"

extern void *aligned_alloc(size_t, size_t);
extern void *memset(void *, int, size_t);
extern void exit(int) __attribute__((noreturn));
extern int printf(const char *, ...);
extern int pthread_create(unsigned long *, const void *, void *(*)(void *), void *);
extern int pthread_join(unsigned long, void **);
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
int kprintf(const char *f, ...) { (void)f; return 0; }
struct thread *global_thread_list;
spinlock_t tid_lock = SPINLOCK_INIT;
static uint64_t now_ms = 1000;
uint64_t lapic_timer_get_ms(void) { return now_ms; }
uint64_t pmm_get_hhdm_offset(void) { return 0; }
void mm_put(struct mm_struct *mm, uint64_t cr3) { mm->ref_count--; }

#define NPAGES 1200
static uint8_t *frames;
static uint16_t refs[NPAGES];
static unsigned flushes, early_free;
static bool need_flush;
static uint32_t no(const void *p) {
  uint64_t i = ((const uint8_t *)p - frames) / 4096;
  CHECK(i < NPAGES);
  return i;
}
uint16_t pmm_get_ref(void *p) { return refs[no(p)]; }
static bool flushed;
void tlb_shootdown_context_for(uint64_t cr3) { flushes++; flushed = true; }
void tlb_shootdown_context_for_pcid(uint64_t cr3, uint16_t pcid) {
  (void)pcid;
  tlb_shootdown_context_for(cr3);
}
void pmm_decref(void *p) {
  CHECK(flushed); /* never drop a frame before the flush */
  CHECK(refs[no(p)]-- > 1);
}

static spinlock_t ptl = SPINLOCK_INIT;
void vmm_lock_acquire_at_for(uint64_t *p, uint64_t va, uint64_t ip) {
  flushed = false;
  spinlock_acquire(&ptl);
}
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
#include "refault.inc"

#define BASE 0x7f0000000000ULL
#define RX (PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_REFAULT)
struct proc {
  struct mm_struct mm;
  struct thread t[2];
  struct vma v[3];
  uint64_t *pml4;
};
static struct proc *P[3];
static int node;
static uint64_t *pte(int p, int i) { return walk(P[p]->pml4, BASE + i * 4096ULL, true); }
static void map(int p, int i, uint64_t flags) {
  *pte(p, i) = (uint64_t)(frames + i * 4096ULL) | flags;
  refs[i]++;
}
static void setup(void) {
  global_thread_list = NULL;
  for (int i = 0; i < NPAGES; i++)
    refs[i] = 1; /* the page cache's own */
  for (int p = 0; p < 3; p++) {
    struct proc *q = P[p] = aligned_alloc(4096, (sizeof(*q) + 4095) & ~4095ULL);
    memset(q, 0, sizeof(*q));
    q->pml4 = aligned_alloc(4096, 4096);
    memset(q->pml4, 0, 4096);
    q->mm.ref_count = 2;
    /* [0,1000) file; [1000,1100) anonymous; [1100,1200) locked file */
    struct vma *f = &q->v[0], *a = &q->v[1], *l = &q->v[2];
    f->start = BASE; f->end = a->start = BASE + 1000 * 4096ULL;
    a->end = l->start = BASE + 1100 * 4096ULL; l->end = BASE + 1200 * 4096ULL;
    f->flags = MAP_PRIVATE; a->flags = MAP_PRIVATE | MAP_ANONYMOUS;
    l->flags = MAP_PRIVATE | MAP_LOCKED;
    f->file_node = l->file_node = &node;
    a->left = f; a->right = l;
    q->mm.vmas.root = a;
    for (int k = 0; k < 2; k++) { /* two threads share each mm */
      q->t[k].mm = &q->mm;
      q->t[k].cr3 = (uint64_t)q->pml4;
      q->t[k].global_next = global_thread_list;
      global_thread_list = &q->t[k];
    }
  }
}
static size_t sweep(size_t target) { now_ms += 3000; return vmm_unmap_cold_file_pages(target, 3000); }

static volatile bool stop;
static void *toucher(void *x) { /* a CPU using page 0 all the time */
  uint64_t *e = pte(0, 0);
  while (!stop) {
    uint64_t old = __atomic_load_n(e, 5);
    if (old && !__atomic_compare_exchange_n(e, &old, old | PAGE_FLAG_A, 0, 5, 5) &&
        !old)
      break;
  }
  return NULL;
}

int main(void) {
  frames = aligned_alloc(4096, NPAGES * 4096ULL);

  /* Aging, exclusions, and pages shared by two programs. */
  setup();
  for (int i = 0; i < 1000; i++)
    map(0, i, RX | PAGE_FLAG_A);
  for (int i = 0; i < 100; i++)
    map(1, i, RX | PAGE_FLAG_A);
  *pte(0, 500) |= PAGE_FLAG_MLOCKED;
  *pte(0, 501) = (*pte(0, 501) & ~PAGE_FLAG_REFAULT); /* private copy */
  *pte(0, 502) |= PAGE_FLAG_RW;
  map(0, 1050, RX);
  map(0, 1150, RX);
  CHECK(sweep(5000) == 0);
  CHECK(flushes >= 2); /* cleared accessed bits reach every CPU */
  CHECK(vmm_unmap_cold_file_pages(5000, 3000) == 0); /* too soon */
  CHECK(*pte(0, 10) && !(*pte(0, 10) & PAGE_FLAG_A));
  for (int i = 0; i < 50; i++)
    *pte(1, i) |= PAGE_FLAG_A; /* program 1 used 50 of them */
  size_t got = sweep(5000);
  CHECK(got == 1000 - 3 - 50);
  for (int i = 0; i < 1000; i++) {
    bool keep = i >= 500 && i <= 502;
    CHECK(!!*pte(0, i) == keep);
    CHECK(refs[i] == (keep || i < 50 ? 2 : 1));
  }
  CHECK(*pte(1, 0) && !*pte(1, 60));
  CHECK(*pte(0, 1050) && *pte(0, 1150));
  for (int p = 0; p < 3; p++)
    CHECK(P[p]->mm.ref_count == 2);

  /* The target bounds the work, and later sweeps reach the other programs. */
  setup();
  for (int p = 0; p < 3; p++)
    for (int i = p * 300; i < p * 300 + 300; i++)
      map(p, i, RX);
  got = sweep(100);
  CHECK(got >= 100 && got < 300);
  for (int n = 0; n < 12; n++)
    sweep(100);
  for (int p = 0; p < 3; p++)
    for (int i = p * 300; i < p * 300 + 300; i++)
      CHECK(!*pte(p, i) && refs[i] == 1);

  /* mlockall() keeps everything. */
  setup();
  map(0, 1, RX);
  P[0]->mm.mlockall_future = true;
  CHECK(sweep(100) == 0 && *pte(0, 1));

  /* A page in constant use, touched while the sweep runs: whatever happens, an
   * entry is either whole or gone, and its reference goes with it. */
  setup();
  map(0, 0, RX | PAGE_FLAG_A);
  unsigned long th;
  pthread_create(&th, NULL, toucher, NULL);
  for (int n = 0; n < 20000; n++)
    sweep(1);
  stop = true;
  pthread_join(th, NULL);
  uint64_t e = *pte(0, 0);
  CHECK(e ? (e & PAGE_MASK) == (uint64_t)frames && refs[0] == 2 : refs[0] == 1);
  printf("file_reclaim: PASS\n");
  return 0;
}
