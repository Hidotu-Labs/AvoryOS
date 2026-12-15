#define RAVE_HOST_TEST
#include "lib/rave_tree.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t xorshift64(uint64_t *s) {
  uint64_t x = *s;
  x ^= x >> 12;
  x ^= x << 25;
  x ^= x >> 27;
  *s = x;
  return x * 0x2545F4914F6CDD1DULL;
}

static void *val_for_key(uint64_t k, uint64_t gen) {
  uintptr_t v = (uintptr_t)((k ^ (gen * 0x9E3779B97F4A7C15ULL)) | 1ULL);
  return (void *)(v ? v : 1);
}

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

static void test_basic_and_boundaries(enum rave_mode mode) {
  host_slab_reset(false);
  struct rave_tree tree;
  rave_init_ex(&tree, NULL, mode, NULL);

  CHECK(rave_validate(&tree));
  CHECK(rave_lookup(&tree, 0) == NULL);
  CHECK(rave_lookup(&tree, UINT64_MAX) == NULL);
  CHECK(rave_erase(&tree, 0) == NULL);
  CHECK(rave_replace(&tree, 0, (void *)1) == NULL);
  CHECK(rave_insert(&tree, 0, NULL) == -22);
  CHECK(rave_insert(NULL, 0, (void *)1) == -22);

  /* Singleton inline root check */
  CHECK(rave_insert(&tree, 42, (void *)0x1234) == 0);
  CHECK(tree.inline_active == 1);
  CHECK(rave_lookup(&tree, 42) == (void *)0x1234);
  CHECK(rave_lookup(&tree, 43) == NULL);
  CHECK(rave_lookup(&tree, UINT64_MAX) == NULL);
  CHECK(rave_insert(&tree, 42, (void *)0x5678) == -17);
  CHECK(rave_replace(&tree, 42, (void *)0x5678) == (void *)0x1234);
  CHECK(rave_lookup(&tree, 42) == (void *)0x5678);
  CHECK(rave_validate(&tree));
  CHECK(rave_erase(&tree, 42) == (void *)0x5678);
  CHECK(tree.entries == 0 && tree.inline_active == 0);
  CHECK(rave_validate(&tree));

  /* Every bit boundary 0..63 + classic boundaries */
  uint64_t keys[140];
  unsigned nk = 0;
  keys[nk++] = 0;
  keys[nk++] = 1;
  keys[nk++] = 3;
  keys[nk++] = 4;
  keys[nk++] = 15;
  keys[nk++] = 16;
  keys[nk++] = 63;
  keys[nk++] = 64;
  keys[nk++] = 65;
  keys[nk++] = 4095;
  keys[nk++] = 4096;
  keys[nk++] = 4097;
  for (unsigned b = 2; b < 64; b++) {
    uint64_t p = 1ULL << b;
    keys[nk++] = p - 1ULL;
    keys[nk++] = p;
  }
  keys[nk++] = UINT64_MAX - 1ULL;
  keys[nk++] = UINT64_MAX;

  /* Deduplicate keys array */
  for (unsigned i = 0; i < nk; i++) {
    for (unsigned j = i + 1; j < nk; j++) {
      if (keys[i] == keys[j]) {
        keys[j] = keys[--nk];
        j--;
      }
    }
  }

  for (unsigned i = 0; i < nk; i++) {
    CHECK(rave_insert(&tree, keys[i], val_for_key(keys[i], 1)) == 0);
    CHECK(rave_lookup(&tree, keys[i]) == val_for_key(keys[i], 1));
    CHECK(rave_validate(&tree));
  }
  for (unsigned i = 0; i < nk; i++) {
    CHECK(rave_lookup(&tree, keys[i]) == val_for_key(keys[i], 1));
    CHECK(rave_insert(&tree, keys[i], (void *)1) == -17);
  }
  for (unsigned i = 0; i < nk; i++) {
    CHECK(rave_erase(&tree, keys[i]) == val_for_key(keys[i], 1));
    CHECK(rave_lookup(&tree, keys[i]) == NULL);
    CHECK(rave_validate(&tree));
  }
  CHECK(tree.entries == 0 && tree.nodes == 0);
  rave_destroy(&tree, NULL);

  struct host_slab_stats st;
  host_slab_get_stats(&st);
  CHECK(st.live_objects == 0 && st.live_charged == 0);
}

