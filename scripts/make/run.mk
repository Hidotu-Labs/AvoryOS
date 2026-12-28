# QEMU launchers: run, run-installer, run-installed, run-usb-*, run-vfio and
# run-amd-gpu. Included by the top GNUmakefile; paths are relative to it.

# `make run` boots the NVMe desktop with KVM; `make run-tcg` is the same
# configuration without KVM.  The arch-specific run-x86_64 target remains the
# TCG implementation behind run-tcg.
RUN_SMP ?= 8
# Keep the desktop root disk on one queue by default. Multi-queue and
# io_uring remain available for storage testing via RUN_NVME_QUEUES and
# RUN_DISK_IO, while the normal boot uses QEMU's thread backend.
RUN_NVME_QUEUES ?= 1
RUN_DISK_IO ?=
# NIC selection for launchers that explicitly attach networking:
#   make run RUN_NIC=e1000    # 82540EM networking
#   make run RUN_NIC=e1000e   # 82574L networking (MSI preferred)
#   make run RUN_NIC=both     # both drivers; RTL8139 is default
#   make run RUN_NIC=both KERNEL_CMDLINE='net_default=eth1' # select an Intel NIC
#   make run RUN_NIC=e1000e KERNEL_CMDLINE='e1000e_irq=intx' # force legacy IRQ
#   make run RUN_NIC=none     # no emulated NIC
RUN_NIC ?= rtl8139
ifneq ($(words $(RUN_NIC)),1)
$(error RUN_NIC must be rtl8139, e1000, e1000e, both, or none)
endif
ifeq ($(filter $(RUN_NIC),rtl8139 e1000 e1000e both none),)
$(error RUN_NIC must be rtl8139, e1000, e1000e, both, or none)
endif
RUN_NIC_ADDR ?=
NET_COMMA := ,
RUN_NET_FLAGS = -nic none -device $(if $(filter both,$(RUN_NIC)),rtl8139,$(RUN_NIC)),netdev=net0$(if $(RUN_NIC_ADDR),$(NET_COMMA)addr=$(RUN_NIC_ADDR)) -netdev user,id=net0
ifeq ($(RUN_NIC),both)
RUN_NET_FLAGS += -device e1000,netdev=net1 -netdev user,id=net1
endif
ifeq ($(RUN_NIC),none)
RUN_NET_FLAGS = -nic none
endif
# Match run-nouveau's xHCI keyboard/relative-mouse setup. Xorg draws its
# software cursor and the frontend keeps the host cursor hidden. An absolute tablet
# remains available through RUN_POINTER=usb-tablet.
RUN_POINTER ?= usb-mouse
# Virgl requires QEMU's OpenGL device and an OpenGL display backend.
# RUN_VIRGL=0 keeps a 2D VM available on hosts without virglrenderer/EGL.
RUN_VIRGL ?= 1
# Guard invalid vertex-buffer draws before NVIDIA's host OpenGL driver sees
# them. Built locally; system QEMU and graphics packages are not replaced.
RUN_VIRGL_HOST_FIX ?= 1
VIRGL_HOST_LIB := build/virgl-host/lib/libvirglrenderer.so.1
RUN_VIRGL_FIXED = $(if $(filter 1,$(RUN_VIRGL)),$(filter 1,$(RUN_VIRGL_HOST_FIX)))
# Venus exposes every host Vulkan device to the guest, and apps that take the
# first one can land on a second GPU (here the AMD iGPU, whose VRAM blobs the
# host cannot map and whose frames cross GPUs to reach the NVIDIA host GL).
# Limit the render server to one driver; RUN_VENUS_ICD= exposes all of them.
RUN_VENUS_ICD ?= $(wildcard /usr/share/vulkan/icd.d/nvidia_icd.json)
RUN_VENUS_ENV = $(if $(and $(RUN_VENUS_ENABLED),$(RUN_VENUS_ICD)),VK_DRIVER_FILES="$(RUN_VENUS_ICD)")
RUN_VIRGL_ENV = $(if $(or $(RUN_VIRGL_FIXED),$(RUN_VENUS_ENV)),env $(if $(RUN_VIRGL_FIXED),LD_LIBRARY_PATH="$(abspath build/virgl-host/lib):$${LD_LIBRARY_PATH:-}") $(RUN_VENUS_ENV))
WSL_GUI_ENV := $(shell if grep -qi microsoft /proc/sys/kernel/osrelease && \
	test -d /mnt/wslg/runtime-dir && test -S /mnt/wslg/PulseServer; then \
	printf '%s' 'XDG_RUNTIME_DIR=/mnt/wslg/runtime-dir PULSE_SERVER=unix:/mnt/wslg/PulseServer'; \
	fi)
