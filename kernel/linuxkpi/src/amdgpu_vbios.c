/* ACPI VFCT and legacy VGA shadow VBIOS loader wrapper for amdgpu.
 *
 * LinuxKPI keeps CONFIG_ACPI=n globally and omits arch/x86 IORESOURCE_ROM_SHADOW
 * setup, which disables both amdgpu_acpi_vfct_bios() and legacy 0xC0000 shadow
 * ROM mapping for APUs.  Try:
 *   1. ACPI VFCT (including unchecked checksum / RSDT fallback, logging tables)
 *   2. Upstream amdgpu_get_bios() (VRAM BAR / Expansion ROM BAR)
 *   3. Legacy VGA shadow ROM at physical 0xC0000 (128 KiB, AtomBIOS verified)
 */
#ifdef AVORYOS_AMDGPU_MEMORY_POLICY
#include "amdgpu.h"
#include "atom.h"

#include <linux/acpi.h>
#include <linux/io.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/firmware.h>
#include <linuxkpi/log.h>
#include <linuxkpi/native_acpi.h>

extern bool linuxkpi_original_amdgpu_get_bios(struct amdgpu_device *adev);
/* kernel/src/acpi/acpi.c (builtin types only). */
extern unsigned acpi_find_sysmem_regions(uint64_t min_len, uint64_t max_len,
                                         uint64_t *base, uint64_t *len,
                                         unsigned max);

static bool linuxkpi_check_atom_bios(struct amdgpu_device *adev, size_t size) {
  uint16_t bios_header_start;
  uint8_t *bios = adev->bios;

  if (!bios || size < 0x4a)
    return false;

  if (bios[0] != 0x55 || bios[1] != 0xAA) {
    dev_dbg(adev->dev, "VBIOS signature incorrect %x %x\n", bios[0], bios[1]);
    return false;
  }

  bios_header_start = (uint16_t)(bios[0x48] | (bios[0x49] << 8));
  if (!bios_header_start || size < (size_t)bios_header_start + 8) {
    dev_dbg(adev->dev, "VBIOS header is missing or truncated\n");
    return false;
  }

  if (!memcmp(bios + bios_header_start + 4, "ATOM", 4) ||
      !memcmp(bios + bios_header_start + 4, "MOTA", 4)) {
    dev_dbg(adev->dev, "ATOMBIOS detected\n");
    return true;
  }

  return false;
}

static int linuxkpi_vfct_match(struct amdgpu_device *adev,
                               const VFCT_IMAGE_HEADER *vhdr) {
  if (vhdr->VendorID != adev->pdev->vendor ||
      vhdr->DeviceID != adev->pdev->device)
    return -ENODEV;

  if (vhdr->PCIDevice != PCI_SLOT(adev->pdev->devfn) ||
      vhdr->PCIFunction != PCI_FUNC(adev->pdev->devfn))
    return -ENODEV;

  if (adev->pdev->bus && vhdr->PCIBus != adev->pdev->bus->number) {
    dev_notice(adev->dev,
               "VFCT bus number mismatch: table %u != runtime %u, matching by device identity (vendor 0x%04x device 0x%04x)\n",
               vhdr->PCIBus, adev->pdev->bus->number,
               adev->pdev->vendor, adev->pdev->device);
  }

  return 0;
}

static bool linuxkpi_amdgpu_acpi_vfct_bios(struct amdgpu_device *adev) {
  struct acpi_table_header *hdr = NULL;
  bool used_put = false;
  bool csum_ok = true;
  u32 tbl_size;
  UEFI_ACPI_VFCT *vfct;
  unsigned int offset;
  bool found = false;

  if (ACPI_SUCCESS(acpi_get_table(ACPI_SIG_VFCT, 1, &hdr)) && hdr) {
    used_put = true;
  } else {
    hdr = linuxkpi_acpi_find_table_unchecked(ACPI_SIG_VFCT, &csum_ok);
    if (!hdr) {
      char tables[192];
      linuxkpi_acpi_format_table_signatures(tables, sizeof(tables));
      kprintf("[INFO] LinuxKPI: amdgpu VFCT ACPI table not present for %04x:%04x (ACPI: %s)\n",
            adev->pdev->vendor, adev->pdev->device, tables);
      return false;
    }
    if (!csum_ok)
      kprintf("[WARN] LinuxKPI: ACPI VFCT table has invalid checksum, trying anyway\n");
  }

  tbl_size = hdr->length;
  if (tbl_size < sizeof(UEFI_ACPI_VFCT)) {
    dev_info(adev->dev,
             "ACPI VFCT table present but broken (too short #1), skipping\n");
    goto out;
  }

  vfct = (UEFI_ACPI_VFCT *)hdr;
  offset = vfct->VBIOSImageOffset;

  while (offset < tbl_size) {
    GOP_VBIOS_CONTENT *vbios = (GOP_VBIOS_CONTENT *)((char *)hdr + offset);
    VFCT_IMAGE_HEADER *vhdr = &vbios->VbiosHeader;

    if (tbl_size - offset < sizeof(VFCT_IMAGE_HEADER)) {
      dev_info(adev->dev, "ACPI VFCT image header truncated, skipping\n");
      goto out;
    }
    offset += sizeof(VFCT_IMAGE_HEADER);

    if (tbl_size - offset < vhdr->ImageLength) {
      dev_info(adev->dev, "ACPI VFCT image truncated, skipping\n");
      goto out;
    }
    offset += vhdr->ImageLength;

    if (vhdr->ImageLength && !linuxkpi_vfct_match(adev, vhdr)) {
      adev->bios = kmemdup(&vbios->VbiosContent, vhdr->ImageLength, GFP_KERNEL);
      if (!adev->bios)
        goto out;

      if (!linuxkpi_check_atom_bios(adev, vhdr->ImageLength)) {
        amdgpu_bios_release(adev);
        goto out;
      }

      adev->bios_size = vhdr->ImageLength;
      found = true;
      goto out;
    }
  }

  dev_info(adev->dev,
           "ACPI VFCT table present but no matching image found, skipping\n");

out:
  if (used_put)
    acpi_put_table(hdr);
  return found;
}

