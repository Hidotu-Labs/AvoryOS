/* Small implementations for symbols imported DRM code references but that
 * live in upstream files AvoryOS does not compile (yet).  Everything here is
 * weak so the real imported implementation wins the moment it is added to
 * scripts/linux/files.txt; each entry is tracked in
 * docs/graphics/linuxkpi-driver-development.md. */

#include <linux/thread_info.h> /* must precede asm/smp.h (NOT_STACK et al.) */
#include <asm/pgtable_types.h>
#include <asm/processor.h>
#include <asm/set_memory.h>
#include <asm/smp.h>
#include <drm/drm_client.h>
#include <linux/version.h>
#include <drm/drm_utils.h>
#include <linux/component.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/fwnode.h>
#include <linux/backlight.h>
#include <linux/hwmon.h>
#include <linux/ioport.h>
#include <linux/jump_label.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/llist.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/time64.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>

#include <linuxkpi/log.h>

/* ── panel orientation quirks (no DMI tables here) ──────────────────────── */

__attribute__((weak)) int drm_get_panel_orientation_quirk(int width,
                                                          int height) {
  (void)width;
  (void)height;
  return -1; /* DRM_MODE_PANEL_ORIENTATION_UNKNOWN */
}

__attribute__((weak)) void fwnode_handle_put(struct fwnode_handle *fwnode) {
  (void)fwnode;
}

/* ── x86 memory/cpu helpers ─────────────────────────────────────────────── */

__attribute__((weak)) int set_pages_array_wb(struct page **pages,
                                             int addrinarray) {
  (void)pages;
  (void)addrinarray;
  return 0;
}

__attribute__((weak)) int set_pages_array_wc(struct page **pages,
                                             int addrinarray) {
  (void)pages;
  (void)addrinarray;
  return 0;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 18, 0)
__attribute__((weak)) int wbinvd_on_all_cpus(void) { return 0; }
#endif

/* Kbuild initializes this from the boot CPU; a zeroed record is enough for
 * the cache-line macros imported code uses.  Default the flush stride to 64
 * so early drm_clflush_pages() callers before linuxkpi_x86_cpu_init() cannot
 * observe a zero step (which would hang in the page loop); the init below
 * replaces it with the CPUID value. */
struct cpuinfo_x86 boot_cpu_data = {
    .x86_cache_alignment = 64,
    .x86_clflush_size = 64,
};

unsigned long __default_kernel_pte_mask = ~0UL;

/* ── misc kernel globals ────────────────────────────────────────────────── */

__attribute__((weak)) bool static_key_initialized = true;
__attribute__((weak)) int oops_in_progress = 0;
__attribute__((weak)) int overflowuid = 65534;
__attribute__((weak)) int overflowgid = 65534;

struct resource iomem_resource;

/* __devm_request_region()/__release_region() now live in linuxkpi/src/pci.c
 * (Phase 4 C4), backed by the real conflict registry. */

/* ── printk ─────────────────────────────────────────────────────────────── */

__attribute__((weak)) int _printk(const char *fmt, ...) {
  va_list args;

  /* Imported <linux/printk.h> defines printk() as a macro for _printk(), so
   * this stub must not call printk() (that recursed until the stack died).
   * Go straight to the native klog bridge instead.  Linux encodes the log
   * level as "\001<digit>" at the front of the format string; the native
   * console has no levels, so strip it like the native printk() does. */
  if (fmt && fmt[0] == '\001' && fmt[1] != '\0')
    fmt += 2;

  va_start(args, fmt);
  vkprintf(fmt, args);
  va_end(args);
  return 0;
}

/* va_list form used by dev_err_probe() and PHYLIB's phy_attached_print(). */
__attribute__((weak)) int vprintk(const char *fmt, va_list args) {
  if (fmt && fmt[0] == '\001' && fmt[1] != '\0')
    fmt += 2;

  vkprintf(fmt, args);
  return 0;
}

/* ── string / allocation helpers (upstream lib/string.c, mm/util.c) ─────── */

__attribute__((weak)) void *memchr_inv(const void *start, int c,
                                       size_t bytes) {
  const unsigned char *p = start;
  unsigned char ch = (unsigned char)c;

  while (bytes--) {
    if (*p != ch)
      return (void *)p;
    p++;
  }
  return NULL;
}

__attribute__((weak)) void *memdup_user(const void __user *src, size_t len) {
  void *p = kmalloc(len, GFP_KERNEL);

  if (!p)
    return ERR_PTR(-ENOMEM);
  if (copy_from_user(p, src, len)) {
    kfree(p);
    return ERR_PTR(-EFAULT);
  }
  return p;
}

__attribute__((weak)) char *kstrdup(const char *s, gfp_t gfp) {
  size_t len;
  char *p;

  if (!s)
    return NULL;
  len = strlen(s);
  if (len == (size_t)-1)
    return NULL;
  len++;
  p = kmalloc(len, gfp);
  if (p)
    memcpy(p, s, len);
  return p;
}

