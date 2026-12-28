/* Shared by hibernate.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_POWER_HIBERNATE_INTERNAL_H
#define SRC_POWER_HIBERNATE_INTERNAL_H

#include "../apic/lapic.h"
#include "hibernate.h"
#include "suspend.h"
#include "../acpi/acpi.h"
#include "../apic/lapic_timer.h"
#include "../console/klog.h"
#include "../console/console.h"
#include "../drivers/manager/device.h"
#include "../drivers/pci/pci.h"
#include "../drivers/storage/block.h"
#include "../drivers/storage/nvme.h"
#include "../hal/hal.h"
#include "../lib/string.h"
#include <ascension/fs/vfs.h>
#include <ascension/mm/pmm.h>
#include "../mm/pmm/pmm_internal.h"
#include <ascension/mm/vmm.h>
#include <ascension/mm/zram.h>
#include <ascension/sched/sched.h>
#include "../smp/smp.h"

#define HIBERNATE_MAX_SECTOR_SIZE 4096u
#define HIBERNATE_AP_TIMEOUT_MS   1000u

struct hibernate_copy_op {
  uint64_t src_phys;
  uint64_t dst_phys;
};

#define HIBERNATE_OPS_PER_PAGE 255u

struct hibernate_ops_page {
  struct hibernate_copy_op entries[HIBERNATE_OPS_PER_PAGE];
  uint32_t count;
  uint32_t pad;
  uint64_t next_phys;
};

extern const char *kernel_boot_cmdline;
extern const uint8_t hibernate_reloc_trampoline_start[];
extern const uint8_t hibernate_reloc_trampoline_end[];
extern void sys_sync_all_open_files(void);
extern int power_s4_enter_arch(void);
extern void hibernate_switch_ctx_stub(void);

uint32_t hibernate_crc32_update(uint32_t crc, const void *data, size_t len);
struct block_device *hibernate_find_target(void);
bool hibernate_header_valid(const struct hibernate_header *hdr,
                            uint64_t dev_total_sectors, uint32_t sector_size);
int hibernate_read_header(struct block_device *dev,
                          struct hibernate_header *out);
int hibernate_invalidate_header(struct block_device *dev);

#endif
