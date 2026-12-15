# AvoryOS

**An experimental operating system for x86_64 PCs.** AvoryOS combines a
monolithic kernel, a glibc-based userland, selected Linux-compatible
interfaces, and a graphical desktop. An early AArch64 port is available for
QEMU.

<p align="center">
  <img src="assets/showcase.png" alt="AvoryOS desktop" width="49%">
  <img src="assets/showcase2.png" alt="AvoryOS desktop showcase" width="49%">
</p>

> [!NOTE]
> AvoryOS is a work in progress. Linux compatibility is partial, and driver
> support varies by device. For the most predictable desktop demo, use the
> default QEMU VirtIO-GPU profile.

## Highlights

- **Kernel:** x86_64 virtual memory, SMP scheduling, processes, syscalls, VFS,
  and networking.
- **ACPI:** full ACPI support through [uACPI](https://github.com/uACPI/uACPI),
  including the AML interpreter, SCI and GPE events, the power button, S3
  suspend, S4 hibernate, power-off, and reset.
- **Drivers:** native storage, USB, and VirtIO-GPU paths, plus selected Linux
  drivers integrated through LinuxKPI.
- **Userland:** an Arch-package-based root filesystem with glibc, command-line
  tools, services, and a TTY installer.
- **Desktop:** image profiles offer different Xorg and Wayland sessions,
  including Plasma, XFCE, IceWM, Cinnamon, and Weston components.
- **AArch64:** an experimental QEMU port covering early boot, SMP, ELF loading,
  storage, and networking probes. It is a separate development path, not the
  standard desktop image.

AMDGPU and Nouveau support are active development areas. A driver building or
booting does not guarantee support for every card, firmware version, or
workload; see [hardware support and limitations](docs/support/hardware-support-and-limitations.md).

## Try AvoryOS in QEMU

The supported product build targets x86_64 from a Linux host. The full
dependency list and setup notes are in the
[build guide](docs/getting-started/building.md).

```sh
git clone https://github.com/Hidotu-Labs/AvoryOS.git
cd AvoryOS
./bootstrap.sh
make
make run
```

`./bootstrap.sh` fetches the kernel's external sources (cc-runtime,
limine-protocol, freestnd-c-hdrs, and uACPI at the commit pinned in the
script) and the prebuilt cross-compiler. The default `make` builds the kernel, boot ISO, desktop disk image, OVMF
firmware, and configured Nouveau firmware profile. It also prepares managed
build dependencies, so the initial build can take time and needs network
access. `make run` requests KVM; use `make run-tcg` for QEMU software
emulation.

For the minimal image profile:

```sh
make minimal-iso
make run-minimal
```

The regular ISO uses `disk.img` as a separate drive. See
[images and installation](docs/installation/images-and-installer.md) for image
details and the [QEMU guide](docs/virtualization/qemu-and-vfio.md) for launch
options.

## Experimental AArch64 port

The AArch64 path boots the kernel on QEMU `virt` under TCG. It has small boot,
ELF, shell, storage, and networking workflows; the source makefile documents
their tools and options.

```sh
# Boot the minimal AArch64 image
make ARCH=aarch64 run-minimal

# Open the serial AvoryOS shell
make ARCH=aarch64 run-shell

# Boot a minimal ext4 root image
make ARCH=aarch64 run-root

# Launch the Bash console image with four virtual CPUs
make run-arm64 AARCH64_CPUS=4
```

The early ext4 path supports a limited filesystem profile. The shell and
root-image targets are prototype workflows, not a general-purpose AArch64
desktop distribution. See [`scripts/aarch64/GNUmakefile`](scripts/aarch64/GNUmakefile)
for additional probes such as dynamic ELF loading, musl, and userland
networking. The boot image needs Clang, LLD, QEMU with the `virt-11.1` machine,
`mkfs.fat`, and mtools. The storage and root-image checks need `mke2fs`;
`run-root` also needs `debugfs` and `e2fsck`. Libc probes need Zig.

## Diagnostics and development

Boot self-tests and benchmarks are opt-in. For example, add
`boot_selftest=1` to the kernel command line:

```sh
make KERNEL_CMDLINE='init=/sbin/init boot_selftest=1 screenlog'
```

See [testing, diagnostics, and benchmarks](docs/development/testing-diagnostics-and-benchmarks.md)
for test commands and scope, and [contributing](CONTRIBUTING.md) for the
development workflow.

## Project map

| Path | Contents |
| --- | --- |
| `kernel/` | Kernel sources, LinuxKPI integration, and architecture code |
| `userland/` | Programs, tests, installer, and benchmarks |
| `initrd/`, `config/` | Boot-time files and system configuration |
| `scripts/` | Build, image, and QEMU tooling |
| `docs/` | Architecture, setup, support, and development guides |
| `assets/` | Screenshots, logo, and project media |

Start at the [documentation index](docs/index.md) for architecture, graphics,
filesystems, networking, troubleshooting, and other guides.

## Acknowledgements

AvoryOS incorporates a selected subset of the Linux kernel and upstream Linux
drivers from the [Linux stable tree](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git).
Thanks to the Linux kernel community and the original authors and maintainers
of that code. The imported revision is recorded in
[`scripts/linux/baseline.txt`](scripts/linux/baseline.txt). See the
[upstream driver import guide](docs/development/upstream-driver-imports.md)
for how that source is brought into AvoryOS. Imported files retain their own
copyright and license notices; those terms apply to the respective files.

ACPI support is provided by [uACPI](https://github.com/uACPI/uACPI), a
portable ACPI implementation. Thanks to its authors and contributors.
`bootstrap.sh` checks it out into `kernel/uacpi` at a pinned commit; it is
distributed under its own license (see `kernel/uacpi/LICENSE`).

## License

AvoryOS is distributed under the terms in [LICENSE](LICENSE).
