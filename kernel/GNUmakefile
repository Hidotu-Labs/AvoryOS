.SUFFIXES:

override OUTPUT := kernel

ARCH := x86_64

# Release identity is supplied by the repository's top-level make invocation.
BUILD_NAME ?= Ascension
BUILD_VERSION ?= 3.1.0
BUILD_TAG ?= dev

BUILD_ID_CPPFLAGS := -DAVORY_BUILD_NAME='"$(BUILD_NAME)"' \
	-DAVORY_BUILD_VERSION='"$(BUILD_VERSION)"' \
	-DAVORY_BUILD_TAG='"$(BUILD_TAG)"'


ifeq ($(ARCH),aarch64)
override CPPFLAGS += $(BUILD_ID_CPPFLAGS)
include src/arch/aarch64/GNUmakefile
else
PREFIX := /usr/local

ifeq ($(filter $(ARCH),aarch64 loongarch64 riscv64 x86_64),)
    $(error Architecture $(ARCH) not supported)
endif

TOOLCHAIN :=
TOOLCHAIN_PREFIX :=
ifneq ($(TOOLCHAIN),)
    ifeq ($(TOOLCHAIN_PREFIX),)
        TOOLCHAIN_PREFIX := $(TOOLCHAIN)-
    endif
endif

ifneq ($(TOOLCHAIN_PREFIX),)
    CC := $(TOOLCHAIN_PREFIX)gcc
else
    CC := cc
endif

LD := $(TOOLCHAIN_PREFIX)ld

ifeq ($(TOOLCHAIN),llvm)
    CC := clang
    LD := ld.lld
endif

# Reuse compiler outputs across incremental and repeated builds. Set CCACHE=
# to disable it, or CCACHE=/path/to/ccache to select a specific executable.
CCACHE ?= $(shell command -v ccache 2>/dev/null)
ifneq ($(strip $(CCACHE)),)
    override CC := $(CCACHE) $(CC)
endif

CFLAGS := -g -O2 -pipe

# Keep normal builds readable; use make V=1 to print full compiler commands.
V ?= 0
ifeq ($(V),1)
Q :=
CARGO_QUIET :=
WARNING_FLAGS :=
RUST_WARNING_FLAGS :=
else
Q := @
CARGO_QUIET := --quiet
WARNING_FLAGS := -w
RUST_WARNING_FLAGS := -Awarnings
endif

# Syscall tracing.
#
#   make SYSCALL_LOG=1         every syscall of every process (very noisy)
#   make SYSCALL_LOG=browser   only the badwolf/WebKit/bwrap process tree
#   make SYSCALL_LOG=sddm      only the sddm/Xorg/greeter process tree
#
# The filtered modes mark a task when it execs a matching path and inherit
# the mark through fork/clone; they also log syscall errors and every open()
# path (see kernel/src/syscalls/syscall.c).
ifeq ($(SYSCALL_LOG),1)
override CPPFLAGS += -DSYSCALL_LOG=1
else ifeq ($(SYSCALL_LOG),browser)
override CPPFLAGS += -DSYSCALL_LOG=2
else ifeq ($(SYSCALL_LOG),sddm)
override CPPFLAGS += -DSYSCALL_LOG=3
endif

# /proc/klog ring buffer size, in KiB (default 256).  Browser syscall traces
# produce megabytes, so a tracing boot usually wants a larger ring:
#   make SYSCALL_LOG=browser KLOG_RING_KB=8192
ifneq ($(KLOG_RING_KB),)
override CPPFLAGS += -DKLOG_RING_KB=$(KLOG_RING_KB)
endif

# Diagnostics knobs.
#
# The hang/deadlock detector in kernel/src/lock/lockdiag.c is armed by default:
# its cost is a couple of stores per timer tick and a few relaxed atomics per
# futex operation, and the point of it is that a normal build left running an
# XFCE session produces a report instead of a silent serial line.
#
#   make LOCKDIAG=0           compile the detector out entirely
#   make LOCKDIAG_OWNER=1     also record every spinlock each CPU holds, and
#                             where it took it from.  This adds a store plus a
#                             shadow-stack push to every spinlock in the kernel
#                             (slab allocator included), so it is a rebuild for
#                             chasing a specific hang rather than a default.
#   make LOCKDIAG_HUNG_MS=2000  notice a stopped core sooner
#   make LOCKDIAG_STUCK_MS=30000  enumerate futex waiters periodically.  Off by
#                             default: idle worker pools (tumblerd's, xfdesktop's)
#                             park in FUTEX_WAIT forever on a healthy desktop, and
#                             from the kernel that is indistinguishable from a
#                             lost wakeup, so the periodic lines were noise.  Long
#                             parks are still listed inside a real hang report.
#   make LOCKDIAG_SELFTEST=1  render one full report at boot on a healthy machine
ifeq ($(LOCKDIAG),1)
override CPPFLAGS += -DLOCKDIAG=1
else ifeq ($(LOCKDIAG),0)
override CPPFLAGS += -DLOCKDIAG=0
endif

ifeq ($(LOCKDIAG_OWNER),1)
override CPPFLAGS += -DLOCKDIAG_OWNER=1
endif

ifneq ($(LOCKDIAG_HUNG_MS),)
override CPPFLAGS += -DLOCKDIAG_HUNG_CPU_MS=$(LOCKDIAG_HUNG_MS)ULL
endif

ifneq ($(LOCKDIAG_STUCK_MS),)
override CPPFLAGS += -DLOCKDIAG_STUCK_TASK_MS=$(LOCKDIAG_STUCK_MS)ULL
endif

# Renders one full hang report at boot on a healthy machine, so the report code
# is exercised somewhere other than during a real hang.
ifeq ($(LOCKDIAG_SELFTEST),1)
override CPPFLAGS += -DLOCKDIAG_SELFTEST=1
endif

# NVMe controller self-tests at boot (disable/enable/Identify cycles).  Used by
# scripts/nvme/nvme-stress.sh; a normal build compiles them out.
#
#   make NVME_SELFTEST=1                    50 cycles (default)
#   make NVME_SELFTEST=1 NVME_SELFTEST_CYCLES=1000
#   make NVME_SELFTEST=1 NVME_SELFTEST_IDENTIFY_OPS=10000
ifeq ($(NVME_SELFTEST),1)
override CPPFLAGS += -DNVME_SELFTEST=1
ifneq ($(NVME_SELFTEST_CYCLES),)
override CPPFLAGS += -DNVME_SELFTEST_CYCLES=$(NVME_SELFTEST_CYCLES)
endif
ifneq ($(NVME_SELFTEST_IDENTIFY_OPS),)
override CPPFLAGS += -DNVME_SELFTEST_IDENTIFY_OPS=$(NVME_SELFTEST_IDENTIFY_OPS)
endif
ifeq ($(NVME_SELFTEST_FAULT_TIMEOUT),1)
override CPPFLAGS += -DNVME_SELFTEST_FAULT_TIMEOUT=1
ifneq ($(NVME_SELFTEST_FAULT_INDEX),)
override CPPFLAGS += -DNVME_SELFTEST_FAULT_INDEX=$(NVME_SELFTEST_FAULT_INDEX)u
endif
endif
endif

