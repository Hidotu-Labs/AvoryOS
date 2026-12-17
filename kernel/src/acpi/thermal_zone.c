/* ACPI thermal zones: reporting plus _CRT critical shutdown. See
 * thermal_zone.h.
 *
 * Enumeration prefers genuine ThermalZoneOp objects (typed
 * UACPI_OBJECT_THERMAL_ZONE by uACPI). Some firmwares instead define
 * zones as plain Device objects under \_TZ_ with a _TMP child, so when
 * the canonical pass finds nothing we fall back to devices under the
 * predefined \_TZ_ namespace that have _TMP, and finally to any device
 * in the namespace with _TMP. Zones that fail _STA or whose _TMP
 * cannot be evaluated/sanity-checked at probe time are skipped and
 * logged rather than published as broken sysfs entries.
 *
 * Temperatures are cached by a poll thread ("ktherm") at the fastest
 * zone's _TSP sampling period (default 1 s), woken early by
 * Notify(0x80). Sysfs reads only touch the cache. */

#include <ascension/acpi/thermal_zone.h>

#include <ascension/acpi/acpi.h>

#include <uacpi/kernel_api.h>
#include <uacpi/namespace.h>
#include <uacpi/notify.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

#include <ascension/sched/sched.h>
#include <linuxkpi/native_sysfs.h>

#include "lib/kprintf.h"
#include "lib/string.h"
#include "smp/smp.h"

#define ACPI_TZ_MAX_ZONES 16
#define ACPI_TZ_MAX_TRIPS 12 /* _CRT + _PSV + _AC0.._AC9 */
#define ACPI_TZ_DEFAULT_POLL_MS 1000u
#define ACPI_TZ_MIN_POLL_MS 100u
#define ACPI_TZ_MAX_POLL_MS 10000u
/* _TMP and trip objects are in tenths of a Kelvin. 50 K..600 K is
 * generous and rejects the 0 / 0xFFFFFFFF garbage some firmwares
 * return for an unpopulated sensor. */
#define ACPI_TZ_MIN_TENTHS_KELVIN 500u
#define ACPI_TZ_MAX_TENTHS_KELVIN 6000u
/* Consecutive at/above-_CRT polls required before shutting down.
 * One spike (quirky EC, transient sensor garbage) must not power the
 * machine off; at the default 1 s _TSP this is ~3 s of sustained
 * critical temperature. */
#define ACPI_TZ_CRIT_STREAK_MAX 3u

struct acpi_tz_trip {
  int32_t temp_mc;      /* millidegrees Celsius */
  const char *type;     /* "critical", "passive", "active" */
};

struct acpi_thermal_zone {
  uacpi_namespace_node *node;
  char name[8];     /* AML segment, e.g. "TZ0", space/NUL trimmed */
  volatile int32_t temp_mc;
  volatile int temp_valid;
  uint32_t poll_ms; /* _TSP, clamped */
  uint32_t trip_count;
  struct acpi_tz_trip trips[ACPI_TZ_MAX_TRIPS];
  int32_t crit_mc;     /* _CRT in millidegrees C, valid if has_crit */
  bool has_crit;
  uint32_t crit_streak; /* poll-thread owned: consecutive >= _CRT polls */
};

#define ACPI_CDEV_MAX 16
#define ACPI_FAN_MAX_LEVELS 16

/* A fan cooling device discovered via a zone's _ALx packages.
 * Read-only for now: cur_state tracks the firmware's own fan level
 * from _FST; writing _FSL lands with the governor. */
struct acpi_cooling_device {
  uacpi_namespace_node *node;
  char name[8]; /* AML segment, e.g. "FAN0" */
  uint32_t max_state;
  volatile int32_t cur_state;
  /* _FPS speeds (percent), ascending. level_count == 0 means the
   * firmware exposes no discrete levels and states are raw percents
   * 0..100. */
  uint8_t level_pct[ACPI_FAN_MAX_LEVELS];
  uint32_t level_count;
};

static struct acpi_thermal_zone tz_zones[ACPI_TZ_MAX_ZONES];
static uint32_t tz_zone_count;
static struct acpi_cooling_device tz_cdevs[ACPI_CDEV_MAX];
static uint32_t tz_cdev_count;
/* Processor nodes seen in _ALx (unsupported for now), to log once. */
static uacpi_namespace_node *tz_cdev_skipped[ACPI_CDEV_MAX];
static uint32_t tz_cdev_skipped_count;
static bool tz_initialized;
static bool tz_published;
static uacpi_handle tz_wake_sem; /* signalled by Notify(0x80) / poll */