__attribute__((weak)) const char *kstrdup_const(const char *s, gfp_t gfp) {
  return kstrdup(s, gfp);
}

__attribute__((weak)) void kfree_const(const void *p) { kfree(p); }

__attribute__((weak)) char *kvasprintf(gfp_t gfp, const char *fmt,
                                       va_list ap) {
  char tmp[512];
  va_list copy;

  va_copy(copy, ap);
  vsnprintf(tmp, sizeof(tmp), fmt, copy);
  va_end(copy);
  return kstrdup(tmp, gfp);
}

__attribute__((weak)) char *kasprintf(gfp_t gfp, const char *fmt, ...) {
  va_list ap;
  char *p;

  va_start(ap, fmt);
  p = kvasprintf(gfp, fmt, ap);
  va_end(ap);
  return p;
}

__attribute__((weak)) struct timespec64 ns_to_timespec64(s64 nsec) {
  struct timespec64 ts;

  ts.tv_sec = div_s64_rem(nsec, NSEC_PER_SEC, (s32 *)&ts.tv_nsec);
  if (ts.tv_nsec < 0) {
    ts.tv_nsec += NSEC_PER_SEC;
    ts.tv_sec--;
  }
  return ts;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 18, 0)
__attribute__((weak)) bool llist_add_batch(struct llist_node *new_first,
                                           struct llist_node *new_last,
                                           struct llist_head *head) {
  struct llist_node *first;

  do {
    first = head->first;
    new_last->next = first;
  } while (!__atomic_compare_exchange_n(&head->first, &first, new_first, false,
                                        __ATOMIC_RELEASE,
                                        __ATOMIC_RELAXED));
  return first != NULL;
}
#endif

/* __sw_hweight32()/__sw_hweight64() are implemented in
 * kernel/src/arch/x86_64/hweight.asm, not here: imported x86 code calls them
 * from an inline asm with an empty clobber list and therefore requires the
 * upstream "preserve every register except the result" convention that a C
 * function cannot provide. */

/* ── backlight / hwmon (P6 C2) ────────────────────────────────────────────
 *
 * amdgpu_dm requires a registered backlight_device handle so it restores
 * panel brightness after eDP modesets (otherwise amdgpu_dm_atomic_commit_tail
 * skips amdgpu_dm_backlight_set_level and leaves laptop eDP panels dark).
 * Provide a lightweight in-memory backlight_device without sysfs UI.
 * hwmon registration still returns -ENODEV (amdgpu_pm tolerates a missing
 * hwmon device). */

static struct backlight_device *kpi_deferred_intel_backlight;

struct backlight_device *
backlight_device_register(const char *name, struct device *dev, void *devdata,
                          const struct backlight_ops *ops,
                          const struct backlight_properties *props) {
  struct backlight_device *bd;

  bd = kzalloc(sizeof(*bd), GFP_KERNEL);
  if (!bd)
    return ERR_PTR(-ENOMEM);

  if (props)
    bd->props = *props;
  mutex_init(&bd->update_lock);
  mutex_init(&bd->ops_lock);
  INIT_LIST_HEAD(&bd->entry);
  bd->ops = ops;
  bd->dev.parent = dev;
  bd->dev.init_name = name;
  dev_set_drvdata(&bd->dev, devdata);
  /* Defer any zero-brightness raise until after driver probe returns so we
   * never re-enter i915's modeset/backlight locks from connector register. */
  if (name && !strcmp(name, "intel_backlight") &&
      bd->props.brightness == 0 && bd->props.max_brightness > 0 &&
      ops && ops->update_status)
    kpi_deferred_intel_backlight = bd;
  return bd;
}

void linuxkpi_backlight_ensure_on(void) {
  struct backlight_device *bd = kpi_deferred_intel_backlight;
  if (!bd)
    return;
  kpi_deferred_intel_backlight = NULL;
  if (bd->props.brightness == 0 && bd->props.max_brightness > 0 &&
      bd->ops && bd->ops->update_status) {
    kprintf("[I915] raising zero initial intel_backlight brightness to %d\n",
            bd->props.max_brightness);
    bd->props.brightness = bd->props.max_brightness;
    bd->props.power = BACKLIGHT_POWER_ON;
    bd->ops->update_status(bd);
    kprintf("[I915] intel_backlight brightness updated\n");
  }
}

void backlight_device_unregister(struct backlight_device *bd) {
  if (bd == kpi_deferred_intel_backlight)
    kpi_deferred_intel_backlight = NULL;
  if (bd && !IS_ERR(bd))
    kfree(bd);
}

struct device *hwmon_device_register_with_groups(
    struct device *dev, const char *name, void *drvdata,
    const struct attribute_group **groups) {
  (void)dev;
  (void)name;
  (void)drvdata;
  (void)groups;
  return ERR_PTR(-ENODEV);
}

void hwmon_device_unregister(struct device *dev) { (void)dev; }
