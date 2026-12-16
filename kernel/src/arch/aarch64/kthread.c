#include "early.h"

#include "hal/hal.h"
#include "lib/string.h"
#include <ascension/mm/pmm.h>
#include <ascension/sched/sched.h>

#define KTHREAD_LIMIT 8
#define STACK_PAGES 8

struct arm_kthread {
    struct thread thread;
    void (*entry)(void *);
    void *argument;
    void *stack_phys;
    struct frame *frame;
    bool exited, retired, stealable;
    struct cpu_info *owner;
    struct arm_kthread *next_retired;
};

static struct arm_kthread threads[KTHREAD_LIMIT];
static struct {
    struct frame *idle_frame;
    struct arm_kthread *retiring;
    bool initialized;
} sched_cpu[MAX_CPUS];
static spinlock_t scheduler_lock = SPINLOCK_INIT;

static _Noreturn void thread_main(struct arm_kthread *task) {
    task->entry(task->argument);
    __atomic_store_n(&task->exited, true, __ATOMIC_RELEASE);
    for (;;)
        asm volatile("yield");
}

static struct arm_kthread *create_thread(struct cpu_info *cpu, void (*entry)(void *),
                                         void *argument) {
    struct eevdf_rq *queue = &cpu->eevdf;
    if (!sched_cpu[cpu->cpu_id].initialized) {
        eevdf_rq_init(queue);
        sched_cpu[cpu->cpu_id].initialized = true;
    }

    for (unsigned i = 0; i < KTHREAD_LIMIT; ++i) {
        struct arm_kthread *task = &threads[i];
        if (task->stack_phys)
            continue;
        void *phys = pmm_alloc_pages(STACK_PAGES);
        if (!phys)
            break;

        memset(task, 0, sizeof(*task));
        task->stack_phys = phys;
        task->owner = cpu;
        task->entry = entry;
        task->argument = argument;
        uintptr_t stack_top = (uintptr_t)phys + pmm_get_hhdm_offset() +
                              ARM_PAGE_SIZE * STACK_PAGES;
        task->frame = (struct frame *)(stack_top - sizeof(*task->frame));
        memset(task->frame, 0, sizeof(*task->frame));
        task->frame->x[0] = (uintptr_t)task;
        task->frame->pc = (uintptr_t)thread_main;
        task->frame->pstate = 0x345; // EL1h, unmask IRQ only.
        eevdf_entity_init(&task->thread.se, 0, 0);
        eevdf_place_entity(queue, &task->thread.se, true);
        eevdf_enqueue_entity(queue, &task->thread.se);
        return task;
    }
    return NULL;
}

struct arm_kthread *arm_kthread_create_on(struct cpu_info *cpu, void (*entry)(void *),
                                          void *argument) {
    if (!entry || !cpu || cpu->cpu_id >= MAX_CPUS)
        return NULL;
    spinlock_acquire(&scheduler_lock);
    struct arm_kthread *task = create_thread(cpu, entry, argument);
    spinlock_release(&scheduler_lock);
    if (task && cpu != cpu_get_current())
        arm_smp_kick(cpu->cpu_id);
    return task;
}

struct arm_kthread *arm_kthread_create_balanced(void (*entry)(void *), void *argument) {
    if (!entry)
        return NULL;
    spinlock_acquire(&scheduler_lock);
    struct cpu_info *target = cpu_get_current();
    unsigned best = target->eevdf.nr_running + (target->current_thread != NULL);
    for (unsigned id = 0; id < arm_smp_cpu_count(); ++id) {
        struct cpu_info *cpu = arm_smp_cpu(id);
        if (!cpu)
            continue;
        unsigned load = cpu->eevdf.nr_running + (cpu->current_thread != NULL);
        if (load < best) {
            target = cpu;
            best = load;
        }
    }
    struct arm_kthread *task = create_thread(target, entry, argument);
    if (task)
        task->stealable = true;
    spinlock_release(&scheduler_lock);
    if (task && target != cpu_get_current())
        arm_smp_kick(target->cpu_id);
    return task;
}

struct arm_kthread *arm_kthread_create_hint(struct cpu_info *preferred,
                                            void (*entry)(void *), void *argument) {
    if (!preferred || !entry)
        return NULL;
    spinlock_acquire(&scheduler_lock);
    struct arm_kthread *task = create_thread(preferred, entry, argument);
    if (task)
        task->stealable = true;
    spinlock_release(&scheduler_lock);
    if (task) {
        for (unsigned id = 0; id < arm_smp_cpu_count(); ++id)
            if (id != cpu_get_current()->cpu_id)
                arm_smp_kick(id);
    }
    return task;
}