static void tz_node_name(uacpi_namespace_node *node, char *out, size_t out_size) {
  uacpi_object_name name = uacpi_namespace_node_name(node);
  size_t len = 0;

  while (len < 4 && len + 1 < out_size && name.text[len] != '\0')
    out[len] = name.text[len], len++;
  while (len > 0 && out[len - 1] == ' ')
    len--;
  out[len] = '\0';
  if (!len)
    strncpy(out, "tz", out_size - 1);
}

/* Evaluate an integer temperature object (_TMP, a trip, ...) in
 * tenths of a Kelvin and convert to millidegrees Celsius. Handles
 * both methods and plain integer objects. */
static bool tz_eval_temp_mc(uacpi_namespace_node *node, const char *path,
                            int32_t *out_mc, uacpi_status *out_status) {
  uacpi_u64 value_k10;
  uacpi_status st = uacpi_eval_simple_integer(node, path, &value_k10);

  if (out_status)
    *out_status = st;
  if (st != UACPI_STATUS_OK)
    return false;
  if (value_k10 < ACPI_TZ_MIN_TENTHS_KELVIN ||
      value_k10 > ACPI_TZ_MAX_TENTHS_KELVIN)
    return false;
  *out_mc = (int32_t)(value_k10 * 100u) - 273150;
  return true;
}

static bool tz_read_temp(struct acpi_thermal_zone *zone, int32_t *out_mc) {
  return tz_eval_temp_mc(zone->node, "_TMP", out_mc, NULL);
}

/* Split millidegrees into "whole.frac" parts for %d.%03d logging,
 * sign included in whole (e.g. -1500 -> -1, 500 -> "-1.500"). */
static void tz_temp_parts(int32_t mc, int *whole, int *frac) {
  *whole = mc / 1000;
  *frac = mc < 0 ? -(mc % 1000) : (mc % 1000);
}

static void tz_refresh(struct acpi_thermal_zone *zone) {
  int32_t mc;

  /* A transient EC failure keeps the last good reading instead of
   * making the zone flicker in userspace. */
  if (!tz_read_temp(zone, &mc))
    return;
  __atomic_store_n(&zone->temp_mc, mc, __ATOMIC_RELEASE);
  __atomic_store_n(&zone->temp_valid, 1, __ATOMIC_RELEASE);

  /* _CRT enforcement: sustained at/above the critical trip means
   * firmware cooling has failed (the EC fan curve is autonomous);
   * power off before silicon does. The streak guard means one
   * spurious sample never trips it. */
  if (!zone->has_crit)
    return;
  if (mc < zone->crit_mc) {
    zone->crit_streak = 0;
    return;
  }
  if (++zone->crit_streak >= ACPI_TZ_CRIT_STREAK_MAX) {
    int whole, frac, cwhole, cfrac;
    tz_temp_parts(mc, &whole, &frac);
    tz_temp_parts(zone->crit_mc, &cwhole, &cfrac);
    kprintf("[CRITICAL] thermal zone %s: %d.%03d C at/above _CRT "
            "%d.%03d C for %u polls; shutting down\n",
            zone->name, whole, frac, cwhole, cfrac, zone->crit_streak);
    acpi_poweroff();
    /* acpi_poweroff() never returns; if it somehow does, do not race
     * the next poll into calling it again in a tight loop. */
    zone->crit_streak = 0;
    return;
  }
  if (zone->crit_streak == 1) {
    int whole, frac, cwhole, cfrac;
    tz_temp_parts(mc, &whole, &frac);
    tz_temp_parts(zone->crit_mc, &cwhole, &cfrac);
    kprintf("[WARN] thermal zone %s: %d.%03d C at/above _CRT %d.%03d C\n",
            zone->name, whole, frac, cwhole, cfrac);
  }
}

/* ---- enumeration -------------------------------------------------------- */

struct tz_collect {
  uacpi_namespace_node *nodes[ACPI_TZ_MAX_ZONES];
  uint32_t count;
  bool require_tmp; /* fallback passes: only zone-shaped devices */
};

static bool tz_collect_has(struct tz_collect *c, uacpi_namespace_node *node) {
  for (uint32_t i = 0; i < c->count; i++)
    if (c->nodes[i] == node)
      return true;
  return false;
}