# USB HID mouse parser self-test.  Parses built-in report descriptors
# (boot / gaming / touchpad layouts) and decodes sample reports through the
# same code path the interrupt handlers use.  A normal build compiles it out.
#
#   make USB_MOUSE_SELFTEST=1
ifeq ($(USB_MOUSE_SELFTEST),1)
override CPPFLAGS += -DUSB_MOUSE_SELFTEST=1
endif

# USB Audio UAC1 configuration parser regression (captured QEMU usb-audio
# descriptor plus malformed and unsupported endpoint cases).
ifeq ($(USB_AUDIO_SELFTEST),1)
override CPPFLAGS += -DUSB_AUDIO_SELFTEST=1
endif

# NVMe completion interrupt knobs (Phase 4).  The driver falls back through
# MSI-X -> MSI -> INTx -> polled; these force a lower mode for the stress
# matrix.  NVME_FAULT_DROP_IRQ consumes completions in the handler but delays
# the waiter wakeup, exercising the scheduler-tick fallback.
# make TSC_AUTO_DUMP=1 prints the exec/fork/vfork TSC probe tables during boot
# (prctl(0x50544344) dumps them on demand either way).
ifeq ($(TSC_AUTO_DUMP),1)
override CPPFLAGS += -DTSC_AUTO_DUMP=1
endif
ifeq ($(NVME_NOIRQ),1)
override CPPFLAGS += -DNVME_NOIRQ=1
endif
ifeq ($(NVME_DISABLE_MSIX),1)
override CPPFLAGS += -DNVME_DISABLE_MSIX=1
endif
ifeq ($(NVME_DISABLE_MSI),1)
override CPPFLAGS += -DNVME_DISABLE_MSI=1
endif
ifeq ($(NVME_FAULT_DROP_IRQ),1)
override CPPFLAGS += -DNVME_FAULT_DROP_IRQ=1
endif

# NVMe Phase 5 knobs.
#   NVME_SELFTEST_DATA=1     allow the destructive 4Kn/multi-NS/recovery
#                            self-tests (scratch media only)
#   NVME_FUA=1               issue every block write with FUA
#   NVME_RESET_RECOVERY=1    reset + retry an I/O command after a timeout
#   NVME_BATCH_IO=0          disable the pipelined block-I/O path
#   NVME_BATCH_IO=1          advertise block read_batch/write_batch ops so a
#                            single submitter can pipeline up to
#                            NVME_BATCH_WAVE_MAX commands per wait
NVME_BATCH_IO ?= 1
ifeq ($(NVME_SELFTEST_DATA),1)
override CPPFLAGS += -DNVME_SELFTEST_DATA=1
endif
ifeq ($(NVME_FUA),1)
override CPPFLAGS += -DNVME_FUA=1
endif
ifeq ($(NVME_RESET_RECOVERY),1)
override CPPFLAGS += -DNVME_RESET_RECOVERY=1
endif
ifeq ($(NVME_BATCH_IO),1)
override CPPFLAGS += -DNVME_BATCH_IO=1
endif

# Scheduler policy backend selector: pulse (default) | eevdf
SCHED_POLICY_BACKEND ?= pulse
ifeq ($(filter $(SCHED_POLICY_BACKEND),eevdf pulse),)
$(error Invalid SCHED_POLICY_BACKEND='$(SCHED_POLICY_BACKEND)' (expected eevdf or pulse))
endif
ifeq ($(SCHED_POLICY_BACKEND),pulse)
override CPPFLAGS += -DSCHED_POLICY_BACKEND_PULSE=1
else
override CPPFLAGS += -DSCHED_POLICY_BACKEND_EEVDF=1
endif

# PULSE runqueue backend selector: vane (default, V7 intrusive) | rbtree | bucket
PULSE_RQ_BACKEND ?= vane
ifeq ($(filter $(PULSE_RQ_BACKEND),rbtree bucket vane),)
$(error Invalid PULSE_RQ_BACKEND='$(PULSE_RQ_BACKEND)' (expected rbtree, bucket or vane))
endif
ifeq ($(PULSE_RQ_BACKEND),bucket)
override CPPFLAGS += -DPULSE_RQ_BACKEND_BUCKET=1
else ifeq ($(PULSE_RQ_BACKEND),vane)
override CPPFLAGS += -DPULSE_RQ_BACKEND_VANE=1
else
override CPPFLAGS += -DPULSE_RQ_BACKEND_RBTREE=1
endif
# Optional VANE front-buffer capacity (default 16 in pulse.h; must be a
# power of two for the circular front, and there is no task-count limit).
ifneq ($(PULSE_VANE_FRONT_CAP),)
override CPPFLAGS += -DPULSE_VANE_FRONT_CAP=$(PULSE_VANE_FRONT_CAP)U
endif
# VANE tree (lib/vane_tree.h intrusive front) is the vane-backend
# runqueue core.  Shipped configuration when PULSE_RQ_BACKEND=vane:
# 72B runqueue (dual-extrema field cache, front occupancy/hint in
# runqueue tail bytes) + slice32 compact/bitpacked entity (72B) +
# slim48 pulse block + always-inline insert/remove.  A plain
# PULSE_RQ_BACKEND=rbtree build still yields the shipped RB-opt
# (96B rq / 104B entity) as the fallback.
ifeq ($(PULSE_RQ_BACKEND),vane)
PULSE_ENTITY_SLICE32 ?= 1
PULSE_RQ_SLIM48 ?= 1
PULSE_ENTITY_COMPACT ?= 1
PULSE_ENTITY_BITPACK ?= 1
endif
ifeq ($(PULSE_ENTITY_COMPACT),1)
override CPPFLAGS += -DPULSE_ENTITY_COMPACT=1
endif
ifeq ($(PULSE_ENTITY_BITPACK),1)
override CPPFLAGS += -DPULSE_ENTITY_BITPACK=1
endif
ifeq ($(PULSE_ENTITY_SLICE32),1)
override CPPFLAGS += -DPULSE_ENTITY_SLICE32=1
endif
ifeq ($(PULSE_RQ_SLIM),1)
override CPPFLAGS += -DPULSE_RQ_SLIM=1
endif
ifeq ($(PULSE_RQ_SLIM48),1)
override CPPFLAGS += -DPULSE_RQ_SLIM48=1
endif

# PULSE Window lookahead/boost ablation: 1 (default) | 0
PULSE_WINDOW ?= 1
ifeq ($(filter $(PULSE_WINDOW),0 1),)
$(error Invalid PULSE_WINDOW='$(PULSE_WINDOW)' (expected 0 or 1))
endif
override CPPFLAGS += -DPULSE_WINDOW_ENABLED=$(PULSE_WINDOW)