struct arm_kthread *arm_kthread_create(void (*entry)(void *), void *argument) {
    return arm_kthread_create_on(cpu_get_current(), entry, argument);
}

void arm_kthread_idle(void) {
    // Called from the idle stack, after the last task's IRQ frame is gone.
    spinlock_acquire(&scheduler_lock);
    unsigned id = cpu_get_current()->cpu_id;
    struct arm_kthread *task = sched_cpu[id].retiring;
    sched_cpu[id].retiring = NULL;
    while (task) {
        struct arm_kthread *next = task->next_retired;
        __atomic_store_n(&task->retired, true, __ATOMIC_RELEASE);
        task = next;
    }
    spinlock_release(&scheduler_lock);
}

bool arm_kthread_done(const struct arm_kthread *task) {
    return __atomic_load_n(&task->retired, __ATOMIC_ACQUIRE);
}

void arm_kthread_reap(struct arm_kthread *task) {
    if (!task)
        return;
    spinlock_acquire(&scheduler_lock);
    if (task->stack_phys && (task->retired || !task->thread.has_started)) {
        eevdf_dequeue_entity(&task->owner->eevdf, &task->thread.se);
        pmm_free_pages(task->stack_phys, STACK_PAGES);
        task->stack_phys = NULL;
    }
    spinlock_release(&scheduler_lock);
}

static struct sched_entity *steal_queued_thread(struct cpu_info *target) {
    for (unsigned id = 0; id < arm_smp_cpu_count(); ++id) {
        struct cpu_info *source = arm_smp_cpu(id);
        if (!source || source == target ||
            source->eevdf.nr_running + (source->current_thread != NULL) < 2)
            continue;
        for (struct rb_node *node = rb_first(&source->eevdf.tasks_tree);
             node; node = rb_next(node)) {
            struct sched_entity *se = rb_entry(node, struct sched_entity, rb_node);
            struct arm_kthread *task = (struct arm_kthread *)rb_entry(se, struct thread, se);
            if (!task->stealable || task->thread.has_started)
                continue;
            eevdf_dequeue_entity(&source->eevdf, se);
            eevdf_migrate_entity(&source->eevdf, &target->eevdf, se);
            task->owner = target;
            sched_cpu[target->cpu_id].initialized = true;
            eevdf_enqueue_entity(&target->eevdf, se);
            return se;
        }
    }
    return NULL;
}

struct frame *arm_schedule_tick(struct frame *frame, uint64_t now_ns) {
    struct cpu_info *cpu = cpu_get_current();
    struct eevdf_rq *queue = &cpu->eevdf;
    unsigned id = cpu->cpu_id;
    spinlock_acquire(&scheduler_lock);
    struct thread *previous = cpu->current_thread;

    if (previous) {
        struct arm_kthread *task = (struct arm_kthread *)previous;
        task->frame = frame;
        eevdf_update_curr(queue, now_ns);
        eevdf_put_prev_entity(queue, &previous->se);
        if (!__atomic_load_n(&task->exited, __ATOMIC_ACQUIRE)) {
            struct sched_entity *entity = &previous->se;
            if (entity->deadline <= entity->vruntime) {
                entity->deadline = calc_deadline(entity->vruntime, entity->slice_ns,
                                                 entity->weight, entity->wmult);
                entity->min_deadline = entity->deadline;
            }
            eevdf_enqueue_entity(queue, entity);
        } else {
            task->next_retired = sched_cpu[id].retiring;
            sched_cpu[id].retiring = task;
        }
    } else {
        sched_cpu[id].idle_frame = frame;
    }

    struct sched_entity *next = eevdf_pick_next_entity(queue);
    if (!next)
        next = steal_queued_thread(cpu);
    if (!next) {
        cpu->current_thread = NULL;
        struct frame *idle = sched_cpu[id].idle_frame;
        spinlock_release(&scheduler_lock);
        return idle;
    }

    eevdf_set_next_entity(queue, next);
    next->exec_start_ns = now_ns;
    cpu->current_thread = rb_entry(next, struct thread, se);
    cpu->current_thread->has_started = true;
    struct frame *result = ((struct arm_kthread *)cpu->current_thread)->frame;
    spinlock_release(&scheduler_lock);
    return result;
}
