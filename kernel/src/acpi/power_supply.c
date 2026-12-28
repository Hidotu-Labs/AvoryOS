/* ACPI batteries and AC adapters. See power_supply.h. */

#include <ascension/acpi/power_supply.h>

#include <uacpi/kernel_api.h>
#include <uacpi/namespace.h>
#include <uacpi/notify.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

#include <ascension/fs/sysfs.h>
#include <ascension/sched/sched.h>
#include <linuxkpi/native_sysfs.h>

#include "lib/kprintf.h"
#include "lib/string.h"
#include "lock/spinlock.h"
#include "power_supply_parse.h"
#include "power_supply_props.h"
#include "smp/smp.h"

#define PSY_REFRESH_MS 30000u
#define PSY_RETRY_MIN_MS 1000u

#define PSY_STA_PRESENT 0x01u
#define PSY_STA_BATTERY 0x10u

struct psy_battery;

/* Context of one attribute file. */
struct psy_attr {
  struct psy_battery *bat;
  enum psy_prop prop;
};

struct psy_battery {
  uacpi_namespace_node *node;
  struct acpi_battery_snapshot snap; /* psy_lock; written by kpower only */
  uint32_t info_stale;               /* atomic: static data must be re-read */
  bool failing;                      /* kpower only: log a failure once */
  /* sysfs, kpower only */
  void *dir;
  bool linked;
  uint32_t files; /* bit per psy_prop: file exists */
  struct acpi_battery_snapshot sent; /* what userspace was last told */
  struct psy_attr attrs[PSY_PROP_COUNT];
};

struct psy_ac {
  uacpi_namespace_node *node;
  struct acpi_ac_snapshot snap;
  bool failing;
  void *dir;
  bool linked;
  bool sent_online;
};

static struct psy_battery psy_batteries[ACPI_BATTERY_MAX];
static uint32_t psy_battery_count;
static struct psy_ac psy_acs[ACPI_AC_MAX];
static uint32_t psy_ac_count;
static spinlock_t psy_lock;
static uacpi_handle psy_wake_sem;
static uint32_t psy_wake_pending;
static bool psy_initialized;
static bool psy_sysfs_ready; /* atomic: /sys exists */
static void *psy_class_dir;

/* kernel/linuxkpi/src/power_source.c; absent without amdgpu. */
extern void linuxkpi_power_source_refreshed(void) __attribute__((weak));

/* ---- AML evaluation (kpower only) ---------------------------------------- */

static uint32_t psy_sta(uacpi_namespace_node *node) {
  uacpi_u64 sta;
  uacpi_status st = uacpi_eval_simple_integer(node, "_STA", &sta);
  if (st == UACPI_STATUS_NOT_FOUND)
    return 0x1F; /* no _STA means present and working */
  return st == UACPI_STATUS_OK ? (uint32_t)sta : ACPI_BATTERY_UNKNOWN;
}

/* Evaluate @path into @pkg. Texts point into *@ret, which the caller must
 * unref once done with them. */
static uacpi_status psy_eval(uacpi_namespace_node *node, const char *path,
                             struct psy_pkg *pkg, uacpi_object **ret) {
  uacpi_object_array arr;
  uacpi_status st;

  *ret = NULL;
  st = uacpi_eval_simple_package(node, path, ret);
  if (st != UACPI_STATUS_OK)
    return st;
  st = uacpi_object_get_package(*ret, &arr);
  if (st != UACPI_STATUS_OK) {
    uacpi_object_unref(*ret);
    *ret = NULL;
    return st;
  }
  memset(pkg, 0, sizeof(*pkg));
  pkg->count = arr.count < PSY_PKG_MAX ? (uint32_t)arr.count : PSY_PKG_MAX;
  for (uint32_t i = 0; i < pkg->count; i++) {
    struct psy_elem *e = &pkg->elem[i];
    uacpi_u64 value;
    uacpi_data_view view;
    if (uacpi_object_get_integer(arr.objects[i], &value) == UACPI_STATUS_OK) {
      e->is_int = true;
      e->integer = value;
    } else if (uacpi_object_get_string_or_buffer(arr.objects[i], &view) ==
               UACPI_STATUS_OK) {
      e->text = view.const_text;
      e->text_len = view.length;
    }
  }
  return UACPI_STATUS_OK;
}

