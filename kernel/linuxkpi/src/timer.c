/* LinuxKPI timer wheel: timer_list and hrtimer on top of one kernel thread.
 * See linux/timer.h and linux/hrtimer.h.
 *
 * All callbacks run in the `ktimers` thread; expiry resolution is one
 * millisecond (the native LAPIC deadline granularity).  Callbacks must not
 * block on the exclusivity of the timer lock; they run outside it. */

#include <linux/hrtimer.h>
#include <linux/err.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/sched.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <linux/wait.h>

#include <linuxkpi/log.h>
#include <linuxkpi/native_sched.h>
#include <linuxkpi/service.h>

static LIST_HEAD(timer_wheel);
static LIST_HEAD(hrtimer_wheel);
static DEFINE_SPINLOCK(timer_lock);
/* Callbacks may free the containing object. The timer worker tracks an
 * executing timer by address without accessing it after the callback. */
static struct timer_list *running_timer;
static struct wait_queue_head timer_wait;
/* Woken after every callback, once its running mark is cleared. */
static struct wait_queue_head timer_done_wq;
static struct kpi_service timer_svc;

/* When the timer thread will next look at the wheels by itself, in both clocks.
 * Written in the locked section in which it last samples the wheels before
 * sleeping, so a timer queued later only needs a kick if it is due earlier.
 * A plan in the past is harmless: the thread is up and will sample again. */
static bool timer_plan_valid;
static unsigned long timer_plan_jiffies;
static ktime_t timer_plan_ns;

/* Bounds a sleep so that the plan cannot overflow ktime_t (34 years). */
#define TIMER_MAX_SLEEP_MS (1UL << 40)

static bool timer_needs_kick_locked(unsigned long expires) {
  return !timer_plan_valid || time_before(expires, timer_plan_jiffies);
}

static bool hrtimer_needs_kick_locked(ktime_t expires) {
  return !timer_plan_valid || expires < timer_plan_ns;
}

/* The thread is exiting: the next timer must respawn it. */
static void timer_service_exit(void) {
  unsigned long flags;

  spin_lock_irqsave(&timer_lock, flags);
  timer_plan_valid = false;
  spin_unlock_irqrestore(&timer_lock, flags);
  kpi_service_forget(&timer_svc);
}

static void timer_signal_change(void) {
  kpi_service_kick(&timer_svc, true);
}

int timer_pending(const struct timer_list *timer) {
  struct list_head *next = READ_ONCE(timer->entry.next);
  return next && next != &timer->entry;
}

static void __timer_enqueue_locked(struct timer_list *timer) {
  struct list_head *pos = &timer_wheel;

  while (pos->next != &timer_wheel) {
    struct timer_list *cur =
        list_entry(pos->next, struct timer_list, entry);
    if (time_before(timer->expires, cur->expires))
      break;
    pos = pos->next;
  }
  list_add(&timer->entry, pos);
}

void add_timer(struct timer_list *timer) {
  unsigned long flags;
  bool kick;

  spin_lock_irqsave(&timer_lock, flags);
  if (!timer->function || timer_pending(timer)) {
    spin_unlock_irqrestore(&timer_lock, flags);
    return;
  }
  __timer_enqueue_locked(timer);
  kick = timer_needs_kick_locked(timer->expires);
  spin_unlock_irqrestore(&timer_lock, flags);

  if (kick)
    timer_signal_change();
}

void add_timer_on(struct timer_list *timer, int cpu) {
  (void)cpu;
  add_timer(timer);
}

static int timer_modify(struct timer_list *timer, unsigned long expires,
                        bool pending_only) {
  unsigned long flags;
  int pending;
  bool kick;

  spin_lock_irqsave(&timer_lock, flags);
  pending = timer_pending(timer);
  if (!timer->function || (pending_only && !pending)) {
    spin_unlock_irqrestore(&timer_lock, flags);
    return 0;
  }
  if (pending)
    list_del_init(&timer->entry);
  timer->expires = expires;
  __timer_enqueue_locked(timer);
  kick = timer_needs_kick_locked(expires);
  spin_unlock_irqrestore(&timer_lock, flags);

  if (kick)
    timer_signal_change();
  return pending;
}

int mod_timer(struct timer_list *timer, unsigned long expires) {
  return timer_modify(timer, expires, false);
}

int mod_timer_pending(struct timer_list *timer, unsigned long expires) {
  return timer_modify(timer, expires, true);
}

