# AvoryOS arm64 P0 baseline

P0 passed on the local QEMU fixture. Limine 11.2.1 accepts base revision 6 on AArch64 and hands an ELF payload enough boot information to start P1. This profile requires an explicit QEMU-generated device tree in the boot image.

## x86_64 regression baseline

- Built the default x86_64 kernel with fresh object, binary, and Cargo target directories in `build/arm64-p0/clean`. The isolated build used the workspace sources and existing imported Linux and firmware inputs. It linked successfully with GCC 16.2.1, GNU ld 2.47, NASM 3.02, and Rust 1.94.1 for `x86_64-unknown-none`.
- Ran the existing tmpfs runtime-owner probe on QEMU 11.1.3 with TCG, q35, four vCPUs, and a private root disk. The probe passed both with the existing kernel and with the clean kernel substituted into the existing ISO's boot files. Both guests powered off cleanly.
- Evidence is in `build/arm64-p0/x86-clean-build.log` and `build/arm64-p0/x86-clean-tmpfs/serial.log`. The serial success marker is `TMPFS_RUNTIME_OWNER: PASS`.

## AArch64 boot contract

The fixture uses QEMU 11.1.3, the versioned `virt-11.1` machine, Cortex-A57, TCG, GICv3, `virtualization=off`, 1 GiB RAM, and one or four vCPUs. It boots headless from an EFI FAT volume attached through virtio-blk PCI. The probe compiles with Clang and LLD 23.1.5. Run it with the checked-in protocol header and the local Limine and EDK II files.

```sh
bash scripts/tests/arm64-handoff/run.sh
```

The runner creates isolated firmware-variable copies, images, and logs under `build/arm64-p0`. Its small ELF payload uses QEMU semihosting for diagnostic output and exit. P1 is responsible for a real PL011 console.

| Handoff check | Observed result |
| --- | --- |
| Loader and entry state | Limine 11.2.1 accepted base revision 6. The payload entered at EL1 with both CPU counts. |
| Memory | Limine provided a populated memory map, a higher-half direct map at `0xffff000000000000`, an executable virtual base at `0xffffffff80000000`, and paging mode 0, the four-level AArch64 mode. The protocol specifies 4 KiB granules. Use returned addresses instead of embedding the observed direct-map offset. |
| Device tree | The baseline firmware path yielded no DTB. Generating a DTB with QEMU for each CPU count and specifying Limine's `dtb_path` produced a response with the expected FDT magic. Generate it from the final machine and device profile whenever that profile changes. |
| Multiprocessor handoff | Limine reported one and four CPUs respectively. The four-vCPU run set each secondary CPU's `goto_address` and received all three acknowledgments. |

The tested local inputs can be identified by SHA-256.

| Input | SHA-256 |
| --- | --- |
| `limine/BOOTAA64.EFI` | `d06b255a8affd87f16bc7bdfce30a0a0ba3b883b8b0dae8146c81d6a56ed649d` |
| `edk2-ovmf/ovmf-code-aarch64.fd` | `47eb4deca6a6b829237b8e14e9e0637a2b2daf600d18464ac480994f8de471b7` |
| `edk2-ovmf/ovmf-vars-aarch64.fd` | `b3b855c5a80310168051164986855692d1bdb06e67619856177965cd87c6774f` |
| `kernel/limine-protocol/include/limine.h` | `bd2fa78d45353725952d7f9bd1fec17e3e19e4721af95f961d4d6b9285a1ffeb` |

## Porting inventory and P1 decisions

| Area | Existing entry points and work |
| --- | --- |
| Build and entry | [kernel/GNUmakefile](../kernel/GNUmakefile) discovers most C sources regardless of architecture and selects the Rust archive only for x86_64. P1 should use an explicit minimal source set with a C entry and the compiler helpers it actually references. The P0 payload links with no Rust archive. |
| Console and discovery | [kernel.c](../kernel/src/kernel.c) calls the current serial and framebuffer setup ahead of the general device-tree parser. [serial.c](../kernel/src/drivers/serial.c) implements the existing legacy serial path. P1 needs a headless path and an early PL011 mapping with device attributes. Limine revision 6 does not guarantee MMIO coverage through the direct map. |
| VM, IRQs, and scheduling | The shared [HAL](../kernel/src/hal/hal.h) exposes legacy port I/O alongside CPU helpers. Kernel startup calls x86 GDT, IDT, APIC, timer, PCID, and SMP code directly. Keep allocator and scheduling policy shared as page tables, vectors, timer and interrupt dispatch, and CPU context handling gain arm64 backends. |
| Native ELF and ABI | [process.c](../kernel/src/sched/process.c) can use C checks or `rust_elf_parse_header` and `rust_elf_validate_pt_load` from the [Rust ELF loader](../kernel/rust/src/sched/elf.rs). Both loader paths need architecture-aware native machine checks if enabled on arm64. The existing [syscall tables](../kernel/src/syscalls/syscall.c) need arm64 numbering and an architecture-specific register adapter before reuse. |
| Filesystem and storage | [kernel startup](../kernel/src/kernel.c) calls `ramdisk_init` before reclaiming bootloader memory. Root selection prefers a mountable `ram0` partition or whole filesystem before evaluating `root=`. Use that path for the static userspace milestone. Exercise the persistent disk separately without a mountable rescue module, or make root precedence explicit when both are present. |

P1 can use the tested bootloader without an upgrade. It should package the matched DTB, use a separate AArch64 linker script and output tree, and demonstrate PL011 output with display disabled before integrating the main kernel initialization path.