# Sub-millisecond scheduler quantum timer: 0 (default, 1 ms rounding) | 1
SCHED_HRTICK ?= 0
ifeq ($(filter $(SCHED_HRTICK),0 1),)
$(error Invalid SCHED_HRTICK='$(SCHED_HRTICK)' (expected 0 or 1))
endif
override CPPFLAGS += -DSCHED_HRTICK=$(SCHED_HRTICK)

ifeq ($(ARCH),x86_64)
    NASMFLAGS := -g
endif

LDFLAGS :=


override CC_IS_CLANG := $(shell ! $(CC) --version 2>/dev/null | grep -q '^Target: '; echo $$?)

override CFLAGS += \
    -Wall \
    -Wextra \
    -std=gnu11 \
    -nostdinc \
    -ffreestanding \
    -fstack-protector-strong \
    -mstack-protector-guard=tls \
    -mstack-protector-guard-reg=gs \
    -mstack-protector-guard-offset=392 \
    -fno-stack-check \
    -fno-lto \
    -fno-PIC \
    -ffunction-sections \
    -fdata-sections

override CPPFLAGS := \
    -I include \
    -I src \
    -I src/include \
    -I linuxkpi/include \
    -I limine-protocol/include \
    -I uacpi/include \
    -isystem freestnd-c-hdrs/include \
    $(CPPFLAGS) \
    -MMD \
    -MP