static void tz_collect_add(struct tz_collect *c, uacpi_namespace_node *node) {
  if (c->count < ACPI_TZ_MAX_ZONES && !tz_collect_has(c, node))
    c->nodes[c->count++] = node;
}

static uacpi_iteration_decision tz_collect_cb(void *user,
                                              uacpi_namespace_node *node,
                                              uacpi_u32 depth) {
  struct tz_collect *c = user;
  (void)depth;
  if (c->require_tmp) {
    uacpi_namespace_node *tmp;
    if (uacpi_namespace_node_find(node, "_TMP", &tmp) != UACPI_STATUS_OK)
      return UACPI_ITERATION_DECISION_CONTINUE;
  }
  tz_collect_add(c, node);
  return UACPI_ITERATION_DECISION_CONTINUE;
}

static void tz_enumerate(struct tz_collect *c) {
  uacpi_namespace_node *tz_root;

  /* Canonical: ThermalZoneOp objects anywhere in the namespace. */
  c->require_tmp = false;
  (void)uacpi_namespace_for_each_child(uacpi_namespace_root(), tz_collect_cb,
                                       NULL, UACPI_OBJECT_THERMAL_ZONE_BIT,
                                       UACPI_MAX_DEPTH_ANY, c);
  if (c->count)
    return;

  /* Fallback 1: plain devices directly under \_TZ_ with a _TMP. */
  c->require_tmp = true;
  tz_root = uacpi_namespace_get_predefined(UACPI_PREDEFINED_NAMESPACE_TZ);
  if (tz_root)
    (void)uacpi_namespace_for_each_child(
        tz_root, tz_collect_cb, NULL,
        UACPI_OBJECT_DEVICE_BIT | UACPI_OBJECT_THERMAL_ZONE_BIT, 1, c);
  if (c->count)
    return;

  /* Fallback 2: any device with a _TMP child. _TMP is specific
   * enough to thermal zones that false positives are unlikely. */
  (void)uacpi_namespace_for_each_child(uacpi_namespace_root(), tz_collect_cb,
                                       NULL, UACPI_OBJECT_DEVICE_BIT,
                                       UACPI_MAX_DEPTH_ANY, c);
}

/* ---- probe -------------------------------------------------------------- */

static uacpi_status tz_notify(uacpi_handle ctx, uacpi_namespace_node *node,
                              uacpi_u64 value) {
  (void)ctx;
  (void)node;
  /* 0x80: temperature changed (ACPI 6.6 section 5.6.5). Wake the
   * poller to re-read now instead of at the next _TSP tick; nothing
   * more is done in handler context. */
  if (value == 0x80 && tz_wake_sem)
    uacpi_kernel_signal_semaphore(tz_wake_sem);
  return UACPI_STATUS_OK;
}

static void tz_add_trip(struct acpi_thermal_zone *zone, const char *path,
                        const char *type) {
  int32_t mc;
  uacpi_status st;

  if (zone->trip_count >= ACPI_TZ_MAX_TRIPS)
    return;
  if (!tz_eval_temp_mc(zone->node, path, &mc, &st)) {
    if (st != UACPI_STATUS_NOT_FOUND)
      kprintf("[ACPI] thermal zone %s: %s unreadable (%s)\n", zone->name,
              path, uacpi_status_to_string(st));
    return;
  }
  zone->trips[zone->trip_count].temp_mc = mc;
  zone->trips[zone->trip_count].type = type;
  zone->trip_count++;
}

/* ---- cooling devices (_ALx discovery, read-only) ------------------------ */

/* Evaluate _FST (package {trip temp, fan speed percent}) and return
 * the fan speed percent. */
static bool tz_fan_read_pct(uacpi_namespace_node *node, uint32_t *out_pct) {
  uacpi_object *pkg = NULL;
  uacpi_object_array arr;
  uacpi_u64 pct;
  bool ok = false;

  if (uacpi_eval_simple_package(node, "_FST", &pkg) != UACPI_STATUS_OK)
    return false;
  if (uacpi_object_get_package(pkg, &arr) == UACPI_STATUS_OK &&
      arr.count >= 2 &&
      uacpi_object_get_integer(arr.objects[1], &pct) == UACPI_STATUS_OK &&
      pct <= 100) {
    *out_pct = (uint32_t)pct;
    ok = true;
  }
  uacpi_object_unref(pkg);
  return ok;
}