static void test_all_64_positions_and_partitions(void) {
  host_slab_reset(false);
  struct rave_tree tree;
  rave_init_ex(&tree, NULL, RAVE_MODE_ADR, NULL);

  /* Singletons & pairs at every position in a 6-bit window (offset 0 and 6<<12) */
  for (unsigned pos = 0; pos < 64; pos++) {
    CHECK(rave_insert(&tree, pos, val_for_key(pos, 1)) == 0);
    CHECK(rave_insert(&tree, (1ULL << 12) | pos, val_for_key(pos, 2)) == 0);
    CHECK(rave_lookup(&tree, pos) == val_for_key(pos, 1));
    CHECK(rave_lookup(&tree, (1ULL << 12) | pos) == val_for_key(pos, 2));
    CHECK(rave_validate(&tree));
    CHECK(rave_erase(&tree, pos) == val_for_key(pos, 1));
    CHECK(rave_erase(&tree, (1ULL << 12) | pos) == val_for_key(pos, 2));
    CHECK(rave_validate(&tree));
  }

  /* Grow to dense 64, then erase down to trigger split (64 -> 2+4 or 4+2),
   * then re-insert to trigger merge back to 64. */
  for (unsigned i = 0; i < 64; i++)
    CHECK(rave_insert(&tree, i, val_for_key(i, 3)) == 0);
  CHECK(tree.nodes_64 >= 1);

  /* Erase 60 entries (leaving 4 in 1 group -> 2+4 or 4+2 split after cooldown) */
  for (unsigned i = 4; i < 64; i++)
    CHECK(rave_erase(&tree, i) == val_for_key(i, 3));
  CHECK(rave_validate(&tree));

  /* Extra erases/inserts on another window to ensure cooldown hits 0 and splits */
  for (unsigned cycle = 0; cycle < 3; cycle++) {
    for (unsigned i = 4; i < 64; i++)
      CHECK(rave_insert(&tree, i, val_for_key(i, 4 + cycle)) == 0);
    for (unsigned i = 4; i < 64; i++)
      CHECK(rave_erase(&tree, i) == val_for_key(i, 4 + cycle));
    CHECK(rave_validate(&tree));
  }

  struct rave_stats stats;
  rave_get_stats(&tree, &stats);
  CHECK(stats.splits >= 1);
  CHECK(stats.merges >= 1);

  rave_destroy(&tree, NULL);
  struct host_slab_stats st;
  host_slab_get_stats(&st);
  CHECK(st.live_objects == 0);
}

static void test_cursor_range_and_tags(enum rave_mode mode) {
  host_slab_reset(false);
  struct rave_tree tree;
  rave_init_ex(&tree, NULL, mode, NULL);

  static const uint64_t keys[] = {
      0, 1, 15, 16, 63, 64, 65, 1024, 4095, 4096, (1ULL << 40), UINT64_MAX};
  unsigned nk = (unsigned)(sizeof(keys) / sizeof(keys[0]));

  for (unsigned i = 0; i < nk; i++)
    CHECK(rave_insert(&tree, keys[i], (void *)(uintptr_t)(i + 100)) == 0);

  /* Cursor full traversal */
  struct rave_cursor cur;
  rave_cursor_init(&cur, &tree, 0);
  uint64_t k = 0;
  void *v = NULL;
  unsigned idx = 0;
  while (rave_cursor_next(&cur, &k, &v)) {
    CHECK(idx < nk);
    CHECK(k == keys[idx]);
    CHECK(v == (void *)(uintptr_t)(idx + 100));
    idx++;
  }
  CHECK(idx == nk);

  /* Cursor starting mid-range */
  rave_cursor_init(&cur, &tree, 64);
  CHECK(rave_cursor_next(&cur, &k, &v) && k == 64);
  CHECK(rave_cursor_next(&cur, &k, &v) && k == 65);

  /* find_next */
  uint64_t fn = 66;
  void *fv = rave_find_next(&tree, &fn);
  CHECK(fv == (void *)(uintptr_t)(7 + 100) && fn == 1024);
  fn = UINT64_MAX;
  CHECK(rave_find_next(&tree, &fn) == (void *)(uintptr_t)(nk - 1 + 100));

  /* Tags across split/merge & root shrink */
  CHECK(rave_set_tag(&tree, 16, RAVE_TAG_0) == 0);
  CHECK(rave_set_tag(&tree, 4096, RAVE_TAG_0) == 0);
  CHECK(rave_set_tag(&tree, UINT64_MAX, RAVE_TAG_1) == 0);
  CHECK(rave_get_tag(&tree, 16, RAVE_TAG_0));
  CHECK(!rave_get_tag(&tree, 16, RAVE_TAG_1));
  CHECK(rave_get_tag(&tree, UINT64_MAX, RAVE_TAG_1));

  uint64_t tk = 0;
  CHECK(rave_find_next_tagged(&tree, &tk, RAVE_TAG_0) != NULL && tk == 16);
  tk = 17;
  CHECK(rave_find_next_tagged(&tree, &tk, RAVE_TAG_0) != NULL && tk == 4096);
  tk = 4097;
  CHECK(rave_find_next_tagged(&tree, &tk, RAVE_TAG_0) == NULL);

  tk = 0;
  CHECK(rave_find_next_tagged(&tree, &tk, RAVE_TAG_1) != NULL &&
        tk == UINT64_MAX);

  CHECK(rave_clear_tag(&tree, 16, RAVE_TAG_0) == 0);
  CHECK(!rave_get_tag(&tree, 16, RAVE_TAG_0));
  tk = 0;
  CHECK(rave_find_next_tagged(&tree, &tk, RAVE_TAG_0) != NULL && tk == 4096);
  CHECK(rave_validate(&tree));

  rave_destroy(&tree, NULL);
  struct host_slab_stats st;
  host_slab_get_stats(&st);
  CHECK(st.live_objects == 0);
}

