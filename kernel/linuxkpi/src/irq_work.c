/* LinuxKPI irq_work (header: linux/irq_work.h).
 *
 * Callbacks are drained by a dedicated kthread, so irq_work_queue() is safe
 * from atomic context.  Ordering matches upstream's "eventually, not
 * re-entered" contract; callbacks are serialized.
 *
 * Callbacks run with interrupts disabled, as in Linux, and must not sleep.
 * Drivers depend on it: i915's signal_irq_work() takes gt->irq_lock with a
 * plain spin_lock(), and the GT interrupt handler takes the same lock.  With
 * interrupts enabled that handler could land on the CPU holding the lock and
 * spin forever ("cpu N stopped taking timer ticks", current = irq_work). */

#include <linux/irq_work.h>
#include <linux/irqflags.h>
#include <linux/kthread.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/wait.h>

#include <linuxkpi/service.h>

static DEFINE_SPINLOCK(irq_work_lock);
static struct irq_work *irq_work_head;
static struct irq_work *irq_work_tail;
/* Currently executing work, for irq_work_sync(). Stored separately from the
 * work object so the kthread never touches a callback that freed itself
 * (the test callbacks free immediately; in-kernel fence-array completion
 * defers via kfree_rcu, but the same rule keeps both safe). */
static struct irq_work *irq_work_current;
static struct wait_queue_head irq_work_wait;
static struct wait_queue_head irq_work_done; /* irq_work_sync() callers */
static struct kpi_service irq_work_svc;

void init_irq_work(struct irq_work *work, void (*func)(struct irq_work *)) {
  work->next = NULL;
  work->func = func;
  __atomic_store_n(&work->queued, 0, __ATOMIC_RELEASE);
}

bool irq_work_queue(struct irq_work *work) {
  unsigned long flags;

  if (!work)
    return false;

  spin_lock_irqsave(&irq_work_lock, flags);
  if (__atomic_load_n(&work->queued, __ATOMIC_ACQUIRE)) {
    spin_unlock_irqrestore(&irq_work_lock, flags);
    return false;
  }
  __atomic_store_n(&work->queued, 1, __ATOMIC_RELEASE);
  work->next = NULL;
  if (irq_work_tail) {
    irq_work_tail->next = work;
    irq_work_tail = work;
  } else {
    irq_work_head = irq_work_tail = work;
  }
  spin_unlock_irqrestore(&irq_work_lock, flags);

  kpi_service_kick(&irq_work_svc, true);
  return true;
}

static int irq_work_kthread(void *arg) {
  (void)arg;

  /* Linux runs these from an interrupt. GPU fences between two drivers are
   * signalled here, so a busy CPU must not hold them up. */
  set_user_nice(current, -20);

  for (;;) {
    unsigned long flags;
    struct irq_work *work;
    void (*func)(struct irq_work *);
    unsigned int gen = kpi_service_gen(&irq_work_svc);

    (void)wait_event_interruptible_timeout(
        irq_work_wait, kthread_should_stop() || irq_work_head != NULL,
        msecs_to_jiffies(KPI_SERVICE_IDLE_MS));

    if (kthread_should_stop()) {
      kpi_service_forget(&irq_work_svc);
      return 0;
    }

    if (!irq_work_head) {
      if (kpi_service_retire(&irq_work_svc, gen))
        return 0;
      continue;
    }

    spin_lock_irqsave(&irq_work_lock, flags);
    work = irq_work_head;
    if (work) {
      irq_work_head = work->next;
      if (!irq_work_head)
        irq_work_tail = NULL;
      work->next = NULL;
      /* Drop the pending claim before execution, as Linux irq_work does.
       * Fence-chain callbacks can requeue this same object while executing;
       * a requeue sets queued again and is picked up on a later pass.
       * Publish the running instance separately: the callback may free its
       * own object (test callbacks do immediately; fence-array completion
       * defers via kfree_rcu), so never touch *work after func() returns. */
      __atomic_store_n(&work->queued, 0, __ATOMIC_RELEASE);
      __atomic_store_n(&irq_work_current, work, __ATOMIC_RELEASE);
    }
    func = work ? work->func : NULL;
    spin_unlock_irqrestore(&irq_work_lock, flags);

    if (func) {
      local_irq_save(flags);
      func(work);
      local_irq_restore(flags);
    }
    if (work) {
      spin_lock_irqsave(&irq_work_lock, flags);
      /* Clears only the side record, never the (possibly freed) object. */
      __atomic_store_n(&irq_work_current, NULL, __ATOMIC_RELEASE);
      spin_unlock_irqrestore(&irq_work_lock, flags);
      /* A waiter joins the list before it checks under irq_work_lock, so one
       * that saw this work running is visible here. */
      if (!list_empty(&irq_work_done.head))
        wake_up_all(&irq_work_done);
    }
  }
}

/* Queue -> running and callback requeue -> completion must be observed
 * as one snapshot. Separate loads can miss a requeue made by a callback
 * between the queued load and the current load. */
static bool irq_work_busy(struct irq_work *work) {
  unsigned long flags;
  bool busy;

  spin_lock_irqsave(&irq_work_lock, flags);
  busy = work->queued || irq_work_current == work;
  spin_unlock_irqrestore(&irq_work_lock, flags);
  return busy;
}

/* The caller must keep the object alive and exclude new external producers
 * before teardown. */
void irq_work_sync(struct irq_work *work) {
  if (!work)
    return;
  wait_event(irq_work_done, !irq_work_busy(work));
}

void linuxkpi_irq_work_init(void) {
  init_waitqueue_head(&irq_work_wait);
  init_waitqueue_head(&irq_work_done);
  kpi_service_init(&irq_work_svc, "irq_work", irq_work_kthread, NULL);
}