static bool psy_read_info(struct psy_battery *bat,
                          struct acpi_battery_info *info) {
  static const char *const paths[] = {"_BIX", "_BIF"};
  for (uint32_t i = 0; i < 2; i++) {
    struct psy_pkg pkg;
    uacpi_object *obj;
    if (psy_eval(bat->node, paths[i], &pkg, &obj) != UACPI_STATUS_OK)
      continue;
    bool ok = psy_parse_info(&pkg, i == 0, info);
    uacpi_object_unref(obj);
    if (ok)
      return true;
  }
  return false;
}

static bool psy_read_state(struct psy_battery *bat,
                           const struct acpi_battery_info *info,
                           struct acpi_battery_state *state) {
  struct psy_pkg pkg;
  uacpi_object *obj;
  if (psy_eval(bat->node, "_BST", &pkg, &obj) != UACPI_STATUS_OK)
    return false;
  bool ok = psy_parse_state(&pkg, info, state);
  uacpi_object_unref(obj);
  return ok;
}

/* ---- refresh (kpower only) ----------------------------------------------- */

static const char *psy_status_name(enum acpi_battery_status status) {
  switch (status) {
  case ACPI_BATTERY_STATUS_CHARGING:
    return "charging";
  case ACPI_BATTERY_STATUS_DISCHARGING:
    return "discharging";
  case ACPI_BATTERY_STATUS_NOT_CHARGING:
    return "not charging";
  case ACPI_BATTERY_STATUS_FULL:
    return "full";
  default:
    return "unknown";
  }
}

static void psy_log_info(const struct acpi_battery_snapshot *s) {
  const struct acpi_battery_info *i = &s->info;
  const char *unit = i->in_ma ? "mAh" : "mWh";
  kprintf("[ACPI] battery %s: \"%s\" by \"%s\", %s, full %d of %d %s, "
          "design %d mV, cycles %d\n",
          s->name, i->model, i->oem, i->chemistry, (int)i->full_capacity,
          (int)i->design_capacity, unit, (int)i->design_mv,
          (int)i->cycle_count);
}

static void psy_log_state(const struct acpi_battery_snapshot *s) {
  const struct acpi_battery_state *b = &s->state;
  kprintf("[ACPI] battery %s: %d%%, %s%s, remaining %d %s, rate %d %s, "
          "%d mV\n",
          s->name, b->percent, psy_status_name(b->status),
          b->critical ? " (critical)" : "", (int)b->remaining,
          s->info.in_ma ? "mAh" : "mWh", (int)b->rate,
          s->info.in_ma ? "mA" : "mW", (int)b->voltage_mv);
}

/* Returns false when the firmware could not be read and a retry is due. The
 * last good snapshot then stays in place. */
