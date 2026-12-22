/* Minimal Linux PCI API for LinuxKPI (Phase 4 C4; extended by Phase 5 C1).
 *
 * One `struct pci_dev` wrapper is built per device the native PCI enumerator
 * found (kernel/src/drivers/pci); the bridge in linuxkpi/native_pci.h hides
 * the native types.  Implemented here: config access, capability lookup,
 * resource decoding from BARs, region bookkeeping, BAR mapping, device
 * enable/master, a direct probe/remove driver registry, config state
 * save/restore, ROM BAR sizing + mapping, and the PCIe link helpers.
 *
 * Deliberately not modeled yet (recorded in docs/graphics/linuxkpi-driver-development.md):
 *   - pci_dev reference counting: `pci_get_device()`-style wrappers live for
 *     the whole kernel lifetime; pci_dev_get/put are no-ops.
 *   - the generic driver core: pci_register_driver() probes directly through
 *     the id table (no driver_register(), no deferred probe, no dynids).
 *   - real I/O-port address translation: I/O BARs expose their raw port
 *     address and request_region() keeps only a conflict registry.
 *   - capability recovery beyond PCIe device controls and MSI routing;
 *     active MSI-X and bridge snapshots fail explicitly. ROM BAR assignment is a
 *     shim-local low-MMIO scanner instead of pci_assign_resource()/bridge
 *     windows, and there is no IORESOURCE_ROM_SHADOW handling.
 *
 * The root bus/device scaffolding exists so `pci_dev.bus`, `dev.archdata`,
 * and the `kobj.parent` chain DRM's sysfs links expect are all non-NULL. */

#include <linux/delay.h>

#include <linux/device.h>
#include <linuxkpi/intel_display_platform.h>
#include <linuxkpi/probe_diag.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/interrupt.h>
#include <linux/ioport.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/moduleparam.h>
#include <linux/pci.h>
#include <linux/pm.h>
#include <linux/pm_runtime.h>
#include <linux/version.h>
#ifndef PCI_IRQ_LEGACY
#define PCI_IRQ_LEGACY PCI_IRQ_INTX
#endif
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/jiffies.h>
#include <linux/workqueue.h>

#include <linuxkpi/log.h>
#include <linuxkpi/native_irq.h>
#include <linuxkpi/native_pci.h>
#include <linuxkpi/native_sysfs.h>

/* ── bus / root scaffolding ─────────────────────────────────────────────── */

static const struct dev_pm_ops pci_dev_pm_ops;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
const
#endif
struct bus_type pci_bus_type = {
    .name = "pci",
    .pm = &pci_dev_pm_ops,
};

static struct pci_bus kpi_root_bus;
static struct pci_bus *kpi_pci_buses[256];
static bool kpi_pci_scanned;

/* Wrappers in native enumeration order.  They are never freed; see the file
 * header. */
static struct pci_dev **kpi_devs;
static int kpi_dev_count;

/* Registered LinuxKPI PCI drivers. */
struct kpi_pci_driver {
  struct pci_driver *drv;
  struct list_head node;
};

static LIST_HEAD(kpi_pci_drivers);

/* Phase 6 boot-safety gate.  pci_register_driver() still registers the
 * "amdgpu" driver, but skips probing unless kpi_amdgpu=1 (module parameter,
 * from the Limine cmdline).  The default was flipped to 1 in C3: early init
 * must run on the passed GPU, and `kpi_amdgpu=0` stays as the one-line revert
 * to the C2 behavior.  Deliberately non-upstream; recorded in
 * docs/graphics/linuxkpi-driver-development.md. */
static bool kpi_amdgpu = true;
module_param(kpi_amdgpu, bool, 0);

bool linuxkpi_pci_amdgpu_gate(void) { return kpi_amdgpu; }

/* Nouveau auto-probes NVIDIA display devices by default; kpi_nouveau=0
 * disables it and kpi_nouveau_bdf pins probing to one canonical BDF. */
static bool kpi_nouveau = true;
static bool kpi_nouveau_probed;
static bool kpi_nouveau_probe_cleanup_test;
module_param(kpi_nouveau_probe_cleanup_test, bool, 0);
/* Orderly shutdown removes Nouveau through its normal PCI remove path so DRM
 * and GSP teardown run before native power-off. */
static bool kpi_nouveau_remove_on_shutdown;
static char kpi_nouveau_bdf[32];
module_param(kpi_nouveau, bool, 0);
module_param(kpi_nouveau_remove_on_shutdown, bool, 0);
module_param_string(kpi_nouveau_bdf, kpi_nouveau_bdf, sizeof(kpi_nouveau_bdf), 0);

bool linuxkpi_pci_nouveau_gate(void) { return kpi_nouveau; }
bool linuxkpi_pci_nouveau_probe_attempted(void) { return kpi_nouveau_probed; }

static bool kpi_nouveau_probe_allowed(const struct pci_dev *pdev) {
  struct linuxkpi_pci_info info;
  char bdf[16];
  if (!kpi_nouveau || !pdev || !pdev->sysdata ||
      pdev->vendor != 0x10de || (pdev->class >> 16) != 0x03)
    return false;
  if (!kpi_nouveau_bdf[0])
    return true;
  linuxkpi_pci_native_snapshot(pdev->sysdata, &info);
  /* LinuxKPI's bus wrappers are flattened; use the real native BDF. */
  snprintf(bdf, sizeof(bdf), "0000:%02x:%02x.%u", info.bus, info.slot, info.func);
  return !strcmp(kpi_nouveau_bdf, bdf);
}

/* i915 auto-probes matching Intel display devices by default; kpi_i915=0
 * disables it and kpi_i915_bdf pins probing to one canonical BDF. */
static bool kpi_i915 = true;
static char kpi_i915_bdf[32];
static bool kpi_i915_probe_test;
/* Quiesce the native GOP console before the upstream probe resets the
 * engines and modesets the firmware pipe. During bring-up this defaults
 * OFF so probe progress stays visible on the panel and a stuck probe
 * shows its last stage instead of a mysteriously frozen screen; the risk
 * is stray console glyphs landing in the firmware framebuffer (confined
 * to the GOP rectangle at the base of stolen memory, clear of the GTT
 * exclusion zone) while the probe runs. Set kpi_i915_fb_quiesce=1 once
 * the probe path is proven on hardware. */
static bool kpi_i915_fb_quiesce;
module_param(kpi_i915, bool, 0);
module_param_string(kpi_i915_bdf, kpi_i915_bdf, sizeof(kpi_i915_bdf), 0);
module_param(kpi_i915_probe_test, bool, 0);
module_param(kpi_i915_fb_quiesce, bool, 0);

enum kpi_i915_selection {
  I915_SELECTED,
  I915_DISABLED,
  I915_ALREADY_BOUND,
  I915_INVALID_BDF,
  I915_WRONG_BDF,
  I915_UNVALIDATED_PCI_ID,
  I915_NO_UPSTREAM_MATCH,
};

static const char *const kpi_i915_selection_reason[] = {
    [I915_SELECTED] = "selected",
    [I915_DISABLED] = "disabled",
    [I915_ALREADY_BOUND] = "device already bound",
    [I915_INVALID_BDF] = "missing or malformed BDF",
    [I915_WRONG_BDF] = "BDF does not match",
    [I915_UNVALIDATED_PCI_ID] = "PCI ID is outside the allowlist",
    [I915_NO_UPSTREAM_MATCH] = "PCI ID did not match the upstream table",
};

static bool kpi_i915_bdf_valid(const char *bdf) {
  /* The native PCI bus currently exposes domain zero. */
  if (strlen(bdf) != 12 || strncmp(bdf, "0000:", 5) ||
      bdf[7] != ':' || bdf[10] != '.' ||
      bdf[8] < '0' || bdf[8] > '1' || bdf[11] < '0' || bdf[11] > '7')
    return false;

  const unsigned int hex_positions[] = {5, 6, 9};
  for (unsigned int i = 0; i < ARRAY_SIZE(hex_positions); i++) {
    char c = bdf[hex_positions[i]];
    if ((c < '0' || c > '9') && (c < 'a' || c > 'f'))
      return false;
  }
  return true;
}

static enum kpi_i915_selection
kpi_i915_select(bool enabled, const char *bdf, const struct pci_device_id *ids,
                struct pci_dev *pdev, const struct pci_device_id **match) {
  *match = NULL;
  if (!enabled)
    return I915_DISABLED;
  if (pdev->driver || pdev->dev.driver)
    return I915_ALREADY_BOUND;
  if (bdf && bdf[0]) {
    if (!kpi_i915_bdf_valid(bdf))
      return I915_INVALID_BDF;
    if (strcmp(bdf, pci_name(pdev)))
      return I915_WRONG_BDF;
  }
  if (pdev->vendor != PCI_VENDOR_ID_INTEL ||
      (pdev->class >> 16) != PCI_BASE_CLASS_DISPLAY)
    return I915_UNVALIDATED_PCI_ID;

  *match = pci_match_id(ids, pdev);
  return *match ? I915_SELECTED : I915_NO_UPSTREAM_MATCH;
}

/* Gate for the real i915 probe. Returns true (with *match set) only when
 * the device is the exact allowlisted Intel display device named by
 * kpi_i915_bdf, its MMIO/GMADR BARs are sized, and its firmware-reserved
 * stolen range decodes and is excluded from the physical allocator. On
 * success the stolen range is published for i915 and the native GOP
 * console is quiesced, because probe() resets the engines and modesets
 * the pipe currently scanning out the firmware framebuffer (the imported
 * aperture-removal helper is an inert stub in this tree). The caller then
 * runs the common probe path, including failed-probe unwind. */
static bool kpi_i915_probe_allowed(struct pci_driver *drv, struct pci_dev *pdev,
                                   const struct pci_device_id **match) {
  struct resource stolen;
  enum kpi_i915_selection result;
  int ret;

  if (!kpi_i915 || pdev->vendor != PCI_VENDOR_ID_INTEL ||
      (pdev->class >> 16) != PCI_BASE_CLASS_DISPLAY)
    return false;

  result = kpi_i915_select(kpi_i915, kpi_i915_bdf, drv->id_table, pdev, match);
  if (result != I915_SELECTED) {
    kprintf("[I915] PCI %s vendor=%04x device=%04x revision=%02x skipped (%s)\n",
            pci_name(pdev), pdev->vendor, pdev->device, pdev->revision,
            kpi_i915_selection_reason[result]);
    return false;
  }

  /* i915 maps BAR0 (MMIO registers) and BAR2 (GMADR aperture) before it can
   * fail soft; refuse to start when native sizing left either unsized. */
  if (!(pci_resource_flags(pdev, 0) & IORESOURCE_MEM) ||
      !pci_resource_len(pdev, 0) ||
      !(pci_resource_flags(pdev, 2) & IORESOURCE_MEM) ||
      !pci_resource_len(pdev, 2)) {
    kprintf("[I915] PCI %s BAR0/BAR2 not sized as memory; not probing\n",
            pci_name(pdev));
    return false;
  }

  ret = linuxkpi_i915_read_stolen(pdev, &stolen);
  if (ret) {
    kprintf("[I915] PCI %s stolen memory preflight failed err=%d\n",
            pci_name(pdev), ret);
    return false;
  }

  kprintf("[I915] PCI %s firmware reserved stolen memory base=%llx size=%llx\n",
          pci_name(pdev), (unsigned long long)stolen.start,
          (unsigned long long)resource_size(&stolen));
  linuxkpi_i915_publish_stolen(&stolen);
  if (kpi_i915_fb_quiesce)
    linuxkpi_firmware_fb_quiesce();
  return true;
}

/* True when an Intel GPU is present and i915 is allowed to drive it, so it owns
 * the panel. amdgpu probes before i915, hence "expected" and not "bound". */
bool linuxkpi_i915_display_expected(void) {
#if KPI_I915_BUILT
  for (int i = 0; kpi_i915 && i < kpi_dev_count; i++) {
    struct pci_dev *pdev = kpi_devs[i];

    if (pdev && pdev->vendor == PCI_VENDOR_ID_INTEL &&
        (pdev->class >> 16) == PCI_BASE_CLASS_DISPLAY &&
        (!kpi_i915_bdf[0] || !strcmp(kpi_i915_bdf, pci_name(pdev))))
      return true;
  }
#endif
  return false;
}

static int kpi_i915_mock_probe(struct pci_dev *pdev,
                               const struct pci_device_id *match) {
  return match && match->device == pdev->device ? 0 : -ENODEV;
}

static void kpi_i915_test_stolen(void) {
  static const struct {
    u16 device;
    u16 gmch;
    u32 bsm;
    u64 bytes;
  } cases[] = {
      {I915_KBL_DESKTOP_GT2, 0x0200, 0x80000001, 64ULL << 20},
      {I915_KBL_DESKTOP_GT2, 0xf000, 0x80000001, 4ULL << 20},
      {I915_KBL_DESKTOP_GT2, 0xfe00, 0x80000001, 60ULL << 20},
      {I915_KBL_DESKTOP_GT2, 0x0000, 0x80000001, 0},
      {I915_KBL_DESKTOP_GT2, 0xff00, 0x80000001, 0},
      {I915_KBL_DESKTOP_GT2, 0x0200, 0xffffffff, 0},
      {I915_KBL_DESKTOP_GT2, 0x0200, 0xff000001, 0},
      {I915_KBL_DESKTOP_GT2, 0x0200, 0x00000001, 0},
      {I915_IVB_MOBILE_GT2, 0x0210, 0x80000001, 64ULL << 20},
      {I915_IVB_MOBILE_GT2, 0x0200, 0x80000001, 0},
      {I915_IVB_MOBILE_GT2, 0xffff, 0x80000001, 0},
      {I915_IVB_MOBILE_GT2, 0x0010, 0xff000001, 0},
      {0x0156, 0x0010, 0x80000001, 32ULL << 20},
      {0xffff, 0x0010, 0x80000001, 0},
  };
  unsigned int failures = 0;
  for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
    struct resource range;
    bool valid = linuxkpi_i915_decode_stolen(cases[i].device, cases[i].gmch,
                                                 cases[i].bsm, &range);
    bool passed = cases[i].bytes ?
        valid && range.start == 0x80000000 && resource_size(&range) == cases[i].bytes :
        !valid;
    failures += !passed;
  }
  kprintf("[I915 TEST] %s stolen memory decode cases=%u\n",
          failures ? "FAIL" : "PASS", (unsigned int)ARRAY_SIZE(cases));
}

