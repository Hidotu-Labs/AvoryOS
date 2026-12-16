#include "lib/rave_tree.h"
#include "console/klog.h"
#include <ascension/mm/heap.h>
#include <stdint.h>

#define RAVE_TEST_KEYS 256u

static uint64_t rave_test_random(uint64_t *state) {
  uint64_t x = *state;
  x ^= x >> 12;
  x ^= x << 25;
  x ^= x >> 27;
  *state = x;
  return x * 0x2545F4914F6CDD1DULL;
}

static uint64_t rave_test_key(unsigned slot) {
  if (slot < 128)
    return slot;
  unsigned shift = (slot % 11u) * 6u;
  if (shift > 60)
    shift = 60;
  uint64_t low = (uint64_t)slot * 0x9E3779B97F4A7C15ULL;
  return low ^ (1ULL << shift);
}

static void *rave_test_value(unsigned slot, uint64_t gen) {
  uintptr_t v = ((uintptr_t)gen << 16) ^ ((uintptr_t)slot << 1) ^ 1u;
  return (void *)(v ? v : 1u);
}

static bool rave_test_differential(enum rave_mode mode, uint64_t iterations,
                                   uint64_t seed) {
  struct rave_tree tree;
  void **ref = kcalloc(RAVE_TEST_KEYS, sizeof(*ref));
  if (!ref)
    return false;
  rave_init_ex(&tree, NULL, mode, NULL);

  static const uint64_t boundaries[] = {
      0, 1, 3, 4, 15, 16, 63, 64, 65, 4095, 4096, 4097,
      (1ULL << 30) - 1, 1ULL << 30, UINT64_MAX - 1, UINT64_MAX};
  bool pass = true;

  for (unsigned i = 0; i < sizeof(boundaries) / sizeof(boundaries[0]); i++) {
    void *v = rave_test_value(i, 1);
    if (rave_insert(&tree, boundaries[i], v) != 0 ||
        rave_lookup(&tree, boundaries[i]) != v ||
        rave_insert(&tree, boundaries[i], v) != -17) {
      pass = false;
      break;
    }
  }
  for (unsigned i = 0; pass && i < sizeof(boundaries) / sizeof(boundaries[0]);
       i++) {
    void *v = rave_lookup(&tree, boundaries[i]);
    if (!v || rave_erase(&tree, boundaries[i]) != v)
      pass = false;
  }
  if (pass && !rave_validate(&tree))
    pass = false;

  uint64_t state = seed ? seed : 0x5241564554455354ULL;
  for (uint64_t op = 0; pass && op < iterations; op++) {
    uint64_t r = rave_test_random(&state);
    unsigned slot = (unsigned)(r % RAVE_TEST_KEYS);
    uint64_t key = rave_test_key(slot);
    unsigned action = (unsigned)((r >> 32) & 3u);

    if (action == 0) {
      void *v = rave_test_value(slot, op + 2);
      int rc = rave_insert(&tree, key, v);
      if (ref[slot]) {
        if (rc != -17)
          pass = false;
      } else if (rc != 0) {
        pass = false;
      } else {
        ref[slot] = v;
      }
    } else if (action == 1) {
      bool stable = false;
      if (rave_lookup(&tree, key) != ref[slot] ||
          rave_lookup_lockless(&tree, key, &stable) != ref[slot] || !stable)
        pass = false;
    } else if (action == 2) {
      if (rave_erase(&tree, key) != ref[slot])
        pass = false;
      ref[slot] = NULL;
    } else if (ref[slot]) {
      void *v = rave_test_value(slot, op + 2);
      if (rave_replace(&tree, key, v) != ref[slot])
        pass = false;
      ref[slot] = v;
    } else if (rave_replace(&tree, key, (void *)1) != NULL) {
      pass = false;
    }
    if ((op & 0x3FFFu) == 0 && !rave_validate(&tree))
      pass = false;
  }

  for (unsigned slot = 0; pass && slot < RAVE_TEST_KEYS; slot++) {
    uint64_t key = rave_test_key(slot);
    if (rave_lookup(&tree, key) != ref[slot])
      pass = false;
    if (ref[slot]) {
      if (rave_erase(&tree, key) != ref[slot])
        pass = false;
      ref[slot] = NULL;
    }
  }
  if (!rave_validate(&tree) || tree.root || tree.nodes || tree.entries)
    pass = false;
  rave_destroy(&tree, NULL);
  kfree(ref);
  return pass;
}

struct rave_fault_ctx {
  uint32_t fail_at;
  uint32_t calls;
};

static void *rave_fault_alloc(size_t size, void *opaque) {
  struct rave_fault_ctx *ctx = opaque;
  ctx->calls++;
  if (ctx->fail_at && ctx->calls == ctx->fail_at)
    return NULL;
  return kmalloc(size);
}

static void rave_fault_free(void *ptr, void *opaque) {
  (void)opaque;
  kfree(ptr);
}

static bool rave_test_fault_injection(void) {
  struct rave_fault_ctx fault = {0, 0};
  struct rave_allocator alloc = {
      .alloc = rave_fault_alloc,
      .free = rave_fault_free,
      .context = &fault,
  };
  for (uint32_t fail_at = 1; fail_at <= 32; fail_at++) {
    struct rave_tree tree;
    fault.fail_at = 0;
    fault.calls = 0;
    rave_init_ex(&tree, &alloc, RAVE_MODE_ADR, NULL);
    if (rave_insert(&tree, 0, (void *)1))
      return false;
    fault.calls = 0;
    fault.fail_at = fail_at;
    int rc = rave_insert(&tree, UINT64_MAX, (void *)3);
    if (rc == 0) {
      bool ok = rave_lookup(&tree, 0) == (void *)1 &&
                rave_lookup(&tree, UINT64_MAX) == (void *)3 &&
                rave_validate(&tree);
      rave_destroy(&tree, NULL);
      return ok;
    }
    if (rc != -12 || tree.entries != 1 ||
        rave_lookup(&tree, 0) != (void *)1 ||
        rave_lookup(&tree, UINT64_MAX) != NULL || !rave_validate(&tree)) {
      rave_destroy(&tree, NULL);
      return false;
    }
    rave_destroy(&tree, NULL);
  }
  return true;
}

bool rave_tree_selftest(void) {
  if (!rave_test_fault_injection()) {
    kprintf("%s", "[RAVE] fault injection selftest FAILED\n");
    return false;
  }
  if (!rave_test_differential(RAVE_MODE_FIXED64, 20000, 0x1122334455667788ULL)) {
    kprintf("%s", "[RAVE] fixed64 differential selftest FAILED\n");
    return false;
  }
  if (!rave_test_differential(RAVE_MODE_ADR, 50000, 0x8877665544332211ULL)) {
    kprintf("%s", "[RAVE] ADR differential selftest FAILED\n");
    return false;
  }
  return true;
}