static bool psy_refresh_battery(struct psy_battery *bat) {
  struct acpi_battery_snapshot old = bat->snap, next = bat->snap;
  bool new_info = false, ok = true;
  uint32_t sta = psy_sta(bat->node);
  uint64_t flags;

  if (sta == ACPI_BATTERY_UNKNOWN) {
    ok = false;
  } else if (!(sta & PSY_STA_BATTERY)) {
    next.present = false;
    next.info = (struct acpi_battery_info){0};
    next.state = (struct acpi_battery_state){.percent = -1};
  } else {
    next.present = true;
    /* Clear before reading: a Notify during the read must not be lost. */
    bool stale = __atomic_exchange_n(&bat->info_stale, 0, __ATOMIC_ACQ_REL);
    if (stale || !old.present || !old.info.valid) {
      struct acpi_battery_info info;
      if (psy_read_info(bat, &info)) {
        next.info = info;
        new_info = true;
      } else {
        ok = false;
        __atomic_store_n(&bat->info_stale, 1, __ATOMIC_RELEASE);
      }
    }
    struct acpi_battery_state state;
    if (psy_read_state(bat, &next.info, &state))
      next.state = state;
    else
      ok = false;
  }
  if (ok)
    next.probed = true;

  spinlock_acquire_save(&psy_lock, &flags);
  bat->snap = next;
  spinlock_release_restore(&psy_lock, flags);

  if (!ok) {
    if (!bat->failing)
      kprintf("[ACPI] battery %s: firmware read failed; retrying\n",
              next.name);
    bat->failing = true;
    return false;
  }
  if (bat->failing)
    kprintf("[ACPI] battery %s: firmware reads recovered\n", next.name);
  bat->failing = false;

  if (!next.present) {
    if (!old.probed || old.present)
      kprintf("[ACPI] battery %s: not present\n", next.name);
    return true;
  }
  if (new_info && memcmp(&old.info, &next.info, sizeof(next.info)) != 0)
    psy_log_info(&next);
  /* Not on every percent: that would fill the log over a discharge. */
  if (!old.probed || !old.present || old.state.status != next.state.status ||
      old.state.critical != next.state.critical)
    psy_log_state(&next);
  return true;
}

static bool psy_refresh_ac(struct psy_ac *ac) {
  struct acpi_ac_snapshot old = ac->snap;
  uacpi_u64 online;
  uint64_t flags;

  if (uacpi_eval_simple_integer(ac->node, "_PSR", &online) !=
      UACPI_STATUS_OK) {
    if (!ac->failing)
      kprintf("[ACPI] AC adapter %s: _PSR failed; retrying\n", old.name);
    ac->failing = true;
    return false;
  }
  ac->failing = false;

  spinlock_acquire_save(&psy_lock, &flags);
  ac->snap.valid = true;
  ac->snap.online = online != 0;
  spinlock_release_restore(&psy_lock, flags);

  if (!old.valid || old.online != (online != 0))
    kprintf("[ACPI] AC adapter %s: %s\n", old.name,
            online ? "online" : "offline");
  return true;
}

/* ---- sysfs --------------------------------------------------------------- */

static int psy_attr_show(void *ctx, char *buf, unsigned int size) {
  struct psy_attr *attr = ctx;
  struct acpi_battery_snapshot snap;
  uint64_t flags;
  spinlock_acquire_save(&psy_lock, &flags);
  snap = attr->bat->snap;
  spinlock_release_restore(&psy_lock, flags);
  return psy_prop_format(&snap, attr->prop, buf, size);
}

static int psy_battery_uevent_show(void *ctx, char *buf, unsigned int size) {
  struct psy_battery *bat = ctx;
  struct acpi_battery_snapshot snap;
  uint64_t flags;
  spinlock_acquire_save(&psy_lock, &flags);
  snap = bat->snap;
  spinlock_release_restore(&psy_lock, flags);
  return psy_uevent_format(&snap, buf, size);
}

static bool psy_ac_online(struct psy_ac *ac) {
  uint64_t flags;
  spinlock_acquire_save(&psy_lock, &flags);
  bool online = ac->snap.online;
  spinlock_release_restore(&psy_lock, flags);
  return online;
}

static int psy_ac_type_show(void *ctx, char *buf, unsigned int size) {
  (void)ctx;
  return snprintf(buf, size, "Mains\n");
}

static int psy_ac_online_show(void *ctx, char *buf, unsigned int size) {
  return snprintf(buf, size, "%d\n", psy_ac_online(ctx) ? 1 : 0);
}

