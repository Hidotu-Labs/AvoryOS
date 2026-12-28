/* CPU idle states.
 *
 * On known Intel models the idle loop enters C-states with MWAIT, picking the
 * depth from the next timer and the recent sleep lengths.  Everything else,
 * including any hypervisor guest, keeps using HLT.
 *
 * By default nothing deeper than C1E is used. From C3 on the whole package can
 * enter a low-power state, and i915 asks for that to be held off at times
 * (cpu_latency_qos_*, for DisplayPort AUX and vblank work). LinuxKPI stubs
 * those requests out, so C3 to C7 have to be asked for with max_cstate=N.
 * C8 and deeper are never used: they power down parts of the display path. */

#include <ascension/sched/sched.h>
#include <ascension/drivers/cpu/cpu_drivers.h>
#include <linuxkpi/native_sysfs.h>
#include "cpu_power.h"
#include "cpu_power_policy.h"
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include "../../hal/hal.h"
#include "../../lib/kprintf.h"
#include "../../lib/string.h"
#include "smp/smp.h"
#include <stddef.h>

/* Latency and residency figures are those published for Linux's intel_idle. */
static const struct cpuidle_state nehalem_states[] = {
    {"C1", 0x00, 3, 6},
    {"C1E", 0x01, 10, 20},
    {"C3", 0x10, 20, 80},
    {"C6", 0x20, 200, 800},
};
static const struct cpuidle_state snb_states[] = {
    {"C1", 0x00, 2, 2},
    {"C1E", 0x01, 10, 20},
    {"C3", 0x10, 80, 211},
    {"C6", 0x20, 104, 345},
    {"C7", 0x30, 109, 345},
};
static const struct cpuidle_state ivb_states[] = {
    {"C1", 0x00, 1, 1},
    {"C1E", 0x01, 10, 20},
    {"C3", 0x10, 59, 156},
    {"C6", 0x20, 80, 300},
    {"C7", 0x30, 87, 300},
};
static const struct cpuidle_state hsw_states[] = {
    {"C1", 0x00, 2, 2},
    {"C1E", 0x01, 10, 20},
    {"C3", 0x10, 40, 100},
    {"C6", 0x20, 133, 400},
    {"C7s", 0x32, 166, 500},
};
static const struct cpuidle_state skl_states[] = {
    {"C1", 0x00, 2, 2},
    {"C1E", 0x01, 10, 20},
    {"C3", 0x10, 70, 100},
    {"C6", 0x20, 85, 200},
    {"C7s", 0x33, 124, 800},
};
static const struct cpuidle_state adl_states[] = {
    {"C1", 0x00, 1, 1},
    {"C1E", 0x01, 2, 4},
    {"C6", 0x20, 220, 600},
};

#define DEFAULT_MAX_CSTATE 1u /* C1 and C1E */

#define TABLE(t) (t), sizeof(t) / sizeof((t)[0])
static const struct {
  uint8_t model;
  const struct cpuidle_state *states;
  uint32_t count;
} models[] = {
    {0x1E, TABLE(nehalem_states)}, {0x25, TABLE(nehalem_states)},
    {0x2A, TABLE(snb_states)},     {0x3A, TABLE(ivb_states)},
    {0x3C, TABLE(hsw_states)},     {0x45, TABLE(hsw_states)},
    {0x46, TABLE(hsw_states)},     {0x3D, TABLE(hsw_states)},
    {0x47, TABLE(hsw_states)},     {0x4E, TABLE(skl_states)},
    {0x5E, TABLE(skl_states)},     {0x8E, TABLE(skl_states)},
    {0x9E, TABLE(skl_states)},     {0xA5, TABLE(skl_states)},
    {0xA6, TABLE(skl_states)},     {0x97, TABLE(adl_states)},
    {0x9A, TABLE(adl_states)},     {0xB7, TABLE(adl_states)},
    {0xBA, TABLE(adl_states)},     {0xBF, TABLE(adl_states)},
};

struct idle_stat {
  struct idle_cpu *cpu;
  uint32_t index;
  uint64_t usage;
  uint64_t time_us;
};

struct idle_cpu {
  uint64_t monitor; /* line watched by MONITOR; nothing writes it */
  uint32_t avg_us __attribute__((aligned(64)));
  uint32_t disabled;
  struct idle_stat stat[CPUIDLE_MAX_STATES];
} __attribute__((aligned(64)));

static struct cpuidle_state states[CPUIDLE_MAX_STATES];
static uint32_t state_count;
static bool cpuidle_ready;
static struct idle_cpu idle_cpus[MAX_CPUS];