# ── Imported Linux sources (Phase 0) ─────────────────────────────────────────
#
# kernel/linux/ holds a pinned upstream Linux subset vendored by
# scripts/linux-import.sh.  The script also writes kernel/linux/Makefile.files,
# which lists the upstream .c files compiled into the kernel; both the tree and
# the fragment are absent until the script has run, and the kernel builds fine
# without them (LINUX_OBJ stays empty).
#
# Imported code gets its own include path order: the real Linux headers win,
# and the legacy stub headers in src/include are deliberately NOT on the path,
# so a missing import fails loudly instead of silently using a stub.
LINUX_OBJ :=
LINUX_CPPFLAGS :=
LINUX_CFLAGS :=
-include linux/Makefile.files
ifneq ($(linux-obj-y),)
    override LINUX_CPPFLAGS := \
        -I linuxkpi/include \
        -I ../build/firmware \
        -I ../build/nouveau/firmware \
        -I ../build/nouveau-618/firmware \
        -I linux/arch/x86/include \
        -I linux/arch/x86/include/generated \
        -I linux/include \
        -I linux/arch/x86/include/uapi \
        -I linux/arch/x86/include/generated/uapi \
        -I linux/include/uapi \
        -I linux/include/generated/uapi \
        -I linux/lib \
        -I limine-protocol/include \
        -isystem freestnd-c-hdrs/include \
        -D__KERNEL__ \
        -DKBUILD_MODNAME='"avoryos"' \
        -DKBUILD_BASENAME='"avoryos"' \
        -include linux/include/linux/compiler-version.h \
        -include linux/include/linux/compiler_types.h \
        -include linux/include/generated/autoconf.h \
        -include linux/include/linux/kconfig.h \
        -DCONFIG_DRM_CLIENT_SETUP=1 \
        $(filter -D%,$(CPPFLAGS)) \
        -MMD \
        -MP
    override LINUX_CFLAGS := \
        -fno-strict-aliasing \
        -fno-common \
        -fshort-wchar \
        -Wno-unused-parameter \
        -Wno-unused-function \
        -Wno-unused-but-set-variable \
        -Wno-sign-compare \
        -Wno-missing-field-initializers
    override CPPFLAGS += -DLINUXKPI_LINUX_IMPORTED=1

    # Phase 6 (amdgpu): generated object list + include paths + per-file flags
    # from the pinned Kbuild fragments (scripts/linux/kbuild-subset.py).
    # KPI_AMDGPU defaults to 1 now that 6a links cleanly; the boot-safety gate
    # (kpi_amdgpu, default 1 since C3 in linuxkpi/src/pci.c) lets amdgpu probe
    # the passed GPU, with `kpi_amdgpu=0` as the C2 revert.  `make KPI_AMDGPU=0`
    # returns to the Phase 5 baseline object set.
    # Makefile.kbuild must be included before LINUX_OBJ is computed (it
    # appends to linux-obj-y) but after LINUX_CPPFLAGS/LINUX_CFLAGS (the
    # generated per-target rules append to them at parse time).
    KPI_AMDGPU ?= 1
    KPI_NOUVEAU ?= 1
    KPI_I915 ?= 1
    ifneq ($(KPI_I915),0)
    ifneq ($(KPI_I915),1)
    $(error KPI_I915 must be exactly 0 or 1)
    endif
    endif
    # Realtek import/build gates are independent and disabled until their
    # compatibility and probe gates have passed. Setting a gate only adds its
    # selected upstream objects; runtime selectors in linuxkpi/src/pci.c decide
    # binding. r8169 passed R3 on RTL8168h and is built by default
    # (`make KPI_R8169=0` drops it); the Wi-Fi gates remain off.
    KPI_R8169 ?= 1
    KPI_RTW89 ?= 0
    KPI_RTW88 ?= 0
    KPI_BROADCOM_WL_DIR ?= $(or $(firstword $(wildcard linux/vendor/broadcom-wl-dkms ../vendor/broadcom-wl-dkms ../build/broadcom-wl-dkms)),linux/vendor/broadcom-wl-dkms)
    KPI_BROADCOM_WL_SRC ?= $(KPI_BROADCOM_WL_DIR)/usr/src/broadcom-wl-6.30.223.271
    KPI_BROADCOM_WL_OBJ ?= $(KPI_BROADCOM_WL_DIR)/usr/lib/broadcom-wl-dkms/wlc_hybrid.o_shipped
    KPI_BROADCOM_WL ?= $(if $(and $(wildcard $(KPI_BROADCOM_WL_SRC)/src/wl/sys/wl_linux.c),$(wildcard $(KPI_BROADCOM_WL_OBJ))),1,0)
    ifneq ($(KPI_R8169),0)
    ifneq ($(KPI_R8169),1)
    $(error KPI_R8169 must be exactly 0 or 1)
    endif
    endif
    ifneq ($(KPI_RTW89),0)
    ifneq ($(KPI_RTW89),1)
    $(error KPI_RTW89 must be exactly 0 or 1)
    endif
    endif
    ifneq ($(KPI_RTW88),0)
    ifneq ($(KPI_RTW88),1)
    $(error KPI_RTW88 must be exactly 0 or 1)
    endif
    endif
    ifneq ($(KPI_BROADCOM_WL),0)
    ifneq ($(KPI_BROADCOM_WL),1)
    $(error KPI_BROADCOM_WL must be exactly 0 or 1)
    endif
    endif
    # Keep parameter namespaces distinct even in a single static kernel.
    obj-$(ARCH)/linux/drivers/gpu/drm/amd/%.c.o: override LINUX_CPPFLAGS += -UKBUILD_MODNAME -DKBUILD_MODNAME='"amdgpu"'
    obj-$(ARCH)/linux/drivers/gpu/drm/nouveau/%.c.o: override LINUX_CPPFLAGS += -UKBUILD_MODNAME -DKBUILD_MODNAME='"nouveau"'
    obj-$(ARCH)/linux/drivers/gpu/drm/drm_print.c.o: override LINUX_CPPFLAGS += -UKBUILD_MODNAME -DKBUILD_MODNAME='"drm"'
    obj-$(ARCH)/linux/drivers/gpu/drm/i915/%.c.o: override LINUX_CPPFLAGS += -UKBUILD_MODNAME -DKBUILD_MODNAME='"i915"' \
        -include linuxkpi/include/linuxkpi/i915_config.h
    obj-$(ARCH)/linux/drivers/gpu/drm/i915/i915_memcpy.c.o: override LINUX_CPPFLAGS += -Isrc
    -include linux/Makefile.kbuild
    ifeq ($(KPI_I915),1)
        linux-obj-y += lib/bsearch.c drivers/gpu/drm/drm_mipi_dsi.c
    endif
    # Fail closed if an opt-in build gate is requested but the generated
    # Kbuild fragment is stale or lacks this target's source/object closure.
    ifeq ($(KPI_R8169),1)
    $(foreach source,drivers/net/ethernet/realtek/r8169_main.c drivers/net/ethernet/realtek/r8169_firmware.c drivers/net/ethernet/realtek/r8169_phy_config.c drivers/net/phy/phy.c drivers/net/phy/phy-c45.c drivers/net/phy/phy-core.c drivers/net/phy/phy_device.c drivers/net/phy/linkmode.c drivers/net/phy/phy_link_topology.c drivers/net/phy/phy_caps.c drivers/net/phy/mdio_bus_provider.c drivers/net/phy/stubs.c drivers/net/phy/mdio_devres.c drivers/net/phy/mdio_bus.c drivers/net/phy/mdio_device.c drivers/net/phy/realtek/realtek_main.c,$(if $(filter $(source),$(linux-obj-y)),,$(error KPI_R8169=1 but $(source) is absent from linux/Makefile.kbuild; rerun scripts/linux-import.sh)))
    endif
    ifeq ($(KPI_RTW89),1)
    $(foreach source,drivers/net/wireless/realtek/rtw89/core.c drivers/net/wireless/realtek/rtw89/pci.c drivers/net/wireless/realtek/rtw89/rtw8852be.c net/wireless/core.c net/mac80211/main.c,$(if $(filter $(source),$(linux-obj-y)),,$(error KPI_RTW89=1 but $(source) is absent from linux/Makefile.kbuild; rerun scripts/linux-import.sh)))
    endif
    ifeq ($(KPI_RTW88),1)
    $(foreach source,drivers/net/wireless/realtek/rtw88/main.c drivers/net/wireless/realtek/rtw88/pci.c drivers/net/wireless/realtek/rtw88/rtw8822c.c drivers/net/wireless/realtek/rtw88/rtw8822ce.c net/wireless/core.c net/mac80211/main.c,$(if $(filter $(source),$(linux-obj-y)),,$(error KPI_RTW88=1 but $(source) is absent from linux/Makefile.kbuild; rerun scripts/linux-import.sh)))
    endif
    ifeq ($(KPI_NOUVEAU),1)
    obj-$(ARCH)/linux/drivers/gpu/drm/nouveau/nouveau_sched.c.o: override LINUX_CPPFLAGS += -Ddma_fence_wait_timeout=linuxkpi_nouveau_bind_wait_timeout
    obj-$(ARCH)/linux/drivers/gpu/drm/nouveau/nouveau_fence.c.o: override LINUX_CPPFLAGS += -Dnouveau_fence_wait=linuxkpi_original_nouveau_fence_wait
    obj-$(ARCH)/linux/drivers/gpu/drm/nouveau/nvkm/engine/device/pci.c.o: override LINUX_CPPFLAGS += -Dnvkm_device_pci_new=linuxkpi_original_nvkm_device_pci_new
    obj-$(ARCH)/linuxkpi/src/nouveau_probe_unwind.c.o: override LINUX_CPPFLAGS += -DAVORYOS_NOUVEAU_COMPAT -Ilinux/drivers/gpu/drm/nouveau/include/nvkm -Ilinux/drivers/gpu/drm/nouveau/include
    obj-$(ARCH)/src/tests/linuxkpi/linux/test_nouveau_firmware_failures.c.o: override LINUX_CPPFLAGS += -DAVORYOS_NOUVEAU_COMPAT -Ilinux/drivers/gpu/drm/nouveau/include/nvkm -Ilinux/drivers/gpu/drm/nouveau/include -Ilinux/drivers/gpu/drm/nouveau/nvkm/subdev/gsp
    obj-$(ARCH)/src/tests/linuxkpi/linux/test_nouveau_arch_firmware.c.o: override LINUX_CPPFLAGS += -DAVORYOS_NOUVEAU_COMPAT -Ilinux/drivers/gpu/drm/nouveau/include/nvkm -Ilinux/drivers/gpu/drm/nouveau/include -Ilinux/drivers/gpu/drm/nouveau/nvkm/subdev/gsp
    endif

    override LINUX_OBJ := \
        $(addprefix obj-$(ARCH)/linux/,$(linux-obj-y:.c=.c.o))
    LINUX_EXTRA_OBJS :=

    ifeq ($(KPI_BROADCOM_WL),1)
    ifeq ($(wildcard $(KPI_BROADCOM_WL_SRC)/src/wl/sys/wl_linux.c),)
    $(error KPI_BROADCOM_WL=1 but $(KPI_BROADCOM_WL_SRC)/src/wl/sys/wl_linux.c is missing; set KPI_BROADCOM_WL_DIR to an extracted broadcom-wl-dkms package)
    endif
    ifeq ($(wildcard $(KPI_BROADCOM_WL_OBJ)),)
    $(error KPI_BROADCOM_WL=1 but $(KPI_BROADCOM_WL_OBJ) is missing; set KPI_BROADCOM_WL_DIR to an extracted broadcom-wl-dkms package)
    endif
    WL_WRAPPER_SRCS := \
        src/shared/linux_osl.c \
        src/wl/sys/wl_linux.c \
        src/wl/sys/wl_cfg80211_hybrid.c
    WL_WRAPPER_OBJS := $(addprefix obj-$(ARCH)/broadcom-wl/,$(WL_WRAPPER_SRCS:.c=.c.o))
    override LINUX_OBJ += $(WL_WRAPPER_OBJS)
    override LINUX_EXTRA_OBJS += $(KPI_BROADCOM_WL_OBJ)
    $(WL_WRAPPER_OBJS): override LINUX_CPPFLAGS += \
        -DLINUXKPI_NET_FRONTEND \
        -DAVORY_WL_DMA32 \
        -DUSE_CFG80211 \
        -UKBUILD_MODNAME -DKBUILD_MODNAME='"wl"' \
        -I$(KPI_BROADCOM_WL_SRC)/src/include \
        -I$(KPI_BROADCOM_WL_SRC)/src/common/include \
        -I$(KPI_BROADCOM_WL_SRC)/src/wl/sys \
        -I$(KPI_BROADCOM_WL_SRC)/src/shared/bcmwifi/include
    $(WL_WRAPPER_OBJS): override LINUX_CFLAGS += -Wno-date-time
    endif

    # AvoryOS-authored LinuxKPI implementations and Linux-API boot tests.
    # Both are compiled only when the Linux tree exists, because they include
    # the real Linux headers.  See the pattern rules below.
    KPI_SRCFILES := $(shell find -L linuxkpi/src -type f -name '*.c' 2>/dev/null | LC_ALL=C sort)
    KPI_OBJ := $(addprefix obj-$(ARCH)/,$(KPI_SRCFILES:.c=.c.o))
    # UUIDs currently serve DisplayPort identifiers only. Do not export a
    # weak implementation of Linux cryptographic get_random_bytes().
    obj-$(ARCH)/linux/lib/uuid.c.o: override LINUX_CPPFLAGS += -Dget_random_bytes=linuxkpi_guid_bytes
    obj-$(ARCH)/linux/drivers/gpu/drm/drm_syncobj.c.o: override LINUX_CPPFLAGS += -Ddrm_syncobj_timeline_wait_ioctl=linuxkpi_original_drm_syncobj_timeline_wait_ioctl
    obj-$(ARCH)/linux/drivers/gpu/drm/drm_drv.c.o: override LINUX_CPPFLAGS += -D__devm_drm_dev_alloc=linuxkpi_original___devm_drm_dev_alloc
    obj-$(ARCH)/linux/drivers/gpu/drm/vkms/vkms_drv.c.o: override LINUX_CPPFLAGS += -include linuxkpi/include/linuxkpi/vkms_gate.h
    # vgem is a test device without a PCI identity. Mesa's DRI_PRIME lookup
    # dereferences a NULL ID tag for such render nodes, so it stays off too.
    obj-$(ARCH)/linux/drivers/gpu/drm/vgem/vgem_drv.c.o: override LINUX_CPPFLAGS += -include linuxkpi/include/linuxkpi/vkms_gate.h
    # Empty-manager eviction in the pinned import reads an undefined result.
    # LinuxKPI supplies the corrected entry point without editing the import.
    obj-$(ARCH)/linux/drivers/gpu/drm/ttm/ttm_resource.c.o: override LINUX_CPPFLAGS += -Dttm_resource_manager_evict_all=linuxkpi_original_ttm_resource_manager_evict_all
    # AvoryOS owns the AMD userspace allocation entry point. Keep the
    # imported implementation pristine and compile it under its bridge name.
    ifeq ($(KPI_AMDGPU),1)
    obj-$(ARCH)/linux/drivers/gpu/drm/amd/amdgpu/amdgpu_gem.c.o: override LINUX_CPPFLAGS += -Damdgpu_gem_create_ioctl=linuxkpi_amdgpu_gem_create_ioctl
    # Release kernel doorbells while the TTM managers still own their BO.
    obj-$(ARCH)/linux/drivers/gpu/drm/amd/amdgpu/amdgpu_ttm.c.o: override LINUX_CPPFLAGS += -Damdgpu_ttm_fini=linuxkpi_original_amdgpu_ttm_fini
    obj-$(ARCH)/linux/drivers/gpu/drm/amd/amdgpu/amdgpu_bios.c.o: override LINUX_CPPFLAGS += -Damdgpu_get_bios=linuxkpi_original_amdgpu_get_bios
    obj-$(ARCH)/linux/drivers/gpu/drm/amd/amdgpu/amdgpu_kms.c.o: override LINUX_CPPFLAGS += -Damdgpu_driver_load_kms=linuxkpi_original_amdgpu_driver_load_kms
    obj-$(ARCH)/linux/drivers/gpu/drm/amd/amdgpu/amdgpu_display.c.o: override LINUX_CPPFLAGS += -Damdgpu_display_supported_domains=linuxkpi_original_amdgpu_display_supported_domains
    obj-$(ARCH)/linux/drivers/gpu/drm/amd/amdgpu/amdgpu_object.c.o: override LINUX_CPPFLAGS += -Damdgpu_bo_pin=linuxkpi_original_amdgpu_bo_pin
    obj-$(ARCH)/linux/drivers/gpu/drm/amd/amdgpu/amdgpu_ib.c.o: override LINUX_CPPFLAGS += -Damdgpu_ib_schedule=linuxkpi_original_amdgpu_ib_schedule
    obj-$(ARCH)/linux/drivers/gpu/drm/amd/amdgpu/amdgpu_device.c.o: override LINUX_CPPFLAGS += -include linuxkpi/include/linuxkpi/amdgpu_init_reset.h
    obj-$(ARCH)/linux/drivers/gpu/drm/amd/amdgpu/amdgpu_gem.c.o: override LINUX_CPPFLAGS += -Damdgpu_gem_va_ioctl=linuxkpi_original_amdgpu_gem_va_ioctl
    obj-$(ARCH)/linux/drivers/gpu/drm/amd/amdgpu/gmc_v10_0.c.o obj-$(ARCH)/linux/drivers/gpu/drm/amd/amdgpu/amdgpu_job.c.o: override LINUX_CPPFLAGS += -Damdgpu_vm_get_task_info=linuxkpi_amdgpu_vm_fault_info -Damdgpu_vm_get_task_info_pasid=linuxkpi_amdgpu_vm_fault_info_pasid
    obj-$(ARCH)/linux/drivers/gpu/drm/amd/amdgpu/amdgpu_vm.c.o: override LINUX_CPPFLAGS += -Damdgpu_vm_bo_update=linuxkpi_original_amdgpu_vm_bo_update -Dtrace_amdgpu_vm_bo_update=trace_linuxkpi_original_amdgpu_vm_bo_update
    obj-$(ARCH)/linux/drivers/gpu/drm/amd/amdgpu/amdgpu_fence.c.o: override LINUX_CPPFLAGS += -Damdgpu_fence_emit=linuxkpi_original_amdgpu_fence_emit
    obj-$(ARCH)/linux/drivers/gpu/drm/amd/amdgpu/amdgpu_psp.c.o: override LINUX_CPPFLAGS += -Dpsp_wait_for=linuxkpi_original_psp_wait_for
    obj-$(ARCH)/linux/drivers/gpu/drm/amd/amdgpu/amdgpu_device.c.o: override LINUX_CPPFLAGS += -Damdgpu_device_ip_set_powergating_state=linuxkpi_original_amdgpu_device_ip_set_powergating_state
    obj-$(ARCH)/linux/drivers/gpu/drm/amd/amdgpu/amdgpu_vcn.c.o: override LINUX_CPPFLAGS += -Damdgpu_vcn_dec_ring_test_ring=linuxkpi_original_amdgpu_vcn_dec_ring_test_ring
    obj-$(ARCH)/linux/drivers/gpu/drm/amd/amdgpu/amdgpu_psp.c.o: override LINUX_CPPFLAGS += -include linuxkpi/include/linuxkpi/psp_ring_trace.h
    obj-$(ARCH)/linux/drivers/dma-buf/dma-fence.c.o: override LINUX_CPPFLAGS += -Ddma_fence_signal=linuxkpi_original_dma_fence_signal
    obj-$(ARCH)/linux/drivers/dma-buf/dma-resv.c.o: override LINUX_CPPFLAGS += -Ddma_resv_add_fence=linuxkpi_original_dma_resv_add_fence
    obj-$(ARCH)/linuxkpi/src/amdgpu_memory.c.o obj-$(ARCH)/linuxkpi/src/amdgpu_trace.c.o obj-$(ARCH)/linuxkpi/src/amdgpu_teardown.c.o obj-$(ARCH)/linuxkpi/src/amdgpu_init_reset.c.o obj-$(ARCH)/linuxkpi/src/amdgpu_vbios.c.o obj-$(ARCH)/linuxkpi/src/amdgpu_headless_kms.c.o obj-$(ARCH)/linuxkpi/src/psp_submit_trace.c.o obj-$(ARCH)/linuxkpi/src/psp_completion_trace.c.o obj-$(ARCH)/linuxkpi/src/psp_reinit.c.o obj-$(ARCH)/linuxkpi/src/amdgpu_ib_visibility.c.o: override LINUX_CPPFLAGS += \
        -DAVORYOS_AMDGPU_MEMORY_POLICY \
        -Ilinux/drivers/gpu/drm/amd/amdgpu \
        -Ilinux/drivers/gpu/drm/amd/include \
        -Ilinux/drivers/gpu/drm/amd/pm/inc \
        -Ilinux/drivers/gpu/drm/amd/display \
        -Ilinux/drivers/gpu/drm/amd/display/include \
        -Ilinux/drivers/gpu/drm/amd/display/modules/inc \
        -Ilinux/drivers/gpu/drm/amd/display/dc \
        -Ilinux/drivers/gpu/drm/amd/display/amdgpu_dm
    endif
    obj-$(ARCH)/linuxkpi/src/pci.c.o: override LINUX_CPPFLAGS += -DKPI_I915_BUILT=$(KPI_I915)
    obj-$(ARCH)/linuxkpi/src/net_frontend.c.o: override LINUX_CPPFLAGS += -DLINUXKPI_NET_FRONTEND
    obj-$(ARCH)/linuxkpi/src/cfg80211.c.o: override LINUX_CPPFLAGS += -DLINUXKPI_NET_FRONTEND
    obj-$(ARCH)/linuxkpi/src/phy_link_modes.c.o: override LINUX_CPPFLAGS += -DLINUXKPI_NET_FRONTEND
    obj-$(ARCH)/src/tests/linuxkpi/linux/test_r2_net_bridge.c.o: override LINUX_CPPFLAGS += -DLINUXKPI_NET_FRONTEND
    LINUX_TEST_SRCFILES := $(shell find -L src/tests/linuxkpi/linux -type f -name '*.c' 2>/dev/null | LC_ALL=C sort)
    LINUX_TEST_OBJ := $(addprefix obj-$(ARCH)/,$(LINUX_TEST_SRCFILES:.c=.c.o))
