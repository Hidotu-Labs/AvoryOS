.SUFFIXES:

.DEFAULT_GOAL := all

ARCH := x86_64

ifeq ($(ARCH),aarch64)
include scripts/aarch64/GNUmakefile
else
# QEMU audio backend latency (microseconds).  The guest HDA driver targets tens
# of milliseconds end to end, so a 500 ms host backend would swamp it.  Raise
# AUDIO_LATENCY/AUDIO_BUFLEN if the host audio crackles on a loaded machine.
AUDIO_LATENCY ?= 50000
AUDIO_BUFLEN ?= 100000
# An absolute tablet keeps GTK from warping the host pointer on DRM cursor
# moves or hiding it under a relative-mouse grab.
# Grab only the keyboard on hover so desktop shortcuts reach the guest.
QEMU_MEM ?= -m 4G
QEMUFLAGS := $(QEMU_MEM) \
	-vga none \
	-device virtio-vga,xres=1280,yres=800 \
	-display gtk,zoom-to-fit=off,grab-on-hover=on

override IMAGE_NAME := avoryos-$(ARCH)

# Public release identity embedded in the kernel. BUILD_TAG is generated and
# persisted for each distinct kernel source state by scripts/kernel-build-tag.py.
BUILD_NAME ?= Ascension
BUILD_VERSION ?= 3.1.5

# Boot the existing writable disk without traversing its rebuild prerequisites.
# A missing disk is built normally; use `make disk.img` to refresh it explicitly.
RUN_DISK_DEP := $(if $(wildcard disk.img),,disk.img)

QUAKE2_BUNDLE_FILES := \
	userland/quake2/quake2 \
	userland/quake2/ref_soft.so \
	userland/quake2/baseq2/game.so \
	userland/quake2/baseq2/pak0.pak \
	userland/quake2/baseq2/autoexec.cfg

QUAKE2_STAMP := build/quake2/.built

# The Quake II script produces the engine, renderer, game library, config, and
# demo data as one bundle. A stamp file tracks whether the build is current so
# editing the build script or evdev header doesn't re-trigger a full rebuild
# unless the outputs are actually missing.
$(QUAKE2_BUNDLE_FILES): $(QUAKE2_STAMP)

$(QUAKE2_STAMP): $(ARCH_STAMP) $(GLIBC_STAMP) $(GLIBC_TOOLCHAIN_STAMP) scripts/build-quake2.sh \
		scripts/quake2-sdl2-config.in
	./scripts/build-quake2.sh && \
		mkdir -p $(dir $(QUAKE2_STAMP)) && \
		touch $(QUAKE2_STAMP)

HOST_CC := cc
HOST_CFLAGS := -g -O2 -pipe
HOST_CPPFLAGS :=
HOST_LDFLAGS :=
HOST_LIBS :=

# Prebuilt GCC cross-compiler; libc headers and libraries come from Axon's
# target rootfs (currently glibc 2.44).
GLIBC_TOOLCHAIN_BIN := $(CURDIR)/toolchain/x86_64-linux-glibc/bin
ARCH_SYSROOT := $(CURDIR)/build/arch/rootfs
ARCH_STAMP := $(CURDIR)/build/arch/.built
GLIBC_SYSROOT := $(ARCH_SYSROOT)
GLIBC_STAMP := $(ARCH_STAMP)
GLIBC_TOOLCHAIN_STAMP := $(CURDIR)/build/.glibc-toolchain-ready
GLIBC_CC := $(GLIBC_TOOLCHAIN_BIN)/x86_64-linux-gcc
GLIBC_CXX := $(GLIBC_TOOLCHAIN_BIN)/x86_64-linux-g++
GLIBC_USER_CFLAGS := -O2 -Wall -Wextra -fno-stack-protector \
	--sysroot=$(GLIBC_SYSROOT) -Wl,-T,$(CURDIR)/config/userland-link.ld
GLIBC_USER_CXXFLAGS := -O2 -Wall -Wextra -fno-stack-protector \
	--sysroot=$(GLIBC_SYSROOT) -Wl,-T,$(CURDIR)/config/userland-link.ld

