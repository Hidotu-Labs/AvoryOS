# Intel i915 GPU support for AvoryOS

**Status — proposed.** The first release target is a software-rendered Xorg
desktop on one Intel-driven monitor. A separate milestone proves hardware
rendering. Keep both build and probe opt-in during bring-up.

Use the [LinuxKPI import path](../graphics/linuxkpi-driver-development.md)
already used for AMDGPU and Nouveau. Reuse imported DRM, GEM and KMS and the
AvoryOS DRM file bridge. Leave native VirtIO-GPU available for regression
testing and recovery. This avoids maintaining a second Intel modesetting
implementation and preserves the Linux userspace ABI.

## Target and evidence

Start with one x86-64 UEFI desktop, provisionally Kaby Lake GT2
(`8086:5912`), with one direct HDMI or DisplayPort connection. A desktop
avoids the initial need for panel power sequencing and backlight validation.
Confirm the actual test machine before enabling any PCI ID. If it differs,
check the pinned i915 PCI table, platform quirks, submission mode and firmware
again. Exclude Xe-only devices, discrete GPUs, multi-display, suspend,
display audio, media acceleration and Vulkan from the first release.

On that machine, capture a known-good Linux boot with PCI IDs, revision,
domain:bus:slot.function (BDF), BARs, host bridge, reserved graphics memory,
IOMMU state, driver logs, loaded firmware, EDID, active mode and renderer.
Repeat with stock AvoryOS and record the boot framebuffer and memory map.
Keep serial logging and a tested driver-disabled boot entry available.
QEMU with VirtIO can validate compatibility and fallback. Require real
hardware evidence for Intel scanout and rendering.

The Lenovo G500 hardware inventory and test sequence are documented in the
[laptop test guide](../graphics/i915-laptop-testing.md).

## Implementation sequence

Each stage ends with a check that must pass before expanding the scope.
All new flags and test names below are proposals.

### 1. Import and link with probing disabled

- Keep the [stable pin](../../scripts/linux/baseline.txt) at v6.18.44.
  Extend `scripts/linux/subset.txt` for i915, Intel headers and dependencies.
  Audit the pinned i915 Kconfig selections against `scripts/linux/files.txt`
  and existing LinuxKPI services. Add shared DRM helpers only once.
- Extend `scripts/linux/kbuild-subset.py` to evaluate the i915 Makefile,
  including nested `gt-y` lists, conditional objects and the GVT include.
  Compare the selected objects against upstream Kbuild with matching config.
  Disable optional GVT, debug and selftest features. Fail on unhandled rules
  that affect the selected objects.
- Add `KPI_I915 ?= 0` to `kernel/GNUmakefile`, its configuration stamp,
  shared graphics conditions and per-driver include/module flags. Check
  top-level make propagation. Regenerate with `scripts/linux-import.sh`.
  Keep any necessary source changes in `scripts/linux/patches/`.
- Triage compile and link errors with `scripts/kpi-triage.sh`. For each
  missing API, record its caller, required semantics and focused test.
  Implement required behavior or explicitly disable the dependent feature.
  Reject success-returning placeholders.

**Pass when** clean builds link with i915 off, i915 alone among imported
GPU drivers, and all three enabled. Toggle the gate without cleaning and
verify the linked symbols change. Boot the combined build with VirtIO and
verify that i915 never probes by default.

#### Phase 1 validation

The v6.18.44 import selects 291 i915 objects, in the same order as GNU
make's evaluation of the pinned Makefile. The build also selects the
common DRM display helpers, binary search and MIPI DSI packet helpers.
The kernel linked in all three configurations.

| `KPI_I915` | Other imported GPU drivers | Verification |
| --- | --- | --- |
| `0` | AMDGPU and Nouveau | Rebuild without cleaning removed the i915 probe symbol. |
| `1` | Neither | The i915 initcall ran and the VirtIO-GPU guest completed its userspace smoke test. |
| `1` | AMDGPU and Nouveau | All three driver symbols linked. VirtIO-GPU and the LinuxKPI regression tests passed in QEMU. |

The link includes LinuxKPI tasklet state and RCU work, sequence counters,
native buffer mapping, and adapter functions for PCI and timing. The
tasklet regression checked disabled scheduling, re-enable and self-requeue.
The i915 import leaves unsupported options disabled, including legacy
userptr and shmem mmap, DSI bus registration, panel followers, GT sysfs,
and GuC relay logging. Native PCI resource setup and reserved graphics
memory discovery still require hardware work.

