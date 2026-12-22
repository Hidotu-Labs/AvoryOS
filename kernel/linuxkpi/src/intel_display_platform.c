/* Intel display resources supplied by the native platform. */
#include <linux/errno.h>
#include <linux/ioport.h>
#include <linux/pci.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#if __has_include(<drm/intel/pciids.h>)
#include <drm/intel/pciids.h>
#endif
#include <linuxkpi/intel_display_platform.h>
#include <linuxkpi/log.h>
#include <linuxkpi/native_mm.h>

struct resource intel_graphics_stolen_res = DEFINE_RES_MEM(0, 0);

/* Register offsets for Intel IGD stolen memory base/size decoding. */
#define INTEL_IGD_GMCH_CTRL 0x50
#define INTEL_IGD_BSM 0x5c
#define INTEL_GEN11_BSM_DW1 0xc0

enum intel_stolen_kind {
  INTEL_STOLEN_NONE = 0,
  INTEL_STOLEN_GEN6,
  INTEL_STOLEN_GEN8,
  INTEL_STOLEN_GEN9,
  INTEL_STOLEN_GEN11,
};

#define INTEL_STOLEN_ENTRY(id, kind_val) { (u16)(id), (u8)(kind_val) }

static const struct {
  u16 device;
  u8 kind;
} intel_stolen_ids[] = {
#if __has_include(<drm/intel/pciids.h>)
  INTEL_SNB_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN6),
  INTEL_IVB_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN6),
  INTEL_HSW_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN6),
  INTEL_BDW_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN8),
  INTEL_SKL_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN9),
  INTEL_BXT_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN9),
  INTEL_GLK_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN9),
  INTEL_KBL_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN9),
  INTEL_CFL_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN9),
  INTEL_WHL_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN9),
  INTEL_CML_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN9),
  INTEL_CNL_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN9),
  INTEL_ICL_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN11),
  INTEL_EHL_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN11),
  INTEL_JSL_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN11),
  INTEL_TGL_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN11),
  INTEL_RKL_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN11),
  INTEL_ADLS_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN11),
  INTEL_ADLP_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN11),
  INTEL_ADLN_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN11),
  INTEL_RPLS_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN11),
  INTEL_RPLU_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN11),
  INTEL_RPLP_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN11),
  INTEL_MTL_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN11),
  INTEL_ARL_IDS(INTEL_STOLEN_ENTRY, INTEL_STOLEN_GEN11),
#else
  INTEL_STOLEN_ENTRY(I915_IVB_MOBILE_GT2, INTEL_STOLEN_GEN6),
  INTEL_STOLEN_ENTRY(I915_KBL_DESKTOP_GT2, INTEL_STOLEN_GEN9),
#endif
};

static enum intel_stolen_kind intel_stolen_kind_for_device(u16 device) {
  for (size_t i = 0; i < ARRAY_SIZE(intel_stolen_ids); i++) {
    if (intel_stolen_ids[i].device == device)
      return (enum intel_stolen_kind)intel_stolen_ids[i].kind;
  }
  return INTEL_STOLEN_NONE;
}

bool linuxkpi_i915_decode_stolen64(u16 device, u16 gmch, u64 bsm,
                                  struct resource *range) {
  enum intel_stolen_kind kind = intel_stolen_kind_for_device(device);
  u64 base = bsm & ~(u64)(SZ_1M - 1);
  u64 length;
  u16 gms;

  if (kind == INTEL_STOLEN_NONE)
    return false;
  if (gmch == U16_MAX || (u32)bsm == U32_MAX ||
      (kind == INTEL_STOLEN_GEN11 && (bsm >> 32) == U32_MAX))
    return false;
  if (!base)
    return false;

  switch (kind) {
  case INTEL_STOLEN_GEN6:
    gms = (gmch >> 3) & 0x1f;
    length = (u64)gms * SZ_32M;
    break;
  case INTEL_STOLEN_GEN8:
    gms = (gmch >> 8) & 0xff;
    length = (u64)gms * SZ_32M;
    break;
  case INTEL_STOLEN_GEN9:
  case INTEL_STOLEN_GEN11:
    gms = (gmch >> 8) & 0xff;
    if (gms == 0xff)
      return false;
    length = gms < 0xf0 ? (u64)gms * SZ_32M : (u64)(gms - 0xef) * SZ_4M;
    break;
  default:
    return false;
  }
  if (!length)
    return false;
  if (kind == INTEL_STOLEN_GEN11) {
    if (length > U64_MAX - base)
      return false;
  } else {
    if (base >= SZ_4G || length > SZ_4G - base)
      return false;
  }

  *range = (struct resource)DEFINE_RES_MEM(base, length);
  return true;
}

bool linuxkpi_i915_decode_stolen(u16 device, u16 gmch, u32 bsm,
                                struct resource *range) {
  return linuxkpi_i915_decode_stolen64(device, gmch, (u64)bsm, range);
}

/* Native framebuffer console handoff (kernel/src/fb/framebuffer.c). */
extern void fb_quiesce_console(void);

void linuxkpi_i915_publish_stolen(const struct resource *range) {
  intel_graphics_stolen_res = *range;
}

void linuxkpi_firmware_fb_quiesce(void) {
  /* Drop-and-switch only: no backbuffer flush from probe context. */
  fb_quiesce_console();
}

