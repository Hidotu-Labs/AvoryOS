/* Idle-exit services for LinuxKPI daemon threads; see service.h. */

#include <linux/err.h>
#include <linux/kthread.h>
#include <linux/sched.h>
#include <linux/spinlock.h>

#include <linuxkpi/service.h>

void kpi_service_init(struct kpi_service *svc, const char *name,
                      int (*fn)(void *), void *arg) {
  svc->name = name;
  svc->fn = fn;
  svc->arg = arg;
  svc->task = NULL;
  svc->gen = 0;
  spin_lock_init(&svc->lock);
  /* Pre-spawn the daemon in boot process context so later kicks from hard
   * IRQs (mod_timer, irq_work_queue, call_rcu) never invoke kthread_create(). */
  kpi_service_kick(svc, false);
}

void kpi_service_kick(struct kpi_service *svc, bool bump) {
  struct task_struct *task;
  unsigned long flags;

  if (bump)
    __atomic_add_fetch(&svc->gen, 1, __ATOMIC_RELEASE);

  /* Timer/fence, RCU and irq_work producers also kick from hard IRQs. A
   * plain spinlock lets that IRQ interrupt its own holder and spin forever. */
  spin_lock_irqsave(&svc->lock, flags);
  task = svc->task;
  if (!task) {
    /* Creation under the lock: a racing retire clears svc->task under the
     * same lock, so it either sees this thread or this kick sees NULL. */
    task = kthread_create(svc->fn, svc->arg, "%s", svc->name);
    if (IS_ERR(task))
      task = NULL;
    else {
      svc->task = task;
      kthread_detach(task);
    }
  }
  if (task)
    wake_up_process(task);
  spin_unlock_irqrestore(&svc->lock, flags);
}

bool kpi_service_retire(struct kpi_service *svc, unsigned int seen_gen) {
  /* Keep core LinuxKPI service threads (ktimers, irq_work, rcu_kpi) parked
   * in wait_event instead of retiring on idle, so hard IRQs never have to call
   * kthread_create() with svc->lock held and IRQs disabled. */
  (void)svc;
  (void)seen_gen;
  return false;
}

void kpi_service_forget(struct kpi_service *svc) {
  unsigned long flags;
  spin_lock_irqsave(&svc->lock, flags);
  svc->task = NULL;
  spin_unlock_irqrestore(&svc->lock, flags);
}
