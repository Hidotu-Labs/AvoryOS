/* CPU frequency scaling.
 *
 * Three back ends, chosen once from CPUID:
 *   hwp    Intel Speed Shift: the CPU picks its own frequency inside the
 *          range and energy preference given to it
 *   pstate Intel Sandy Bridge and later without HWP: this file picks a ratio
 *          from the measured load
 *   cppc   AMD with CPPC MSRs: autonomous like HWP
 *
 * All MSRs here are per CPU, so each CPU programs itself, with interrupts off,
 * from its timer tick or idle loop.  A settings change or a resume only marks
 * the CPU dirty.  An idle CPU notices within its 2 s housekeeping tick. */

#include <ascension/cpu/msr.h>
#include <ascension/cpu/smp_call.h>
#include <ascension/cpu/tsc.h>
#include <ascension/drivers/cpu/cpu_drivers.h>
#include <linuxkpi/native_sysfs.h>
#include "cpu_power.h"
#include "cpu_power_policy.h"
#include "../../console/klog.h"
#include "../../lib/kprintf.h"
#include "../../lib/string.h"
#include "../../lib/tsc.h"
#include "smp/smp.h"
#include <stddef.h>

#define MSR_PLATFORM_INFO 0xCEu
#define MSR_IA32_MPERF 0xE7u
#define MSR_IA32_APERF 0xE8u
#define MSR_IA32_PERF_CTL 0x199u
#define MSR_IA32_MISC_ENABLE 0x1A0u
#define MISC_ENABLE_EIST (1ULL << 16)
#define MISC_ENABLE_TURBO_OFF (1ULL << 38)
#define MSR_TURBO_RATIO_LIMIT 0x1ADu
#define MSR_IA32_ENERGY_PERF_BIAS 0x1B0u
#define MSR_IA32_PM_ENABLE 0x770u
#define MSR_IA32_HWP_CAPABILITIES 0x771u
#define MSR_IA32_HWP_INTERRUPT 0x773u
#define MSR_IA32_HWP_REQUEST 0x774u
#define MSR_AMD_CPPC_CAP1 0xC00102B0u
#define MSR_AMD_CPPC_ENABLE 0xC00102B1u
#define MSR_AMD_CPPC_REQ 0xC00102B3u

#define SAMPLE_MS 10u

enum backend { BACKEND_NONE, BACKEND_HWP, BACKEND_PSTATE, BACKEND_CPPC };
enum governor { GOV_ONDEMAND, GOV_PERFORMANCE, GOV_POWERSAVE, GOV_COUNT };

static const char *const governor_names[GOV_COUNT] = {
    "ondemand", "performance", "powersave"};
static const uint8_t governor_epp[GOV_COUNT] = {0x80, 0x00, 0xC0};
static const uint8_t governor_epb[GOV_COUNT] = {6, 0, 15};
static const char *const backend_names[] = {"none", "avory-hwp",
                                            "avory-pstate", "avory-cppc"};

struct cpufreq_cpu {
  /* Hardware range in ratio/performance units; fixed after probing. */
  uint32_t hw_min, hw_max, nominal;
  uint32_t khz_per_level;
  bool ready;

  /* Policy, written by sysfs. */
  uint32_t governor;
  uint32_t min_khz, max_khz;
  uint32_t dirty;

  /* Owned by the CPU itself. */
  uint32_t lo, hi; /* range currently in force */
  uint32_t level;  /* last ratio requested (pstate back end) */
  uint64_t last_tsc, last_aperf, last_mperf;

  uint32_t cur_khz; /* measured, read by sysfs and /proc/cpuinfo */
} __attribute__((aligned(64)));

static struct cpufreq_cpu cpus_freq[MAX_CPUS];
static enum backend backend;
static bool has_epp, has_epb;
static bool cpufreq_ready;

/* ---- per-CPU programming (interrupts off, on the CPU concerned) --------- */

static void rebase_sample(struct cpufreq_cpu *c) {
  c->last_tsc = rdtsc();
  c->last_aperf = rdmsr(MSR_IA32_APERF);
  c->last_mperf = rdmsr(MSR_IA32_MPERF);
}

static void set_ratio(struct cpufreq_cpu *c, uint32_t ratio) {
  if (ratio == c->level)
    return;
  c->level = ratio;
  (void)wrmsr_safe(MSR_IA32_PERF_CTL, (uint64_t)ratio << 8);
}