endif

ifeq ($(ARCH),x86_64)
    # -Wall also enables NASM's reloc-rel-dword / reloc-abs-qword warnings,
    # which fire on every cross-section reference in this tree: calls and
    # [rel ...] accesses to extern symbols (PC32) and dq handler/fixup tables
    # (absolute 64-bit). Both are intended here: the kernel is a single
    # static, non-PIE image (-fno-PIC, -mcmodel=kernel, one linker script),
    # so PC32 distances are bounded by the image size and the linker rejects
    # any that overflow, and the dq tables use full-width R_X86_64_64
    # relocations that cannot truncate. Keep -Wall for its other warnings
    # and disable only those two classes.
    override NASMFLAGS := \
        $(patsubst -g,-g -F dwarf,$(NASMFLAGS)) \
        -Wall \
        -w-reloc-rel-dword \
        -w-reloc-abs-qword
endif

ifeq ($(ARCH),x86_64)
    ifeq ($(CC_IS_CLANG),1)
        override CC += \
            -target x86_64-unknown-none-elf
    endif
    override CFLAGS += \
        -m64 \
        -march=x86-64 \
        -mabi=sysv \
        -mno-80387 \
        -mno-mmx \
        -mno-sse \
        -mno-sse2 \
        -mno-red-zone \
        -mcmodel=kernel
    ifeq ($(CC_IS_CLANG),0)
        override CFLAGS += \
            -fcf-protection=none \
            -mindirect-branch=thunk-inline \
            -mindirect-branch-register
    endif
    override LDFLAGS += \
        -m elf_x86_64
    override NASMFLAGS := \
        -f elf64 \
        $(NASMFLAGS)
