# Troubleshooting

## Build tools and host dependencies

| Error | Likely cause | Action |
| --- | --- | --- |
| `cc: No such file or directory` | No host C compiler | Install the compiler/build tools; on Debian-family hosts use `build-essential`. |
| `pkg-config is required` | Host Axon build cannot find `pkg-config` | Install `pkg-config` (or the distribution's `pkgconf` package). |
| Missing `libarchive` or `libcurl` pkg-config module | Development headers/pkg-config metadata are absent | Install the corresponding development packages, e.g. `libarchive-dev` and `libcurl4-openssl-dev`. |
| `tar: zstd: Cannot exec` | Host `tar` cannot extract `.zst` package archives | Install the `zstd` executable package. |
| Apt reports `404 Not Found` for package versions | Local package indexes may be stale or the mirror is syncing | Run `sudo apt update`, then retry the install. |

## Rootfs hook failures

Errors mentioning `chroot`, `/usr/bin/locale-gen`, `/proc`, systemd hooks,
PackageKit, or a missing target catalog file occur while Axon is preparing
`build/arch/rootfs`. They are not fixed by installing an Ubuntu package with
the same name: the failing command is being run inside the target root.
For `/proc` errors, note that some package hooks expect procfs to be mounted
inside their chroot; capture the full hook context rather than treating the
first failing message as the only failure. Check whether the named program
exists in the target root and whether the selected package set is complete.
Preserve the complete build log and report the failing hook and target path.

## Installer

The installer copies packages already present in the live image and does not
fetch packages from the network. A package-selection or copy error should be
diagnosed from `/tmp/avory-installer.log` in the live session, not by
re-running host `pacman`. Verify the selected target disk and format flags
before retrying a failed install.

## QEMU

If KVM is unavailable, try `make run-tcg`. TCG is slower but does not require
`/dev/kvm`. If the desktop does not start with the host's GL stack, try
`make run RUN_VIRGL=0`; capture the serial log under `build/logs/` when
reporting the failure.

For boot failures, first confirm that the ISO and the matching `disk.img` are
both available for the standard QEMU target. The distribution ISO is
self-contained, while the normal ISO expects a separate root disk. See
[boot flow](architecture/boot-and-init.md) and
[QEMU workflows](virtualization/qemu-and-vfio.md).
