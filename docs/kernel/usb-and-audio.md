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

Playback keeps up to 64 ms of real samples queued on the controller and never
queues silence behind them, except for 4 ms once the stream has run dry. On
xHCI the interrupt handler refills the queue; the `usb-audio` thread does it on
EHCI, which raises no interrupt per packet. While interrupts refill a stream,
the thread only checks on it every 5 ms; if they stop, it takes over and refills
every millisecond. In `/proc/usb`, `underruns` counts
packets of silence and `ring_empty` counts the times xHCI found nothing queued.
`scripts/tests/usb_audio/run.sh` runs the driver on the host against a model
that counts silence and reordering.

USB cameras that follow the USB Video Class appear as `/dev/videoN` with the
V4L2 capture interface (`usb_video.c`). `uvc.c` parses the descriptors and
rebuilds pictures from packets; it has no kernel dependencies. YUYV, UYVY,
NV12, YU12, YV12, GREY, MJPEG, H.264 and HEVC are passed on as the camera sends
them, without conversion. Buffers are `V4L2_MEMORY_MMAP` only. Brightness,
contrast and the other processing-unit controls work; exposure, focus and zoom
do not. A picture with any lost data is dropped rather than shown damaged.

Isochronous cameras work on xHCI at any speed above low speed, and on EHCI at
high speed. Bulk cameras need a controller with bulk support. UHCI, OHCI and
full-speed cameras behind EHCI are not supported, and neither is the microphone
of a USB camera, because USB audio is playback only. The `USB cameras` section
of `/proc/usb` counts packets, errors and dropped pictures: `no_buffer` means
the application was too slow, `dropped` that data was lost.

`scripts/tests/usb_video/run.sh` tests the parser with damaged descriptors and
runs the driver on the xHCI and EHCI code against controller models that lose
packets and delay interrupts. `scripts/tests/test_usb_camera_boot.py` boots
QEMU with a fake camera attached over usbredir.

Intel 7 to 9 series chipsets wire their USB 3 connectors to either EHCI or
xHCI through a port mux, which powers up on EHCI. The xHCI driver moves the
ports the board allows to itself once its controller runs, does so again after
S3, and gives them back before reboot and power-off. The `intel mux` line in
`/proc/usb` shows the routing; `xhci_intel_switch=0` leaves it alone.

Devices can be plugged in and out of EHCI root ports at any time; the
`ehci-ports` thread handles them. A full- or low-speed device plugged in there
after boot is handed to the companion controller, which has no hotplug.

The hub driver resets one port at a time. Devices behind one transaction
translator share a bus, so two of them at address 0 answer the same request
and neither enumerates. A device that fails enumeration is taken off the bus
and its port is reset again, up to four times (`attach_failures` in
`/proc/usb`); the port then reads `failed` until the device is unplugged.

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
[USB QEMU targets](../../scripts/make/run.mk),
[boot tests](../../scripts/tests/).
