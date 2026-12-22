/* LinuxKPI tasklets on the kernel workqueue. */
#include <linux/bitops.h>
#include <linux/preempt.h>
#include <linux/tasklet.h>

static void tasklet_queue_pending(struct tasklet_struct *t) {
  if (test_bit(TASKLET_STATE_SCHED, &t->state) &&
      !test_bit(TASKLET_STATE_RUN, &t->state) &&
      !atomic_read(&t->count))
    linuxkpi_queue_tasklet_work(&t->work);
}

bool tasklet_trylock(struct tasklet_struct *t) {
  preempt_disable();
  if (!test_and_set_bit(TASKLET_STATE_RUN, &t->state))
    return true;
  preempt_enable();
  return false;
}

void tasklet_unlock(struct tasklet_struct *t) {
  clear_bit_unlock(TASKLET_STATE_RUN, &t->state);
  tasklet_queue_pending(t);
  preempt_enable();
}

void tasklet_unlock_spin_wait(struct tasklet_struct *t) {
  while (test_bit(TASKLET_STATE_RUN, &t->state))
    cpu_relax();
  smp_mb();
}

void tasklet_unlock_wait(struct tasklet_struct *t) {
  while (test_bit(TASKLET_STATE_RUN, &t->state))
    yield();
  smp_mb();
}

void __kpi_tasklet_entry(struct work_struct *work) {
  struct tasklet_struct *t = container_of(work, struct tasklet_struct, work);

  if (!tasklet_trylock(t))
    return;
  if (!atomic_read(&t->count) && test_and_clear_bit(TASKLET_STATE_SCHED, &t->state)) {
    if (t->use_callback)
      t->callback(t);
    else
      t->func(t->data);
  }
  tasklet_unlock(t);
}

static void tasklet_init_work(struct tasklet_struct *t) {
  INIT_WORK(&t->work, __kpi_tasklet_entry);
  atomic_set(&t->count, 0);
  t->state = 0;
}

void tasklet_init(struct tasklet_struct *t, void (*func)(unsigned long),
                  unsigned long data) {
  tasklet_init_work(t);
  t->func = func;
  t->data = data;
  t->use_callback = false;
}

void tasklet_setup(struct tasklet_struct *t,
                   void (*callback)(struct tasklet_struct *)) {
  tasklet_init_work(t);
  t->callback = callback;
  t->data = 0;
  t->use_callback = true;
}

void tasklet_schedule(struct tasklet_struct *t) {
  set_bit(TASKLET_STATE_SCHED, &t->state);
  tasklet_queue_pending(t);
}

void tasklet_hi_schedule(struct tasklet_struct *t) {
  tasklet_schedule(t);
}

void tasklet_disable_nosync(struct tasklet_struct *t) {
  atomic_inc(&t->count);
  smp_mb__after_atomic();
}

void tasklet_disable(struct tasklet_struct *t) {
  tasklet_disable_nosync(t);
  tasklet_unlock_wait(t);
}

void tasklet_enable(struct tasklet_struct *t) {
  if (atomic_dec_and_test(&t->count))
    tasklet_queue_pending(t);
}

void tasklet_kill(struct tasklet_struct *t) {
  cancel_work_sync(&t->work);
  tasklet_unlock_wait(t);
  clear_bit(TASKLET_STATE_SCHED, &t->state);
}
