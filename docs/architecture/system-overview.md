# System overview

AvoryOS is an experimental x86_64 operating system with a monolithic kernel,
a Linux-oriented syscall compatibility layer, native device and filesystem
code, and a glibc-based userland. The top-level product build is currently
x86_64 even though the kernel makefile contains architecture-selection
support for additional targets.

## Main layers

1. **Boot:** Limine loads the kernel, passes memory, framebuffer, ACPI, and
   optional module information, and supplies the kernel command line.
2. **Kernel:** `kernel/src/` contains architecture setup, memory management,
   CPU and SMP support, scheduling, syscalls, VFS, networking, and native
   drivers.
3. **LinuxKPI:** `kernel/linuxkpi/` provides selected Linux API compatibility
   for imported Linux drivers. Imported upstream sources are built into the
   kernel; this is not a general Linux module ABI.
4. **Root filesystem:** Axon assembles an Arch-package-based target root with
   glibc. A separate minimal profile has its own package list and image.
5. **Userland and desktop:** The images include command-line tools, services,
   a TTY installer, and selected Xorg/Wayland desktop sessions.

The kernel has an early boot phase followed by a higher-half initialization
phase. It creates the scheduler and device/filesystem state, discovers or
mounts a root filesystem, then starts the requested init process. See
[boot and init](boot-and-init.md) for the concrete sequence and boot entries.

## Runtime boundaries

| Component | Owns | Important boundary |
| --- | --- | --- |
| Native kernel | CPU/memory management, scheduling, syscalls, VFS, sockets, and native devices | Most interfaces are implemented subsets; Linux ABI compatibility is not complete. |
| LinuxKPI | Bridges selected imported Linux drivers to kernel facilities | Imported code is linked into the kernel; there is no general module loader or Linux kernel module ABI. |
| Axon/rootfs | Installs the target's Arch packages and AvoryOS image configuration | Host package management is not used to provision the guest root. |
| Userland | Init scripts, login, package tools, installer, and desktop sessions | The regular image uses BusyBox init by default; the experimental systemd entry is separate. |

The normal product image targets x86_64. The kernel makefiles contain
architecture hooks, but that does not make the other architectures complete
or part of the supported product build.

## Scope and compatibility

“Linux-compatible” describes selected syscall and driver interfaces used by
the current userland; it does not mean every Linux syscall, kernel subsystem,
device, or application works. Check the relevant subsystem guide and its
validation commands before relying on a feature. A source file, compiled
object, successful boot, and validation on physical hardware are distinct
levels of evidence; see [hardware support and limitations](../support/hardware-support-and-limitations.md).

Sources: [kernel entry and init sequence](../../kernel/src/kernel.c),
[kernel source tree](../../kernel/src/),
[LinuxKPI sources](../../kernel/linuxkpi/),
[rootfs setup](../../scripts/setup-rootfs.sh).