int linuxkpi_i915_read_stolen(struct pci_dev *pdev, struct resource *range) {
  u16 gmch;
  u32 bsm_lo;
  u32 bsm_hi = 0;
  u64 bsm64;

  if (pci_read_config_word(pdev, INTEL_IGD_GMCH_CTRL, &gmch) ||
      pci_read_config_dword(pdev, INTEL_IGD_BSM, &bsm_lo))
    return -EIO;
  if (intel_stolen_kind_for_device(pdev->device) == INTEL_STOLEN_GEN11) {
    if (pci_read_config_dword(pdev, INTEL_GEN11_BSM_DW1, &bsm_hi))
      return -EIO;
    bsm64 = ((u64)bsm_hi << 32) | bsm_lo;
  } else {
    bsm64 = bsm_lo;
  }
  if (!linuxkpi_i915_decode_stolen64(pdev->device, gmch, bsm64, range))
    return -EINVAL;
  if (!asc_pmm_is_firmware_reserved_range(range->start, resource_size(range)))
    return -EBUSY;
  return 0;
}

/* ── ACPI OpRegion VBT ────────────────────────────────────────────────────
 * Layout mirrors upstream intel_opregion.c (packed structures there).
 * Offsets used here: header over.minor/major at 22/23, mboxes at 88;
 * ASLE rvda (u64) at mailbox+186, rvds (u32) at mailbox+194. */

#define KPI_OPREGION_SIZE (8 * 1024)
#define KPI_OPREGION_ASLE_OFFSET 0x300
#define KPI_OPREGION_VBT_OFFSET 0x400
#define KPI_OPREGION_ASLE_EXT_OFFSET 0x1C00
#define KPI_MBOX_ASLE BIT(2)
#define KPI_MBOX_ASLE_EXT BIT(4)
#define KPI_INTEL_ASLS 0xfc

static bool kpi_vbt_valid(const void *vbt, size_t size) {
  const u8 *raw = vbt;
  u16 vbt_size, bdb_size;
  u32 bdb_offset;

  if (!vbt || size < 32)
    return false;
  if (memcmp(raw, "$VBT", 4))
    return false;
  memcpy(&vbt_size, raw + 24, sizeof(vbt_size));
  memcpy(&bdb_offset, raw + 28, sizeof(bdb_offset));
  if (!vbt_size || vbt_size > size)
    return false;
  /* sizeof(struct bdb_header) == 22; require it plus the BDB payload. */
  if ((size_t)bdb_offset + 22 > vbt_size)
    return false;
  memcpy(&bdb_size, raw + bdb_offset + 20, sizeof(bdb_size));
  if ((size_t)bdb_offset + bdb_size > vbt_size)
    return false;
  return true;
}

const void *linuxkpi_i915_opregion_vbt(struct pci_dev *pdev, size_t *size) {
  u32 asls, mboxes;
  u8 major, minor, *base;
  const void *vbt = NULL;
  size_t vbt_size = 0;
  void *copy;

  if (!pdev || pci_read_config_dword(pdev, KPI_INTEL_ASLS, &asls) || !asls)
    return NULL;

  base = memremap(asls, KPI_OPREGION_SIZE, MEMREMAP_WB);
  if (!base)
    return NULL;

  if (memcmp(base, "IntelGraphicsMem", 16)) {
    kprintf("[I915] OpRegion signature mismatch at asls=0x%x\n", asls);
    memunmap(base);
    return NULL;
  }

  minor = base[22];
  major = base[23];
  memcpy(&mboxes, base + 88, sizeof(mboxes));

  /* OpRegion 2.0+: raw VBT described by ASLE rvda/rvds. */
  if (major >= 2 && (mboxes & KPI_MBOX_ASLE)) {
    const u8 *asle = base + KPI_OPREGION_ASLE_OFFSET;
    u64 rvda;
    u32 rvds;

    memcpy(&rvda, asle + 186, sizeof(rvda));
    memcpy(&rvds, asle + 194, sizeof(rvds));
    if (rvda && rvds) {
      u64 phys = rvda;

      /* 2.1+: rvda is relative to the OpRegion base. */
      if (major > 2 || minor >= 1)
        phys += asls;
      void *rv = memremap(phys, rvds, MEMREMAP_WB);
      if (rv && kpi_vbt_valid(rv, rvds)) {
        vbt = rv;
        vbt_size = rvds;
        kprintf("[I915] VBT from OpRegion RVDA phys=0x%llx size=%zu\n",
                (unsigned long long)phys, vbt_size);
        goto copy;
      }
      if (rv)
        memunmap(rv);
      kprintf("[I915] OpRegion RVDA VBT invalid (phys=0x%llx size=%u)\n",
              (unsigned long long)phys, rvds);
    }
  }

  /* Mailbox #4: VBT inline at offset 0x400. */
  vbt = base + KPI_OPREGION_VBT_OFFSET;
  vbt_size = ((mboxes & KPI_MBOX_ASLE_EXT) ? KPI_OPREGION_ASLE_EXT_OFFSET
                                           : KPI_OPREGION_SIZE) -
             KPI_OPREGION_VBT_OFFSET;
  if (kpi_vbt_valid(vbt, vbt_size)) {
    kprintf("[I915] VBT from OpRegion mailbox #4 size=%zu\n", vbt_size);
    goto copy;
  }

  kprintf("[I915] No valid VBT in OpRegion\n");
  memunmap(base);
  return NULL;

copy:
  copy = kmalloc(vbt_size, GFP_KERNEL);
  if (!copy) {
    if (vbt != base + KPI_OPREGION_VBT_OFFSET)
      memunmap((void *)vbt);
    memunmap(base);
    return NULL;
  }
  memcpy(copy, vbt, vbt_size);
  if (size)
    *size = vbt_size;
  if (vbt != base + KPI_OPREGION_VBT_OFFSET)
    memunmap((void *)vbt);
  memunmap(base);
  return copy;
}

bool pat_enabled(void) {
  unsigned int eax, ebx, ecx, edx;
  __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                   : "a"(1), "c"(0));
  return (edx & (1U << 16)) != 0;
}
