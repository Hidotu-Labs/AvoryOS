#ifndef PULSE_MODEL_H
#define PULSE_MODEL_H

#include "lib/rbtree.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PULSE_NICE_0_WEIGHT       1024U
#define PULSE_MIN_WEIGHT          1U
#define PULSE_MAX_WEIGHT          1000000U
#define PULSE_BASE_SLICE_NS       3000000ULL
#define PULSE_MIN_SLICE_NS        500000ULL
#define PULSE_MAX_SLICE_NS        20000000ULL
#define PULSE_DEFAULT_REBASE_THRESH (UINT64_MAX - (1ULL << 50))

static const uint32_t pulse_prio_to_weight[40] = {
 /* -20 */     88761,     71755,     56483,     46273,     36291,
 /* -15 */     29154,     23254,     18705,     14949,     11916,
 /* -10 */      9548,      7620,      6100,      4904,      3906,
 /*  -5 */      3121,      2501,      1991,      1586,      1277,
 /*   0 */      1024,       820,       655,       526,       423,
 /*   5 */       335,       272,       215,       172,       137,
 /*  10 */       110,        87,        70,        56,        45,
 /*  15 */        36,        29,        23,        18,        15,
};

static inline uint32_t pulse_nice_to_weight(int nice) {
    if (nice < -20) nice = -20;
    if (nice > 19)  nice = 19;
    return pulse_prio_to_weight[nice + 20];
}

static inline uint64_t pulse_calc_slice_for_nice(int nice) {
    if (nice <= -10)
        return 1000000ULL;
    if (nice < 0)
        return 1000000ULL + (uint64_t)(nice + 10) * 200000ULL;
    if (nice == 0)
        return PULSE_BASE_SLICE_NS;
    if (nice >= 10)
        return 6000000ULL;
    return PULSE_BASE_SLICE_NS + (uint64_t)nice * 300000ULL;
}

/* Fixed-point reciprocal (shift = 32) safe across full [1, 1000000] weight range.
 * Returns ceil(1024 * 2^32 / weight) as uint64_t so weight=1 never truncates to 0. */
static inline uint64_t pulse_calc_wmult64(uint32_t weight) {
    if (weight < PULSE_MIN_WEIGHT)
        weight = PULSE_MIN_WEIGHT;
    return ((1024ULL << 32) + weight - 1ULL) / weight;
}

static inline uint64_t pulse_calc_delta_recip(uint64_t delta_exec_ns, uint32_t weight, uint64_t wmult64) {
    if (weight == PULSE_NICE_0_WEIGHT)
        return delta_exec_ns;
    __uint128_t prod = (__uint128_t)delta_exec_ns * (__uint128_t)wmult64;
    return (uint64_t)(prod >> 32);
}

/* Exact rational service accounting with fractional remainder carry:
 * num = delta_exec_ns * 1024 + *rem
 * delta_S = num / weight
 * *rem = num % weight
 * Never drops tiny increments for any weight in [1, 1000000]. */
static inline uint64_t pulse_calc_delta_exact(uint64_t delta_exec_ns, uint32_t weight, uint32_t *rem) {
    if (weight == PULSE_NICE_0_WEIGHT)
        return delta_exec_ns;
    if (weight < PULSE_MIN_WEIGHT)
        weight = PULSE_MIN_WEIGHT;
    __uint128_t num = (__uint128_t)delta_exec_ns * 1024ULL + (uint64_t)(*rem);
    uint64_t delta_s = (uint64_t)(num / weight);
    *rem = (uint32_t)(num % weight);
    return delta_s;
}

enum pulse_sim_state {
    SIM_READY = 0,
    SIM_RUNNING = 1,
    SIM_BLOCKED = 2,
    SIM_DEAD = 3
};