static void apply_policy(struct cpufreq_cpu *c) {
  uint32_t gov = __atomic_load_n(&c->governor, __ATOMIC_RELAXED);
  uint32_t lo = __atomic_load_n(&c->min_khz, __ATOMIC_RELAXED) /
                c->khz_per_level;
  uint32_t hi = __atomic_load_n(&c->max_khz, __ATOMIC_RELAXED) /
                c->khz_per_level;
  hi = policy_clamp(hi, c->hw_min, c->hw_max);
  if (gov == GOV_POWERSAVE && hi > c->nominal)
    hi = c->nominal; /* no turbo */
  lo = policy_clamp(lo, c->hw_min, hi);
  if (gov == GOV_PERFORMANCE)
    lo = hi;
  c->lo = lo;
  c->hi = hi;

  if (has_epb && !has_epp)
    (void)wrmsr_safe(MSR_IA32_ENERGY_PERF_BIAS, governor_epb[gov]);

  switch (backend) {
  case BACKEND_HWP: {
    /* Sticky until reset, so this is only needed at boot and after S3. */
    (void)wrmsr_safe(MSR_IA32_PM_ENABLE, 1);
    uint64_t req = lo | ((uint64_t)hi << 8);
    if (has_epp)
      req |= (uint64_t)governor_epp[gov] << 24;
    else
      req |= 0x80ULL << 24;
    (void)wrmsr_safe(MSR_IA32_HWP_REQUEST, req);
    break;
  }
  case BACKEND_CPPC:
    (void)wrmsr_safe(MSR_AMD_CPPC_ENABLE, 1);
    (void)wrmsr_safe(MSR_AMD_CPPC_REQ, hi | ((uint64_t)lo << 8) |
                                           ((uint64_t)governor_epp[gov] << 24));
    break;
  case BACKEND_PSTATE: {
    uint32_t level = policy_clamp(c->level ? c->level : hi, lo, hi);
    c->level = 0; /* the register may have been reset: force the write */
    set_ratio(c, level);
    break;
  }
  case BACKEND_NONE:
    break;
  }
  rebase_sample(c);
}

/* Runs from the timer tick and around idle, with interrupts off. */
void cpufreq_update(uint32_t cpu_id) {
  if (!__atomic_load_n(&cpufreq_ready, __ATOMIC_ACQUIRE) || cpu_id >= MAX_CPUS)
    return;
  struct cpufreq_cpu *c = &cpus_freq[cpu_id];
  if (!c->ready)
    return;
  if (__atomic_load_n(&c->dirty, __ATOMIC_RELAXED) &&
      __atomic_exchange_n(&c->dirty, 0, __ATOMIC_ACQUIRE)) {
    apply_policy(c);
    return;
  }

  uint64_t khz = tsc_get_freq_khz();
  uint64_t now = rdtsc();
  if (now >= c->last_tsc && now - c->last_tsc < khz * SAMPLE_MS)
    return;
  uint64_t aperf = rdmsr(MSR_IA32_APERF);
  uint64_t mperf = rdmsr(MSR_IA32_MPERF);
  uint64_t dt = now - c->last_tsc;
  uint64_t da = aperf - c->last_aperf;
  uint64_t dm = mperf - c->last_mperf;
  bool sane = now >= c->last_tsc && aperf >= c->last_aperf &&
              mperf >= c->last_mperf;
  c->last_tsc = now;
  c->last_aperf = aperf;
  c->last_mperf = mperf;
  if (!sane || !dt)
    return; /* counters restarted */

  /* Ignore windows too idle to give a meaningful ratio. */
  if (dm > 1000)
    __atomic_store_n(&c->cur_khz,
                     (uint32_t)(((__uint128_t)khz * da) / dm),
                     __ATOMIC_RELAXED);
  if (backend == BACKEND_PSTATE) {
    /* MPERF runs at the TSC rate but stops while the CPU sleeps. */
    uint32_t busy = dm >= dt ? 1000 : (uint32_t)(((__uint128_t)dm * 1000) / dt);
    set_ratio(c, cpufreq_next_level(c->level, c->lo, c->hi, busy));
  }
}

void cpufreq_resume(void) {
  for (uint32_t i = 0; i < MAX_CPUS; i++)
    __atomic_store_n(&cpus_freq[i].dirty, 1, __ATOMIC_RELEASE);
}

uint32_t cpufreq_get_khz(uint32_t cpu_id) {
  if (!__atomic_load_n(&cpufreq_ready, __ATOMIC_ACQUIRE) || cpu_id >= MAX_CPUS)
    return 0;
  return __atomic_load_n(&cpus_freq[cpu_id].cur_khz, __ATOMIC_RELAXED);
}

