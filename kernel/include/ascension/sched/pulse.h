#ifndef SCHED_PULSE_H
#define SCHED_PULSE_H

#include "lib/rbtree.h"
#include <ascension/sched/eevdf_math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PULSE_MIN_WEIGHT          1U
#define PULSE_MAX_WEIGHT          1000000U
#define PULSE_REBASE_THRESHOLD    (UINT64_MAX - (1ULL << 50))

/* Phase 3: PULSE Window + CPU-local Budget (disableable for A/B testing). */
#ifndef PULSE_WINDOW_ENABLED
#define PULSE_WINDOW_ENABLED      1
#endif
#define PULSE_LOOKAHEAD_K         4U
#define PULSE_WINDOW_NS           500000ULL
#define PULSE_SHORT_BURST_US      500U
#define PULSE_BUDGET_CAP_NS       1000000LL
#define PULSE_MIN_BOOST_SLICE_NS  250000LL
#define PULSE_BOOST_CAP_NS        1000000ULL
#define PULSE_BUDGET_MIN_DEBT_NS  (-1000000000LL)

/* Entity/runqueue layout switches (see GNUmakefile defaults):
 * PULSE_ENTITY_COMPACT unions the three u64 fields whose lifetimes
 * never overlap (fifo_seq while queued, exec_start_ns while curr,
 * block_debt while blocked-sleeping) into one slot: 104B -> 88B
 * entity, applicable to every backend.  PULSE_ENTITY_BITPACK
 * additionally packs the six bool flags (+ VANE tier tag) into
 * bitfields: 88B -> 80B.  PULSE_RQ_SLIM drops the always-NULL
 * yield_skip, moves wake_tokens into former padding, and narrows
 * the diagnostic rebase_count to u32.  PULSE_ENTITY_SLICE32 narrows
 * slice/remaining to u32 (exact: stores are clamped <=20ms). */
#ifdef PULSE_ENTITY_BITPACK
#define PULSE_ENTITY_COMPACT 1
#endif

#ifdef PULSE_RQ_BACKEND_BUCKET
#define PULSE_BUCKET_COUNT        64U
#define PULSE_BUCKET_SHIFT        18U
#define PULSE_BUCKET_MASK         (PULSE_BUCKET_COUNT - 1U)
#define PULSE_BUCKET_WIDTH_NS     (1ULL << PULSE_BUCKET_SHIFT)
#define PULSE_PROMOTE_BATCH       8U
#endif

/*
 * VANE backend (experimental, v2): exact ordered front buffer + RB backing.
 *
 * Architecture (selected after the Phase-2 candidate evaluation; see
 * docs/development/pulse-vane-tree.md):
 *   - The front buffer is a circular array of entity pointers holding a
 *     prefix of the queue order: the smallest queued entities, sorted by
 *     (service, fifo_seq).  It may be partially populated or empty; there
 *     is deliberately NO refill/promotion from the backing tree.  Front
 *     entries leave only by removal (dispatch, block, migrate, death)
 *     and re-enter only by insertion of a key that precedes every
 *     backing key.  This eliminates the v1 batch-refill latency spikes
 *     (up to 9 RB erases in one dequeue) and the promotion/demotion
 *     boundary thrashing that made large runqueues slower than RB.
 *   - Every remaining entity lives in an exact RB backing tree ordered
 *     by the same key, with cached extrema and a cached minimum key.
 *   - Insert: sorted circular-front insert when the key precedes the
 *     backing minimum (or the backing tree is empty and the front has
 *     slack); direct backing insert otherwise.  A full front evicts its
 *     maximum to the backing tree (known-leftmost fast path) only when
 *     the new key precedes that maximum.
 *   - Remove: O(1) head advance for the front minimum (circular head);
 *     arbitrary front removal shifts the smaller side; backing removal
 *     is located in O(1) via the entity tier tag (existing padding byte,
 *     entity size unchanged).
 *   - Global minimum selection compares front[0] against the backing
 *     minimum only through the prefix invariant: if the front is
 *     non-empty its head is the global minimum; otherwise the backing
 *     leftmost is.  Window successors walk front entries, then fall
 *     through to backing in-order traversal.  Ordering, tie-breaking
 *     and full 64-bit service precision are exactly the RB backend's
 *     (unlike Bucket's approximate within-bucket order).  No allocation,
 *     no unbounded stack, no floating point/SIMD.
 * PULSE_VANE_FRONT_CAP must be a power of two (circular indexing);
 * queues larger than the cap spill into the backing tree, so there is
 * no task-count limit.  At large N the front naturally drains and the
 * runqueue degenerates to the lean backing RB path; at desktop sizes
 * (N <= cap) the whole queue is front-resident.
 */
