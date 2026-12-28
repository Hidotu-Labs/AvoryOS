# TTY installer

The native TTY installer is built from `userland/installer/` and is included
in the image. It guides the user through keyboard/network configuration,
target disk selection, partition layout, account settings, desktop selection,
and installation confirmation.

## Disk layout and data safety

The guided layouts create a FAT32 EFI System Partition and an ext4 root.
Optional layouts add swap or a separate `/home`; a custom layout and an
existing-partition workflow are also available. The root must be ext4 and
formatted. The installer validates the partition roles and disk capacity
before applying changes. Existing partitions can be retained in the
non-destructive workflow when they are not selected for formatting.

Wiping or formatting a partition is destructive. Confirm the selected disk,
partition roles, and format flags on the review screen before starting the
install. Do not select the live installation medium as the target.

The installer installs the Limine boot files for UEFI and BIOS and generates
entries with the installed root selector. Desktop choices are based on
packages actually present in the live image: KDE Plasma, Cinnamon, XFCE, IceWM, or
console-only.

Package installation is offline: the installer resolves packages and
dependencies from the live image's local pacman database, then copies the
selected package files and database entries to the target. It does not
download packages during installation. It also copies AvoryOS-owned
configuration and files not owned by a selected package.

The full log is written to `/tmp/avory-installer.log` in the live session;
the progress UI shows a short tail. On success, the post-install screen
offers reboot, a target chroot shell, or exit. Remove the installation medium
before rebooting into the new system.

## Testing in QEMU

```sh
make run-installer
make run-installed
```

The QEMU target uses a separate sparse target image. The test target keeps
the live disk read-only/snapshot-backed so installation writes go to the
target image, not the live system.

Sources: [installer UI](../../userland/installer/main.c),
[partition validation](../../userland/installer/disks.c),
[install procedure](../../userland/installer/install.c),
[package selection](../../userland/installer/packages.c),
[QEMU installer targets](../../scripts/make/run.mk).
