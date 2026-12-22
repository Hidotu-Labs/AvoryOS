#ifndef __AVORY_LINUXKPI_TASKLET_H
#define __AVORY_LINUXKPI_TASKLET_H

#include <linux/atomic.h>
#include <linux/container_of.h>
#include <linux/workqueue.h>

enum {
  TASKLET_STATE_SCHED,
  TASKLET_STATE_RUN,
};

/* Callbacks run on the tasklet workqueue. SCHED remains set while a disabled
 * tasklet is pending, and RUN serializes callbacks with explicit lockers. */
struct tasklet_struct {
  struct work_struct work;
  unsigned long state;
  atomic_t count;
  union {
    void (*func)(unsigned long data);
    void (*callback)(struct tasklet_struct *tasklet);
  };
  unsigned long data;
  bool use_callback;
};

void __kpi_tasklet_entry(struct work_struct *work);

#define DECLARE_TASKLET(_name, _func, _data)                                   \
  struct tasklet_struct _name = {                                              \
    .work = {{NULL, NULL}, __kpi_tasklet_entry, 0, 0, 0, NULL},                \
    .func = (_func), .data = (_data), .count = ATOMIC_INIT(0),                   \
  }

#define DECLARE_TASKLET_DISABLED(_name, _func, _data)                          \
  struct tasklet_struct _name = {                                              \
    .work = {{NULL, NULL}, __kpi_tasklet_entry, 0, 0, 0, NULL},                \
    .func = (_func), .data = (_data), .count = ATOMIC_INIT(1),                   \
  }

#define from_tasklet(var, callback_tasklet, tasklet_fieldname)                 \
  container_of(callback_tasklet, typeof(*var), tasklet_fieldname)

void tasklet_init(struct tasklet_struct *t, void (*func)(unsigned long),
                  unsigned long data);
void tasklet_setup(struct tasklet_struct *t,
                   void (*callback)(struct tasklet_struct *));
void linuxkpi_queue_tasklet_work(struct work_struct *work);
bool tasklet_trylock(struct tasklet_struct *t);
void tasklet_unlock(struct tasklet_struct *t);
void tasklet_unlock_wait(struct tasklet_struct *t);
void tasklet_unlock_spin_wait(struct tasklet_struct *t);
void tasklet_schedule(struct tasklet_struct *t);
void tasklet_hi_schedule(struct tasklet_struct *t);
void tasklet_disable(struct tasklet_struct *t);
void tasklet_disable_nosync(struct tasklet_struct *t);
void tasklet_enable(struct tasklet_struct *t);
void tasklet_kill(struct tasklet_struct *t);

#endif