static int32_t tz_fan_state_from_pct(struct acpi_cooling_device *cdev,
                                     uint32_t pct) {
  uint32_t state = 0;

  if (!cdev->level_count)
    return (int32_t)pct;
  for (uint32_t i = 0; i < cdev->level_count; i++)
    if ((uint32_t)cdev->level_pct[i] <= pct)
      state = i;
  return (int32_t)state;
}

static void tz_refresh_cooling(struct acpi_cooling_device *cdev) {
  uint32_t pct;

  if (tz_fan_read_pct(cdev->node, &pct))
    __atomic_store_n(&cdev->cur_state,
                     tz_fan_state_from_pct(cdev, pct), __ATOMIC_RELEASE);
}

static bool tz_cdev_seen(uacpi_namespace_node *node) {
  for (uint32_t i = 0; i < tz_cdev_count; i++)
    if (tz_cdevs[i].node == node)
      return true;
  return false;
}

static bool tz_cdev_skipped_seen(uacpi_namespace_node *node) {
  for (uint32_t i = 0; i < tz_cdev_skipped_count; i++)
    if (tz_cdev_skipped[i] == node)
      return true;
  return false;
}

/* Probe one fan device node into cdev. _FPS is optional (discrete
 * levels); _FST is required (current state). */
static bool tz_probe_fan(uacpi_namespace_node *node,
                         struct acpi_cooling_device *cdev) {
  uacpi_object *pkg = NULL;
  uacpi_object_array arr;
  uacpi_u32 sta;
  uacpi_status st;
  uint32_t pct;

  memset(cdev, 0, sizeof(*cdev));
  cdev->node = node;
  tz_node_name(node, cdev->name, sizeof(cdev->name));
  cdev->max_state = 100;

  if (uacpi_eval_sta(node, &sta) == UACPI_STATUS_OK && !(sta & 0x1)) {
    kprintf("[ACPI] fan %s: _STA=0x%x, not present\n", cdev->name, sta);
    return false;
  }

  /* _FPS: package of {trip temp, speed percent} pairs. */
  st = uacpi_eval_simple_package(node, "_FPS", &pkg);
  if (st == UACPI_STATUS_OK) {
    if (uacpi_object_get_package(pkg, &arr) == UACPI_STATUS_OK &&
        arr.count >= 2 && !(arr.count & 1)) {
      uint32_t levels = arr.count / 2;
      bool valid = levels <= ACPI_FAN_MAX_LEVELS;
      uint8_t speeds[ACPI_FAN_MAX_LEVELS];

      for (uint32_t i = 0; valid && i < levels; i++) {
        uacpi_u64 v;
        if (uacpi_object_get_integer(arr.objects[i * 2 + 1], &v) !=
                UACPI_STATUS_OK ||
            v > 100)
          valid = false;
        else
          speeds[i] = (uint8_t)v;
      }
      if (valid) {
        memcpy(cdev->level_pct, speeds, levels);
        cdev->level_count = levels;
        cdev->max_state = levels - 1;
      } else {
        kprintf("[ACPI] fan %s: malformed _FPS, using percent states\n",
                cdev->name);
      }
    }
    uacpi_object_unref(pkg);
    pkg = NULL;
  } else if (st != UACPI_STATUS_NOT_FOUND) {
    kprintf("[ACPI] fan %s: _FPS failed (%s), using percent states\n",
            cdev->name, uacpi_status_to_string(st));
  }

  if (!tz_fan_read_pct(node, &pct)) {
    kprintf("[ACPI] fan %s: _FST unreadable, skipping\n", cdev->name);
    return false;
  }
  cdev->cur_state = tz_fan_state_from_pct(cdev, pct);
  kprintf("[ACPI] fan %s: %u%% (state %d/%u)\n", cdev->name, pct,
          cdev->cur_state, cdev->max_state);
  return true;
}

/* Discover cooling devices linked from this zone's _AL0.._AL9
 * packages. Package elements are namepaths (uACPI stores device
 * references in packages as resolvable path strings); resolve each
 * against the zone scope. Fans are registered globally (deduped by
 * node across zones/trips); processor objects are logged and
 * skipped until passive throttling exists. */
