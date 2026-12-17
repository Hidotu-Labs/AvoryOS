# Hardware support and limitations

This page distinguishes code present in the tree from behavior validated by
a specific test. Driver files or build gates alone do not prove that a
device, firmware revision, or desktop workload works.

| Area | Source/build path | Validation entry point |
| --- | --- | --- |
| x86_64 boot | Limine, `kernel/src/`, top-level build | `make`, `make run` |
| QEMU VirtIO graphics | Native VirtIO-GPU and DRM paths | `make run`; graphics options in the QEMU guide |
| NVMe and AHCI/ATA | `kernel/src/drivers/storage/` | QEMU boot tests and NVMe self-tests |
| USB controllers, HID, storage, audio | `kernel/src/drivers/usb/`, Rust USB modules | `make run-usb-storage`, `make run-usb-hub`, USB tests |
| Wired networking | Native RTL8139/e1000/e1000e and selected LinuxKPI imports | `RUN_NIC` QEMU profiles; systemd desktop test checks service startup, not network throughput |
| Filesystems | VFS and filesystem implementations under `kernel/src/fs/` | exFAT QEMU test; root boot tests |
| CPU devices and temperature sensors | `/dev/cpu/N/{cpuid,msr}`, native coretemp/k10temp under `kernel/src/drivers/cpu/` | `python3 scripts/tests/test_cpu_drivers_boot.py`; physical sensor exposure depends on CPU/firmware |
| AMDGPU/Nouveau | Imported Linux DRM drivers through LinuxKPI | Dedicated VFIO/GPU targets; results are hardware-specific |

The standard product build is x86_64. AMDGPU and NVIDIA paths are active
development areas; use VirtIO graphics for the standard QEMU path. The
LinuxKPI r8169 wired driver is selected by default, while the Realtek RTW88
and RTW89 wireless build gates are disabled by default. Systemd boot is
experimental. A successful QEMU test validates only the exercised emulated
device and test path; it does not establish physical-device compatibility.

When adding a support claim, record the exact PCI/USB identity, firmware,
kernel build tag, command line, topology, test command, and result. Keep
“implemented”, “builds”, “boots”, and “validated on hardware” as separate
status levels.

Sources: [README feature summary](../../README.md),
[driver tree](../../kernel/src/drivers/),
[LinuxKPI build selections](../../kernel/GNUmakefile),
[Limine boot entries](../../limine.conf),
[test scripts](../../scripts/tests/).