Reproduce with `scripts/linux-import.sh`, followed by
`make -C kernel KPI_I915=1 KPI_AMDGPU=0 KPI_NOUVEAU=0` or
`make -C kernel KPI_I915=1` to include AMDGPU and Nouveau.

### 2. Constrain PCI binding and diagnose failures

Follow the Nouveau gate in `kernel/linuxkpi/src/pci.c`. Require all of
`kpi_i915=1`, an exact canonical `kpi_i915_bdf`, a validated Intel display
ID and an upstream PCI match. Apply the check before device ownership or
hardware changes. Keep upstream force-probe restrictions. Verify initcall
registration and parameter parsing in the static kernel.

The selector checks the runtime flag, canonical domain-zero BDF, PCI
vendor and display class, a supported preflight ID, and the upstream PCI table. The preflight IDs
are Kaby Lake desktop GT2 (`8086:5912`) and Ivy Bridge mobile GT2
(`8086:0166`, the expected ID for the G500 HD Graphics 4000). It logs a skip reason or the
selected device's BAR and IRQ information.

For a selected device the gate now also requires sized MMIO (BAR0) and
GMADR (BAR2) memory resources and a decodable stolen range contained in a
firmware-reserved, non-PMM-managed range. It then publishes the range as
`intel_graphics_stolen_res` and runs the upstream probe
through the common LinuxKPI probe path with failed-probe unwind. The
native GOP console quiesce exists (`kpi_i915_fb_quiesce=1`, drop-and-switch
without a backbuffer flush) but defaults off during bring-up so a stuck
probe remains visible on the panel; the imported aperture-removal helper
is an inert stub, so this is the handoff mechanism once enabled. A
registered hardware DRM primary suppresses the native `ascentdrm` firmware
card at registration time, so Xorg auto-selection sees the Intel device
only; a failed probe leaves the firmware card as fallback. Real-hardware
probe results on the G500 are still pending first boot of this path.

Boot the i915-enabled kernel with `kpi_i915_probe_test=1` to run the
selector against the upstream PCI table and a synthetic PCI device. The
fixture covers disabled or malformed selectors, missing and mismatched
BDFs, wrong vendor and class, an unlisted PCI ID, duplicate binding and
failure to match the upstream table. Only the matched fixture may invoke
the mock callback. A hardware probe and its unwind tests are pending.

### 3. Bring up the hardware dependencies

The first preflight reads the selected GPU's PCI configuration and uses the Ivy Bridge
or Kaby Lake layout to decode the stolen memory base and size. It requires containment in a
saved Limine reserved range and rejects pages managed by the native
allocator. A missing, split, or conflicting reservation stops this check.
On success the range is published as `intel_graphics_stolen_res`. The
native GOP console can be quiesced (`KD_GRAPHICS`, drop-and-switch) before
the upstream probe, which resets the engines and modesets the pipe that was
scanning out the firmware framebuffer; it defaults off during bring-up
(`kpi_i915_fb_quiesce=1` enables it) so probe progress stays visible. The boot fixture tests the
decoder without issuing PCI configuration reads to a synthetic device.

Preserve the order in the pinned `i915_driver_probe()`. Instrument each
boundary and its unwind path. A software-rendered desktop still needs the
driver's graphics engine (GT) and memory initialization to complete.