RUN_HOST_ENV = $(if $(WSL_GUI_ENV),env $(WSL_GUI_ENV))
$(VIRGL_HOST_LIB): scripts/virgl/nvidia-dmabuf-pitch.patch scripts/virgl/compat-context.patch scripts/virgl/draw-state-overhead.patch scripts/virgl/host-dispatch-profile.patch scripts/virgl/vertex-shader-selection.patch scripts/build-virgl-host.py scripts/virgl/missing-vertex-buffer.patch scripts/virgl/missing-vertex-buffer-v1.patch scripts/virgl/fog-semantic.patch scripts/virgl/nvidia-vertex-binding.patch scripts/virgl/nvidia-vertex-binding-v1.patch
	python3 scripts/build-virgl-host.py
.PHONY: virgl-host
virgl-host: $(VIRGL_HOST_LIB)
# Query result polling needs main-thread event notification even with async
# fences. Keep an explicit opt-out for the installed host QEMU.
RUN_VIRGL_EVENT_POLL ?= 1
QEMU_HOST_BIN := build/qemu-host/bin/qemu-system-x86_64
RUN_QEMU_LOCAL = $(if $(filter x86_64,$(ARCH)),$(if $(RUN_VIRGL_FIXED),$(filter 1,$(RUN_VIRGL_EVENT_POLL))))
RUN_QEMU = $(if $(RUN_QEMU_LOCAL),$(abspath $(QEMU_HOST_BIN)),qemu-system-$(ARCH))
$(QEMU_HOST_BIN): scripts/build-qemu-host.py scripts/qemu/virgl-query-event-poll.patch
	python3 scripts/build-qemu-host.py
