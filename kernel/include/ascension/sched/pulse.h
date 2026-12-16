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

#ifdef PULSE_RQ_BACKEND_BUCKET
#define PULSE_BUCKET_COUNT        64U
#define PULSE_BUCKET_SHIFT        18U
#define PULSE_BUCKET_MASK         (PULSE_BUCKET_COUNT - 1U)
#define PULSE_BUCKET_WIDTH_NS     (1ULL << PULSE_BUCKET_SHIFT)
#define PULSE_PROMOTE_BATCH       8U
#endif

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
    uint64_t block_debt;          /* Nonnegative debt D_i = max(S_i - F_src, 0) */
    uint64_t fifo_seq;            /* Monotonic insertion sequence for FIFO tie-break */
    uint64_t slice_ns;            /* Allocated physical quantum */
    uint64_t remaining_ns;        /* Remaining physical request across preemption */
    uint64_t exec_start_ns;       /* Timestamp of last runtime-accounting update */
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
    bool     on_rq;               /* True if entity is currently in runqueue */
    bool     initialized;         /* Explicit first-placement state (never service==0) */
    bool     custom_slice;        /* True if explicit slice was requested */
    bool     exec_start_valid;    /* True if exec_start_ns holds active timestamp */
    bool     was_blocked;         /* True only after real block transition */
    bool     wake_token;          /* One-shot wake token for short-burst sleeper */
};

typedef struct pulse_entity pulse_entity_t;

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
#else
    struct rb_root tasks_tree;    /* RB tree ordered strictly by (service, fifo_seq) */
    struct rb_node *rb_leftmost;  /* Cached entity with minimum (service, fifo_seq) */
#endif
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

struct pulse_iter {
#ifdef PULSE_RQ_BACKEND_BUCKET
    const struct pulse_rq *rq;
    struct pulse_entity *curr;
    struct rb_node *ov_node;
    uint32_t rel;
    bool in_overflow;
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
