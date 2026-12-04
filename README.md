# AvoryOS

AvoryOS is an open-source hobby operating system for x86_64 PCs. It includes a monolithic kernel, selected Linux-compatible syscall interfaces, POSIX-oriented userland, networking, and a graphical desktop environment.

![AvoryOS desktop](assets/showcase.png)
![AvoryOS desktop showcase](assets/showcase2.png)

## Features

- x86_64 kernel with SMP scheduling, virtual memory, and a virtual filesystem
- Storage support for NVMe, AHCI, IDE, and ramdisk devices
- IPv4 and IPv6 networking
- Graphics support through VirtIO-GPU and a LinuxKPI layer for Linux DRM drivers
- Userland based on glibc and an Arch package root filesystem
- Desktop sessions including KDE Plasma, Cinnamon, XFCE, IceWM, and Weston

AMDGPU and NVIDIA support is under active development. For stable graphics in QEMU, use the default make run target.

## Boot speed and diagnostics

The regular and minimal Limine configurations use a five-second menu timeout.
Change `timeout:` in `limine.conf` or `limine-minimal.conf` before rebuilding
if you want a different delay.

Kernel boot stress tests and benchmarks are opt-in. Add `boot_selftest=1` to
the kernel command line to run the early memory/CPU tests and LinuxKPI suites
at their usual initialization stages. For example:

```sh
make KERNEL_CMDLINE='init=/sbin/init boot_selftest=1 screenlog'
```

Boot-memory reclamation checks large mappings against reclaimable memory ranges,
rather than scanning the memory map again for every 4 KiB page. Active mappings
keep the same page protections.

SATA/AHCI uses direct DMA for word-aligned kernel heap buffers. Startup logs
report total AHCI and per-disk setup times; engine and IDENTIFY waits are
bounded, and absent legacy ATA devices exit probing immediately.

Normal boots still initialize all devices and drivers. Individual diagnostic
options such as `vfs_selftest=1`, `fb_bench=1`, and `rcu_bench=1` remain available.

## Build

On a Linux host, install the usual build tools and utilities, including Make, a C compiler, NASM, Git, Python 3, `xorriso`, QEMU, and the ext4 and partitioning utilities (`e2fsprogs`, `parted` or `util-linux`).

Bootstrap required dependencies and toolchains:

```sh
./bootstrap.sh
```

Build the kernel and the default bootable images:

```sh
make
```

The userland benchmarks build as individual `.elf` targets like the other
tests. They cover VFS, CPU usage, process startup, RAM and heavy iterations;
see [testing and benchmark instructions](docs/development/testing-diagnostics-and-benchmarks.md).

The default target builds the kernel, ISO, GPT disk image, OVMF firmware, and
the default Nouveau firmware profile. To run the system in QEMU:

Each kernel source state gets a generated build tag, shown in the boot message and `uname -v`. Rebuilding without kernel or LinuxKPI source changes keeps the same tag; changing those sources generates a new one.

```sh
make run
```

`make run` uses KVM. To run with QEMU's software emulation instead:

```sh
make run-tcg
```

For a smaller image, build and run the minimal profile:

```sh
make minimal-iso
make run-minimal
```

## AArch64 early boot

Build and run the experimental AArch64 kernel on QEMU `virt` under TCG:

```sh
make ARCH=aarch64 run-minimal
```

This target needs Clang, LLD, QEMU with the `virt-11.1` machine,
`mkfs.fat`, and mtools. It uses Limine 11.2.1's `limine/BOOTAA64.EFI`
and the AArch64 code and variable images in `edk2-ovmf/`. The
[arm64 baseline](docs/arm64-p0-baseline.md) records the tested versions.

The build creates `kernel/bin-aarch64/kernel` and the FAT boot image
`build/aarch64/boot.img`. The guest prints usable RAM over PL011, reports
three expected EL1 faults from the VM checks, verifies timer preemption of
two workers, then loads a static AArch64 `/init` from the boot image.
The init probe checks its entry stack, writable BSS, and basic Linux arm64
syscall behavior. The guest powers off after `AArch64 EL0 write: PASS`,
`AArch64 EL0 exit: PASS`, and `AvoryOS AArch64 boot: PASS`. The probe also checks clone, exec and
wait, TLS and SIMD isolation, signal return, and read-only ELF text.

Run the module-backed serial shell with:

```sh
make ARCH=aarch64 run-shell
```

At the `avory>` prompt, type `help`, `hello`, or `exit`.
`hello` executes a separate AArch64 ELF and reports its exit status.
This shell supports the bundled program and runs one foreground child at a time.

To exercise the same checks with a second memory layout:

```sh
make ARCH=aarch64 AARCH64_RAM_MIB=512 run-minimal
```

To exercise the experimental virtio-blk transport, install `mke2fs` and run:

```sh
make ARCH=aarch64 run-storage
```

The target creates a private disk, checks that a block write and flush
survive a second boot, and checks that the ext4 filesystem bytes are
unchanged.

To boot the minimal ext4 root based on the same block device:

```sh
make ARCH=aarch64 run-root
```

The target builds a private ext4 image and boots with `root=/dev/vda`.
AvoryOS loads `/init` and `/bin/hello` from ext4, overwrites and flushes
the preallocated `/p4-state` file, and reads it back on a second boot.
The target also checks the filesystem with `e2fsck` and verifies the
missing-root diagnostic. It requires `mke2fs`, `debugfs`, and `e2fsck`.