.PHONY: qemu-host
qemu-host: $(QEMU_HOST_BIN)
RUN_GPU = $(if $(filter 1,$(RUN_VIRGL)),virtio-vga-gl,virtio-vga)
RUN_GL = $(if $(filter 1,$(RUN_VIRGL)),on,off)
# Venus (Vulkan over virtio-gpu) requires virtio-vga-gl with blob/hostmem/venus
# and a shared memfd memory backend for guest-backed blobs. On by default with
# virgl; RUN_VENUS=0 gives the plain virgl device (no guest Vulkan).
RUN_VENUS ?= 1
RUN_VENUS_ENABLED = $(if $(filter 1,$(RUN_VIRGL)),$(filter 1,$(RUN_VENUS)))
RUN_VENUS_MEM_SIZE = $(lastword $(QEMU_MEM))
RUN_VENUS_MEM_FLAGS = $(if $(RUN_VENUS_ENABLED),-object memory-backend-memfd$(NET_COMMA)id=mem$(NET_COMMA)size=$(RUN_VENUS_MEM_SIZE)$(NET_COMMA)share=on -machine memory-backend=mem,)
RUN_GPU_OPTS = xres=1280,yres=800$(if $(RUN_VENUS_ENABLED),$(NET_COMMA)blob=true$(NET_COMMA)hostmem=4G$(NET_COMMA)venus=true)
# GTK's Wayland GL widget can lose relative input after its pointer grab.
# SDL preserves host relative reports with the same virgl device and USB mouse.
RUN_DISPLAY ?= $(if $(filter 1,$(RUN_VIRGL)),sdl,gtk)
# Preserve complete kernel hang reports independently of terminal scrollback.
# The stdio backend keeps the interactive serial commands (dump/diag).
RUN_SERIAL_LOG ?= build/logs/desktop-serial.log
# Select guest audio device for `make run`: hda (Intel HDA) or usb (UAC1 USB audio).
RUN_AUDIO ?= hda
ifeq ($(filter $(RUN_AUDIO),hda usb),)
$(error RUN_AUDIO must be hda or usb)
endif
RUN_AUDIO_DEV_FLAGS = $(if $(filter usb,$(RUN_AUDIO)),,-device intel-hda -device hda-duplex,audiodev=snd0)
RUN_USB_AUDIO_DEV_FLAGS = $(if $(filter usb,$(RUN_AUDIO)),-device usb-audio$(NET_COMMA)bus=xhci.0$(NET_COMMA)port=1$(NET_COMMA)multi=off$(NET_COMMA)msos-desc=off$(NET_COMMA)audiodev=snd0,)
.PHONY: run run-tcg run-usb run-s4 run-installer run-installed
S4_SWAP_IMG ?= build/s4-swap.img
S4_SWAP_SIZE ?= 6G
$(S4_SWAP_IMG):
	@mkdir -p "$(dir $@)"
	truncate -s $(S4_SWAP_SIZE) "$@"
	printf 'label: gpt\ntype=0657FD6D-A4AB-43C4-84E5-0933C84B4F4F, name="s4swap"\n' | sfdisk "$@" >/dev/null
run-usb: RUN_AUDIO := usb
run-usb: run
run-s4: KERNEL_CMDLINE = resume=PARTLABEL=s4swap
run-s4: RUN_EXTRA_QEMU_FLAGS = -drive file=$(S4_SWAP_IMG),format=raw,if=none,id=s4swap -device nvme,serial=avoryos-s4,drive=s4swap,max_ioqpairs=$(RUN_NVME_QUEUES),ioeventfd=on
run-s4: $(S4_SWAP_IMG) run
# Installer test: boots the ISO's TTY installer with disk.img as the live root
# (snapshot=on, so installs never write it) and a blank sparse NVMe target.
# Delete the target image to start over; boot the result with run-installed.
INSTALL_TARGET_IMG ?= build/install-target.img
INSTALL_TARGET_SIZE ?= 6G
$(INSTALL_TARGET_IMG):
	@mkdir -p "$(dir $@)"
	truncate -s $(INSTALL_TARGET_SIZE) "$@"
