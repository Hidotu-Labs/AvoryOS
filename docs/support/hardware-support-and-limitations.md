# Hardware support and limitations

This page distinguishes code present in the tree from behavior validated by
a specific test. Driver files or build gates alone do not prove that a
device, firmware revision, or desktop workload works.

| Area | Source/build path | Validation entry point |
| --- | --- | --- |
| x86_64 boot | Limine, `kernel/src/`, top-level build | `make`, `make run` |
| QEMU VirtIO graphics | Native VirtIO-GPU and DRM paths | `make run`; graphics options in the QEMU guide |
| NVMe and AHCI/ATA | `kernel/src/drivers/storage/` | QEMU boot tests and NVMe self-tests |
| USB controllers, HID, storage, audio, cameras | `kernel/src/drivers/usb/`, Rust USB modules | `make run-usb-storage`, `make run-usb-hub`, USB tests |
| Wired networking | Native RTL8139/e1000/e1000e and selected LinuxKPI imports | `RUN_NIC` QEMU profiles; systemd desktop test checks service startup, not network throughput |
| Broadcom Wi-Fi | BCM43142 (`14e4:4365`) through the LinuxKPI `wl` driver | Reported working by the maintainer; see [Networking](../kernel/networking.md#broadcom-wi-fi-wl) |
| Filesystems | VFS and filesystem implementations under `kernel/src/fs/` | exFAT QEMU test; root boot tests |
| CPU devices and temperature sensors | `/dev/cpu/N/{cpuid,msr}`, native coretemp/k10temp under `kernel/src/drivers/cpu/` | `python3 scripts/tests/test_cpu_drivers_boot.py`; physical sensor exposure depends on CPU/firmware |
| Panel brightness | i915/amdgpu backlight and ACPI brightness keys | `python3 scripts/tests/test_backlight_boot.py` (fake panel); confirmed on a laptop |
| Laptop hotkeys | ACPI power/sleep buttons, Lenovo `VPC2004` Fn keys (`kernel/src/acpi/hotkeys.c`), PS/2 media keys | `scripts/tests/hotkeys/run.sh`, `python3 scripts/tests/test_acpi_hotkeys_boot.py` (fake devices); confirmed on a laptop |
| AMDGPU/Nouveau | Imported Linux DRM drivers through LinuxKPI | Dedicated VFIO/GPU targets; results are hardware-specific |

The standard product build is x86_64. AMDGPU and NVIDIA paths are active
development areas; use VirtIO graphics for the standard QEMU path. The
LinuxKPI r8169 wired driver is selected by default, as is Broadcom `wl` when
its package is available. The Realtek RTW88 and RTW89 wireless build gates are
disabled by default. Systemd boot is
experimental. A successful QEMU test validates only the exercised emulated
device and test path; it does not establish physical-device compatibility.

Known gaps from the December 2026 code audit:

- The Rust code is built without overflow checks in release builds, and a Rust
  panic halts the machine.
- The aarch64 framebuffer size (`height * pitch`) is not range-checked.
- Kernel self-tests are linked into the normal kernel and only run with
  `boot_selftest=1`.

When adding a support claim, record the exact PCI/USB identity, firmware,
kernel build tag, command line, topology, test command, and result. Keep
“implemented”, “builds”, “boots”, and “validated on hardware” as separate
status levels.

Sources: [README feature summary](../../README.md),
[driver tree](../../kernel/src/drivers/),
[LinuxKPI build selections](../../kernel/linux-objects.mk),
[Limine boot entries](../../limine.conf),
[test scripts](../../scripts/tests/).
