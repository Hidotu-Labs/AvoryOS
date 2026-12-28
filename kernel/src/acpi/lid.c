/* ACPI lid switch. See lid.h. */

#include <ascension/acpi/lid.h>

#include <uacpi/kernel_api.h>
#include <uacpi/namespace.h>
#include <uacpi/notify.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

#include <ascension/sched/sched.h>

#include "drivers/input/evdev.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "smp/smp.h"

#define LID_RETRY_MIN_MS 1000u
#define LID_RETRY_MAX_MS 30000u
#define LID_WAIT_FOREVER 0xFFFFu

static uacpi_namespace_node *lid_node;
static uacpi_handle lid_wake_sem;
static uint32_t lid_wake_pending; /* atomic */
static bool lid_publish;          /* atomic: evdev and /sys are ready */

/* klid only */
static bool lid_known, lid_closed, lid_failing, lid_registered;

static bool lid_refresh(void) {
  uacpi_u64 open;
  if (uacpi_eval_simple_integer(lid_node, "_LID", &open) != UACPI_STATUS_OK) {
    if (!lid_failing)
      kprintf("[ACPI] lid: _LID failed; retrying\n");
    lid_failing = true;
    return false;
  }
  lid_failing = false;
  bool closed = open == 0;
  if (!lid_known || closed != lid_closed)
    kprintf("[ACPI] lid: %s\n", closed ? "closed" : "open");
  lid_known = true;
  lid_closed = closed;
  return true;
}

static void lid_main(void) {
  uint32_t retry_ms = LID_RETRY_MIN_MS;
  for (;;) {
    uint32_t wait_ms = LID_WAIT_FOREVER;

    /* Cleared first, so a Notify from here on causes another pass. */
    __atomic_store_n(&lid_wake_pending, 0, __ATOMIC_SEQ_CST);
    if (lid_refresh()) {
      retry_ms = LID_RETRY_MIN_MS;
    } else {
      wait_ms = retry_ms;
      retry_ms = retry_ms * 2 < LID_RETRY_MAX_MS ? retry_ms * 2 : LID_RETRY_MAX_MS;
    }

    /* The device appears only with a known state: a wrong "closed" could make
     * userspace act on it. */
    if (lid_known && __atomic_load_n(&lid_publish, __ATOMIC_ACQUIRE)) {
      if (!lid_registered) {
        evdev_register_lid(lid_closed);
        lid_registered = true;
      } else {
        evdev_device_t *dev = evdev_get_lid();
        if (evdev_report_switch(dev, SW_LID, lid_closed))
          evdev_sync(dev);
      }
    }
    (void)uacpi_kernel_wait_for_semaphore(lid_wake_sem, (uacpi_u16)wait_ms);
  }
}

static void lid_wake(void) {
  /* One unit at most, however many notifications arrive before klid runs. */
  if (!__atomic_exchange_n(&lid_wake_pending, 1, __ATOMIC_SEQ_CST))
    uacpi_kernel_signal_semaphore(lid_wake_sem);
}

static uacpi_status lid_notify(uacpi_handle ctx, uacpi_namespace_node *node,
                               uacpi_u64 value) {
  (void)ctx;
  (void)node;
  if (value == 0x80) /* status changed */
    lid_wake();
  return UACPI_STATUS_OK;
}

static uacpi_iteration_decision lid_find_cb(void *user,
                                            uacpi_namespace_node *node,
                                            uacpi_u32 depth) {
  static const uacpi_char *const lid_ids[] = {"PNP0C0D", UACPI_NULL};
  uacpi_u64 sta;
  (void)user;
  (void)depth;
  if (!uacpi_device_matches_pnp_id(node, lid_ids))
    return UACPI_ITERATION_DECISION_CONTINUE;
  /* No _STA means present. */
  if (uacpi_eval_simple_integer(node, "_STA", &sta) == UACPI_STATUS_OK &&
      !(sta & 1))
    return UACPI_ITERATION_DECISION_CONTINUE;
  lid_node = node;
  return UACPI_ITERATION_DECISION_BREAK;
}

void acpi_lid_init(void) {
  if (lid_node)
    return;
  (void)uacpi_namespace_for_each_child(uacpi_namespace_root(), lid_find_cb,
                                       NULL, UACPI_OBJECT_DEVICE_BIT,
                                       UACPI_MAX_DEPTH_ANY, NULL);
  if (!lid_node)
    return;

  lid_wake_sem = uacpi_kernel_create_semaphore(0);
  /* Like kacpid, keep AML evaluation on the BSP. */
  struct thread *t = lid_wake_sem
                         ? sched_create_kernel_thread(lid_main, cpu_get_bsp(), false)
                         : NULL;
  if (!t) {
    kprintf("[ACPI] cannot start klid; no lid switch\n");
    lid_wake_sem = NULL;
    return;
  }
  if (uacpi_install_notify_handler(lid_node, lid_notify, NULL) !=
      UACPI_STATUS_OK)
    kprintf("[ACPI] lid: no Notify handler; changes will be missed\n");
  strcpy(t->comm, "klid");
  sched_enqueue_thread(t, cpu_get_bsp());
}

void acpi_lid_publish(void) {
  if (!lid_wake_sem)
    return;
  __atomic_store_n(&lid_publish, true, __ATOMIC_RELEASE);
  lid_wake();
}