uint32_t cpufreq_get_max_khz(uint32_t cpu_id) {
  if (!__atomic_load_n(&cpufreq_ready, __ATOMIC_ACQUIRE) ||
      cpu_id >= MAX_CPUS || !cpus_freq[cpu_id].ready)
    return 0;
  return cpus_freq[cpu_id].hw_max * cpus_freq[cpu_id].khz_per_level;
}

/* Stands in for tsc_get_freq_khz() in i915's intel_llc.c, see GNUmakefile. */
unsigned long long cpufreq_max_or_tsc_khz(void) {
  uint32_t khz = cpufreq_get_max_khz(0);
  return khz ? khz : tsc_get_freq_khz();
}

/* ---- probing ------------------------------------------------------------ */

static bool pstate_model_known(uint32_t family, uint32_t model) {
  /* Client parts with a 100 MHz ratio unit.  Servers are left out: their
   * firmware may own P-states behind the OS's back. */
  static const uint8_t models[] = {
      0x2A, 0x3A,             /* Sandy Bridge, Ivy Bridge */
      0x3C, 0x45, 0x46,       /* Haswell */
      0x3D, 0x47,             /* Broadwell */
      0x4E, 0x5E, 0x8E, 0x9E, /* Skylake .. Coffee Lake, HWP off */
      0xA5, 0xA6,             /* Comet Lake */
  };
  if (family != 6)
    return false;
  for (uint32_t i = 0; i < sizeof(models); i++)
    if (models[i] == model)
      return true;
  return false;
}

static enum backend detect_backend(void) {
  struct cpu_power_id id;
  uint32_t a, b, c, d;
  cpu_power_identify(&id);
  if (id.hypervisor || id.max_leaf < 6 || !tsc_get_freq_khz())
    return BACKEND_NONE;
  cpu_power_cpuid(6, 0, &a, &b, &c, &d);
  if (!(c & 1u)) /* APERF/MPERF */
    return BACKEND_NONE;
  if (id.intel) {
    has_epb = (c & (1u << 3)) != 0;
    if (a & (1u << 7)) {
      has_epp = (a & (1u << 10)) != 0;
      return BACKEND_HWP;
    }
    uint64_t misc = 0;
    if (id.eist && pstate_model_known(id.family, id.model) &&
        rdmsr_safe(MSR_IA32_MISC_ENABLE, &misc) && (misc & MISC_ENABLE_EIST))
      return BACKEND_PSTATE;
    return BACKEND_NONE;
  }
  if (id.amd) {
    cpu_power_cpuid(0x80000000u, 0, &a, &b, &c, &d);
    if (a < 0x80000008u)
      return BACKEND_NONE;
    cpu_power_cpuid(0x80000008u, 0, &a, &b, &c, &d);
    if (b & (1u << 27)) {
      has_epp = true;
      return BACKEND_CPPC;
    }
  }
  return BACKEND_NONE;
}