static void kpi_i915_test_selection(struct pci_driver *drv) {
  static const struct pci_device_id no_ids[] = {{0}};
  static const struct {
    const char *label;
    const char *bdf;
    bool enabled;
    unsigned int vendor;
    unsigned int device;
    unsigned int class;
    bool already_bound;
    bool no_match;
    enum kpi_i915_selection expected;
  } cases[] = {
      {"disabled", "0000:00:02.0", false, 0x8086, 0x5912, 0x030000,
       false, false, I915_DISABLED},
      {"no BDF", "", true, 0x8086, 0x5912, 0x030000,
       false, false, I915_SELECTED},
      {"malformed BDF", "0000:00:02.0extra", true, 0x8086, 0x5912, 0x030000,
       false, false, I915_INVALID_BDF},
      {"wrong BDF", "0000:00:03.0", true, 0x8086, 0x5912, 0x030000,
       false, false, I915_WRONG_BDF},
      {"wrong vendor", "0000:00:02.0", true, 0x10de, 0x5912, 0x030000,
       false, false, I915_UNVALIDATED_PCI_ID},
      {"KBL mobile GT2", "0000:00:02.0", true, 0x8086, 0x5916, 0x030000,
       false, false, I915_SELECTED},
      {"wrong class", "0000:00:02.0", true, 0x8086, 0x5912, 0x020000,
       false, false, I915_UNVALIDATED_PCI_ID},
      {"duplicate bind", "0000:00:02.0", true, 0x8086, 0x5912, 0x030000,
       true, false, I915_ALREADY_BOUND},
      {"no upstream match", "0000:00:02.0", true, 0x8086, 0x5912, 0x030000,
       false, true, I915_NO_UPSTREAM_MATCH},
      {"matched Kaby Lake mock", "0000:00:02.0", true, 0x8086, I915_KBL_DESKTOP_GT2, 0x030000,
       false, false, I915_SELECTED},
      {"matched Ivy Bridge mock", "0000:00:02.0", true, 0x8086, I915_IVB_MOBILE_GT2, 0x030000,
       false, false, I915_SELECTED},
  };
  unsigned int failures = 0, mock_calls = 0;

  for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
    const typeof(*cases) *test = &cases[i];
    struct pci_dev pdev = {
        .vendor = test->vendor,
        .device = test->device,
        .class = test->class,
        .driver = test->already_bound ? drv : NULL,
        .dev.init_name = "0000:00:02.0",
    };
    const struct pci_device_id *match;
    enum kpi_i915_selection result =
        kpi_i915_select(test->enabled, test->bdf,
                        test->no_match ? no_ids : drv->id_table, &pdev, &match);

    bool mock_passed = false;
    if (match) {
      mock_calls++;
      mock_passed = kpi_i915_mock_probe(&pdev, match) == 0;
    }
    bool passed = result == test->expected &&
                  mock_passed == (test->expected == I915_SELECTED) &&
                  pdev.driver == (test->already_bound ? drv : NULL) &&
                  !pdev.dev.driver;
    failures += !passed;
    kprintf("[I915 TEST] %s %s\n", passed ? "PASS" : "FAIL", test->label);
  }

  kprintf("[I915 TEST] %s selector cases=%u mock_calls=%u\n",
          !failures && mock_calls == 4 ? "PASS" : "FAIL",
          (unsigned int)ARRAY_SIZE(cases), mock_calls);
}

/* r8169 passed its R3 hardware gate and binds Realtek-vendor NICs in its ID
 * table by default; kpi_r8169=0 opts out and kpi_r8169_bdf narrows binding to
 * one canonical BDF. The Wi-Fi drivers remain unbound unless both an explicit
 * boolean and a BDF are supplied. Malformed selectors cannot match a device.
 * These selectors are independent of build-time object gates. */
static bool kpi_r8169 = true;
static bool kpi_rtw89_8852be;
static bool kpi_rtw88_8822ce;
static bool kpi_broadcom_wl = true;
static char kpi_r8169_bdf[16];
static char kpi_rtw89_8852be_bdf[16];
static char kpi_rtw88_8822ce_bdf[16];
static char kpi_broadcom_wl_bdf[16];
module_param(kpi_r8169, bool, 0);
module_param(kpi_rtw89_8852be, bool, 0);
module_param(kpi_rtw88_8822ce, bool, 0);
module_param(kpi_broadcom_wl, bool, 0);
module_param_string(kpi_r8169_bdf, kpi_r8169_bdf,
                    sizeof(kpi_r8169_bdf), 0);
/* R3 hardware test: fail the selected r8169's first probe at register_netdev,
 * after BARs, IRQ vectors and the MDIO bus exist, verify the unwind, then
 * probe the same device again. */
static bool kpi_r8169_probe_fail_test;
module_param(kpi_r8169_probe_fail_test, bool, 0);
module_param_string(kpi_rtw89_8852be_bdf, kpi_rtw89_8852be_bdf,
                    sizeof(kpi_rtw89_8852be_bdf), 0);
module_param_string(kpi_rtw88_8822ce_bdf, kpi_rtw88_8822ce_bdf,
                    sizeof(kpi_rtw88_8822ce_bdf), 0);
module_param_string(kpi_broadcom_wl_bdf, kpi_broadcom_wl_bdf,
                    sizeof(kpi_broadcom_wl_bdf), 0);

static bool kpi_realtek_driver(const struct pci_driver *drv) {
  return drv && drv->name &&
      (!strcmp(drv->name, "r8169") ||
       !strcmp(drv->name, "rtw89_8852be") ||
       !strcmp(drv->name, "rtw88_8822ce") ||
       !strcmp(drv->name, "wl"));
}

static bool kpi_realtek_probe_allowed(const struct pci_driver *drv,
                                     const struct pci_dev *pdev) {
  const bool *enabled = NULL;
  const char *selected_bdf = NULL;
  struct linuxkpi_pci_info info;
  char bdf[16];

  if (!drv || !drv->name || !pdev || !pdev->sysdata)
    return false;
  if (!strcmp(drv->name, "r8169")) {
    enabled = &kpi_r8169;
    selected_bdf = kpi_r8169_bdf;
  } else if (!strcmp(drv->name, "rtw89_8852be")) {
    enabled = &kpi_rtw89_8852be;
    selected_bdf = kpi_rtw89_8852be_bdf;
  } else if (!strcmp(drv->name, "rtw88_8822ce")) {
    enabled = &kpi_rtw88_8822ce;
    selected_bdf = kpi_rtw88_8822ce_bdf;
  } else if (!strcmp(drv->name, "wl")) {
    enabled = &kpi_broadcom_wl;
    selected_bdf = kpi_broadcom_wl_bdf;
    if (!*enabled || pdev->vendor != 0x14e4 || pdev->device != 0x4365 ||
        (pdev->class >> 16) != 0x02)
      return false;
    if (!selected_bdf[0])
      return true;
    linuxkpi_pci_native_snapshot(pdev->sysdata, &info);
    snprintf(bdf, sizeof(bdf), "0000:%02x:%02x.%u", info.bus, info.slot,
             info.func);
    if (strcmp(selected_bdf, bdf) != 0) {
      kprintf("[KERNEL] LinuxKPI: wl skipped 14e4:4365 at %s (selected %s)\n",
              bdf, selected_bdf);
      return false;
    }
    return true;
  } else {
    return true;
  }
  if (!*enabled || pdev->vendor != 0x10ec || (pdev->class >> 16) != 0x02)
    return false;
  if (!selected_bdf[0])
    return enabled == &kpi_r8169;

  linuxkpi_pci_native_snapshot(pdev->sysdata, &info);
  snprintf(bdf, sizeof(bdf), "0000:%02x:%02x.%u", info.bus, info.slot,
           info.func);
  return !strcmp(selected_bdf, bdf);
}

/* Test support for test_phase6_link: amdgpu's probe fails while firmware and
 * rings are still missing (C4), and the driver core unbinds the device on
 * probe failure, so remember that the probe ran and what it returned. */
static bool kpi_amdgpu_probed;
static int kpi_amdgpu_probe_result;

bool linuxkpi_pci_amdgpu_probe_attempted(void) { return kpi_amdgpu_probed; }
int linuxkpi_pci_amdgpu_probe_result(void) { return kpi_amdgpu_probe_result; }

/* Test support for test_phase6_link: is a driver with this name registered?
 * The registry is append-only and boot-time only, so no locking is needed. */
bool linuxkpi_pci_driver_registered(const char *name) {
  struct kpi_pci_driver *node;

  if (!name)
    return false;
  list_for_each_entry(node, &kpi_pci_drivers, node)
    if (node->drv && node->drv->name && !strcmp(node->drv->name, name))
      return true;
  return false;
}

/* ── regions (conflict registry; native port I/O is raw in/out) ─────────── */

struct resource ioport_resource = {
    .name = "PCI/ISA PnP",
    .start = 0,
    .end = 0xFFFF,
    .flags = IORESOURCE_IO,
};

static struct resource *kpi_pci_region_parent(unsigned long flags) {
  return (flags & IORESOURCE_IO) ? &ioport_resource : &iomem_resource;
}

struct resource *__request_region(struct resource *parent,
                                  resource_size_t start, resource_size_t n,
                                  const char *name, int flags) {
  struct resource *res;
  resource_size_t end;

  if (!parent || !n)
    return NULL;
  end = start + n - 1;
  if (end < start)
    return NULL;

  for (res = parent->child; res; res = res->sibling) {
    if (res->end >= start && res->start <= end)
      return NULL; /* conflict */
  }

  res = kzalloc(sizeof(*res), GFP_KERNEL);
  if (!res)
    return NULL;

  res->name = name;
  res->start = start;
  res->end = end;
  res->flags = (unsigned long)flags;
  res->parent = parent;
  res->sibling = parent->child;
  parent->child = res;
  return res;
}

void __release_region(struct resource *parent, resource_size_t start,
                      resource_size_t n) {
  struct resource *res, *prev = NULL;
  resource_size_t end;

  if (!parent || !n)
    return;
  end = start + n - 1;

  for (res = parent->child; res; prev = res, res = res->sibling) {
    if (res->start == start && res->end == end) {
      if (prev)
        prev->sibling = res->sibling;
      else
        parent->child = res->sibling;
      kfree(res);
      return;
    }
  }
}

static void kpi_devm_release_region_action(void *data) {
  struct resource *res = data;

  if (res)
    __release_region(res->parent, res->start, res->end - res->start + 1);
}

struct resource *__devm_request_region(struct device *dev,
                                       struct resource *parent,
                                       resource_size_t start,
                                       resource_size_t n,
                                       const char *name) {
  struct resource *res;

  if (!dev)
    return NULL;
  res = __request_region(parent, start, n, name, 0);
  if (!res)
    return NULL;
  if (devm_add_action(dev, kpi_devm_release_region_action, res)) {
    __release_region(parent, start, n);
    return NULL;
  }
  return res;
}

void __devm_release_region(struct device *dev, struct resource *parent,
                           resource_size_t start, resource_size_t n) {
  (void)dev;
  __release_region(parent, start, n);
}

/* ── wrapper construction ───────────────────────────────────────────────── */

static void kpi_pci_dev_release(struct device *dev) {
  /* Wrappers are permanent; release only exists so device_unregister() would
   * have something to call if the lifetime model changes. */
  (void)dev;
}

static void kpi_pci_root_init(void) {
  memset(&kpi_root_bus, 0, sizeof(kpi_root_bus));
  kpi_root_bus.number = 0;
  INIT_LIST_HEAD(&kpi_root_bus.devices);
  INIT_LIST_HEAD(&kpi_root_bus.resources);
  INIT_LIST_HEAD(&kpi_root_bus.children);
  INIT_LIST_HEAD(&kpi_root_bus.slots);
  INIT_LIST_HEAD(&kpi_root_bus.node);
  kpi_pci_buses[0] = &kpi_root_bus;

  device_initialize(&kpi_root_bus.dev);
  dev_set_name(&kpi_root_bus.dev, "pci0000:00");
  kpi_root_bus.dev.bus = &pci_bus_type;
  kpi_root_bus.dev.release = kpi_pci_dev_release;
  /* Not device_add()ed (the native sysfs tree owns /sys/pci), but the kobject
   * must be named/non-NULL for child parents and sysfs links. */
  kpi_root_bus.dev.kobj.name = kpi_root_bus.dev.init_name;
}

static struct pci_bus *kpi_pci_bus_get(u8 number) {
  struct pci_bus *bus = kpi_pci_buses[number];

  if (bus)
    return bus;
  bus = kzalloc(sizeof(*bus), GFP_KERNEL);
  if (!bus)
    return NULL;
  bus->number = number;
  INIT_LIST_HEAD(&bus->devices);
  INIT_LIST_HEAD(&bus->resources);
  INIT_LIST_HEAD(&bus->children);
  INIT_LIST_HEAD(&bus->slots);
  INIT_LIST_HEAD(&bus->node);
  device_initialize(&bus->dev);
  dev_set_name(&bus->dev, "pci0000:%02x", number);
  bus->dev.bus = &pci_bus_type;
  bus->dev.release = kpi_pci_dev_release;
  bus->dev.kobj.name = bus->dev.init_name;
  kpi_pci_buses[number] = bus;
  return bus;
}