struct pulse_sim_entity {
    struct rb_node rb_node;
    int id;
    uint64_t service;          /* S_i (normalized ns) */
    uint32_t service_rem;      /* Carried fractional numerator < weight */
    uint64_t block_debt;       /* D_i = max(S_i - F_src, 0) saved at block */
    uint64_t fifo_seq;         /* Monotonic insertion sequence for FIFO tie-break */
    uint64_t real_runtime_ns;  /* Total physical runtime */
    uint64_t exec_start_ns;    /* Last accounting timestamp */
    bool     exec_start_valid;
    uint64_t slice_ns;         /* Physical slice request */
    uint64_t remaining_ns;     /* Remaining physical request across preemption */
    uint32_t weight;
    int8_t   nice;
    uint16_t critical_depth;
    bool     initialized;      /* Explicit first-placement flag (never service==0) */
    bool     on_rq;
    bool     throttled;
    bool     is_idle;
    enum pulse_sim_state state;
    int      cpu_id;
};

struct pulse_sim_rq {
    struct rb_root tasks_tree;
    struct rb_node *rb_leftmost;
    uint64_t floor;            /* Monotonically nondecreasing minimum S */
    uint64_t next_fifo_seq;
    uint32_t nr_running;
    uint64_t rebase_count;
    uint64_t rebase_threshold;
    struct pulse_sim_entity *curr;
    struct pulse_sim_entity *yield_skip;
};

static inline void pulse_rq_init(struct pulse_sim_rq *rq) {
    rq->tasks_tree = RB_ROOT;
    rq->rb_leftmost = NULL;
    rq->floor = 0;
    rq->next_fifo_seq = 1;
    rq->nr_running = 0;
    rq->rebase_count = 0;
    rq->rebase_threshold = PULSE_DEFAULT_REBASE_THRESH;
    rq->curr = NULL;
    rq->yield_skip = NULL;
}

static inline void pulse_entity_init(struct pulse_sim_entity *se, int id, int nice, uint64_t slice_ns) {
    se->rb_node.__rb_parent_color = 0;
    se->rb_node.rb_left = NULL;
    se->rb_node.rb_right = NULL;
    se->id = id;
    se->service = 0;
    se->service_rem = 0;
    se->block_debt = 0;
    se->fifo_seq = 0;
    se->real_runtime_ns = 0;
    se->exec_start_ns = 0;
    se->exec_start_valid = false;
    se->nice = (int8_t)nice;
    se->weight = pulse_nice_to_weight(nice);
    se->slice_ns = slice_ns ? slice_ns : pulse_calc_slice_for_nice(nice);
    se->remaining_ns = se->slice_ns;
    se->critical_depth = 0;
    se->initialized = false;
    se->on_rq = false;
    se->throttled = false;
    se->is_idle = false;
    se->state = SIM_READY;
    se->cpu_id = 0;
}

static inline int pulse_cmp_entity(const struct pulse_sim_entity *a,
                                   const struct pulse_sim_entity *b) {
    if (a->service < b->service) return -1;
    if (a->service > b->service) return 1;
    if (a->fifo_seq < b->fifo_seq) return -1;
    if (a->fifo_seq > b->fifo_seq) return 1;
    return 0;
}

static inline void pulse_update_floor(struct pulse_sim_rq *rq) {
    bool found = false;
    uint64_t min_s = 0;

    if (rq->curr && !rq->curr->is_idle && !rq->curr->throttled &&
        rq->curr->state == SIM_RUNNING) {
        min_s = rq->curr->service;
        found = true;
    }

    for (struct rb_node *n = rq->rb_leftmost; n; n = rb_next(n)) {
        struct pulse_sim_entity *se = rb_entry(n, struct pulse_sim_entity, rb_node);
        if (!se->throttled && !se->is_idle) {
            if (!found || se->service < min_s) {
                min_s = se->service;
                found = true;
            }
            break; /* Tree is sorted by service; first non-throttled is minimum */
        }
    }

    if (found && min_s > rq->floor) {
        rq->floor = min_s;
    }
}