/**
 * Scheduling entity for PULSE.
 * Embedded directly inside struct thread when SCHED_POLICY_BACKEND=pulse.
 */
struct pulse_entity {
#ifdef PULSE_RQ_BACKEND_BUCKET
    union {
        struct rb_node rb_node;   /* Linkage into overflow_tree when bucket_slot < 0 */
        struct {
            struct pulse_entity *q_next;
            struct pulse_entity *q_prev;
        };
    };
#else
    struct rb_node rb_node;       /* Linkage into PULSE tasks_tree */
#endif
    uint64_t service;             /* Normalized service S_i (ns) */
#ifdef PULSE_ENTITY_COMPACT
    /* Single slot, three disjoint lifetimes (see switch comment above):
     * block_debt is written by note_block/place_new and read only by
     * wake while blocked; fifo_seq is assigned at enqueue and read only
     * while queued; exec_start_ns is read/written only while curr with
     * exec_start_valid set.  curr is never queued, queued is never curr,
     * and a blocked sleeper is neither. */
    union {
        uint64_t block_debt;      /* Nonnegative debt D_i = max(S_i - F_src, 0) */
        uint64_t fifo_seq;        /* Monotonic insertion sequence for FIFO tie-break */
        uint64_t exec_start_ns;   /* Timestamp of last runtime-accounting update */
        uint64_t common_slot;     /* Audit alias for the shared slot */
    };
#else
    uint64_t block_debt;          /* Nonnegative debt D_i = max(S_i - F_src, 0) */
    uint64_t fifo_seq;            /* Monotonic insertion sequence for FIFO tie-break */
#endif
#ifdef PULSE_ENTITY_SLICE32
    /* Slice magnitudes are clamped to <=20ms at every store site
     * (pulse_set_slice, pulse_entity_init via the u32 clamp in
     * pulse.c, note_block/update_curr base-slice restores, boost cap
     * 1ms), so u32 ns is exact for every value the scheduler can
     * assign; 80B -> 72B bitpacked entity. */
    uint32_t slice_ns;            /* Allocated physical quantum */
    uint32_t remaining_ns;        /* Remaining physical request across preemption */
#else
    uint64_t slice_ns;            /* Allocated physical quantum */
    uint64_t remaining_ns;        /* Remaining physical request across preemption */
#endif
#ifndef PULSE_ENTITY_COMPACT
    uint64_t exec_start_ns;       /* Timestamp of last runtime-accounting update */
#endif
    uint64_t prev_sum_exec_ns;    /* Total execution time in nanoseconds */
    uint32_t weight;              /* Effective weight in [1, 1000000] */
    uint32_t service_rem;         /* Carried fractional numerator < weight */
    uint16_t critical_depth;      /* Nested kernel priority-ceiling scopes */
    uint16_t burst_exec_us;       /* Saturating CPU time since last blocking sleep */
    uint16_t last_burst_us;       /* Recorded burst duration at last real block */
    int8_t   nice_value;          /* Nice value [-20, 19] */
#ifdef PULSE_RQ_BACKEND_BUCKET
    int8_t   bucket_slot;         /* [0..63] when in bucket, -1 in overflow/off_rq */
#endif
#ifndef PULSE_ENTITY_BITPACK
    bool     on_rq;               /* True if entity is currently in runqueue */
    bool     initialized;         /* Explicit first-placement state (never service==0) */
    bool     custom_slice;        /* True if explicit slice was requested */
    bool     exec_start_valid;    /* True if exec_start_ns holds active timestamp */
    bool     was_blocked;         /* True only after real block transition */
    bool     wake_token;          /* One-shot wake token for short-burst sleeper */
#else
    bool     on_rq:1;             /* (bitpacked; see PULSE_ENTITY_BITPACK) */
    bool     initialized:1;
    bool     custom_slice:1;
    bool     exec_start_valid:1;
    bool     was_blocked:1;
    bool     wake_token:1;
#endif
#ifdef PULSE_RQ_BACKEND_VANE
    /* Tier tag: 0 = backing tree, 1 = front.  Lets arbitrary
     * removal locate the tier in O(1). */
#ifndef PULSE_ENTITY_BITPACK
    uint8_t  vane_in_front;
#else
    uint8_t  vane_in_front:1;
#endif
#endif
};
#if defined(PULSE_ENTITY_SLICE32) && defined(PULSE_ENTITY_BITPACK)
_Static_assert(sizeof(struct pulse_entity) == 72,
               "slice32 bitpacked compact entity must be 72 B");
