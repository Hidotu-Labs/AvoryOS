# Display, desktop, and GPU support

The kernel has a framebuffer console, a native DRM implementation, and a
VirtIO-GPU path. Kernel sysfs (`boot_vga` and PCI/DRM `DRIVER=` uevents) and
Xorg `OutputClass` (`AutoAddGPU`/`AutoBindGPU`) select the display and render
device at startup. The desktop image can use
Xorg or Wayland components; exact sessions and acceleration depend on the
image and device.

## QEMU graphics

The normal `make run` profile uses `virtio-vga-gl` with virgl and Venus
(Vulkan over VirtIO-GPU) enabled by default. The QEMU launcher uses a local
virglrenderer/QEMU build path. Set `RUN_VIRGL=0` to use plain 2D VirtIO
graphics, or `RUN_VENUS=0` to retain virgl while disabling the guest Vulkan
path. These are host/guest graphics settings; they do not enable physical
GPU passthrough. For launch variables and host requirements see
[QEMU and VFIO](../virtualization/qemu-and-vfio.md).

## LinuxKPI graphics drivers

Selected Linux DRM sources are imported and built with the AvoryOS LinuxKPI
compatibility layer. The source and make configuration include AMDGPU and
Nouveau paths, plus a native VirtIO-GPU driver. The `run-vfio`,
`run-amd-gpu`, and `run-nouveau` targets are specialized development workflows.
Their existence is not a blanket claim that all AMD or NVIDIA cards, outputs,
renderers, or reset paths work.

For a reproducible status report, record the GPU identity, firmware, kernel
command line, image/build revision, QEMU or physical topology, and the exact
test. Avoid copying claims from old investigation notes.

Sources: [DRM and VirtIO-GPU code](../../kernel/src/drivers/gpu/),
[LinuxKPI GPU imports](../../kernel/linuxkpi/),
[kernel sysfs GPU attributes](../../kernel/src/fs/pseudo/sysfs_pci.c),
[display configuration](../../config/xorg/),
[QEMU profiles](../../scripts/make/run.mk).