static void kpi_pci_link_buses(void) {
  for (int index = 0; index < kpi_dev_count; index++) {
    struct pci_dev *bridge = kpi_devs[index];
    struct pci_bus *child, *ancestor;
    bool cycle = false;
    u8 primary, secondary;

    if (bridge->hdr_type != PCI_HEADER_TYPE_BRIDGE ||
        pci_read_config_byte(bridge, PCI_PRIMARY_BUS, &primary) ||
        pci_read_config_byte(bridge, PCI_SECONDARY_BUS, &secondary) ||
        primary != bridge->bus->number || !secondary || secondary == primary)
      continue;
    child = kpi_pci_bus_get(secondary);
    if (!child || child->self)
      continue;
    for (ancestor = bridge->bus; ancestor; ancestor = ancestor->parent) {
      if (ancestor == child) {
        cycle = true;
        break;
      }
    }
    if (cycle)
      continue;
    child->parent = bridge->bus;
    child->primary = primary;
    child->self = bridge;
    child->bridge = &bridge->dev;
    child->dev.parent = &bridge->dev;
    child->dev.kobj.parent = &bridge->dev.kobj;
    bridge->subordinate = child;
    list_add_tail(&child->node, &bridge->bus->children);
  }
  for (int index = 0; index < kpi_dev_count; index++) {
    struct pci_dev *pdev = kpi_devs[index];

    pdev->dev.parent = pdev->bus->self ? &pdev->bus->self->dev
                                       : &pdev->bus->dev;
    pdev->dev.kobj.parent = &pdev->dev.parent->kobj;
  }
}

static struct pci_dev *kpi_pci_dev_new(void *handle) {
  struct linuxkpi_pci_info info;
  struct pci_dev *pdev;
  int i;

  linuxkpi_pci_native_snapshot(handle, &info);
  pdev = kzalloc(sizeof(*pdev), GFP_KERNEL);
  if (!pdev)
    return NULL;

  pdev->sysdata = handle;
  pdev->bus = kpi_pci_bus_get(info.bus);
  if (!pdev->bus) {
    kfree(pdev);
    return NULL;
  }
  pdev->devfn = (unsigned int)((info.slot << 3) | (info.func & 0x7));
  pdev->vendor = info.vendor_id;
  pdev->device = info.device_id;
  pdev->subsystem_vendor = info.subsystem_vendor;
  pdev->subsystem_device = info.subsystem_device;
  pdev->class = ((unsigned int)info.class_code << 16) |
                ((unsigned int)info.subclass << 8) | info.prog_if;
  pdev->revision = info.revision;
  pdev->hdr_type = (u8)(info.header_type & 0x7F);
  pdev->multifunction = (info.header_type & 0x80) ? 1 : 0;
  pdev->irq = info.irq_line;
  pdev->pin = info.irq_pin;
  pdev->current_state = PCI_UNKNOWN;
  pdev->cfg_size = linuxkpi_pci_config_size(handle);
  pdev->error_state = pci_channel_io_normal;
  atomic_set(&pdev->enable_cnt, 0);
  spin_lock_init(&pdev->pcie_cap_lock);

  device_initialize(&pdev->dev);
  pdev->dev.bus = &pci_bus_type;
  pdev->dev.parent = &pdev->bus->dev;
  pdev->dev.release = kpi_pci_dev_release;
  pdev->dev.dma_mask = 0xFFFFFFFFULL;
  pdev->dev.coherent_dma_mask = 0xFFFFFFFFULL;
  dev_set_name(&pdev->dev, "0000:%02x:%02x.%x", info.bus, info.slot,
               info.func);
  /* Attach the wrapper to the native PCI sysfs directory so driver dev_groups
   * (and sysfs_create_file on this device) materialize under
   * /sys/bus/pci/devices/<bdf>. */
  {
    char path[64];

    snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s",
             pci_name(pdev));
    pdev->dev.kobj.sd = (struct kernfs_node *)asc_sysfs_dir_by_path(path);
  }
  device_register(&pdev->dev);

  /* Decode BARs into struct resource; 64-bit BARs consume two raw dwords. */
  for (i = 0; i < 6; i++) {
    struct resource *res = &pdev->resource[i];
    u32 raw = info.bar_raw[i];

    if (!raw || raw == 0xFFFFFFFFu)
      continue;

    if (raw & 1u) {
      res->flags = IORESOURCE_IO;
    } else {
      res->flags = IORESOURCE_MEM;
      if (((raw >> 1) & 3u) == 2u)
        res->flags |= IORESOURCE_MEM_64;
      if (raw & 8u)
        res->flags |= IORESOURCE_PREFETCH;
    }
    res->start = (resource_size_t)info.bar_phys[i];
    res->end = info.bar_size[i] ? res->start + info.bar_size[i] - 1
                                : res->start;
    if (((raw >> 1) & 3u) == 2u)
      i++; /* skip the high dword of a 64-bit BAR */
  }

  pdev->pm_cap = pci_find_capability(pdev, PCI_CAP_ID_PM);
  if (pdev->pm_cap) {
    u16 pmcsr;
    if (!pci_read_config_word(pdev, pdev->pm_cap + PCI_PM_CTRL, &pmcsr) &&
        pmcsr != 0xffff)
      pdev->current_state = pmcsr & PCI_PM_CTRL_STATE_MASK;
  } else {
    pdev->current_state = PCI_D0; /* no PM capability: always powered */
  }
  pdev->pcie_cap = pci_find_capability(pdev, PCI_CAP_ID_EXP);
  pdev->msi_cap = pci_find_capability(pdev, PCI_CAP_ID_MSI);
  pdev->msix_cap = pci_find_capability(pdev, PCI_CAP_ID_MSIX);
  if (pdev->pcie_cap) {
    u16 flags = 0;

    pcie_capability_read_word(pdev, PCI_EXP_FLAGS, &flags);
    pdev->pcie_flags_reg = flags;
  }
  pm_runtime_set_active(&pdev->dev);
  pm_runtime_forbid(&pdev->dev);
  pm_runtime_enable(&pdev->dev);
  list_add_tail(&pdev->bus_list, &pdev->bus->devices);
  return pdev;
}

void linuxkpi_pci_scan(void) {
  int native_count, i;

  if (kpi_pci_scanned)
    return;
  kpi_pci_scanned = true;

  kpi_pci_root_init();

  native_count = linuxkpi_pci_native_count();
  if (native_count <= 0) {
    kprintf("%s", ("[KERNEL] LinuxKPI: PCI scan found no devices\n"));
    return;
  }

  kpi_devs = kzalloc(sizeof(*kpi_devs) * (size_t)native_count, GFP_KERNEL);
  if (!kpi_devs) {
    kprintf("%s", ("[WARN] LinuxKPI: PCI wrapper array allocation failed\n"));
    return;
  }

  for (i = 0; i < native_count; i++) {
    void *handle = linuxkpi_pci_native_get(i);
    struct pci_dev *pdev;

    if (!handle)
      continue;
    pdev = kpi_pci_dev_new(handle);
    if (pdev)
      kpi_devs[kpi_dev_count++] = pdev;
  }
  kpi_pci_link_buses();

  kprintf("[KERNEL] LinuxKPI: PCI %d wrapper(s) over %d native device(s)\n",
        kpi_dev_count, native_count);
}

/* ── driver registry ────────────────────────────────────────────────────── */

static bool kpi_pci_match_one(const struct pci_device_id *id,
                              const struct pci_dev *pdev) {
  if (id->vendor != PCI_ANY_ID && id->vendor != pdev->vendor)
    return false;
  if (id->device != PCI_ANY_ID && id->device != pdev->device)
    return false;
  if (id->subvendor != PCI_ANY_ID &&
      id->subvendor != pdev->subsystem_vendor)
    return false;
  if (id->subdevice != PCI_ANY_ID &&
      id->subdevice != pdev->subsystem_device)
    return false;
  if ((pdev->class ^ id->class) & id->class_mask)
    return false;
  return true;
}

const struct pci_device_id *pci_match_id(const struct pci_device_id *ids,
                                         struct pci_dev *dev) {
  if (!ids || !dev)
    return NULL;

  while (ids->vendor || ids->device || ids->subvendor || ids->subdevice ||
         ids->class_mask) {
    if (kpi_pci_match_one(ids, dev))
      return ids;
    ids++;
  }
  return NULL;
}

extern bool linuxkpi_nouveau_device_registered(struct pci_dev *) __attribute__((weak));
extern void linuxkpi_netdev_fail_next_register(int) __attribute__((weak));
extern unsigned linuxkpi_netdev_registered_count(void) __attribute__((weak));

static bool kpi_pci_irq_vectors_allocated(struct pci_dev *dev);

struct kpi_probe_usage {
  struct linuxkpi_firmware_usage firmware;
  unsigned long maps, irqs, queues, netdevs;
  int enables;
};

static void kpi_probe_usage(struct pci_dev *pdev, struct kpi_probe_usage *usage) {
  linuxkpi_firmware_usage(&usage->firmware);
  usage->maps = linuxkpi_vmap_live_areas();
  usage->irqs = linuxkpi_irq_live_actions();
  usage->queues = linuxkpi_workqueue_live_count();
  usage->enables = atomic_read(&pdev->enable_cnt);
  usage->netdevs = linuxkpi_netdev_registered_count
      ? linuxkpi_netdev_registered_count() : 0;
}

static void kpi_probe_cleanup_check(struct pci_dev *pdev,
                                    const char *name,
                                    const struct kpi_probe_usage *before) {
  struct kpi_probe_usage after;
  bool clean;
  kpi_probe_usage(pdev, &after);
  clean = before->firmware.headers == after.firmware.headers &&
          before->firmware.buffers == after.firmware.buffers &&
          before->firmware.bytes == after.firmware.bytes &&
          before->maps == after.maps && before->irqs == after.irqs &&
          before->queues == after.queues && before->enables == after.enables &&
          before->netdevs == after.netdevs &&
          !pdev->driver && !pdev->dev.driver && !pci_get_drvdata(pdev) &&
          list_empty(&pdev->dev.devres_head) && !pdev->msi_enabled &&
          !pdev->msix_enabled && !kpi_pci_irq_vectors_allocated(pdev) &&
          !pdev->is_msi_managed;
  if (!strcmp(name, "nouveau"))
    clean = clean && linuxkpi_nouveau_device_registered &&
            !linuxkpi_nouveau_device_registered(pdev);
  kprintf("[%s] LinuxKPI: %s failed-probe cleanup headers=%lu/%lu "
        "buffers=%lu/%lu bytes=%lu/%lu maps=%lu/%lu IRQ=%lu/%lu "
        "queues=%lu/%lu netdevs=%lu/%lu enables=%d/%d vectors=%d "
        "unbound=%d\n",
        clean ? "  OK  " : "FAIL", name,
        before->firmware.headers, after.firmware.headers,
        before->firmware.buffers, after.firmware.buffers,
        before->firmware.bytes, after.firmware.bytes, before->maps, after.maps,
        before->irqs, after.irqs, before->queues, after.queues,
        before->netdevs, after.netdevs, before->enables, after.enables,
        kpi_pci_irq_vectors_allocated(pdev), !pdev->driver);
}

static void *kpi_i915_post_probe_drm;
static struct delayed_work kpi_i915_post_probe_work;

static void kpi_i915_post_probe_fn(struct work_struct *work) {
  extern void linuxkpi_backlight_ensure_on(void);
  extern void drm_client_setup(void *dev, const void *format);
  void *drm = __atomic_exchange_n(&kpi_i915_post_probe_drm, NULL,
                                  __ATOMIC_ACQ_REL);
  (void)work;
  linuxkpi_backlight_ensure_on();
  if (drm) {
    drm_client_setup(drm, NULL);
  }
}

static void kpi_pci_probe_device(struct pci_driver *drv,
                                 struct pci_dev *pdev) {
  const struct pci_device_id *id = NULL;
  struct kpi_probe_usage before;
  bool check_cleanup = kpi_nouveau_probe_cleanup_test && !strcmp(drv->name, "nouveau");
  bool r8169_fail_test = false;
  int ret;

  if (!pdev || pdev->driver)
    return;
  if (!strcmp(drv->name, "i915")) {
    /* Selected device only: BARs validated, stolen range published and
     * firmware console quiesced by the gate. Falls through to the common
     * probe/unwind path below. */
    if (!kpi_i915_probe_allowed(drv, pdev, &id))
      return;
  }
  if (!strcmp(drv->name, "nouveau") && !kpi_nouveau_probe_allowed(pdev))
    return;
  if (!kpi_realtek_probe_allowed(drv, pdev))
    return;
  if (!id) {
    id = pci_match_id(drv->id_table, pdev);
    if (!id)
      return;
  }

  /* Device-manager ownership is claimed under the same native device lock
   * used by dm_bind_device(). This closes the race with native and user
   * driver binds; the sysfs Linux driver symlink is publication only. */
  bool claim_native = kpi_realtek_driver(drv);
  if (claim_native &&
      !linuxkpi_pci_native_claim(pdev->sysdata, drv->name)) {
    kprintf("[KERNEL] LinuxKPI: pci %s skipped %s; native device already owned\n",
          drv->name, pci_name(pdev));
    return;
  }

  pdev->driver = drv;
  pdev->dev.driver = &drv->driver;
  if (!drv->probe) {
    linuxkpi_pci_native_driver(pdev->sysdata, drv->name);
    return;
  }

  if (!strcmp(drv->name, "nouveau")) {
    kpi_nouveau_probed = true;
    kprintf("[NOUVEAU] probe begin %s vendor=%04x device=%04x irq=%u\n",
          pci_name(pdev), pdev->vendor, pdev->device, pdev->irq);
    for (int bar = 0; bar < 6; bar++)
      kprintf("[NOUVEAU] BAR%d start=%llx size=%llx flags=%lx\n", bar,
            (unsigned long long)pci_resource_start(pdev, bar),
            (unsigned long long)pci_resource_len(pdev, bar),
            (unsigned long)pci_resource_flags(pdev, bar));
  }
  if (kpi_r8169_probe_fail_test && !strcmp(drv->name, "r8169") &&
      linuxkpi_netdev_fail_next_register) {
    /* One shot: the retry below must take the normal path. */
    kpi_r8169_probe_fail_test = false;
    r8169_fail_test = check_cleanup = true;
    linuxkpi_netdev_fail_next_register(-EIO);
  }
  if (check_cleanup)
    kpi_probe_usage(pdev, &before);
  pm_runtime_get_sync(&pdev->dev);
  ret = drv->probe(pdev, id);
  if (!strcmp(drv->name, "i915"))
    kprintf("[I915] probe end %s result=%d\n", pci_name(pdev), ret);
  if (!strcmp(drv->name, "nouveau"))
    kprintf("[NOUVEAU] probe end %s result=%d\n", pci_name(pdev), ret);
  if (!strcmp(drv->name, "amdgpu")) {
    kpi_amdgpu_probed = true;
    kpi_amdgpu_probe_result = ret;
  }
  if (ret) {
    pm_runtime_put_noidle(&pdev->dev);
    kprintf("[KERNEL] LinuxKPI: pci %s probe %s failed: %d\n", drv->name,
          pci_name(pdev), ret);
    /* Permanent PCI wrappers never reach device_unregister(). Match the
     * driver core's failed-probe unwind here, including managed DRM/IRQs. */
    devres_release_all(&pdev->dev);
    pci_set_drvdata(pdev, NULL);
    pdev->driver = NULL;
    pdev->dev.driver = NULL;
    if (claim_native)
      linuxkpi_pci_native_release(pdev->sysdata, drv->name);
    if (check_cleanup)
      kpi_probe_cleanup_check(pdev, drv->name, &before);
    if (r8169_fail_test) {
      kprintf("[KERNEL] LinuxKPI: pci r8169 retrying %s after failed probe\n",
            pci_name(pdev));
      kpi_pci_probe_device(drv, pdev);
    }
    return;
  }

  /* Driver-level sysfs groups appear on a successful bind and disappear on
   * unbind, like the upstream driver core. */
  device_add_groups(&pdev->dev, drv->driver.dev_groups);
  linuxkpi_pci_native_driver(pdev->sysdata, drv->name);

  /* i915 only calls drm_client_setup_with_color_mode() from intel_fbdev.c,
   * which is compiled out without CONFIG_DRM_FBDEV_EMULATION. Defer both the
   * zero-brightness backlight raise and drm_client_setup() onto the system
   * workqueue so linuxkpi_run_initcalls() always returns and reaches init
   * with full logs visible even if an initial modeset stalls on hardware. */
  if (!strcmp(drv->name, "i915")) {
    void *drm = pci_get_drvdata(pdev);
    if (drm) {
      __atomic_store_n(&kpi_i915_post_probe_drm, drm, __ATOMIC_RELEASE);
      INIT_DELAYED_WORK(&kpi_i915_post_probe_work, kpi_i915_post_probe_fn);
      queue_delayed_work(system_unbound_wq, &kpi_i915_post_probe_work,
                         msecs_to_jiffies(250));
    }
  }
}