#elif defined(PULSE_ENTITY_SLICE32) && defined(PULSE_ENTITY_COMPACT)
_Static_assert(sizeof(struct pulse_entity) == 80,
               "slice32 compact entity must be 80 B");
#elif defined(PULSE_ENTITY_BITPACK)
_Static_assert(sizeof(struct pulse_entity) == 80,
               "bitpacked compact entity must be 80 B");
#elif defined(PULSE_ENTITY_COMPACT)
_Static_assert(sizeof(struct pulse_entity) == 88,
               "compact entity must be 88 B");
#elif defined(PULSE_RQ_BACKEND_VANE)
_Static_assert(sizeof(struct pulse_entity) == 104,
               "VANE tier byte must fit existing entity tail padding");
#endif

typedef struct pulse_entity pulse_entity_t;

#ifdef PULSE_RQ_BACKEND_VANE
#ifndef PULSE_VANE_FRONT_CAP
#define PULSE_VANE_FRONT_CAP 16U
#endif
/* VANE Tree adapter hooks: map the core onto pulse_entity.  The
 * entity's rb_node is its first member, so entity and node
 * pointers coincide. */
#define VANE_ENT_SVC(n) (((const struct pulse_entity *)(n))->service)
#define VANE_ENT_FIFO(n) (((const struct pulse_entity *)(n))->fifo_seq)
#define VANE_ENT_TAG(n) (((const struct pulse_entity *)(n))->vane_in_front)
#define VANE_ENT_SET_TAG(n, v) do { ((struct pulse_entity *)(n))->vane_in_front = (v); } while (0)
#define VANE_ENT_SET_SVC(n, v) do { ((struct pulse_entity *)(n))->service = (v); } while (0)
#ifndef VANE_FRONT_CAP
#define VANE_FRONT_CAP PULSE_VANE_FRONT_CAP
#endif
#ifdef PULSE_VANE_MAX_FRONT
#define VANE_MAX_FRONT PULSE_VANE_MAX_FRONT
#endif
#include "lib/vane_tree.h"
#endif

/* Exact (service, fifo_seq) key compare shared by all backends
 * (moved from pulse.c in the v5 modularization). */
static inline int pulse_cmp_entity(const struct pulse_entity *a,
                                   const struct pulse_entity *b) {
    if (a->service < b->service) return -1;
    if (a->service > b->service) return 1;
    if (a->fifo_seq < b->fifo_seq) return -1;
    if (a->fifo_seq > b->fifo_seq) return 1;
    return 0;
}

#ifdef PULSE_RQ_BACKEND_BUCKET
struct pulse_bucket_list {
    struct pulse_entity *head;
    struct pulse_entity *tail;
};
#endif

/**
 * Per-CPU PULSE Runqueue structure.
 */