static void idle_mwait(struct idle_cpu *ic, struct cpu_info *cpu) {
  uint64_t deadline = cpu->timer_deadline_ns;
  /* The tick fired after the idle loop armed it. Sleeping now would leave this
   * CPU without a timer, so go back and let the loop arm the next one. */
  if (!deadline)
    return;
  uint64_t start = lapic_timer_get_ns();
  uint64_t next_us = deadline <= start ? 0 : (deadline - start) / 1000;
  uint32_t s = cpuidle_select(states, state_count,
                              __atomic_load_n(&ic->disabled, __ATOMIC_RELAXED),
                              cpuidle_predict_us(next_us, ic->avg_us));

  /* ECX bit 0 of MWAIT makes a pending interrupt end the sleep even though
   * interrupts are off, so the time below excludes the handler, and one that
   * arrived since the CLI cannot be missed. */
  __asm__ volatile("monitor" : : "a"(&ic->monitor), "c"(0), "d"(0));
  __asm__ volatile("mwait" : : "a"((uint32_t)states[s].hint), "c"(1)
                   : "memory");

  uint64_t slept = (lapic_timer_get_ns() - start) / 1000;
  ic->avg_us = cpuidle_avg_update(ic->avg_us, slept);
  struct idle_stat *st = &ic->stat[s];
  __atomic_store_n(&st->usage, st->usage + 1, __ATOMIC_RELAXED);
  __atomic_store_n(&st->time_us, st->time_us + slept, __ATOMIC_RELAXED);
}

void cpu_power_idle(void) {
  struct cpu_info *cpu = cpu_get_current();
  if (cpu && sched_idle_poll(cpu))
    return;
  hal_irq_disable();
  /* A wakeup made by the idle loop itself only sets need_resched, so look at
   * it once more before halting. Remote wakeups send an interrupt, which ends
   * the halt. Do not test runnable_count here: it includes threads of frozen
   * and throttled cgroups, which cannot be picked, and this CPU would spin on
   * its runqueue lock until they thaw. */
  if (cpu && cpu->idle_thread &&
      __atomic_load_n(&cpu->idle_thread->need_resched, __ATOMIC_ACQUIRE)) {
    hal_irq_enable();
    sched_check_resched(false);
    return;
  }
  uint32_t id = cpu ? cpu->cpu_id : MAX_CPUS;
  cpufreq_update(id);
  if (id >= MAX_CPUS || !__atomic_load_n(&cpuidle_ready, __ATOMIC_ACQUIRE)) {
    hal_cpu_halt(); /* enables interrupts atomically with the halt */
    if (cpu && cpu->idle_thread &&
        __atomic_load_n(&cpu->idle_thread->need_resched, __ATOMIC_ACQUIRE))
      sched_check_resched(false);
    return;
  }
  idle_mwait(&idle_cpus[id], cpu);
  /* Close the load window here, or the first burst after a long sleep would
   * be averaged with that sleep. */
  cpufreq_update(id);
  hal_irq_enable();
  if (cpu && cpu->idle_thread &&
      __atomic_load_n(&cpu->idle_thread->need_resched, __ATOMIC_ACQUIRE))
    sched_check_resched(false);
}

/* ---- sysfs -------------------------------------------------------------- */

static int name_show(void *ctx, char *buf, unsigned int size) {
  struct idle_stat *st = ctx;
  return snprintf(buf, size, "%s\n", states[st->index].name);
}

static int desc_show(void *ctx, char *buf, unsigned int size) {
  struct idle_stat *st = ctx;
  return snprintf(buf, size, "MWAIT 0x%02x\n", states[st->index].hint);
}

static int latency_show(void *ctx, char *buf, unsigned int size) {
  struct idle_stat *st = ctx;
  return snprintf(buf, size, "%u\n", states[st->index].latency_us);
}

static int residency_show(void *ctx, char *buf, unsigned int size) {
  struct idle_stat *st = ctx;
  return snprintf(buf, size, "%u\n", states[st->index].residency_us);
}

static int usage_show(void *ctx, char *buf, unsigned int size) {
  struct idle_stat *st = ctx;
  return snprintf(buf, size, "%llu\n",
                  (unsigned long long)__atomic_load_n(&st->usage,
                                                      __ATOMIC_RELAXED));
}

static int time_show(void *ctx, char *buf, unsigned int size) {
  struct idle_stat *st = ctx;
  return snprintf(buf, size, "%llu\n",
                  (unsigned long long)__atomic_load_n(&st->time_us,
                                                      __ATOMIC_RELAXED));
}

static int disable_show(void *ctx, char *buf, unsigned int size) {
  struct idle_stat *st = ctx;
  uint32_t mask = __atomic_load_n(&st->cpu->disabled, __ATOMIC_RELAXED);
  return snprintf(buf, size, "%u\n", (mask >> st->index) & 1u);
}

static int disable_store(void *ctx, const char *buf, unsigned int size) {
  struct idle_stat *st = ctx;
  if (!size || (buf[0] != '0' && buf[0] != '1') || (size > 1 && buf[1] != '\n'))
    return -22; /* EINVAL */
  if (buf[0] == '1')
    __atomic_fetch_or(&st->cpu->disabled, 1u << st->index, __ATOMIC_RELAXED);
  else
    __atomic_fetch_and(&st->cpu->disabled, ~(1u << st->index),
                       __ATOMIC_RELAXED);
  return (int)size;
}