static void tz_discover_cooling(struct acpi_thermal_zone *zone) {
  for (int i = 0; i < 10; i++) {
    char path[5] = {'_', 'A', 'L', (char)('0' + i), '\0'};
    uacpi_object *pkg = NULL;
    uacpi_object_array arr;
    uacpi_status st = uacpi_eval_simple_package(zone->node, path, &pkg);

    if (st == UACPI_STATUS_NOT_FOUND)
      continue;
    if (st != UACPI_STATUS_OK) {
      kprintf("[ACPI] thermal zone %s: %s failed (%s)\n", zone->name, path,
              uacpi_status_to_string(st));
      continue;
    }
    if (uacpi_object_get_package(pkg, &arr) != UACPI_STATUS_OK) {
      kprintf("[ACPI] thermal zone %s: %s is not a package\n", zone->name,
              path);
      uacpi_object_unref(pkg);
      continue;
    }
    for (uint32_t e = 0; e < arr.count; e++) {
      uacpi_namespace_node *target = NULL;
      uacpi_object_type type;

      if (tz_cdev_count >= ACPI_CDEV_MAX)
        break;
      if (!uacpi_object_is_aml_namepath(arr.objects[e]) ||
          uacpi_object_resolve_as_aml_namepath(arr.objects[e], zone->node,
                                               &target) != UACPI_STATUS_OK ||
          !target)
        continue;
      if (tz_cdev_seen(target) || tz_cdev_skipped_seen(target))
        continue;
      if (uacpi_namespace_node_type(target, &type) != UACPI_STATUS_OK)
        continue;
      if (type == UACPI_OBJECT_PROCESSOR) {
        char name[8];
        tz_node_name(target, name, sizeof(name));
        if (tz_cdev_skipped_count < ACPI_CDEV_MAX)
          tz_cdev_skipped[tz_cdev_skipped_count++] = target;
        kprintf("[ACPI] thermal zone %s: %s processor cooling device %s "
                "not supported yet\n",
                zone->name, path, name);
      } else if (type == UACPI_OBJECT_DEVICE) {
        if (tz_probe_fan(target, &tz_cdevs[tz_cdev_count]))
          tz_cdev_count++;
      }
    }
    uacpi_object_unref(pkg);
  }
}

static bool tz_probe_zone(uacpi_namespace_node *node,
                          struct acpi_thermal_zone *zone) {
  uacpi_u32 sta;
  uacpi_status st;
  int32_t mc;
  uacpi_u64 tsp_tenths;

  memset(zone, 0, sizeof(*zone));
  zone->node = node;
  tz_node_name(node, zone->name, sizeof(zone->name));
  zone->poll_ms = ACPI_TZ_DEFAULT_POLL_MS;

  /* Absent _STA means present (uacpi_eval_sta fills in all-ones). */
  if (uacpi_eval_sta(node, &sta) == UACPI_STATUS_OK && !(sta & 0x1)) {
    kprintf("[ACPI] thermal zone %s: _STA=0x%x, not present\n", zone->name,
            sta);
    return false;
  }

  if (!tz_eval_temp_mc(node, "_TMP", &mc, &st)) {
    kprintf("[ACPI] thermal zone %s: _TMP failed (%s)\n", zone->name,
            uacpi_status_to_string(st));
    return false;
  }
  zone->temp_mc = mc;
  zone->temp_valid = 1;

  tz_add_trip(zone, "_CRT", "critical");
  tz_add_trip(zone, "_PSV", "passive");
  for (int i = 0; i < 10; i++) {
    char path[5] = {'_', 'A', 'C', (char)('0' + i), '\0'};
    tz_add_trip(zone, path, "active");
  }
  for (uint32_t t = 0; t < zone->trip_count; t++) {
    if (!strcmp(zone->trips[t].type, "critical")) {
      zone->crit_mc = zone->trips[t].temp_mc;
      zone->has_crit = true;
    }
  }
  tz_discover_cooling(zone);

  if (uacpi_eval_simple_integer(node, "_TSP", &tsp_tenths) ==
          UACPI_STATUS_OK &&
      tsp_tenths != 0) {
    uint64_t ms = tsp_tenths * 100u;
    if (ms < ACPI_TZ_MIN_POLL_MS)
      ms = ACPI_TZ_MIN_POLL_MS;
    if (ms > ACPI_TZ_MAX_POLL_MS)
      ms = ACPI_TZ_MAX_POLL_MS;
    zone->poll_ms = (uint32_t)ms;
  }
  /* _TC1/_TC2 (derivative/proportional coefficients) are only
   * meaningful to a trip-point governor, which we do not implement. */

  st = uacpi_install_notify_handler(node, tz_notify, zone);
  if (st != UACPI_STATUS_OK)
    kprintf("[ACPI] thermal zone %s: Notify handler failed (%s); "
            "polling only\n",
            zone->name, uacpi_status_to_string(st));

  {
    int whole, frac;
    tz_temp_parts(mc, &whole, &frac);
    kprintf("[ACPI] thermal zone %s: %d.%03d C, %u trip(s)\n", zone->name,
            whole, frac, zone->trip_count);
  }
  if (zone->has_crit && mc >= zone->crit_mc) {
    int whole, frac, cwhole, cfrac;
    tz_temp_parts(mc, &whole, &frac);
    tz_temp_parts(zone->crit_mc, &cwhole, &cfrac);
    kprintf("[WARN] thermal zone %s: already at/above _CRT "
            "(%d.%03d C >= %d.%03d C) at probe\n",
            zone->name, whole, frac, cwhole, cfrac);
  }
  return true;
}

