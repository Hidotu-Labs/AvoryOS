/* Host test for kernel/src/mm/vmm/vmm_move.c. Frames are fake numbers; page
 * tables are host memory reached with an HHDM offset of 0. The table helpers
 * below stand in for vmm_map.c. */
#include "mm/vmm/vmm_internal.h"
#include <ascension/mm/vma.h>

extern void *aligned_alloc(size_t, size_t);
extern void *memset(void *, int, size_t);
extern void free(void *), exit(int) __attribute__((noreturn));
extern int printf(const char *, ...), rand(void);

#define CHECK(c)                                                               \
  do {                                                                         \
    if (!(c)) {                                                                \
      printf("FAIL line %d: %s\n", __LINE__, #c);                              \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

#define FRAME(n) (0x100000000ULL + (uint64_t)(n) * PAGE_SIZE)
#define ZERO_FRAME FRAME(900000)
#define SHARED_FRAME FRAME(900001)
static int tables, tables_allowed = 1 << 30, flushes;

uint64_t pmm_get_hhdm_offset(void) { return 0; }
uint64_t pmm_get_zero_page_phys(void) { return ZERO_FRAME; }
bool pmm_is_managed(uint64_t p) { (void)p; return true; }
uint16_t pmm_get_ref(void *p) { return (uint64_t)p == SHARED_FRAME ? 2 : 1; }
void tlb_flush_deferred_context(uint64_t cr3) { (void)cr3; flushes++; }

static uint64_t *walk(uint64_t *t, uint64_t va, bool create) {
  for (int s = 39; s > 12; s -= 9) {
    uint64_t *e = &t[(va >> s) & 511];
    if (*e & PAGE_FLAG_PS)
      return NULL;
    if (!(*e & PAGE_FLAG_PRESENT)) {
      if (!create || tables >= tables_allowed)
        return NULL;
      void *n = aligned_alloc(PAGE_SIZE, PAGE_SIZE);
      memset(n, 0, PAGE_SIZE);
      tables++;
      *e = (uint64_t)n | 7;
    }
    t = (uint64_t *)(*e & PAGE_MASK);
  }
  return &t[(va >> 12) & 511];
}
uint64_t *vmm_get_pte_ptr(uint64_t *p, uint64_t va) { return walk(p, va, false); }
bool vmm_ensure_table_locked(uint64_t *p, uint64_t va) { return walk(p, va, true); }
static bool leaf(uint64_t e) { return (e & 1) || zram_pte_slot(e); }
uint64_t vmm_next_populated_locked(uint64_t *p, uint64_t va, uint64_t end) {
  for (; va < end; va += PAGE_SIZE) {
    uint64_t *t = p;
    int s = 39;
    for (; s > 12; s -= 9) {
      uint64_t e = t[(va >> s) & 511];
      if (!(e & 1))
        break;
      if (e & PAGE_FLAG_PS)
        return va;
      t = (uint64_t *)(e & PAGE_MASK);
    }
    if (s == 12 && leaf(t[(va >> 12) & 511]))
      return va;
  }
  return end;
}
/* Really frees, so use of a table that is still needed is caught. */
void vmm_free_empty_tables(uint64_t *p, uint64_t va) {
  uint64_t *t = p, *pd = NULL;
  for (int s = 39; s > 12; s -= 9) {
    pd = &t[(va >> s) & 511];
    if (!(*pd & 1) || (*pd & PAGE_FLAG_PS))
      return;
    t = (uint64_t *)(*pd & PAGE_MASK);
  }
  for (int i = 0; i < 512; i++)
    if (leaf(t[i]))
      return;
  *pd = 0;
  free(t);
  tables--;
}

static uint64_t *root(void) {
  uint64_t *r = aligned_alloc(PAGE_SIZE, PAGE_SIZE);
  memset(r, 0, PAGE_SIZE);
  return r;
}
#define CLOSED (PAGE_FLAG_PRESENT | PAGE_FLAG_NX)
#define RIGHTS (PAGE_FLAG_USER | PAGE_FLAG_RW | PAGE_FLAG_COW | PAGE_FLAG_NX)

static void rights(void) {
  uint64_t *r = root(), a = 0x40000000, b = 0xF0000000;
  *walk(r, a, true) = FRAME(1) | CLOSED | PAGE_FLAG_D | PAGE_FLAG_MLOCKED;
  *walk(r, a + 0x1000, true) = SHARED_FRAME | CLOSED;
  *walk(r, a + 0x2000, true) = ZERO_FRAME | CLOSED;
  *walk(r, a + 0x3000, true) = zram_pte(77);
  CHECK(vmm_move_pages_locked(r, a, b, 0x5000, PROT_READ | PROT_WRITE));
  uint64_t e = *walk(r, b, false);
  CHECK((e & PAGE_MASK) == FRAME(1) && (e & PAGE_FLAG_D) && (e & PAGE_FLAG_MLOCKED));
  CHECK((e & RIGHTS) == (PAGE_FLAG_USER | PAGE_FLAG_RW | PAGE_FLAG_NX));
  for (int i = 1; i < 3; i++) /* never writable without a copy */
    CHECK((*walk(r, b + i * 0x1000, false) & RIGHTS) ==
          (PAGE_FLAG_USER | PAGE_FLAG_COW | PAGE_FLAG_NX));
  CHECK(*walk(r, b + 0x3000, false) == zram_pte(77));
  CHECK(*walk(r, b + 0x4000, false) == 0);
  CHECK(!walk(r, a, false) && flushes == 1);
  CHECK(vmm_move_pages_locked(r, b, a, 0x5000, PROT_READ | PROT_EXEC));
  CHECK((*walk(r, a, false) & RIGHTS) == PAGE_FLAG_USER);
  CHECK(vmm_move_pages_locked(r, a, b, 0x5000, PROT_NONE));
  CHECK((*walk(r, b, false) & RIGHTS) == PAGE_FLAG_NX);
}

/* Sparse ranges at every distance, so the two often share a table. */
static void neighbours(void) {
  for (int round = 0; round < 3000; round++) {
    uint64_t *r = root(), n = 1 + rand() % 1400;
    uint64_t lo = 0x40000000 + (uint64_t)(rand() % 1024) * PAGE_SIZE;
    uint64_t hi = lo + (n + rand() % 700) * PAGE_SIZE;
    bool up = rand() & 1;
    uint64_t from = up ? lo : hi, to = up ? hi : lo;
    static uint8_t used[1400];
    int every = 1 + rand() % 600;
    for (uint64_t i = 0; i < n; i++)
      if ((used[i] = rand() % every == 0))
        *walk(r, from + i * PAGE_SIZE, true) =
            i % 5 ? FRAME(i) | CLOSED : zram_pte(i + 1);
    CHECK(vmm_move_pages_locked(r, from, to, n * PAGE_SIZE, PROT_WRITE));
    for (uint64_t i = 0; i < n; i++) {
      uint64_t *o = walk(r, from + i * PAGE_SIZE, false);
      uint64_t *m = walk(r, to + i * PAGE_SIZE, false);
      CHECK(!o || !*o);
      uint64_t e = m ? *m : 0;
      CHECK(!used[i] ? !e
            : i % 5  ? (e & PAGE_MASK) == FRAME(i) && (e & PAGE_FLAG_RW)
                     : e == zram_pte(i + 1));
    }
  }
}

static void refusals(void) {
  uint64_t *r = root(), a = 0x40000000, b = 0x80000000;
  for (int i = 0; i < 1024; i++)
    *walk(r, a + i * PAGE_SIZE, true) = FRAME(i) | CLOSED;
  tables_allowed = tables + 2; /* a directory and one table, not the second */
  CHECK(!vmm_move_pages_locked(r, a, b, 1024 * PAGE_SIZE, PROT_WRITE));
  tables_allowed = 1 << 30;
  for (int i = 0; i < 1024; i++)
    CHECK(*walk(r, a + i * PAGE_SIZE, false) == (FRAME(i) | CLOSED));
  *walk(r, b + 0x5000, true) = FRAME(5000) | CLOSED; /* occupied */
  CHECK(!vmm_move_pages_locked(r, a, b, 1024 * PAGE_SIZE, PROT_WRITE));
  CHECK(*walk(r, a, false) == (FRAME(0) | CLOSED));
}

/* The rule the page fault handler uses to restore access. */
static void restored_access(void) {
  uint64_t none = PAGE_FLAG_PRESENT | PAGE_FLAG_NX;
  uint64_t shared[] = {ZERO_FRAME, SHARED_FRAME};
  for (int i = 0; i < 2; i++) {
    uint64_t e = vmm_entry_with_prot(shared[i] | none | PAGE_FLAG_REFAULT |
                                         PAGE_FLAG_MLOCKED,
                                     PROT_READ | PROT_WRITE, true);
    CHECK((e & PAGE_FLAG_USER) && (e & PAGE_FLAG_COW) && !(e & PAGE_FLAG_RW));
    CHECK((e & PAGE_FLAG_REFAULT) && (e & PAGE_FLAG_MLOCKED));
  }
  uint64_t own = vmm_entry_with_prot(FRAME(7) | none, PROT_READ | PROT_WRITE, true);
  CHECK((own & PAGE_FLAG_RW) && !(own & PAGE_FLAG_COW));
  /* MAP_SHARED: writes must reach the common page. */
  uint64_t map = vmm_entry_with_prot(SHARED_FRAME | none, PROT_READ | PROT_WRITE, false);
  CHECK((map & PAGE_FLAG_RW) && !(map & PAGE_FLAG_COW));
}

int main(void) {
  restored_access();
  rights();
  neighbours();
  refusals();
  printf("mremap: PASS\n");
  return 0;
}