static bool linuxkpi_amdgpu_shadow_bios(struct amdgpu_device *adev) {
  const resource_size_t shadow_phys = 0xC0000;
  const size_t shadow_max = 0x20000;
  void __iomem *rom;
  uint8_t *buf;
  size_t rom_len;

  if ((adev->pdev->class >> 16) != PCI_BASE_CLASS_DISPLAY)
    return false;

  rom = ioremap(shadow_phys, shadow_max);
  if (!rom)
    return false;

  buf = kmalloc(shadow_max, GFP_KERNEL);
  if (!buf) {
    iounmap(rom);
    return false;
  }

  memcpy_fromio(buf, rom, shadow_max);
  iounmap(rom);

  if (buf[0] != 0x55 || buf[1] != 0xAA) {
    kprintf("[INFO] LinuxKPI: legacy shadow ROM 0xC0000 sig=%02x %02x\n",
          buf[0], buf[1]);
    kfree(buf);
    return false;
  }

  rom_len = buf[2] ? ((size_t)buf[2] << 9) : shadow_max;
  if (rom_len > shadow_max)
    rom_len = shadow_max;

  if (rom_len >= 0x20) {
    uint16_t pcir_off = (uint16_t)(buf[0x18] | (buf[0x19] << 8));
    if (pcir_off <= rom_len - 8 && !memcmp(buf + pcir_off, "PCIR", 4)) {
      uint16_t ven = (uint16_t)(buf[pcir_off + 4] | (buf[pcir_off + 5] << 8));
      if (ven != adev->pdev->vendor) {
        kprintf("[INFO] LinuxKPI: shadow ROM PCIR vendor %04x != %04x\n",
              ven, adev->pdev->vendor);
        kfree(buf);
        return false;
      }
    }
  }

  adev->bios = buf;
  if (!linuxkpi_check_atom_bios(adev, rom_len)) {
    kprintf("[INFO] LinuxKPI: legacy shadow ROM 0xC0000 failed AtomBIOS check (len=%zu)\n",
          rom_len);
    amdgpu_bios_release(adev);
    return false;
  }

  adev->bios_size = (uint32_t)rom_len;
  dev_info(adev->dev, "Fetched VBIOS from legacy shadow ROM (%u bytes)\n",
           adev->bios_size);
  return true;
}

#define LINUXKPI_VBIOS_MAX (256u * 1024u)

/* Accept a candidate image in a fresh kmalloc buffer: AtomBIOS-checked,
 * owned by adev on success, freed otherwise. */
static bool linuxkpi_take_bios(struct amdgpu_device *adev, uint8_t *buf,
                               size_t len, const char *source) {
  adev->bios = buf;
  if (!len || !linuxkpi_check_atom_bios(adev, len)) {
    kprintf("[INFO] LinuxKPI: %s VBIOS failed AtomBIOS check (len=%zu)\n",
            source, len);
    amdgpu_bios_release(adev);
    return false;
  }
  adev->bios_size = (uint32_t)len;
  dev_info(adev->dev, "Fetched VBIOS from %s (%u bytes)\n", source,
           adev->bios_size);
  return true;
}

/* User-supplied image (e.g. extracted on Linux from
 * /sys/kernel/debug/dri/N/amdgpu_vbios): amdgpu/vbios-VVVV-DDDD.bin. */
static bool linuxkpi_amdgpu_file_bios(struct amdgpu_device *adev) {
  char name[48];
  const struct firmware *fw = NULL;
  snprintf(name, sizeof(name), "amdgpu/vbios-%04x-%04x.bin",
           adev->pdev->vendor, adev->pdev->device);
  if (firmware_request_nowarn(&fw, name, adev->dev) || !fw)
    return false;
  size_t len = fw->size < LINUXKPI_VBIOS_MAX ? fw->size : LINUXKPI_VBIOS_MAX;
  uint8_t *buf = kmemdup(fw->data, len, GFP_KERNEL);
  release_firmware(fw);
  return buf && linuxkpi_take_bios(adev, buf, len, name);
}

