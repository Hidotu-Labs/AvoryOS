# Building AvoryOS

The supported top-level build flow targets x86_64 from a Linux host. The
default `make` target builds the kernel, boot ISO, desktop disk image, OVMF
firmware, and the pinned Nouveau desktop firmware profile; it is not just a
kernel compile. The firmware profile can add substantial download and disk
image work: the default is all selected GSP firmware families, while
`NOUVEAU_CHIPS=ad106` narrows staging to one chip family.

## Host requirements

Install the base build tools and the dependencies Axon checks when it is built
on the host. On Ubuntu/Debian, a starting point is:

```sh
sudo apt update
sudo apt install build-essential nasm git python3 curl bc pkg-config \
  libarchive-dev libcurl4-openssl-dev zstd xorriso qemu-system-x86 \
  e2fsprogs util-linux parted dosfstools mtools
```

Some targets have additional host requirements. The default virgl `make run`
path may build local virglrenderer and QEMU variants; those paths also use
Meson and Ninja. The LinuxKPI import script requires `bc` and a host C
compiler for upstream-generated headers. `make run-usb-storage` creates a
FAT test image and needs `mkfs.fat` from `dosfstools`.

The `pkg-config` modules `libarchive` and `libcurl` are required to build the
host Axon program. `zstd` is needed by `tar` to extract compressed Arch package
archives. A failure from one of these tools is a host setup issue; errors
reported by a package hook inside `build/arch/rootfs` are a separate target
rootfs issue.

## Bootstrap and build

```sh
./bootstrap.sh
make
```

Bootstrap fetches the managed source dependencies and the prebuilt GCC
cross-compiler used for userland. The target libc headers and libraries come
from the Axon-provisioned rootfs, not the compiler bundle's old sysroot.

Useful top-level targets:

```sh
make kernel
make setup-rootfs
make userland-build
make minimal-iso
```

The top-level `make kernel` target runs `setup` first, which also prepares the
regular target rootfs and managed toolchain before importing/building the
kernel. `make -C kernel` is the kernel-local build entry point once its
toolchain and imported Linux subset are already prepared.

The default images are `avoryos-x86_64.iso` and `disk.img`. The regular ISO
expects the disk image as a separate drive; see [QEMU and VFIO](../virtualization/qemu-and-vfio.md)
and [image installation](../installation/images-and-installer.md).

## Generated files and cleanup

Build products and downloaded trees live under `build/`, `toolchain/`, and
other generated paths. `make clean` cleans the kernel and regular ISO;
`make clean-disk` removes `disk.img` and its build caches; `make clean-all`
also removes `build/arch` and the minimal image; `make distclean` removes ISO,
Limine, OVMF, and kernel build products. These targets do not all remove the
same files. Read the corresponding recipes before cleaning if you need to
preserve a generated rootfs, disk, or downloaded toolchain.

Sources: [GNUmakefile](../../GNUmakefile), [kernel/GNUmakefile](../../kernel/GNUmakefile),
[bootstrap.sh](../../bootstrap.sh), [Axon host setup](../../scripts/axon-common.sh),
[toolchain setup](../../scripts/glibc-toolchain.sh).
