#ifndef __AVORY_LINUXKPI_IRQ_WORK_H
#define __AVORY_LINUXKPI_IRQ_WORK_H

/* AvoryOS overlay for <linux/irq_work.h>.
 *
 * Upstream runs irq_work callbacks from a hardirq/softirq "lazy" context.
 * Here they run on a dedicated kthread with interrupts disabled: callbacks
 * may share plain spin_lock()s with hard IRQ handlers and must not sleep.
 * Users: dma-fence array/chain completion, i915 breadcrumbs and requests. */

#include <linux/types.h>

struct irq_work {
  struct irq_work *next;
  void (*func)(struct irq_work *);
  int queued;
};

void init_irq_work(struct irq_work *work, void (*func)(struct irq_work *));
bool irq_work_queue(struct irq_work *work);
void irq_work_sync(struct irq_work *work);

#endif /* __AVORY_LINUXKPI_IRQ_WORK_H */
