# Boot and init flow

## Limine entries

The regular [Limine configuration](../../limine.conf) includes entries for
the default desktop, an experimental systemd boot, the TTY installer, and a
rescue shell. The [minimal configuration](../../limine-minimal.conf) has
minimal, installer, rescue, safe-graphics, and Nouveau-oriented entries.
Both configurations currently set a five-second timeout. Change `timeout:`
in the corresponding configuration before rebuilding if you need a
different delay.

The normal ISO build strips the disk-module lines from the regular Limine
configuration because QEMU supplies `disk.img` as a separate NVMe drive. The
self-contained distribution ISO instead embeds a disk image as a Limine
module. These are different boot layouts.

## Kernel initialization

The Limine entry point validates the boot protocol response and initializes
the framebuffer/serial log, physical memory, CPU tables, syscall entry,
interrupts, virtual memory, heap, ACPI, and CPU state. The higher-half path
starts the scheduler and APs, discovers block devices, initializes the VFS
and drivers, and then mounts a root filesystem.

ACPI is provided by [uACPI](https://github.com/uACPI/uACPI). `bootstrap.sh`
checks it out into `kernel/uacpi` (git-ignored) at the commit pinned by
`UACPI_COMMIT`; bump that deliberately, since the host interface in
`kernel/src/acpi/uacpi_host.c` tracks uACPI's kernel API. It comes up in three stages:
early table access before the PMM (SRAT/SLIT for NUMA), MADT parsing after
the VMM, and the full AML namespace, SCI, GPEs and power button right after
PCI enumeration. Sleep (S3/S4), power-off and reset go through uACPI. The boot
option `acpi=tables` skips the AML stage and keeps table access only.

Hibernation writes memory to one partition: `resume=` on the kernel command
line (`PARTLABEL=`, `PARTUUID=` or a device name), otherwise the first GPT Linux
swap partition. It must be on NVMe, because SATA disks are already suspended when
the image is written, and it needs room for the memory in use. The image goes
after the pages swapped to the same partition and is erased as soon as the next
boot finds it, so a failed resume becomes a normal boot. `/sys/power/state` lists
`disk` only while all of this holds; systemd also requires that partition to be
active swap (`/proc/swaps`), so without one the desktop does not offer Hibernate.
`scripts/tests/test_power_actions_boot.py` tests power-off, reboot and a full
hibernate cycle.

For root discovery, the kernel first checks for a Limine disk module exposed
as `ram0`. If it contains a partition table, partition 1 is tried first; the
whole module is then tried as a raw filesystem. Only after those module paths
fail does the kernel honor an explicit `root=` selector (`PARTUUID=`,
`PARTLABEL=`, or a block-device name). Automatic discovery then prefers the
`AvoryOS-Root` and `rootfs` labels, followed by Linux-root partition types,
the remaining partitions, and finally raw block devices. Each candidate is
tried as ext4 and then ext2. This is not a general auto-mounter for every
filesystem, and a valid `root=` value does not override a mountable `ram0`
module.

The normal ISO removes the Limine module entry and expects a separate root
disk; the self-contained distribution and minimal ISOs embed a module. This
explains why the live module can take precedence over an attached disk's
existing root partition.

## Init selection

An `init=<path>` kernel command-line argument is executed first. If it cannot
be started, the kernel tries `/sbin/init`, `/sbin/openrc-init`, and finally
`/bin/bash`. The default image's `/sbin/init` is wired to BusyBox; its
`/etc/init.d/rcS` script mounts pseudo-filesystems and starts the configured
services. The Limine entry label says “OpenRC”, but the actual startup
implementation is the image's configured init and rc script.

The systemd menu entry is explicitly experimental and starts
`/usr/lib/systemd/systemd` directly; it does not use BusyBox `rcS`. The rescue
entry runs Bash with `screenlog` so early messages remain visible. Add
`boot_selftest=1` to the kernel command line to run opt-in boot self-tests;
other diagnostics are listed in [testing and diagnostics](../development/testing-diagnostics-and-benchmarks.md).

Sources: [Limine entries](../../limine.conf),
[minimal entries](../../limine-minimal.conf),
[kernel boot and root mounting](../../kernel/src/kernel.c),
[default rc script](../../config/init/rcS),
[ISO assembly](../../GNUmakefile).