static int driver_show(void *ctx, char *buf, unsigned int size) {
  (void)ctx;
  return snprintf(buf, size, "avory-mwait\n");
}

static int governor_show(void *ctx, char *buf, unsigned int size) {
  (void)ctx;
  return snprintf(buf, size, "avory\n");
}

static void publish_cpu(uint32_t id) {
  char path[64];
  snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u", id);
  void *cpu_dir = asc_sysfs_dir_by_path(path);
  void *dir = cpu_dir ? asc_sysfs_device_dir(cpu_dir, "cpuidle") : NULL;
  if (!dir)
    return;
  for (uint32_t s = 0; s < state_count; s++) {
    struct idle_stat *st = &idle_cpus[id].stat[s];
    char name[16];
    snprintf(name, sizeof(name), "state%u", s);
    void *sd = asc_sysfs_device_dir(dir, name);
    if (!sd)
      return;
    (void)asc_sysfs_attr_file(sd, "name", 0444, st, name_show, NULL, NULL);
    (void)asc_sysfs_attr_file(sd, "desc", 0444, st, desc_show, NULL, NULL);
    (void)asc_sysfs_attr_file(sd, "latency", 0444, st, latency_show, NULL,
                              NULL);
    (void)asc_sysfs_attr_file(sd, "residency", 0444, st, residency_show, NULL,
                              NULL);
    (void)asc_sysfs_attr_file(sd, "usage", 0444, st, usage_show, NULL, NULL);
    (void)asc_sysfs_attr_file(sd, "time", 0444, st, time_show, NULL, NULL);
    if (s) /* state 0 is the fallback and cannot be turned off */
      (void)asc_sysfs_attr_file(sd, "disable", 0644, st, disable_show,
                                disable_store, NULL);
  }
}

void cpuidle_init(void) {
  if (cpu_power_option("cpuidle=off", NULL)) {
    kprintf("[INFO] cpuidle: disabled on the command line, using HLT\n");
    return;
  }
  struct cpu_power_id id;
  cpu_power_identify(&id);
  if (id.hypervisor || !id.intel || id.family != 6 || !id.monitor ||
      id.max_leaf < 6) {
    kprintf("[INFO] cpuidle: using HLT\n");
    return;
  }
  uint32_t a, b, c, d, substates;
  cpu_power_cpuid(5, 0, &a, &b, &c, &substates);
  if ((c & 3u) != 3u) { /* MWAIT extensions, break on masked interrupts */
    kprintf("[INFO] cpuidle: using HLT\n");
    return;
  }
  cpu_power_cpuid(6, 0, &a, &b, &c, &d);
  bool timers_ok = (a & (1u << 2)) != 0; /* APIC timer runs in deep states */
  cpu_power_cpuid(0x80000000u, 0, &a, &b, &c, &d);
  uint32_t max_ext = a;
  d = 0;
  if (max_ext >= 0x80000007u)
    cpu_power_cpuid(0x80000007u, 0, &a, &b, &c, &d);
  timers_ok = timers_ok && (d & (1u << 8)); /* invariant TSC */

  uint32_t max_cstate = DEFAULT_MAX_CSTATE;
  (void)cpu_power_option("max_cstate=", &max_cstate);
  for (uint32_t i = 0; i < sizeof(models) / sizeof(models[0]); i++)
    if (models[i].model == id.model)
      state_count = cpuidle_filter(models[i].states, models[i].count, substates,
                                   timers_ok, max_cstate, states);
  if (!state_count) {
    kprintf("[INFO] cpuidle: model 0x%x has no state table, using HLT\n",
            id.model);
    return;
  }

  for (uint32_t i = 0; i < cpu_get_count() && i < MAX_CPUS; i++) {
    for (uint32_t s = 0; s < state_count; s++) {
      idle_cpus[i].stat[s].cpu = &idle_cpus[i];
      idle_cpus[i].stat[s].index = s;
    }
    publish_cpu(i);
  }
  void *root = asc_sysfs_dir_by_path("/sys/devices/system/cpu");
  void *dir = root ? asc_sysfs_device_dir(root, "cpuidle") : NULL;
  if (dir) {
    (void)asc_sysfs_attr_file(dir, "current_driver", 0444, NULL, driver_show,
                              NULL, NULL);
    (void)asc_sysfs_attr_file(dir, "current_governor", 0444, NULL,
                              governor_show, NULL, NULL);
  }
  __atomic_store_n(&cpuidle_ready, true, __ATOMIC_RELEASE);
  kprintf("[OK] cpuidle: MWAIT, %u state(s), deepest %s%s\n", state_count,
          states[state_count - 1].name,
          timers_ok ? "" : " (timers stop in deep sleep)");
}