int __pci_register_driver(struct pci_driver *drv, struct module *owner,
                          const char *mod_name) {
  struct kpi_pci_driver *node;
  int i;

  (void)owner;
  (void)mod_name;
  if (!drv || !drv->name)
    return -EINVAL;

  if (!drv->driver.name) {
    drv->driver.name = drv->name;
    drv->driver.bus = &pci_bus_type;
  }

  node = kzalloc(sizeof(*node), GFP_KERNEL);
  if (!node)
    return -ENOMEM;
  node->drv = drv;
  list_add_tail(&node->node, &kpi_pci_drivers);

  if (!strcmp(drv->name, "i915")) {
    if (kpi_i915_probe_test) {
      kpi_i915_test_selection(drv);
      kpi_i915_test_stolen();
    }
  }

  /* Phase 6 C2 boot-safety gate: see kpi_amdgpu above. */
  if (!kpi_amdgpu && !strcmp(drv->name, "amdgpu"))
    return 0;

  for (i = 0; i < kpi_dev_count; i++)
    kpi_pci_probe_device(drv, kpi_devs[i]);
  return 0;
}

/* Native shutdown runs while interrupts and scheduler waits still work.
 * Failed probes are unbound and must never receive a shutdown callback. */
void linuxkpi_pci_shutdown(void) {
  static int started;
  int i;

  if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL))
    return;
  if (kpi_nouveau_remove_on_shutdown) {
    for (i = kpi_dev_count - 1; i >= 0; i--) {
      struct pci_dev *pdev = kpi_devs[i];
      struct pci_driver *drv = pdev ? pdev->driver : NULL;
    uint32_t expected_id, config_before, config_after;
    uint8_t irq_pin;
    bool config_ok;

      if (!drv || strcmp(drv->name, "nouveau") ||
          !kpi_nouveau_probe_allowed(pdev))
        continue;
    expected_id = ((uint32_t)pdev->device << 16) | pdev->vendor;
    config_before = linuxkpi_pci_config_read32(pdev->sysdata, 0x00);
      kprintf("[KERNEL] LinuxKPI: Nouveau shutdown remove begin %s\n",
            pci_name(pdev));
      pci_unregister_driver(drv);
    config_after = linuxkpi_pci_config_read32(pdev->sysdata, 0x00);
    irq_pin = linuxkpi_pci_config_read8(pdev->sysdata, 0x3d);
    config_ok = config_before == expected_id &&
        config_after == expected_id && irq_pin >= 1 && irq_pin <= 4;
    kprintf("[%s] LinuxKPI: Nouveau shutdown PCI pre-handoff %s "
      "id=%08x->%08x irq_pin=%u\n",
      config_ok ? "  OK  " : "WARN ", pci_name(pdev), config_before,
      config_after, irq_pin);
      kprintf("[KERNEL] LinuxKPI: Nouveau shutdown remove complete %s\n",
            pci_name(pdev));
      break;
    }
  }
  for (i = kpi_dev_count - 1; i >= 0; i--) {
    struct pci_dev *pdev = kpi_devs[i];
    struct pci_driver *drv = pdev ? pdev->driver : NULL;

    if (!drv || !drv->shutdown)
      continue;
    kprintf("[KERNEL] LinuxKPI: shutting down pci %s %s\n",
          drv->name, pci_name(pdev));
    drv->shutdown(pdev);
    kprintf("[KERNEL] LinuxKPI: pci %s %s shutdown complete\n",
          drv->name, pci_name(pdev));
  }
}

void pci_unregister_driver(struct pci_driver *drv) {
  struct kpi_pci_driver *node, *tmp;
  int i;

  if (!drv)
    return;

  list_for_each_entry_safe(node, tmp, &kpi_pci_drivers, node) {
    if (node->drv != drv)
      continue;

    for (i = 0; i < kpi_dev_count; i++) {
      struct pci_dev *pdev = kpi_devs[i];

      if (!pdev || pdev->driver != drv)
        continue;
      device_remove_groups(&pdev->dev, drv->driver.dev_groups);
      if (drv->remove)
        drv->remove(pdev);
      devres_release_all(&pdev->dev);
      pci_set_drvdata(pdev, NULL);
      linuxkpi_pci_native_driver(pdev->sysdata, NULL);
      pdev->driver = NULL;
      pdev->dev.driver = NULL;
      /* Keep native ownership reserved through remove, resource release and
       * sysfs unpublication. Only then may a native driver bind. */
      if (kpi_realtek_driver(drv))
        linuxkpi_pci_native_release(pdev->sysdata, drv->name);
    }

    list_del(&node->node);
    kfree(node);
  }
}

struct pci_driver *pci_dev_driver(const struct pci_dev *dev) {
  return dev ? dev->driver : NULL;
}

/* ── configuration space / capabilities ─────────────────────────────────── */

static bool kpi_pci_cfg_ok(const struct pci_dev *dev, int where, int width) {
  /* Native CF8/CFC accesses only cover 256 bytes. Do not report success
   * for dropped writes, misaligned accesses, or overflowed offsets. */
  return dev && dev->sysdata && where >= 0 &&
         where <= dev->cfg_size - width && !(where & (width - 1));
}

int pci_read_config_byte(const struct pci_dev *dev, int where, u8 *val) {
  if (!val || !kpi_pci_cfg_ok(dev, where, 1))
    return PCIBIOS_BAD_REGISTER_NUMBER;
  *val = linuxkpi_pci_config_read8(dev->sysdata, (unsigned short)where);
  return PCIBIOS_SUCCESSFUL;
}

int pci_read_config_word(const struct pci_dev *dev, int where, u16 *val) {
  if (!val || !kpi_pci_cfg_ok(dev, where, 2))
    return PCIBIOS_BAD_REGISTER_NUMBER;
  *val = linuxkpi_pci_config_read16(dev->sysdata, (unsigned short)where);
  return PCIBIOS_SUCCESSFUL;
}

int pci_read_config_dword(const struct pci_dev *dev, int where, u32 *val) {
  if (!val || !kpi_pci_cfg_ok(dev, where, 4))
    return PCIBIOS_BAD_REGISTER_NUMBER;
  *val = linuxkpi_pci_config_read32(dev->sysdata, (unsigned short)where);
  return PCIBIOS_SUCCESSFUL;
}

int pci_write_config_byte(const struct pci_dev *dev, int where, u8 val) {
  if (!kpi_pci_cfg_ok(dev, where, 1))
    return PCIBIOS_BAD_REGISTER_NUMBER;
  linuxkpi_pci_config_write8(dev->sysdata, (unsigned short)where, val);
  return PCIBIOS_SUCCESSFUL;
}

int pci_write_config_word(const struct pci_dev *dev, int where, u16 val) {
  if (!kpi_pci_cfg_ok(dev, where, 2))
    return PCIBIOS_BAD_REGISTER_NUMBER;
  linuxkpi_pci_config_write16(dev->sysdata, (unsigned short)where, val);
  return PCIBIOS_SUCCESSFUL;
}

int pci_write_config_dword(const struct pci_dev *dev, int where, u32 val) {
  if (!kpi_pci_cfg_ok(dev, where, 4))
    return PCIBIOS_BAD_REGISTER_NUMBER;
  linuxkpi_pci_config_write32(dev->sysdata, (unsigned short)where, val);
  return PCIBIOS_SUCCESSFUL;
}

u8 pci_find_capability(struct pci_dev *dev, int cap) {
  if (!dev || !dev->sysdata)
    return 0;
  return linuxkpi_pci_find_capability(dev->sysdata, (u8)cap);
}

u8 pci_find_next_capability(struct pci_dev *dev, u8 pos, int cap) {
  int ttl = 48;
  u16 ent;

  if (!dev || pos < 0x40 || pos > 0xfc ||
      pci_read_config_byte(dev, pos + 1, &pos) != PCIBIOS_SUCCESSFUL)
    return 0;
  while (ttl-- && pos >= 0x40) {
    pos &= ~3u;
    if (pci_read_config_word(dev, pos, &ent) != PCIBIOS_SUCCESSFUL)
      break;
    if ((ent & 0xff) == 0xff)
      break;
    if ((ent & 0xFF) == cap)
      return pos;
    pos = (u8)((ent >> 8) & 0xFF);
    if (!pos)
      break;
  }
  return 0;
}

u16 pci_find_next_ext_capability(struct pci_dev *dev, u16 pos, int cap) {
  int ttl;
  u16 start = pos;
  u32 header;

  if (!dev || !dev->sysdata || dev->cfg_size <= 0x100)
    return 0;
  ttl = (dev->cfg_size - 0x100) / 8;
  if (pos && (pos < 0x100 || pos & 3))
    return 0;
  if (pos < 0x100)
    pos = 0x100;

  while (ttl-- && pos >= 0x100) {
    if (pci_read_config_dword(dev, pos, &header) != PCIBIOS_SUCCESSFUL)
      return 0;
    if (header == 0 || header == 0xFFFFFFFFu)
      return 0;
    if ((header & 0xFFFF) == (u32)cap && pos != start)
      return pos;
    pos = (u16)((header >> 20) & 0xFFC);
    if (pos < 0x100)
      break;
  }
  return 0;
}

u16 pci_find_ext_capability(struct pci_dev *dev, int cap) {
  return pci_find_next_ext_capability(dev, 0, cap);
}

int pcie_capability_read_word(struct pci_dev *dev, int pos, u16 *val) {
  if (!val)
    return -EINVAL;
  *val = 0;
  if (!dev || !dev->pcie_cap || pos < 0)
    return -EINVAL;
  if (pci_read_config_word(dev, dev->pcie_cap + pos, val) !=
      PCIBIOS_SUCCESSFUL)
    return -EINVAL;
  return 0;
}

int pcie_capability_read_dword(struct pci_dev *dev, int pos, u32 *val) {
  if (!val)
    return -EINVAL;
  *val = 0;
  if (!dev || !dev->pcie_cap || pos < 0)
    return -EINVAL;
  if (pci_read_config_dword(dev, dev->pcie_cap + pos, val) !=
      PCIBIOS_SUCCESSFUL)
    return -EINVAL;
  return 0;
}

int pcie_capability_write_word(struct pci_dev *dev, int pos, u16 val) {
  if (!dev || !dev->pcie_cap || pos < 0)
    return -EINVAL;
  if (pci_write_config_word(dev, dev->pcie_cap + pos, val) !=
      PCIBIOS_SUCCESSFUL)
    return -EINVAL;
  return 0;
}

int pcie_capability_write_dword(struct pci_dev *dev, int pos, u32 val) {
  if (!dev || !dev->pcie_cap || pos < 0)
    return -EINVAL;
  if (pci_write_config_dword(dev, dev->pcie_cap + pos, val) !=
      PCIBIOS_SUCCESSFUL)
    return -EINVAL;
  return 0;
}

int pcie_capability_clear_and_set_word_unlocked(struct pci_dev *dev, int pos,
                                                u16 clear, u16 set) {
  u16 val;
  int ret;

  ret = pcie_capability_read_word(dev, pos, &val);
  if (ret)
    return ret;
  val &= ~clear;
  val |= set;
  return pcie_capability_write_word(dev, pos, val);
}

int pcie_capability_clear_and_set_word_locked(struct pci_dev *dev, int pos,
                                              u16 clear, u16 set) {
  unsigned long flags;
  int ret;

  if (!dev)
    return -EINVAL;
  spin_lock_irqsave(&dev->pcie_cap_lock, flags);
  ret = pcie_capability_clear_and_set_word_unlocked(dev, pos, clear, set);
  spin_unlock_irqrestore(&dev->pcie_cap_lock, flags);
  return ret;
}

