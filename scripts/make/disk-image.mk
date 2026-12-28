# disk.img, the installed desktop image: programs, firmware and contents.
# Included by the top GNUmakefile; paths are relative to it. The image scripts
# read the debugfs "write" lines below to know which file goes where.

BENCH_COMPAT_APP := $(if $(or $(wildcard userland/bench_compat.exe),$(shell command -v x86_64-w64-mingw32-gcc 2>/dev/null)),userland/bench_compat.exe)
USERLAND_DISK_APPS := \
	userland/avory_bench.elf \
	userland/bench_desktop.elf \
	userland/bench_launch.elf \
	userland/bench_cpuusage.elf \
	$(BENCH_COMPAT_APP) \
	userland/bench_cpu.elf \
	userland/bench_iterations.elf \
	userland/bench_fork.elf \
	userland/bench_vfs.elf \
	userland/asplay.elf \
	userland/avory-installer.elf \
	userland/axon.elf \
	userland/avory-login.elf \
	userland/booter.elf \
	userland/dns_lookup.elf \
	userland/hello_glibc.elf \
	userland/kilo.elf \
	userland/kria.elf \
	userland/ls.elf \
	userland/lsblk.elf \
	userland/lspci.elf \
	userland/pong.elf \
	userland/proc_bench.elf \
	userland/radeonsi_vram_leak.elf \
	userland/raycast.elf \
	userland/readelf.elf \
	userland/reboot.elf \
	userland/shutdown.elf \
	userland/test_blocking_liveness.elf \
	userland/test_child_notify.elf \
	userland/test_clone_futex.elf \
	userland/test_copy_user.elf \
	userland/test_dcache.elf \
	userland/test_elf32.elf \
	userland/test_fb_perf.elf \
	userland/test_futex_clock.elf \
	userland/test_ntsync.elf \
	userland/test_futex_pi.elf \
	userland/test_heap_smp.elf \
	userland/test_hugepages.elf \
	userland/test_journal_speed.elf \
	userland/test_kpi_amdgpu.elf \
	userland/test_kpi_bochs.elf \
	userland/test_kpi_dmabuf.elf \
	userland/test_kpi_drm.elf \
	userland/test_kpi_radeonsi.elf \
	userland/test_lazy_fpu.elf \
	userland/test_mem_stress.elf \
	userland/test_mm_speed.elf \
	userland/test_pcp_pmm.elf \
	userland/test_pty_master.elf \
	userland/test_signal_stack.elf \
	userland/test_syscall_cpu.elf \
	userland/test_syscall_memory.elf \
	userland/test_syscall_speed.elf \
	userland/test_syscompat.elf \
	userland/test_ticket_lock.elf \
	userland/test_tlb_stress.elf \
	userland/test_tmpfile.elf \
	userland/test_uaccess_bench.elf \
	userland/test_unix_sockets.elf \
	userland/test_user_dispatch.elf \
	userland/test_vdso_bench.elf \
	userland/test_watchdog.elf \
	userland/test_zero_page.elf \
	userland/test_heap_corrupt.elf

disk.img: $(USERLAND_DISK_APPS)

# Create a 5GB ext4 disk image with sample files for testing
# Deterministic 4 KB firmware blob read by the Phase 5 firmware self-test
# (byte i = (i * 7 + 3) & 0xff).  Staged into the rootfs /lib/firmware below.
build/test_fw.bin:
	@mkdir -p build
	@python3 -c 'import sys; open(sys.argv[1], "wb").write(bytes(((i * 7 + 3) & 0xff) for i in range(4096)))' $@

# Phase 6 C4: amdgpu firmware blobs.  scripts/linux-firmware-install.sh follows
# scripts/linux/firmware-manifest.txt and stages the pinned linux-firmware ref
# (the script's default; override with LINUX_FIRMWARE_REF=).  Point
# LINUX_FIRMWARE_SRC=/lib/firmware at a distro firmware tree to skip the git
# checkout for local runs; .zst/.xz members are decompressed during staging.
LINUX_FIRMWARE_REF ?= 20260916
build/firmware/.stamp: scripts/linux-firmware-install.sh scripts/linux/firmware-manifest.txt scripts/linux/firmware-sha256-20260916.txt
	LINUX_FIRMWARE_REF='$(LINUX_FIRMWARE_REF)' scripts/linux-firmware-install.sh
	@touch $@

disk.img: userland/winoptions userland/icewm-menu $(ARCH_STAMP)
disk.img: scripts/configure-accounts.sh scripts/configure-pacman.sh userland/avory-account userland/test_accounts.sh
disk.img: config/init/rcS config/init/inittab config/init/uname-linux config/sddm/10-theme.conf
disk.img: $(SYSTEMD_UNIT_FILES)
# Fixed 16 GiB image by default (override during a forced rebuild with
# `make disk-rebuild DISK_SIZE_MIB=<MiB>`). Leave room for filesystem metadata
# and tools added after the rootfs overlay.
DISK_SIZE_MIB ?= 16384
# NVIDIA GSP firmware to put on disk.img, by chip (e.g. NOUVEAU_CHIPS=ad106).
# Empty installs every chip (~1.1 GiB). QEMU's virtio-gpu needs none.
NOUVEAU_CHIPS ?=
export NOUVEAU_CHIPS
DISK_PARTITION_CACHE := build/arch/disk-partition.img
DISK_APP_MANIFEST := build/arch/disk-apps.json
# Opt in to keeping a pristine disk and an incremental partition on disk.
# Without persistent caches, incremental updates use a temporary partition.
DISK_CACHE ?= 0
DISK_CACHE_RESTORE ?= $(DISK_CACHE)
DISK_PRISTINE_CACHE := build/arch/disk-pristine.img
DISK_PRISTINE_METADATA := build/arch/disk-pristine.json
DISK_CACHE_ARGS = --cache $(DISK_PRISTINE_CACHE) --metadata $(DISK_PRISTINE_METADATA) \
	--disk disk.img --partition-cache $(DISK_PARTITION_CACHE) --manifest $(DISK_APP_MANIFEST) \
	--makefile scripts/make/disk-image.mk --settings size=$(DISK_SIZE_MIB) xorg=$(XORG_PROFILE) \
	--trees build/arch/rootfs build/firmware/lib/firmware userland/quake2 config \
	--inputs $(DISK_NON_APP_DEPS) $(USERLAND_DISK_APPS) --apps $(USERLAND_DISK_APPS)