run-installer: KERNEL_CMDLINE = init=/sbin/init avory_installer quiet
run-installer: RUN_ROOT_DRIVE_OPTS = ,snapshot=on,file.locking=off
run-installer: RUN_EXTRA_QEMU_FLAGS = -drive file=$(INSTALL_TARGET_IMG),format=raw,if=none,id=target0 -device nvme,serial=avoryos-target,drive=target0,max_ioqpairs=$(RUN_NVME_QUEUES),ioeventfd=on
run-installer: $(INSTALL_TARGET_IMG) run
RUN_ACCEL_FLAGS ?= -cpu host -enable-kvm
run: DISPLAY_OPT = -display $(RUN_DISPLAY),gl=$(RUN_GL),show-cursor=$(GTK_SHOW_CURSOR)$(if $(filter gtk,$(RUN_DISPLAY)),$(NET_COMMA)zoom-to-fit=off$(NET_COMMA)grab-on-hover=on)
run: QEMUFLAGS = $(QEMU_MEM) $(RUN_VENUS_MEM_FLAGS) -vga none -device $(RUN_GPU),$(RUN_GPU_OPTS) $(RUN_EXTRA_QEMU_FLAGS)
run: edk2-ovmf $(IMAGE_NAME).iso $(RUN_DISK_DEP) $(if $(RUN_VIRGL_FIXED),$(VIRGL_HOST_LIB)) $(if $(RUN_QEMU_LOCAL),$(QEMU_HOST_BIN))
	@mkdir -p "$(dir $(RUN_SERIAL_LOG))"
	$(RUN_HOST_ENV) $(RUN_VIRGL_ENV) $(RUN_QEMU) \
		-M q35,pcspk-audiodev=snd0 \
		-drive if=pflash,unit=0,format=raw,file=edk2-ovmf/ovmf-code-$(ARCH).fd,readonly=on \
		-cdrom $(IMAGE_NAME).iso \
		-drive file=disk.img,format=raw,if=none,id=nvme0$(RUN_DISK_IO)$(RUN_ROOT_DRIVE_OPTS) \
		-device nvme,serial=avoryos0,drive=nvme0,max_ioqpairs=$(RUN_NVME_QUEUES),ioeventfd=on \
		$(RUN_ACCEL_FLAGS) \
		-smp $(RUN_SMP) \
		-chardev stdio,id=desktop-serial,logfile=$(RUN_SERIAL_LOG),logappend=on \
		-serial chardev:desktop-serial \
		-audiodev pa,id=snd0,timer-period=2000,out.frequency=48000,out.channels=2,out.format=s16,out.buffer-length=$(AUDIO_BUFLEN),out.latency=$(AUDIO_LATENCY) \
		$(RUN_NET_FLAGS) \
		$(RUN_AUDIO_DEV_FLAGS) \
		-device qemu-xhci,id=xhci \
		$(RUN_USB_AUDIO_DEV_FLAGS) \
		-device usb-kbd,bus=xhci.0 \
		-device $(RUN_POINTER),bus=xhci.0 \
		$(DISPLAY_OPT) \
		$(QEMUFLAGS)
run-tcg: RUN_ACCEL_FLAGS := -accel tcg,thread=multi -cpu max,+fred,+lkgs
run-tcg: run

# Boot the disk run-installer produced on its own (no ISO, no disk.img), through
# the Limine EFI loader the installer put on its ESP. Without saved firmware
# variables OVMF would try the NIC's PXE ROM first, so the disk gets bootindex=0.
# OVMF's NVMe driver needs two I/O queue pairs; with RUN_NVME_QUEUES=1 it
# cannot bring the controller up and never sees the disk.
INSTALLED_NVME_QUEUES ?= 2
run-installed: DISPLAY_OPT = -display $(RUN_DISPLAY),gl=$(RUN_GL),show-cursor=$(GTK_SHOW_CURSOR)$(if $(filter gtk,$(RUN_DISPLAY)),$(NET_COMMA)zoom-to-fit=off$(NET_COMMA)grab-on-hover=on)
run-installed: edk2-ovmf $(if $(RUN_VIRGL_FIXED),$(VIRGL_HOST_LIB)) $(if $(RUN_QEMU_LOCAL),$(QEMU_HOST_BIN))
	@test -s "$(INSTALL_TARGET_IMG)" || { echo "$(INSTALL_TARGET_IMG) missing; run make run-installer first" >&2; exit 1; }
	@mkdir -p "$(dir $(RUN_SERIAL_LOG))"
	$(RUN_HOST_ENV) $(RUN_VIRGL_ENV) $(RUN_QEMU) \
		-M q35,pcspk-audiodev=snd0 \
		-drive if=pflash,unit=0,format=raw,file=edk2-ovmf/ovmf-code-$(ARCH).fd,readonly=on \
		-drive file=$(INSTALL_TARGET_IMG),format=raw,if=none,id=target0 \
		-device nvme,serial=avoryos-target,drive=target0,max_ioqpairs=$(INSTALLED_NVME_QUEUES),bootindex=0,ioeventfd=on \
		$(RUN_ACCEL_FLAGS) \
		-smp $(RUN_SMP) \
		-chardev stdio,id=desktop-serial,logfile=$(RUN_SERIAL_LOG),logappend=on \
		-serial chardev:desktop-serial \
		-audiodev pa,id=snd0,timer-period=2000,out.frequency=48000,out.channels=2,out.format=s16,out.buffer-length=$(AUDIO_BUFLEN),out.latency=$(AUDIO_LATENCY) \
		$(RUN_NET_FLAGS) \
		$(RUN_AUDIO_DEV_FLAGS) \
		-device qemu-xhci,id=xhci \
		$(RUN_USB_AUDIO_DEV_FLAGS) \
		-device usb-kbd,bus=xhci.0 \
		-device $(RUN_POINTER),bus=xhci.0 \
		$(DISPLAY_OPT) \
		$(QEMU_MEM) $(RUN_VENUS_MEM_FLAGS) -vga none -device $(RUN_GPU),$(RUN_GPU_OPTS)