static int psy_ac_uevent_show(void *ctx, char *buf, unsigned int size) {
  struct psy_ac *ac = ctx;
  return snprintf(buf, size,
                  "POWER_SUPPLY_NAME=%s\nPOWER_SUPPLY_TYPE=Mains\n"
                  "POWER_SUPPLY_ONLINE=%d\n",
                  ac->snap.name, psy_ac_online(ac) ? 1 : 0);
}

/* A file appears once its value is first known, and then stays: removing it
 * could free it under a reader. If the value is lost, reads give ENODATA. */
static void psy_battery_files(struct psy_battery *bat) {
  char value[64];
  for (uint32_t p = 0; p < PSY_PROP_COUNT; p++) {
    if ((bat->files & (1u << p)) ||
        psy_prop_format(&bat->snap, (enum psy_prop)p, value, sizeof(value)) < 0)
      continue;
    bat->attrs[p] = (struct psy_attr){.bat = bat, .prop = (enum psy_prop)p};
    if (!asc_sysfs_attr_file(bat->dir, psy_prop_names[p], 0444, &bat->attrs[p],
                             psy_attr_show, NULL, NULL))
      bat->files |= 1u << p;
  }
}

static void psy_sync_battery(struct psy_battery *bat) {
  const struct acpi_battery_snapshot *now = &bat->snap;

  if (!now->probed)
    return;
  if (!now->present) {
    if (bat->linked) {
      sysfs_uevent_emit(bat->dir, "remove");
      sysfs_virtual_device_link(psy_class_dir, "power_supply", now->name,
                                false);
      bat->linked = false;
    }
    return;
  }
  if (!bat->dir) {
    bat->dir = sysfs_virtual_device_dir("power_supply", now->name);
    if (!bat->dir)
      return;
    (void)sysfs_uevent_file(bat->dir, bat, psy_battery_uevent_show);
  }
  psy_battery_files(bat);
  if (!bat->linked) {
    sysfs_virtual_device_link(psy_class_dir, "power_supply", now->name, true);
    bat->linked = true;
    bat->sent = *now;
    sysfs_uevent_emit(bat->dir, "add");
    return;
  }
  /* Rate and voltage move constantly; userspace polls for those. */
  if (bat->sent.state.status != now->state.status ||
      bat->sent.state.percent != now->state.percent ||
      bat->sent.state.critical != now->state.critical ||
      memcmp(&bat->sent.info, &now->info, sizeof(now->info)) != 0) {
    bat->sent = *now;
    sysfs_uevent_emit(bat->dir, "change");
  }
}

static void psy_sync_ac(struct psy_ac *ac) {
  if (!ac->snap.valid)
    return;
  if (!ac->linked) {
    ac->dir = sysfs_virtual_device_dir("power_supply", ac->snap.name);
    if (!ac->dir)
      return;
    (void)asc_sysfs_attr_file(ac->dir, "type", 0444, ac, psy_ac_type_show,
                              NULL, NULL);
    (void)asc_sysfs_attr_file(ac->dir, "online", 0444, ac, psy_ac_online_show,
                              NULL, NULL);
    (void)sysfs_uevent_file(ac->dir, ac, psy_ac_uevent_show);
    sysfs_virtual_device_link(psy_class_dir, "power_supply", ac->snap.name,
                              true);
    ac->linked = true;
    ac->sent_online = ac->snap.online;
    sysfs_uevent_emit(ac->dir, "add");
  } else if (ac->sent_online != ac->snap.online) {
    ac->sent_online = ac->snap.online;
    sysfs_uevent_emit(ac->dir, "change");
  }
}

