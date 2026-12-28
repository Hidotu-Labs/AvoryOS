/* Host tests for kernel/src/mm/zram: the real swap code runs over 4-level page
 * tables built in user memory (HHDM offset 0) and a memory-backed disk.
 *
 *   swap_host_test SCENARIO
 *
 * Only the kernel headers are included; libc prototypes are declared here. */
#include "drivers/storage/block.h"
#include "lib/string.h"
#include <ascension/mm/pmm.h>
#include <ascension/mm/vma.h>
#include <ascension/mm/vmm.h>
#include <ascension/mm/zram.h>
#include <ascension/sched/sched.h>
#include "smp/smp.h"

extern void *malloc(size_t), *calloc(size_t, size_t);
extern void *aligned_alloc(size_t, size_t);
extern void free(void *), exit(int) __attribute__((noreturn));
extern int printf(const char *, ...);
extern unsigned alarm(unsigned);
extern int pthread_create(unsigned long *, const void *, void *(*)(void *), void *);
extern int pthread_join(unsigned long, void **);

#define CHECK(c)                                                               \
  do {                                                                         \
    if (!(c)) {                                                                \
      printf("FAIL line %d: %s\n", __LINE__, #c);                              \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

/* ---- kernel services ---- */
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
void tlb_shootdown_page_for_pcid(uint64_t va, uint64_t cr3, uint16_t p) {
  (void)va; (void)cr3; (void)p;
}
static unsigned tlb_ctx_flushes, tlb_ctx_pcid_flushes;
static uint16_t tlb_ctx_last_pcid;
void tlb_shootdown_context_for(uint64_t cr3) {
  (void)cr3;
  tlb_ctx_flushes++;
}
void tlb_shootdown_context_for_pcid(uint64_t cr3, uint16_t p) {
  (void)cr3;
  tlb_ctx_pcid_flushes++;
  tlb_ctx_last_pcid = p;
}
static struct thread self_thread, daemon_stub;
struct thread *global_thread_list;
uint32_t global_thread_count;
spinlock_t tid_lock = SPINLOCK_INIT;
static void (*on_sleep)(void);
void sched_yield(void) {
  if (self_thread.wakeup_ticks && on_sleep)
    on_sleep();
}
struct thread *sched_create_kernel_thread(void (*f)(void),
                                          struct cpu_info *a, bool b) {
  (void)f; (void)a; (void)b;
  return &daemon_stub;
}
bool sched_set_priority(struct thread *t, uint8_t p, int8_t n) {
  (void)t; (void)p; (void)n;
  return true;
}
void sched_wakeup(struct thread *t) { (void)t; }
uint64_t lapic_timer_get_ticks(void) { return 1; }
int kprintf(const char *f, ...) { (void)f; return 0; }
void *kmalloc(size_t n) { return malloc(n); }
void kfree(void *p) { free(p); }

/* ---- frames: "physical" addresses are host pointers ---- */
#define MAX_FRAMES 65536
static uint32_t refs_[MAX_FRAMES];
static uint8_t *pool;
static uint32_t stack_[MAX_FRAMES], top;
static spinlock_t pmm_lk = SPINLOCK_INIT;
static uint64_t frames_free = 1 << 20; /* what the watermarks see */
static uint32_t frame_no(const void *p) {
  uint64_t i = ((const uint8_t *)p - pool) / PAGE_SIZE;
  CHECK(i < MAX_FRAMES);
  return (uint32_t)i;
}
void *pmm_alloc(void) {
  spinlock_acquire(&pmm_lk);
  CHECK(top);
  uint32_t i = stack_[--top];
  refs_[i] = 1;
  spinlock_release(&pmm_lk);
  return pool + (uint64_t)i * PAGE_SIZE;
}
void pmm_incref(void *p) { __atomic_add_fetch(&refs_[frame_no(p)], 1, 5); }
void pmm_free_page(void *p) {
  uint32_t i = frame_no(p);
  uint32_t left = __atomic_sub_fetch(&refs_[i], 1, 5);
  CHECK(left != ~0u);
  if (left)
    return;
  spinlock_acquire(&pmm_lk);
  stack_[top++] = i;
  spinlock_release(&pmm_lk);
}
uint16_t pmm_get_ref(void *p) { return __atomic_load_n(&refs_[frame_no(p)], 5); }
bool pmm_is_managed(uint64_t p) { (void)p; return true; }
void pmm_mark_anon(void *p, size_t n) { (void)p; (void)n; }
uint64_t pmm_get_hhdm_offset(void) { return 0; }
uint64_t pmm_get_zero_page_phys(void) { return 0; }
uint64_t vmm_vdso_phys, vmm_vdso32_phys;
uint64_t pmm_get_free_pages_including_pcp(void) { return frames_free; }
uint64_t pmm_get_total_memory(void) { return 256ull << 20; }
void pmm_pcp_drain_all(void) {}
size_t mm_file_cache_reclaim(size_t n) { (void)n; return 0; }
size_t vfs_cache_page_count(void) { return 0; }

/* ---- page tables ---- */
static spinlock_t ptl = SPINLOCK_INIT;
void vmm_lock_acquire_at_for(uint64_t *p, uint64_t va, uint64_t ip) {
  (void)p; (void)va; (void)ip;
  spinlock_acquire(&ptl);
}
void vmm_lock_release(void) { spinlock_release(&ptl); }
static uint64_t *walk(uint64_t cr3, uint64_t va, bool create) {
  uint64_t *t = (uint64_t *)cr3;
  for (int s = 39; s > 12; s -= 9) {
    uint64_t *e = &t[(va >> s) & 511];
    if (!(*e & PAGE_FLAG_PRESENT)) {
      if (!create)
        return NULL;
      void *n = pmm_alloc();
      memset(n, 0, PAGE_SIZE);
      *e = (uint64_t)n | PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_RW;
    }
    t = (uint64_t *)(*e & PAGE_MASK);
  }
  return &t[(va >> 12) & 511];
}
/* Only 4 KB pages here; test_huge_pages_boot.py swaps 2 MB ones. */
bool vmm_is_huge_page(uint64_t *cr3, uint64_t va) { return false; }
bool vmm_huge_page_test_cold(uint64_t *cr3, uint64_t va) { return false; }
bool vmm_split_huge_page(uint64_t *cr3, uint64_t va) { return true; }

uint64_t *vmm_get_pte_ptr(uint64_t *cr3, uint64_t va) {
  return walk((uint64_t)cr3, va, false);
}

/* ---- address spaces: one VMA each, freed like munmap + mm_put ---- */
struct space {
  struct mm_struct mm;
  struct vma vma;
  struct thread thread[2]; /* two threads share the mm */
  uint64_t cr3;
};
struct vma *vma_find(struct vma_list *l, uint64_t va) {
  struct vma *v = l->root;
  return v && va >= v->start && va < v->end ? v : NULL;
}
void mm_put(struct mm_struct *mm, uint64_t cr3) {
  (void)cr3;
  CHECK(__atomic_sub_fetch(&mm->ref_count, 1, 5) > 0);
}
static struct space *space_new(uint64_t start, uint64_t pages) {
  struct space *s = calloc(1, sizeof(*s));
  void *root = pmm_alloc();
  memset(root, 0, PAGE_SIZE);
  s->cr3 = (uint64_t)root;
  s->vma.start = start;
  s->vma.end = start + pages * PAGE_SIZE;
  s->vma.prot = PROT_READ | PROT_WRITE;
  s->vma.flags = MAP_PRIVATE | MAP_ANONYMOUS;
  s->mm.vmas.root = &s->vma;
  s->mm.ref_count = 1;
  for (int i = 0; i < 2; i++) {
    s->thread[i].mm = &s->mm;
    s->thread[i].cr3 = s->cr3;
    s->thread[i].global_next = global_thread_list;
    global_thread_list = &s->thread[i];
    global_thread_count++;
  }
  return s;
}
static void free_table(uint64_t *t, int level) {
  for (int i = 0; i < 512; i++) {
    if (level == 1 && zram_pte_slot(t[i]))
      zram_slot_put(zram_pte_slot(t[i]));
    else if (t[i] & PAGE_FLAG_PRESENT) {
      if (level > 1)
        free_table((uint64_t *)(t[i] & PAGE_MASK), level - 1);
      else
        pmm_free_page((void *)(t[i] & PAGE_MASK));
    }
  }
  pmm_free_page(t);
}
static void space_free(struct space *s) {
  for (struct thread **p = &global_thread_list; *p;)
    if ((*p)->mm == &s->mm) {
      *p = (*p)->global_next;
      global_thread_count--;
    } else
      p = &(*p)->global_next;
  CHECK(s->mm.ref_count == 1);
  free_table((uint64_t *)s->cr3, 4);
  free(s);
}

/* Page kinds: 0 random (goes to disk), 1 compressible, 2 one repeated word. */
static void pattern(uint64_t seed, void *page) {
  uint64_t *w = page, x = seed * 0x9E3779B97F4A7C15ull + 1;
  for (int i = 0; i < 512; i++) {
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    w[i] = seed % 3 == 0 ? x : seed % 3 == 1 ? (i & 7) * seed : seed;
  }
}
static void fill(struct space *s, uint64_t va, uint64_t seed) {
  uint64_t *pte = walk(s->cr3, va, true);
  CHECK(!*pte);
  void *f = pmm_alloc();
  pattern(seed, f);
  *pte = (uint64_t)f | PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_RW |
         PAGE_FLAG_NX;
}
static bool present(struct space *s, uint64_t va) {
  uint64_t *p = walk(s->cr3, va, false);
  return p && (*p & PAGE_FLAG_PRESENT);
}
static void verify(struct space *s, uint64_t va, uint64_t seed) {
  uint8_t want[PAGE_SIZE];
  pattern(seed, want);
  uint64_t *p = walk(s->cr3, va, false);
  CHECK(p && (*p & PAGE_FLAG_PRESENT));
  CHECK(!memcmp((void *)(*p & PAGE_MASK), want, PAGE_SIZE));
}

/* ---- disk ---- */
#define DISK_PAGES 1024
static uint8_t disk_mem[DISK_PAGES * 4096];
static bool disk_bad;
static int d_read(struct block_device *d, uint64_t lba, uint32_t n, void *b) {
  CHECK((lba + n) * 512 <= sizeof(disk_mem));
  if (disk_bad)
    return -1;
  memcpy(b, disk_mem + lba * 512, n * 512);
  return 0;
}
static int d_write(struct block_device *d, uint64_t lba, uint32_t n,
                   const void *b) {
  CHECK(lba >= 8 && (lba + n) * 512 <= sizeof(disk_mem));
  memcpy(disk_mem + lba * 512, b, n * 512);
  return 0;
}
static struct block_device disk = {.name = "sda2", .sector_size = 512,
    .total_sectors = DISK_PAGES * 8, .refs = 1,
    .read_sectors = d_read, .write_sectors = d_write};
static struct block_device *zdev;
int block_register(struct block_device *d) { d->refs = 1; zdev = d; return 0; }
struct block_device *block_get_by_name(const char *n) {
  if (!strcmp(n, disk.name))
    return block_ref(&disk);
  return zdev && !strcmp(n, zdev->name) ? block_ref(zdev) : NULL;
}
void block_put(struct block_device *d) {
  CHECK(__atomic_sub_fetch(&d->refs, 1, 5) > 0);
}
#define DISK "/dev/sda2"
#define ZRAM "/dev/zram0"
static void mkswap(void) {
  uint32_t version = 1, last = DISK_PAGES - 1;
  memcpy(disk_mem + 1024, &version, 4);
  memcpy(disk_mem + 1028, &last, 4);
  memcpy(disk_mem + 4086, "SWAPSPACE2", 10);
}

#define BASE 0x7f0000000000ull
#define N 300
static uint64_t used_total(void) {
  uint64_t t, f;
  zram_swap_totals(&t, &f);
  return t - f;
}
static struct space *filled(void) {
  struct space *s = space_new(BASE, N);
  for (int i = 0; i < N; i++)
    fill(s, BASE + i * PAGE_SIZE, i);
  return s;
}
static size_t out(struct space *s) {
  return zram_pageout(&s->mm, s->cr3, s->vma.start, s->vma.end);
}
static void verify_all(struct space *s) {
  for (int i = 0; i < N; i++)
    verify(s, BASE + i * PAGE_SIZE, i);
}

static void roundtrip(void) {
  CHECK(zram_swapon(DISK, 0) == 0);
  struct space *s = filled();
  CHECK(out(s) == N);
  CHECK(used_total() == N);
  CHECK(zram_area_used(ZRAM_AREA_DISK) == N / 3);
  /* Turning off the disk keeps the zram pages where they are. */
  CHECK(zram_swapoff(DISK) == 0);
  for (int i = 0; i < N; i++)
    CHECK(present(s, BASE + i * PAGE_SIZE) == (i % 3 == 0));
  CHECK(used_total() == N - N / 3);
  CHECK(zram_swapoff(ZRAM) == 0);
  verify_all(s);
  CHECK(!zram_is_enabled() && !zram_has_stored_pages() && !used_total());
  CHECK(out(s) == 0); /* no area accepts pages now */
  CHECK(zram_swapon(ZRAM, 0) == 0 && zram_swapon(DISK, 0) == 0);
  CHECK(out(s) == N);
  for (int i = 0; i < N; i++) /* readahead may have restored it already */
    CHECK(zram_fault(&s->mm, s->cr3, BASE + i * PAGE_SIZE, true, false) >= 0);
  verify_all(s);
  CHECK(!used_total() && zram_swapoff(DISK) == 0);
  space_free(s);
}
/* zram=0: disk swap must work alone, and its entries must be visible to the
 * fault handler's zram_has_stored_pages() gate. */
static void diskonly(void) {
  CHECK(!zram_is_enabled() && !zdev);
  CHECK(zram_swapon(DISK, 0) == 0 && zram_is_enabled());
  struct space *s = filled();
  CHECK(out(s) == N && zram_has_stored_pages());
  /* Hibernation may write its image from here on: slots are 1..N. */
  struct block_device *dev = block_get_by_name(DISK + 5), other = *dev;
  CHECK(zram_disk_swap_end(dev) == N + 1 && zram_disk_swap_end(&other) == 0);
  CHECK(zram_fault(&s->mm, s->cr3, BASE, false, false) == 1);
  verify(s, BASE, 0);
  CHECK(zram_swapoff(DISK) == 0);
  CHECK(zram_disk_swap_end(dev) == 0);
  block_put(dev);
  verify_all(s);
  CHECK(!zram_has_stored_pages());
  space_free(s);
}
static struct space *fork_space(struct space *s) {
  struct space *c = space_new(BASE, N);
  for (int i = 0; i < N; i++) {
    uint64_t e = *walk(s->cr3, BASE + i * PAGE_SIZE, false);
    CHECK(zram_slot_get(zram_pte_slot(e)));
    *walk(c->cr3, BASE + i * PAGE_SIZE, true) = e;
  }
  return c;
}
static void fork_(void) {
  CHECK(zram_swapon(DISK, 0) == 0);
  struct space *s = filled();
  CHECK(out(s) == N);
  struct space *c = fork_space(s);
  CHECK(zram_swapoff(DISK) == 0 && zram_swapoff(ZRAM) == 0);
  verify_all(s);
  verify_all(c);
  for (int i = 0; i < N; i++) /* private copies, both writable */
    CHECK((*walk(s->cr3, BASE + i * PAGE_SIZE, false) & PAGE_MASK) !=
          (*walk(c->cr3, BASE + i * PAGE_SIZE, false) & PAGE_MASK));
  space_free(s);
  space_free(c);
}
static void protection(void) {
  struct space *s = filled();
  CHECK(out(s) == N - N / 3); /* random pages have nowhere to go */
  s->vma.prot = PROT_NONE;
  s->vma.pkey = 5;
  uint64_t va = BASE + PAGE_SIZE;
  CHECK(zram_fault(&s->mm, s->cr3, va, false, false) == -13);
  CHECK(zram_swapoff(ZRAM) == 0);
  uint64_t e = *walk(s->cr3, va, false);
  CHECK((e & PAGE_FLAG_PRESENT) && !(e & (PAGE_FLAG_USER | PAGE_FLAG_RW)));
  CHECK((e & PAGE_FLAG_NX) && (e & PAGE_FLAG_PKEY_MASK) == page_flag_pkey(5));
  verify(s, va, 1);
  s->vma.prot = PROT_READ;
  space_free(s);
}
static void nomem(void) {
  struct space *s = filled();
  size_t n = out(s);
  frames_free = 10;
  CHECK(zram_swapoff(ZRAM) == -12);
  CHECK(zram_is_enabled() && used_total() == n);
  frames_free = 1000; /* passes the early check, fails the reserve */
  CHECK(zram_swapoff(ZRAM) == -12 && used_total() == n);
  frames_free = 1 << 20;
  CHECK(zram_swapoff(ZRAM) == 0);
  verify_all(s);
  space_free(s);
}
static void signal_(void) {
  struct space *s = filled();
  size_t n = out(s);
  self_thread.pending_signals = 1ull << (SIGKILL - 1);
  CHECK(zram_swapoff(ZRAM) == -4);
  CHECK(zram_is_enabled() && used_total() == n);
  self_thread.pending_signals = 0;
  CHECK(zram_swapoff(ZRAM) == 0);
  verify_all(s);
  space_free(s);
}
static void priority(void) {
  char name[32];
  uint64_t total, used;
  int prio;
  CHECK(zram_swapon(DISK, 0x8000 | 200) == 0);
  CHECK(zram_get_disk_swap(name, sizeof(name), &total, &used, &prio));
  CHECK(prio == 200 && total == (DISK_PAGES - 1) * 4 && !strcmp(name, "sda2"));
  struct space *s = filled();
  CHECK(out(s) == N && zram_area_used(ZRAM_AREA_DISK) == N);
  CHECK(zram_swapoff(DISK) == 0);
  verify_all(s);
  CHECK(!zram_get_disk_swap(NULL, 0, NULL, NULL, NULL));
  CHECK(zram_swapon(DISK, 0) == 0);
  CHECK(zram_get_disk_swap(NULL, 0, NULL, NULL, &prio) && prio == -2);
  CHECK(zram_swapoff(DISK) == 0);
  space_free(s);
}
static void errors(void) {
  CHECK(zram_swapon("/dev/null", 0) == -22 && zram_swapoff("/dev/null") == -22);
  CHECK(zram_swapon("/dev/nope", 0) == -2 && zram_swapoff("/dev/nope") == -2);
  CHECK(zram_swapon("/swapfile", 0) == -2);
  CHECK(zram_swapon(DISK, 1ull << 19) == -22);
  CHECK(zram_swapoff(DISK) == -22); /* not active */
  CHECK(zram_swapon(ZRAM, 0) == -16);
  CHECK(zram_swapon(DISK, 0) == 0 && zram_swapon(DISK, 0) == -16);
  CHECK(zram_swapoff(DISK) == 0 && zram_swapoff(DISK) == -22);
  CHECK(zram_swapoff(ZRAM) == 0 && zram_swapoff(ZRAM) == -22);
  memset(disk_mem, 0, 4096);
  CHECK(zram_swapon(DISK, 0) == -22); /* no swap header */
}
/* A 100 TiB reservation with one page at each end must not be walked. */
static void sparse(void) {
  struct space *s = space_new(0x10000, 100ull << 28);
  uint64_t last = s->vma.end - PAGE_SIZE;
  fill(s, 0x10000, 1);
  fill(s, last, 2);
  zram_pageout(&s->mm, s->cr3, 0x10000, 0x11000);
  zram_pageout(&s->mm, s->cr3, last, last + PAGE_SIZE);
  CHECK(used_total() == 2 && zram_swapoff(ZRAM) == 0);
  verify(s, 0x10000, 1);
  verify(s, last, 2);
  space_free(s);
}
/* A slot nobody lists yet (fork in progress) shows up on a later pass. */
static struct space *late_space;
static uint32_t late_slot;
static void late_publish(void) {
  if (late_slot)
    *walk(late_space->cr3, BASE, true) = zram_pte(late_slot);
  late_slot = 0;
}
static void late(void) {
  uint8_t page[PAGE_SIZE];
  late_space = space_new(BASE, N);
  pattern(1, page);
  late_slot = zram_store_page(page);
  on_sleep = late_publish;
  CHECK(zram_swapoff(ZRAM) == 0);
  verify(late_space, BASE, 1);
  space_free(late_space);
  /* One that never shows up is reported instead of hanging. */
  CHECK(zram_swapon(ZRAM, 0) == 0);
  uint32_t slot = zram_store_page(page);
  CHECK(zram_swapoff(ZRAM) == -16 && zram_is_enabled());
  zram_slot_put(slot);
  CHECK(zram_swapoff(ZRAM) == 0);
}
static void header(void) {
  uint8_t page[PAGE_SIZE];
  uint32_t last;
  CHECK(zdev->read_sectors(zdev, 0, 1, page) == 0);
  CHECK(!memcmp(page + 4086, "SWAPSPACE2", 10));
  memcpy(&last, page + 1028, 4);
  CHECK(last == zdev->total_sectors - 1);
  CHECK(zdev->read_sectors(zdev, last, 1, page) == 0 && page[0] == 0);
  CHECK(zdev->read_sectors(zdev, last + 1, 1, page) != 0);
}
static void ioerror(void) {
  CHECK(zram_swapon(DISK, 0x8000 | 200) == 0);
  struct space *s = filled();
  CHECK(out(s) == N);
  disk_bad = true;
  CHECK(zram_swapoff(DISK) == -5 && zram_area_used(ZRAM_AREA_DISK) == N);
  disk_bad = false;
  CHECK(zram_swapoff(DISK) == 0);
  verify_all(s);
  space_free(s);
}
/* Page out and fault on two threads while a third turns areas off and on. */
static bool stop;
static void *churn(void *arg) {
  struct space *s = arg;
  for (uint32_t r = 1; !__atomic_load_n(&stop, 5); r = r * 1103515245 + 12345) {
    uint64_t i = (r >> 8) % N;
    if (r & 0x40000000)
      zram_pageout(&s->mm, s->cr3, BASE + i * PAGE_SIZE,
                   BASE + (i + 16 > N ? N : i + 16) * PAGE_SIZE);
    else
      CHECK(zram_fault(&s->mm, s->cr3, BASE + i * PAGE_SIZE, true, false) >= 0);
  }
  return NULL;
}
static void stress(void) {
  struct space *s[2] = {filled(), filled()};
  unsigned long t[2];
  for (int i = 0; i < 2; i++)
    CHECK(!pthread_create(&t[i], NULL, churn, s[i]));
  for (int i = 0; i < 400; i++) {
    CHECK(zram_swapon(DISK, i & 1 ? 0x8000 | 200 : 0) == 0);
    for (volatile int d = 0; d < 200000; d++) {}
    CHECK(zram_swapoff(DISK) == 0);
    if (i % 4 == 0)
      CHECK(zram_swapoff(ZRAM) == 0 && zram_swapon(ZRAM, 0) == 0);
  }
  __atomic_store_n(&stop, true, 5);
  for (int i = 0; i < 2; i++)
    pthread_join(t[i], NULL);
  CHECK(zram_swapoff(ZRAM) == 0);
  for (int i = 0; i < 2; i++) {
    verify_all(s[i]);
    space_free(s[i]);
  }
}

/* An i386 process maps the shared vDSO frame at ELF32_SIGRETURN_PAGE as an
 * ordinary-looking private anonymous page. Neither reclaim path may swap it
 * out: every other process still executes the frame. The second mapping, at a
 * plain address, checks the frame comparison without the address check. */
static void vdso(void) {
  static const uint64_t at[] = {ELF32_SIGRETURN_PAGE, BASE};
  for (int i = 0; i < 2; i++) {
    struct space *s = space_new(at[i], 1);
    fill(s, at[i], 1);
    vmm_vdso_phys = *walk(s->cr3, at[i], false) & PAGE_MASK;
    for (int pass = 0; pass < 4; pass++)
      CHECK(zram_reclaim(1) == 0);
    CHECK(out(s) == 0);
    verify(s, at[i], 1);
    CHECK(pmm_get_ref((void *)vmm_vdso_phys) == 1);
    vmm_vdso_phys = 0;
    space_free(s);
  }
}

/* An incompressible writable page rejected by zram_reclaim() or zram_pageout()
 * must have PAGE_FLAG_RW restored and PAGE_FLAG_COW cleared so subsequent
 * writes do not take spurious CoW faults. */
static void fill_incompressible(struct space *s, uint64_t va, unsigned n) {
  uint32_t x = 0x12345678u;
  for (unsigned i = 0; i < n; i++) {
    fill(s, va + i * 4096, i + 1);
    uint64_t *pte = walk(s->cr3, va + i * 4096, false);
    CHECK(pte && (*pte & PAGE_FLAG_PRESENT));
    uint32_t *w = (uint32_t *)(uintptr_t)(*pte & PAGE_MASK);
    for (unsigned j = 0; j < 1024; j++) {
      x ^= x << 13;
      x ^= x >> 17;
      x ^= x << 5;
      w[j] = x;
    }
  }
}

static void reject_rw(void) {
  struct space *s = space_new(BASE, 4);
  s->mm.pcid = 7;
  fill_incompressible(s, BASE, 4);
  for (unsigned i = 0; i < 4; i++) {
    uint64_t *pte = walk(s->cr3, BASE + i * 4096, false);
    *pte &= ~PAGE_FLAG_A;
    CHECK((*pte & PAGE_FLAG_RW) && !(*pte & PAGE_FLAG_COW));
  }
  CHECK(zram_reclaim(4) == 0);
  for (unsigned i = 0; i < 4; i++) {
    uint64_t *pte = walk(s->cr3, BASE + i * 4096, false);
    CHECK((*pte & PAGE_FLAG_PRESENT) && (*pte & PAGE_FLAG_RW) &&
          !(*pte & PAGE_FLAG_COW));
  }
  CHECK(zram_pageout(&s->mm, s->cr3, BASE, BASE + 4 * 4096) == 0);
  for (unsigned i = 0; i < 4; i++) {
    uint64_t *pte = walk(s->cr3, BASE + i * 4096, false);
    CHECK((*pte & PAGE_FLAG_PRESENT) && (*pte & PAGE_FLAG_RW) &&
          !(*pte & PAGE_FLAG_COW));
  }
  space_free(s);
}

/* Cold pages are flushed via the mm's PCID (never the all-PCID fallback),
 * while an A-bit-only scan clears PAGE_FLAG_A without an extra shootdown. */
static void pcid_flush(void) {
  struct space *s = space_new(BASE, 2);
  s->mm.pcid = 13;
  for (unsigned i = 0; i < 2; i++) {
    fill(s, BASE + i * 4096, i + 1);
    uint64_t *pte = walk(s->cr3, BASE + i * 4096, false);
    *pte |= PAGE_FLAG_A;
  }
  tlb_ctx_flushes = 0;
  tlb_ctx_pcid_flushes = 0;
  tlb_ctx_last_pcid = 0;
  CHECK(zram_reclaim(2) == 0);
  CHECK(tlb_ctx_flushes == 0 && tlb_ctx_pcid_flushes == 0);
  for (unsigned i = 0; i < 2; i++) {
    uint64_t *pte = walk(s->cr3, BASE + i * 4096, false);
    CHECK((*pte & PAGE_FLAG_PRESENT) && !(*pte & PAGE_FLAG_A));
  }
  CHECK(zram_reclaim(2) == 2);
  CHECK(tlb_ctx_flushes == 0 && tlb_ctx_pcid_flushes >= 1 &&
        tlb_ctx_last_pcid == 13);
  space_free(s);
}

/* LZ4 compressor/decompressor round-trip across compressible, repetitive,
 * incompressible/random, and boundary-length buffers. */
extern size_t zram_lz4_compress(const void *src, size_t n, void *dst, size_t cap);
extern int zram_lz4_decompress(const void *src, size_t n, void *dst, size_t expected);
static void lz4_roundtrip(void) {
  uint8_t src[4096], cmp[4096], out[4096];
  static const size_t sizes[] = {1, 11, 12, 16, 63, 255, 1024, 4096};
  for (unsigned si = 0; si < sizeof(sizes) / sizeof(*sizes); si++) {
    size_t sz = sizes[si];
    /* All zeros */
    memset(src, 0, sz);
    size_t n = zram_lz4_compress(src, sz, cmp, sizeof(cmp));
    CHECK(n > 0);
    memset(out, 0xAA, sz);
    CHECK(zram_lz4_decompress(cmp, n, out, sz) == 0 && !memcmp(src, out, sz));
    /* Repetitive pattern */
    for (size_t i = 0; i < sz; i++)
      src[i] = (uint8_t)((i % 13) + 'A');
    n = zram_lz4_compress(src, sz, cmp, sizeof(cmp));
    CHECK(n > 0);
    memset(out, 0x55, sz);
    CHECK(zram_lz4_decompress(cmp, n, out, sz) == 0 && !memcmp(src, out, sz));
  }
  /* Incompressible 4 KiB page must be rejected when cap is 2048. */
  uint32_t x = 0x9E3779B9u;
  for (size_t i = 0; i < 4096; i++) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    src[i] = (uint8_t)x;
  }
  CHECK(zram_lz4_compress(src, 4096, cmp, 2048) == 0);
  /* Mixed compressible text-like 4 KiB page */
  for (size_t i = 0; i < 4096; i++)
    src[i] = (uint8_t)((i & 31) == 0 ? '\n' : 'a' + ((i / 32) & 7));
  size_t n = zram_lz4_compress(src, 4096, cmp, 2048);
  CHECK(n > 0 && n <= 2048);
  memset(out, 0, sizeof(out));
  CHECK(zram_lz4_decompress(cmp, n, out, 4096) == 0 && !memcmp(src, out, 4096));
}

int main(int argc, char **argv) {
  static const struct { const char *name; void (*run)(void); } tests[] = {
      {"roundtrip", roundtrip}, {"diskonly", diskonly}, {"fork", fork_},
      {"protection", protection}, {"nomem", nomem}, {"signal", signal_},
      {"priority", priority}, {"errors", errors}, {"sparse", sparse},
      {"late", late}, {"header", header}, {"ioerror", ioerror},
      {"stress", stress}, {"vdso", vdso}, {"reject_rw", reject_rw},
      {"pcid_flush", pcid_flush}, {"lz4_roundtrip", lz4_roundtrip}};
  host_cpu.current_thread = &self_thread;
  alarm(120);
  pool = aligned_alloc(4096, (size_t)MAX_FRAMES * 4096);
  while (top < MAX_FRAMES) {
    stack_[top] = top;
    top++;
  }
  mkswap();
  for (unsigned i = 0; argc == 2 && i < sizeof(tests) / sizeof(*tests); i++) {
    if (strcmp(argv[1], tests[i].name))
      continue;
    if (!strcmp(argv[1], "diskonly"))
      kernel_boot_cmdline = "quiet zram=0";
    zram_init();
    tests[i].run();
    CHECK(!zram_area_used(ZRAM_AREA_ZRAM) && !zram_area_used(ZRAM_AREA_DISK));
    /* Every frame came back, except the slot table: zram grows it on demand
     * and keeps it. With nothing stored it is all that memory_bytes counts. */
    struct zram_stats st;
    zram_store_stats(&st);
    CHECK(top + st.memory_bytes / 4096 == MAX_FRAMES);
    CHECK(disk.refs == 1 && (!zdev || zdev->refs == 1));
    printf("ok %s\n", argv[1]);
    return 0;
  }
  printf("unknown scenario\n");
  return 2;
}