int pcie_capability_clear_and_set_dword(struct pci_dev *dev, int pos,
                                        u32 clear, u32 set) {
  u32 val;
  int ret;

  ret = pcie_capability_read_dword(dev, pos, &val);
  if (ret)
    return ret;
  val &= ~clear;
  val |= set;
  return pcie_capability_write_dword(dev, pos, val);
}

/* ── enable / bus master ────────────────────────────────────────────────── */

static bool kpi_pci_has_flag(const struct pci_dev *dev, unsigned long flag) {
  int i;

  for (i = 0; i < PCI_STD_NUM_BARS; i++) {
    if (dev->resource[i].flags & flag)
      return true;
  }
  return false;
}

static void kpi_pci_setup_legacy_intx(struct pci_dev *dev);
static void kpi_pci_teardown_legacy_intx(struct pci_dev *dev);

static int kpi_pci_do_enable(struct pci_dev *dev, bool want_io, bool want_mem) {
  u16 set = 0, clear = 0;

  if (!dev)
    return -EINVAL;
  /* Command decoding cannot power up a D3/unknown function. */
  if (dev->current_state != PCI_D0)
    return -ENOTSUPP;

  if (want_io)
    set |= PCI_COMMAND_IO;
  else
    clear |= PCI_COMMAND_IO;
  if (want_mem)
    set |= PCI_COMMAND_MEMORY;
  else
    clear |= PCI_COMMAND_MEMORY;

  if (atomic_read(&dev->enable_cnt) == 0) {
    linuxkpi_pci_command_update(dev->sysdata, set, clear);
    kpi_pci_setup_legacy_intx(dev);
  }

  atomic_inc(&dev->enable_cnt);
  return 0;
}

int pci_enable_device(struct pci_dev *dev) {
  if (!dev)
    return -EINVAL;
  return kpi_pci_do_enable(dev, kpi_pci_has_flag(dev, IORESOURCE_IO),
                           kpi_pci_has_flag(dev, IORESOURCE_MEM));
}

int pci_enable_device_io(struct pci_dev *dev) {
  return kpi_pci_do_enable(dev, true, false);
}

int pci_enable_device_mem(struct pci_dev *dev) {
  return kpi_pci_do_enable(dev, false, true);
}

int pci_reenable_device(struct pci_dev *dev) {
  if (!dev)
    return -EINVAL;
  pci_disable_device(dev);
  return pci_enable_device(dev);
}

/* ── power management (inert bookkeeping, Phase 5 C5) ───────────────────── */

/* Transition PCI device power state via the PCI PM capability (D0 <-> D3hot).
 * PCI_D3cold falls back to PCI_D3hot until ACPI _PR3 power resources exist. */
int pci_set_power_state(struct pci_dev *dev, pci_power_t state) {
  u16 pmcsr;
  pci_power_t hw_state;

  if (!dev || state < PCI_D0 || state > PCI_D3cold)
    return -EINVAL;
  if (state == dev->current_state)
    return 0;
  if (!dev->pm_cap)
    return -ENOTSUPP;

  hw_state = (state == PCI_D3cold) ? PCI_D3hot : state;
  if (pci_read_config_word(dev, dev->pm_cap + PCI_PM_CTRL, &pmcsr) ||
      pmcsr == 0xffff)
    return -EIO;

  pmcsr = (u16)((pmcsr & ~PCI_PM_CTRL_STATE_MASK) |
                ((u16)hw_state & PCI_PM_CTRL_STATE_MASK));
  if (pci_write_config_word(dev, dev->pm_cap + PCI_PM_CTRL, pmcsr))
    return -EIO;

  if (hw_state == PCI_D3hot || dev->current_state == PCI_D3hot ||
      dev->current_state == PCI_D3cold)
    msleep(10);

  dev->current_state = hw_state;
  return 0;
}

pci_power_t pci_choose_state(struct pci_dev *dev, pm_message_t state) {
  (void)dev;
  (void)state;
  return PCI_D0;
}

int pci_wake_from_d3(struct pci_dev *dev, bool enable) {
  if (!dev)
    return -EINVAL;
  return enable ? -ENOTSUPP : 0;
}

void pci_disable_device(struct pci_dev *dev) {
  if (!dev)
    return;
  /* Failed probe paths may disable an already disabled device. Linux treats
   * that as a no-op; never underflow the enable nesting count. */
  if (atomic_read(&dev->enable_cnt) <= 0)
    return;
  if (atomic_dec_and_test(&dev->enable_cnt)) {
    /* Linux x86 do_pci_disable_device() stops DMA but preserves BAR
     * decoding. Nouveau's failed-probe path disables before deleting its
     * DRM/NVKM device; that destructor still needs MMIO register access. */
    linuxkpi_pci_set_bus_mastering(dev->sysdata, 0);
    dev->is_busmaster = 0;
    kpi_pci_teardown_legacy_intx(dev);
  }
}

static void kpi_pcim_disable_action(void *data) {
  struct pci_dev *pdev = data;
  pci_disable_device(pdev);
  pdev->is_managed = 0;
}

int pcim_enable_device(struct pci_dev *pdev) {
  int ret;

  if (!pdev)
    return -EINVAL;
  if (pdev->is_managed)
    return 0;

  ret = pci_enable_device(pdev);
  if (ret)
    return ret;
  ret = devm_add_action_or_reset(&pdev->dev, kpi_pcim_disable_action, pdev);
  if (ret)
    return ret;
  pdev->is_managed = 1;
  return 0;
}

void pcim_pin_device(struct pci_dev *pdev) { (void)pdev; }

int pcim_set_mwi(struct pci_dev *pdev) {
  /* The native PCI core does not configure the cache line size for MWI.
   * Drivers can keep using ordinary memory writes. */
  return pdev ? -EOPNOTSUPP : -EINVAL;
}

bool pci_dev_run_wake(struct pci_dev *pdev) {
  (void)pdev;
  return false; /* Runtime PCI wake is unavailable in this profile. */
}

int pci_prepare_to_sleep(struct pci_dev *pdev) {
  return pdev ? -EOPNOTSUPP : -EINVAL;
}

int pci_status_get_and_clear_errors(struct pci_dev *pdev) {
  u16 status;
  if (pci_read_config_word(pdev, PCI_STATUS, &status))
    return -EIO;
  status &= PCI_STATUS_ERROR_BITS;
  if (status && pci_write_config_word(pdev, PCI_STATUS, status))
    return -EIO;
  return status;
}

void pci_set_master(struct pci_dev *dev) {
  if (!dev)
    return;
  linuxkpi_pci_command_update(dev->sysdata, PCI_COMMAND_MASTER, 0);
  dev->is_busmaster = 1;
}

void pci_clear_master(struct pci_dev *dev) {
  if (!dev)
    return;
  linuxkpi_pci_command_update(dev->sysdata, 0, PCI_COMMAND_MASTER);
  dev->is_busmaster = 0;
}

/* ── region requests ────────────────────────────────────────────────────── */

int pci_request_region(struct pci_dev *pdev, int bar, const char *res_name) {
  struct resource *res;
  struct resource *parent, *child;
  resource_size_t size;

  if (!pdev || bar < 0 || bar >= PCI_STD_NUM_BARS)
    return -EINVAL;
  res = &pdev->resource[bar];
  if (!res->flags)
    return -EINVAL;
  if (res->flags & IORESOURCE_BUSY)
    return -EBUSY;

  size = resource_size(res);
  parent = kpi_pci_region_parent(res->flags);
  child = __request_region(parent, res->start, size, res_name, 0);
  if (!child)
    return -EBUSY;
  res->flags |= IORESOURCE_BUSY;

  if (pdev->is_managed) {
    if (devm_add_action(&pdev->dev, kpi_devm_release_region_action, child)) {
      __release_region(parent, res->start, size);
      res->flags &= ~IORESOURCE_BUSY;
      return -ENOMEM;
    }
  }
  return 0;
}

void pci_release_region(struct pci_dev *pdev, int bar) {
  struct resource *res;

  if (!pdev || bar < 0 || bar >= PCI_STD_NUM_BARS)
    return;
  res = &pdev->resource[bar];
  if (!(res->flags & IORESOURCE_BUSY))
    return;
  __release_region(kpi_pci_region_parent(res->flags), res->start,
                   resource_size(res));
  res->flags &= ~IORESOURCE_BUSY;
}

static int kpi_pci_request_selected(struct pci_dev *pdev, int bars,
                                    const char *name) {
  int i, ret;

  for (i = 0; i < PCI_STD_NUM_BARS; i++) {
    if (!(bars & (1 << i)))
      continue;
    ret = pci_request_region(pdev, i, name);
    if (ret) {
      for (i--; i >= 0; i--) {
        if (bars & (1 << i))
          pci_release_region(pdev, i);
      }
      return ret;
    }
  }
  return 0;
}

static void kpi_pci_release_selected(struct pci_dev *pdev, int bars) {
  int i;

  for (i = 0; i < PCI_STD_NUM_BARS; i++) {
    if (bars & (1 << i))
      pci_release_region(pdev, i);
  }
}

static int kpi_pci_all_bars(const struct pci_dev *pdev) {
  int bars = 0, i;

  for (i = 0; i < PCI_STD_NUM_BARS; i++) {
    if (pdev->resource[i].flags)
      bars |= 1 << i;
  }
  return bars;
}

int pci_select_bars(struct pci_dev *dev, unsigned long flags) {
  int bars = 0, i;

  if (!dev)
    return 0;
  for (i = 0; i < PCI_STD_NUM_BARS; i++) {
    if (pci_resource_flags(dev, i) & flags)
      bars |= 1 << i;
  }
  return bars;
}

int pci_request_regions(struct pci_dev *pdev, const char *res_name) {
  if (!pdev)
    return -EINVAL;
  return kpi_pci_request_selected(pdev, kpi_pci_all_bars(pdev), res_name);
}

int pci_request_regions_exclusive(struct pci_dev *pdev, const char *res_name) {
  return pci_request_regions(pdev, res_name);
}

void pci_release_regions(struct pci_dev *pdev) {
  if (!pdev)
    return;
  kpi_pci_release_selected(pdev, kpi_pci_all_bars(pdev));
}

int pci_request_selected_regions(struct pci_dev *pdev, int bars,
                                 const char *res_name) {
  return kpi_pci_request_selected(pdev, bars, res_name);
}

int pci_request_selected_regions_exclusive(struct pci_dev *pdev, int bars,
                                           const char *res_name) {
  return kpi_pci_request_selected(pdev, bars, res_name);
}

void pci_release_selected_regions(struct pci_dev *pdev, int bars) {
  if (!pdev)
    return;
  kpi_pci_release_selected(pdev, bars);
}

/* ── BAR mapping ────────────────────────────────────────────────────────── */

static void __iomem *kpi_pci_iomap(struct pci_dev *dev, int bar,
                                   unsigned long offset, unsigned long maxlen,
                                   bool wc) {
  resource_size_t start, len;
  unsigned long flags;

  if (!dev || bar < 0 || bar >= PCI_STD_NUM_BARS)
    return NULL;
  if (!(dev->resource[bar].flags))
    return NULL;

  len = pci_resource_len(dev, bar);
  flags = pci_resource_flags(dev, bar);
  if (!len || offset > len)
    return NULL;
  if (!maxlen || maxlen > len - offset)
    maxlen = (unsigned long)(len - offset);

  start = pci_resource_start(dev, bar) + offset;
  if (flags & IORESOURCE_IO)
    return (void __iomem *)(uintptr_t)start; /* raw port address */
  if (flags & IORESOURCE_MEM)
    return wc ? ioremap_wc(start, maxlen) : ioremap(start, maxlen);
  return NULL;
}

void __iomem *pci_iomap_range(struct pci_dev *dev, int bar,
                              unsigned long offset, unsigned long maxlen) {
  return kpi_pci_iomap(dev, bar, offset, maxlen, false);
}

void __iomem *pci_iomap_wc_range(struct pci_dev *dev, int bar,
                                 unsigned long offset, unsigned long maxlen) {
  return kpi_pci_iomap(dev, bar, offset, maxlen, true);
}

void __iomem *pci_iomap(struct pci_dev *dev, int bar, unsigned long max) {
  return kpi_pci_iomap(dev, bar, 0, max, false);
}

void __iomem *pci_iomap_wc(struct pci_dev *dev, int bar, unsigned long max) {
  return kpi_pci_iomap(dev, bar, 0, max, true);
}

void pci_iounmap(struct pci_dev *dev, void __iomem *addr) {
  (void)dev;
  /* I/O BAR mappings are raw port addresses, not VMAP addresses. */
  if (addr && (uintptr_t)addr > 0xFFFF)
    iounmap(addr);
}

struct kpi_pcim_mapping {
  struct pci_dev *dev;
  void __iomem *addr;
  int bar;
};

static void kpi_pcim_release_mapping(void *data) {
  struct kpi_pcim_mapping *mapping = data;
  pci_iounmap(mapping->dev, mapping->addr);
  pci_release_region(mapping->dev, mapping->bar);
  kfree(mapping);
}

