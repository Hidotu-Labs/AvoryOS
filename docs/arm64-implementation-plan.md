# AvoryOS arm64 implementation plan

The first supported arm64 platform is QEMU `virt` using AArch64 UEFI and Limine. The release target is a native serial shell, a persistent ext4 root, and stable operation with one and four vCPUs under TCG. Use `aarch64` in build targets and artifact names. Plan desktop graphics, physical boards, and 32-bit userspace as follow-up work.

Pin the QEMU machine profile, firmware, bootloader, and toolchain for reproducible tests. The proposed guest profile uses little-endian AArch64, 4 KiB pages, PL011, and GICv3. Keep x86_64 as the default build and run its existing boot probes as changes land.

## Phase 0 — Establish the baseline

**Status:** Complete for the local QEMU fixture. See the [P0 baseline and boot contract](arm64-p0-baseline.md).

- Record a clean x86_64 build and a representative boot-probe result. Use the existing [boot-probe runner](../scripts/tests/boot_probe.py) as the starting point for automated checks.
- Inventory architecture dependencies in the [kernel entry point](../kernel/src/kernel.c), [HAL](../kernel/src/hal/hal.h), memory management, scheduler, and syscall code. Identify the C and Rust symbols needed by a minimal kernel, including those currently selected only in the x86_64 build.
- Confirm the pinned Limine binary and protocol header support the required AArch64 boot contract, including the DTB route through UEFI and the later multiprocessor handoff. If firmware does not provide the required DTB, package one generated for the pinned QEMU hardware profile. [Limine protocol](https://github.com/limine-bootloader/limine-protocol/blob/trunk/PROTOCOL.md) · [QEMU virt documentation](https://www.qemu.org/docs/master/system/arm/virt.html)

**Exit check:** Record the baseline, the selected emulator and firmware, and the boot information the kernel can rely on. Identify any bootloader upgrade required before Phase 1.

## Phase 1 — Build a bootable image and reach serial

**Status:** Complete on the pinned QEMU fixture. Run `make ARCH=aarch64 run-minimal`
to build the UEFI image, verify PL011 output with the display disabled, and
power off after the success marker.

- Add an opt-in arm64 build in the [top-level makefile](../GNUmakefile) and [kernel makefile](../kernel/GNUmakefile). Select arm64 sources and compiler flags explicitly. Add the AArch64 entry assembly and linker script. Give kernel objects, firmware state, image staging, and disk artifacts distinct architecture paths.
- Add arm64 UEFI packaging with Limine's `BOOTAA64.EFI`. Provide a headless QEMU launcher that uses AArch64 firmware and TCG. Start with a minimal kernel image so the desktop rootfs and imported graphics code are outside the initial build dependency chain.
- Define the entry stack and exception-level contract from the pinned protocol. Initialize early PL011 logging and parse the required boot responses. Make the framebuffer optional and keep the current x86 initialization sequence behind its platform path.

**Exit check:** A clean cross-build produces an `EM_AARCH64` kernel. The UEFI image reaches the kernel under TCG and prints an entry marker, exception level, and usable memory range to serial. Repeat without a framebuffer.

## Phase 2 — Initialize memory, interrupts, and scheduling

**Status:** Complete for the single-CPU QEMU profile. AArch64 uses the
shared PMM and buddy allocator for new page tables, ELF frames, and kernel
thread stacks. The shared VMA tree tracks the init process's anonymous
mappings, and the shared EEVFD run queue selects kernel threads on timer
interrupts. The boot probe checks that two threads make progress through
preemption and that both stacks return to the allocator. The VM probe
recovers from execute, write-protection, and unmapped-access faults at
512 MiB and 1 GiB.

The kernel retains the firmware handoff mappings during early boot.
File-backed VMAs and general process address spaces are part of later
phases. Secondary CPU scheduling and cross-CPU invalidation are covered
by Phase 5.

- Build the minimal DTB discovery needed for the UART, GIC, architectural timer, and later PCI host bridge. Install exception vectors and record useful fault context, including ESR, FAR, and the saved PC.
- Reuse the physical allocator and generic VM policy. Add the AArch64 translation-table backend, including user and kernel permissions, execute protection, device attributes, required barriers, and local TLB invalidation. Reserve bootloader data, the kernel, and any modules until their contents can be safely reclaimed.
- Implement local interrupt state, timer IRQs, per-CPU and current-thread state, and the AArch64 context switch. Start with one CPU. Keep the initial FP/SIMD policy simple with eager saves once userspace uses those registers.

**Exit check:** Timer ticks preempt two kernel threads. Map, protect, unmap, and fault probes pass. The kernel boots with two configured RAM sizes and reports an intentional fault with usable serial diagnostics.

## Phase 3 — Start native Linux arm64 userspace

**Status:** The single-CPU QEMU exit checks pass. The static serial shell
launches the separately linked `/bin/hello` module and collects its exit
status. The automated boot probe exercises process cloning, exec, wait,
TLS and SIMD context isolation, delivery and return from a self-directed
signal, and a child fault on read-only ELF text. A copied image with the
wrong ELF machine field is rejected before EL0 entry.

The module-backed profile supports one foreground child, which runs when
the parent waits on a single vCPU. It uses a small syscall dispatcher and a limited
`SIGUSR1` handler path with the native arm64 signal-frame layout. BusyBox,
VFS-backed exec, and general process and signal scheduling require more
of the shared Linux userspace ABI. [Linux arm64 signal context](https://raw.githubusercontent.com/torvalds/linux/master/arch/arm64/include/uapi/asm/sigcontext.h)

- Implement EL0 entry, exception return, and `svc` dispatch. Map Linux arm64 syscall numbers and register arguments to existing handlers. Audit architecture-specific structure layouts where syscalls copy register state or ABI data across the user boundary.
- Extend the [ELF loader](../kernel/rust/src/sched/elf.rs) to select the native AArch64 machine type. Build the initial stack and auxiliary vector, implement fault-safe user copies, and preserve TLS and register state across thread switches. Add native signal delivery and `rt_sigreturn`.
- Boot a statically linked AArch64 init from a Limine module. Run the direct syscall probe and the small serial shell. Bring up static BusyBox when the broader syscall and VFS support is available. Defer dynamic linking and the vDSO until static userspace works.

**Exit check:** The serial shell launches an external AArch64 executable. Guest probes cover fork or clone, exec, wait, TLS, FP/SIMD state, signal return, and memory protection. The loader rejects a wrong-architecture ELF.

## Phase 4 — Boot and persist a minimal root filesystem

**Status:** The minimal root exit checks pass on the single-CPU QEMU
fixture. Modern virtio-blk over DTB-discovered virtio-mmio registers
`vda` in the shared block registry. The boot path resolves `root=/dev/vda`,
reads `/init` and `/bin/hello` as ext4 files, and loads them without
Limine rescue modules. `run-root` verifies a same-size overwrite of the
preallocated `/p4-state` file, flush and reboot persistence, a clean
host filesystem check, and the missing-disk diagnostic. The separate
module-backed rescue and raw block tests remain available.

The implementation uses a limited arm64 ext4 boot reader and an in-place
file overwrite. Full VFS mounting, general file syscalls, metadata updates,
and journaling still need the shared mount path.

- Add PCI ECAM discovery for the QEMU `virt` host bridge and put its MMIO and interrupt routing behind platform interfaces. Evaluate existing NVMe first against the platform's DMA and interrupt requirements. If NVMe needs broad platform-specific changes, use virtio-blk and reuse the existing virtio infrastructure where applicable.
- Build a separate AArch64 ext4 root image containing the validated static utilities. Connect it to the existing block and VFS layers. Keep the module-based rescue boot available.
- Generalize image packaging where the arm64 path needs it. Select the firmware, kernel, and root disk explicitly and validate the architecture of staged guest binaries before packaging.

**Exit check:** The VM boots from the minimal ext4 root, writes test data, shuts down cleanly, and reads the data back after reboot. A missing root disk gives a diagnostic that identifies the failure.

## Phase 5 — Enable SMP and define the release gate

**Status:** The one- and four-vCPU QEMU boot checks pass. Limine starts
the secondary CPUs on dedicated kernel stacks. GICv3 IPIs wake their
kernel work, all four CPUs allocate and map pages, and the secondary
CPUs verify each update to a shared virtual address after broadcast TLB
invalidation. The boot suite also checks repeated process execution,
signal return, and ext4 persistence.

Kernel threads are assigned to the least-loaded online CPU when
created without an affinity. A rescheduling SGI starts its local
timer. The four-vCPU probe verifies that four automatically placed
workers run on distinct CPUs. The boot profile also runs `/init`
at EL0 on CPU 1 and a forked child on CPU 2 with a separate TTBR0
root. A round-trip pipe test requires both processes to make progress
before the parent calls wait. Idle CPUs can steal eligible queued
kernel threads. Migration of already-running EL0 contexts and a
general multicore process scheduler remain open.

- Use the verified Limine MP handoff to start secondary CPUs. Initialize per-CPU stacks, GIC redistributors, timer state, and scheduler state before CPUs accept work.
- Implement IPIs for rescheduling and cross-CPU TLB invalidation. Audit shared atomics, spinlocks, MMIO, and DMA paths for assumptions about x86 memory ordering.
- Add architecture settings to the boot-probe runner and automate bounded serial checks with isolated disks. Document the build and run commands, prerequisites, supported configuration, and serial logs to collect on failure.

**Exit check:** A clean build and boot suite pass with one and four vCPUs under TCG. The suite exercises concurrent map and unmap, repeated fork and exec, signal delivery, and persistence across reboot. Existing x86_64 boot probes still pass.

## Pull request sequence

PRs within each phase can be reviewed independently where their dependencies allow. The phase exit checks above determine when the next integration milestone can start.

| PR | Depends on | Changes to land | Evidence for review |
| --- | --- | --- | --- |
| P0 Baseline and platform contract | — | Record toolchain, QEMU machine and CPU, firmware and Limine versions, memory layout, DTB source, and required boot responses. Identify the existing root-mount and serial-console entry points. | A reproducible x86_64 smoke run and a documented arm64 fixture. |
| P1 Build and packaging | P0 | Add architecture-scoped build targets, linker script, minimal entry object, EFI image, and QEMU launcher. Keep guest cross-tools separate from tools that run on the host. | Inspect the ELF header, entry point, load segments, and EFI fallback path. Build x86_64 and arm64 from the same checkout to check artifact isolation. |
| P2 Boot handoff and serial | P1 | Add the AArch64 entry shim, PL011 logging, and early platform discovery. Bring required Limine data into kernel-owned state where necessary. Gate legacy initialization at its entry points. | Serial shows kernel entry, memory map and DTB status on the pinned fixture. A missing required boot response produces an actionable message. |
| P3 Memory and exceptions | P2 | Add exception vectors and the 4 KiB translation backend. Define page-table ownership, boot-memory release, attribute encoding, and exception recovery interfaces. | Serial probes exercise RAM and device mappings, execute permissions, unmapped access, and map/protect/unmap transitions. |
| P4 Interrupts and kernel threads | P3 | Add GICv3, timer IRQs, per-CPU state, and thread switching. Connect periodic preemption to the shared scheduler. | Two kernel threads make progress through timer-driven preemption. Masking and restoring interrupts behaves correctly across nested callers. |
| P5 First EL0 process | P4 | Add the AArch64 trap frame, native syscall dispatch, ELF load and initial stack. Boot a cross-built static init that exercises the minimum write and exit paths. | Init prints its marker and exits with the expected status. An unknown syscall returns ENOSYS. A wrong-machine ELF is rejected. |
| P6 Process ABI and shell | P5 | Add fault-safe user copies, fork and clone state, TLS, FP/SIMD saves, signal frames, and serial TTY integration. Bring up static BusyBox from the module-backed root. | Compile the same probes against Linux arm64 userspace headers and run them on AvoryOS. Verify fork/exec/wait, TLS isolation, FP/SIMD preservation, signal return, and access to the PL011-backed TTY. |
| P7 Storage transport | P6 | Add DTB-backed PCI ECAM and the minimum IRQ and DMA integration for the selected device. Connect the storage driver to the shared block layer. | Enumerate the controller, read known sectors, and verify write and flush on a disposable disk before mounting it as root. |
| P8 Persistent root | P7 | Package the arm64 ext4 root, connect explicit root-device selection, and document the separate module-backed rescue path. | Boot with both boot media present, confirm the root device, and recover a file after a clean reboot. |
| P9 SMP | P8 | Start secondary CPUs, initialize their timer and interrupt state, and implement rescheduling IPIs and TLB shootdowns. | Show that all four CPUs execute scheduled work and run mapping and process workloads concurrently. |
| P10 Release checks | P9 | Integrate the arm64 boot probes, publish the supported build and run commands in the repository, and run both architecture suites from a clean checkout. | Save the build logs, bounded serial probe results, and persistence check for one and four arm64 vCPUs alongside the x86_64 regression results. |

## Integration decisions

- **Boot contract before kernel refactoring.** Verify the pinned firmware and Limine pair with a minimal EFI image. If the boot path lacks a usable DTB, package one tied to the same QEMU machine configuration and verify that the Limine handoff exposes it. Verify the protocol revision and MP response with that same image before depending on secondary CPU startup.
- **Separate architecture and platform code.** Put exception frames, system registers, page-table encoding, and context switching under the arm64 architecture code. Put QEMU device discovery and routing in platform code. Keep scheduling policy, VM policy, VFS, and syscall handler bodies shared where their contracts permit. Split out the legacy port I/O callers that the arm64 profile excludes before making them part of a common interface.
- **Treat ABI definitions as inputs.** Document the Linux arm64 UAPI revision used for syscall numbers and structures. Track each required syscall through dispatch, shared handler, argument layout, and a probe. Test the smallest static process before adding libc startup and shell requirements. Include TLS and signal frame checks before claiming shell support.
- **Pick the storage transport before root image integration.** Prototype enumeration, interrupt delivery, and read/write/flush with existing NVMe. If its x86 assumptions require broad driver changes, switch to virtio-blk and document the selected transport. Keep the storage probe independent of ext4 so it can identify failures below the filesystem.
- **Start the test runner at first boot.** Capture serial logs and use timeouts from P2 onward. Add each new probe when its feature lands. Keep firmware variables and disk images private to each run so repeated and concurrent tests exercise independent guests.

## Release evidence

| Area | Required evidence |
| --- | --- |
| Build isolation | Both architectures build from a clean checkout. Each image identifies the expected ELF machine and uses its own staging files. |
| Headless boot | The supported arm64 image reaches a serial shell under TCG with no display and exits or shuts down cleanly. |
| ABI and memory | Positive probes cover ELF, process lifecycle, TLS, FP/SIMD and signals. Negative probes cover the wrong ELF machine, an unknown syscall, and invalid user pointers or mapping permissions. |
| Storage | Tests record the root device and filesystem, verify data after reboot, and exercise an explicit missing-root boot. |
| SMP | A one-vCPU reference run and a four-vCPU run pass. The latter demonstrates execution on secondary CPUs and concurrent mapping changes. |
| Regression | Existing x86_64 boot probes pass after shared startup, VM, scheduler, or syscall changes and at the release gate. |

The critical path is firmware handoff → page tables and exception handling → EL0 and syscall ABI → persistent root → SMP release checks. Root-image tooling can proceed after the boot fixture is pinned. PCI and storage discovery can begin after device MMIO and interrupts work, while the process ABI is being finished.

## Phase 6 — Dynamic userspace and networking

**Status:** `run-dynamic` boots a real position-independent AArch64
ELF with a separate `PT_INTERP` image. The kernel maps both images
and passes the main executable's entry and headers through the auxiliary
vector. The bundled interpreter applies `R_AARCH64_RELATIVE` and jumps
to the program. The test prints its result through a relocated pointer.
[Arm ELF ABI for AArch64](https://github.com/ARM-software/abi-aa/blob/main/aaelf64/aaelf64.rst)

`run-shared` resolves a PLT call into a separate shared object.
`run-libc` verifies static musl startup and TLS. `run-libc-root` builds a
small ext4 root with a supplied AArch64 musl interpreter, loads the
interpreter from disk, and runs a dynamically linked musl program
with TLS and RELRO. The boot profile resolves executables under
`/bin` on that root. The tested interpreter came from Alpine's
AArch64 musl 1.2.5-r13 package. [Alpine musl package](https://pkgs.alpinelinux.org/package/v3.22/main/aarch64/musl)

`run-libc-dso-root` uses musl to resolve a separately built shared
library from ext4 using ordinary file descriptors and private
file-backed mappings. It also checks file reads, metadata and directory
enumeration. A general writable distro root still needs shared VFS
integration, broader filesystem semantics and memory management.

`run-net-user` opens UDP and TCP sockets concurrently, routes the TCP
connection through the default gateway, and retries after the isolated
peer drops the first SYN and first data segment. VirtIO registers with
the shared network device core and uses its receive dispatch. Shared
IPv4/TCP integration and general socket and routing behavior remain open.

## Follow-up phases

1. **Desktop.** Bring up basic virtio-gpu display and input before importing the full desktop package set. Validate software rendering before accelerated graphics.
2. **Physical hardware.** Choose one board or UEFI platform and define its boot, interrupt, timer, storage, and console requirements. Qualify that platform independently of the QEMU release.
