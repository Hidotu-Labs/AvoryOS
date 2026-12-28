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
- overlayfs (`kernel/src/fs/overlay/overlayfs.c`) presents a writable upper
  layer over one or more read-only lower layers. It is mounted with
  `mount(2)` as type `overlay` with `lowerdir=`, `upperdir=` and `workdir=`
  options (`lowerdir` accepts up to 8 colon-separated layers, leftmost
  highest). Writes and metadata changes copy the file up into the upper
  layer; deletions leave `.wh.<name>` whiteouts, recreated directories are
  marked opaque with `.wh..wh..opq`, and names beginning with `.wh.` are
  reserved and hidden from the merged view. The work directory must exist,
  be empty and live on the upper filesystem. The upper and lower layers may
  be ext2/ext4, tmpfs or ramfs (nested overlays and FUSE-backed layers are
  rejected). There is no new-API (`fsopen`) support yet; use `mount(2)`.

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

## Mount namespaces and cached pages

A path opened in a private mount namespace returns a view node that points at
the real file node. Cached pages always belong to the real node
(`vfs_backing_node()`), and lookups below the root filesystem share its cached
nodes through `vfs_finddir_raw()`. Code that passes a node to a `vfs_cache_*`
function must pass the backing node: a view has a cache of its own, so using it
copies the pages and hides shared writes from writeback.

## Tests

Use the QEMU regression scripts after building the ISO and OVMF:

```sh
python3 scripts/tests/test_exfat_read_boot.py
python3 scripts/tests/test_fat_boot.py
python3 scripts/tests/test_overlay_boot.py
python3 scripts/tests/test_tmpfs_umount_boot.py
python3 scripts/tests/test_namespace_cache_boot.py
# Live-root style check against the full Arch rootfs image (disk.img)
python3 scripts/tests/test_overlay_arch_boot.py
```

The overlay Arch test boots the probe kernel with `disk.img` attached through
a QEMU snapshot, mounts its ext4 root read-only as the overlay lower layer
over a tmpfs upper layer, then runs the Arch userland (glibc dynamic
binaries, bash, `systemd --version`) from the merged root via `chroot` and
checks copy-up, whiteouts, rename and remount persistence without modifying
the lower layer.

Sources: [VFS and filesystem code](../../kernel/src/fs/),
[block/storage drivers](../../kernel/src/drivers/storage/),
[root mount sequence](../../kernel/src/kernel.c),
[exFAT boot test](../../scripts/tests/test_exfat_read_boot.py),
[FAT boot test](../../scripts/tests/test_fat_boot.py),
[overlayfs boot test](../../scripts/tests/test_overlay_boot.py),
[overlayfs Arch live-root test](../../scripts/tests/test_overlay_arch_boot.py).