endif

override LDFLAGS += \
    -nostdlib \
    -static \
    -z max-page-size=0x1000 \
    --gc-sections \
    -T linker-scripts/$(ARCH).lds

override SRCFILES := $(shell find -L src cc-runtime/src uacpi/source -type f -not -path 'src/arch/*' 2>/dev/null | LC_ALL=C sort)
override SRCFILES += $(shell find -L src/arch/$(ARCH) -type f 2>/dev/null | LC_ALL=C sort)
# uACPI is the kernel's ACPI implementation; its host glue is
# src/acpi/uacpi_host.c. bootstrap.sh checks it out at a pinned commit.
ifeq ($(wildcard uacpi/source/uacpi.c),)
    ifeq ($(filter clean distclean,$(MAKECMDGOALS)),)
        $(error kernel/uacpi is missing: run ./bootstrap.sh from the repository root)
    endif
endif
obj-$(ARCH)/uacpi/source/%.c.o: override CPPFLAGS += -include src/acpi/uacpi_overrides.h

override CFILES := $(filter-out src/syscalls/vdso.c,$(filter %.c,$(SRCFILES)))
# Linux-API tests are compiled with Linux headers by a dedicated rule below;
# keep them out of the native compile when the tree is absent.
override CFILES := $(filter-out src/tests/linuxkpi/linux/%,$(CFILES))
override ASFILES := $(filter %.S,$(SRCFILES))
ifeq ($(ARCH),x86_64)
override NASMFILES := $(filter %.asm,$(SRCFILES))
endif
override OBJ := $(addprefix obj-$(ARCH)/,$(CFILES:.c=.c.o) $(ASFILES:.S=.S.o))
ifeq ($(ARCH),x86_64)
override OBJ += $(addprefix obj-$(ARCH)/,$(NASMFILES:.asm=.asm.o))
endif
override OBJ += $(KPI_OBJ) $(LINUX_TEST_OBJ)
override HEADER_DEPS := $(addprefix obj-$(ARCH)/,$(CFILES:.c=.c.d) $(ASFILES:.S=.S.d))
override HEADER_DEPS += $(LINUX_OBJ:.o=.d) $(KPI_OBJ:.o=.d) $(LINUX_TEST_OBJ:.o=.d)

