# VFS, storage, and filesystems

The virtual filesystem, page cache, mount namespaces, and pseudo-filesystems
are implemented in `kernel/src/fs/`. Block devices and partition discovery are
implemented under `kernel/src/drivers/storage/`.

## Storage devices

The native storage path includes ramdisk modules, NVMe, AHCI, and ATA/IDE
devices, with MBR/GPT partition discovery. NVMe and AHCI are initialized
during early storage setup; USB mass storage is covered separately in
[USB and audio](usb-and-audio.md). Root selection is a separate policy from
device probing: the boot module is considered first, followed by explicit
and discovered block devices. See [boot and init](../architecture/boot-and-init.md)
for the exact precedence.

## Filesystems

- ext4 and ext2 are the root-mount candidates in the kernel boot path.
- ext3 journal code shares parts of the ext2 implementation; do not infer
  root-mount support from the presence of the source file alone.
- exFAT and FAT12/FAT16/FAT32 have native filesystem implementations.
  The FAT driver is unified: shared mount, directory, file and allocation
  modules under `kernel/src/fs/fat/` dispatch through per-variant
  `fat12.c`, `fat16.c`, and `fat32.c` modules.
- tmpfs, ramfs, devfs, procfs, sysfs, devpts, and cgroupfs provide in-memory
  or kernel-generated filesystems.

The exFAT driver supports read/write mounts and operations including directory
and file creation, resize, move, remove, Unicode lookup, and files larger than
4 GiB. Read-only and overwrite mount options are available; TexFAT is
read-only. Current VFS limits include 127 UTF-8 bytes per path component and
file-backed mapping offsets within the 32-bit page cache. Mount support and
the syscall surface can have limits beyond those of the on-disk format.

The FAT12/FAT16/FAT32 driver supports read/write mounts with short and long
file names, fixed FAT12/16 root directories, subdirectories, allocation and
truncation. It can be mounted as `vfat`, `fat12`, `fat16`, `fat32`, or
`msdos`; the on-disk variant is selected from the BPB geometry.

Use the QEMU regression scripts after building the ISO and OVMF:

```sh
python3 scripts/tests/test_exfat_read_boot.py
python3 scripts/tests/test_fat_boot.py
```

Sources: [VFS and filesystem code](../../kernel/src/fs/),
[block/storage drivers](../../kernel/src/drivers/storage/),
[root mount sequence](../../kernel/src/kernel.c),
[exFAT boot test](../../scripts/tests/test_exfat_read_boot.py),
[FAT boot test](../../scripts/tests/test_fat_boot.py).