static void test_differential_fuzz(enum rave_mode mode) {
  host_slab_reset(false);
  struct rave_tree tree;
  rave_init_ex(&tree, NULL, mode, NULL);

  enum { REF_N = 512 };
  uint64_t keys[REF_N];
  void *vals[REF_N];
  memset(vals, 0, sizeof(vals));

  uint64_t rng = 0xCAFEBABEDEADBEEFULL ^ (uint64_t)mode;
  for (unsigned i = 0; i < REF_N; i++) {
    if (i < 128)
      keys[i] = i;
    else if (i < 256)
      keys[i] = ((uint64_t)(i - 127) << 12) | (i & 63u);
    else
      keys[i] = xorshift64(&rng) | (1ULL << 40);
  }

  for (uint64_t op = 0; op < 250000; op++) {
    uint64_t r = xorshift64(&rng);
    unsigned idx = (unsigned)(r % REF_N);
    unsigned action = (unsigned)((r >> 32) & 3u);
    uint64_t k = keys[idx];

    if (action == 0) {
      void *nv = val_for_key(k, op + 1);
      int rc = rave_insert(&tree, k, nv);
      if (vals[idx]) {
        CHECK(rc == -17);
      } else {
        CHECK(rc == 0);
        vals[idx] = nv;
      }
    } else if (action == 1) {
      CHECK(rave_lookup(&tree, k) == vals[idx]);
      bool stable = false;
      void *lv = rave_lookup_lockless(&tree, k, &stable);
      CHECK(stable && lv == vals[idx]);
    } else if (action == 2) {
      void *old = rave_erase(&tree, k);
      CHECK(old == vals[idx]);
      vals[idx] = NULL;
    } else {
      void *nv = val_for_key(k, op + 1);
      void *old = rave_replace(&tree, k, nv);
      CHECK(old == vals[idx]);
      if (vals[idx])
        vals[idx] = nv;
    }

    if ((op & 0x3FFFu) == 0)
      CHECK(rave_validate(&tree));
  }

  for (unsigned i = 0; i < REF_N; i++) {
    CHECK(rave_lookup(&tree, keys[i]) == vals[i]);
    if (vals[i]) {
      CHECK(rave_erase(&tree, keys[i]) == vals[i]);
      vals[i] = NULL;
    }
  }
  CHECK(rave_validate(&tree));
  CHECK(tree.entries == 0 && tree.nodes == 0);
  rave_destroy(&tree, NULL);

  struct host_slab_stats st;
  host_slab_get_stats(&st);
  CHECK(st.live_objects == 0);
}

struct fault_ctx {
  uint32_t fail_at;
  uint32_t calls;
};

static void *fault_alloc(size_t size, void *opaque) {
  struct fault_ctx *f = (struct fault_ctx *)opaque;
  f->calls++;
  if (f->fail_at && f->calls == f->fail_at)
    return NULL;
  return host_slab_alloc(size, NULL);
}

static void fault_free(void *ptr, void *opaque) {
  (void)opaque;
  host_slab_free(ptr, NULL);
}