static inline void pulse_insert_tree(struct pulse_sim_rq *rq, struct pulse_sim_entity *se) {
    struct rb_node **link = &rq->tasks_tree.rb_node;
    struct rb_node *parent = NULL;
    bool leftmost = true;

    while (*link) {
        parent = *link;
        struct pulse_sim_entity *curr = rb_entry(parent, struct pulse_sim_entity, rb_node);
        if (pulse_cmp_entity(se, curr) < 0) {
            link = &parent->rb_left;
        } else {
            link = &parent->rb_right;
            leftmost = false;
        }
    }

    rb_link_node(&se->rb_node, parent, link);
    rb_insert_color(&se->rb_node, &rq->tasks_tree);
    if (leftmost)
        rq->rb_leftmost = &se->rb_node;
}

static inline void pulse_maybe_rebase(struct pulse_sim_rq *rq) {
    if (rq->floor < rq->rebase_threshold || rq->floor == 0)
        return;

    uint64_t delta = rq->floor;
    if (rq->curr && !rq->curr->is_idle) {
        rq->curr->service = (rq->curr->service > delta) ? (rq->curr->service - delta) : 0;
    }

    bool any_clamped = false;
    for (struct rb_node *n = rq->rb_leftmost; n; n = rb_next(n)) {
        struct pulse_sim_entity *se = rb_entry(n, struct pulse_sim_entity, rb_node);
        if (se->service < delta) {
            se->service = 0;
            any_clamped = true;
        } else {
            se->service -= delta;
        }
    }

    /* If any throttled entity clamped to 0, re-sort tree by (service, fifo_seq) */
    if (any_clamped && rq->nr_running > 1) {
        struct pulse_sim_entity *buf[256];
        uint32_t cnt = 0;
        for (struct rb_node *n = rq->rb_leftmost; n && cnt < 256; n = rb_next(n)) {
            buf[cnt++] = rb_entry(n, struct pulse_sim_entity, rb_node);
        }
        rq->tasks_tree = RB_ROOT;
        rq->rb_leftmost = NULL;
        for (uint32_t i = 0; i < cnt; i++) {
            buf[i]->rb_node.__rb_parent_color = 0;
            buf[i]->rb_node.rb_left = NULL;
            buf[i]->rb_node.rb_right = NULL;
            pulse_insert_tree(rq, buf[i]);
        }
    }

    rq->floor = 0;
    rq->rebase_count++;
}

static inline void pulse_place_new(struct pulse_sim_rq *rq, struct pulse_sim_entity *se) {
    se->service = rq->floor;
    se->service_rem = 0;
    se->block_debt = 0;
    se->remaining_ns = se->slice_ns;
    se->initialized = true;
}

static inline void pulse_enqueue(struct pulse_sim_rq *rq, struct pulse_sim_entity *se) {
    if (se->on_rq)
        return;
    if (!se->initialized)
        pulse_place_new(rq, se);
    if (se->service < rq->floor && !se->throttled)
        se->service = rq->floor;

    se->fifo_seq = rq->next_fifo_seq++;
    se->rb_node.__rb_parent_color = 0;
    se->rb_node.rb_left = NULL;
    se->rb_node.rb_right = NULL;
    pulse_insert_tree(rq, se);
    rq->nr_running++;
    se->on_rq = true;
    pulse_update_floor(rq);
}

static inline void pulse_dequeue(struct pulse_sim_rq *rq, struct pulse_sim_entity *se) {
    if (!se->on_rq)
        return;
    if (rq->rb_leftmost == &se->rb_node)
        rq->rb_leftmost = rb_next(&se->rb_node);
    rb_erase(&se->rb_node, &rq->tasks_tree);
    se->rb_node.__rb_parent_color = 0;
    se->rb_node.rb_left = NULL;
    se->rb_node.rb_right = NULL;
    rq->nr_running--;
    se->on_rq = false;
}

