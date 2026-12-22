/* Virtual display & minimal KMS mode_config for displayless amdgpu ASICs
 * (e.g. CHIP_HAINAN / Radeon HD 8570M).
 *
 * Displayless dGPUs register no DCE/DM block, leaving 0 CRTCs and 0
 * connectors, which causes Xorg modesetting PreInit to fail with
 * "no screens found". Enabling amdgpu_vkms on CHIP_HAINAN provides a
 * virtual CRTC/connector so modeset(0) initializes glamor and Reverse PRIME.
 *
 * That is only wanted when the dGPU is the main GPU. When i915 drives the
 * panel the dGPU is a render-offload device, and the always-connected virtual
 * output would be a phantom second monitor that desktops put panels on.
 */
#ifdef AVORYOS_AMDGPU_MEMORY_POLICY
#include "amdgpu.h"
#include "amdgpu_display.h"
#include "amdgpu_object.h"
#include <drm/drm_drv.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_mode_config.h>
#include <linux/pci.h>
#include <linuxkpi/log.h>

extern bool linuxkpi_i915_display_expected(void);
extern int linuxkpi_original_amdgpu_driver_load_kms(struct amdgpu_device *adev,
                                                  unsigned long flags);
extern uint32_t linuxkpi_original_amdgpu_display_supported_domains(
    struct amdgpu_device *adev, uint64_t bo_flags);
extern int linuxkpi_original_amdgpu_bo_pin(struct amdgpu_bo *bo, u32 domain);

int amdgpu_bo_pin(struct amdgpu_bo *bo, u32 domain) {
  if (bo && bo->tbo.pin_count && bo->tbo.resource) {
    u32 cur_domain = amdgpu_mem_type_to_domain(bo->tbo.resource->mem_type);
    if (domain & cur_domain)
      domain = cur_domain;
  }
  return linuxkpi_original_amdgpu_bo_pin(bo, domain);
}

uint32_t amdgpu_display_supported_domains(struct amdgpu_device *adev,
                                          uint64_t bo_flags) {
  if (adev && adev->enable_virtual_display)
    return AMDGPU_GEM_DOMAIN_GTT;
  return linuxkpi_original_amdgpu_display_supported_domains(adev, bo_flags);
}

static const struct drm_mode_config_funcs linuxkpi_amdgpu_headless_mode_funcs = {
    .fb_create = drm_gem_fb_create,
};

int amdgpu_driver_load_kms(struct amdgpu_device *adev, unsigned long flags) {
  char *saved_vd = amdgpu_virtual_display;
  bool forced_vd = false;
  if ((flags & AMD_ASIC_MASK) == CHIP_HAINAN && !amdgpu_virtual_display &&
      !linuxkpi_i915_display_expected()) {
    amdgpu_virtual_display = (char *)pci_name(adev->pdev);
    adev_to_drm(adev)->driver_features |= DRIVER_ATOMIC;
    forced_vd = true;
  }

  int ret = linuxkpi_original_amdgpu_driver_load_kms(adev, flags);
  if (forced_vd)
    amdgpu_virtual_display = saved_vd;
  if (ret != 0)
    return ret;

  struct drm_device *ddev = adev_to_drm(adev);
  if (!adev->mode_info.mode_config_initialized && !ddev->mode_config.funcs) {
    /* drm_gem_fb_create() skips drm_any_plane_has_format() only when
     * DRIVER_ATOMIC is clear, allowing framebuffer creation with 0 planes. */
    ddev->driver_features &= ~DRIVER_ATOMIC;
    ddev->mode_config.funcs = &linuxkpi_amdgpu_headless_mode_funcs;
    ddev->mode_config.max_width = 16384;
    ddev->mode_config.max_height = 16384;
    ddev->mode_config.preferred_depth = 24;
    ddev->mode_config.prefer_shadow = 1;
    ddev->mode_config.fb_modifiers_not_supported = true;
    if ((flags & AMD_ASIC_MASK) == CHIP_HAINAN &&
        linuxkpi_i915_display_expected()) {
      /* Render-only next to i915. A KMS card without outputs is fatal to Xorg
       * as the primary screen ("No modes") and risky as a GPU screen; without
       * DRIVER_MODESET Xorg skips the card and uses the Intel one. PRIME
       * offload only needs the render node. */
      ddev->driver_features &= ~DRIVER_MODESET;
      dev_info(adev->dev, "Displayless ASIC: render-only, i915 owns the display\n");
      return 0;
    }
    dev_info(adev->dev,
             "Displayless ASIC: initialized minimal KMS mode_config for PRIME offload\n");
  }

  return 0;
}
#endif
