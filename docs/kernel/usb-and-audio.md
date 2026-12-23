# USB and audio

USB host-controller code is in `kernel/src/drivers/usb/`. The tree includes
xHCI, EHCI, UHCI, and OHCI controllers, keyboard and mouse HID paths, USB
audio, and the block-device bridge for USB mass storage. Rust modules under
`kernel/rust/src/usb/` implement descriptor parsing, hub support, and the
Bulk-Only Transport (BOT) mass-storage path.

The Rust hub and storage implementations include host-side protocol tests.
USB keyboard/mouse and audio paths also have kernel smoke/self-test code.
Actual device compatibility depends on controller, descriptors, and transfer
behavior; the source inventory alone does not establish support for all USB
devices or UAS.

Audio sources include native SB16, AC'97, Intel HDA, and USB audio components.
The default QEMU run selects HDA; `make run RUN_AUDIO=usb` attaches QEMU's USB
audio device.

USB audio needs isochronous OUT from the host controller. xHCI provides it,
and EHCI provides it for full-speed devices behind a high-speed hub (such as
the rate-matching hub of older Intel chipsets) with split transactions.
UHCI and OHCI do not, so a device there is detected but gets no sound card.
Only UAC1 playback at 48 kHz, stereo, S16_LE is supported. QEMU's EHCI model
does not process isochronous OUT siTDs, so the EHCI path can only be tested on
real hardware; `/proc/usb` shows its packet and error counters.

UHCI and OHCI support control transfers and interrupt IN endpoints on root
ports, which covers keyboards and mice. They have no hotplug, hub, bulk or
isochronous support. `scripts/tests/usb/run.sh` runs both drivers on the host
against controller models that enforce packet sizes, data toggles and delayed
write-backs, which QEMU is not guaranteed to do.

The HDA driver uses MSI when the controller offers it, sets the codec's output
amplifiers to 0 dB, and resets the output stream before each start.
`/proc/asound/hda` reports the interrupt type, codec route, gain, and counters
for underruns, FIFO errors and position-register anomalies. QEMU rewinds the
DMA engine on every start and always snoops the CPU caches, so it cannot
reproduce several faults seen on physical controllers;
`scripts/tests/hda/run.sh` runs the driver on the host against a model that
does not rewind.

WirePlumber keeps 2048 frames (~43 ms) queued on a physical HDA controller and
8192 (~171 ms) on every other output, including HDA under a hypervisor. The
kernel marks the latter with `(virtual)` in the card's long name; see
`config/wireplumber/20-avoryos-hda.conf`.

Useful QEMU workflows:

```sh
make run-usb-storage
make run-usb-hub
make run RUN_AUDIO=usb
```

`run-usb-storage` creates a 64 MiB FAT32 volume at `build/usb-stick.img` by
default and attaches it to QEMU xHCI. `USB_STORAGE_PORT=1` selects a
SuperSpeed root port; leaving the variable empty lets QEMU place the fixture
on a USB2 port. Both this target and `run-usb-hub` attach the root disk and
stick with snapshots. The hub fixture is QEMU's full-speed USB 1.1 hub, so it
does not validate SuperSpeed hub behavior.

`RUN_AUDIO=hda` is the standard QEMU setting; `RUN_AUDIO=usb` attaches QEMU's
USB audio device. Controller presence and smoke tests do not imply support
for every physical audio codec or USB Audio Class variant. The exFAT test
exercises filesystem operations on a separate NVMe test volume; see
[storage and filesystems](vfs-storage-and-filesystems.md).

Sources: [USB drivers](../../kernel/src/drivers/usb/),
[Rust USB modules](../../kernel/rust/src/usb/),
[audio drivers](../../kernel/src/drivers/audio/),
[USB QEMU targets](../../GNUmakefile),
[boot tests](../../scripts/tests/).