static void psy_main(void) {
  uint32_t retry_ms = PSY_RETRY_MIN_MS;
  for (;;) {
    bool ok = true;
    uint32_t wait_ms = PSY_REFRESH_MS;

    /* Cleared first, so a Notify from here on causes another pass. */
    __atomic_store_n(&psy_wake_pending, 0, __ATOMIC_SEQ_CST);
    for (uint32_t i = 0; i < psy_ac_count; i++)
      ok &= psy_refresh_ac(&psy_acs[i]);
    if (linuxkpi_power_source_refreshed)
      linuxkpi_power_source_refreshed();
    for (uint32_t i = 0; i < psy_battery_count; i++)
      ok &= psy_refresh_battery(&psy_batteries[i]);
    if (__atomic_load_n(&psy_sysfs_ready, __ATOMIC_ACQUIRE)) {
      for (uint32_t i = 0; i < psy_ac_count; i++)
        psy_sync_ac(&psy_acs[i]);
      for (uint32_t i = 0; i < psy_battery_count; i++)
        psy_sync_battery(&psy_batteries[i]);
    }

    if (ok) {
      retry_ms = PSY_RETRY_MIN_MS;
    } else {
      wait_ms = retry_ms;
      retry_ms = retry_ms * 2 < PSY_REFRESH_MS ? retry_ms * 2 : PSY_REFRESH_MS;
    }
    (void)uacpi_kernel_wait_for_semaphore(psy_wake_sem, (uacpi_u16)wait_ms);
  }
}

/* ---- Notify -------------------------------------------------------------- */

static void psy_wake(void) {
  /* One unit at most, however many notifications arrive before kpower runs. */
  if (!__atomic_exchange_n(&psy_wake_pending, 1, __ATOMIC_SEQ_CST))
    uacpi_kernel_signal_semaphore(psy_wake_sem);
}

static uacpi_status psy_battery_notify(uacpi_handle ctx,
                                       uacpi_namespace_node *node,
                                       uacpi_u64 value) {
  struct psy_battery *bat = ctx;
  (void)node;
  /* 0x80 is a _BST change. Anything else (0x81 information change, 0/1 bus
   * and device check) can mean a different battery. */
  if (value != 0x80)
    __atomic_store_n(&bat->info_stale, 1, __ATOMIC_RELEASE);
  psy_wake();
  return UACPI_STATUS_OK;
}

static uacpi_status psy_ac_notify(uacpi_handle ctx, uacpi_namespace_node *node,
                                  uacpi_u64 value) {
  (void)ctx;
  (void)node;
  (void)value;
  psy_wake();
  return UACPI_STATUS_OK;
}

/* ---- init ---------------------------------------------------------------- */

static void psy_node_name(uacpi_namespace_node *node, char out[8]) {
  uacpi_object_name name = uacpi_namespace_node_name(node);
  uint32_t dup = 0;
  memset(out, 0, 8);
  memcpy(out, name.text, 4);
  /* AML names are only unique per scope; sysfs names must be unique. */
  for (uint32_t i = 0; i < psy_battery_count; i++)
    dup += psy_batteries[i].snap.name != out &&
           !strncmp(psy_batteries[i].snap.name, name.text, 4);
  for (uint32_t i = 0; i < psy_ac_count; i++)
    dup += psy_acs[i].snap.name != out &&
           !strncmp(psy_acs[i].snap.name, name.text, 4);
  if (dup) {
    out[4] = '-';
    out[5] = (char)('0' + dup);
  }
}

static uacpi_iteration_decision psy_find_cb(void *user,
                                            uacpi_namespace_node *node,
                                            uacpi_u32 depth) {
  static const uacpi_char *const battery_ids[] = {"PNP0C0A", UACPI_NULL};
  static const uacpi_char *const ac_ids[] = {"ACPI0003", UACPI_NULL};
  (void)user;
  (void)depth;

  if (uacpi_device_matches_pnp_id(node, battery_ids)) {
    /* An absent device now can still be a battery bay: keep it. */
    if (psy_battery_count < ACPI_BATTERY_MAX) {
      struct psy_battery *bat = &psy_batteries[psy_battery_count++];
      bat->node = node;
      bat->snap.state.percent = -1;
      psy_node_name(node, bat->snap.name);
    }
  } else if (uacpi_device_matches_pnp_id(node, ac_ids)) {
    if (psy_ac_count < ACPI_AC_MAX && (psy_sta(node) & PSY_STA_PRESENT)) {
      struct psy_ac *ac = &psy_acs[psy_ac_count++];
      ac->node = node;
      psy_node_name(node, ac->snap.name);
    }
  }
  return UACPI_ITERATION_DECISION_CONTINUE;
}