void __iomem *pcim_iomap_region(struct pci_dev *pdev, int bar,
                                 const char *name) {
  if (!pdev || bar < 0 || bar >= PCI_STD_NUM_BARS)
    return IOMEM_ERR_PTR(-EINVAL);
  struct resource *res = &pdev->resource[bar];
  if (!(res->flags & (IORESOURCE_MEM | IORESOURCE_IO)) ||
      !pci_resource_len(pdev, bar))
    return IOMEM_ERR_PTR(-EINVAL);
  if (res->flags & IORESOURCE_BUSY)
    return IOMEM_ERR_PTR(-EBUSY);
  struct kpi_pcim_mapping *mapping = kzalloc(sizeof(*mapping), GFP_KERNEL);
  if (!mapping)
    return IOMEM_ERR_PTR(-ENOMEM);
  /* Own the region and mapping in one devres action so the BAR busy flag
   * is cleared on both probe failure and driver removal. */
  if (!__request_region(kpi_pci_region_parent(res->flags), res->start,
                        resource_size(res), name, 0)) {
    kfree(mapping);
    return IOMEM_ERR_PTR(-EBUSY);
  }
  res->flags |= IORESOURCE_BUSY;
  mapping->dev = pdev;
  mapping->bar = bar;
  mapping->addr = pci_iomap(pdev, bar, 0);
  if (!mapping->addr) {
    kpi_pcim_release_mapping(mapping);
    return IOMEM_ERR_PTR(-ENOMEM);
  }
  void __iomem *addr = mapping->addr;
  int ret = devm_add_action_or_reset(&pdev->dev, kpi_pcim_release_mapping,
                                     mapping);
  return ret ? IOMEM_ERR_PTR(ret) : addr;
}

/* ── device lookup ──────────────────────────────────────────────────────── */

static int kpi_pci_index_of(const struct pci_dev *dev) {
  int i;

  for (i = 0; i < kpi_dev_count; i++) {
    if (kpi_devs[i] == dev)
      return i;
  }
  return -1;
}

struct pci_dev *pci_get_device(unsigned int vendor, unsigned int device,
                               struct pci_dev *from) {
  int start = 0, i;

  if (from) {
    start = kpi_pci_index_of(from);
    if (start < 0)
      return NULL;
    start++;
  }

  for (i = start; i < kpi_dev_count; i++) {
    struct pci_dev *pdev = kpi_devs[i];

    if (vendor != PCI_ANY_ID && pdev->vendor != vendor)
      continue;
    if (device != PCI_ANY_ID && pdev->device != device)
      continue;
    return pdev;
  }
  return NULL;
}

struct pci_dev *pci_get_subsys(unsigned int vendor, unsigned int device,
                               unsigned int ss_vendor, unsigned int ss_device,
                               struct pci_dev *from) {
  int start = 0, i;

  if (from) {
    start = kpi_pci_index_of(from);
    if (start < 0)
      return NULL;
    start++;
  }

  for (i = start; i < kpi_dev_count; i++) {
    struct pci_dev *pdev = kpi_devs[i];

    if (vendor != PCI_ANY_ID && pdev->vendor != vendor)
      continue;
    if (device != PCI_ANY_ID && pdev->device != device)
      continue;
    if (ss_vendor != PCI_ANY_ID && pdev->subsystem_vendor != ss_vendor)
      continue;
    if (ss_device != PCI_ANY_ID && pdev->subsystem_device != ss_device)
      continue;
    return pdev;
  }
  return NULL;
}

struct pci_dev *pci_get_class(unsigned int class, struct pci_dev *from) {
  int start = 0, i;

  if (from) {
    start = kpi_pci_index_of(from);
    if (start < 0)
      return NULL;
    start++;
  }

  for (i = start; i < kpi_dev_count; i++) {
    if ((kpi_devs[i]->class & 0xFFFFFF) == (class & 0xFFFFFF))
      return kpi_devs[i];
  }
  return NULL;
}

struct pci_dev *pci_get_domain_bus_and_slot(int domain, unsigned int bus,
                                            unsigned int devfn) {
  int i;

  if (domain != 0)
    return NULL;
  for (i = 0; i < kpi_dev_count; i++) {
    struct pci_dev *pdev = kpi_devs[i];

    if (pdev->bus && pdev->bus->number == bus && pdev->devfn == devfn)
      return pdev;
  }
  return NULL;
}

int pci_bus_read_config_byte(struct pci_bus *bus, unsigned int devfn,
                             int where, u8 *value) {
  if (!value)
    return PCIBIOS_BAD_REGISTER_NUMBER;
  *value = 0xff;
  struct pci_dev *dev = bus ? pci_get_domain_bus_and_slot(
      pci_domain_nr(bus), bus->number, devfn) : NULL;
  return dev ? pci_read_config_byte(dev, where, value) : PCIBIOS_DEVICE_NOT_FOUND;
}

int pci_bus_read_config_word(struct pci_bus *bus, unsigned int devfn,
                             int where, u16 *value) {
  if (!value)
    return PCIBIOS_BAD_REGISTER_NUMBER;
  *value = 0xffff;
  struct pci_dev *dev = bus ? pci_get_domain_bus_and_slot(
      pci_domain_nr(bus), bus->number, devfn) : NULL;
  return dev ? pci_read_config_word(dev, where, value) : PCIBIOS_DEVICE_NOT_FOUND;
}

int pci_bus_write_config_byte(struct pci_bus *bus, unsigned int devfn,
                              int where, u8 value) {
  struct pci_dev *dev = bus ? pci_get_domain_bus_and_slot(
      pci_domain_nr(bus), bus->number, devfn) : NULL;
  return dev ? pci_write_config_byte(dev, where, value) : PCIBIOS_DEVICE_NOT_FOUND;
}

void pci_d3cold_disable(struct pci_dev *dev) {
  if (dev)
    dev->no_d3cold = true;
}

void pci_d3cold_enable(struct pci_dev *dev) {
  if (dev)
    dev->no_d3cold = false;
}

struct pci_dev *pci_dev_get(struct pci_dev *dev) { return dev; }

void pci_dev_put(struct pci_dev *dev) { (void)dev; }

int pci_dev_present(const struct pci_device_id *ids) {
  int i;

  for (i = 0; i < kpi_dev_count; i++) {
    if (pci_match_id(ids, kpi_devs[i]))
      return 1;
  }
  return 0;
}

/* ── MSI/MSI-X vector allocation (Phase 5 C2) ───────────────────────────── */

#define KPI_PCI_IRQ_MAX_VECTORS 32

struct kpi_pci_irq_vec {
  void *native;
  unsigned int index;
};

struct kpi_pci_irq_state {
  bool legacy_msi;
  bool auto_intx;
  unsigned int old_irq;
  bool used;
  void *native;
  unsigned int count;
  unsigned int irq[KPI_PCI_IRQ_MAX_VECTORS];
  struct kpi_pci_irq_vec vecs[KPI_PCI_IRQ_MAX_VECTORS];
};

/* One state slot per wrapper; wrappers live for the kernel's lifetime. */
static struct kpi_pci_irq_state kpi_pci_irqs[256];

static void kpi_pci_irq_mask_cb(void *data, int masked) {
  struct kpi_pci_irq_vec *v = data;

  linuxkpi_native_pci_irq_mask(v->native, v->index, masked);
}

int pci_msi_vec_count(struct pci_dev *dev) {
  if (!dev || !dev->msi_cap)
    return 0;
  return 1; /* the native MSI path supports one vector */
}

int pci_msix_vec_count(struct pci_dev *dev) {
  u16 flags = 0;

  if (!dev || !dev->msix_cap)
    return 0;
  if (pci_read_config_word(dev, dev->msix_cap + PCI_MSIX_FLAGS, &flags) !=
      PCIBIOS_SUCCESSFUL)
    return 0;
  return (int)(flags & PCI_MSIX_FLAGS_QSIZE) + 1;
}

static unsigned int kpi_pci_flags_to_modes(unsigned int flags) {
  unsigned int modes = 0;

  if (flags & PCI_IRQ_LEGACY)
    modes |= LINUXKPI_IRQ_MODE_INTX;
  if (flags & PCI_IRQ_MSI)
    modes |= LINUXKPI_IRQ_MODE_MSI;
  if (flags & PCI_IRQ_MSIX)
    modes |= LINUXKPI_IRQ_MODE_MSIX;
  return modes;
}

static void kpi_pcim_msi_release(void *data) {
  struct pci_dev *dev = data;

  dev->is_msi_managed = false;
  pci_free_irq_vectors(dev);
}

static bool kpi_pci_irq_vectors_allocated(struct pci_dev *dev) {
  int idx = kpi_pci_index_of(dev);

  return idx >= 0 &&
         idx < (int)(sizeof(kpi_pci_irqs) / sizeof(kpi_pci_irqs[0])) &&
         kpi_pci_irqs[idx].used;
}

int pci_alloc_irq_vectors_affinity(struct pci_dev *dev, unsigned int min_vecs,
                                   unsigned int max_vecs, unsigned int flags,
                                   struct irq_affinity *affd) {
  struct kpi_pci_irq_state *st;
  unsigned int modes, i;
  int idx, count;

  (void)affd;
  if (!dev || min_vecs == 0 || max_vecs < min_vecs)
    return -EINVAL;
  idx = kpi_pci_index_of(dev);
  if (idx < 0 ||
      idx >= (int)(sizeof(kpi_pci_irqs) / sizeof(kpi_pci_irqs[0])))
    return -EINVAL;
  st = &kpi_pci_irqs[idx];
  if (st->used) {
    if (st->auto_intx)
      pci_free_irq_vectors(dev);
    else
      return -EBUSY;
  }

  modes = kpi_pci_flags_to_modes(flags);
  if (!modes)
    return -EINVAL;
  count = (int)min_vecs;
  if (count > KPI_PCI_IRQ_MAX_VECTORS)
    count = KPI_PCI_IRQ_MAX_VECTORS;

  st->native =
      linuxkpi_native_pci_irq_request(dev->sysdata, (unsigned int)count, modes);
  if (!st->native)
    return -ENOSPC;

  st->used = true;
  st->count = (unsigned int)count;
  for (i = 0; i < (unsigned int)count; i++) {
    int irq = linuxkpi_native_pci_irq_vector(st->native, i);

    if (irq < 0) {
      for (unsigned int j = 0; j < i; j++)
        linuxkpi_irq_unregister_mask(st->irq[j]);
      linuxkpi_native_pci_irq_release(st->native);
      memset(st, 0, sizeof(*st));
      return -ENOSPC;
    }
    st->irq[i] = (unsigned int)irq;
    st->vecs[i].native = st->native;
    st->vecs[i].index = i;
    if (linuxkpi_native_pci_irq_can_mask(st->native))
      linuxkpi_irq_register_mask(st->irq[i], kpi_pci_irq_mask_cb, &st->vecs[i]);
  }
  /* Upstream pcim_setup_msi_release(): vectors of a pcim-enabled device are
   * freed by devres, including the failed-probe unwind. */
  if (pci_is_managed(dev) && !dev->is_msi_managed) {
    if (devm_add_action(&dev->dev, kpi_pcim_msi_release, dev)) {
      pci_free_irq_vectors(dev);
      return -ENOMEM;
    }
    dev->is_msi_managed = true;
  }
  return count;
}

int pci_alloc_irq_vectors(struct pci_dev *dev, unsigned int min_vecs,
                          unsigned int max_vecs, unsigned int flags) {
  return pci_alloc_irq_vectors_affinity(dev, min_vecs, max_vecs, flags, NULL);
}

int pci_irq_vector(struct pci_dev *dev, unsigned int nr) {
  struct kpi_pci_irq_state *st;
  int idx;

  if (!dev)
    return -EINVAL;
  idx = kpi_pci_index_of(dev);
  if (idx < 0 ||
      idx >= (int)(sizeof(kpi_pci_irqs) / sizeof(kpi_pci_irqs[0])))
    return -EINVAL;
  st = &kpi_pci_irqs[idx];
  if (!st->used || nr >= st->count)
    return -EINVAL;
  return (int)st->irq[nr];
}

const struct cpumask *pci_irq_get_affinity(struct pci_dev *pdev, int vec) {
  (void)pdev;
  (void)vec;
  return NULL;
}

void pci_free_irq_vectors(struct pci_dev *dev) {
  struct kpi_pci_irq_state *st;
  unsigned int i;
  int idx;

  if (!dev)
    return;
  idx = kpi_pci_index_of(dev);
  if (idx < 0 ||
      idx >= (int)(sizeof(kpi_pci_irqs) / sizeof(kpi_pci_irqs[0])))
    return;
  st = &kpi_pci_irqs[idx];
  if (!st->used)
    return;
  for (i = 0; i < st->count; i++)
    linuxkpi_irq_unregister_mask(st->irq[i]);
  linuxkpi_native_pci_irq_release(st->native);
  if (st->legacy_msi || st->auto_intx) {
    dev->irq = st->old_irq;
    if (st->legacy_msi)
      dev->msi_enabled = 0;
  }
  memset(st, 0, sizeof(*st));
}

static void kpi_pci_setup_legacy_intx(struct pci_dev *dev) {
  struct kpi_pci_irq_state *st;
  unsigned int modes = LINUXKPI_IRQ_MODE_MSI;
  int idx, vec;

  if (!dev || !dev->sysdata)
    return;
  if (dev->pin != 0 && dev->irq > 0 && dev->irq < 224)
    modes |= LINUXKPI_IRQ_MODE_INTX;
  idx = kpi_pci_index_of(dev);
  if (idx < 0 ||
      idx >= (int)(sizeof(kpi_pci_irqs) / sizeof(kpi_pci_irqs[0])))
    return;
  st = &kpi_pci_irqs[idx];
  if (st->used)
    return;

  st->native = linuxkpi_native_pci_irq_request(dev->sysdata, 1, modes);
  if (!st->native)
    return;
  vec = linuxkpi_native_pci_irq_vector(st->native, 0);
  if (vec < 0) {
    linuxkpi_native_pci_irq_release(st->native);
    st->native = NULL;
    return;
  }
  st->used = true;
  st->auto_intx = true;
  st->old_irq = dev->irq;
  st->count = 1;
  st->irq[0] = (unsigned int)vec;
  dev->irq = st->irq[0];
}

static void kpi_pci_teardown_legacy_intx(struct pci_dev *dev) {
  int idx;

  if (!dev)
    return;
  idx = kpi_pci_index_of(dev);
  if (idx < 0 ||
      idx >= (int)(sizeof(kpi_pci_irqs) / sizeof(kpi_pci_irqs[0])))
    return;
  if (kpi_pci_irqs[idx].used && kpi_pci_irqs[idx].auto_intx)
    pci_free_irq_vectors(dev);
}

