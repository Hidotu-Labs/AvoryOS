#ifndef SCHED_EEVDF_H
#define SCHED_EEVDF_H

#include "lib/rbtree.h"
#include <ascension/sched/eevdf_math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * Scheduling entity for EEVDF.
 * Embedded directly inside struct thread.
 */
struct sched_entity {
    struct rb_node rb_node;       /* Linkage into EEVDF tasks_tree */
    uint64_t vruntime;            /* Virtual runtime (progress) */
    uint64_t deadline;            /* Virtual deadline (eligibility + slice) */
    uint64_t min_deadline;        /* Augmented subtree minimum deadline */
    uint64_t slice_ns;            /* Allocated physical quantum */
    uint32_t weight;              /* Nice weight from prio_to_weight */
    uint32_t wmult;               /* Inverse multiplier from prio_to_wmult */
    int64_t  lag;                 /* Virtual lag: V_rq - vruntime */
    uint64_t exec_start_ns;       /* Timestamp of last runtime-accounting update */
    uint64_t prev_sum_exec_ns;    /* Total execution time in nanoseconds */
    int8_t   nice_value;          /* Nice value [-20, 19] */
    bool     on_rq;               /* True if entity is currently in runqueue tree */
    bool     custom_slice;        /* True if userland/thread requested custom slice */
    uint16_t critical_depth;     /* Nested kernel priority-ceiling scopes. */
    uint16_t burst_exec_us;      /* Saturating CPU time since the last blocking sleep; uses existing padding */
};

typedef struct sched_entity sched_entity_t;

/**
 * Per-CPU EEVDF Runqueue structure.
 */
struct eevdf_rq {
    struct rb_root tasks_tree;    /* Red-black tree of runnable entities */
    struct rb_node *rb_leftmost;  /* Cached entity with minimum vruntime */
    uint64_t vtime;               /* System virtual time (monotonic) */
    uint64_t total_weight;        /* Total weight of runnable entities W */
    uint32_t nr_running;          /* Number of runnable entities */
    uint64_t min_vruntime;        /* Minimum vruntime across all runnable entities */
    struct sched_entity *curr;    /* Currently running entity on this CPU */
    uint64_t curr_start_exec_ns;  /* Cumulative runtime at dispatch; accounting must not reset it */
};

typedef struct eevdf_rq eevdf_rq_t;

/* Runtime in this uninterrupted dispatch, including the not-yet-accounted
 * tail. exec_start_ns alone measures time since the last accounting update,
 * so using it for a preemption floor makes every timer tick look like a new
 * dispatch. Keep this separate from virtual deadline/request accounting. */
static inline uint64_t eevdf_curr_runtime(const struct eevdf_rq *rq,
                                         const struct sched_entity *se,
                                         uint64_t now_ns) {
    if (!rq || rq->curr != se)
        return 0;
    uint64_t used = se->prev_sum_exec_ns >= rq->curr_start_exec_ns
                        ? se->prev_sum_exec_ns - rq->curr_start_exec_ns : 0;
    if (se->exec_start_ns && now_ns > se->exec_start_ns)
        used += now_ns - se->exec_start_ns;
    return used;
}

/* Runqueue and Entity Management API */
void eevdf_rq_init(struct eevdf_rq *rq);
void eevdf_entity_init(struct sched_entity *se, int nice, uint64_t slice_ns);
void eevdf_set_nice(struct sched_entity *se, int nice);
void eevdf_set_slice(struct sched_entity *se, uint64_t slice_ns);
void eevdf_note_sleep(struct sched_entity *se);
void eevdf_note_block(struct eevdf_rq *rq, struct sched_entity *se);

/* Enqueue / Dequeue */
void eevdf_place_entity(struct eevdf_rq *rq, struct sched_entity *se, bool initial_spawn);
void eevdf_enqueue_entity(struct eevdf_rq *rq, struct sched_entity *se);
void eevdf_dequeue_entity(struct eevdf_rq *rq, struct sched_entity *se);

/* Execution accounting & context switching */
void eevdf_update_curr(struct eevdf_rq *rq, uint64_t now_ns);
struct sched_entity *eevdf_peek_eligible_entity(struct eevdf_rq *rq);
struct sched_entity *eevdf_pick_next_entity(struct eevdf_rq *rq);
void eevdf_set_next_entity(struct eevdf_rq *rq, struct sched_entity *se);
void eevdf_put_prev_entity(struct eevdf_rq *rq, struct sched_entity *se);

/* Task migration across SMP cores */
void eevdf_migrate_entity(struct eevdf_rq *src_rq, struct eevdf_rq *dst_rq, struct sched_entity *se);

/* Preemption checks */
bool eevdf_check_preempt(struct eevdf_rq *rq, struct sched_entity *curr,
                         struct sched_entity *woken);

/* Invariant & consistency validation */
bool eevdf_validate_rq(const struct eevdf_rq *rq);

#endif /* SCHED_EEVDF_H */