AXON_PROFILE_FILES := $(wildcard config/xorg/*) \
	config/axon/mirrorlist config/wireplumber/20-avoryos-hda.conf userland/avory-account \
	userland/test_accounts.sh config/sddm/10-theme.conf config/xdg/mimeapps.list

userland/avory-login.elf: userland/avory-login.c userland/GNUmakefile config/userland-link.ld $(GLIBC_STAMP) $(GLIBC_TOOLCHAIN_STAMP)
	$(MAKE) -C userland -f GNUmakefile avory-login.elf


SYSTEMD_UNIT_FILES := config/systemd/avory-login.service \
	config/systemd/avory-early-init.service \
	config/systemd/avory-uname-linux.service \
	config/systemd/avory-uname-linux-saver.service \
	config/systemd/avory-uname-linux.sh \
	config/systemd/seatd.service.d/avoryos.conf \
	config/systemd/systemd-hostnamed.service.d/avoryos.conf \
	config/systemd/systemd-vconsole-setup.service.d/avoryos.conf \
	config/systemd/logind.conf.d/avoryos.conf \
	config/systemd/xdg-user-dirs-background.conf

$(ARCH_STAMP): $(SYSTEMD_UNIT_FILES) scripts/setup-rootfs.sh scripts/axon-common.sh scripts/configure-pacman.sh \
		scripts/rootfs-packages.txt $(AXON_PROFILE_FILES) \
		userland/avory-login.c $(GLIBC_TOOLCHAIN_STAMP)
	@mkdir -p $(dir $(ARCH_STAMP))
	@bash scripts/setup-rootfs.sh
	@touch $(ARCH_STAMP)

# Compile udev's hardware database on the host.  Without a prebuilt
# /etc/udev/hwdb.bin, systemd-hwdb-update compiles ~40 hwdb.d files at boot,
# which takes minutes on AvoryOS; the installer also copies this file to the
# target so a fresh install starts with it.
ARCH_HWDB := build/arch/rootfs/etc/udev/hwdb.bin
$(ARCH_HWDB): $(ARCH_STAMP)
	systemd-hwdb --root=build/arch/rootfs update
	@touch $@

.PHONY: setup-rootfs
setup-rootfs: $(ARCH_STAMP) $(ARCH_HWDB)


$(GLIBC_TOOLCHAIN_STAMP): scripts/glibc-toolchain.sh
	@echo "[*] Setting up the prebuilt GCC cross-compiler..."
	chmod +x scripts/glibc-toolchain.sh && ./scripts/glibc-toolchain.sh
	@test -x $(GLIBC_CC)
	@mkdir -p $(dir $@)
	@touch $@

.PHONY: glibc-toolchain
glibc-toolchain: $(GLIBC_TOOLCHAIN_STAMP) $(GLIBC_STAMP)

.PHONY: all
all: $(IMAGE_NAME).iso disk.img edk2-ovmf nouveau-618-desktop-firmware

include scripts/make/run.mk

.PHONY: run-dist
run-dist: edk2-ovmf avoryos-dist.iso
	$(RUN_HOST_ENV) qemu-system-$(ARCH) \
		-M q35 \
		-drive if=pflash,unit=0,format=raw,file=edk2-ovmf/ovmf-code-$(ARCH).fd,readonly=on \
		-cdrom avoryos-dist.iso \
		-m 2G \
		-serial stdio \
		$(QEMUFLAGS)

avoryos-dist.iso: limine/limine kernel disk.img limine.conf create_dist_usb.sh
	./create_dist_usb.sh avoryos-dist.iso

include scripts/make/minimal.mk

include scripts/make/disk-image.mk

edk2-ovmf:
	curl -fL https://github.com/osdev0/edk2-ovmf-nightly-bins/releases/latest/download/edk2-ovmf-bins.tar.gz | tar -xzf -
	mv edk2-ovmf-bins edk2-ovmf

limine/limine:
	rm -rf limine
	git clone https://codeberg.org/Limine/Limine.git limine --branch=v11.x-binary --depth=1
	$(MAKE) -C limine \
		CC="$(HOST_CC)" \
		CFLAGS="$(HOST_CFLAGS)" \
		CPPFLAGS="$(HOST_CPPFLAGS)" \
		LDFLAGS="$(HOST_LDFLAGS)" \
		LIBS="$(HOST_LIBS)"

.PHONY: setup
setup: $(ARCH_STAMP)
	chmod +x bootstrap.sh
	AVORY_BOOTSTRAP_SKIP_ROOTFS=1 ./bootstrap.sh

.PHONY: kernel
# Parallelize the kernel subbuild for plain `make kernel` invocations while
# preserving an explicit job count supplied to the top-level make.
KERNEL_JOBS ?= $(shell nproc 2>/dev/null || echo 1)
KERNEL_PARALLEL_FLAGS := $(if $(filter -j% --jobs%,$(MAKEFLAGS)),,-j$(KERNEL_JOBS))

kernel: setup
	@if ! sed -n '/^tag=/p; /^commit=/p' kernel/linux/.pin 2>/dev/null | cmp -s - scripts/linux/baseline.txt || \
	   { [ "$(or $(KPI_I915),1)" = 1 ] && ! grep -qx 'LINUX_KBUILD_HAS_I915 := 1' kernel/linux/Makefile.kbuild; }; then \
		scripts/linux-import.sh; \
	fi
	@scripts/fetch-broadcom-wl.sh
	@BUILD_TAG=$$(python3 scripts/kernel-build-tag.py); \
		$(MAKE) $(KERNEL_PARALLEL_FLAGS) -C kernel KPI_NOUVEAU=1 BUILD_NAME='$(BUILD_NAME)' \
		BUILD_VERSION='$(BUILD_VERSION)' BUILD_TAG="$$BUILD_TAG"
	@mkdir -p build/nouveau-618
	@cp kernel/bin-x86_64/kernel build/nouveau-618/kernel
	@ln -sfn ../../kernel/linux build/nouveau-618/linux
	@# Keep a symbolized copy per build tag: the panic screen prints the tag,
	@# and a crash on real hardware is usually reported from an older build
	@# than the one in kernel/bin. Debug sections are compressed; keep 8.
	@tag=$$(awk '{print $$2; exit}' build/kernel-build-tag 2>/dev/null); \
	if [ -n "$$tag" ]; then \
		mkdir -p build/kernel-syms; \
		objcopy --compress-debug-sections=zlib kernel/bin-x86_64/kernel \
			build/kernel-syms/kernel-$$tag.elf.tmp && \
		mv build/kernel-syms/kernel-$$tag.elf.tmp build/kernel-syms/kernel-$$tag.elf; \
		ls -1t build/kernel-syms/kernel-*.elf | tail -n +9 | xargs -r rm -f; \
	fi

# Optional guest kernel command line baked into the ISO (limine `cmdline:`).
# linuxkpi_param_parse() applies kpi_* module parameters from it, e.g.:
#   make run-vfio KERNEL_CMDLINE=kpi_vfio_test=1
KERNEL_CMDLINE ?= $(NOUVEAU_618_CMDLINE)

# Make tracks files, not variable values: without this stamp a new
# KERNEL_CMDLINE would silently reuse the previously baked ISO cmdline.
.PHONY: FORCE
FORCE:

build/kernel_cmdline.stamp: FORCE
	@mkdir -p build
	@printf '%s' '$(KERNEL_CMDLINE)' > $@.tmp
	@if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv -f $@.tmp $@; fi

# Building the boot medium must not modify the installed desktop disk.
# Firmware provisioning belongs to `all` or its explicit target; `run` also
# builds this ISO and must leave an existing disk untouched.
$(IMAGE_NAME).iso: limine/limine kernel limine.conf build/kernel_cmdline.stamp
	rm -rf iso_root
	mkdir -p iso_root/boot
	cp -v kernel/bin-x86_64/kernel iso_root/boot/kernel
	# Ship a stripped copy. The candidate ELF retains debug info for symbolization;
	# nothing at runtime
	# reads it, and Limine only loads the PT_LOAD segments.  Stripping the
	# copy keeps the ISO small without losing post-mortem symbolization.
	strip --strip-all iso_root/boot/kernel
	mkdir -p iso_root/boot/limine
	# The regular ISO expects disk.img as a separate QEMU drive. Only the
	# self-contained dist ISO copies the module-enabled configuration verbatim.
	sed '/^[[:space:]]*module_path: boot():\/disk.img$$/d; /^[[:space:]]*module_string: disk.img$$/d' \
		limine.conf > iso_root/boot/limine/limine.conf
	@if [ -n '$(KERNEL_CMDLINE)' ]; then \
		awk -v c='$(KERNEL_CMDLINE)' \
			'/^\// {if (target && !added) print "    cmdline: " c; target=0; if (!selected && /^\/AvoryOS/) {target=1; selected=1}} target && /^[[:space:]]*cmdline:/ {if (!added) print "    cmdline: " c; added=1; next} {print} END {if (target && !added) print "    cmdline: " c}' \
			iso_root/boot/limine/limine.conf > iso_root/boot/limine/limine.conf.tmp; \
		mv iso_root/boot/limine/limine.conf.tmp iso_root/boot/limine/limine.conf; \
	fi
	cp -v assets/boo.png iso_root/boot/limine/
	mkdir -p iso_root/EFI/BOOT
	cp -v limine/limine-bios.sys limine/limine-bios-cd.bin limine/limine-uefi-cd.bin iso_root/boot/limine/
	cp -v limine/BOOTX64.EFI iso_root/EFI/BOOT/
	cp -v limine/BOOTIA32.EFI iso_root/EFI/BOOT/
	xorriso -as mkisofs -R -r -J -b boot/limine/limine-bios-cd.bin \
		-no-emul-boot -boot-load-size 4 -boot-info-table -hfsplus \
		-apm-block-size 2048 --efi-boot boot/limine/limine-uefi-cd.bin \
		-efi-boot-part --efi-boot-image --protective-msdos-label \
		iso_root -o $(IMAGE_NAME).iso
	./limine/limine bios-install $(IMAGE_NAME).iso
	@mkdir -p build/nouveau-618
	@sha256sum $(IMAGE_NAME).iso > build/nouveau-618/avoryos-x86_64.iso.sha256
	@printf '%s\n' '$(KERNEL_CMDLINE)' > build/nouveau-618/desktop-cmdline
	rm -rf iso_root

.PHONY: clean
clean:
	$(MAKE) -C kernel clean
	rm -f $(IMAGE_NAME).iso

.PHONY: clean-all
clean-all: clean-minimal
	$(MAKE) -C kernel clean
	[ ! -d build/arch ] || chmod -R u+w build/arch
	rm -rf iso_root $(IMAGE_NAME).iso $(IMAGE_NAME).hdd build/arch

.PHONY: clean-disk
clean-disk:
	rm -f disk.img $(DISK_PARTITION_CACHE) $(DISK_APP_MANIFEST) $(DISK_PRISTINE_CACHE) $(DISK_PRISTINE_METADATA)

.PHONY: distclean
distclean:
	$(MAKE) -C kernel distclean
	rm -rf iso_root *.iso *.hdd limine edk2-ovmf
	rm -rf userland/kria-lang

# Userland app build rules live in userland/GNUmakefile.
.PHONY: userland-build kria gpu-diagnostics test-phase6-login
userland-build: $(GLIBC_STAMP) $(ARCH_STAMP) $(GLIBC_TOOLCHAIN_STAMP)
	$(MAKE) -C userland -f GNUmakefile all

kria:
	$(MAKE) -C userland -f GNUmakefile kria.elf

gpu-diagnostics:
	$(MAKE) -C userland -f GNUmakefile gpu-diagnostics

test-phase6-login:
	./scripts/test-phase6-login.sh

.PHONY: test-benchmarks
test-benchmarks:
	python3 scripts/tests/test_benchmarks_boot.py

.PHONY: test-cpu-drivers
test-cpu-drivers:
	python3 scripts/tests/test_cpu_drivers_boot.py

.PHONY: test-systemd
test-systemd:
	python3 scripts/tests/test_systemd_boot.py --desktop --nvme-queues $(RUN_NVME_QUEUES) --kernel kernel/bin-$(ARCH)/kernel

# Root image recipes depend on these paths; delegate each app build to its local
# userland makefile so callers can keep using `make userland/foo.elf`.
userland/%.elf: userland/GNUmakefile config/userland-link.ld $(GLIBC_STAMP) $(GLIBC_TOOLCHAIN_STAMP)
	$(MAKE) -C userland -f GNUmakefile $*.elf

# Keep image builds sensitive to benchmark source edits as well as makefiles.
userland/avory_bench.elf: userland/avory_bench.c
userland/bench_desktop.elf: userland/benchmarks/desktop.c userland/benchmarks/desktop_storage.c userland/benchmarks/desktop_apps.c userland/benchmarks/desktop_graphics.c userland/benchmarks/desktop.h
userland/bench_launch.elf: userland/benchmarks/launch.c
userland/bench_cpuusage.elf: userland/benchmarks/cpuusage.c
userland/bench_compat.exe: userland/benchmarks/compat_workload.c
	$(MAKE) -C userland bench_compat.exe
userland/bench_cpu.elf: userland/benchmarks/unixbench/dhry_1.c userland/benchmarks/unixbench/dhry_2.c userland/benchmarks/unixbench/dhry.h userland/benchmarks/unixbench/timeit.c userland/benchmarks/metrics.c
userland/bench_iterations.elf: userland/benchmarks/unixbench/hanoi.c userland/benchmarks/unixbench/timeit.c userland/benchmarks/metrics.c
userland/bench_fork.elf: userland/benchmarks/unixbench/spawn.c userland/benchmarks/unixbench/timeit.c userland/benchmarks/metrics.c
userland/bench_vfs.elf: userland/benchmarks/unixbench/fstime.c userland/benchmarks/metrics.c

userland/test_kpi_radeonsi.elf userland/radeonsi_vram_leak.elf \
userland/test_gpu_constants.elf userland/test_gpu_pipeline.elf \
userland/test_gpu_pipeline_gl.elf userland/test_gpu_corruption.elf \
userland/test_gpu_depth.elf:
	$(MAKE) -C userland -f GNUmakefile $(@F)

.PHONY: all qemu clean

# Main Nouveau desktop run target: use the verified 6.18 / 570.144 ISO.
NOUVEAU_SMP ?= 8
NOUVEAU_PRESENT_BATCH ?= 1
NOUVEAU_DEBUG ?= info
NOUVEAU_DRM_DEBUG ?= 0
NOUVEAU_GPU_DIAG ?= 0
# Prefer the 60 Hz display-info mode for the CPU-copy virtual scanout.
# High-refresh EDID modes add compositor work and reduce uncapped client FPS.
NOUVEAU_VIRTIO_EDID ?= off
NOUVEAU_618_CMDLINE := init=/usr/lib/systemd/systemd systemd.unit=multi-user.target systemd.log_target=console systemd.show_status=yes plymouth.enable=0 splash quiet kpi_amdgpu=1 kpi_nouveau=1 kpi_nouveau_remove_on_shutdown=1 kpi_nouveau_bdf=0000:01:00.0 nouveau.modeset=1 nouveau.runpm=0 nouveau.config=NvGspRm=1 nouveau.debug=$(NOUVEAU_DEBUG) drm.debug=$(NOUVEAU_DRM_DEBUG) virtio_gpu.present_batch=$(NOUVEAU_PRESENT_BATCH) gpu_diag=$(NOUVEAU_GPU_DIAG)

.PHONY: nouveau-618-desktop-firmware nouveau-firmware run-nouveau
nouveau-618-desktop-firmware: kernel disk.img
	python3 scripts/nouveau-firmware-stage.py --interface 570.144 --output build/nouveau-618/firmware
	python3 scripts/image-add-firmware.py disk.img build/nouveau-618/firmware

# `make` builds the ISO and desktop firmware first. This target validates the
# ready-to-boot artifacts and host passthrough setup, then launches the normal
# installed desktop without rebuilding the ISO as a side effect.
.NOTPARALLEL: run-nouveau
run-nouveau:
	@test -f avoryos-x86_64.iso || { echo 'Run make first to build the main Nouveau ISO.' >&2; exit 1; }
	@test -f disk.img || { echo 'Run make first to build the Nouveau desktop disk.' >&2; exit 1; }
	@test ! kernel/bin-x86_64/kernel -nt avoryos-x86_64.iso || { echo 'The boot ISO predates the compiled kernel; run make before launching Nouveau.' >&2; exit 1; }
	@stale="$$(find kernel/src kernel/linuxkpi -type f -newer avoryos-x86_64.iso -print -quit)"; \
		if [ -n "$$stale" ] || [ kernel/GNUmakefile -nt avoryos-x86_64.iso ]; then \
			echo "The boot ISO predates kernel sources ($${stale:-kernel/GNUmakefile}); run make before launching Nouveau." >&2; exit 1; \
		fi
	@test -f build/nouveau-618/avoryos-x86_64.iso.sha256 && sha256sum --check --status build/nouveau-618/avoryos-x86_64.iso.sha256 || { echo 'The main AvoryOS ISO changed; run make to rebuild it.' >&2; exit 1; }
	@printf '%s\n' '$(NOUVEAU_618_CMDLINE)' | cmp -s - build/nouveau-618/desktop-cmdline || { echo 'The main ISO has different boot options; run make to rebuild it.' >&2; exit 1; }
	@test -f build/nouveau/desktop-firmware.json || { echo 'Run make to install the Nouveau firmware into the desktop disk.' >&2; exit 1; }
	@grep -Fq '"lib/firmware/nvidia/ad106/gsp/gsp-570.144.bin"' build/nouveau/desktop-firmware.json || { echo 'The desktop disk is missing the pinned 570.144 firmware; run make.' >&2; exit 1; }
	@test "$$(cat /sys/bus/pci/devices/0000:01:00.0/vendor)" = 0x10de && test "$$(cat /sys/bus/pci/devices/0000:01:00.0/device)" = 0x2803
	@test -L /sys/bus/pci/devices/0000:01:00.0/driver && test "$$(basename "$$(readlink -f /sys/bus/pci/devices/0000:01:00.0/driver)")" = vfio-pci || { echo 'RTX 4060 Ti must already be bound to vfio-pci.' >&2; exit 1; }
	@test "$$(cat /sys/bus/pci/devices/0000:01:00.1/vendor)" = 0x10de && test "$$(cat /sys/bus/pci/devices/0000:01:00.1/device)" = 0x22bd && test -L /sys/bus/pci/devices/0000:01:00.1/driver && test "$$(basename "$$(readlink -f /sys/bus/pci/devices/0000:01:00.1/driver)")" = vfio-pci || { echo 'RTX audio function must already be bound to vfio-pci.' >&2; exit 1; }
	@pin="$$(od -An -j 61 -N 1 -tu1 /sys/bus/pci/devices/0000:01:00.0/config | tr -d ' ')" && test "$$pin" -ge 1 && test "$$pin" -le 4 || { echo 'RTX PCI configuration is invalid (interrupt pin outside 1..4); stop and fully power-cycle the host before another VFIO attempt.' >&2; exit 1; }
	@test "$$(cat /sys/bus/pci/devices/0000:01:00.0/boot_vga)" = 0 || { echo 'Select the iGPU as the host display in UEFI first.' >&2; exit 1; }
	@mkdir -p build/logs
	$(MAKE) --no-print-directory run-vfio \
		RUN_ISO=avoryos-x86_64.iso RUN_ISO_DEP= RUN_DISK_DEP= \
		KERNEL_CMDLINE='$(NOUVEAU_618_CMDLINE)' \
		VFIO_BDF=0000:01:00.0 VFIO_DEVICE_EXTRA=,multifunction=on VFIO_ROM= \
		VFIO_GUEST_ADDRESS='bus=nouveau-port,addr=00.0' \
		VFIO_PREDEVICES='-device pcie-root-port,id=nouveau-port,bus=pcie.0,addr=03.0,chassis=1,hotplug=off,pref64-reserve=32G -global q35-pcihost.pci-hole64-size=64G' \
		VFIO_LAUNCHER= VFIO_SMP='$(NOUVEAU_SMP)' VFIO_POINTER=usb-mouse RUN_NIC_ADDR=08.0 \
		VFIO_VIRTIO_GPU_EXTRA=',edid=$(NOUVEAU_VIRTIO_EDID)' \
		SERIAL=chardev:nouveau-c4 \
		DISPLAY_OPT='-display gtk,zoom-to-fit=off,grab-on-hover=on,show-cursor=off,window-close=on' \
		VFIO_EXTRA='-chardev socket,id=nouveau-c4,path=build/logs/nouveau-c4-serial.sock,server=on,wait=off,logfile=build/logs/nouveau-c4.log,logappend=on $(RUN_NET_FLAGS)'

nouveau-firmware:
	@mkdir -p build/logs
	python3 scripts/nouveau-firmware-stage.py

# Dispatch from the default x86_64 configuration into the AArch64 runner.
.PHONY: run-arm64
run-arm64:
	$(MAKE) ARCH=aarch64 run-arm64

endif # ARCH=aarch64