/* ---- polling ------------------------------------------------------------ */

static void tz_poll_main(void) {
  for (;;) {
    uint32_t interval_ms = ACPI_TZ_MAX_POLL_MS;

    for (uint32_t i = 0; i < tz_zone_count; i++) {
      tz_refresh(&tz_zones[i]);
      if (tz_zones[i].poll_ms < interval_ms)
        interval_ms = tz_zones[i].poll_ms;
    }
    for (uint32_t i = 0; i < tz_cdev_count; i++)
      tz_refresh_cooling(&tz_cdevs[i]);
    if (tz_wake_sem)
      (void)uacpi_kernel_wait_for_semaphore(tz_wake_sem,
                                            (uacpi_u16)interval_ms);
  }
}

/* ---- init --------------------------------------------------------------- */

void acpi_thermal_init(void) {
  struct tz_collect found = {0};
  struct thread *t;

  if (tz_initialized)
    return;
  tz_initialized = true;

  tz_enumerate(&found);
  for (uint32_t i = 0; i < found.count && tz_zone_count < ACPI_TZ_MAX_ZONES;
       i++) {
    if (tz_probe_zone(found.nodes[i], &tz_zones[tz_zone_count]))
      tz_zone_count++;
  }
  if (!tz_zone_count) {
    kprintf("[ACPI] no thermal zones found\n");
    return;
  }

  tz_wake_sem = uacpi_kernel_create_semaphore(0);
  if (!tz_wake_sem)
    kprintf("[ACPI] thermal poll wake semaphore unavailable; "
            "Notify will not wake the poller\n");

  /* Like kacpid, keep AML evaluation on the BSP. */
  t = sched_create_kernel_thread(tz_poll_main, cpu_get_bsp(), false);
  if (!t) {
    kprintf("[ACPI] cannot start ktherm; temperatures stay at probe "
            "values\n");
    return;
  }
  strcpy(t->comm, "ktherm");
  sched_enqueue_thread(t, cpu_get_bsp());
}

/* ---- sysfs -------------------------------------------------------------- */

static int tz_type_show(void *ctx, char *buf, unsigned int size) {
  struct acpi_thermal_zone *zone = ctx;
  return snprintf(buf, size, "%s\n", zone->name);
}

static int tz_temp_show(void *ctx, char *buf, unsigned int size) {
  struct acpi_thermal_zone *zone = ctx;
  int32_t mc = __atomic_load_n(&zone->temp_mc, __ATOMIC_ACQUIRE);

  if (!__atomic_load_n(&zone->temp_valid, __ATOMIC_ACQUIRE))
    return -5; /* EIO: no successful _TMP read yet */
  return snprintf(buf, size, "%d\n", mc);
}

static int tz_trip_temp_show(void *ctx, char *buf, unsigned int size) {
  struct acpi_tz_trip *trip = ctx;
  return snprintf(buf, size, "%d\n", trip->temp_mc);
}

static int tz_trip_type_show(void *ctx, char *buf, unsigned int size) {
  struct acpi_tz_trip *trip = ctx;
  return snprintf(buf, size, "%s\n", trip->type);
}

/* No writable mode yet: zones are always enabled. A store callback
 * lands with trip enforcement. */
static int tz_mode_show(void *ctx, char *buf, unsigned int size) {
  (void)ctx;
  return snprintf(buf, size, "enabled\n");
}

/* ACPI trips carry no hysteresis; report 0 as Linux does. */
static int tz_trip_hyst_show(void *ctx, char *buf, unsigned int size) {
  (void)ctx;
  return snprintf(buf, size, "0\n");
}