static inline void pulse_account_curr(struct pulse_sim_rq *rq, uint64_t now_ns) {
    struct pulse_sim_entity *curr = rq->curr;
    if (!curr || curr->is_idle)
        return;
    if (!curr->exec_start_valid) {
        curr->exec_start_ns = now_ns;
        curr->exec_start_valid = true;
        return;
    }
    if (now_ns <= curr->exec_start_ns)
        return;

    uint64_t delta_ns = now_ns - curr->exec_start_ns;
    curr->exec_start_ns = now_ns;
    curr->real_runtime_ns += delta_ns;
    if (curr->remaining_ns > delta_ns)
        curr->remaining_ns -= delta_ns;
    else
        curr->remaining_ns = 0;

    uint64_t delta_s = pulse_calc_delta_exact(delta_ns, curr->weight, &curr->service_rem);
    curr->service += delta_s;

    pulse_update_floor(rq);
    pulse_maybe_rebase(rq);
}

static inline void pulse_block(struct pulse_sim_rq *rq, struct pulse_sim_entity *se, uint64_t now_ns) {
    if (rq->curr == se) {
        pulse_account_curr(rq, now_ns);
        rq->curr = NULL;
    }
    if (se->on_rq) {
        pulse_dequeue(rq, se);
    }
    se->block_debt = (se->service > rq->floor) ? (se->service - rq->floor) : 0;
    se->exec_start_ns = 0;
    se->exec_start_valid = false;
    se->state = SIM_BLOCKED;
    pulse_update_floor(rq);
    pulse_maybe_rebase(rq);
}

static inline void pulse_wake(struct pulse_sim_rq *dst_rq, struct pulse_sim_entity *se) {
    if (se->state != SIM_BLOCKED)
        return;
    se->state = SIM_READY;
    se->service = dst_rq->floor + se->block_debt;
    se->remaining_ns = se->slice_ns;
    pulse_enqueue(dst_rq, se);
}

static inline void pulse_prepare_requeue(struct pulse_sim_rq *rq, struct pulse_sim_entity *prev,
                                         bool voluntary_yield) {
    if (rq->curr == prev)
        rq->curr = NULL;
    prev->exec_start_ns = 0;
    prev->exec_start_valid = false;
    if (voluntary_yield) {
        /* Phase 8A: yield surrenders quantum, grants no bypass (see pulse.c). */
        prev->remaining_ns = prev->slice_ns;
    } else if (prev->remaining_ns == 0) {
        prev->remaining_ns = prev->slice_ns;
    }
    prev->state = SIM_READY;
    pulse_enqueue(rq, prev);
}

static inline struct pulse_sim_entity *pulse_pick_next(struct pulse_sim_rq *rq) {
    /* Phase 8A: pure min-service selection, no yield bypass. */
    for (struct rb_node *n = rq->rb_leftmost; n; n = rb_next(n)) {
        struct pulse_sim_entity *se = rb_entry(n, struct pulse_sim_entity, rb_node);
        if (se->throttled || se->is_idle || se->state == SIM_DEAD)
            continue;
        return se;
    }
    return NULL;
}

static inline void pulse_dispatch(struct pulse_sim_rq *rq, struct pulse_sim_entity *next,
                                  uint64_t now_ns) {
    if (next->on_rq)
        pulse_dequeue(rq, next);
    rq->curr = next;
    next->state = SIM_RUNNING;
    next->exec_start_ns = now_ns;
    next->exec_start_valid = true;
    if (next->remaining_ns == 0)
        next->remaining_ns = next->slice_ns;
    pulse_update_floor(rq);
}

static inline void pulse_reweight(struct pulse_sim_rq *rq, struct pulse_sim_entity *se,
                                  uint32_t new_weight, uint64_t now_ns) {
    if (new_weight < PULSE_MIN_WEIGHT) new_weight = PULSE_MIN_WEIGHT;
    if (new_weight > PULSE_MAX_WEIGHT) new_weight = PULSE_MAX_WEIGHT;
    if (rq->curr == se)
        pulse_account_curr(rq, now_ns);

    bool was_on_rq = se->on_rq;
    if (was_on_rq)
        pulse_dequeue(rq, se);

    se->weight = new_weight;
    se->service_rem = 0;

    if (was_on_rq)
        pulse_enqueue(rq, se);
    else
        pulse_update_floor(rq);
}