# USB mass-storage and hub fixtures (QEMU xHCI). Every disk is attached with
# snapshot=on,file.locking=off, so disk.img and a running `make run` VM are never
# written. USB_STORAGE_PORT picks the xHCI root port for the stick: 1 is a
# SuperSpeed (USB3) port; set it empty to auto-assign, which lands on a USB2 port.
USB_STORAGE_DISK ?= disk.img
USB_STORAGE_DISK_DEP := $(if $(wildcard $(USB_STORAGE_DISK)),,$(USB_STORAGE_DISK))
USB_STORAGE_IMG ?= build/usb-stick.img
USB_STORAGE_SIZE_MIB ?= 64
USB_STORAGE_PORT ?= 1
USB_STORAGE_SMP ?= 8
USB_TEST_DISPLAY ?= -display gtk,zoom-to-fit=off,grab-on-hover=on

$(USB_STORAGE_IMG):
	@set -e; \
	mkdir -p $(dir $@); \
	command -v mkfs.fat >/dev/null || { echo "mkfs.fat (dosfstools) is required" >&2; exit 1; }; \
	rm -f $@.tmp; \
	truncate -s $(USB_STORAGE_SIZE_MIB)M $@.tmp; \
	mkfs.fat -F 32 -n AVORYUSB $@.tmp >/dev/null; \
	mv $@.tmp $@

.PHONY: run-usb-storage
run-usb-storage: edk2-ovmf $(IMAGE_NAME).iso $(USB_STORAGE_DISK_DEP) $(USB_STORAGE_IMG)
	@set -e; \
	$(RUN_HOST_ENV) qemu-system-$(ARCH) \
		-M q35 $(RUN_ACCEL_FLAGS) \
		-drive if=pflash,unit=0,format=raw,file=edk2-ovmf/ovmf-code-$(ARCH).fd,readonly=on \
		-cdrom $(IMAGE_NAME).iso \
		-drive file=$(USB_STORAGE_DISK),format=raw,if=none,id=nvme0,snapshot=on,file.locking=off \
		-device nvme,serial=avoryos0,drive=nvme0,ioeventfd=on \
		-smp $(USB_STORAGE_SMP) $(QEMU_MEM) -vga none -device virtio-vga,addr=06.0 \
		$(USB_TEST_DISPLAY) -serial stdio -monitor none -no-reboot $(USB_TEST_EXTRA) \
		$(RUN_NET_FLAGS) \
		-device qemu-xhci,id=xhci \
		-drive if=none,id=stick,file=$(USB_STORAGE_IMG),format=raw,snapshot=on,file.locking=off \
		-device usb-storage,bus=xhci.0$(if $(USB_STORAGE_PORT),$(NET_COMMA)port=$(USB_STORAGE_PORT)),drive=stick \
		-device usb-kbd,bus=xhci.0 \
		-device usb-tablet,bus=xhci.0