void acpi_power_supply_init(void) {
  struct thread *t;

  if (psy_initialized)
    return;
  psy_initialized = true;
  spinlock_init(&psy_lock);

  (void)uacpi_namespace_for_each_child(uacpi_namespace_root(), psy_find_cb,
                                       NULL, UACPI_OBJECT_DEVICE_BIT,
                                       UACPI_MAX_DEPTH_ANY, NULL);
  kprintf("[ACPI] power supplies: %u battery device(s), %u AC adapter(s)\n",
          psy_battery_count, psy_ac_count);
  if (!psy_battery_count && !psy_ac_count)
    return;

  psy_wake_sem = uacpi_kernel_create_semaphore(0);
  /* Like kacpid, keep AML evaluation on the BSP. */
  t = psy_wake_sem ? sched_create_kernel_thread(psy_main, cpu_get_bsp(), false)
                   : NULL;
  if (!t) {
    kprintf("[ACPI] cannot start kpower; no battery or AC state\n");
    return;
  }

  for (uint32_t i = 0; i < psy_battery_count; i++)
    if (uacpi_install_notify_handler(psy_batteries[i].node, psy_battery_notify,
                                     &psy_batteries[i]) != UACPI_STATUS_OK)
      kprintf("[ACPI] battery %s: no Notify handler; polling only\n",
              psy_batteries[i].snap.name);
  for (uint32_t i = 0; i < psy_ac_count; i++)
    if (uacpi_install_notify_handler(psy_acs[i].node, psy_ac_notify,
                                     &psy_acs[i]) != UACPI_STATUS_OK)
      kprintf("[ACPI] AC adapter %s: no Notify handler; polling only\n",
              psy_acs[i].snap.name);

  strcpy(t->comm, "kpower");
  sched_enqueue_thread(t, cpu_get_bsp());
}

void acpi_power_supply_publish_sysfs(void) {
  if (!psy_wake_sem)
    return;
  psy_class_dir = asc_sysfs_class_dir("power_supply");
  if (!psy_class_dir)
    return;
  __atomic_store_n(&psy_sysfs_ready, true, __ATOMIC_RELEASE);
  psy_wake();
}

/* ---- snapshots ----------------------------------------------------------- */

bool acpi_battery_get(uint32_t index, struct acpi_battery_snapshot *out) {
  uint64_t flags;
  if (!out || index >= psy_battery_count)
    return false;
  spinlock_acquire_save(&psy_lock, &flags);
  *out = psy_batteries[index].snap;
  spinlock_release_restore(&psy_lock, flags);
  return true;
}

bool acpi_ac_get(uint32_t index, struct acpi_ac_snapshot *out) {
  uint64_t flags;
  if (!out || index >= psy_ac_count)
    return false;
  spinlock_acquire_save(&psy_lock, &flags);
  *out = psy_acs[index].snap;
  spinlock_release_restore(&psy_lock, flags);
  return true;
}

int acpi_power_system_supplied(void) {
  bool battery = false, supplied = false;
  uint64_t flags;
  if (!psy_initialized)
    return 1;
  spinlock_acquire_save(&psy_lock, &flags);
  for (uint32_t i = 0; i < psy_ac_count; i++)
    supplied |= !psy_acs[i].snap.valid || psy_acs[i].snap.online;
  for (uint32_t i = 0; i < psy_battery_count; i++)
    battery |= psy_batteries[i].snap.present;
  spinlock_release_restore(&psy_lock, flags);
  return supplied || (!psy_ac_count && !battery);
}