DISK_NON_APP_DEPS := GNUmakefile scripts/make/disk-image.mk \
	userland/winoptions userland/icewm-menu $(ARCH_STAMP) $(ARCH_HWDB) \
	scripts/setup-rootfs.sh scripts/axon-common.sh config/sddm/10-theme.conf \
	scripts/rootfs-packages.txt $(AXON_PROFILE_FILES) userland/avory-login.c \
	scripts/glibc-toolchain.sh $(GLIBC_TOOLCHAIN_STAMP) \
	scripts/configure-accounts.sh scripts/configure-pacman.sh userland/avory-account userland/test_accounts.sh \
	scripts/populate-ext2-dir.sh scripts/populate-ext2-dir.py scripts/configure-image-root.sh config/init/rcS config/init/inittab config/init/uname-linux \
	$(SYSTEMD_UNIT_FILES) \
	config/plasma/avory-plasma-wayland.sh config/plasma/avory-pipewire-systemd.sh config/kwinoutputconfig.json \
	config/weston/avory-weston-session.sh config/weston/weston.desktop \
	config/xorg/10-modesetting.conf config/xorg/10-native.conf config/xorg/10-virgl.conf config/xorg/20-output.conf \
	scripts/image-runtime.py config/xorg/avory-prime-display.sh \
	config/xorg/45-prime-output.sh config/xorg/avory-xorg-profile.sh \
	config/xorg/10-nouveau.conf config/xorg/avory-nouveau-xorg.sh \
	config/xorg/44-nouveau-env.sh scripts/image-firmware-install.sh \
	scripts/image-add-firmware.py scripts/incremental-disk-apps.py scripts/image_copy.py scripts/disk-build-cache.py scripts/verify-desktop-image.sh \
	scripts/linux-firmware-install.sh scripts/linux/firmware-manifest.txt \
	scripts/linux/firmware-sha256-20260916.txt build/test_fw.bin build/firmware/.stamp \
	$(QUAKE2_STAMP) scripts/build-quake2.sh scripts/quake2-sdl2-config.in \
	$(QUAKE2_BUNDLE_FILES) \
	assets/logo.png initrd/weston.ini \
	initrd/avory-drm.sh

# Userland app edits update only their installed files in an ext4 partition.
# Changes to rootfs/config/assets and clean checkouts take the full-build path.
# Guest writes and firmware copies can advance disk.img's timestamp without
# installing changed startup files. Compare with the last build snapshot.
DISK_REBUILD ?= $(shell \
	if [ ! -f disk.img ] || [ ! -f $(DISK_APP_MANIFEST) ]; then echo 1; exit; fi; \
	if [ "$(DISK_CACHE)" = 1 ] && [ ! -f $(DISK_PARTITION_CACHE) ]; then echo 1; exit; fi; \
	for path in $(DISK_NON_APP_DEPS); do \
		if [ ! -e "$$path" ] || [ "$$path" -nt $(DISK_APP_MANIFEST) ]; then echo 1; exit; fi; \
	done; echo 0)

disk.img: scripts/populate-ext2-dir.sh scripts/populate-ext2-dir.py scripts/configure-image-root.sh
# All Xorg profiles ship in every image; /sbin/avory-early-init selects the
# one matching the boot's PCI topology (amdgpu passthrough vs native card0),
# so bare `sddm` works with or without VFIO. XORG_PROFILE only sets the
# baked default for boots where detection is inconclusive.
XORG_PROFILE ?= amdgpu
XORG_CONFIG = $(if $(filter amdgpu,$(XORG_PROFILE)),config/xorg/10-modesetting.conf,$(if $(filter virgl,$(XORG_PROFILE)),config/xorg/10-virgl.conf,config/xorg/10-native.conf))

# Pick a profile when populating a disk. Switching launch targets never
# needs a rebuild: early init re-selects the profile on every boot.
disk.img: config/xorg/10-modesetting.conf config/xorg/10-native.conf config/xorg/10-virgl.conf config/xorg/20-output.conf config/kwinoutputconfig.json scripts/image-runtime.py
disk.img: config/xorg/avory-prime-display.sh config/xorg/45-prime-output.sh config/xorg/avory-xorg-profile.sh
disk.img: config/xorg/10-nouveau.conf config/xorg/avory-nouveau-xorg.sh
disk.img: config/xorg/44-nouveau-env.sh
disk.img: scripts/image-firmware-install.sh
disk.img: build/test_fw.bin build/firmware/.stamp
disk.img: $(ARCH_STAMP) $(QUAKE2_BUNDLE_FILES)
disk.img: assets/logo.png initrd/weston.ini initrd/avory-drm.sh

disk.img: GNUmakefile scripts/make/disk-image.mk scripts/incremental-disk-apps.py scripts/image_copy.py scripts/disk-build-cache.py scripts/verify-desktop-image.sh

.PHONY: disk-rebuild disk-full-force
disk-full-force:

disk-rebuild:
	$(MAKE) --no-print-directory DISK_REBUILD=1 disk.img