int del_timer(struct timer_list *timer) {
  unsigned long flags;
  int pending;

  spin_lock_irqsave(&timer_lock, flags);
  pending = timer_pending(timer);
  if (pending)
    list_del_init(&timer->entry);
  spin_unlock_irqrestore(&timer_lock, flags);

  return pending;
}

/* One pass of a synchronous delete; true once the callback is not running.
 * Every pass deletes again, because the callback may have rearmed itself. */
static bool timer_delete_done(struct timer_list *timer, bool shutdown,
                              int *ret) {
  unsigned long flags;
  bool running;

  spin_lock_irqsave(&timer_lock, flags);
  if (timer_pending(timer)) {
    list_del_init(&timer->entry);
    *ret = 1;
  }
  if (shutdown)
    timer->function = NULL;
  running = running_timer == timer;
  spin_unlock_irqrestore(&timer_lock, flags);
  return !running;
}

static int timer_delete_sync_common(struct timer_list *timer, bool shutdown) {
  int ret = 0;

  wait_event(timer_done_wq, timer_delete_done(timer, shutdown, &ret));
  return ret;
}

int del_timer_sync(struct timer_list *timer) {
  return timer_delete_sync_common(timer, false);
}

int timer_shutdown_sync(struct timer_list *timer) {
  return timer_delete_sync_common(timer, true);
}

static bool timer_is_running(struct timer_list *timer) {
  unsigned long flags;
  bool running;

  spin_lock_irqsave(&timer_lock, flags);
  running = running_timer == timer;
  spin_unlock_irqrestore(&timer_lock, flags);
  return running;
}

void linuxkpi_timer_wait_running(struct timer_list *timer) {
  wait_event(timer_done_wq, !timer_is_running(timer));
}

unsigned long round_jiffies(unsigned long j) { return j; }
unsigned long round_jiffies_relative(unsigned long j) { return j; }

/* ── hrtimer ────────────────────────────────────────────────────────────── */

static void __hrtimer_enqueue_locked(struct hrtimer *timer) {
  struct list_head *pos = &hrtimer_wheel;

  while (pos->next != &hrtimer_wheel) {
    struct hrtimer *cur = list_entry(pos->next, struct hrtimer, node.node);
    if (timer->node.expires < cur->node.expires)
      break;
    pos = pos->next;
  }
  list_add(&timer->node.node, pos);
}

void hrtimer_init(struct hrtimer *timer, clockid_t which_clock,
                  enum hrtimer_mode mode) {
  (void)mode;
  timer->node.node.next = &timer->node.node;
  timer->node.node.prev = &timer->node.node;
  timer->node.expires = 0;
  timer->function = NULL;
  timer->queued = 0;
  timer->clock_id = which_clock;
  timer->running = 0;
  timer->cancel_pending = 0;
}

int hrtimer_start_range_ns(struct hrtimer *timer, ktime_t tim, u64 delta_ns,
                           const enum hrtimer_mode mode) {
  unsigned long flags;
  ktime_t when = (mode & HRTIMER_MODE_REL) ? ktime_get() + tim : tim;
  bool kick;

  (void)delta_ns;

  spin_lock_irqsave(&timer_lock, flags);
  if (timer->queued) {
    list_del_init(&timer->node.node);
    timer->queued = 0;
  }
  timer->cancel_pending = 0;
  timer->node.expires = when;
  __hrtimer_enqueue_locked(timer);
  timer->queued = 1;
  kick = hrtimer_needs_kick_locked(when);
  spin_unlock_irqrestore(&timer_lock, flags);

  if (kick)
    timer_signal_change();
  return 0;
}

int hrtimer_start(struct hrtimer *timer, ktime_t tim,
                  const enum hrtimer_mode mode) {
  return hrtimer_start_range_ns(timer, tim, 0, mode);
}

int hrtimer_try_to_cancel(struct hrtimer *timer) {
  unsigned long flags;
  int ret = 0;

  spin_lock_irqsave(&timer_lock, flags);
  if (timer->running) {
    ret = -1;
  } else if (timer->queued) {
    list_del_init(&timer->node.node);
    timer->queued = 0;
    ret = 1;
  }
  spin_unlock_irqrestore(&timer_lock, flags);

  return ret;
}

/* One pass of a synchronous cancel, repeated for the same reason as
 * timer_delete_done(). */
