# Objects and flags of the imported Linux sources and the LinuxKPI layer.
# Included by GNUmakefile, which holds the rules that build them.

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
    # The ring frequency table needs the CPU's turbo clock; the TSC only gives
    # the base clock (src/drivers/cpu/cpufreq.c).
    obj-$(ARCH)/linuxkpi/src/i915_panic.c.o: override LINUX_CPPFLAGS += -DAVORYOS_I915_PANIC \
        -Ilinux/drivers/gpu/drm/i915 -include linuxkpi/include/linuxkpi/i915_config.h
    obj-$(ARCH)/linux/drivers/gpu/drm/i915/gt/intel_llc.c.o: override LINUX_CPPFLAGS += -Dtsc_get_freq_khz=cpufreq_max_or_tsc_khz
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

    # 32-bit programs (Steam) need the stock DRM ioctl converters. CONFIG_COMPAT
    # is set only for the converters and the files that point fops at them; the
    # rest of the import still builds without a compat syscall layer.
    DRM_COMPAT_SRCS := drivers/gpu/drm/drm_ioc32.c
    DRM_COMPAT_USERS :=
    ifeq ($(KPI_AMDGPU),1)
        DRM_COMPAT_SRCS += drivers/gpu/drm/amd/amdgpu/amdgpu_ioc32.c
        DRM_COMPAT_USERS += drivers/gpu/drm/amd/amdgpu/amdgpu_drv.c
    endif
    ifeq ($(KPI_I915),1)
        DRM_COMPAT_SRCS += drivers/gpu/drm/i915/i915_ioc32.c
        DRM_COMPAT_USERS += drivers/gpu/drm/i915/i915_driver.c
    endif
    ifeq ($(KPI_NOUVEAU),1)
        DRM_COMPAT_SRCS += drivers/gpu/drm/nouveau/nouveau_ioc32.c
        DRM_COMPAT_USERS += drivers/gpu/drm/nouveau/nouveau_drm.c
    endif
    linux-obj-y += $(filter-out $(linux-obj-y),$(DRM_COMPAT_SRCS))
    # Include paths Makefile.kbuild gives only to the objects it lists.
    obj-$(ARCH)/linux/drivers/gpu/drm/i915/i915_ioc32.c.o: override LINUX_CPPFLAGS += -DI915 -Ilinux/drivers/gpu/drm/i915
    obj-$(ARCH)/linux/drivers/gpu/drm/nouveau/nouveau_ioc32.c.o: override LINUX_CPPFLAGS += \
        -Ilinux/drivers/gpu/drm/nouveau/include \
        -Ilinux/drivers/gpu/drm/nouveau/include/nvkm \
        -Ilinux/drivers/gpu/drm/nouveau
    obj-$(ARCH)/linux/drivers/gpu/drm/amd/amdgpu/amdgpu_ioc32.c.o: override LINUX_CPPFLAGS += \
        -Ilinux/drivers/gpu/drm/amd/amdgpu \
        -Ilinux/drivers/gpu/drm/amd/include \
        -Ilinux/drivers/gpu/drm/amd/pm/inc \
        -Ilinux/drivers/gpu/drm/amd/display \
        -Ilinux/drivers/gpu/drm/amd/display/include \
        -Ilinux/drivers/gpu/drm/amd/display/modules/inc \
        -Ilinux/drivers/gpu/drm/amd/display/dc \
        -Ilinux/drivers/gpu/drm/amd/display/amdgpu_dm
    $(patsubst %.c,obj-$(ARCH)/linux/%.c.o,$(DRM_COMPAT_SRCS) $(DRM_COMPAT_USERS)): override LINUX_CPPFLAGS += -DCONFIG_COMPAT=1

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
    # linuxkpi/src/drm_master.c hands DRM master over without a VT switch.
    obj-$(ARCH)/linux/drivers/gpu/drm/drm_auth.c.o: override LINUX_CPPFLAGS += -Ddrm_setmaster_ioctl=linuxkpi_original_drm_setmaster_ioctl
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
    obj-$(ARCH)/linuxkpi/src/amdgpu_memory.c.o obj-$(ARCH)/linuxkpi/src/amdgpu_trace.c.o obj-$(ARCH)/linuxkpi/src/amdgpu_teardown.c.o obj-$(ARCH)/linuxkpi/src/amdgpu_init_reset.c.o obj-$(ARCH)/linuxkpi/src/amdgpu_vbios.c.o obj-$(ARCH)/linuxkpi/src/amdgpu_headless_kms.c.o obj-$(ARCH)/linuxkpi/src/psp_submit_trace.c.o obj-$(ARCH)/linuxkpi/src/psp_completion_trace.c.o obj-$(ARCH)/linuxkpi/src/psp_reinit.c.o obj-$(ARCH)/linuxkpi/src/amdgpu_ib_visibility.c.o obj-$(ARCH)/linuxkpi/src/power_source.c.o obj-$(ARCH)/linuxkpi/src/gpu_frames.c.o: override LINUX_CPPFLAGS += \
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
    $(filter obj-$(ARCH)/linuxkpi/src/pci%,$(KPI_OBJ)): override LINUX_CPPFLAGS += -DKPI_I915_BUILT=$(KPI_I915)
    $(filter obj-$(ARCH)/linuxkpi/src/net_frontend%,$(KPI_OBJ)): override LINUX_CPPFLAGS += -DLINUXKPI_NET_FRONTEND
    $(filter obj-$(ARCH)/linuxkpi/src/cfg80211% obj-$(ARCH)/linuxkpi/src/nl80211%,$(KPI_OBJ)): override LINUX_CPPFLAGS += -DLINUXKPI_NET_FRONTEND
    obj-$(ARCH)/linuxkpi/src/phy_link_modes.c.o: override LINUX_CPPFLAGS += -DLINUXKPI_NET_FRONTEND
    obj-$(ARCH)/src/tests/linuxkpi/linux/test_r2_net_bridge.c.o: override LINUX_CPPFLAGS += -DLINUXKPI_NET_FRONTEND
    LINUX_TEST_SRCFILES := $(shell find -L src/tests/linuxkpi/linux -type f -name '*.c' 2>/dev/null | LC_ALL=C sort)
    LINUX_TEST_OBJ := $(addprefix obj-$(ARCH)/,$(LINUX_TEST_SRCFILES:.c=.c.o))
endif