ifeq ($(DISK_REBUILD),1)
ifeq ($(DISK_CACHE):$(DISK_CACHE_RESTORE),1:1)
disk.img: disk-full-force
	@case "$${MAKEFLAGS%% *}" in *[ntq]*) exit 0;; esac; \
	python3 scripts/disk-build-cache.py restore $(DISK_CACHE_ARGS); result=$$?; \
	if [ "$$result" -eq 3 ]; then \
		$(MAKE) --no-print-directory DISK_REBUILD=1 DISK_CACHE_RESTORE=0 disk.img; \
	else exit "$$result"; fi
else
disk.img: disk-full-force

	@echo "Creating partitioned disk image (GPT)..."
	@if ls -l /proc/[0-9]*/fd/* 2>/dev/null | grep -q "disk.img"; then \
		echo "Refusing: disk.img is open by a running process (QEMU?). Stop the VM before rebuilding the disk image; rebuilding it in place corrupts the guest's filesystem." >&2; \
		exit 1; \
	fi
	@if _rootfs_mb=$$(du -sm build/arch/rootfs 2>/dev/null | cut -f1); \
		[ -n "$$_rootfs_mb" ] && [ "$$_rootfs_mb" -gt "$$(( $(DISK_SIZE_MIB) - 1024 ))" ]; then \
		echo "Refusing: rootfs ($${_rootfs_mb}MiB) exceeds $(DISK_SIZE_MIB)MiB minus 1GiB metadata headroom; rebuild with DISK_SIZE_MIB=<MiB>." >&2; \
		exit 1; \
	fi
	@if [ -L ./part.img ]; then \
		old_loop=$$(readlink ./part.img); \
		case "$$old_loop" in /dev/loop*) losetup -d "$$old_loop" >/dev/null 2>&1 || true;; esac; \
	fi
	rm -f ./part.img
	truncate -s $(DISK_SIZE_MIB)M disk.img
	printf 'label: gpt\nstart=2048, size=%s, type=4F68BCE3-E8CD-4DB1-96E7-FBCAF984B709, name="rootfs"\n' $$(( ($(DISK_SIZE_MIB) - 2) * 2048 )) | sfdisk disk.img >/dev/null 2>&1 || (parted -s disk.img mklabel gpt && parted -s disk.img mkpart rootfs ext4 1MiB $$(( $(DISK_SIZE_MIB) - 1 ))MiB)
	@if loop=$$(losetup --find --show --offset 1048576 --sizelimit $$(( ($(DISK_SIZE_MIB) - 2) * 1048576 )) disk.img 2>/dev/null); then \
		ln -s "$$loop" ./part.img; \
		echo "Using partition loop device $$loop (formatting in place)"; \
	else \
		echo "Loop device unavailable; using sparse temporary partition image"; \
		truncate -s $$(( $(DISK_SIZE_MIB) - 2 ))M ./part.img; \
	fi
	@echo "Creating root filesystem (ext4)..."
	# The kernel's VFS uses 32-bit file sizes/offsets; avoid the host default
	# large_file feature so the generated root stays writable under this kernel.
	mkfs.ext4 -F -b 1024 -I 128 \
		-O extent,filetype,has_journal,dir_index,^64bit,^metadata_csum,^flex_bg,^huge_file,^large_file,^dir_nlink,^extra_isize,^metadata_csum_seed,^orphan_file \
		./part.img
	@echo "Populating root filesystem..."
	@{ \
		echo "cd /"; \
		echo "mkdir tmp"; \
		echo "mkdir bin"; \
		echo "mkdir usr"; \
		echo "mkdir usr/bin"; \
		echo "mkdir usr/sbin"; \
		echo "mkdir etc"; \
		echo "mkdir etc/axon"; \
		echo "mkdir .config"; \
		echo "mkdir .cache"; \
		echo "rm bin/startx.sh"; \
		echo "rm bin/startw.sh"; \
		echo "rm bin/avory-login"; \
		echo "write userland/avory-login.elf bin/avory-login"; \
		echo "rm bin/avory-installer"; \
		echo "write userland/avory-installer.elf bin/avory-installer"; \
		echo "rm usr/sbin/avory-installer"; \
		echo "write userland/avory-installer.elf usr/sbin/avory-installer"; \
		echo "rm bin/install-avoryos"; \
		echo "symlink bin/install-avoryos /usr/sbin/avory-installer"; \
		echo "rm usr/bin/axon"; \
		echo "write userland/axon.elf usr/bin/axon"; \
		if [ -f build/axon-src/axon.conf ]; then echo "rm etc/axon/axon.conf"; echo "write build/axon-src/axon.conf etc/axon/axon.conf"; fi; \
		echo "rm bin/false"; \
		echo "symlink bin/false /usr/bin/false"; \
		echo "rm bin/true"; \
		echo "symlink bin/true /usr/bin/true"; \
		echo "mkdir etc"; \
		echo "rm etc/weston.ini"; \
		echo "write initrd/weston.ini etc/weston.ini"; \
	} | debugfs -w ./part.img >/dev/null 2>&1 || true
	@if [ -d build/arch/rootfs/usr/include ]; then \
		echo "Installing GLIBC headers into disk image (opt/glibc/include)..."; \
		./scripts/populate-ext2-dir.sh ./part.img build/arch/rootfs/usr/include opt/glibc/include; \
	fi
	# NOTE: the compiler bundle's glibc *libs* are deliberately NOT copied.
	# The Axon rootfs supplies glibc 2.44, and overlaying the compiler bundle's
	# older sysroot on top mixes two glibc versions in /usr/lib,
	# which breaks every dynamically linked binary (e.g. bash failing on
	# __pointer_chk_guard). This step only made sense for the old musl tree.
	@{ \
		echo "cd /"; \
		echo "rm bin/netlink_test"; \
		echo "write userland/netlink_test.elf bin/netlink_test"; \
		echo "rm bin/kilo"; \
		echo "write userland/kilo.elf bin/kilo"; \
		echo "rm bin/hello_glibc"; \
		echo "write userland/hello_glibc.elf bin/hello_glibc"; \
		echo "rm bin/ls"; \
		echo "write userland/ls.elf bin/ls"; \
		echo "rm bin/lspci"; \
		echo "write userland/lspci.elf bin/lspci"; \
		echo "rm bin/lsblk"; \
		echo "write userland/lsblk.elf bin/lsblk"; \
		echo "rm bin/readelf"; \
		echo "write userland/readelf.elf bin/readelf"; \
		echo "rm bin/pong"; \
		echo "write userland/pong.elf bin/pong"; \
		echo "rm bin/raycast"; \
		echo "write userland/raycast.elf bin/raycast"; \
		echo "rm bin/kria"; \
		echo "write userland/kria.elf bin/kria"; \
		echo "rm bin/asplay"; \
		echo "write userland/asplay.elf bin/asplay"; \
		echo "rm bin/booter"; \
		echo "write userland/booter.elf bin/booter"; \
		echo "rm bin/reboot"; \
		echo "write userland/reboot.elf bin/reboot"; \
		echo "rm bin/shutdown"; \
		echo "write userland/shutdown.elf bin/shutdown"; \
		echo "rm bin/test_cred"; \
		echo "write userland/test_cred.elf bin/test_cred"; \
		echo "rm standalone.s"; \
		echo "write userland/standalone.s standalone.s"; \
		echo "rm assets/logo.png"; \
		echo "write assets/logo.png assets/logo.png"; \
		echo "write assets/video.mp4 assets/video.mp4"; \
		echo "rm hello.krx"; \
		echo "write userland/hello.krx hello.krx"; \
		echo "rm bin/dns_lookup"; \
		echo "write userland/dns_lookup.elf bin/dns_lookup"; \
		echo "rm bin/test_mem_stress"; \
		echo "write userland/test_mem_stress.elf bin/test_mem_stress"; \
		echo "rm bin/test_clone_futex"; \
		echo "write userland/test_clone_futex.elf bin/test_clone_futex"; \
		echo "rm bin/test_signal_stack"; \
		echo "write userland/test_signal_stack.elf bin/test_signal_stack"; \
		echo "rm bin/test_user_dispatch"; \
		echo "write userland/test_user_dispatch.elf bin/test_user_dispatch"; \
		echo "rm bin/test_tlb_stress"; \
		echo "write userland/test_tlb_stress.elf bin/test_tlb_stress"; \
		echo "rm bin/test_futex_clock"; \
		echo "write userland/test_futex_clock.elf bin/test_futex_clock"; \
		echo "rm bin/test_ntsync"; \
		echo "write userland/test_ntsync.elf bin/test_ntsync"; \
		echo "rm bin/test_syscompat"; \
		echo "write userland/test_syscompat.elf bin/test_syscompat"; \
		echo "rm bin/test_futex_pi"; \
		echo "write userland/test_futex_pi.elf bin/test_futex_pi"; \
		echo "rm bin/test_unix_sockets"; \
		echo "write userland/test_unix_sockets.elf bin/test_unix_sockets"; \
		echo "rm bin/test_tmpfile"; \
		echo "write userland/test_tmpfile.elf bin/test_tmpfile"; \
		echo "rm bin/test_kpi_dmabuf"; \
		echo "write userland/test_kpi_dmabuf.elf bin/test_kpi_dmabuf"; \
		echo "rm bin/test_kpi_drm"; \
		echo "write userland/test_kpi_drm.elf bin/test_kpi_drm"; \
		echo "rm bin/test_kpi_bochs"; \
		echo "write userland/test_kpi_bochs.elf bin/test_kpi_bochs"; \
		echo "rm bin/test_kpi_amdgpu"; \
		echo "write userland/test_kpi_amdgpu.elf bin/test_kpi_amdgpu"; \
		echo "rm bin/test_kpi_radeonsi"; \
		echo "write userland/test_kpi_radeonsi.elf bin/test_kpi_radeonsi"; \
		echo "rm bin/test_child_notify"; \
		echo "write userland/test_child_notify.elf bin/test_child_notify"; \
		echo "rm bin/test_pty_master"; \
		echo "write userland/test_pty_master.elf bin/test_pty_master"; \
		echo "rm bin/test_syscall_speed"; \
		echo "write userland/test_syscall_speed.elf bin/test_syscall_speed"; \
		echo "rm bin/test_mm_speed"; \
		echo "write userland/test_mm_speed.elf bin/test_mm_speed"; \
		echo "rm bin/test_journal_speed"; \
		echo "write userland/test_journal_speed.elf bin/test_journal_speed"; \
		echo "rm bin/test_syscall_cpu"; \
		echo "write userland/test_syscall_cpu.elf bin/test_syscall_cpu"; \
		echo "rm bin/test_syscall_memory"; \
		echo "write userland/test_syscall_memory.elf bin/test_syscall_memory"; \
		echo "rm bin/test_blocking_liveness"; \
		echo "write userland/test_blocking_liveness.elf bin/test_blocking_liveness"; \
		echo "rm bin/test_hugepages"; \
		echo "write userland/test_hugepages.elf bin/test_hugepages"; \
		echo "rm bin/test_zero_page"; \
		echo "write userland/test_zero_page.elf bin/test_zero_page"; \
		echo "rm bin/test_heap_corrupt"; \
		echo "write userland/test_heap_corrupt.elf bin/test_heap_corrupt"; \
		echo "rm bin/test_copy_user"; \
		echo "write userland/test_copy_user.elf bin/test_copy_user"; \
		echo "rm bin/test_pcp_pmm"; \
		echo "write userland/test_pcp_pmm.elf bin/test_pcp_pmm"; \
		echo "rm bin/test_ticket_lock"; \
		echo "write userland/test_ticket_lock.elf bin/test_ticket_lock"; \
		echo "rm bin/test_fb_perf"; \
		echo "write userland/test_fb_perf.elf bin/test_fb_perf"; \
		echo "rm bin/test_vdso_bench"; \
		echo "write userland/test_vdso_bench.elf bin/test_vdso_bench"; \
		echo "rm bin/test_lazy_fpu"; \
		echo "write userland/test_lazy_fpu.elf bin/test_lazy_fpu"; \
		echo "rm bin/test_elf32"; \
		echo "write userland/test_elf32.elf bin/test_elf32"; \
		echo "rm bin/test_heap_smp"; \
		echo "write userland/test_heap_smp.elf bin/test_heap_smp"; \
		echo "rm bin/test_dcache"; \
		echo "write userland/test_dcache.elf bin/test_dcache"; \
		echo "rm bin/test_uaccess_bench"; \
		echo "write userland/test_uaccess_bench.elf bin/test_uaccess_bench"; \
		echo "rm bin/test_watchdog"; \
		echo "write userland/test_watchdog.elf bin/test_watchdog"; \
		echo "rm bin/test_readahead"; \
		echo "write userland/test_readahead.elf bin/test_readahead"; \
		echo "rm bin/proc_bench"; \
		echo "rm bin/avory_bench"; \
		echo "write userland/avory_bench.elf bin/avory_bench"; \
		echo "rm bin/bench_desktop"; \
		echo "write userland/bench_desktop.elf bin/bench_desktop"; \
		echo "rm bin/bench_launch"; \
		echo "write userland/bench_launch.elf bin/bench_launch"; \
		echo "rm bin/bench_cpuusage"; \
		echo "write userland/bench_cpuusage.elf bin/bench_cpuusage"; \
		if [ -f userland/bench_compat.exe ]; then \
			echo "rm bin/bench_compat.exe"; \
			echo "write userland/bench_compat.exe bin/bench_compat.exe"; \
		fi; \
		echo "rm bin/bench_cpu"; \
		echo "write userland/bench_cpu.elf bin/bench_cpu"; \
		echo "rm bin/bench_iterations"; \
		echo "write userland/bench_iterations.elf bin/bench_iterations"; \
		echo "rm bin/bench_fork"; \
		echo "write userland/bench_fork.elf bin/bench_fork"; \
		echo "rm bin/bench_vfs"; \
		echo "write userland/bench_vfs.elf bin/bench_vfs"; \
		echo "rm bin/radeonsi_vram_leak.elf"; \
		echo "write userland/radeonsi_vram_leak.elf bin/radeonsi_vram_leak.elf"; \
		echo "write userland/proc_bench.elf bin/proc_bench"; \
		echo "rm bin/fault_mon"; \
		echo "write userland/fault_mon.elf bin/fault_mon"; \
	} | debugfs -w ./part.img >/dev/null 2>&1 || true






	rm -f /tmp/avoryos_hello.txt /tmp/avoryos_readme.txt
	# The *.a trim (populate-ext2-dir.sh) is overridden for targeted trees
	# below: an in-image gcc link needs usr/include, the gcc static libs
	# (libgcc.a/libstdc++.a have no dynamic counterpart) and glibc's
	# *_nonshared.a archives, which /usr/lib/libc.so's ld script GROUPs in.
	@if [ -d build/arch/rootfs ]; then \
		mkdir -p build/arch/rootfs/lib/firmware; \
		cp -f build/test_fw.bin build/arch/rootfs/lib/firmware/test_fw.bin; \
		if [ -d build/firmware/lib/firmware ]; then \
			cp -a build/firmware/lib/firmware/. build/arch/rootfs/lib/firmware/; \
			NOUVEAU_CHIPS='$(NOUVEAU_CHIPS)' bash scripts/prune-nvidia-firmware.sh build/arch/rootfs/lib/firmware; \
			python3 scripts/dedup-firmware.py build/arch/rootfs/lib/firmware; \
		fi; \
	fi
	@if [ -d build/arch/rootfs ]; then \
		set -e; \
		echo "Populating Arch Linux rootfs into disk image..."; \
		mkdir -p build/arch/rootfs/etc/X11/xorg.conf.d; \
		mkdir -p build/arch/rootfs/usr/share/avory-xorg; \
		install -m 0644 config/xorg/10-modesetting.conf build/arch/rootfs/usr/share/avory-xorg/10-modesetting-amdgpu.conf; \
		install -m 0644 config/xorg/10-native.conf build/arch/rootfs/usr/share/avory-xorg/10-modesetting-native.conf; \
		install -m 0644 config/xorg/10-virgl.conf build/arch/rootfs/usr/share/avory-xorg/10-modesetting-virgl.conf; \
		install -m 0644 $(XORG_CONFIG) build/arch/rootfs/etc/X11/xorg.conf.d/10-modesetting.conf; \
		install -m 0755 config/xorg/avory-xorg-profile.sh build/arch/rootfs/usr/bin/avory-xorg-profile; \
		install -m 0755 config/xorg/avory-nouveau-xorg.sh build/arch/rootfs/usr/bin/avory-nouveau-xorg; \
		install -m 0644 config/xorg/10-nouveau.conf build/arch/rootfs/usr/share/avory-xorg/10-modesetting-nouveau.conf; \
		install -m 0755 config/xorg/avory-prime-display.sh build/arch/rootfs/usr/bin/avory-prime-display; \
		if [ -f build/arch/rootfs/sbin/avory-early-init ]; then \
			grep -q 'avory-xorg-profile' build/arch/rootfs/sbin/avory-early-init || \
				echo '/usr/bin/avory-xorg-profile 2>/dev/null || true' >> build/arch/rootfs/sbin/avory-early-init; \
		else \
			{ echo '#!/bin/sh'; echo '/usr/bin/avory-xorg-profile 2>/dev/null || true'; } > build/arch/rootfs/sbin/avory-early-init; \
			chmod +x build/arch/rootfs/sbin/avory-early-init; \
		fi; \
		mkdir -p build/arch/rootfs/etc/X11/xinit/xinitrc.d build/arch/rootfs/etc/profile.d; \
		install -m 0755 config/xorg/44-nouveau-env.sh build/arch/rootfs/etc/X11/xinit/xinitrc.d/44-nouveau-env.sh; \
		install -m 0644 config/xorg/44-nouveau-env.sh build/arch/rootfs/etc/profile.d/avory-nouveau.sh; \
		install -m 0755 config/xorg/45-prime-output.sh build/arch/rootfs/etc/X11/xinit/xinitrc.d/45-prime-output.sh; \
		mkdir -p build/arch/rootfs/etc/sddm.conf.d; \
		install -m 0644 config/xorg/20-output.conf build/arch/rootfs/etc/sddm.conf.d/20-output.conf; \
		install -m 0644 config/sddm/10-theme.conf build/arch/rootfs/etc/sddm.conf.d/10-theme.conf; \
		if [ -f build/arch/rootfs/etc/sddm.conf ]; then \
			sed -i 's|^DisplayCommand=.*$$|DisplayCommand=/usr/bin/avory-prime-display|' build/arch/rootfs/etc/sddm.conf; \
		fi; \
		install -D -m 0755 config/init/rcS build/arch/rootfs/etc/init.d/rcS; \
		install -D -m 0644 config/init/inittab build/arch/rootfs/etc/inittab; \
		[ -f build/arch/rootfs/var/lib/avoryos/uname-linux ] || install -D -m 0644 config/init/uname-linux build/arch/rootfs/var/lib/avoryos/uname-linux; \
		install -m 0755 config/weston/avory-weston-session.sh build/arch/rootfs/usr/bin/avory-weston-session; \
		install -m 0644 config/weston/weston.desktop build/arch/rootfs/usr/share/wayland-sessions/weston.desktop; \
		[ -f userland/axon.elf ] && install -D -m 0755 userland/axon.elf build/arch/rootfs/usr/bin/axon || true; \
		[ -f build/axon-src/axon.conf ] && install -D -m 0644 build/axon-src/axon.conf build/arch/rootfs/etc/axon/axon.conf || true; \
		./scripts/configure-accounts.sh build/arch/rootfs; \
		rm -rf build/arch/rootfs/var/lib/pacman/local/ascension-kernel-*; \
		bash scripts/configure-pacman.sh build/arch/rootfs; \
		mkdir -p build/arch/rootfs/var/lib/pacman/local; \
		[ -f build/arch/rootfs/var/lib/pacman/local/ALPM_DB_VERSION ] || printf '9\n' > build/arch/rootfs/var/lib/pacman/local/ALPM_DB_VERSION; \
		_ktag=$$(awk '{print $$2; exit}' build/kernel-build-tag 2>/dev/null || true); \
		[ -n "$$_ktag" ] || _ktag=0; \
		_kver="$(subst -,.,$(BUILD_VERSION)).0.$$_ktag-1"; \
		_kdate=$$(date +%s); \
		mkdir -p "build/arch/rootfs/var/lib/pacman/local/ascension-kernel-$$_kver"; \
		printf '%%NAME%%\nascension-kernel\n\n%%VERSION%%\n%s\n\n%%DESC%%\nAvoryOS Ascension kernel image\n\n%%ARCH%%\nx86_64\n\n%%INSTALLDATE%%\n%s\n\n%%REASON%%\n0\n\n' "$$_kver" "$$_kdate" > "build/arch/rootfs/var/lib/pacman/local/ascension-kernel-$$_kver/desc"; \
		printf '%%FILES%%\n' > "build/arch/rootfs/var/lib/pacman/local/ascension-kernel-$$_kver/files"; \
		./scripts/populate-ext2-dir.sh ./part.img build/arch/rootfs /; \
		EXCLUDE_IMAGE_STATIC="" ./scripts/populate-ext2-dir.sh ./part.img build/arch/rootfs/usr/include usr/include; \
		EXCLUDE_IMAGE_STATIC="" ./scripts/populate-ext2-dir.sh ./part.img build/arch/rootfs/usr/lib/gcc/x86_64-pc-linux-gnu usr/lib/gcc/x86_64-pc-linux-gnu; \
		mkdir -p build/image-toolchain/usr/lib; \
		cp -a build/arch/rootfs/usr/lib/*_nonshared.a build/image-toolchain/usr/lib/ 2>/dev/null || true; \
		EXCLUDE_IMAGE_STATIC="" ./scripts/populate-ext2-dir.sh ./part.img build/image-toolchain /; \
	fi
	@python3 scripts/image-runtime.py ./part.img build/arch/rootfs \
		/usr/lib/libc.so.6 /usr/lib/ld-linux-x86-64.so.2
	# The Arch rootfs may still carry a stale bin/startx.sh; drop any copies
	# of the retired direct-boot scripts and restore the AvoryOS-owned files
	# after the overlay, otherwise XFCE runs startxfce4 and opens its
	# failsafe-session error dialog.
	@{ \
		echo "cd /"; \
		echo "rm bin/startx.sh"; \
		echo "rm bin/startw.sh"; \
		echo "rm bin/drm-pick.sh"; \
		echo "rm bin/drm-identify"; \
		echo "rm etc/profile.d/avory-drm.sh"; \
		echo "write initrd/avory-drm.sh etc/profile.d/avory-drm.sh"; \
		echo "mkdir etc/xdg/plasma-workspace"; \
		echo "mkdir etc/xdg/plasma-workspace/env"; \
		echo "rm etc/xdg/plasma-workspace/env/avory-drm.sh"; \
		echo "write initrd/avory-drm.sh etc/xdg/plasma-workspace/env/avory-drm.sh"; \
		echo "set_inode_field etc/xdg/plasma-workspace/env/avory-drm.sh mode 0100644"; \
		echo "rm etc/weston.ini"; \
		echo "write initrd/weston.ini etc/weston.ini"; \
		echo "set_inode_field etc/profile.d/avory-drm.sh mode 0100644"; \
		echo "set_inode_field var/lib/sddm mode 040775"; \
		_sddm_u=$$(awk -F: '/^sddm:/{print $$3; exit}' build/arch/rootfs/etc/passwd 2>/dev/null); \
		_sddm_g=$$(awk -F: '/^sddm:/{print $$3; exit}' build/arch/rootfs/etc/group 2>/dev/null); \
		[ -n "$$_sddm_u" ] || _sddm_u=642; \
		[ -n "$$_sddm_g" ] || _sddm_g=642; \
		echo "set_inode_field var/lib/sddm uid $$_sddm_u"; \
		echo "set_inode_field var/lib/sddm gid $$_sddm_g"; \
		echo "set_inode_field var/lib/sddm/.config mode 040775"; \
		echo "set_inode_field var/lib/sddm/.config uid $$_sddm_u"; \
		echo "set_inode_field var/lib/sddm/.config gid $$_sddm_g"; \
		echo "set_inode_field var/lib/sddm/.config/sddm-greeter-qt6rc mode 0100664"; \
		echo "set_inode_field var/lib/sddm/.config/sddm-greeter-qt6rc uid $$_sddm_u"; \
		echo "set_inode_field var/lib/sddm/.config/sddm-greeter-qt6rc gid $$_sddm_g"; \
		echo "set_inode_field var/lib/sddm/.config/sddm-greeter-qt5rc mode 0100664"; \
		echo "set_inode_field var/lib/sddm/.config/sddm-greeter-qt5rc uid $$_sddm_u"; \
		echo "set_inode_field var/lib/sddm/.config/sddm-greeter-qt5rc gid $$_sddm_g"; \
		echo "set_inode_field usr/libexec/dbus-daemon-launch-helper mode 0104755"; \
		echo "set_inode_field usr/libexec/dbus-daemon-launch-helper uid 0"; \
		echo "set_inode_field usr/libexec/dbus-daemon-launch-helper gid 86"; \
	} | debugfs -w ./part.img >/dev/null 2>&1 || true
	@echo "Installing Quake II into disk image..."
	@./scripts/populate-ext2-dir.sh ./part.img userland/quake2 opt/quake2
	@{ \
		echo "cd /"; \
		echo "mkdir usr"; \
		echo "mkdir usr/bin"; \
		echo "rm usr/bin/quake2"; \
		echo "write userland/quake2/quake2 usr/bin/quake2"; \
		echo "set_inode_field usr/bin/quake2 mode 0100755"; \
	} | debugfs -w ./part.img >/dev/null 2>&1 || true
	@echo "Installing staged glibc into /lib and /lib64 (no symlinks)..."
	@# The guest kernel does not resolve the usrmerge symlinks for the
	@# interpreter path (/lib64/ld-linux... -> usr/lib/...): with /lib64 as
	@# a symlink, exec of /bin/sh fails with
	@#   ELF load failed: File not found: /lib64/ld-linux-x86-64.so.2
	@# while a real /lib64 dir with a mismatched older glibc loads but
	@# then fails every dynamic binary with
	@#   undefined symbol: __pointer_chk_guard, version GLIBC_PRIVATE
	@# (Axon's glibc is 2.44: libc UNDs it, ld.so defines it; older glibc does not).
	@# So keep /lib and /lib64 as real dirs holding the staged runtime libs
	@# as /usr/lib. No version skew, no symlink dependency.
	@{ \
		echo "cd /"; \
		echo "rm lib"; \
		echo "rm lib64"; \
		echo "rmdir lib"; \
		echo "rmdir lib64"; \
		echo "rm_rf lib"; \
		echo "rm_rf lib64"; \
		echo "mkdir lib"; \
		echo "mkdir lib64"; \
	} | debugfs -w ./part.img >/dev/null 2>&1 || true
	@python3 scripts/image-runtime.py ./part.img build/arch/rootfs --copy-compat
	@bash scripts/image-firmware-install.sh ./part.img
	@echo "Applying AvoryOS image defaults..."
	@bash scripts/configure-image-root.sh ./part.img build/arch/rootfs
	@bash scripts/verify-desktop-image.sh ./part.img
	@if [ -f userland/winoptions ] && [ -f userland/icewm-menu ]; then \
		echo "Installing IceWM configuration into disk image..."; \
		{ echo "mkdir etc/icewm"; \
		  echo "rm etc/icewm/winoptions"; \
		  echo "write userland/winoptions etc/icewm/winoptions"; \
		  echo "rm etc/icewm/menu"; \
		  echo "write userland/icewm-menu etc/icewm/menu"; \
		} | debugfs -w ./part.img >/dev/null 2>&1 || true; \
	fi
	@echo "Fixing executable modes for directly injected launchers..."
	@{ \
		echo "set_inode_field bin/avory_bench mode 0100755"; \
		echo "set_inode_field bin/bench_desktop mode 0100755"; \
		echo "set_inode_field bin/bench_launch mode 0100755"; \
		echo "set_inode_field bin/bench_cpuusage mode 0100755"; \
		if [ -f userland/bench_compat.exe ]; then echo "set_inode_field bin/bench_compat.exe mode 0100755"; fi; \
		echo "set_inode_field bin/bench_cpu mode 0100755"; \
		echo "set_inode_field bin/bench_iterations mode 0100755"; \
		echo "set_inode_field bin/bench_fork mode 0100755"; \
		echo "set_inode_field bin/bench_vfs mode 0100755"; \
		echo "set_inode_field bin/avory-login mode 0100755"; \
		echo "set_inode_field bin/avory-installer mode 0100755"; \
		echo "set_inode_field usr/sbin/avory-installer mode 0100755"; \
		echo "set_inode_field usr/bin/axon mode 0100755"; \
		echo "set_inode_field bin/test_cred mode 0100755"; \
		echo "set_inode_field bin/test_accounts mode 0100755"; \
		echo "set_inode_field bin/test_hugepages mode 0100755"; \
		echo "set_inode_field bin/test_zero_page mode 0100755"; \
		echo "set_inode_field bin/test_heap_corrupt mode 0100755"; \
		echo "set_inode_field bin/test_copy_user mode 0100755"; \
		echo "set_inode_field bin/test_pcp_pmm mode 0100755"; \
		echo "set_inode_field bin/test_ticket_lock mode 0100755"; \
		echo "set_inode_field bin/test_fb_perf mode 0100755"; \
		echo "set_inode_field bin/test_vdso_bench mode 0100755"; \
		echo "set_inode_field bin/test_lazy_fpu mode 0100755"; \
		echo "set_inode_field bin/test_elf32 mode 0100755"; \
		echo "set_inode_field bin/test_heap_smp mode 0100755"; \
		echo "set_inode_field bin/test_dcache mode 0100755"; \
		echo "set_inode_field bin/test_tmpfile mode 0100755"; \
		echo "set_inode_field bin/test_kpi_dmabuf mode 0100755"; \
		echo "set_inode_field bin/test_kpi_drm mode 0100755"; \
		echo "set_inode_field bin/test_kpi_bochs mode 0100755"; \
		echo "set_inode_field bin/test_kpi_amdgpu mode 0100755"; \
		echo "set_inode_field bin/test_kpi_radeonsi mode 0100755"; \
		echo "set_inode_field bin/radeonsi_vram_leak.elf mode 0100755"; \
		echo "set_inode_field bin/test_child_notify mode 0100755"; \
		echo "set_inode_field bin/test_pty_master mode 0100755"; \
		echo "set_inode_field bin/test_uaccess_bench mode 0100755"; \
		echo "set_inode_field bin/test_mm_speed mode 0100755"; \
		echo "set_inode_field bin/test_journal_speed mode 0100755"; \
		echo "set_inode_field bin/test_readahead mode 0100755"; \
		echo "set_inode_field etc/X11/xinit/xserverrc mode 0100755"; \
		echo "set_inode_field etc/X11/xinit/xinitrc mode 0100755"; \
		echo "set_inode_field etc/xdg/xfce4/xinitrc mode 0100755"; \
		echo "set_inode_field usr/lib/dbus-daemon-launch-helper mode 0104755"; \
		echo "set_inode_field home/avory uid 1000"; \
		echo "set_inode_field home/avory gid 1000"; \
		echo "set_inode_field .config mode 040777"; \
		echo "set_inode_field .cache mode 040777"; \
	} | debugfs -w ./part.img >/dev/null 2>&1 || true

	@echo "Finalizing partition image..."
	@set -e; if [ -L ./part.img ]; then \
		loop=$$(readlink ./part.img); \
		rm -f ./part.img; \
		losetup -d "$$loop"; \
		if [ "$(DISK_CACHE)" = 1 ]; then \
			python3 scripts/incremental-disk-apps.py --cache-from-disk \
				--disk disk.img --partition-cache $(DISK_PARTITION_CACHE); \
		fi; \
	else \
		python3 scripts/incremental-disk-apps.py --install-partition ./part.img --disk disk.img; \
		if [ "$(DISK_CACHE)" = 1 ]; then \
			mkdir -p $(dir $(DISK_PARTITION_CACHE)); \
			mv -f ./part.img $(DISK_PARTITION_CACHE); \
		else \
			rm -f ./part.img; \
		fi; \
	fi
	@touch disk.img
	@echo "Saving incremental app manifest..."
	@python3 scripts/incremental-disk-apps.py --snapshot \
		--disk disk.img --partition-cache $(DISK_PARTITION_CACHE) \
		--manifest $(DISK_APP_MANIFEST) --makefile scripts/make/disk-image.mk \
		--apps $(USERLAND_DISK_APPS)
	@if [ "$(DISK_CACHE)" = 1 ]; then \
		python3 scripts/disk-build-cache.py save $(DISK_CACHE_ARGS); \
	fi
	@echo "Disk image ready."
endif
else
disk.img:
	@set -e; cache=$(DISK_PARTITION_CACHE); \
	if [ "$(DISK_CACHE)" != 1 ]; then \
		temp=$$(mktemp -d "$(dir $(DISK_APP_MANIFEST))disk-update.XXXXXX"); \
		trap 'rm -rf -- "$$temp"' EXIT; \
		trap 'exit 1' HUP INT TERM; \
		cache="$$temp/partition.img"; \
		python3 scripts/incremental-disk-apps.py --cache-from-disk \
			--disk disk.img --partition-cache "$$cache"; \
	fi; \
	python3 scripts/incremental-disk-apps.py --update \
		--disk disk.img --partition-cache "$$cache" \
		--manifest $(DISK_APP_MANIFEST) --makefile scripts/make/disk-image.mk \
		--apps $(USERLAND_DISK_APPS)
endif