static bool hrtimer_cancel_done(struct hrtimer *timer, int *ret) {
  unsigned long flags;
  bool running;

  spin_lock_irqsave(&timer_lock, flags);
  timer->cancel_pending = 1;
  if (timer->queued) {
    list_del_init(&timer->node.node);
    timer->queued = 0;
    *ret = 1;
  }
  running = timer->running;
  spin_unlock_irqrestore(&timer_lock, flags);
  return !running;
}

int hrtimer_cancel(struct hrtimer *timer) {
  int ret = 0;

  /* Callbacks run in the ktimers thread (not hardirq).  A caller in atomic
   * context - IRQs off or preemption disabled, e.g. vkms_disable_vblank()
   * under drm_crtc_vblank_off()'s event_lock/vbl_lock - must not sleep
   * waiting for the callback: the callback may be spinning on one of the
   * caller's locks, which is the vkms vblank ABBA (upstream CVE-2025-71315,
   * much more likely with threaded callbacks).  Mark the timer so the
   * callback loop does not re-enqueue it and return; the in-flight callback
   * finishes once the caller releases its locks.  Process-context callers
   * keep upstream's wait-for-completion semantics. */
  if (irqs_disabled() || in_atomic()) {
    unsigned long flags;

    spin_lock_irqsave(&timer_lock, flags);
    timer->cancel_pending = 1;
    spin_unlock_irqrestore(&timer_lock, flags);

    return hrtimer_try_to_cancel(timer);
  }

  wait_event(timer_done_wq, hrtimer_cancel_done(timer, &ret));
  return ret;
}

int hrtimer_active(const struct hrtimer *timer) {
  return timer->queued ||
         __atomic_load_n(&timer->running, __ATOMIC_ACQUIRE);
}

int hrtimer_is_queued(struct hrtimer *timer) { return timer->queued; }

ktime_t hrtimer_get_expires(const struct hrtimer *timer) {
  return timer->node.expires;
}

void hrtimer_set_expires(struct hrtimer *timer, ktime_t time) {
  timer->node.expires = time;
}

void hrtimer_set_expires_range_ns(struct hrtimer *timer, ktime_t time,
                                  u64 delta_ns) {
  (void)delta_ns;
  timer->node.expires = time;
}

u64 hrtimer_forward(struct hrtimer *timer, ktime_t now, ktime_t interval) {
  if (interval <= 0)
    return 0;

  unsigned long flags;
  u64 overruns = 0;
  spin_lock_irqsave(&timer_lock, flags);
  /* A concurrent start may already have put the timer back in the
   * sorted wheel. Only advance an unqueued expiry. */
  if (!timer->queued && now >= timer->node.expires) {
    overruns = (u64)((now - timer->node.expires) / interval) + 1;
    timer->node.expires += (ktime_t)(overruns * interval);
  }
  spin_unlock_irqrestore(&timer_lock, flags);
  return overruns;
}

/* ── the timer thread ───────────────────────────────────────────────────── */