/* Legacy MSI callers use pdev->irq, unlike pci_irq_vector users. */
int pci_enable_msi(struct pci_dev *dev) {
  int result = pci_alloc_irq_vectors(dev, 1, 1, PCI_IRQ_MSI);
  if (result < 0)
    return result;
  int index = kpi_pci_index_of(dev);
  struct kpi_pci_irq_state *state = &kpi_pci_irqs[index];
  state->old_irq = dev->irq;
  state->legacy_msi = true;
  dev->irq = state->irq[0];
  dev->msi_enabled = 1;
  return 0;
}
void pci_disable_msi(struct pci_dev *dev) {
  if (dev && dev->msi_enabled)
    pci_free_irq_vectors(dev);
}

/* ── configuration state save/restore (Phase 5 C1) ──────────────────────── */

/* Endpoint-only restore: never replay status, IDs or bridge controls. Save
 * PCIe device controls and MSI routing explicitly. MSI-X table restore and
 * extended capability recovery are not implemented; active MSI-X snapshots
 * fail rather than claiming to cover state we cannot restore. */
struct pci_saved_state {
  u32 config_space[16];
  u16 pcie_cap, pcie_version, devctl, devctl2;
  u16 msi_cap, msi_flags, msi_data;
  u32 msi_address, msi_address_hi, msi_mask;
};

struct kpi_pci_saved_caps {
  struct hlist_node node;
  struct pci_saved_state state;
};

static struct kpi_pci_saved_caps *kpi_pci_saved_caps(struct pci_dev *dev) {
  if (hlist_empty(&dev->saved_cap_space))
    return NULL;
  return hlist_entry(dev->saved_cap_space.first,
                     struct kpi_pci_saved_caps, node);
}

int pci_save_state(struct pci_dev *dev) {
  struct kpi_pci_saved_caps *caps;
  struct pci_saved_state state = {0};
  u16 flags;
  int i;

  if (!dev)
    return -EINVAL;
  dev->state_saved = false;
  if (dev->hdr_type != PCI_HEADER_TYPE_NORMAL)
    return -ENOTSUPP;
  if (dev->msix_cap) {
    if (pci_read_config_word(dev, dev->msix_cap + PCI_MSIX_FLAGS, &flags))
      return -EIO;
    if (flags & PCI_MSIX_FLAGS_ENABLE)
      return -ENOTSUPP;
  }
  for (i = 0; i < 16; i++) {
    if (pci_read_config_dword(dev, i * 4, &state.config_space[i]))
      return -EIO;
  }
  state.pcie_cap = dev->pcie_cap;
  if (state.pcie_cap) {
    if (pci_read_config_word(dev, state.pcie_cap + PCI_EXP_FLAGS, &flags) ||
        pci_read_config_word(dev, state.pcie_cap + PCI_EXP_DEVCTL, &state.devctl))
      return -EIO;
    state.pcie_version = flags & PCI_EXP_FLAGS_VERS;
    /* Bit 15 triggers FLR on endpoints; never replay a reset request. */
    state.devctl &= ~PCI_EXP_DEVCTL_BCR_FLR;
    if (state.pcie_version > 1 &&
        pci_read_config_word(dev, state.pcie_cap + PCI_EXP_DEVCTL2, &state.devctl2))
      return -EIO;
  }
  state.msi_cap = dev->msi_cap;
  if (state.msi_cap) {
    int cap = state.msi_cap;
    if (pci_read_config_word(dev, cap + PCI_MSI_FLAGS, &state.msi_flags) ||
        pci_read_config_dword(dev, cap + PCI_MSI_ADDRESS_LO, &state.msi_address))
      return -EIO;
    bool wide = state.msi_flags & PCI_MSI_FLAGS_64BIT;
    if ((wide && pci_read_config_dword(dev, cap + PCI_MSI_ADDRESS_HI, &state.msi_address_hi)) ||
        pci_read_config_word(dev, cap + (wide ? PCI_MSI_DATA_64 : PCI_MSI_DATA_32), &state.msi_data))
      return -EIO;
    if ((state.msi_flags & PCI_MSI_FLAGS_MASKBIT) &&
        pci_read_config_dword(dev, cap + (wide ? PCI_MSI_MASK_64 : PCI_MSI_MASK_32), &state.msi_mask))
      return -EIO;
  }
  caps = kpi_pci_saved_caps(dev);
  if (!caps) {
    caps = kzalloc(sizeof(*caps), GFP_KERNEL);
    if (!caps)
      return -ENOMEM;
    hlist_add_head(&caps->node, &dev->saved_cap_space);
  }
  caps->state = state;
  memcpy(dev->saved_config_space, state.config_space, sizeof(state.config_space));
  dev->state_saved = true;
  return 0;
}

void pci_restore_state(struct pci_dev *dev) {
  struct kpi_pci_saved_caps *caps;
  struct pci_saved_state *state;
  u16 command;
  int i;

  if (!dev || !dev->state_saved)
    return;
  caps = kpi_pci_saved_caps(dev);
  if (!caps)
    return;
  state = &caps->state;
  if (pci_read_config_word(dev, PCI_COMMAND, &command)) {
    kprintf("%s", ("[WARN] LinuxKPI: PCI restore command read failed\n"));
    return;
  }
  /* Disable DMA and decoding until BARs and interrupt routing are valid. */
  pci_write_config_word(dev, PCI_COMMAND,
                        command & ~(PCI_COMMAND_IO | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER));
  for (i = 0; i < 6; i++)
    pci_write_config_dword(dev, PCI_BASE_ADDRESS_0 + i * 4, state->config_space[4 + i]);
  pci_write_config_dword(dev, PCI_ROM_ADDRESS, state->config_space[12]);
  pci_write_config_byte(dev, PCI_CACHE_LINE_SIZE, state->config_space[3] & 0xff);
  pci_write_config_byte(dev, PCI_LATENCY_TIMER, (state->config_space[3] >> 8) & 0xff);
  pci_write_config_byte(dev, PCI_INTERRUPT_LINE, state->config_space[15] & 0xff);
  if (state->pcie_cap) {
    pci_write_config_word(dev, state->pcie_cap + PCI_EXP_DEVCTL, state->devctl);
    if (state->pcie_version > 1)
      pci_write_config_word(dev, state->pcie_cap + PCI_EXP_DEVCTL2, state->devctl2);
  }
  if (state->msi_cap) {
    int cap = state->msi_cap;
    bool wide = state->msi_flags & PCI_MSI_FLAGS_64BIT;
    pci_write_config_word(dev, cap + PCI_MSI_FLAGS, state->msi_flags & ~PCI_MSI_FLAGS_ENABLE);
    pci_write_config_dword(dev, cap + PCI_MSI_ADDRESS_LO, state->msi_address);
    if (wide)
      pci_write_config_dword(dev, cap + PCI_MSI_ADDRESS_HI, state->msi_address_hi);
    pci_write_config_word(dev, cap + (wide ? PCI_MSI_DATA_64 : PCI_MSI_DATA_32), state->msi_data);
    if (state->msi_flags & PCI_MSI_FLAGS_MASKBIT)
      pci_write_config_dword(dev, cap + (wide ? PCI_MSI_MASK_64 : PCI_MSI_MASK_32), state->msi_mask);
    pci_write_config_word(dev, cap + PCI_MSI_FLAGS, state->msi_flags);
  }
  /* Narrow write avoids clearing the adjacent W1C PCI_STATUS register. */
  pci_write_config_word(dev, PCI_COMMAND, state->config_space[1] & 0xffff);
  dev->state_saved = false;
}

struct pci_saved_state *pci_store_saved_state(struct pci_dev *dev) {
  struct kpi_pci_saved_caps *caps;
  struct pci_saved_state *state;
  if (!dev || !dev->state_saved)
    return NULL;
  caps = kpi_pci_saved_caps(dev);
  if (!caps)
    return NULL;
  state = kzalloc(sizeof(*state), GFP_KERNEL);
  if (state)
    *state = caps->state;
  return state;
}

int pci_load_saved_state(struct pci_dev *dev, struct pci_saved_state *state) {
  struct kpi_pci_saved_caps *caps;
  if (!dev)
    return -EINVAL;
  dev->state_saved = false;
  if (!state)
    return 0;
  if (dev->hdr_type != PCI_HEADER_TYPE_NORMAL ||
      state->pcie_cap != dev->pcie_cap || state->msi_cap != dev->msi_cap)
    return -EINVAL;
  caps = kpi_pci_saved_caps(dev);
  if (!caps) {
    caps = kzalloc(sizeof(*caps), GFP_KERNEL);
    if (!caps)
      return -ENOMEM;
    hlist_add_head(&caps->node, &dev->saved_cap_space);
  }
  caps->state = *state;
  memcpy(dev->saved_config_space, state->config_space, sizeof(state->config_space));
  dev->state_saved = true;
  return 0;
}

int pci_load_and_free_saved_state(struct pci_dev *dev,
                                  struct pci_saved_state **state) {
  int ret;

  if (!state)
    return -EINVAL;
  ret = pci_load_saved_state(dev, *state);
  kfree(*state);
  *state = NULL;
  return ret;
}

/* ── PCIe link helpers (Phase 5 C1) ─────────────────────────────────────── */

enum pci_bus_speed pcie_get_speed_cap(struct pci_dev *dev) {
  u32 lnkcap2 = 0, lnkcap = 0;

  if (!dev || !pci_is_pcie(dev))
    return PCI_SPEED_UNKNOWN;

  /* Link Capabilities 2 (PCIe r3.0+) reports the full supported-speed
   * vector; fall back to the 2.5/5.0 GT/s field in Link Capabilities. */
  if (pcie_capability_read_dword(dev, PCI_EXP_LNKCAP2, &lnkcap2) == 0 &&
      lnkcap2) {
    if (lnkcap2 & PCI_EXP_LNKCAP2_SLS_64_0GB)
      return PCIE_SPEED_64_0GT;
    if (lnkcap2 & PCI_EXP_LNKCAP2_SLS_32_0GB)
      return PCIE_SPEED_32_0GT;
    if (lnkcap2 & PCI_EXP_LNKCAP2_SLS_16_0GB)
      return PCIE_SPEED_16_0GT;
    if (lnkcap2 & PCI_EXP_LNKCAP2_SLS_8_0GB)
      return PCIE_SPEED_8_0GT;
    if (lnkcap2 & PCI_EXP_LNKCAP2_SLS_5_0GB)
      return PCIE_SPEED_5_0GT;
    if (lnkcap2 & PCI_EXP_LNKCAP2_SLS_2_5GB)
      return PCIE_SPEED_2_5GT;
    return PCI_SPEED_UNKNOWN;
  }

  if (pcie_capability_read_dword(dev, PCI_EXP_LNKCAP, &lnkcap) != 0 ||
      !lnkcap)
    return PCI_SPEED_UNKNOWN;

  switch (lnkcap & PCI_EXP_LNKCAP_SLS) {
  case PCI_EXP_LNKCAP_SLS_2_5GB:
    return PCIE_SPEED_2_5GT;
  case PCI_EXP_LNKCAP_SLS_5_0GB:
    return PCIE_SPEED_5_0GT;
  case PCI_EXP_LNKCAP_SLS_8_0GB:
    return PCIE_SPEED_8_0GT;
  case PCI_EXP_LNKCAP_SLS_16_0GB:
    return PCIE_SPEED_16_0GT;
  case PCI_EXP_LNKCAP_SLS_32_0GB:
    return PCIE_SPEED_32_0GT;
  case PCI_EXP_LNKCAP_SLS_64_0GB:
    return PCIE_SPEED_64_0GT;
  default:
    return PCI_SPEED_UNKNOWN;
  }
}

enum pcie_link_width pcie_get_width_cap(struct pci_dev *dev) {
  u32 lnkcap = 0;

  if (!dev || !pci_is_pcie(dev))
    return PCIE_LNK_WIDTH_UNKNOWN;
  if (pcie_capability_read_dword(dev, PCI_EXP_LNKCAP, &lnkcap) != 0 ||
      !lnkcap)
    return PCIE_LNK_WIDTH_UNKNOWN;
  lnkcap = (lnkcap & PCI_EXP_LNKCAP_MLW) >> 4;
  return lnkcap ? (enum pcie_link_width)lnkcap : PCIE_LNK_WIDTH_UNKNOWN;
}

void pcie_print_link_status(struct pci_dev *dev) {
  u16 lnksta = 0;

  if (!dev || !pci_is_pcie(dev))
    return;
  pcie_capability_read_word(dev, PCI_EXP_LNKSTA, &lnksta);
  dev_info(&dev->dev,
           "PCIe link: current x%u (speed code %u), capable x%d (speed %d)\n",
           (unsigned int)((lnksta & PCI_EXP_LNKSTA_NLW) >> 4),
           (unsigned int)(lnksta & PCI_EXP_LNKSTA_CLS),
           (int)pcie_get_width_cap(dev), (int)pcie_get_speed_cap(dev));
}

int pci_wait_for_pending_transaction(struct pci_dev *dev) {
  u16 devsta = 0;
  int i;

  if (!dev || !pci_is_pcie(dev))
    return 1; /* nothing to wait for */
  for (i = 0; i < 100; i++) {
    if (pcie_capability_read_word(dev, PCI_EXP_DEVSTA, &devsta) != 0)
      return 0;
    if (!(devsta & PCI_EXP_DEVSTA_TRPND))
      return 1;
    msleep(1);
  }
  return 0; /* bounded 100 ms wait */
}

bool pci_device_is_present(struct pci_dev *pdev) {
  u32 id = 0;

  if (!pdev || pci_dev_is_disconnected(pdev))
    return false;
  if (pci_read_config_dword(pdev, PCI_VENDOR_ID, &id) != PCIBIOS_SUCCESSFUL)
    return false;
  return (id & 0xFFFF) != 0xFFFF;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 18, 0)
int pci_release_resource(struct pci_dev *dev, int resno) {
#else
void pci_release_resource(struct pci_dev *dev, int resno) {
#endif
  struct resource *res;

  if (!dev || resno < 0 || resno >= DEVICE_COUNT_RESOURCE)
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 18, 0)
    return -EINVAL;
#else
    return;
#endif
  res = &dev->resource[resno];
  if (res->parent) {
    __release_region(res->parent, res->start, resource_size(res));
    res->parent = NULL;
  }
  res->start = 0;
  res->end = 0;
  res->flags = 0;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 18, 0)
  return 0;