static int tz_uevent_show(void *ctx, char *buf, unsigned int size) {
  struct acpi_thermal_zone *zone = ctx;
  return snprintf(buf, size, "SUBSYSTEM=thermal\nNAME=%s\n", zone->name);
}

/* udev coldplug writes "add"/"change" to uevent files; accept and
 * ignore (we emit no asynchronous uevents) instead of returning a
 * 0-length write, which userspace reports as ENOSPC. */
static int tz_uevent_store(void *ctx, const char *buf, unsigned int size) {
  (void)ctx;
  (void)buf;
  return (int)size;
}

static int tz_hwmon_name_show(void *ctx, char *buf, unsigned int size) {
  (void)ctx;
  return snprintf(buf, size, "acpitz\n");
}

static int tz_hwmon_uevent_show(void *ctx, char *buf, unsigned int size) {
  (void)ctx;
  return snprintf(buf, size, "SUBSYSTEM=hwmon\n");
}

/* Bridge the zones into /sys/class/hwmon as an "acpitz" device, the
 * way Linux's ACPI thermal driver does. lm-sensors and much of the
 * desktop sensor stack discover temperatures here rather than under
 * /sys/class/thermal. tempN_input is the cached zone temperature
 * (tz_temp_show), tempN_label the AML segment name, tempN_crit the
 * _CRT trip and tempN_max the _PSV trip, when present. */
static void tz_publish_hwmon(void) {
  void *class_dir;
  void *dir;
  char dev_name[24];
  char path[48];
  char attr_name[24];
  uint32_t index;

  class_dir = asc_sysfs_class_dir("hwmon");
  if (!class_dir) {
    kprintf("[ACPI] thermal: /sys/class/hwmon unavailable, "
            "skipping hwmon bridge\n");
    return;
  }

  /* First free hwmonN slot (other sensor drivers may claim some). */
  for (index = 0; index < 32; index++) {
    snprintf(path, sizeof(path), "/sys/class/hwmon/hwmon%u", index);
    if (!asc_sysfs_dir_by_path(path))
      break;
  }
  if (index >= 32) {
    kprintf("[ACPI] thermal: no free hwmon slot, skipping hwmon bridge\n");
    return;
  }

  snprintf(dev_name, sizeof(dev_name), "hwmon%u", index);
  dir = asc_sysfs_device_dir(class_dir, dev_name);
  if (!dir) {
    kprintf("[ACPI] thermal: cannot create %s\n", dev_name);
    return;
  }
  asc_sysfs_attr_file(dir, "name", 0444, NULL, tz_hwmon_name_show, NULL,
                      NULL);
  asc_sysfs_attr_file(dir, "uevent", 0644, NULL, tz_hwmon_uevent_show,
                      tz_uevent_store, NULL);

  for (uint32_t i = 0; i < tz_zone_count; i++) {
    struct acpi_thermal_zone *zone = &tz_zones[i];
    uint32_t n = i + 1; /* hwmon numbering is 1-based */

    snprintf(attr_name, sizeof(attr_name), "temp%u_input", n);
    asc_sysfs_attr_file(dir, attr_name, 0444, zone, tz_temp_show, NULL, NULL);
    snprintf(attr_name, sizeof(attr_name), "temp%u_label", n);
    asc_sysfs_attr_file(dir, attr_name, 0444, zone, tz_type_show, NULL, NULL);
    for (uint32_t t = 0; t < zone->trip_count; t++) {
      const char *suffix = NULL;
      if (!strcmp(zone->trips[t].type, "critical"))
        suffix = "crit";
      else if (!strcmp(zone->trips[t].type, "passive"))
        suffix = "max";
      if (!suffix)
        continue;
      snprintf(attr_name, sizeof(attr_name), "temp%u_%s", n, suffix);
      asc_sysfs_attr_file(dir, attr_name, 0444, &zone->trips[t],
                          tz_trip_temp_show, NULL, NULL);
    }
  }
  kprintf("[OK] ACPI thermal: hwmon bridge %s (acpitz, %u sensor(s))\n",
          dev_name, tz_zone_count);
}

static int tz_cdev_type_show(void *ctx, char *buf, unsigned int size) {
  struct acpi_cooling_device *cdev = ctx;
  return snprintf(buf, size, "%s\n", cdev->name);
}