# Rust is mandatory on x86_64: the net/storage/ELF/ext4/USB parsers live
# in kernel/rust and the former C fallback implementations (previously
# selected with USE_RUST=0) have been removed. There is no C-only build.
RUST_LIB :=
ifeq ($(ARCH),x86_64)
    RUST_TARGET := x86_64-unknown-none
    RUST_LIB := rust/target/$(RUST_TARGET)/release/libavory_rust.a
    RUST_SRCS := $(shell find -L rust/src -type f -name '*.rs' 2>/dev/null | LC_ALL=C sort)
endif

obj-$(ARCH)/src/boot/multiboot2.c.o: override CFLAGS += -fno-stack-protector

.PHONY: all
all: bin-$(ARCH)/$(OUTPUT)

ifneq ($(linux-obj-y),)
# Adding an overlay must invalidate objects that previously included the
# imported header and inlined its unavailable-eventfd stubs. Keep this after
# all so an individual object does not become the default build target.
obj-$(ARCH)/linux/drivers/gpu/drm/drm_syncobj.c.o: linuxkpi/include/linux/eventfd.h
endif

ifeq ($(KPI_I915),1)
ifneq ($(LINUX_KBUILD_HAS_I915),1)
$(error KPI_I915 requires the v6.18 Linux import. Run scripts/linux-import.sh)
endif
endif

# Imported headers/layouts and AMD-specific bridge compilation differ between
# source profiles. Switching a pin or gate must also rebuild native/KPI/test
# objects, even when the alternate source's timestamps are older.  Keep build
# identity separate: it is embedded only by kernel.c and sys_process.c, so a
# new source fingerprint need not invalidate every kernel object.
LINUX_PROFILE_STAMP := obj-$(ARCH)/.linux-profile
LINUX_IMPORT_ID := $(shell sed -n '/^tag=/p;/^commit=/p' linux/.pin 2>/dev/null)
.PHONY: linux-profile-force
$(LINUX_PROFILE_STAMP): linux-profile-force
	@mkdir -p "$(dir $@)"
	@printf '%s\n' '$(LINUX_IMPORT_ID) KPI_AMDGPU=$(KPI_AMDGPU) KPI_NOUVEAU=$(KPI_NOUVEAU) KPI_I915=$(KPI_I915) KPI_R8169=$(KPI_R8169) KPI_RTW89=$(KPI_RTW89) KPI_RTW88=$(KPI_RTW88) KPI_BROADCOM_WL=$(KPI_BROADCOM_WL) LINUX_IMPORTED=$(if $(linux-obj-y),1,0)' > $@.tmp
	@if ! cmp -s $@.tmp $@; then mv $@.tmp $@; else rm $@.tmp; fi
$(OBJ) $(LINUX_OBJ): $(LINUX_PROFILE_STAMP)

# Keep release identity flags and stamp dependencies on only the translation
# units that embed them, preserving cache entries for unrelated objects.
BUILD_ID_STAMP := obj-$(ARCH)/.build-identity
.PHONY: build-id-force
$(BUILD_ID_STAMP): build-id-force
	@mkdir -p "$(dir $@)"
	@printf '%s\n' 'BUILD_NAME=$(BUILD_NAME) BUILD_VERSION=$(BUILD_VERSION) BUILD_TAG=$(BUILD_TAG)' > $@.tmp
	@if ! cmp -s $@.tmp $@; then mv $@.tmp $@; else rm -f $@.tmp; fi
obj-$(ARCH)/src/cpu/fault/panic_screen.c.o obj-$(ARCH)/src/kernel.c.o \
    obj-$(ARCH)/src/syscalls/process/sys_process.c.o obj-$(ARCH)/src/fs/pseudo/procfs.c.o obj-$(ARCH)/src/fs/pseudo/procfs_global.c.o: override CPPFLAGS += $(BUILD_ID_CPPFLAGS)
obj-$(ARCH)/src/cpu/fault/panic_screen.c.o obj-$(ARCH)/src/kernel.c.o \
    obj-$(ARCH)/src/syscalls/process/sys_process.c.o obj-$(ARCH)/src/fs/pseudo/procfs.c.o obj-$(ARCH)/src/fs/pseudo/procfs_global.c.o: $(BUILD_ID_STAMP)

# NVME_BATCH_IO changes only the NVMe driver's registered block operations.
# Track it separately so enabling or disabling the path rebuilds that object
# without invalidating the rest of the kernel.
NVME_BATCH_STAMP := obj-$(ARCH)/.nvme-batch-io
.PHONY: nvme-batch-force
$(NVME_BATCH_STAMP): nvme-batch-force
	@mkdir -p "$(dir $@)"
	@printf '%s\n' 'NVME_BATCH_IO=$(NVME_BATCH_IO)' > $@.tmp
	@if ! cmp -s $@.tmp $@; then mv $@.tmp $@; else rm -f $@.tmp; fi
obj-$(ARCH)/src/drivers/storage/nvme.c.o: $(NVME_BATCH_STAMP)

SCHED_POLICY_STAMP := obj-$(ARCH)/.sched-policy-backend
.PHONY: sched-policy-force
$(SCHED_POLICY_STAMP): sched-policy-force
	@mkdir -p "$(dir $@)"
	@printf '%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n' 'SCHED_POLICY_BACKEND=$(SCHED_POLICY_BACKEND)' 'PULSE_RQ_BACKEND=$(PULSE_RQ_BACKEND)' 'SCHED_HRTICK=$(SCHED_HRTICK)' 'PULSE_WINDOW=$(PULSE_WINDOW)' 'PULSE_ENTITY_COMPACT=$(PULSE_ENTITY_COMPACT)' 'PULSE_ENTITY_BITPACK=$(PULSE_ENTITY_BITPACK)' 'PULSE_RQ_SLIM=$(PULSE_RQ_SLIM)' 'PULSE_RQ_SLIM48=$(PULSE_RQ_SLIM48)' 'PULSE_ENTITY_SLICE32=$(PULSE_ENTITY_SLICE32)' > $@.tmp
	@if ! cmp -s $@.tmp $@; then mv $@.tmp $@; else rm -f $@.tmp; fi
$(filter obj-$(ARCH)/src/%,$(OBJ)): $(SCHED_POLICY_STAMP)

-include $(HEADER_DEPS)

src/syscalls/vdso.so: src/syscalls/vdso.c src/syscalls/vdso.lds src/syscalls/vdso.version
	@$(if $(filter 1,$(V)),:,printf '  LD      %s\n' '$@')
	$(Q)gcc $(WARNING_FLAGS) -shared -nostdlib -fPIC -fno-stack-protector -fno-asynchronous-unwind-tables -fno-unwind-tables -O2 -s -Wl,-T,src/syscalls/vdso.lds -Wl,-soname=linux-vdso.so.1 -Wl,--version-script=src/syscalls/vdso.version -Wl,--hash-style=both -Wl,-Bsymbolic -Wl,-z,max-page-size=4096 -o $@ $<

