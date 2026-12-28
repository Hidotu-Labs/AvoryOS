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

#include "pci_internal.h"

/* ── bus / root scaffolding ─────────────────────────────────────────────── */

static const struct dev_pm_ops pci_dev_pm_ops;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
const
#endif
struct bus_type pci_bus_type = {
    .name = "pci",
    .pm = &pci_dev_pm_ops,
};

/* Wrappers in native enumeration order.  They are never freed; see the file
 * header. */
struct pci_dev **kpi_devs;
int kpi_dev_count;

LIST_HEAD(kpi_pci_drivers);

/* Phase 6 boot-safety gate.  pci_register_driver() still registers the
 * "amdgpu" driver, but skips probing unless kpi_amdgpu=1 (module parameter,
 * from the Limine cmdline).  The default was flipped to 1 in C3: early init
 * must run on the passed GPU, and `kpi_amdgpu=0` stays as the one-line revert
 * to the C2 behavior.  Deliberately non-upstream; recorded in
 * docs/graphics/linuxkpi-driver-development.md. */
bool kpi_amdgpu = true;
module_param(kpi_amdgpu, bool, 0);

bool linuxkpi_pci_amdgpu_gate(void) { return kpi_amdgpu; }

/* Nouveau auto-probes NVIDIA display devices by default; kpi_nouveau=0
 * disables it and kpi_nouveau_bdf pins probing to one canonical BDF. */
bool kpi_nouveau = true;
bool kpi_nouveau_probed;
bool kpi_nouveau_probe_cleanup_test;
module_param(kpi_nouveau_probe_cleanup_test, bool, 0);
/* Orderly shutdown removes Nouveau through its normal PCI remove path so DRM
 * and GSP teardown run before native power-off. */
bool kpi_nouveau_remove_on_shutdown;
char kpi_nouveau_bdf[32];
module_param(kpi_nouveau, bool, 0);
module_param(kpi_nouveau_remove_on_shutdown, bool, 0);
module_param_string(kpi_nouveau_bdf, kpi_nouveau_bdf, sizeof(kpi_nouveau_bdf), 0);

bool linuxkpi_pci_nouveau_gate(void) { return kpi_nouveau; }
bool linuxkpi_pci_nouveau_probe_attempted(void) { return kpi_nouveau_probed; }

/* i915 auto-probes matching Intel display devices by default; kpi_i915=0
 * disables it and kpi_i915_bdf pins probing to one canonical BDF. */
static bool kpi_i915 = true;
static char kpi_i915_bdf[32];
bool kpi_i915_probe_test;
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
bool kpi_i915_probe_allowed(struct pci_driver *drv, struct pci_dev *pdev,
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

void kpi_i915_test_stolen(void) {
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

void kpi_i915_test_selection(struct pci_driver *drv) {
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
bool kpi_r8169_probe_fail_test;
module_param(kpi_r8169_probe_fail_test, bool, 0);
module_param_string(kpi_rtw89_8852be_bdf, kpi_rtw89_8852be_bdf,
                    sizeof(kpi_rtw89_8852be_bdf), 0);
module_param_string(kpi_rtw88_8822ce_bdf, kpi_rtw88_8822ce_bdf,
                    sizeof(kpi_rtw88_8822ce_bdf), 0);
module_param_string(kpi_broadcom_wl_bdf, kpi_broadcom_wl_bdf,
                    sizeof(kpi_broadcom_wl_bdf), 0);

bool kpi_realtek_probe_allowed(const struct pci_driver *drv,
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
bool kpi_amdgpu_probed;
int kpi_amdgpu_probe_result;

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

static const struct dev_pm_ops pci_dev_pm_ops = {
    .runtime_suspend = pci_pm_runtime_suspend,
    .runtime_resume = pci_pm_runtime_resume,
    .runtime_idle = pci_pm_runtime_idle,
};
