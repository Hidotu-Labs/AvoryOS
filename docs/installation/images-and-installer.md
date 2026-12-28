# Images and installation

AvoryOS has separate build paths for a regular boot ISO, a self-contained
distribution ISO, and an independent minimal image.

## Image types

- `avoryos-x86_64.iso` contains the kernel and Limine boot files. The normal
  QEMU workflow attaches `disk.img` separately. The ISO build strips the
  disk-module lines from its Limine config; the kernel and disk are distinct
  boot inputs.
- `avoryos-dist.iso` embeds a resized copy of the desktop disk as a Limine
  module, so the ISO can boot without a separate root disk. The packaging
  script extracts the ext4 partition, shrinks it, adds writable slack, and
  repairs the embedded MBR partition length before building the hybrid ISO.
- `avoryos.3.1.5.iso` is built from the independent `build/minimal/` rootfs
  and disk image. Its rootfs, package list, and disk are separate from the
  regular desktop root; the disk is an MBR image with an ext2 root partition.

```sh
make
make minimal-iso
make run-dist
```

`create_dist_usb.sh` defaults to 64 MiB of free-space slack for the regular
distribution image; the minimal build supplies its own slack value. The
source `disk.img` is not overwritten by this resize. Do not write an ISO or
raw image to a physical disk unless you have checked the destination device;
writing to the wrong device can destroy its contents.

The regular desktop disk is built as a GPT disk image (16 GiB by default,
overridable with `DISK_SIZE_MIB`). `disk.img` is writable guest state, so stop
QEMU before rebuilding it. Use `make disk-rebuild` to force a refresh and
`make clean-disk` only when you intend to remove the image and its caches.

## TTY installer

The installer is available from the Limine menu and through QEMU:

```sh
make run-installer
make run-installed
```

The TTY installer supports a generated partition layout or existing
partitions, an EFI System Partition, an ext4 root, optional swap and separate
mount points. Existing selected partitions can be retained when they are not
marked for formatting; the root partition must be ext4 and formatted. Read
the installer's disk summary and confirmation screen carefully before
proceeding.

The QEMU installer test uses `build/install-target.img` as its target. It is
separate from `disk.img`; remove or recreate that target only if you intend to
discard the installed test system.

The normal ISO needs both its ISO and the matching `disk.img`; the
distribution and minimal ISOs include their root image as a Limine module.
For the kernel's module-first root discovery and exact filesystem candidates,
see [boot and init](../architecture/boot-and-init.md).

Sources: [image creation](../../scripts/make/disk-image.mk),
[distribution ISO script](../../create_dist_usb.sh),
[installer disk validation](../../userland/installer/disks.c),
[installer execution](../../userland/installer/install.c).
