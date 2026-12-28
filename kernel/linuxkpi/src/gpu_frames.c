/* /proc/gpu_frames: what limits frames drawn on an amdgpu card.
 *
 * With PRIME offload every frame is drawn in VRAM, copied over PCIe into
 * system memory and then read by the GPU that owns the panel. This shows the
 * link that copy uses, how busy each ring was and how much TTM moved, since
 * the previous read. Writing "bench" runs the driver's own copy benchmark;
 * its results go to the kernel log. */
#ifdef AVORYOS_AMDGPU_MEMORY_POLICY
#include "amdgpu.h"
#include "amdgpu_dpm.h"
#include <drm/gpu_scheduler.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/pm_runtime.h>
#include <linux/spinlock.h>

#define KPI_FRAME_RINGS 16

struct kpi_ring_stat {
  struct drm_gpu_scheduler *sched; /* compared, never dereferenced */
  char name[16];
  u64 jobs, busy_ns, max_ns;
  ktime_t last_end;
};

static DEFINE_SPINLOCK(kpi_ring_lock);
static struct kpi_ring_stat kpi_rings[KPI_FRAME_RINGS];
static DEFINE_MUTEX(kpi_frames_mutex);
static char kpi_frames_text[2048];
static unsigned int kpi_frames_len;
static ktime_t kpi_frames_since;
static u64 kpi_moved_before, kpi_evicted_before;

/* The start time of the job @fence completes, or 0 when it is not the finish
 * of a scheduler job. Called before the fence is signalled. */
ktime_t kpi_gpu_job_start(struct dma_fence *fence,
                          struct drm_gpu_scheduler **sched) {
  struct drm_sched_fence *job = to_drm_sched_fence(fence);
  if (!job || fence != &job->finished ||
      test_bit(DMA_FENCE_FLAG_SIGNALED_BIT, &fence->flags) ||
      !test_bit(DMA_FENCE_FLAG_TIMESTAMP_BIT, &job->scheduled.flags))
    return 0;
  *sched = job->sched;
  return job->scheduled.timestamp;
}

/* Jobs queue behind each other on a ring, so a job's own time starts when the
 * one before it ended. */
void kpi_gpu_job_done(struct drm_gpu_scheduler *sched, ktime_t start) {
  unsigned long flags;
  ktime_t end = ktime_get();

  spin_lock_irqsave(&kpi_ring_lock, flags);
  for (int i = 0; i < KPI_FRAME_RINGS; i++) {
    struct kpi_ring_stat *r = &kpi_rings[i];
    if (!r->sched) {
      r->sched = sched;
      strscpy(r->name, sched->name ? sched->name : "?", sizeof(r->name));
    }
    if (r->sched != sched)
      continue;
    if (start < r->last_end)
      start = r->last_end;
    u64 ns = end > start ? end - start : 0;
    r->jobs++;
    r->busy_ns += ns;
    if (ns > r->max_ns)
      r->max_ns = ns;
    r->last_end = end;
    break;
  }
  spin_unlock_irqrestore(&kpi_ring_lock, flags);
}

static struct amdgpu_device *kpi_next_amdgpu(struct pci_dev **pdev) {
  while ((*pdev = pci_get_device(PCI_VENDOR_ID_ATI, PCI_ANY_ID, *pdev))) {
    struct drm_device *ddev;
    if (!(*pdev)->driver || strcmp((*pdev)->driver->name, "amdgpu"))
      continue;
    ddev = pci_get_drvdata(*pdev);
    if (ddev)
      return drm_to_adev(ddev);
  }
  return NULL;
}

#define OUT(...)                                                               \
  (kpi_frames_len += scnprintf(kpi_frames_text + kpi_frames_len,               \
                               sizeof(kpi_frames_text) - kpi_frames_len,       \
                               __VA_ARGS__))

/* Link speed codes 1, 2, 3 are PCIe generations. */
static void kpi_link_line(const char *what, struct pci_dev *dev) {
  u16 sta = 0;
  u32 cap = 0;

  if (!dev || !pci_is_pcie(dev) ||
      pcie_capability_read_word(dev, PCI_EXP_LNKSTA, &sta) ||
      pcie_capability_read_dword(dev, PCI_EXP_LNKCAP, &cap))
    return;
  OUT("  %s %04x:%04x: link gen%u x%u now, gen%u x%u possible\n", what,
      dev->vendor, dev->device, sta & PCI_EXP_LNKSTA_CLS,
      (sta & PCI_EXP_LNKSTA_NLW) >> 4, cap & PCI_EXP_LNKCAP_SLS,
      (cap & PCI_EXP_LNKCAP_MLW) >> 4);
}

