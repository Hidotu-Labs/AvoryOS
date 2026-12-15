#define RAVE_HOST_TEST
#include "lib/rave_tree.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static volatile uint64_t g_sink;

static inline uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint64_t splitmix64(uint64_t *x) {
  uint64_t z = (*x += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

enum dist_kind {
  DIST_DENSE_SEQ = 0,
  DIST_CLUSTERED_SPARSE = 1,
  DIST_UNIFORM_SPARSE32 = 2,
  DIST_HIGH_BIT64 = 3,
};

static const char *dist_name(enum dist_kind d) {
  switch (d) {
  case DIST_DENSE_SEQ:
    return "dense_seq";
  case DIST_CLUSTERED_SPARSE:
    return "clustered_sparse";
  case DIST_UNIFORM_SPARSE32:
    return "uniform_sparse32";
  default:
    return "high_bit_64";
  }
}

static void gen_keys(uint64_t *keys, uint64_t *miss_keys, size_t n,
                     enum dist_kind d) {
  uint64_t rng = 0x13579BDF2468ACE0ULL ^ (uint64_t)d;
  for (size_t i = 0; i < n; i++) {
    switch (d) {
    case DIST_DENSE_SEQ:
      keys[i] = (uint64_t)i;
      miss_keys[i] = (uint64_t)(n + i);
      break;
    case DIST_CLUSTERED_SPARSE:
      /* Clusters of 4 keys separated by 1024-key holes */
      keys[i] = ((uint64_t)(i / 4u) * 1024ULL) + (uint64_t)(i % 4u);
      miss_keys[i] = ((uint64_t)(i / 4u) * 1024ULL) + 512ULL + (i % 4u);
      break;
    case DIST_UNIFORM_SPARSE32:
      keys[i] = (uint32_t)splitmix64(&rng);
      miss_keys[i] = (uint32_t)splitmix64(&rng) | (1ULL << 32);
      break;
    case DIST_HIGH_BIT64:
      keys[i] = (1ULL << 62) | ((uint64_t)i * 64ULL);
      miss_keys[i] = (1ULL << 62) | ((uint64_t)i * 64ULL + 1ULL);
      break;
    }
  }
}

static int cmp_u64(const void *a, const void *b) {
  uint64_t va = *(const uint64_t *)a;
  uint64_t vb = *(const uint64_t *)b;
  return (va > vb) - (va < vb);
}

static double median_of(double *arr, size_t n) {
  uint64_t tmp[16];
  for (size_t i = 0; i < n; i++)
    tmp[i] = (uint64_t)(arr[i] * 1000.0);
  qsort(tmp, n, sizeof(uint64_t), cmp_u64);
  return (double)tmp[n / 2] / 1000.0;
}

enum backend_kind {
  BK_RAVE_FIXED64 = 0,
  BK_RAVE_ADR_KM = 1,
  BK_RAVE_ADR_KC = 2,
};

static const char *backend_name(enum backend_kind bk) {
  switch (bk) {
  case BK_RAVE_FIXED64:
    return "RaveFix64 ";
  case BK_RAVE_ADR_KM:
    return "RaveADR-km";
  default:
    return "RaveADR-kc";
  }
}

static void run_workload(enum backend_kind bk, enum dist_kind dist, size_t n,
                         const uint64_t *keys, const uint64_t *miss_keys,
                         const size_t *perm) {
  enum { TRIALS = 5 };
  double t_ins[TRIALS], t_lk[TRIALS], t_ll[TRIALS], t_miss[TRIALS],
      t_iter[TRIALS], t_er[TRIALS];
  struct host_slab_stats mem_st;
  struct rave_stats r_st;
  memset(&mem_st, 0, sizeof(mem_st));
  memset(&r_st, 0, sizeof(r_st));

  bool kmem_mode = (bk == BK_RAVE_ADR_KC);
  struct rave_cost_policy kc_policy;
  rave_default_policy(&kc_policy);
  if (kmem_mode) {
    kc_policy.charge_4 = 64;
    kc_policy.charge_16 = 168;
    kc_policy.charge_64 = sizeof(struct rave_node64);
  }

  for (int tr = 0; tr < TRIALS; tr++) {
    host_slab_reset(kmem_mode);

    {
      struct rave_tree t;
      enum rave_mode mode =
          (bk == BK_RAVE_FIXED64) ? RAVE_MODE_FIXED64 : RAVE_MODE_ADR;
      rave_init_ex(&t, NULL, mode, &kc_policy);

      uint64_t s0 = now_ns();
      for (size_t i = 0; i < n; i++)
        rave_insert(&t, keys[i], (void *)(uintptr_t)(i + 1));
      t_ins[tr] = (double)(now_ns() - s0) / (double)n;

      if (tr == 0) {
        host_slab_get_stats(&mem_st);
        rave_get_stats(&t, &r_st);
      }

      uint64_t acc = 0;
      s0 = now_ns();
      for (size_t i = 0; i < n; i++)
        acc += (uintptr_t)rave_lookup(&t, keys[perm[i]]);
      t_lk[tr] = (double)(now_ns() - s0) / (double)n;

      s0 = now_ns();
      for (size_t i = 0; i < n; i++) {
        bool stable = false;
        acc += (uintptr_t)rave_lookup_lockless(&t, keys[perm[i]], &stable);
      }
      t_ll[tr] = (double)(now_ns() - s0) / (double)n;

      s0 = now_ns();
      for (size_t i = 0; i < n; i++) {
        bool stable = false;
        acc += (uintptr_t)rave_lookup_lockless(&t, miss_keys[i], &stable);
      }
      t_miss[tr] = (double)(now_ns() - s0) / (double)n;

      uint64_t iter_acc = 0;
      s0 = now_ns();
      struct rave_cursor cur;
      rave_cursor_init(&cur, &t, 0);
      uint64_t ck = 0;
      void *cv = NULL;
      while (rave_cursor_next(&cur, &ck, &cv))
        iter_acc += (uintptr_t)cv;
      t_iter[tr] = (double)(now_ns() - s0) / (double)n;
      acc += iter_acc;

      s0 = now_ns();
      for (size_t i = 0; i < n; i++)
        rave_erase(&t, keys[perm[i]]);
      t_er[tr] = (double)(now_ns() - s0) / (double)n;

      g_sink ^= acc;
      rave_destroy(&t, NULL);
    }
  }

  printf("%-10s | %-16s | %6.1f | %6.1f | %6.1f | %6.1f | %6.1f | %6.1f | "
         "%6.1f B | %5llu pg | %6llu alloc | n4/16/64=%llu/%llu/%llu\n",
         backend_name(bk), dist_name(dist), median_of(t_ins, TRIALS),
         median_of(t_lk, TRIALS), median_of(t_ll, TRIALS),
         median_of(t_miss, TRIALS), median_of(t_iter, TRIALS),
         median_of(t_er, TRIALS), (double)mem_st.live_charged / (double)n,
         (unsigned long long)mem_st.reserved_pages,
         (unsigned long long)mem_st.alloc_calls,
         (unsigned long long)r_st.nodes_4, (unsigned long long)r_st.nodes_16,
         (unsigned long long)r_st.nodes_64);
}

struct mt_bench_arg {
  const struct rave_tree *tree;
  const uint64_t *keys;
  size_t n;
  uint64_t iters;
  uint64_t sum;
};

static void *mt_reader_worker(void *arg) {
  struct mt_bench_arg *a = (struct mt_bench_arg *)arg;
  uint64_t sum = 0;
  uint64_t rng = 0x5555AAAA11119999ULL ^ (uint64_t)(uintptr_t)&sum;
  for (uint64_t i = 0; i < a->iters; i++) {
    uint64_t k = a->keys[splitmix64(&rng) % a->n];
    bool stable = false;
    void *v = rave_lookup_lockless(a->tree, k, &stable);
    sum += (uintptr_t)v;
  }
  a->sum = sum;
  return NULL;
}

static void run_smp_bench(size_t n, const uint64_t *keys) {
  struct rave_tree rave_t;
  rave_init(&rave_t);
  for (size_t i = 0; i < n; i++)
    rave_insert(&rave_t, keys[i], (void *)(uintptr_t)(i + 1));

  printf("\n[SMP Lockless Read Scaling] (N=%zu, 2M ops/thread)\n", n);
  unsigned thread_counts[] = {1, 2, 4, 8};
  for (size_t ti = 0; ti < 4; ti++) {
    unsigned nt = thread_counts[ti];
    pthread_t tids[8];
    struct mt_bench_arg args[8];

    uint64_t s0 = now_ns();
    for (unsigned i = 0; i < nt; i++) {
      args[i].tree = &rave_t;
      args[i].keys = keys;
      args[i].n = n;
      args[i].iters = 2000000ULL;
      pthread_create(&tids[i], NULL, mt_reader_worker, &args[i]);
    }
    for (unsigned i = 0; i < nt; i++) {
      pthread_join(tids[i], NULL);
      g_sink ^= args[i].sum;
    }
    double sec = (double)(now_ns() - s0) / 1e9;
    double mops = ((double)nt * 2.0) / sec;
    printf("  %u threads | %-10s | %7.2f Mops/sec\n", nt, "RaveADR-km", mops);
  }

  rave_destroy(&rave_t, NULL);
}

int main(void) {
  const size_t N = 65536;
  uint64_t *keys = malloc(N * sizeof(uint64_t));
  uint64_t *miss_keys = malloc(N * sizeof(uint64_t));
  size_t *perm = malloc(N * sizeof(size_t));
  for (size_t i = 0; i < N; i++)
    perm[i] = i;
  uint64_t rng = 0x9876543210FEDCBAULL;
  for (size_t i = N - 1; i > 0; i--) {
    size_t j = (size_t)(splitmix64(&rng) % (i + 1));
    size_t tmp = perm[i];
    perm[i] = perm[j];
    perm[j] = tmp;
  }

  printf("Backend    | Distribution     | ins ns | lk  ns | ll  ns | miss ns | "
         "iter ns | del ns | Mem/ent  | Slabs    | Allocs       | Nodes\n");
  printf("-----------+------------------+--------+--------+--------+---------+-"
         "--------+--------+----------+----------+--------------+-------\n");

  for (int d = 0; d < 4; d++) {
    gen_keys(keys, miss_keys, N, (enum dist_kind)d);
    for (int bk = 0; bk < 3; bk++) {
      run_workload((enum backend_kind)bk, (enum dist_kind)d, N, keys,
                   miss_keys, perm);
    }
    printf("-----------+------------------+--------+--------+--------+---------+-"
           "--------+--------+----------+----------+--------------+-------\n");
  }

  gen_keys(keys, miss_keys, N, DIST_CLUSTERED_SPARSE);
  run_smp_bench(N, keys);

  free(keys);
  free(miss_keys);
  free(perm);
  return 0;
}