obj-$(ARCH)/src/syscalls/vdso_blob.asm.o: src/syscalls/vdso_blob.asm src/syscalls/vdso.so GNUmakefile
	@mkdir -p "$(dir $@)"
	@$(if $(filter 1,$(V)),:,printf '  AS      %s\n' '$<')
	$(Q)nasm -I src/syscalls/ $(NASMFLAGS) $< -o $@

obj-$(ARCH)/%.S.o: %.S GNUmakefile
	@mkdir -p "$(dir $@)"
	@$(if $(filter 1,$(V)),:,printf '  AS      %s\n' '$<')
	$(Q)$(CC) $(CFLAGS) $(CPPFLAGS) $(WARNING_FLAGS) -c $< -o $@

obj-$(ARCH)/%.asm.o: %.asm GNUmakefile
	@mkdir -p "$(dir $@)"
	@$(if $(filter 1,$(V)),:,printf '  AS      %s\n' '$<')
	$(Q)nasm $(NASMFLAGS) $< -o $@

ifneq ($(RUST_LIB),)
$(RUST_LIB): rust/Cargo.toml rust/.cargo/config.toml $(RUST_SRCS)
	@$(if $(filter 1,$(V)),:,printf '  RUST    %s\n' '$@')
	$(Q)RUSTFLAGS="$(strip $(RUSTFLAGS) $(RUST_WARNING_FLAGS))" cargo build $(CARGO_QUIET) --manifest-path rust/Cargo.toml --release --target $(RUST_TARGET)
endif

# Host unit tests for the Rust USB/driver logic (no kernel, no ffi).
.PHONY: rust-test
rust-test:
	cargo test --manifest-path rust/Cargo.toml --target x86_64-unknown-linux-gnu

# Per-link build ID ("<git hash>[-dirty] <UTC time>", see src/build_info.h).
# Generated inside the link recipe rather than as a prerequisite, so it never
# causes a relink on its own but every relink gets a fresh one. Override with
# BUILD_ID=... for reproducible builds.
BUILD_ID_SRC := obj-$(ARCH)/build_id.c
BUILD_ID_OBJ := obj-$(ARCH)/build_id.c.o

bin-$(ARCH)/$(OUTPUT): GNUmakefile linker-scripts/$(ARCH).lds $(OBJ) $(LINUX_OBJ) $(LINUX_EXTRA_OBJS) $(RUST_LIB)
	@mkdir -p "$(dir $@)"
	@id='$(BUILD_ID)'; \
	if [ -z "$$id" ]; then \
	  rev=$$(git rev-parse --short=10 HEAD 2>/dev/null || echo nogit); \
	  if [ "$$rev" != nogit ] && ! git diff --quiet HEAD -- . 2>/dev/null; then rev="$$rev-dirty"; fi; \
	  id="$$rev $$(date -u '+%Y-%m-%d %H:%M UTC')"; \
	fi; \
	printf 'const char avory_build_id[] = "%s";\n' "$$id" > $(BUILD_ID_SRC); \
	echo "  BUILD ID $$id"
	@$(if $(filter 1,$(V)),:,printf '  CC      %s\n' '$(BUILD_ID_SRC)')
	$(Q)$(CC) $(CFLAGS) $(CPPFLAGS) $(WARNING_FLAGS) -c $(BUILD_ID_SRC) -o $(BUILD_ID_OBJ)
	@$(if $(filter 1,$(V)),:,printf '  LD      %s\n' '$@')
	$(Q)$(LD) $(LDFLAGS) $(OBJ) $(BUILD_ID_OBJ) $(LINUX_OBJ) $(LINUX_EXTRA_OBJS) $(RUST_LIB) -o $@

obj-$(ARCH)/%.c.o: %.c GNUmakefile
	@mkdir -p "$(dir $@)"
	@$(if $(filter 1,$(V)),:,printf '  CC      %s\n' '$<')
	$(Q)$(CC) $(CFLAGS) $(CPPFLAGS) $(WARNING_FLAGS) -c $< -o $@

ifeq ($(KPI_BROADCOM_WL),1)
obj-$(ARCH)/broadcom-wl/%.c.o: $(KPI_BROADCOM_WL_SRC)/%.c GNUmakefile
	@mkdir -p "$(dir $@)"
	@$(if $(filter 1,$(V)),:,printf '  CC      %s\n' '$<')
	$(Q)$(CC) $(filter-out $(LINUX_REMOVE_CFLAGS),$(CFLAGS)) $(LINUX_CPPFLAGS) $(filter-out $(LINUX_REMOVE_CFLAGS),$(LINUX_CFLAGS)) $(WARNING_FLAGS) -c $< -o $@
endif

# Imported Linux sources.  This pattern is more specific than the generic one
# above, so make prefers it for obj-$(ARCH)/linux/... targets.
obj-$(ARCH)/linux/%.c.o: linux/%.c GNUmakefile
	@mkdir -p "$(dir $@)"
	@$(if $(filter 1,$(V)),:,printf '  CC      %s\n' '$<')
	$(Q)$(CC) $(filter-out $(LINUX_REMOVE_CFLAGS),$(CFLAGS)) $(LINUX_CPPFLAGS) $(filter-out $(LINUX_REMOVE_CFLAGS),$(LINUX_CFLAGS)) $(WARNING_FLAGS) -c $< -o $@

ifneq ($(linux-obj-y),)
# AvoryOS LinuxKPI implementations.  They speak the Linux API (real Linux
# headers with linuxkpi/include overlaid first) and may also include native
# kernel headers via -I src when they need AvoryOS primitives.
obj-$(ARCH)/linuxkpi/src/%.c.o: linuxkpi/src/%.c GNUmakefile
	@mkdir -p "$(dir $@)"
	@$(if $(filter 1,$(V)),:,printf '  CC      %s\n' '$<')
	$(Q)$(CC) $(CFLAGS) $(LINUX_CPPFLAGS) $(LINUX_CFLAGS) $(WARNING_FLAGS) -I include -I src -I src/include -c $< -o $@

# Linux-API boot tests need the same real-Linux include paths as imported code.
obj-$(ARCH)/src/tests/linuxkpi/linux/%.c.o: src/tests/linuxkpi/linux/%.c GNUmakefile
	@mkdir -p "$(dir $@)"
	@$(if $(filter 1,$(V)),:,printf '  CC      %s\n' '$<')
	$(Q)$(CC) $(CFLAGS) $(LINUX_CPPFLAGS) $(LINUX_CFLAGS) $(WARNING_FLAGS) -I src -I src/include -c $< -o $@
endif

.PHONY: clean
clean:
	rm -rf bin-$(ARCH) obj-$(ARCH)

.PHONY: distclean
distclean:
	rm -rf bin-* obj-* .cache compile_commands.json

endif # ARCH=aarch64