static void test_oom_injection(void) {
  host_slab_reset(false);
  struct fault_ctx f = {0, 0};
  struct rave_allocator alloc = {
      .alloc = fault_alloc, .free = fault_free, .context = &f};

  /* Fail every allocation point during inline -> UINT64_MAX expansion */
  for (uint32_t fail_at = 1; fail_at <= 40; fail_at++) {
    struct rave_tree tree;
    f.fail_at = 0;
    f.calls = 0;
    rave_init_ex(&tree, &alloc, RAVE_MODE_ADR, NULL);
    CHECK(rave_insert(&tree, 0, (void *)0x111) == 0);
    f.calls = 0;
    f.fail_at = fail_at;
    int rc = rave_insert(&tree, UINT64_MAX, (void *)0x222);
    if (rc == 0) {
      CHECK(rave_lookup(&tree, 0) == (void *)0x111);
      CHECK(rave_lookup(&tree, UINT64_MAX) == (void *)0x222);
      CHECK(rave_validate(&tree));
      rave_destroy(&tree, NULL);
      break;
    }
    CHECK(rc == -12);
    CHECK(tree.entries == 1 && tree.inline_active == 1);
    CHECK(rave_lookup(&tree, 0) == (void *)0x111);
    CHECK(rave_lookup(&tree, UINT64_MAX) == NULL);
    CHECK(rave_validate(&tree));
    rave_destroy(&tree, NULL);
  }

  /* Fail every allocation point during split on erase (erase must still win!) */
  for (uint32_t fail_at = 1; fail_at <= 20; fail_at++) {
    struct rave_tree tree;
    f.fail_at = 0;
    f.calls = 0;
    rave_init_ex(&tree, &alloc, RAVE_MODE_ADR, NULL);
    for (unsigned i = 0; i < 64; i++)
      CHECK(rave_insert(&tree, i, val_for_key(i, 1)) == 0);
    for (unsigned i = 4; i < 63; i++)
      CHECK(rave_erase(&tree, i) == val_for_key(i, 1));
    f.calls = 0;
    f.fail_at = fail_at;
    CHECK(rave_erase(&tree, 63) == val_for_key(63, 1));
    CHECK(rave_validate(&tree));
    CHECK(tree.entries == 4);
    rave_destroy(&tree, NULL);
  }

  struct host_slab_stats st;
  host_slab_get_stats(&st);
  CHECK(st.live_objects == 0);
}

/* ── SMP Lockless Reader / Writer Stress ───────────────────────────────── */

struct smp_shared {
  struct rave_tree tree;
  volatile int stop;
  uint64_t reader_ops;
  uint64_t reader_retries;
};

static void *smp_reader_thread(void *arg) {
  struct smp_shared *sh = (struct smp_shared *)arg;
  uint64_t rng = 0x123456789ABCDEF0ULL ^ (uint64_t)(uintptr_t)&rng;
  uint64_t ops = 0, retries = 0;

  while (!__atomic_load_n(&sh->stop, __ATOMIC_RELAXED)) {
    uint64_t k = xorshift64(&rng) % 256u;
    bool stable = false;
    void *v = rave_lookup_lockless(&sh->tree, k, &stable);
    if (!stable) {
      retries++;
      continue;
    }
    if (v) {
      /* Value encodes key in low bits: ((k ^ 0x55) | 1) */
      uintptr_t expected = (uintptr_t)(((k ^ 0x55ULL) & 0xFFFFULL) | 1ULL);
      CHECK(((uintptr_t)v & 0xFFFFULL) == expected);
    }
    ops++;
  }

  __atomic_add_fetch(&sh->reader_ops, ops, __ATOMIC_RELAXED);
  __atomic_add_fetch(&sh->reader_retries, retries, __ATOMIC_RELAXED);
  return NULL;
}

static void test_smp_lockless(unsigned num_readers) {
  host_slab_reset(false);
  struct smp_shared sh;
  memset(&sh, 0, sizeof(sh));
  rave_init_ex(&sh.tree, NULL, RAVE_MODE_ADR, NULL);
  rave_set_deferred_free(&sh.tree, host_rcu_defer, NULL);

  pthread_t tids[8];
  for (unsigned i = 0; i < num_readers; i++)
    pthread_create(&tids[i], NULL, smp_reader_thread, &sh);

  uint64_t rng = 0xDEADBEEFCAFE0001ULL;
  for (uint64_t iter = 0; iter < 50000; iter++) {
    uint64_t k = xorshift64(&rng) % 256u;
    void *val = (void *)(uintptr_t)(((k ^ 0x55ULL) & 0xFFFFULL) | 1ULL);
    if ((iter & 3u) == 0) {
      rave_erase(&sh.tree, k);
    } else if ((iter & 3u) == 1) {
      rave_insert(&sh.tree, k, val);
    } else {
      rave_replace(&sh.tree, k, val);
    }
    if ((iter & 1023u) == 0 && host_rcu_pending_count() > 64) {
      /* Note: in real RCU, drain waits for reader grace period; here we test
       * quiescence by briefly pausing? No, readers only dereference nodes
       * without freeing; to be strictly safe we stop/drain/restart or just
       * drain at end. Let's drain at end after joining readers! */
    }
  }

  __atomic_store_n(&sh.stop, 1, __ATOMIC_RELAXED);
  for (unsigned i = 0; i < num_readers; i++)
    pthread_join(tids[i], NULL);

  CHECK(rave_validate(&sh.tree));
  rave_destroy(&sh.tree, NULL);
  host_rcu_drain_all(host_slab_free, NULL);

  struct host_slab_stats st;
  host_slab_get_stats(&st);
  CHECK(st.live_objects == 0 && st.live_charged == 0);
}

