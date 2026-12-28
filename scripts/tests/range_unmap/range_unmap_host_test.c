/* Host test for unmap_range_keep_frames(): GPU mappings hold no reference to
 * their frames, so an unmap must clear exactly the entries of the range, flush
 * them before it returns, and leave every frame alone. An earlier batch version
 * released the frames and looped for ever on a 2 MB page. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE_SIZE 4096ULL
#define PAGE_MASK 0x000FFFFFFFFFF000ULL
#define PAGE_FLAG_PRESENT 1ULL
#define PAGE_FLAG_PS (1ULL << 7)
#define PAGE_FLAG_SWAP (1ULL << 9)
#define USER_SPACE_LIMIT 0x00007FFFFFFFFFFFULL
#define KERNEL_SPACE_BASE 0xFFFF800000000000ULL
#define KERNEL_HEAP_BASE 0xFFFFE00000000000ULL
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

static uint8_t *ram; /* page tables live here, "physical" 0 is unused */
static uint64_t next_table = 1;
#define PHYS_TO_VIRT(p) ((void *)(ram + (p)))
static uint64_t *kernel_root, *user_root;
static uint64_t *vmm_get_kernel_pml4(void) { return kernel_root; }

static int locked, ctx_flush, all_flush, page_flush, swap_puts, frame_drops, huge_unmaps, pending, steps;
static uint64_t huge_at;
static void vmm_lock_acquire_for(uint64_t *root, uint64_t va) {
  (void)root; (void)va;
  CHECK(!locked); locked = 1;
  CHECK(++steps < 100000); /* no endless loop */
}
static void vmm_lock_release(void) { CHECK(locked); locked = 0; pending = 0; }
static uint32_t zram_pte_slot(uint64_t pte) {
  return !(pte & 1) && (pte & PAGE_FLAG_SWAP) ? (uint32_t)((pte & PAGE_MASK) >> 12) : 0;
}
static void zram_slot_put(uint32_t slot) { CHECK(locked && slot); swap_puts++; }
static void devframe_pte_remove(uint64_t va, uint64_t phys) { (void)va; (void)phys; CHECK(locked); frame_drops++; }
static void tlb_flush_deferred(uint64_t va, uint64_t root) { (void)va; (void)root; CHECK(locked); page_flush++; pending = 0; }
static void tlb_flush_deferred_context(uint64_t root) { (void)root; CHECK(locked); ctx_flush++; }
static void tlb_flush_deferred_all(void) { CHECK(locked); all_flush++; }
static void vmm_free_empty_tables(uint64_t *root, uint64_t va) { (void)root; (void)va; CHECK(locked); }
static void vmm_unmap_page(uint64_t *root, uint64_t va) { (void)root; CHECK(!locked); huge_unmaps++; huge_at = va; }

#include "real.inc"

static uint64_t *new_table(void) { return (uint64_t *)(next_table++ * PAGE_SIZE); }
static uint64_t *entry(uint64_t *root, uint64_t va, int level, bool make) {
  uint64_t *t = PHYS_TO_VIRT((uint64_t)root);
  for (int l = 3; l > level; l--) {
    uint64_t *e = &t[(va >> (12 + 9 * l)) & 511];
    if (!(*e & 1)) { if (!make) return NULL; *e = (uint64_t)new_table() | 1; }
    if (*e & PAGE_FLAG_PS) return NULL;
    t = PHYS_TO_VIRT(*e & PAGE_MASK);
  }
  return &t[(va >> (12 + 9 * level)) & 511];
}
static void reset(void) { ctx_flush = all_flush = page_flush = swap_puts = frame_drops = huge_unmaps = steps = 0; }

static void random_round(uint64_t *root, uint64_t base, bool user) {
  enum { N = 1536 };
  static uint64_t before[N];
  int start = rand() % N, end = start + rand() % (N - start) + 1, present = 0, swapped = 0;
  for (int i = 0; i < N; i++) {
    uint64_t v = 0; int r = rand() % 4;
    if (r == 1 || r == 3) v = (uint64_t)(i + 5000) << 12 | 1;
    if (r == 2 && user) v = (uint64_t)(i + 1) << 12 | PAGE_FLAG_SWAP;
    before[i] = *entry(root, base + i * PAGE_SIZE, 0, true) = v;
    if (i >= start && i < end) { present += v & 1; swapped += v && !(v & 1); }
  }
  reset();
  if (user) vmm_unmap_user_range(root, base + start * PAGE_SIZE, base + end * PAGE_SIZE);
  else vmm_unmap_kernel_range(root, base + start * PAGE_SIZE, end - start);
  CHECK(!locked);
  for (int i = 0; i < N; i++)
    CHECK(*entry(root, base + i * PAGE_SIZE, 0, false) == (i >= start && i < end ? 0 : before[i]));
  CHECK(frame_drops == present && swap_puts == swapped);
  CHECK(!present || page_flush + ctx_flush + all_flush >= 1);
  CHECK(page_flush + ctx_flush + all_flush <= 4); /* one per page table */
  CHECK(user ? !all_flush : !ctx_flush);
}

int main(void) {
  ram = calloc(64, PAGE_SIZE);
  kernel_root = new_table(); user_root = new_table();
  for (int i = 0; i < 3000; i++) {
    random_round(user_root, 0x7f0000000000ULL + 0x1FF000, true); /* crosses tables */
    random_round(kernel_root, 0xFFFFC00000000000ULL, false);
  }
  /* Holes at every level, and a 2 MB page in the middle. */
  uint64_t base = 0x10000000000ULL;
  *entry(user_root, base, 0, true) = 7ULL << 12 | 1;
  *entry(user_root, base + 0x200000, 1, true) = 9ULL << 21 | PAGE_FLAG_PS | 1;
  *entry(user_root, base + 0x400000, 0, true) = 8ULL << 12 | 1;
  reset();
  vmm_unmap_user_range(user_root, base - 0x400000, base + 0x40000000);
  CHECK(huge_unmaps == 1 && huge_at == base + 0x200000 && frame_drops == 2);
  /* A kernel range through a process root, or a range past user space. */
  reset();
  vmm_unmap_kernel_range(user_root, 0xFFFFC00000000000ULL, 4);
  vmm_unmap_user_range(user_root, 0x7f0000000000ULL, KERNEL_SPACE_BASE);
  CHECK(!steps);
  free(ram);
  puts("range_unmap: PASS");
  return 0;
}