# Hub topology: kbd, mouse and stick on hub port 1 (1.1-1.3), and a second hub on
# 1.4 with a keyboard on 1.4.1. QEMU's usb-hub is full-speed USB 1.1 only.
.PHONY: run-usb-hub
run-usb-hub: edk2-ovmf $(IMAGE_NAME).iso $(USB_STORAGE_DISK_DEP) $(USB_STORAGE_IMG)
	@set -e; \
	$(RUN_HOST_ENV) qemu-system-$(ARCH) \
		-M q35 $(RUN_ACCEL_FLAGS) \
		-drive if=pflash,unit=0,format=raw,file=edk2-ovmf/ovmf-code-$(ARCH).fd,readonly=on \
		-cdrom $(IMAGE_NAME).iso \
		-drive file=$(USB_STORAGE_DISK),format=raw,if=none,id=nvme0,snapshot=on,file.locking=off \
		-device nvme,serial=avoryos0,drive=nvme0,ioeventfd=on \
		-smp $(USB_STORAGE_SMP) $(QEMU_MEM) -vga none -device virtio-vga,addr=06.0 \
		$(USB_TEST_DISPLAY) -serial stdio -monitor none -no-reboot $(USB_TEST_EXTRA) \
		$(RUN_NET_FLAGS) \
		-device qemu-xhci,id=xhci \
		-drive if=none,id=stick,file=$(USB_STORAGE_IMG),format=raw,snapshot=on,file.locking=off \
		-device usb-hub,bus=xhci.0,port=1 \
		-device usb-kbd,bus=xhci.0,port=1.1 \
		-device usb-mouse,bus=xhci.0,port=1.2 \
		-device usb-storage,bus=xhci.0,port=1.3,drive=stick \
		-device usb-hub,bus=xhci.0,port=1.4 \
		-device usb-kbd,bus=xhci.0,port=1.4.1

# Shared QEMU settings for interactive and VFIO launchers.
SERIAL ?= stdio
# GTK cursor visibility can be overridden per boot. The guest draws its own
# framebuffer cursor when using a relative pointer.
GTK_SHOW_CURSOR ?= off
DISPLAY_OPT ?= -display gtk,zoom-to-fit=off,grab-on-hover=on,show-cursor=$(GTK_SHOW_CURSOR)
QEMU_MEM ?= -m 4G

VFIO_BDF ?= 0000:0e:00.0
VFIO_LAUNCHER ?= python3 scripts/vfio_resume_check.py --
VFIO_MEM ?= 4G
VFIO_SMP ?= 8
VFIO_ROM ?= build/vfio/vbios.rom
# Additional properties for the primary function.
VFIO_DEVICE_EXTRA ?=
VFIO_GUEST_ADDRESS ?= addr=03.0
VFIO_PREDEVICES ?=
# Extra QEMU -device arguments for a run-vfio boot, e.g.
#   make run-vfio VFIO_EXTRA='-device edu'
VFIO_EXTRA ?=
# Absolute pointing for ordinary VFIO desktops; PRIME games need relative motion.
VFIO_POINTER ?= usb-tablet
# Extra raw QEMU arguments for a run-vfio boot, e.g. to capture the exceptions
# around a silent triple-fault reset (the VM stops at the fault instead of
# rebooting):
#   make run-amd-gpu QEMU_EXTRA='-no-reboot -d int,cpu_reset,guest_errors -D build/logs/prime-qemu.log'
QEMU_EXTRA ?=
VFIO_COMMA := ,
VFIO_ROM_OPT = $(if $(wildcard $(VFIO_ROM)),$(VFIO_COMMA)romfile=$(VFIO_ROM),)
RUN_ISO ?= $(IMAGE_NAME).iso
RUN_ISO_DEP ?= $(RUN_ISO)