The arm64 boot path supports a minimal ext4 profile with 4 KiB blocks,
plain extent leaves, and no journal or metadata checksums. General
userspace file operations still require the shared VFS and ext4 mount path.

To exercise four vCPUs and the dynamic ELF interpreter:

```sh
make ARCH=aarch64 AARCH64_CPUS=4 run-minimal
make ARCH=aarch64 AARCH64_CPUS=4 run-root
make ARCH=aarch64 AARCH64_CPUS=4 run-dynamic
make ARCH=aarch64 AARCH64_CPUS=4 run-shared
make ARCH=aarch64 AARCH64_CPUS=4 run-libc
make ARCH=aarch64 AARCH64_CPUS=4 run-net
```

The SMP probe verifies preemptible kernel threads on the secondary CPUs,
concurrent mapping, cross-CPU TLB invalidation, queued work stealing,
and concurrent EL0 processes using separate address spaces. The loader probes
exercise relative relocations, a call into a bundled shared object, and
static musl startup and TLS. `run-libc` requires Zig with its Linux musl
toolchain. `run-net` requires QEMU user networking and checks Ethernet
and ARP against its restricted virtual gateway.

To test the dynamic musl root and userspace networking:

```sh
make ARCH=aarch64 AARCH64_CPUS=4 run-libc-dso-root AARCH64_MUSL_LOADER=/path/to/ld-musl-aarch64.so.1
make ARCH=aarch64 AARCH64_CPUS=4 run-net-user
```

The first test uses a caller-supplied AArch64 musl loader to load a shared
library from ext4 and check file reads and directory enumeration. The
second uses Python 3 and a private QEMU peer to exercise concurrent UDP
and TCP sockets, gateway routing, and TCP retransmissions. Both tests run
offline.

### AArch64 QEMU terminal

```sh
make run-arm64 AARCH64_CPUS=4
```

Type directly in the QEMU window at the `root@AvoryOS:/#` prompt. This
boots native AArch64 Bash. The first build downloads the pinned Bash,
musl, Readline, ncurses, BusyBox and Fastfetch packages. To use your launching terminal
instead, set `AARCH64_DISPLAY=none`.

The default root includes Bash, BusyBox `ls` and Fastfetch. Fastfetch
reports the information available from the early AArch64 kernel and root
filesystem, including the kernel release, uptime, vCPU count, memory,
swap status and root filesystem usage.
Use `exit` to shut down. The AArch64 runner uses QEMU TCG. On an x86_64
host it translates ARM instructions in software, while the default x86_64
runner uses KVM when available. The AArch64 defaults are
`-cpu max,lpa2=off` and multi-threaded TCG with a 128 MiB translation cache.
LPA2 is disabled for compatibility with the current boot chain. To compare
CPU models or adjust the cache, set `AARCH64_CPU=cortex-a57` or
`AARCH64_TCG_TB_MIB=256` on the make command line.

To test a different guest root, set `AARCH64_ROOT_IMAGE=/path/to/root.img`.
Use an unpartitioned ext4 image compatible with the early ext4 reader,
with an AArch64 ELF at `/init`. QEMU attaches the image in snapshot mode
by default. Set `AARCH64_ROOT_PERSIST=1` to commit guest writes to the
image. For a persistent Bash session on the default console disk, run
`make run-arm64 AARCH64_ROOT_PERSIST=1`. Bash redirection can create
regular files directly under `/` on the console image, and `mv` can
rename them to unused names in that directory. New files hold up to 4 KiB.
Existing initialized extents support overwrites. General allocation and
directory operations still require the shared VFS and ext4 path.

The serial terminal supports `/dev/tty`, `/dev/null`, and basic termios
controls for canonical input and echo. With a foreground command reading
from the console, Ctrl+C interrupts it, Ctrl+Z stops it, and `fg` resumes
it. Ctrl+D sends EOF on an empty input line. General job control and PTYs
remain open.

## exFAT

Mount a clean exFAT volume with `mount -t exfat /dev/<device> /mnt`. The
driver supports file and directory creation, resizing, moving and removal,
Unicode lookups using the volume's upcase table, and files larger than 4 GiB.
Use `-o ro` for a read-only mount or `-o overwrite` for writes confined to
existing initialized data. TexFAT volumes can be mounted read-only. The VFS
currently limits a path component to 127 UTF-8 bytes and file-backed mappings
to offsets within its 32-bit page cache.

Run `python3 scripts/tests/test_exfat_read_boot.py` after building the ISO and
OVMF. The tests use QEMU, a static musl compiler and `exfatprogs` to exercise
the driver and check the resulting images with `fsck.exfat`.

## Project layout

- `kernel/` — kernel source and LinuxKPI compatibility code
- `userland/` — userland programs and utilities
- `initrd/` — early boot configuration and services
- `scripts/` — build and setup scripts
- [Documentation index](docs/index.md) — build, architecture, kernel, graphics, userland, testing, and support guides
- [Contributing](CONTRIBUTING.md) — development, testing, and pull request guidance
- `assets/` — images and other project assets

## License

See [LICENSE](LICENSE).