/* Option ROM header at rom[0..avail): 0x55AA, PCIR naming vendor:device
 * with display base class. Returns the image size or 0. */
static size_t linuxkpi_rom_match(const uint8_t __iomem *rom, size_t avail,
                                 uint16_t vendor, uint16_t device) {
  if (avail < 0x200 || readb(rom) != 0x55 || readb(rom + 1) != 0xAA)
    return 0;
  size_t size = (size_t)readb(rom + 2) * 512u;
  uint16_t pcir = readw(rom + 0x18);
  if (size < 0x200 || size > avail || pcir < 0x1A || (size_t)pcir + 0x18 > size)
    return 0;
  if (readl(rom + pcir) != 0x52494350u /* "PCIR" */ ||
      readw(rom + pcir + 4) != vendor || readw(rom + pcir + 6) != device ||
      readb(rom + pcir + 0x0F) != PCI_BASE_CLASS_DISPLAY)
    return 0;
  return size;
}

/* What ACPI _ATRM returns on hybrid laptops: the dGPU ROM image the
 * firmware copied into a SystemMemory OperationRegion. Only regions the
 * DSDT/SSDTs declare with constant bounds are read, each through an
 * uncached ioremap() - never a blind walk of reserved RAM, which can hit
 * SMRAM or chipset windows and machine-check the CPU. */
static bool linuxkpi_amdgpu_atrm_region_bios(struct amdgpu_device *adev) {
  uint64_t base[16], len[16];
  unsigned n = acpi_find_sysmem_regions(0x8000, LINUXKPI_VBIOS_MAX, base, len,
                                        16);
  for (unsigned i = 0; i < n; i++) {
    /* Firmware RAM buffers live below the 32-bit MMIO hole. */
    if (base[i] < 0x100000 || base[i] + len[i] > 0xE0000000ULL)
      continue;
    const uint8_t __iomem *rom = ioremap(base[i], len[i]);
    if (!rom)
      continue;
    /* Insyde firmware lays the _ATRM buffer out as Field { RVBS, 32,
     * VBS1, ... }: a DWORD image size followed by the image itself, so the
     * ROM header sits at +4 (region length = 4 + image size). Others put
     * the image at +0. */
    size_t size = 0, off = 0;
    static const size_t offs[] = {0, 4};
    for (unsigned k = 0; k < ARRAY_SIZE(offs) && !size; k++) {
      off = offs[k];
      size = linuxkpi_rom_match(rom + off, len[i] - off, adev->pdev->vendor,
                                adev->pdev->device);
    }
    if (size && off == 4) {
      size_t rvbs = readl(rom);
      if (rvbs > size && rvbs <= len[i] - 4)
        size = rvbs;
    }
    uint8_t *buf = size ? kmalloc(size, GFP_KERNEL) : NULL;
    if (buf)
      memcpy_fromio(buf, rom + off, size);
    uint32_t head = readl(rom), head2 = readl(rom + 4);
    iounmap((void __iomem *)rom);
    kprintf("[INFO] LinuxKPI: ACPI SystemMemory region 0x%llx+0x%llx: %s "
            "(+%zu, %zu bytes; head %08x %08x)\n",
            (unsigned long long)base[i], (unsigned long long)len[i],
            size ? "matching option ROM" : "no option ROM", off, size, head,
            head2);
    if (buf && linuxkpi_take_bios(adev, buf, size, "ACPI ATRM region"))
      return true;
  }
  if (!n)
    kprintf("[INFO] LinuxKPI: no ROM-sized SystemMemory OperationRegion in "
            "DSDT/SSDTs\n");
  return false;
}

bool amdgpu_get_bios(struct amdgpu_device *adev) {
  if (!adev || !adev->pdev)
    return false;

  if (linuxkpi_amdgpu_acpi_vfct_bios(adev)) {
    dev_info(adev->dev, "Fetched VBIOS from VFCT (%u bytes)\n",
             adev->bios_size);
    adev->is_atom_fw = adev->asic_type >= CHIP_VEGA10;
    return true;
  }

  if (linuxkpi_original_amdgpu_get_bios(adev))
    return true;

  if (linuxkpi_amdgpu_shadow_bios(adev)) {
    adev->is_atom_fw = adev->asic_type >= CHIP_VEGA10;
    return true;
  }

  /* Hybrid-graphics dGPUs: no VFCT entry, empty ROM BAR, and _ATRM needs
   * the AML interpreter LinuxKPI does not have. */
  if (linuxkpi_amdgpu_file_bios(adev) ||
      linuxkpi_amdgpu_atrm_region_bios(adev)) {
    adev->is_atom_fw = adev->asic_type >= CHIP_VEGA10;
    return true;
  }

  return false;
}
#endif