#endif
}

/* ── ROM (size probe + map) ─────────────────────────────────────────────── */

int pci_enable_rom(struct pci_dev *pdev) {
  u32 rom_addr = 0;

  if (!pdev)
    return -EINVAL;
  if (pci_read_config_dword(pdev, PCI_ROM_ADDRESS, &rom_addr) !=
      PCIBIOS_SUCCESSFUL)
    return -EIO;
  if (!rom_addr || rom_addr == 0xFFFFFFFFu)
    return -EIO;
  if (!(rom_addr & PCI_ROM_ADDRESS_ENABLE))
    pci_write_config_dword(pdev, PCI_ROM_ADDRESS,
                           rom_addr | PCI_ROM_ADDRESS_ENABLE);
  return 0;
}

void pci_disable_rom(struct pci_dev *pdev) {
  u32 rom_addr = 0;

  if (!pdev)
    return;
  if (pci_read_config_dword(pdev, PCI_ROM_ADDRESS, &rom_addr) !=
      PCIBIOS_SUCCESSFUL)
    return;
  if (rom_addr & PCI_ROM_ADDRESS_ENABLE)
    pci_write_config_dword(pdev, PCI_ROM_ADDRESS,
                           rom_addr & ~PCI_ROM_ADDRESS_ENABLE);
}

/* Firmware (OVMF under QEMU, and the same for VFIO boots) commonly leaves
 * expansion ROM BARs unassigned (address bits all-ones).  Upstream assigns
 * one from the bridge windows with pci_assign_resource(); this shim scans the
 * low 32-bit MMIO hole downwards, avoiding every decoded BAR.  Reserved
 * CPU/IOAPIC/HPET space starts at 0xFEC00000.  Documented in gaps.md. */
#define KPI_PCI_MMIO_HOLE_START 0x80000000ULL
#define KPI_PCI_MMIO_HOLE_END 0xFEC00000ULL

static bool kpi_pci_mmio_range_free(resource_size_t start, size_t len,
                                    const struct pci_dev *self) {
  int i, j;

  for (i = 0; i < kpi_dev_count; i++) {
    const struct pci_dev *pdev = kpi_devs[i];

    for (j = 0; j < DEVICE_COUNT_RESOURCE; j++) {
      const struct resource *r = &pdev->resource[j];
      resource_size_t rstart, rend;

      if (pdev == self && j == PCI_ROM_RESOURCE)
        continue;
      if (!(r->flags & IORESOURCE_MEM) || !resource_size(r))
        continue;
      rstart = r->start;
      rend = r->end + 1;
      if (rstart < start + len && start < rend)
        return false;
    }
  }
  return true;
}

static resource_size_t kpi_pci_assign_rom_address(const struct pci_dev *self,
                                                  size_t len) {
  resource_size_t candidate;

  if (!len)
    return 0;
  candidate = ((resource_size_t)KPI_PCI_MMIO_HOLE_END - len) &
              ~((resource_size_t)len - 1);
  while (candidate >= (resource_size_t)KPI_PCI_MMIO_HOLE_START) {
    if (kpi_pci_mmio_range_free(candidate, len, self))
      return candidate;
    if (candidate < (resource_size_t)KPI_PCI_MMIO_HOLE_START + len)
      break;
    candidate -= len;
  }
  return 0;
}

void __iomem *pci_map_rom(struct pci_dev *pdev, size_t *size) {
  struct resource *res;
  u32 orig = 0, probe = 0;
  resource_size_t start;
  size_t len;
  void __iomem *rom;
  bool was_enabled;

  if (!pdev || !size)
    return NULL;
  *size = 0;

  if (pci_read_config_dword(pdev, PCI_ROM_ADDRESS, &orig) !=
      PCIBIOS_SUCCESSFUL)
    return NULL;
  if (orig == 0xFFFFFFFFu)
    return NULL;

  /* Size the ROM BAR: save the original value, write all-ones, read the
   * size mask back, then restore.  This is the same sequence upstream's
   * pci_read_bases() uses for expansion ROMs.  The BAR may have been
   * disabled but its address bits assigned, which is the common case. */
  pci_write_config_dword(pdev, PCI_ROM_ADDRESS, ~PCI_ROM_ADDRESS_ENABLE);
  pci_read_config_dword(pdev, PCI_ROM_ADDRESS, &probe);
  pci_write_config_dword(pdev, PCI_ROM_ADDRESS, orig);
  if (!probe || probe == 0xFFFFFFFFu)
    return NULL;

  probe &= PCI_ROM_ADDRESS_MASK;
  len = (u32)~probe + 1;
  if (!len)
    return NULL;

  /* An unassigned BAR reads back all-ones in every address bit above the
   * size mask after the sizing write (e.g. 0xFFFF0000 for a 64K ROM), and
   * OVMF leaves expansion ROM BARs in exactly that state.  Both a zero
   * address and that all-ones pattern mean "assign one". */
  start = (resource_size_t)(orig & PCI_ROM_ADDRESS_MASK);
  if (start == 0 || start == (resource_size_t)probe ||
      start == (resource_size_t)PCI_ROM_ADDRESS_MASK) {
    start = kpi_pci_assign_rom_address(pdev, len);
    if (!start)
      return NULL;
    orig = (orig & ~PCI_ROM_ADDRESS_MASK) | (u32)start;
    pci_write_config_dword(pdev, PCI_ROM_ADDRESS, orig);
  }

  res = &pdev->resource[PCI_ROM_RESOURCE];
  res->start = start;
  res->end = start + len - 1;
  res->flags = IORESOURCE_MEM;
  was_enabled = (orig & PCI_ROM_ADDRESS_ENABLE) != 0;
  if (was_enabled)
    res->flags |= IORESOURCE_ROM_ENABLE;

  if (pci_enable_rom(pdev))
    return NULL;

  rom = ioremap(start, len);
  if (!rom) {
    if (!was_enabled)
      pci_disable_rom(pdev);
    return NULL;
  }

  *size = len;
  return rom;
}

void pci_unmap_rom(struct pci_dev *pdev, void __iomem *rom) {
  struct resource *res;

  if (rom)
    iounmap(rom);
  if (!pdev)
    return;
  res = &pdev->resource[PCI_ROM_RESOURCE];
  /* IORESOURCE_ROM_ENABLE records that the ROM was already enabled before
   * pci_map_rom(); only disable when this call enabled it. */
  if (!(res->flags & IORESOURCE_ROM_ENABLE))
    pci_disable_rom(pdev);
}

/* ── Link-wave stubs (P6 C2) ──────────────────────────────────────────────
 *
 * Surface amdgpu references that has no native equivalent.  None of it is on
 * the Raphael bring-up path: PCIe MPS/bandwidth reporting, BAR resizing,
 * function-level reset and resource reassignment (no bridge windows), atomic
 * ops-to-root (no ACS routing), hotplug ignore, and MSI state restore.
 * Recorded in docs/graphics/linuxkpi-driver-development.md. */

int pcie_get_mps(struct pci_dev *dev) {
  u16 ctl = 0;
  if (!dev)
    return -EINVAL;
  if (pcie_capability_read_word(dev, PCI_EXP_DEVCTL, &ctl))
    return 128;
  return 128 << ((ctl & PCI_EXP_DEVCTL_PAYLOAD) >> 5);
}

u32 pcie_bandwidth_available(struct pci_dev *dev, struct pci_dev **limiting_dev,
                             enum pci_bus_speed *speed,
                             enum pcie_link_width *width) {
  if (limiting_dev)
    *limiting_dev = dev;
  if (speed)
    *speed = PCI_SPEED_UNKNOWN;
  if (width)
    *width = PCIE_LNK_WIDTH_UNKNOWN;
  return 0;
}

int pci_reset_function(struct pci_dev *dev) {
  u32 devcap = 0;
  int ret;

  if (!dev)
    return -EINVAL;
  if (!pci_is_pcie(dev))
    return -ENOTSUPP;
  if (pcie_capability_read_dword(dev, PCI_EXP_DEVCAP, &devcap) != 0 ||
      !(devcap & PCI_EXP_DEVCAP_FLR))
    return -ENOTSUPP;

  ret = pci_save_state(dev);
  if (ret)
    return ret;

  if (!pci_wait_for_pending_transaction(dev))
    dev_warn(&dev->dev, "PCIe FLR: pending transaction timeout before reset\n");

  ret = pcie_capability_set_word(dev, PCI_EXP_DEVCTL, PCI_EXP_DEVCTL_BCR_FLR);
  if (ret) {
    pci_restore_state(dev);
    return -EIO;
  }

  /* PCIe spec requires at least 100 ms after initiating FLR before accessing
   * configuration space or device registers. */
  msleep(100);
  (void)pci_wait_for_pending_transaction(dev);
  pci_restore_state(dev);
  return 0;
}

int pci_reset_bus(struct pci_dev *dev) {
  /* Reset affects other functions behind the bridge. LinuxKPI has no
   * coordinated bus reset/restore operation yet. */
  return dev ? -EOPNOTSUPP : -EINVAL;
}

int pcie_set_readrq(struct pci_dev *dev, int rq) {
  if (!dev || rq < 128 || rq > 4096 || (rq & (rq - 1)))
    return -EINVAL;
  u16 encoding = (u16)(__builtin_ctz((unsigned int)rq) - 7) << 12;
  int ret = pcie_capability_clear_and_set_word_locked(
      dev, PCI_EXP_DEVCTL, PCI_EXP_DEVCTL_READRQ, encoding);
  return ret ? -EIO : 0;
}

/* Max read request size in bytes (128..4096), as Linux returns it. amdgpu's
 * SI init (si.c) reads it and raises it to 512 when smaller. */
int pcie_get_readrq(struct pci_dev *dev) {
  u16 ctl = 0;
  if (!dev)
    return -EINVAL;
  pcie_capability_read_word(dev, PCI_EXP_DEVCTL, &ctl);
  return 128 << ((ctl & PCI_EXP_DEVCTL_READRQ) >> 12);
}

u32 pci_rebar_get_possible_sizes(struct pci_dev *pdev, int bar) {
  (void)pdev;
  (void)bar;
  return 0;
}

int pci_resize_resource(struct pci_dev *dev, int i, int size,
                        int exclude_bars) {
  (void)dev;
  (void)i;
  (void)size;
  (void)exclude_bars;
  return -ENOTSUPP;
}

int pci_enable_atomic_ops_to_root(struct pci_dev *dev, u32 cap_mask) {
  (void)dev;
  (void)cap_mask;
  return -EINVAL;
}

void pci_ignore_hotplug(struct pci_dev *dev) { (void)dev; }

void pci_restore_msi_state(struct pci_dev *dev) {
  struct kpi_pci_saved_caps *caps;
  struct pci_saved_state *state;

  if (!dev || !dev->msi_enabled)
    return;
  caps = kpi_pci_saved_caps(dev);
  if (!caps)
    return;
  state = &caps->state;
  if (state->msi_cap) {
    int cap = state->msi_cap;
    bool wide = state->msi_flags & PCI_MSI_FLAGS_64BIT;
    pci_write_config_word(dev, cap + PCI_MSI_FLAGS,
                          state->msi_flags & ~PCI_MSI_FLAGS_ENABLE);
    pci_write_config_dword(dev, cap + PCI_MSI_ADDRESS_LO, state->msi_address);
    if (wide)
      pci_write_config_dword(dev, cap + PCI_MSI_ADDRESS_HI,
                             state->msi_address_hi);
    pci_write_config_word(dev, cap + (wide ? PCI_MSI_DATA_64 : PCI_MSI_DATA_32),
                          state->msi_data);
    if (state->msi_flags & PCI_MSI_FLAGS_MASKBIT)
      pci_write_config_dword(
          dev, cap + (wide ? PCI_MSI_MASK_64 : PCI_MSI_MASK_32),
          state->msi_mask);
    pci_write_config_word(dev, cap + PCI_MSI_FLAGS, state->msi_flags);
  }
}

static int pci_pm_runtime_suspend(struct device *dev) {
  struct pci_dev *pdev = to_pci_dev(dev);
  const struct dev_pm_ops *pm = dev->driver ? dev->driver->pm : NULL;
  int error;

  if (!pm || !pm->runtime_suspend)
    return -ENOSYS;

  error = pm->runtime_suspend(dev);
  if (error)
    return error;

  if (!pdev->state_saved)
    (void)pci_save_state(pdev);
  if (pdev->pm_cap && pdev->current_state == PCI_D0)
    (void)pci_set_power_state(pdev, PCI_D3hot);
  return 0;
}

static int pci_pm_runtime_resume(struct device *dev) {
  struct pci_dev *pdev = to_pci_dev(dev);
  const struct dev_pm_ops *pm = dev->driver ? dev->driver->pm : NULL;

  if (pdev->pm_cap && pdev->current_state != PCI_D0)
    (void)pci_set_power_state(pdev, PCI_D0);
  if (pdev->state_saved)
    pci_restore_state(pdev);
  pci_restore_msi_state(pdev);

  if (!pm || !pm->runtime_resume)
    return -ENOSYS;
  return pm->runtime_resume(dev);
}

static int pci_pm_runtime_idle(struct device *dev) {
  const struct dev_pm_ops *pm = dev->driver ? dev->driver->pm : NULL;

  if (pm && pm->runtime_idle)
    return pm->runtime_idle(dev);
  return 0;
}

static const struct dev_pm_ops pci_dev_pm_ops = {
    .runtime_suspend = pci_pm_runtime_suspend,
    .runtime_resume = pci_pm_runtime_resume,
    .runtime_idle = pci_pm_runtime_idle,
};

struct resource *pci_bus_resource_n(const struct pci_bus *bus, int n) {
  (void)bus;
  (void)n;
  return NULL;
}

void pci_assign_unassigned_bus_resources(struct pci_bus *bus) { (void)bus; }
