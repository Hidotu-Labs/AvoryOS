/* Host test for kernel/src/mm/vma/vma.c. After every random operation the tree
 * must describe the same pages as a plain array, be a correct balanced tree and
 * hold exactly one file and driver reference for each mapping that uses it. */
#include <ascension/fs/vfs.h>
#include <ascension/mm/slab_cache.h>
#include <ascension/mm/vma.h>

extern void *malloc(size_t), free(void *), exit(int) __attribute__((noreturn));
extern int printf(const char *, ...), rand(void), memcmp(const void *, const void *, size_t);
extern void srand(unsigned);
extern void *memset(void *, int, size_t);
static unsigned step;
static const char *op = "";
#define CHECK(c, ...)                                                          \
  do {                                                                         \
    if (!(c)) {                                                                \
      printf("FAIL line %d, step %u, %s: ", __LINE__, step, op);               \
      printf(__VA_ARGS__);                                                     \
      printf("\n");                                                            \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

static int fail_at = -1; /* allocations left until one fails */
static bool failed;
static bool refuse(void) {
  if (fail_at < 0 || fail_at--) return false;
  return failed = true;
}
struct kmem_cache *vma_cache;
void *kmalloc(size_t n) { return refuse() ? NULL : malloc(n); }
void *kmem_cache_alloc(struct kmem_cache *c) { return kmalloc(sizeof(struct vma)); }
void kmem_cache_free(struct kmem_cache *c, void *p) { free(p); }
void kfree(void *p) { free(p); }
int kprintf(const char *f, ...) { return 0; }

enum { PAGES = 160, FILES = 4, P = 4096 };
#define BASE 0x10000000ull
static vfs_node_t files[FILES];
#define file_refs(i) ((int)files[i].refcount - 1)
static int linux_refs[FILES];
static char wrappers[FILES];
void vfs_close(vfs_node_t *n) { CHECK(--n->refcount >= 1, "file reference dropped twice"); }
void linuxkpi_vma_ref(void *w) { linux_refs[(char *)w - wrappers]++; }
void linuxkpi_vma_unref(void *w) { CHECK(--linux_refs[(char *)w - wrappers] >= 0, "driver reference dropped twice"); }
void linuxkpi_vma_set_prot(void *w, uint64_t p) {}

struct page { bool used; uint64_t prot, flags, offset, bytes, mask; int fd, policy, node; void *file, *linux_vma; uint8_t pkey; };
static struct page want[PAGES];
static struct vma_list list;

static struct page page_of(const struct vma *v, uint64_t at) {
  struct page p;
  uint64_t rel = at - v->start;
  memset(&p, 0, sizeof p);
  p.used = true; p.prot = v->prot; p.flags = v->flags; p.pkey = v->pkey;
  p.policy = v->numa_policy; p.mask = v->numa_nodemask; p.node = v->numa_preferred_node;
  p.file = v->file_node; p.linux_vma = v->linux_vma;
  if (v->file_node) {
    p.fd = v->fd; p.offset = v->offset + rel;
    p.bytes = v->file_size <= rel ? 0 : v->file_size - rel < P ? v->file_size - rel : P;
  }
  return p;
}
static int nodes, file_uses[FILES], linux_uses[FILES];
static uint64_t last_end, gap;
static int walk(const struct vma *v) {
  if (!v) return 0;
  uint64_t first = last_end;
  int l = walk(v->left);
  CHECK(v->start < v->end && v->start >= last_end, "order or overlap");
  last_end = v->end;
  nodes++;
  if (v->file_node) file_uses[(vfs_node_t *)v->file_node - files]++;
  if (v->linux_vma) linux_uses[(char *)v->linux_vma - wrappers]++;
  int r = walk(v->right);
  uint64_t g = 0;
#define UP(x) do { uint64_t t = (x); if (t > g) g = t; } while (0)
  if (v->left) { UP(v->left->max_gap); UP(v->start - v->left->max_end); }
  if (v->right) { UP(v->right->max_gap); UP(v->right->min_start - v->end); }
  CHECK(l - r <= 1 && r - l <= 1 && v->height == 1 + (l > r ? l : r), "unbalanced");
  CHECK(v->min_start == (v->left ? v->left->min_start : v->start), "min_start");
  CHECK(v->max_end == (v->right ? v->right->max_end : v->end), "max_end");
  CHECK(v->max_gap == g, "max_gap %#lx, not %#lx", v->max_gap, g);
  return v->height;
}
static void check_tree(struct vma_list *l) {
  nodes = 0; last_end = 0;
  walk(l->root);
  CHECK(nodes == l->count, "count %d, %d nodes", l->count, nodes);
}
static void check(struct vma_list *other) {
  memset(file_uses, 0, sizeof file_uses); memset(linux_uses, 0, sizeof linux_uses);
  if (other) check_tree(other);
  check_tree(&list);
  for (int i = 0; i < FILES; i++)
    CHECK(file_refs(i) == file_uses[i] && linux_refs[i] == linux_uses[i], "references %d/%d for %d/%d uses", file_refs(i), linux_refs[i], file_uses[i], linux_uses[i]);
  for (int n = 0, i = rand() % PAGES; n < PAGES; n++, i = (i + 7) % PAGES) {
    uint64_t at = BASE + (uint64_t)i * P + rand() % P;
    struct vma *v = vma_find(&list, at);
    CHECK(!v == !want[i].used, "page %d %s", i, v ? "should be free" : "is missing");
    if (v) { struct page p = page_of(v, at & ~4095ull); CHECK(!memcmp(&p, &want[i], sizeof p), "page %d has wrong attributes", i); }
  }
}
/* After a failed allocation the tree decides; it must still be consistent. */
static void resync(void) {
  memset(want, 0, sizeof want);
  for (int i = 0; i < PAGES; i++) { struct vma *v = vma_find(&list, BASE + i * P); if (v) want[i] = page_of(v, BASE + i * P); }
}
static void random_operations(void) {
  static const char *const names[] = {"add", "remove", "remove collect", "mprotect", "merge", "clone", "find gap", "numa", "merge all"};
  static const uint64_t prots[] = {0, 1, 3, 5};
  for (step = 0; step < 150000; step++) {
    int a = rand() % PAGES, n = 1 + rand() % (rand() % 4 ? 6 : 60), k = rand() % 40;
    if (a + n > PAGES) n = PAGES - a;
    uint64_t s = BASE + (uint64_t)a * P, e = s + (uint64_t)n * P;
    k = k < 16 ? 0 : k < 22 ? 1 : k < 26 ? 2 : k < 32 ? 3 : k < 36 ? 4 : k - 31;
    if (k > 8) k = 0;
    op = names[k];
    failed = false;
    fail_at = rand() % 20 ? -1 : rand() % 3;
    switch (k) {
    case 0: {
      bool free_range = true;
      for (int i = a; i < a + n; i++) free_range &= !want[i].used;
      int f = rand() % 3 ? -1 : rand() % FILES, w = rand() % 6 ? -1 : rand() % FILES;
      uint64_t prot = prots[rand() % 4], flags = rand() % 8 ? 0x22 : 0x122, size = f < 0 ? 0 : rand() % (n * P + 1);
      int r = vma_add(&list, s, e, prot, flags, f < 0 ? -1 : 3, f < 0 ? 0 : 8 * P, f < 0 ? NULL : &files[f], size);
      CHECK((r == 0) == (free_range && !failed), "returned %d", r);
      if (r) break;
      if (w >= 0) vma_attach_linux(&list, s, &wrappers[w]);
      struct vma *v = vma_find(&list, s);
      CHECK(v && v->start == s && v->end == e, "not found");
      for (int i = a; i < a + n; i++) want[i] = page_of(v, BASE + i * P);
      break;
    }
    case 1: case 2: {
      bool any = false;
      for (int i = a; i < a + n; i++) { any |= want[i].used; memset(&want[i], 0, sizeof want[i]); }
      bool got = false;
      if (k == 1) got = vma_remove(&list, s, e);
      else {
        static struct vma_drop_list drops;
        memset(&drops, 0, sizeof drops);
        do { got |= vma_remove_collect(&list, s, e, &drops); vma_drop_list_release(&drops); } while (drops.more);
      }
      CHECK(got == any, "returned %d", got);
      if (failed) { for (int i = a; i < a + n; i++) CHECK(!vma_find(&list, BASE + i * P), "still mapped"); check_tree(&list); resync(); }
      break;
    }
    case 3: {
      int key = rand() % 3 - 1;
      uint64_t prot = prots[rand() % 4];
      vma_mprotect_pkey(&list, s, e, prot, key);
      if (failed) { check_tree(&list); struct page old[PAGES]; for (int i = 0; i < PAGES; i++) old[i] = want[i]; resync();
        for (int i = 0; i < PAGES; i++) CHECK(old[i].used == want[i].used, "a mapping was lost"); break; }
      for (int i = a; i < a + n; i++) if (want[i].used) { want[i].prot = prot; if (key >= 0) want[i].pkey = key; }
      break;
    }
    case 4: case 8:
      if (k == 4) vma_merge_range(&list, s, e); else vma_merge_adjacent(&list);
      break;
    case 5: {
      struct vma_list copy;
      bool ok = vma_list_clone(&copy, &list);
      CHECK(ok != failed, "returned %d", ok);
      if (!ok) break;
      check(&copy);
      CHECK(copy.count == list.count, "count");
      struct vma_list keep = list;
      list = copy;
      for (int i = 0; i < PAGES; i++) { struct vma *v = vma_find(&list, BASE + i * P); struct page p; CHECK(!v == !want[i].used, "page %d", i); if (v) { p = page_of(v, BASE + i * P); CHECK(!memcmp(&p, &want[i], sizeof p), "page %d differs", i); } }
      copy = list; list = keep;
      vma_list_destroy(rand() % 2 ? &copy : &list) ;
      if (!list.root) list = copy;
      break;
    }
    case 6: {
      uint64_t len = (uint64_t)n * P, g = vma_find_gap(&list, len, BASE, BASE + PAGES * P);
      int run = 0, best = 0;
      for (int i = 0; i < PAGES; i++) { run = want[i].used ? 0 : run + 1; if (run > best) best = run; }
      CHECK((g != 0) == (best >= n), "gap of %d pages: %#lx, largest %d", n, g, best);
      if (g) for (uint64_t x = g; x < g + len; x += P) CHECK(x >= BASE && x < BASE + PAGES * P && !want[(x - BASE) / P].used, "gap is in use");
      break;
    }
    case 7: {
      struct vma *v = vma_find(&list, s);
      if (!v) break;
      v->numa_policy = rand() % 2; v->numa_nodemask = v->numa_policy; v->numa_preferred_node = -1;
      for (uint64_t x = v->start; x < v->end; x += P) want[(x - BASE) / P] = page_of(v, x);
      break;
    }
    }
    fail_at = -1;
    check(NULL);
    struct vma *o = vma_find_overlap(&list, s, e);
    int first = a;
    while (first < a + n && !want[first].used) first++;
    CHECK(!o == (first == a + n), "overlap");
    if (step % 5000 == 4999) { vma_list_destroy(&list); vma_list_init(&list); memset(want, 0, sizeof want); check(NULL); }
  }
}
int main(void) {
  for (int i = 0; i < FILES; i++) files[i].refcount = 1;
  vma_list_init(&list);
  random_operations();
  vma_list_destroy(&list);
  for (int i = 0; i < FILES; i++) CHECK(!file_refs(i) && !linux_refs[i], "leaked references");
  printf("vma: PASS\n");
  return 0;
}
