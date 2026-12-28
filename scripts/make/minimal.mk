# The self-contained release image. Included by the top GNUmakefile; paths
# are relative to it.

# ── Minimal ISO ─────────────────────────────────────────────────────────────
# bash + GNU coreutils + Xorg + SDDM + Cinnamon + BusyBox init/D-Bus, without the full
# desktop stack.  scripts/build-minimal.sh assembles an independent rootfs and
# disk image under build/minimal/; create_dist_usb.sh packages it as a
# self-contained ISO (the disk image is embedded as a Limine module, exactly
# like avoryos-dist.iso).
MINIMAL_ISO := avoryos.3.1.5.iso
MINIMAL_DISK := build/minimal/disk.img
MINIMAL_STAMP := build/minimal/rootfs/.avoryos-minimal
MINIMAL_TOOLS_STAMP := build/minimal/rootfs/.avoryos-minimal-tools
MINIMAL_SCRIPTS := scripts/build-minimal.sh $(wildcard scripts/minimal/*.sh)

$(MINIMAL_STAMP): scripts/build-minimal.sh scripts/axon-common.sh \
		scripts/configure-pacman.sh scripts/minimal-rootfs-packages.txt \
		config/axon/mirrorlist $(GLIBC_TOOLCHAIN_STAMP)
	chmod +x scripts/build-minimal.sh
	./scripts/build-minimal.sh packages

$(MINIMAL_TOOLS_STAMP): $(MINIMAL_STAMP) $(MINIMAL_SCRIPTS) \
		config/systemd/avory-minimal-init.service config/systemd/sddm.service.d/avoryos.conf \
		limine/limine.c limine/limine-bios-hdd.h limine/limine-bios.sys limine/BOOTX64.EFI \
		config/systemd/xdg-user-dirs-background.conf \
		$(wildcard config/sddm/themes/avory/*) \
		config/init/udhcpc.script \
		scripts/tests/capture-glx-stall.sh \
		userland/benchmarks/launch.c userland/benchmarks/cpuusage.c userland/test_kpi_drm.c \
		$(wildcard userland/installer/*.c userland/installer/*.h) \
		$(wildcard build/axon-src/src/*.c build/axon-src/src/*/*.c \
		           build/axon-src/src/*/*.h build/axon-src/include/axon/*.h \
		           build/axon-src/axon.conf)
	chmod +x scripts/build-minimal.sh
	./scripts/build-minimal.sh tools

.PHONY: minimal-rootfs
minimal-rootfs: $(MINIMAL_STAMP) $(MINIMAL_TOOLS_STAMP)

MINIMAL_HWDB := build/minimal/rootfs/etc/udev/hwdb.bin
$(MINIMAL_HWDB): $(MINIMAL_STAMP)
	systemd-hwdb --root=build/minimal/rootfs update
	@touch $@

# Make already rebuilt the rootfs above when needed; letting the disk step
# redo it would touch the stamp and force a full repack on every run.
$(MINIMAL_DISK): $(MINIMAL_STAMP) $(MINIMAL_TOOLS_STAMP) $(MINIMAL_HWDB) $(MINIMAL_SCRIPTS)
	MINIMAL_SKIP_ROOTFS=1 ./scripts/build-minimal.sh disk

.PHONY: minimal-disk
minimal-disk: $(MINIMAL_DISK)

MINIMAL_KERNEL_DEP := $(if $(wildcard kernel/bin-$(ARCH)/kernel),kernel/bin-$(ARCH)/kernel,kernel)
MINIMAL_LIMINE_CONF ?= limine-minimal.conf

$(MINIMAL_ISO): $(MINIMAL_KERNEL_DEP) limine/limine $(MINIMAL_DISK) $(MINIMAL_LIMINE_CONF) create_dist_usb.sh
	AVORYOS_DISK_SLACK_MB=256 DISK_IMG=$(MINIMAL_DISK) LIMINE_CONF=$(MINIMAL_LIMINE_CONF) \
		./create_dist_usb.sh $(MINIMAL_ISO)

.PHONY: minimal-iso
minimal-iso: $(MINIMAL_ISO)

# Same virgl/Venus GPU as `make run` (RUN_VIRGL=0 for the plain 2D device), so
# Cinnamon's GL compositor gets hardware acceleration instead of llvmpipe.
.PHONY: run-minimal
run-minimal: DISPLAY_OPT = -display $(RUN_DISPLAY),gl=$(RUN_GL),show-cursor=$(GTK_SHOW_CURSOR)$(if $(filter gtk,$(RUN_DISPLAY)),$(NET_COMMA)zoom-to-fit=off$(NET_COMMA)grab-on-hover=on)
run-minimal: QEMUFLAGS = $(QEMU_MEM) $(RUN_VENUS_MEM_FLAGS) -vga none -device $(RUN_GPU),$(RUN_GPU_OPTS)
run-minimal: edk2-ovmf $(MINIMAL_ISO) $(if $(RUN_VIRGL_FIXED),$(VIRGL_HOST_LIB)) $(if $(RUN_QEMU_LOCAL),$(QEMU_HOST_BIN))
	$(RUN_HOST_ENV) $(RUN_VIRGL_ENV) $(RUN_QEMU) \
		-M q35 \
		-drive if=pflash,unit=0,format=raw,file=edk2-ovmf/ovmf-code-$(ARCH).fd,readonly=on \
		-cdrom $(MINIMAL_ISO) \
		-serial stdio \
		$(RUN_ACCEL_FLAGS) \
		$(RUN_NET_FLAGS) \
		-device qemu-xhci,id=xhci \
		-device usb-kbd,bus=xhci.0 \
		-device usb-tablet,bus=xhci.0 \
		$(DISPLAY_OPT) \
		$(QEMUFLAGS)

.PHONY: clean-minimal
clean-minimal:
	@# Packages such as ca-certificates ship read-only dirs (cadir is 0555).
	[ ! -d build/minimal ] || chmod -R u+w build/minimal
	rm -rf build/minimal $(MINIMAL_ISO)
