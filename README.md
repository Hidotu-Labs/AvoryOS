
# AvoryOS

**An independent operating system built around a modern monolithic kernel.**

AvoryOS combines its own kernel architecture, selected Linux-compatible
interfaces, a glibc-based userland, and a graphical desktop environment.
The project focuses on performance, resource efficiency, and compatibility.

The primary target is x86_64, with an experimental AArch64 port available
for QEMU.

<p align="center">
  <img src="assets/showcase.png" alt="AvoryOS desktop" width="49%">
  <img src="assets/showcase2.png" alt="AvoryOS desktop showcase" width="49%">
</p>

<p align="center">
  <a href="docs/index.md">Documentation</a> ·
  <a href="docs/getting-started/building.md">Build Guide</a> ·
  <a href="docs/support/hardware-support-and-limitations.md">Hardware Support</a> ·
  <a href="CONTRIBUTING.md">Contributing</a>
</p>

> [!NOTE]
> AvoryOS is under active development. Linux compatibility is partial,
> and hardware support varies by device. The default QEMU VirtIO-GPU
> profile provides the most predictable desktop experience.

## Native Kernel Technologies

- **PULSE:** A weighted-fair CPU scheduler designed for low scheduling
  overhead and responsive workloads.
- **RAVE Tree:** A memory-efficient kernel indexing structure designed
  for fast lookups and reduced memory overhead.

## Highlights

- **Kernel:** Monolithic architecture with SMP, virtual memory, processes,
  syscalls, VFS, and networking.
- **ACPI:** ACPI support through [uACPI](https://github.com/uACPI/uACPI),
  including AML interpretation, SCI and GPE events, power button handling,
  S3 suspend, S4 hibernate, power-off, and reset.
- **Drivers:** Native storage, USB, and VirtIO-GPU paths, alongside
  selected Linux drivers integrated through LinuxKPI.
- **Userland:** Arch-package-based root filesystem with glibc,
  command-line tools, services, and a TTY installer.
- **Desktop:** Xorg and Wayland profiles, including Plasma, XFCE,
  IceWM, Cinnamon, and Weston components.
- **Architecture:** x86_64 with an experimental AArch64 port.

AMDGPU and Nouveau support are active development areas. A driver building
or booting does not guarantee support for every card, firmware version,
or workload.

See [hardware support and limitations](docs/support/hardware-support-and-limitations.md)
for current compatibility information.

## Performance

Performance and resource efficiency are central development goals
of AvoryOS.

Kernel development is supported by benchmarks and regression tests
covering:

- CPU scheduling, latency, and weighted fairness.
- Memory consumption and page cache efficiency.
- Filesystem and storage performance.
- Process creation and syscall overhead.
- Kernel data structure performance.

See [testing, diagnostics, and benchmarks](docs/development/testing-diagnostics-and-benchmarks.md)
for benchmark commands, methodology, and testing scope.

## Getting Started

### Run AvoryOS in QEMU

The primary build target is x86_64 from a Linux host.

See the [build guide](docs/getting-started/building.md) for dependencies
and setup instructions.

```sh
git clone https://github.com/Hidotu-Labs/AvoryOS.git
cd AvoryOS
./bootstrap.sh
make
make run
```

The bootstrap script prepares external kernel dependencies
(cc-runtime, limine-protocol, freestnd-c-hdrs, and uACPI)
and the prebuilt cross-compiler.

The default build generates the kernel, boot ISO, desktop disk image,
OVMF firmware, and configured Nouveau firmware profile.

The initial build requires network access and may take some time.

For software emulation without KVM:

```sh
make run-tcg
```

### Minimal Image

```sh
make minimal-iso
make run-minimal
```

The regular ISO uses `disk.img` as a separate drive.

See [images and installation](docs/installation/images-and-installer.md)
and the [QEMU guide](docs/virtualization/qemu-and-vfio.md)
for additional options.

## Experimental AArch64 Port

The AArch64 port boots on QEMU `virt` under TCG and provides
experimental SMP, ELF loading, shell, storage, and networking workflows.

```sh
# Boot the minimal AArch64 image
make ARCH=aarch64 run-minimal

# Open the serial AvoryOS shell
make ARCH=aarch64 run-shell

# Boot a minimal ext4 root image
make ARCH=aarch64 run-root

# Launch Bash with four virtual CPUs
make run-arm64 AARCH64_CPUS=4
```

The AArch64 port is a separate development path and is not yet
a general-purpose desktop target.

The early ext4 implementation supports a limited filesystem profile.

Build dependencies include Clang, LLD, QEMU with the `virt-11.1`
machine, `mkfs.fat`, and mtools. Storage tests require `mke2fs`;
`run-root` additionally requires `debugfs` and `e2fsck`.
Libc probes require Zig.

See [`scripts/aarch64/GNUmakefile`](scripts/aarch64/GNUmakefile)
for additional targets and development workflows.

## Development and Diagnostics

Boot self-tests and benchmarks are opt-in.

To enable kernel self-tests:

```sh
make KERNEL_CMDLINE='init=/sbin/init boot_selftest=1 screenlog'
```

<p align="center">
  <img src="assets/benchmark.png" alt="AvoryOS benchmark results" width="80%">
</p>

See [testing, diagnostics, and benchmarks](docs/development/testing-diagnostics-and-benchmarks.md)
for available tests and diagnostic workflows.

## Project Structure

| Path | Contents |
| --- | --- |
| `kernel/` | Kernel subsystems, architecture code, and LinuxKPI integration |
| `userland/` | Programs, tests, installer, and benchmarks |
| `initrd/`, `config/` | Boot-time files and system configuration |
| `scripts/` | Build, image, and virtualization tooling |
| `docs/` | Technical documentation and development guides |
| `assets/` | Screenshots, logo, and project media |

## Documentation

The [documentation index](docs/index.md) provides guides covering
kernel architecture, graphics, filesystems, networking, hardware
support, installation, troubleshooting, and development.

## Contributing

Contributions, bug reports, hardware compatibility reports,
and technical discussions are welcome.

Areas of development include:

- Kernel performance and scalability.
- Hardware and driver support.
- Linux compatibility.
- AArch64 development.
- Testing and documentation.

See [CONTRIBUTING.md](CONTRIBUTING.md) for the development workflow.

## Acknowledgements

AvoryOS incorporates selected Linux kernel components and upstream
drivers from the [Linux stable tree](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git).

The imported revision is recorded in
[`scripts/linux/baseline.txt`](scripts/linux/baseline.txt).
See the [upstream driver import guide](docs/development/upstream-driver-imports.md)
for integration details.

Imported files retain their original copyright and license notices;
those terms apply to the respective files.

ACPI support is provided by [uACPI](https://github.com/uACPI/uACPI),
a portable ACPI implementation. It is fetched at a pinned commit
by `bootstrap.sh` and distributed under its own license
(`kernel/uacpi/LICENSE`).

Thanks to the Linux kernel community, the uACPI developers,
and all upstream authors and contributors.

## License

AvoryOS is distributed under the terms in [LICENSE](LICENSE).
