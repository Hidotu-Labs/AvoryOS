#include <ascension/drivers/cpu/cpu_drivers.h>
#include <ascension/fs/sysfs.h>
#include "cpu_temp.h"
#include "drivers/pci/pci.h"
#include "../../console/klog.h"
#include "../../lib/string.h"
#include "../../lock/spinlock.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define K10TEMP_SMN_INDEX 0x60U
#define K10TEMP_SMN_DATA 0x64U
#define K10TEMP_REG_REPORTED_TEMP 0xA4U
#define K10TEMP_ZEN_REPORTED_TEMP_BASE 0x00059800U

struct k10temp_ctx {
  struct pci_device *pci;
  bool use_smn;
  bool zen_adjust;
  uint32_t temp_reg;
};

static struct k10temp_ctx k10temp_ctx;
static struct cpu_temp_sensor k10temp_sensor;
static struct cpu_temp_device k10temp_hwmon;
static spinlock_t k10temp_smn_lock = SPINLOCK_INIT;

int k10temp_decode_temp_mc(uint32_t reg, bool zen_adjust) {
  int temp = (int)((reg >> 21) * 125U);
  bool tj_sel3 = ((reg >> 16) & 3U) == 3U;
  if ((zen_adjust && (reg & (1U << 19))) || tj_sel3)
    temp -= 49000;
  return temp;
}

static bool k10temp_smn_read(struct pci_device *dev, uint32_t address,
                             uint32_t *value) {
  if (!dev || !value)
    return false;
  spinlock_acquire(&k10temp_smn_lock);
  pci_config_write32(dev->bus, dev->slot, dev->func, K10TEMP_SMN_INDEX,
                     address);
  uint32_t val = pci_config_read32(dev->bus, dev->slot, dev->func,
                                   K10TEMP_SMN_DATA);
  spinlock_release(&k10temp_smn_lock);
  *value = val;
  return val != 0xFFFFFFFFU;
}

static int k10temp_read_mc(void *ctx, int *out_mc) {
  struct k10temp_ctx *data = ctx;
  if (!data || !data->pci || !out_mc)
    return -22;
  uint32_t reg = 0;
  if (data->use_smn) {
    if (!k10temp_smn_read(data->pci, data->temp_reg, &reg))
      return -5; /* EIO */
  } else {
    reg = pci_config_read32(data->pci->bus, data->pci->slot, data->pci->func,
                            (uint16_t)data->temp_reg);
    if (reg == 0xFFFFFFFFU)
      return -5; /* EIO */
  }
  *out_mc = k10temp_decode_temp_mc(reg, data->zen_adjust);
  return 0;
}

/* Zen SMN index/data lives in function 0 of the AMD root complex (00:00.0). */
static struct pci_device *k10temp_find_root_bridge(void) {
  uint32_t count = pci_get_device_count();
  for (uint32_t i = 0; i < count; i++) {
    struct pci_device *dev = asc_pci_get_device(i);
    if (!dev)
      continue;
    bool amd = dev->vendor_id == 0x1022U || dev->vendor_id == 0x1d94U;
    if (!amd || dev->class_code != 0x06U || dev->subclass != 0x00U)
      continue;
    if (dev->bus == 0 && dev->slot == 0 && dev->func == 0)
      return dev;
  }
  return NULL;
}

/* Pre-Zen northbridge misc function 3 carries the reported-temperature
 * register at config offset 0xA4. */
static struct pci_device *k10temp_find_nb_misc(void) {
  uint32_t count = pci_get_device_count();
  for (uint32_t i = 0; i < count; i++) {
    struct pci_device *dev = asc_pci_get_device(i);
    if (!dev)
      continue;
    bool amd = dev->vendor_id == 0x1022U || dev->vendor_id == 0x1d94U;
    if (!amd || dev->bus != 0 || dev->func != 3)
      continue;
    if (dev->slot >= 0x18 && dev->slot < 0x20)
      return dev;
  }
  return NULL;
}

static void k10temp_cpu_info(char *vendor, size_t vendor_size,
                             uint32_t *family, uint32_t *model) {
  uint32_t max_leaf = 0, ebx = 0, ecx = 0, edx = 0;
  uint32_t a = 0, b = 0, c = 0, d = 0;
  __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0)
                   : "memory");
  memcpy(vendor, &b, 4);
  memcpy(vendor + 4, &d, 4);
  memcpy(vendor + 8, &c, 4);
  if (vendor_size > 12)
    vendor[12] = '\0';
  (void)max_leaf;
  (void)ebx;
  (void)ecx;
  (void)edx;

  __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0)
                   : "memory");
  uint32_t fam = (a >> 8) & 0xFU;
  uint32_t mod = (a >> 4) & 0xFU;
  if (fam == 0xFU)
    fam += (a >> 20) & 0xFFU;
  if (fam == 0x6U || fam == 0xFU)
    mod += ((a >> 16) & 0xFU) << 4;
  *family = fam;
  *model = mod;
}

int k10temp_init(void) {
  char vendor[16] = {0};
  uint32_t family = 0, model = 0;
  k10temp_cpu_info(vendor, sizeof(vendor), &family, &model);
  if (strcmp(vendor, "AuthenticAMD") != 0 &&
      strcmp(vendor, "HygonGenuine") != 0)
    return 0;

  memset(&k10temp_ctx, 0, sizeof(k10temp_ctx));
  bool zen = family == 0x17U || family == 0x18U || family == 0x19U ||
             family == 0x1AU;
  const char *kind = NULL;

  if (zen) {
    struct pci_device *dev = k10temp_find_root_bridge();
    if (!dev)
      return 0;
    uint32_t probe = 0;
    if (!k10temp_smn_read(dev, K10TEMP_ZEN_REPORTED_TEMP_BASE, &probe))
      return 0;
    k10temp_ctx = (struct k10temp_ctx){
        .pci = dev,
        .use_smn = true,
        .zen_adjust = true,
        .temp_reg = K10TEMP_ZEN_REPORTED_TEMP_BASE,
    };
    kind = "SMN";
  } else if (family >= 0x10U && family <= 0x16U) {
    struct pci_device *dev = k10temp_find_nb_misc();
    if (!dev)
      return 0;
    uint32_t probe = pci_config_read32(dev->bus, dev->slot, dev->func,
                                       K10TEMP_REG_REPORTED_TEMP);
    if (probe == 0xFFFFFFFFU)
      return 0;
    k10temp_ctx = (struct k10temp_ctx){
        .pci = dev,
        .use_smn = false,
        .zen_adjust = false,
        .temp_reg = K10TEMP_REG_REPORTED_TEMP,
    };
    kind = "PCI";
  } else {
    return 0;
  }

  k10temp_sensor = (struct cpu_temp_sensor){
      .label = "Tctl",
      .read_mc = k10temp_read_mc,
      .ctx = &k10temp_ctx,
      .crit_mc = 0,
  };
  int rc = cpu_temp_register_hwmon(&k10temp_hwmon, "k10temp", &k10temp_sensor,
                                   1);
  if (rc) {
    kprintf("[WARN] k10temp: cannot publish hwmon (%d)\n", rc);
    return rc;
  }
  kprintf("[OK] k10temp: %s (Tctl, %s, family 0x%x model 0x%x)\n",
          k10temp_hwmon.dev_name, kind, family, model);
  return 0;
}