static int tz_cdev_cur_show(void *ctx, char *buf, unsigned int size) {
  struct acpi_cooling_device *cdev = ctx;
  return snprintf(buf, size, "%d\n",
                  __atomic_load_n(&cdev->cur_state, __ATOMIC_ACQUIRE));
}

static int tz_cdev_max_show(void *ctx, char *buf, unsigned int size) {
  struct acpi_cooling_device *cdev = ctx;
  return snprintf(buf, size, "%u\n", cdev->max_state);
}

static void tz_publish_cooling(void) {
  void *class_dir;
  char dev_name[24];

  if (!tz_cdev_count)
    return;
  class_dir = asc_sysfs_class_dir("cooling_device");
  if (!class_dir) {
    kprintf("[ACPI] thermal: /sys/class/cooling_device unavailable, "
            "not publishing cooling devices\n");
    return;
  }
  for (uint32_t i = 0; i < tz_cdev_count; i++) {
    struct acpi_cooling_device *cdev = &tz_cdevs[i];
    void *dir;

    snprintf(dev_name, sizeof(dev_name), "cooling_device%u", i);
    dir = asc_sysfs_device_dir(class_dir, dev_name);
    if (!dir) {
      kprintf("[ACPI] thermal: cannot create %s\n", dev_name);
      continue;
    }
    /* Read-only: cur_state is firmware-driven (_FST). A writable
     * cur_state via _FSL arrives with the governor. */
    asc_sysfs_attr_file(dir, "type", 0444, cdev, tz_cdev_type_show, NULL,
                        NULL);
    asc_sysfs_attr_file(dir, "cur_state", 0444, cdev, tz_cdev_cur_show, NULL,
                        NULL);
    asc_sysfs_attr_file(dir, "max_state", 0444, cdev, tz_cdev_max_show, NULL,
                        NULL);
  }
  kprintf("[OK] ACPI thermal: %u cooling device(s) published under "
          "/sys/class/cooling_device\n",
          tz_cdev_count);
}

void acpi_thermal_publish_sysfs(void) {
  void *class_dir;
  char dev_name[24];
  char attr_name[24];

  if (tz_published || !tz_zone_count)
    return;
  class_dir = asc_sysfs_class_dir("thermal");
  if (!class_dir) {
    kprintf("[ACPI] thermal: /sys/class/thermal unavailable, "
            "not publishing zones\n");
    return;
  }

  for (uint32_t i = 0; i < tz_zone_count; i++) {
    struct acpi_thermal_zone *zone = &tz_zones[i];
    void *dir;

    snprintf(dev_name, sizeof(dev_name), "thermal_zone%u", i);
    dir = asc_sysfs_device_dir(class_dir, dev_name);
    if (!dir) {
      kprintf("[ACPI] thermal: cannot create %s\n", dev_name);
      continue;
    }
    /* Trip attribute contexts point into the zone's embedded trip
     * array and the temp context at the zone itself; both are static
     * storage that outlives the sysfs tree, so no release is needed. */
    asc_sysfs_attr_file(dir, "type", 0444, zone, tz_type_show, NULL, NULL);
    asc_sysfs_attr_file(dir, "temp", 0444, zone, tz_temp_show, NULL, NULL);
    asc_sysfs_attr_file(dir, "mode", 0444, zone, tz_mode_show, NULL, NULL);
    asc_sysfs_attr_file(dir, "uevent", 0644, zone, tz_uevent_show,
                        tz_uevent_store, NULL);
    for (uint32_t t = 0; t < zone->trip_count; t++) {
      snprintf(attr_name, sizeof(attr_name), "trip_point_%u_temp", t);
      asc_sysfs_attr_file(dir, attr_name, 0444, &zone->trips[t],
                          tz_trip_temp_show, NULL, NULL);
      snprintf(attr_name, sizeof(attr_name), "trip_point_%u_type", t);
      asc_sysfs_attr_file(dir, attr_name, 0444, &zone->trips[t],
                          tz_trip_type_show, NULL, NULL);
      snprintf(attr_name, sizeof(attr_name), "trip_point_%u_hyst", t);
      asc_sysfs_attr_file(dir, attr_name, 0444, &zone->trips[t],
                          tz_trip_hyst_show, NULL, NULL);
    }
  }
  tz_publish_hwmon();
  tz_publish_cooling();
  tz_published = true;
  kprintf("[OK] ACPI thermal: %u zone(s) published under "
          "/sys/class/thermal\n",
          tz_zone_count);
}
