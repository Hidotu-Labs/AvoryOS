# Lenovo G500 i915 testing

The G500 boot log identifies the Intel HD Graphics 4000 as `8086:0166` at
`0000:00:02.0`, and the Radeon as `1002:6663` at `0000:01:00.0`.
The Intel device is on the AvoryOS i915 allowlist; probing it additionally
requires sized BAR0/BAR2 resources and a firmware-reserved stolen range,
both checked by the kernel selector before the upstream probe runs.

From a working Linux boot, including a live USB, run these read-only commands.

```sh
lspci -Dnnk | grep -A3 -Ei 'VGA compatible|3D controller|Display controller'
```

Save the Intel line with its PCI address and `[8086:xxxx]` ID, the active
kernel driver, and any second graphics device. Also record whether the
internal panel and an external monitor work under Linux. Those two outputs
exercise different display paths.

The pinned Linux tree selects a different firmware-reserved memory size
decoder for Sandy Bridge and Ivy Bridge than for Kaby Lake. AvoryOS now selects the Ivy Bridge decoder for the mobile GT2 entry.
Plan on Mesa Crocus for the G500 OpenGL acceleration milestone.
The Kaby Lake target uses Iris. [Mesa Crocus release notes](https://docs.mesa3d.org/relnotes/21.2.0.html), [Mesa driver tree](https://docs.mesa3d.org/sourcetree)

## First AvoryOS checks

Build and boot the minimal ISO (`make minimal-iso`, or `make run-minimal`
to build and launch it). It defaults to **AvoryOS Live (Intel i915,
SDDM + Cinnamon)**. This entry leaves AMDGPU/Nouveau enabled for PRIME render offload (`DRI_PRIME=1`) and
selects Intel PCI address `0000:00:02.0` for the real i915 probe; stock
SDDM/Xorg auto-selection then uses the Intel DRM device. On a successful
probe the boot log shows `[I915] probe end ... result=0`, the firmware
framebuffer card is reported suppressed, and the Intel device registers
as `/dev/dri/card0`. The kernel also logs the VBT source
(`[I915] VBT from OpRegion ...`); without a VBT the LVDS panel has no
fixed mode or backlight parameters and cannot be driven. If a probe
attempt hangs or blacks out the panel, edit an entry's command line in
the Limine menu and append `kpi_i915=0` to boot on the firmware
framebuffer. The installer adds the same i915 arguments to the installed
system's default entry when it finds an Intel display controller.

1. Verify that the internal panel shows the SDDM greeter, then sign in to
   Cinnamon. If the panel stays dark or frozen, photograph the last log
   lines (the `[I915] BARn`, stolen-memory, and `probe end` lines in
   particular) before rebooting into the i915-disabled rescue entry.
2. Confirm registration and connector detection before starting Xorg when
   using the rescue shell. Select the primary DRM node associated with
   the Intel PCI device.
3. From a text console with the display server stopped, run
   `/bin/test_kpi_drm --i915-test-only /dev/dri/cardN`. This validates the
   proposed modeset without applying it. Follow with
   `/bin/test_kpi_drm --i915 /dev/dri/cardN` to apply the modeset and
   observe the flip and vblank events. The second command ends by
   disabling the test scanout.
4. Run `/bin/test_kpi_drm --i915-render /dev/dri/renderDN` on the render
   node for the same PCI device. This checks the chipset query, reported
   execbuffer2 support, and GPU buffer allocation and release. Once those
   pass, test the software-rendered desktop and then exercise Mesa Crocus
   with a known OpenGL workload. Record the renderer and rendered output.
5. Check video decoding after rendering works. Run
   `LIBVA_DRIVER_NAME=i965 vainfo --display drm --device /dev/dri/renderDN`
   on the Intel render node. The HD 4000 should list MPEG-2, VC-1 and H.264
   decode profiles. Then decode an H.264 file through VA-API and check the
   kernel log for engine resets. Video acceleration has not been confirmed
   on hardware yet.

## Panel brightness

i915 and amdgpu register their panel backlight in `/sys/class/backlight`
(`kernel/linuxkpi/src/backlight.c`). On an Intel laptop the boot log shows
`backlight: intel_backlight, brightness N of M`. As root, write a value from
0 to `max_brightness`:

```sh
cat /sys/class/backlight/intel_backlight/max_brightness
echo 500 > /sys/class/backlight/intel_backlight/brightness
```

Brightness keys that the firmware reports through ACPI become ordinary key
presses on `/dev/input/event0` (`kernel/src/acpi/video.c`), and the desktop
then changes the brightness. The log shows `[ACPI] video: N adapter(s)` at
boot and `first brightness key event` on the first press. `acpi_video=0`
turns the key handling off and leaves the keys to the firmware.

Other laptop keys are handled in `kernel/src/acpi/hotkeys.c`: the ACPI power
and sleep buttons, and the Lenovo Fn keys of the `VPC2004` device (display
switch, camera, touchpad, Wi-Fi, microphone mute, Novo and special buttons).
The boot log shows `[ACPI] hotkeys: Lenovo VPC2004` if the device exists, and
`first VPC2004 event N` the first time each kind of event arrives. The kernel
reports keys only: it does not switch the touchpad or radios itself.
`acpi_hotkeys=0` turns this off. Volume and media keys are ordinary PS/2
scancodes, mapped in `kernel/src/drivers/input/evdev.c`.
`scripts/tests/hotkeys/run.sh` tests the driver on the host, and
`python3 scripts/tests/test_acpi_hotkeys_boot.py` tests all of these keys in
QEMU with fake devices.

`python3 scripts/tests/test_backlight_boot.py` tests the panel and
brightness keys in QEMU with a fake
panel and a fake adapter. It cannot test a real panel.

## Wayland sessions

AvoryOS has one virtual terminal, so SDDM's Xorg never sees the VT switch that
makes it release the display on Linux. `kernel/linuxkpi/src/drm_master.c`
releases it when logind requests DRM master for the new session, and shows a
black screen until the new compositor draws. A Wayland login
then logs `[DRM] i915: display handed over to a new session`. If that line is
present and the desktop still does not open, read
`~/.local/share/sddm/wayland-session.log` and the user journal for KWin's error.
`scripts/tests/test_drm_master_boot.py` checks the handover with VKMS.

logind opens the card inside its own mount namespace and passes the descriptor
to KWin. `scripts/tests/test_drm_namespace_event_boot.py` checks that page-flip
events can be read from such a descriptor; without them KWin shows only a frozen
cursor.

See [LinuxKPI driver development](linuxkpi-driver-development.md) for how the
driver is imported and selected.