struct pulse_rq {
#ifdef PULSE_RQ_BACKEND_BUCKET
    struct pulse_bucket_list buckets[PULSE_BUCKET_COUNT];
    uint64_t bucket_bmp;          /* Bitmask of non-empty buckets */
    uint64_t win_idx;             /* Base bucket index (service >> PULSE_BUCKET_SHIFT) */
    struct rb_root overflow_tree; /* Exact RB tree for entities >= win_idx + 64 */
    struct rb_node *overflow_leftmost;
#elif defined(PULSE_RQ_BACKEND_VANE)
    /* VANE Tree core (lib/vane_tree.h, intrusive front) + PULSE-owned
     * fields: tree 24B (min_node + back + back_rightmost) plus the
     * 48B pulse block (front occupancy/hint bytes in its tail) = 72B. */
    struct vane_tree vane;
    uint64_t floor;               /* Monotonically nondecreasing minimum S */
    struct pulse_entity *curr;    /* Currently running entity on this CPU */
    uint64_t next_fifo_seq;       /* Monotonic sequence generator */
    uint64_t curr_start_exec_ns;  /* Cumulative runtime at dispatch */
    int32_t  boost_budget_ns;     /* CPU-local signed credit (ns), init 0 */
    uint32_t nr_running;          /* Number of queued entities */
    uint32_t wake_tokens;         /* Queued wake-token count (Window gate) */
    uint8_t  budget_refill_rem;   /* Remainder [0..3] for exact 1:4 refill */
    bool     curr_boosted;        /* True for entire accelerated dispatch */
    uint8_t  vane_front_nr;       /* Core front occupancy [0..cap] */
    uint8_t  vane_hint;           /* Core plain-insert extremum streak */
#else
    struct rb_root tasks_tree;    /* RB tree ordered strictly by (service, fifo_seq) */
    struct rb_node *rb_leftmost;  /* Cached entity with minimum (service, fifo_seq) */
    struct rb_node *rb_rightmost; /* Cached entity with maximum (service, fifo_seq) */
#endif
#ifndef PULSE_RQ_BACKEND_VANE
#ifdef PULSE_RQ_SLIM48
    /* Slim48 layout (V7 fair RB'48): boost_budget_ns int32 (clamped at
     * every store, see pulse_update_curr), diagnostic rebase_count
     * dropped, yield_skip dropped.  Tail block is 48 B. */
    uint64_t floor;               /* Monotonically nondecreasing minimum S */
    uint64_t next_fifo_seq;       /* Monotonic sequence generator */
    struct pulse_entity *curr;    /* Currently running entity on this CPU */
    uint64_t curr_start_exec_ns;  /* Cumulative runtime at dispatch */
    uint32_t nr_running;          /* Number of queued entities */
    uint32_t wake_tokens;         /* Queued wake-token count (Window gate) */
    int32_t  boost_budget_ns;     /* CPU-local signed credit (ns), init 0 */
    uint8_t  budget_refill_rem;   /* Remainder [0..3] for exact 1:4 refill */
    bool     curr_boosted;        /* True for entire accelerated dispatch */
#elif defined(PULSE_RQ_SLIM)
    /* Slim layout (fair RB-opt'): yield_skip (always NULL since Phase 8A)
     * dropped, wake_tokens packed beside nr_running, diagnostic
     * rebase_count narrowed to u32.  96B -> 80B; see VANE branch above. */
    uint64_t floor;               /* Monotonically nondecreasing minimum S */
    uint64_t next_fifo_seq;       /* Monotonic sequence generator */
    struct pulse_entity *curr;    /* Currently running entity on this CPU */
    uint64_t curr_start_exec_ns;  /* Cumulative runtime at dispatch */
    int64_t  boost_budget_ns;     /* CPU-local signed credit (ns), init 0 */
    uint32_t nr_running;          /* Number of queued entities */
    uint32_t wake_tokens;         /* Queued wake-token count (Window gate) */
    uint32_t rebase_count;        /* Epoch rebase counter (diagnostic; u32 in slim) */
    uint8_t  budget_refill_rem;   /* Remainder [0..3] for exact 1:4 refill */
    bool     curr_boosted;        /* True for entire accelerated dispatch */
#else
    uint64_t floor;               /* Monotonically nondecreasing minimum S */
    uint64_t next_fifo_seq;       /* Monotonic sequence generator */
    uint32_t nr_running;          /* Number of queued entities */
    struct pulse_entity *curr;    /* Currently running entity on this CPU */
    struct pulse_entity *yield_skip; /* Deprecated Phase 8A: retained for rq layout
                                      * stability, always NULL. The yield bypass it
                                      * implemented broke weighted fairness under
                                      * frequent sched_yield(); yields now requeue
                                      * at true service position. */
    uint64_t curr_start_exec_ns;  /* Cumulative runtime at dispatch */
    uint64_t rebase_count;        /* Epoch rebase counter for diagnostics */
    int64_t  boost_budget_ns;     /* CPU-local signed credit (ns), init 0 */
    uint8_t  budget_refill_rem;   /* Remainder [0..3] for exact 1:4 refill */
    bool     curr_boosted;        /* True for entire accelerated dispatch */
    uint32_t wake_tokens;         /* Phase 8D: # queued entities with wake_token.
                                   * Lives in former tail padding (size unchanged):
                                   * lets Window selection exit immediately when no
                                   * acceleration candidate can exist. */
#endif
#endif
#ifdef PULSE_BISTABILITY_TRACE
    uint64_t tr_preempt_yes_svc;
    uint64_t tr_preempt_yes_win;
    uint64_t tr_preempt_no_mingran;
    uint64_t tr_preempt_no_other;
    uint64_t tr_pick_raw_min;
    uint64_t tr_pick_win_overtake;
    uint64_t tr_pick_nonmin_unboosted;
    uint64_t tr_bkt_multi_head;
    uint64_t tr_bkt_head_gt_tail;
    uint64_t tr_floor_quantized;
#endif
};