static void kpi_frames_build(void) {
  struct pci_dev *pdev = NULL;
  struct amdgpu_device *adev;
  ktime_t now = ktime_get();
  u64 ms = div_u64(now - kpi_frames_since, 1000000), moved = 0, evicted = 0;

  if (!ms)
    ms = 1;
  kpi_frames_len = 0;
  OUT("over the last %llu ms (since the previous read)\n", ms);
  while ((adev = kpi_next_amdgpu(&pdev))) {
    int active = pm_runtime_get_if_active(&pdev->dev);
    if (!active) {
      OUT("gpu %04x:%04x: asleep\n", pdev->vendor, pdev->device);
      continue;
    }
    OUT("gpu %04x:%04x\n", pdev->vendor, pdev->device);
    kpi_link_line("card", pdev);
    kpi_link_line("slot", pci_upstream_bridge(pdev));
    OUT("  link speeds allowed: mask %08x\n", adev->pm.pcie_gen_mask);
    if (adev->pm.dpm_enabled) {
      u32 sclk = 0, mclk = 0, size = 4;
      amdgpu_dpm_read_sensor(adev, AMDGPU_PP_SENSOR_GFX_SCLK, &sclk, &size);
      size = 4;
      amdgpu_dpm_read_sensor(adev, AMDGPU_PP_SENSOR_GFX_MCLK, &mclk, &size);
      OUT("  clocks: core %u MHz, memory %u MHz\n", sclk / 100, mclk / 100);
    }
    moved += atomic64_read(&adev->num_bytes_moved);
    evicted += atomic64_read(&adev->num_evictions);
    if (active > 0)
      pm_runtime_put_autosuspend(&pdev->dev);
  }
  /* Counters of a sleeping card are left out, so they can go backwards. */
  OUT("memory moved: %llu MB, %llu evictions\n",
      moved > kpi_moved_before ? (moved - kpi_moved_before) >> 20 : 0,
      evicted > kpi_evicted_before ? evicted - kpi_evicted_before : 0);
  kpi_moved_before = moved;
  kpi_evicted_before = evicted;

  for (int i = 0; i < KPI_FRAME_RINGS; i++) {
    struct kpi_ring_stat *r = &kpi_rings[i], s;
    unsigned long flags;

    spin_lock_irqsave(&kpi_ring_lock, flags);
    s = *r;
    r->jobs = r->busy_ns = r->max_ns = 0;
    spin_unlock_irqrestore(&kpi_ring_lock, flags);
    if (s.jobs)
      OUT("ring %s: busy %llu%%, %llu jobs/s, %llu us each, longest %llu us\n",
          s.name, div64_u64(s.busy_ns, ms * 10000),
          div64_u64(s.jobs * 1000, ms), div64_u64(s.busy_ns, s.jobs * 1000),
          div_u64(s.max_ns, 1000));
  }
  kpi_frames_since = now;
}

unsigned int linuxkpi_gpu_frames_read(unsigned int offset, unsigned int size,
                                      unsigned char *buffer) {
  mutex_lock(&kpi_frames_mutex);
  if (offset == 0)
    kpi_frames_build();
  if (offset >= kpi_frames_len)
    size = 0;
  else if (size > kpi_frames_len - offset)
    size = kpi_frames_len - offset;
  memcpy(buffer, kpi_frames_text + offset, size);
  mutex_unlock(&kpi_frames_mutex);
  return size;
}

unsigned int linuxkpi_gpu_frames_write(unsigned int size,
                                       const unsigned char *buffer) {
  struct pci_dev *pdev = NULL;
  struct amdgpu_device *adev;

  if (size < 5 || memcmp(buffer, "bench", 5))
    return size;
  while ((adev = kpi_next_amdgpu(&pdev))) {
    /* The scheduler of the copy ring is only there once setup finished. */
    if (!adev->mman.buffer_funcs_enabled)
      continue;
    if (pm_runtime_get_sync(&pdev->dev) >= 0)
      amdgpu_benchmark(adev, 1);
    pm_runtime_mark_last_busy(&pdev->dev);
    pm_runtime_put_autosuspend(&pdev->dev);
  }
  return size;
}
#endif