static int timer_kthread(void *arg) {
  (void)arg;

  set_user_nice(current, -20); /* a softirq in Linux */

  for (;;) {
    if (kthread_should_stop()) {
      timer_service_exit();
      return 0;
    }

    linuxkpi_jiffies_sync();

    unsigned long now = jiffies;
    ktime_t now_ns = ktime_get();

    LIST_HEAD(expired_timers);
    LIST_HEAD(expired_hrtimers);
    unsigned long flags;

    spin_lock_irqsave(&timer_lock, flags);
    while (!list_empty(&timer_wheel)) {
      struct timer_list *t =
          list_first_entry(&timer_wheel, struct timer_list, entry);
      if (time_after(t->expires, now))
        break;
      list_move_tail(&t->entry, &expired_timers);
    }
    while (!list_empty(&hrtimer_wheel)) {
      struct hrtimer *h =
          list_first_entry(&hrtimer_wheel, struct hrtimer, node.node);
      if (h->node.expires > now_ns)
        break;
      list_move_tail(&h->node.node, &expired_hrtimers);
    }

    spin_unlock_irqrestore(&timer_lock, flags);

    for (;;) {
      spin_lock_irqsave(&timer_lock, flags);
      if (list_empty(&expired_timers)) {
        spin_unlock_irqrestore(&timer_lock, flags);
        break;
      }
      struct timer_list *t =
          list_first_entry(&expired_timers, struct timer_list, entry);
      list_del_init(&t->entry);

      void (*callback)(struct timer_list *) = t->function;
      running_timer = t;
      spin_unlock_irqrestore(&timer_lock, flags);
      callback(t);
      spin_lock_irqsave(&timer_lock, flags);
      running_timer = NULL;
      spin_unlock_irqrestore(&timer_lock, flags);
      __kpi_wake_up(&timer_done_wq, 0, 0);
    }

    for (;;) {
      spin_lock_irqsave(&timer_lock, flags);
      if (list_empty(&expired_hrtimers)) {
        spin_unlock_irqrestore(&timer_lock, flags);
        break;
      }
      struct hrtimer *h =
          list_first_entry(&expired_hrtimers, struct hrtimer, node.node);
      list_del_init(&h->node.node);
      h->queued = 0;

      __atomic_store_n(&h->running, 1, __ATOMIC_RELEASE);
      spin_unlock_irqrestore(&timer_lock, flags);
      enum hrtimer_restart restart = h->function(h);
      spin_lock_irqsave(&timer_lock, flags);

      if (restart == HRTIMER_RESTART) {
        ktime_t when = h->node.expires;
        if (h->cancel_pending) {
          /* hrtimer_cancel() ran in atomic context while this callback was
           * in flight; do not restart. */
          h->cancel_pending = 0;
        } else if (!h->queued) {
          if (when <= ktime_get())
            when = ktime_get() + 1000000; /* 1 ms floor */

          h->node.expires = when;
          __hrtimer_enqueue_locked(h);
          h->queued = 1;
        }
      }

      __atomic_store_n(&h->running, 0, __ATOMIC_RELEASE);
      spin_unlock_irqrestore(&timer_lock, flags);
      __kpi_wake_up(&timer_done_wq, 0, 0);
    }

    /* Callbacks can take longer than the next timer's original remaining
     * delay. Sample the queues and clock again before deciding to sleep. */
    linuxkpi_jiffies_sync();
    spin_lock_irqsave(&timer_lock, flags);
    unsigned int gen = kpi_service_gen(&timer_svc);
    now = jiffies;
    now_ns = ktime_get();
    unsigned long wait_ms = 0;
    bool ready = false;
    if (!list_empty(&timer_wheel)) {
      struct timer_list *t =
          list_first_entry(&timer_wheel, struct timer_list, entry);
      ready = !time_after(t->expires, now);
      if (!ready)
        wait_ms = t->expires - now;
    }
    if (!list_empty(&hrtimer_wheel)) {
      struct hrtimer *h =
          list_first_entry(&hrtimer_wheel, struct hrtimer, node.node);
      if (h->node.expires <= now_ns) {
        ready = true;
      } else {
        u64 delta_ns = (u64)(h->node.expires - now_ns);
        unsigned long ms = (unsigned long)((delta_ns - 1) / 1000000ULL + 1);
        if (!wait_ms || ms < wait_ms)
          wait_ms = ms;
      }
    }
    if (wait_ms > TIMER_MAX_SLEEP_MS)
      wait_ms = TIMER_MAX_SLEEP_MS;
    unsigned long plan_ms = wait_ms ? wait_ms : KPI_SERVICE_IDLE_MS;
    timer_plan_jiffies = now + plan_ms;
    timer_plan_ns = now_ns + (ktime_t)plan_ms * 1000000;
    timer_plan_valid = true;
    spin_unlock_irqrestore(&timer_lock, flags);
    if (ready)
      continue;

    if (wait_ms == 0) {
      /* Nothing queued: idle out and let the next mod_timer() respawn us. */
      (void)wait_event_timeout(timer_wait,
                               kpi_service_gen(&timer_svc) != gen ||
                                   kthread_should_stop(),
                               msecs_to_jiffies(KPI_SERVICE_IDLE_MS));
      if (kthread_should_stop()) {
        timer_service_exit();
        return 0;
      }
      if (kpi_service_retire(&timer_svc, gen))
        return 0;
    } else {
      (void)wait_event_timeout(
          timer_wait,
          kpi_service_gen(&timer_svc) != gen || kthread_should_stop(),
          wait_ms);
    }
  }
}

void linuxkpi_timer_init(void) {
  init_waitqueue_head(&timer_wait);
  init_waitqueue_head(&timer_done_wq);
  kpi_service_init(&timer_svc, "ktimers", timer_kthread, NULL);
}