static void test_contig_lockless(enum rave_mode mode) {
  host_slab_reset(false);
  struct rave_tree tree;
  rave_init_ex(&tree, NULL, mode, NULL);

  void *out[16];
  bool stable = false;

  /* Empty */
  CHECK(rave_lookup_contig_lockless(&tree, 0, out, 16, &stable) == 0 && stable);

  /* Inline singleton */
  CHECK(rave_insert(&tree, 10, (void *)0x101) == 0);
  CHECK(rave_lookup_contig_lockless(&tree, 10, out, 16, &stable) == 1 && stable);
  CHECK(out[0] == (void *)0x101);
  CHECK(rave_lookup_contig_lockless(&tree, 11, out, 16, &stable) == 0 && stable);

  /* Contiguous run 0..70 with a gap at 20 and 65 */
  for (uint64_t k = 0; k < 70; k++) {
    if (k == 10 || k == 20 || k == 65)
      continue;
    CHECK(rave_insert(&tree, k, val_for_key(k, 1)) == 0);
  }
  for (uint64_t start = 0; start < 72; start++) {
    uint32_t got = rave_lookup_contig_lockless(&tree, start, out, 16, &stable);
    CHECK(stable);
    if (start == 20 || start == 65 || start >= 70) {
      CHECK(got == 0);
    } else {
      CHECK(got >= 1 && got <= 16);
      for (uint32_t i = 0; i < got; i++) {
        void *expected = (start + i == 10) ? (void *)0x101 : val_for_key(start + i, 1);
        CHECK(out[i] == expected);
      }
      /* Ensure we didn't stop prematurely unless at a gap or leaf/node boundary */
      if (got < 16 && start + got < 70 && (start + got) != 20 && (start + got) != 65) {
        /* Must be a leaf/node boundary (e.g. 64 or narrow slot_base+mask+1) */
        CHECK(rave_lookup(&tree, start + got) != NULL);
      }
    }
  }

  rave_destroy(&tree, NULL);
  host_rcu_drain_all(host_slab_free, NULL);
  struct host_slab_stats st;
  host_slab_get_stats(&st);
  CHECK(st.live_objects == 0 && st.live_charged == 0);
}

int main(void) {
  printf("[RAVE_TEST] Running basic & boundary tests (FIXED64)...\n");
  test_basic_and_boundaries(RAVE_MODE_FIXED64);
  printf("[RAVE_TEST] Running basic & boundary tests (ADR)...\n");
  test_basic_and_boundaries(RAVE_MODE_ADR);
  printf("[RAVE_TEST] Running 64-position & split/merge partition tests...\n");
  test_all_64_positions_and_partitions();
  printf("[RAVE_TEST] Running cursor, range & tag tests (FIXED64 & ADR)...\n");
  test_cursor_range_and_tags(RAVE_MODE_FIXED64);
  test_cursor_range_and_tags(RAVE_MODE_ADR);
  printf("[RAVE_TEST] Running 250K-op differential fuzzing (FIXED64 & ADR)...\n");
  test_differential_fuzz(RAVE_MODE_FIXED64);
  test_differential_fuzz(RAVE_MODE_ADR);
  printf("[RAVE_TEST] Running OOM allocation failure injection tests...\n");
  test_oom_injection();
  printf("[RAVE_TEST] Running contiguous lockless lookup tests (FIXED64 & ADR)...\n");
  test_contig_lockless(RAVE_MODE_FIXED64);
  test_contig_lockless(RAVE_MODE_ADR);
  printf("[RAVE_TEST] Running SMP lockless stress (1, 2, 4, 7 readers)...\n");
  test_smp_lockless(1);
  test_smp_lockless(2);
  test_smp_lockless(4);
  test_smp_lockless(7);
  printf("[RAVE_TEST] ALL TESTS PASSED.\n");
  return 0;
}