static inline void pulse_migrate_queued(struct pulse_sim_rq *src_rq,
                                        struct pulse_sim_rq *dst_rq,
                                        struct pulse_sim_entity *se) {
    uint64_t debt = (se->service > src_rq->floor) ? (se->service - src_rq->floor) : 0;
    pulse_dequeue(src_rq, se);
    pulse_update_floor(src_rq);
    se->service = dst_rq->floor + debt;
    pulse_enqueue(dst_rq, se);
}

static inline void pulse_migrate_sleeping(struct pulse_sim_rq *dst_rq,
                                          struct pulse_sim_entity *se) {
    /* Sleeping migration uses saved block_debt, NOT stale absolute source S */
    se->service = dst_rq->floor + se->block_debt;
    se->state = SIM_READY;
    se->remaining_ns = se->slice_ns;
    pulse_enqueue(dst_rq, se);
}

static inline void pulse_unthrottle(struct pulse_sim_rq *rq, struct pulse_sim_entity *se) {
    se->throttled = false;
    if (se->on_rq) {
        pulse_dequeue(rq, se);
        pulse_enqueue(rq, se);
    } else {
        pulse_update_floor(rq);
    }
}

static inline bool pulse_validate_rq(const struct pulse_sim_rq *rq) {
    if (!rb_validate_tree(&rq->tasks_tree))
        return false;
    if (rq->curr && rq->curr->on_rq)
        return false;
    if (rq->tasks_tree.rb_node == NULL)
        return (rq->nr_running == 0 && rq->rb_leftmost == NULL);

    struct rb_node *n = rb_first(&rq->tasks_tree);
    if (n != rq->rb_leftmost)
        return false;

    uint32_t count = 0;
    struct pulse_sim_entity *prev = NULL;
    while (n) {
        struct pulse_sim_entity *se = rb_entry(n, struct pulse_sim_entity, rb_node);
        if (!se->on_rq)
            return false;
        if (!se->throttled && !se->is_idle && se->service < rq->floor)
            return false;
        if (prev && pulse_cmp_entity(prev, se) >= 0)
            return false;
        prev = se;
        count++;
        n = rb_next(n);
    }
    if (rq->curr && !rq->curr->is_idle && !rq->curr->throttled &&
        rq->curr->state == SIM_RUNNING && rq->curr->service < rq->floor)
        return false;

    return count == rq->nr_running;
}

/* ============================================================================
 * Slow Exact Sorted Reference Model (for lockstep fuzz verification)
 * ============================================================================ */
#define REF_MAX_TASKS 256

struct ref_entity {
    int id;
    uint64_t service;
    uint32_t service_rem;
    uint64_t block_debt;
    uint64_t fifo_seq;
    uint64_t slice_ns;
    uint64_t remaining_ns;
    uint64_t exec_start_ns;
    bool exec_start_valid;
    uint32_t weight;
    bool initialized;
    bool on_rq;
    bool throttled;
    enum pulse_sim_state state;
};

struct ref_rq {
    struct ref_entity *q[REF_MAX_TASKS];
    uint32_t nr_running;
    uint64_t floor;
    uint64_t next_fifo_seq;
    uint64_t rebase_threshold;
    struct ref_entity *curr;
    struct ref_entity *yield_skip;
};

static inline void ref_rq_init(struct ref_rq *rq) {
    rq->nr_running = 0;
    rq->floor = 0;
    rq->next_fifo_seq = 1;
    rq->rebase_threshold = PULSE_DEFAULT_REBASE_THRESH;
    rq->curr = NULL;
    rq->yield_skip = NULL;
}