| Probe boundary | AvoryOS work and verification |
| --- | --- |
| PCI, early probe and MMIO | Verify host bridge lookup, PCI resources, mapping bounds, cache attributes, register access, forcewake and bounded waits. Check device identity against Linux. |
| Hardware and memory | Audit firmware-reserved graphics RAM against the physical allocator before binding. Verify DMA addresses, scatter/gather mapping, cache coherency, global graphics translation table (GGTT) reservations and per-process page tables. Test pin, map, write, read back and release. |
| Display before interrupts | Validate ACPI OpRegion, video BIOS table (VBT), power domains and connector routing. Establish how the boot scanout is protected before any conflicting framebuffer removal. Implemented natively: `linuxkpi_i915_opregion_vbt()` reads the VBT from the OpRegion via ASLS (RVDA or mailbox #4) because `CONFIG_ACPI` is unset and the upstream accessors are stubs returning NULL. It is delivered through the shim firmware loader's sentinel name (`avoryos/i915-opregion-vbt.bin`, selected by `i915.vbt_firmware=` in the limine cmdline), so the imported driver tree stays unpatched. |
| Interrupts and GEM | Verify interrupt delivery and masking, workqueues, timers, locking, runtime power references, shmem page lifetime, fences and engine initialization. Test completion and timeout paths under load. |
| Display completion and registration | Verify DDC/AUX reads, EDID, mode enumeration and atomic state checks. Publish only a successfully initialized device through the existing DRM bridge. |

Derive firmware paths from the pinned platform tables and reference boot.
For Kaby Lake check the display microcontroller (DMC) image first. Evaluate
GuC and HuC requirements separately. Extend `scripts/linux/firmware-manifest.txt`,
the matching checksum list and installer coverage for selected blobs. Test
missing and corrupt files. Record which features degrade and which errors
must abort probe.

**Pass when** a hardware boot reaches registration with expected resources.
Inject failures at each boundary and check for leaked IRQs, mappings, pinned
pages, pending work and stale nodes. Before takeover verify the old console
still works. After takeover verify recovery over serial and reboot with
`kpi_i915=0` if firmware scanout cannot be restored.

### 4. Prove scanout and desktop operation

1. Audit `kernel/linuxkpi/src/drm_file.c`, `kernel/src/linuxkpi/drm_console.c`
   and `kernel/src/fs/pseudo/sysfs_pci.c` for minor allocation, framebuffer
   handoff, `boot_vga` and `DRIVER=i915`. Stop old console writers before
   reusing their memory. Resolve nodes by PCI identity throughout.
2. Extend `userland/test_kpi_drm.c` or add a dedicated test. Open the
   matching primary node, acquire DRM master, select a connected output,
   allocate and mmap two dumb buffers, and draw distinct patterns. Run an
   atomic test-only commit, then a real modeset. Alternate buffers for
   1,000 flips and verify events, vblank progress and visible output.
   Restore state and close all handles.
3. Add an opt-in Xorg modesetting profile under `config/xorg/` with
   acceleration disabled. Check profile selection and `initrd/avory-drm.sh`
   for fixed GPU assumptions. Test Xorg exit, console reacquisition,
   relaunch, monitor reconnect and orderly reboot.

**First release gate** — three cold boots, a complete flip run and a
30-minute desktop session with no hangs, corruption, lost events or
unbounded memory growth. Repeat the disabled boot and VirtIO tests.
Record the actual renderer as software.

### 5. Qualify hardware acceleration separately

Audit render-node permissions and the Mesa version in the target image.
The existing `scripts/build-virgl-guest.py` selects only VirGL. Verify that the image ships the Mesa driver for the selected Intel GPU,
using Iris for Kaby Lake or Crocus for an Ivy Bridge target. Preserve
the VirtIO image path.

Trace the selected Mesa driver's required queries, GEM create/mmap,
context and VM management, execbuffer submission, synchronization and
buffer sharing. Add a small `userland/test_kpi_i915.c` exercising those
operations, bounded completion, invalid handles and process exit with
work pending. Verify context isolation, reset recovery and cleanup before
enabling general render-node access.

**Pass when** a known draw produces correct readback, the reported renderer
is Intel hardware, observed engine activity matches the workload, and
repeated application launches and a 30-minute accelerated session complete
without unexpected resets. Retest software scanout and existing GPU paths.

## Review and rollout

Land import/build plumbing, PCI gating, compatibility services, hardware
probe, display and acceleration as independently reviewable changes.
Keep real probing disabled until the required dependencies are in place.
For each hardware result attach the AvoryOS revision, Linux pin, build gates,
command line, topology, firmware hashes, serial log and test outcome. Track
untested hardware separately. Expand the allowlist one validated PCI ID at
a time. Decide on default enablement in a separate review.

## References

- [AvoryOS graphics paths](../graphics/display-desktop-and-gpu-support.md)
- [Linux 6.18 i915 driver documentation](https://docs.kernel.org/6.18/gpu/i915.html)
- [Pinned probe and teardown code](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/drivers/gpu/drm/i915/i915_driver.c?id=1efe5d048a391de3ead2804b2e7f86376c356cc5)
- [Pinned Intel PCI IDs](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/drm/intel/pciids.h?id=1efe5d048a391de3ead2804b2e7f86376c356cc5)