/* Reads the range of the CPU it runs on. */
static void probe_cpu(void *arg) {
  struct cpufreq_cpu *c = arg;
  uint64_t v = 0;
  c->khz_per_level = 100000;

  switch (backend) {
  case BACKEND_HWP: {
    if (!wrmsr_safe(MSR_IA32_PM_ENABLE, 1) ||
        !rdmsr_safe(MSR_IA32_HWP_CAPABILITIES, &v))
      return;
    c->hw_max = v & 0xFF;
    c->nominal = (v >> 8) & 0xFF;
    c->hw_min = (v >> 24) & 0xFF;
    uint32_t a, b, cx, d;
    cpu_power_cpuid(6, 0, &a, &b, &cx, &d);
    if (a & (1u << 8)) /* no change notifications: nothing handles them */
      (void)wrmsr_safe(MSR_IA32_HWP_INTERRUPT, 0);
    /* Hybrid parts do not use 100 MHz units; derive the unit instead. */
    cpu_power_cpuid(0, 0, &a, &b, &cx, &d);
    if (a >= 0x16 && c->hw_max) {
      uint32_t eax7, ebx7, ecx7, edx7;
      cpu_power_cpuid(7, 0, &eax7, &ebx7, &ecx7, &edx7);
      cpu_power_cpuid(0x16, 0, &a, &b, &cx, &d);
      if ((edx7 & (1u << 15)) && (b & 0xFFFF))
        c->khz_per_level = (b & 0xFFFF) * 1000u / c->hw_max;
    }
    break;
  }
  case BACKEND_PSTATE:
    if (!rdmsr_safe(MSR_PLATFORM_INFO, &v))
      return;
    c->nominal = (v >> 8) & 0xFF;
    c->hw_min = (v >> 40) & 0xFF;
    c->hw_max = c->nominal;
    if (rdmsr_safe(MSR_IA32_MISC_ENABLE, &v) && !(v & MISC_ENABLE_TURBO_OFF) &&
        rdmsr_safe(MSR_TURBO_RATIO_LIMIT, &v) && (v & 0xFF) > c->hw_max)
      c->hw_max = v & 0xFF;
    break;
  case BACKEND_CPPC:
    if (!wrmsr_safe(MSR_AMD_CPPC_ENABLE, 1) ||
        !rdmsr_safe(MSR_AMD_CPPC_CAP1, &v))
      return;
    c->hw_min = v & 0xFF;
    c->nominal = (v >> 16) & 0xFF;
    c->hw_max = (v >> 24) & 0xFF;
    if (!c->nominal)
      return;
    /* The TSC runs at the nominal frequency. */
    c->khz_per_level = (uint32_t)(tsc_get_freq_khz() / c->nominal);
    break;
  case BACKEND_NONE:
    return;
  }

  uint64_t aperf, mperf;
  if (!rdmsr_safe(MSR_IA32_APERF, &aperf) ||
      !rdmsr_safe(MSR_IA32_MPERF, &mperf))
    return;
  if (!c->hw_min || !c->khz_per_level || c->hw_max < c->hw_min)
    return;
  c->nominal = policy_clamp(c->nominal, c->hw_min, c->hw_max);
  c->governor = GOV_ONDEMAND;
  c->min_khz = c->hw_min * c->khz_per_level;
  c->max_khz = c->hw_max * c->khz_per_level;
  c->dirty = 1;
  c->ready = true;
}

/* ---- sysfs -------------------------------------------------------------- */

static int show_u32(char *buf, unsigned int size, uint32_t v) {
  return snprintf(buf, size, "%u\n", v);
}

#define SHOW(name, expr)                                                       \
  static int name##_show(void *ctx, char *buf, unsigned int size) {            \
    struct cpufreq_cpu *c = ctx;                                               \
    return show_u32(buf, size, (expr));                                        \
  }
SHOW(cpuinfo_min, c->hw_min *c->khz_per_level)
SHOW(cpuinfo_max, c->hw_max *c->khz_per_level)
SHOW(base, c->nominal *c->khz_per_level)
SHOW(min, __atomic_load_n(&c->min_khz, __ATOMIC_RELAXED))
SHOW(max, __atomic_load_n(&c->max_khz, __ATOMIC_RELAXED))
SHOW(cur, __atomic_load_n(&c->cur_khz, __ATOMIC_RELAXED))
SHOW(cpus, (uint32_t)(c - cpus_freq))

static int latency_show(void *ctx, char *buf, unsigned int size) {
  (void)ctx;
  return show_u32(buf, size, 20000); /* ns */
}

static int driver_show(void *ctx, char *buf, unsigned int size) {
  (void)ctx;
  return snprintf(buf, size, "%s\n", backend_names[backend]);
}

static int governors_show(void *ctx, char *buf, unsigned int size) {
  (void)ctx;
  return snprintf(buf, size, "%s %s %s\n", governor_names[0],
                  governor_names[1], governor_names[2]);
}

static int governor_show(void *ctx, char *buf, unsigned int size) {
  struct cpufreq_cpu *c = ctx;
  return snprintf(buf, size, "%s\n",
                  governor_names[__atomic_load_n(&c->governor,
                                                 __ATOMIC_RELAXED)]);
}

static void mark_dirty(struct cpufreq_cpu *c) {
  __atomic_store_n(&c->dirty, 1, __ATOMIC_RELEASE);
}

static int governor_store(void *ctx, const char *buf, unsigned int size) {
  struct cpufreq_cpu *c = ctx;
  unsigned int len = size;
  while (len && (buf[len - 1] == '\n' || buf[len - 1] == '\0'))
    len--;
  for (uint32_t i = 0; i < GOV_COUNT; i++) {
    if (len == strlen(governor_names[i]) &&
        !strncmp(buf, governor_names[i], len)) {
      __atomic_store_n(&c->governor, i, __ATOMIC_RELAXED);
      mark_dirty(c);
      return (int)size;
    }
  }
  return -22; /* EINVAL */
}

