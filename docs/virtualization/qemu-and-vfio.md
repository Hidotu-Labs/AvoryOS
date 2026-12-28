# QEMU, virtualization, and VFIO

AvoryOS is the guest OS in these workflows; this page covers the host-side
QEMU environment, not an AvoryOS hypervisor.

## Standard QEMU run

```sh
make run
```

The default target uses KVM, OVMF, a Q35 machine, an NVMe root disk, 4 GiB
RAM, 8 virtual CPUs, VirtIO graphics, USB input, Intel HDA audio, and QEMU
user-mode networking with an RTL8139 NIC. It needs a usable `/dev/kvm`. To
use software emulation instead:

```sh
make run-tcg
```

`make run` normally builds/uses the repository's local QEMU and virglrenderer
path, with virgl and Venus (guest Vulkan) enabled. The virgl path needs a
working host OpenGL display; try `make run RUN_VIRGL=0` for a 2D VirtIO
display. `RUN_VENUS=0` keeps virgl enabled but disables Venus. `RUN_NIC`
accepts `rtl8139`, `e1000`, `e1000e`, `both`, or `none`; QEMU user-mode
networking is used unless networking is disabled. `RUN_AUDIO` accepts `hda`
or `usb`. The serial log is appended to
`build/logs/desktop-serial.log` by default.

The standard run attaches `disk.img` as a writable guest disk, not a snapshot.
Shut QEMU down before rebuilding or replacing that image. USB fixture targets
snapshot both the main disk and the generated stick; the installer target
snapshots the live disk and writes to a separate blank target.

Other useful targets include:

| Target | Purpose |
| --- | --- |
| `make run-minimal` | Run the independently built minimal image |
| `make run-installer` | Boot the TTY installer with a disposable NVMe target |
| `make run-installed` | Boot the image produced by the installer test |
| `make run-usb-storage` | Attach a generated FAT USB storage device |
| `make run-usb-hub` | Exercise a QEMU USB hub topology |
| `make run-vfio` | Attach a host PCI device through VFIO |
| `make run-amd-gpu` | Use the configured AMD GPU passthrough/PRIME profile |
| `make run-nouveau` | Run the dedicated Nouveau desktop workflow after `make` |

The USB storage image is generated at `build/usb-stick.img` (64 MiB FAT32,
label `AVORYUSB` by default). Override `USB_STORAGE_SIZE_MIB` or
`USB_STORAGE_IMG` to change it. The USB hub target tests a full-speed QEMU
USB 1.1 hub topology. These are emulated-device test setups, not certification
of arbitrary physical USB devices.

Useful override examples:

```sh
make run RUN_NIC=e1000e
make run RUN_NIC=both KERNEL_CMDLINE='net_default=eth1'
make run RUN_AUDIO=usb
make run RUN_VIRGL=0
make run RUN_VIRGL=1 RUN_VENUS=0
```

## VFIO and physical GPUs

`run-vfio` passes a host PCI device selected by `VFIO_BDF` through to the guest.
The host must already have IOMMU enabled, suitable IOMMU-group isolation, and
the device bound to `vfio-pci`; the device must be safe to detach from the
host. This repository does not configure host firmware, kernel parameters,
IOMMU groups, or device ownership.

| Variable | Default | Purpose |
| --- | --- | --- |
| `VFIO_BDF` | `0000:0e:00.0` | Host PCI function to pass through |
| `VFIO_MEM` / `VFIO_SMP` | `4G` / `8` | Guest memory and vCPU count |
| `VFIO_LAUNCHER` | `python3 scripts/vfio_resume_check.py --` | Read-only launch guard, then QEMU |
| `VFIO_ROM` | `build/vfio/vbios.rom` | Optional ROM file; used only when it exists |
| `VFIO_POINTER` | `usb-tablet` | Guest pointer device |

The default launcher is not a VFIO setup tool: it does not bind devices or
configure IOMMU. It only detects passed-through AMD Raphael `1002:164e` devices
and blocks launches after a host resume or a matching previous reset report.
For other GPUs it proceeds without that Raphael-specific check. A ROM file can
be extracted with `scripts/vfio-vbios.sh` (requires root); the script reads a
PCI ROM BAR or the matching firmware VFCT entry.

`run-amd-gpu` is a specialized profile layered on `run-vfio`; it sets
AMDGPU/PRIME options, enables MODE2 reset and PSP-ring recovery by default,
and uses a relative USB mouse for pointer capture. These are diagnostic
recovery paths, not a guarantee of safe GPU reset on every device.

`run-nouveau` is not a generic NVIDIA passthrough recipe. It requires the
specific RTX 4060 Ti GPU and audio functions (`0000:01:00.0` and
`0000:01:00.1`) already bound to `vfio-pci`, the iGPU selected as host boot
VGA, and the pinned 570.144 firmware staged by the default build. It checks
the built ISO and firmware before launching. Both GPU workflows are
hardware-development paths, not equivalent to the standard VirtIO desktop.

Sources: [run targets and variables](../../scripts/make/run.mk),
[VFIO launcher checks](../../scripts/vfio_resume_check.py),
[GPU framebuffer helper](../../scripts/vfio-gpu-fb.py).