.PHONY: run-vfio
run-vfio: QEMUFLAGS = -vga none -device virtio-vga,addr=06.0,xres=1280,yres=800$(VFIO_VIRTIO_GPU_EXTRA)
run-vfio: edk2-ovmf $(RUN_ISO_DEP) $(RUN_DISK_DEP)
	$(RUN_HOST_ENV) $(VFIO_LAUNCHER) qemu-system-$(ARCH) \
		-M q35 \
		-m $(VFIO_MEM) \
		$(RUN_ACCEL_FLAGS) \
		-smp $(VFIO_SMP) \
		-drive if=pflash,unit=0,format=raw,file=edk2-ovmf/ovmf-code-$(ARCH).fd,readonly=on \
		-cdrom $(RUN_ISO) \
		-drive file=disk.img,format=raw,if=none,id=nvme0 \
		-device nvme,serial=avoryos0,drive=nvme0,ioeventfd=on \
		$(VFIO_PREDEVICES) \
		-device vfio-pci,host=$(VFIO_BDF),$(VFIO_GUEST_ADDRESS)$(VFIO_DEVICE_EXTRA),rombar=1$(VFIO_ROM_OPT) \
		-audiodev pa,id=snd0,timer-period=2000,out.frequency=48000,out.channels=2,out.format=s16,out.buffer-length=$(AUDIO_BUFLEN),out.latency=$(AUDIO_LATENCY) \
		-device intel-hda -device hda-duplex,audiodev=snd0 \
		-device qemu-xhci,id=xhci \
		-device usb-kbd,bus=xhci.0 \
		-device $(VFIO_POINTER),bus=xhci.0 \
		$(DISPLAY_OPT) \
		-serial $(SERIAL) \
		$(VFIO_EXTRA) \
		$(QEMU_EXTRA) \
		$(QEMUFLAGS)

# One-monitor VFIO mode: Xorg prefers AMD for its primary renderer and
# shares the desktop with the VirtIO output GPU. Keep Display Core enabled:
# modesetting needs AMD KMS resources even without a connected monitor.
.PHONY: run-amd-gpu
# Raphael recovery uses MODE2 together with checked PSP ring replacement.
# Both remain explicitly disableable for investigation.
KPI_AMDGPU_MODE2_RESET ?= 1
KPI_AMDGPU_PSP_REINIT ?= 1
run-amd-gpu: KERNEL_CMDLINE = kpi_amdgpu=1 kpi_prime_offload=1 kpi_amdgpu_mode2_reset=$(KPI_AMDGPU_MODE2_RESET) kpi_amdgpu_psp_reinit=$(KPI_AMDGPU_PSP_REINIT) amdgpu.runpm=0 amdgpu.ppfeaturemask=0xfff73fff drm.debug=0x4
run-amd-gpu: SERIAL = chardev:prime-diag
run-amd-gpu: VFIO_SMP = 8
# GLFW cursor capture/raw motion requires a relative device, not a tablet.
run-amd-gpu: VFIO_POINTER = usb-mouse
run-amd-gpu: GTK_SHOW_CURSOR = off
# GTK's X button closes QEMU directly. Recent X-close and Ctrl-C/reopen checks
# pass with the enabled recovery path; set GTK_WINDOW_CLOSE=off to require a
# guest shutdown before closing passthrough PRIME sessions.
GTK_WINDOW_CLOSE ?= on
run-amd-gpu: DISPLAY_OPT = -display gtk,zoom-to-fit=off,grab-on-hover=on,show-cursor=$(GTK_SHOW_CURSOR),window-close=$(GTK_WINDOW_CLOSE)
run-amd-gpu: RUN_NIC_ADDR = 08.0
run-amd-gpu: VFIO_EXTRA = -device edu -chardev socket,id=prime-diag,path=build/logs/p6-amd-gpu-serial.sock,server=on,wait=off,logfile=build/logs/p6-amd-gpu.log,logappend=on $(RUN_NET_FLAGS)
run-amd-gpu: QEMUFLAGS = -vga none -device virtio-vga,addr=06.0,xres=1280,yres=800
run-amd-gpu: run-vfio