static bool parse_khz(const char *buf, unsigned int size, uint32_t *out) {
  uint64_t v = 0;
  unsigned int i = 0;
  for (; i < size && buf[i] >= '0' && buf[i] <= '9'; i++) {
    v = v * 10 + (uint64_t)(buf[i] - '0');
    if (v > UINT32_MAX)
      return false;
  }
  if (!i || (i < size && buf[i] != '\n' && buf[i] != '\0'))
    return false;
  *out = (uint32_t)v;
  return true;
}

/* As on Linux, a limit outside the hardware range is clamped, while a minimum
 * above the maximum is refused. */
static int limit_store(struct cpufreq_cpu *c, const char *buf,
                       unsigned int size, bool is_max) {
  uint32_t khz;
  if (!parse_khz(buf, size, &khz))
    return -22;
  khz = policy_clamp(khz, c->hw_min * c->khz_per_level,
                     c->hw_max * c->khz_per_level);
  if (is_max ? khz < __atomic_load_n(&c->min_khz, __ATOMIC_RELAXED)
             : khz > __atomic_load_n(&c->max_khz, __ATOMIC_RELAXED))
    return -22;
  __atomic_store_n(is_max ? &c->max_khz : &c->min_khz, khz, __ATOMIC_RELAXED);
  mark_dirty(c);
  return (int)size;
}

static int min_store(void *ctx, const char *buf, unsigned int size) {
  return limit_store(ctx, buf, size, false);
}

static int max_store(void *ctx, const char *buf, unsigned int size) {
  return limit_store(ctx, buf, size, true);
}

static void publish(void *dir, struct cpufreq_cpu *c) {
  static const struct {
    const char *name;
    int (*show)(void *, char *, unsigned int);
    int (*store)(void *, const char *, unsigned int);
  } files[] = {
      {"cpuinfo_min_freq", cpuinfo_min_show, NULL},
      {"cpuinfo_max_freq", cpuinfo_max_show, NULL},
      {"cpuinfo_transition_latency", latency_show, NULL},
      {"base_frequency", base_show, NULL},
      {"scaling_min_freq", min_show, min_store},
      {"scaling_max_freq", max_show, max_store},
      {"scaling_cur_freq", cur_show, NULL},
      {"scaling_driver", driver_show, NULL},
      {"scaling_available_governors", governors_show, NULL},
      {"scaling_governor", governor_show, governor_store},
      {"affected_cpus", cpus_show, NULL},
      {"related_cpus", cpus_show, NULL},
  };
  if (!dir)
    return;
  for (uint32_t i = 0; i < sizeof(files) / sizeof(files[0]); i++)
    (void)asc_sysfs_attr_file(dir, files[i].name, files[i].store ? 0644 : 0444,
                              c, files[i].show, files[i].store, NULL);
}

void cpufreq_init(void) {
  if (cpu_power_option("cpufreq=off", NULL)) {
    kprintf("[INFO] cpufreq: disabled on the command line\n");
    return;
  }
  backend = detect_backend();
  if (backend == BACKEND_NONE) {
    kprintf("[INFO] cpufreq: no supported frequency control\n");
    return;
  }

  void *root = asc_sysfs_dir_by_path("/sys/devices/system/cpu");
  void *policies = root ? asc_sysfs_device_dir(root, "cpufreq") : NULL;
  uint32_t ready = 0;
  for (uint32_t i = 0; i < cpu_get_count() && i < MAX_CPUS; i++) {
    struct cpufreq_cpu *c = &cpus_freq[i];
    if (smp_call_single(i, probe_cpu, c) || !c->ready)
      continue;
    ready++;
    char path[64];
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u", i);
    void *cpu_dir = asc_sysfs_dir_by_path(path);
    if (cpu_dir)
      publish(asc_sysfs_device_dir(cpu_dir, "cpufreq"), c);
    if (policies) {
      snprintf(path, sizeof(path), "policy%u", i);
      publish(asc_sysfs_device_dir(policies, path), c);
    }
  }
  if (!ready) {
    kprintf("[WARN] cpufreq: %s reported no usable range\n",
            backend_names[backend]);
    return;
  }
  __atomic_store_n(&cpufreq_ready, true, __ATOMIC_RELEASE);
  for (uint32_t i = 0; i < MAX_CPUS; i++) {
    struct cpufreq_cpu *c = &cpus_freq[i];
    if (!c->ready)
      continue;
    kprintf("[OK] cpufreq: %s on %u CPU(s), cpu%u %u-%u MHz, base %u MHz\n",
            backend_names[backend], ready, i,
            c->hw_min * c->khz_per_level / 1000,
            c->hw_max * c->khz_per_level / 1000,
            c->nominal * c->khz_per_level / 1000);
    break;
  }
}
