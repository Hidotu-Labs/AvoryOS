# AvoryOS documentation

AvoryOS is an experimental x86_64 operating system. These guides describe the
current source tree and build workflows; they are not a promise of complete
Linux compatibility or hardware support. When behavior changes, verify the
implementation and tests linked from the relevant page.

## Getting started

- [Building from source](getting-started/building.md)
- [QEMU, virtualization, and VFIO](virtualization/qemu-and-vfio.md)
- [Images and installation](installation/images-and-installer.md)

## System architecture

- [System overview](architecture/system-overview.md)
- [Boot and init flow](architecture/boot-and-init.md)
- [Rave tree](architecture/rave-tree.md)
- [VANE tree](architecture/vane-tree.md)

## Kernel and devices

- [Memory, SMP, and scheduling](kernel/memory-smp-and-scheduling.md)
- [CPU power management](kernel/cpu-power-management.md)
- [Processes, syscalls, and compatibility](kernel/processes-syscalls-and-compatibility.md)
- [VFS, storage, and filesystems](kernel/vfs-storage-and-filesystems.md)
- [Networking](kernel/networking.md)
- [USB and audio](kernel/usb-and-audio.md)
- [Display, desktop, and GPU support](graphics/display-desktop-and-gpu-support.md)
- [Lenovo G500 i915 testing](graphics/i915-laptop-testing.md)
- [ACPI battery, AC adapter, and lid plan](plans/acpi-battery-ac-lid.md)
- [LinuxKPI driver development](graphics/linuxkpi-driver-development.md)

## Userland and development

- [Root filesystem, packages, and services](userland/rootfs-packages-and-services.md)
- [TTY installer](userland/installer.md)
- [Upstream Linux driver imports](development/upstream-driver-imports.md)
- [Testing, diagnostics, and benchmarks](development/testing-diagnostics-and-benchmarks.md)

## Support

- [Hardware support and limitations](support/hardware-support-and-limitations.md)
- [Troubleshooting](troubleshooting.md)

## Documentation maintenance

Build manifests, test fixtures, and generated inputs belong beside the scripts
or tests that consume them, not in this documentation tree. Keep this index and
the root [README](../README.md) aligned when adding or renaming guides.
