# Root filesystem, packages, and services

The regular desktop root is assembled under `build/arch/rootfs` with Axon
using Arch package metadata. It uses glibc from that target root; the
prebuilt GCC cross-compiler supplies the compiler, not the target libc.
Rootfs provisioning is implemented in
[`scripts/setup-rootfs.sh`](../../scripts/setup-rootfs.sh) and the package
selection is listed in [`scripts/rootfs-packages.txt`](../../scripts/rootfs-packages.txt).

## Full and minimal profiles

The regular image has the broad desktop package set and AvoryOS-specific
configuration. The independent minimal profile is assembled by
[`scripts/build-minimal.sh`](../../scripts/build-minimal.sh) from
[`scripts/minimal-rootfs-packages.txt`](../../scripts/minimal-rootfs-packages.txt);
it includes an XFCE/Xorg desktop and a smaller service/package selection.
These are distinct rootfs builds, not a single package toggle.

The target image also builds and installs the AvoryOS Axon client. Its host
bootstrap uses the managed Axon checkout, while package configuration for
the target is kept separate from the host package manager.

The target package selection is maintained in
[`scripts/rootfs-packages.txt`](../../scripts/rootfs-packages.txt); the
minimal profile has its own list. Rootfs provisioning uses Axon to download
and extract Arch packages on the build host. This is separate from the
installer, which copies already-installed files from the live image without
fetching packages.

## Init and services

The default image uses BusyBox init with
[`config/init/inittab`](../../config/init/inittab) and
[`config/init/rcS`](../../config/init/rcS). The rc script mounts pseudo
filesystems, performs filesystem setup, and starts services with guarded
availability checks. Services include the system bus, systemd-resolved,
udevd, NetworkManager, PipeWire, and display/session support, but these
individual systemd programs do not make systemd PID 1. The default Limine
entry starts BusyBox init.

An experimental systemd Limine entry is available in the regular image.
Treat it as a separate test path; use `make test-systemd` to run the
repository's boot test. Desktop setup includes Xorg/SDDM and selected
sessions such as Plasma, XFCE, or IceWM. The minimal profile has its own
session configuration and early startup scripts.

Sources: [full rootfs setup](../../scripts/setup-rootfs.sh),
[full package list](../../scripts/rootfs-packages.txt),
[minimal rootfs builder](../../scripts/build-minimal.sh),
[init configuration](../../config/init/),
[Limine profiles](../../limine.conf).