typedef struct pulse_rq pulse_rq_t;

#ifdef PULSE_RQ_BACKEND_VANE
/* Adapter contract: the core keeps front occupancy (and the
 * insert streak) in runqueue tail bytes (struct vane_tree is the
 * first member of pulse_rq, so core->adapter casts are exact).
 * Defined here (pulse_rq complete) so any TU including pulse.h
 * satisfies the core's accessor declarations. */
static inline uint32_t vane_nr_get(const struct vane_tree *t) {
    return ((const struct pulse_rq *)(const void *)t)->vane_front_nr;
}
static inline void vane_nr_set(struct vane_tree *t, uint32_t v) {
    ((struct pulse_rq *)(void *)t)->vane_front_nr = (uint8_t)v;
}
static inline uint32_t vane_hint_get(const struct vane_tree *t) {
    return ((const struct pulse_rq *)(const void *)t)->vane_hint;
}
static inline void vane_hint_set(struct vane_tree *t, uint32_t v) {
    ((struct pulse_rq *)(void *)t)->vane_hint = (uint8_t)v;
}
#endif
#ifdef PULSE_RQ_BACKEND_VANE
#if PULSE_VANE_FRONT_CAP == 16U
_Static_assert(sizeof(struct pulse_rq) == 72, "VANE runqueue must be 72 B");
#endif
#endif
#if !defined(PULSE_RQ_BACKEND_VANE) && !defined(PULSE_RQ_BACKEND_BUCKET)
#ifdef PULSE_RQ_SLIM48
_Static_assert(sizeof(struct pulse_rq) == 72, "slim48 RB' runqueue must be 72 B");
#elif defined(PULSE_RQ_SLIM)
_Static_assert(sizeof(struct pulse_rq) == 80, "slim RB-opt runqueue must be 80 B");
#else
_Static_assert(sizeof(struct pulse_rq) == 96, "RB-opt runqueue must stay 96 B");
#endif
#endif

struct pulse_iter {
#ifdef PULSE_RQ_BACKEND_BUCKET
    const struct pulse_rq *rq;
    struct pulse_entity *curr;
    struct rb_node *ov_node;
    uint32_t rel;
    bool in_overflow;
#elif defined(PULSE_RQ_BACKEND_VANE)
    struct vane_iter vane_it;       /* Generic core cursor (lib/vane_tree.h) */
#else
    struct rb_node *node;
#endif
};

