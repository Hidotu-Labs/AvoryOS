# Building AvoryOS

The supported top-level build flow targets x86_64 from a Linux host. The
default `make` target builds the kernel, boot ISO, desktop disk image, OVMF
firmware, and the pinned Nouveau desktop firmware profile; it is not just a
kernel compile. The firmware profile can add substantial download and disk
image work: the default is all selected GSP firmware families, while
`NOUVEAU_CHIPS=ad106` narrows staging to one chip family.

## Host requirements

Install the host tools and development packages used by the full default
`make` flow. On Ubuntu/Debian:

```sh
sudo apt update
sudo apt install build-essential git curl python3 python3-venv pkg-config \
  bc zstd xorriso nasm unzip meson ninja-build \
  libarchive-dev libcurl4-openssl-dev libepoxy-dev libglib2.0-dev \
  libpixman-1-dev libvirglrenderer-dev libsdl2-dev libslirp-dev \
  gcc-mingw-w64-x86-64 qemu-system-x86 \
  e2fsprogs util-linux parted dosfstools mtools
```

The default flow also builds host virglrenderer and QEMU variants. Meson and
Ninja build those components; `libepoxy-dev` is needed by virglrenderer, while
QEMU's configure step needs the GLib, Pixman, SDL2, and virglrenderer
development files. `python3-venv` lets QEMU create its Python build
environment. QEMU may download its pinned Python build dependencies during
configuration, so that step needs network access.

The `pkg-config` modules `libarchive` and `libcurl` are required to build the
host Axon program. `zstd` is needed by `tar` to extract compressed Arch package
archives. `unzip` extracts the Quake II demo archive, and
`gcc-mingw-w64-x86-64` builds the Windows compatibility benchmark. The
LinuxKPI import script requires `bc` and a host C compiler for
upstream-generated headers. `make run-usb-storage` creates a FAT test image
and needs `mkfs.fat` from `dosfstools`. A failure from one of these tools is a
host setup issue; errors reported by a package hook inside `build/arch/rootfs`
are a separate target rootfs issue.

The kernel and the Rust-based `kria` userland program use different Rust
targets. Install Rust with rustup and add both targets:

```sh
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh
. "$HOME/.cargo/env"
rustup target add x86_64-unknown-none x86_64-unknown-linux-musl
```

The kernel uses NASM's `ERETS`/`ERETU` instructions and needs NASM 3.02 or
newer. If the Ubuntu/Debian `nasm` package is older, install a current release
from the [NASM download page](https://www.nasm.us/). `clang` is optional and is
only needed if explicitly building the kernel with `CC=clang`; GCC is the
default host compiler.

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

## Source layout

Hand-written source files stay under about 800 lines. A larger one is divided
into files in the same directory: the first keeps the original name, the others
extend it (`tcp.c`, `tcp_input.c`, `tcp_output.c`), and what they share is in
`<name>_internal.h`. The kernel build finds new `.c` files by itself. The top
makefile is divided the same way: `scripts/make/run.mk` holds the QEMU targets,
`disk-image.mk` the desktop image and `minimal.mk` the release image.
`kernel/linux/` is imported and is never edited or divided.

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
