# BCM43142 LinuxKPI feasibility and implementation plan

The Lenovo G500 target is the Broadcom BCM43142 PCIe adapter (`14e4:4365`).
Linux Wireless lists `wl` for the BCM43142. The Broadcom hybrid driver uses
wrapper source and a precompiled host-side object. AvoryOS links LinuxKPI
drivers into its kernel, so the first milestone is determining whether that
object can be integrated. [Linux Wireless device table](https://wireless.docs.kernel.org/en/latest/en/users/drivers/b43.html)
· [Arch driver package](https://archlinux.org/packages/extra/x86_64/broadcom-wl-dkms/)
· [AvoryOS LinuxKPI model](../graphics/linuxkpi-driver-development.md)

## Phase 1 — Audit the hybrid driver and run a link experiment

- Obtain the hybrid source package for the confirmed BCM43142. Record the
  wrapper, distro patches, binary object checksum, and package terms that apply
  to local builds and redistribution. Use a local package input for the experiment.
- Inspect the x86-64 object with `readelf`, `nm`, and `objdump`. Inventory
  relocations, sections, and undefined symbols. Compare the wrapper's Linux API
  usage and the object's ABI assumptions with the static AvoryOS build.
- Compile the wrapper separately and attempt an opt-in static link. Check
  required symbols, calling conventions, linker sections, and initialization.
  Document any dependency whose behavior LinuxKPI cannot currently provide.

**Exit check.** Produce a working experimental link with a credible path to
runtime compatibility, or record the specific binary, API, or packaging
constraint that blocks the port. Continue to Phase 2 only if the experiment
supports it. If blocked, evaluate an adapter supported by an open Linux driver
and verify the G500's card compatibility before choosing a replacement.

## Phase 2 — Integrate the driver and probe the G500

- Add a default-off experimental `KPI_BROADCOM_WL` build option using the
  verified local package input. Select the wireless components required by the
  wrapper and fix missing LinuxKPI APIs based on the audit.
- Reuse the [PCI probe controls](../../kernel/linuxkpi/src/pci.c) to restrict
  bring-up to `14e4:4365` at an explicitly selected BDF. Verify PCI resource
  mapping, DMA, IRQ delivery, driver initialization, and cleanup on failure.
- Capture logs through wireless device registration on cold boot and reboot.
  Check that disabling the probe leaves the card unclaimed and that wired
  networking still works.

**Exit check.** The selected G500 adapter probes and registers a wireless
device reliably with the experimental build.

## Phase 3 — Validate scanning, association, and traffic

- Verify the wrapper's wireless userspace interface. For its `cfg80211` path,
  connect `nl80211` discovery, command dispatch, and events to AvoryOS's
  [Generic Netlink socket path](../../kernel/src/socket/netlink/af_netlink.c).
- Verify scan results, WPA2 association through `wpa_supplicant`, DHCP, DNS,
  bidirectional traffic, and reconnect after reboot.
- Document the tested package, BIOS and PCI IDs, build and probe options, and
  remaining limitations in the [networking guide](../kernel/networking.md).

**Exit check.** The G500 reliably joins the test network and passes traffic
using the documented build and boot procedure.

## Estimate

Budget a few focused days for the package audit and initial link experiment.
Estimate hardware bring-up and connectivity after the binary compatibility
and packaging questions are resolved.