/* Pure 64-bit exact normalized service increment with remainder carry. */
static inline uint64_t pulse_calc_delta_service(uint64_t delta_exec_ns,
                                                uint32_t weight,
                                                uint32_t *rem) {
    if (__builtin_expect(weight == EEVDF_NICE_0_WEIGHT, 1))
        return delta_exec_ns;
    if (weight < PULSE_MIN_WEIGHT)
        weight = PULSE_MIN_WEIGHT;
    else if (weight > PULSE_MAX_WEIGHT)
        weight = PULSE_MAX_WEIGHT;

    uint32_t r_in = rem ? *rem : 0U;
    if (__builtin_expect(delta_exec_ns <= (UINT64_MAX - PULSE_MAX_WEIGHT) / 1024ULL, 1)) {
        uint64_t num = delta_exec_ns * 1024ULL + (uint64_t)r_in;
        uint64_t ds = num / weight;
        if (rem)
            *rem = (uint32_t)(num % weight);
        return ds;
    }
    uint64_t q = delta_exec_ns / weight;
    uint64_t r = delta_exec_ns % weight;
    uint64_t extra = r * 1024ULL + (uint64_t)r_in;
    if (rem)
        *rem = (uint32_t)(extra % weight);
    return q * 1024ULL + (extra / weight);
}

static inline uint64_t pulse_curr_runtime(const struct pulse_rq *rq,
                                          const struct pulse_entity *se,
                                          uint64_t now_ns) {
    if (!rq || rq->curr != se)
        return 0;
    uint64_t used = se->prev_sum_exec_ns >= rq->curr_start_exec_ns
                        ? se->prev_sum_exec_ns - rq->curr_start_exec_ns : 0;
    if (se->exec_start_valid && now_ns > se->exec_start_ns)
        used += now_ns - se->exec_start_ns;
    return used;
}

void pulse_rq_init(struct pulse_rq *rq);
void pulse_entity_init(struct pulse_entity *se, int nice, uint64_t slice_ns);
void pulse_set_nice(struct pulse_entity *se, int nice);
void pulse_set_weight(struct pulse_entity *se, uint32_t new_weight);
void pulse_set_slice(struct pulse_entity *se, uint64_t slice_ns);
void pulse_place_new(struct pulse_rq *rq, struct pulse_entity *se);
void pulse_wake(struct pulse_rq *dst_rq, struct pulse_entity *se);
void pulse_enqueue_entity(struct pulse_rq *rq, struct pulse_entity *se);
void pulse_dequeue_entity(struct pulse_rq *rq, struct pulse_entity *se);
void pulse_update_curr(struct pulse_rq *rq, uint64_t now_ns);
void pulse_note_block(struct pulse_rq *rq, struct pulse_entity *se);
void pulse_put_prev_entity(struct pulse_rq *rq, struct pulse_entity *se);
void pulse_prepare_requeue(struct pulse_rq *rq, struct pulse_entity *se, bool voluntary_yield);
struct pulse_entity *pulse_peek_next_entity(struct pulse_rq *rq);
struct pulse_entity *pulse_pick_next_entity(struct pulse_rq *rq);
void pulse_set_next_entity(struct pulse_rq *rq, struct pulse_entity *se, uint64_t now_ns);
uint64_t pulse_remaining_quantum_ns(const struct pulse_rq *rq, const struct pulse_entity *se,
                                    uint64_t now_ns);
bool pulse_check_preempt(struct pulse_rq *rq, struct pulse_entity *curr,
                         struct pulse_entity *woken, uint64_t now_ns);
void pulse_migrate_queued(struct pulse_rq *src_rq, struct pulse_rq *dst_rq,
                          struct pulse_entity *se);
void pulse_critical_change(struct pulse_rq *rq, struct pulse_entity *se,
                           bool enter, uint32_t eff_weight);
bool pulse_validate_rq(const struct pulse_rq *rq);
struct pulse_entity *pulse_iter_begin(const struct pulse_rq *rq, struct pulse_iter *it);
struct pulse_entity *pulse_iter_next(struct pulse_iter *it);

#endif /* SCHED_PULSE_H */