static inline void ref_entity_init(struct ref_entity *se, int id, int nice, uint64_t slice_ns) {
    se->id = id;
    se->service = 0;
    se->service_rem = 0;
    se->block_debt = 0;
    se->fifo_seq = 0;
    se->weight = pulse_nice_to_weight(nice);
    se->slice_ns = slice_ns ? slice_ns : pulse_calc_slice_for_nice(nice);
    se->remaining_ns = se->slice_ns;
    se->exec_start_ns = 0;
    se->exec_start_valid = false;
    se->initialized = false;
    se->on_rq = false;
    se->throttled = false;
    se->state = SIM_READY;
}

static inline void ref_update_floor(struct ref_rq *rq) {
    bool found = false;
    uint64_t min_s = 0;
    if (rq->curr && !rq->curr->throttled && rq->curr->state == SIM_RUNNING) {
        min_s = rq->curr->service;
        found = true;
    }
    for (uint32_t i = 0; i < rq->nr_running; i++) {
        if (!rq->q[i]->throttled) {
            if (!found || rq->q[i]->service < min_s) {
                min_s = rq->q[i]->service;
                found = true;
            }
        }
    }
    if (found && min_s > rq->floor)
        rq->floor = min_s;
}

static inline void ref_maybe_rebase(struct ref_rq *rq) {
    if (rq->floor < rq->rebase_threshold || rq->floor == 0)
        return;
    uint64_t delta = rq->floor;
    if (rq->curr)
        rq->curr->service = (rq->curr->service > delta) ? (rq->curr->service - delta) : 0;
    for (uint32_t i = 0; i < rq->nr_running; i++)
        rq->q[i]->service = (rq->q[i]->service > delta) ? (rq->q[i]->service - delta) : 0;
    rq->floor = 0;
}

static inline void ref_enqueue(struct ref_rq *rq, struct ref_entity *se) {
    if (se->on_rq) return;
    if (!se->initialized) {
        se->service = rq->floor;
        se->service_rem = 0;
        se->block_debt = 0;
        se->remaining_ns = se->slice_ns;
        se->initialized = true;
    }
    if (se->service < rq->floor && !se->throttled)
        se->service = rq->floor;
    se->fifo_seq = rq->next_fifo_seq++;
    rq->q[rq->nr_running++] = se;
    se->on_rq = true;
    ref_update_floor(rq);
}

static inline void ref_dequeue(struct ref_rq *rq, struct ref_entity *se) {
    if (!se->on_rq) return;
    for (uint32_t i = 0; i < rq->nr_running; i++) {
        if (rq->q[i] == se) {
            rq->q[i] = rq->q[--rq->nr_running];
            se->on_rq = false;
            return;
        }
    }
}

static inline void ref_account_curr(struct ref_rq *rq, uint64_t now_ns) {
    struct ref_entity *curr = rq->curr;
    if (!curr) return;
    if (!curr->exec_start_valid) {
        curr->exec_start_ns = now_ns;
        curr->exec_start_valid = true;
        return;
    }
    if (now_ns <= curr->exec_start_ns) return;
    uint64_t delta_ns = now_ns - curr->exec_start_ns;
    curr->exec_start_ns = now_ns;
    if (curr->remaining_ns > delta_ns) curr->remaining_ns -= delta_ns;
    else curr->remaining_ns = 0;
    curr->service += pulse_calc_delta_exact(delta_ns, curr->weight, &curr->service_rem);
    ref_update_floor(rq);
    ref_maybe_rebase(rq);
}

static inline struct ref_entity *ref_pick_next(struct ref_rq *rq) {
    /* Phase 8A: pure min-service selection, no yield bypass. */
    struct ref_entity *best1 = NULL;
    for (uint32_t i = 0; i < rq->nr_running; i++) {
        struct ref_entity *e = rq->q[i];
        if (e->throttled || e->state == SIM_DEAD) continue;
        if (!best1 || e->service < best1->service ||
            (e->service == best1->service && e->fifo_seq < best1->fifo_seq)) {
            best1 = e;
        }
    }
    return best1;
}

#endif /* PULSE_MODEL_H */
