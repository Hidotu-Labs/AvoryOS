#include "drivers/storage/gpt.h"
#include "console/klog.h"
#include "drivers/storage/block.h"
#include "lib/string.h"
#include <ascension/mm/heap.h>

#define GPT_MAX_TABLE_BYTES (256 * 1024)








/* Calculate IEEE 802.3 standard 32-bit CRC */





const char *gpt_partition_type_str(uint8_t partition_type) {
  switch (partition_type) {
  case PART_TYPE_LINUX_ROOT:
    return "Linux root (x86-64)";
  case PART_TYPE_ESP:
    return "EFI System Partition";
  case PART_TYPE_LINUX_GENERIC:
    return "Linux generic filesystem";
  case PART_TYPE_LINUX_SWAP:
    return "Linux swap";
  case PART_TYPE_BASIC_DATA:
    return "Basic data";
  default:
    return "Generic/Unknown";
  }
}

enum pmbr_type {
  PMBR_ABSENT = 0,
  PMBR_VALID,
  PMBR_HYBRID,
};

struct rust_mbr_partition_pmbr {
  uint32_t start_lba;
  uint32_t total_sectors;
  uint8_t part_type;
  bool active;
};

struct rust_mbr_result_pmbr {
  bool valid;
  bool is_pmbr;
  bool is_hybrid_mbr;
  size_t count;
  struct rust_mbr_partition_pmbr partitions[4];
};

struct rust_gpt_header {
  uint32_t revision;
  uint32_t header_size;
  uint64_t current_lba;
  uint64_t first_usable_lba;
  uint64_t last_usable_lba;
  uint64_t partition_entry_lba;
  uint32_t num_partition_entries;
  uint32_t partition_entry_size;
  uint32_t partition_array_crc32;
};

struct rust_gpt_entry_parsed {
  uint64_t starting_lba;
  uint64_t ending_lba;
  uint64_t total_sectors;
  uint8_t type_guid[16];
  uint8_t partition_type;
  char partuuid[37];
  char partlabel[64];
};

extern bool rust_mbr_parse_sector(const uint8_t *sector, size_t len,
                                  struct rust_mbr_result_pmbr *out);
extern bool rust_gpt_validate_header(const uint8_t *sector, size_t sector_len,
                                     uint64_t expected_lba,
                                     uint64_t total_sectors,
                                     struct rust_gpt_header *out_hdr);
extern bool rust_gpt_crc32_matches(const uint8_t *buf, size_t len,
                                   uint32_t expected_crc);
extern bool rust_gpt_parse_entry(const uint8_t *entry, size_t entry_len,
                                 uint64_t first_usable, uint64_t last_usable,
                                 struct rust_gpt_entry_parsed *out);

static enum pmbr_type gpt_check_pmbr(struct block_device *dev, uint32_t sector_size) {
  uint8_t *mbr_buf = kmalloc(sector_size);
  if (!mbr_buf)
    return PMBR_ABSENT;

  if (dev->read_sectors(dev, 0, 1, mbr_buf) != 0) {
    kfree(mbr_buf);
    return PMBR_ABSENT;
  }

  struct rust_mbr_result_pmbr parsed;
  bool ok = rust_mbr_parse_sector(mbr_buf, sector_size, &parsed);
  kfree(mbr_buf);
  if (!ok)
    return PMBR_ABSENT;
  if (parsed.is_hybrid_mbr)
    return PMBR_HYBRID;
  if (parsed.is_pmbr)
    return PMBR_VALID;
  return PMBR_ABSENT;
}

static uint8_t *gpt_read_entries_rust(struct block_device *dev,
                                      const struct rust_gpt_header *hdr,
                                      uint32_t sector_size) {
  uint64_t total_bytes =
      (uint64_t)hdr->num_partition_entries * hdr->partition_entry_size;
  uint32_t num_sectors =
      (uint32_t)((total_bytes + sector_size - 1) / sector_size);

  uint8_t *buf = kmalloc(num_sectors * sector_size);
  if (!buf)
    return NULL;

  if (dev->read_sectors(dev, hdr->partition_entry_lba, num_sectors, buf) != 0) {
    kfree(buf);
    return NULL;
  }

  if (!rust_gpt_crc32_matches(buf, (size_t)total_bytes,
                              hdr->partition_array_crc32)) {
    kfree(buf);
    return NULL;
  }

  return buf;
}



struct partition_range {
  uint64_t start;
  uint64_t end;
};

/* Accepted ranges for the overlap check live on the heap. GPT_MAX_PARTITIONS
 * of them are 16 KiB - an entire thread kernel stack, which has no guard
 * page - and BLKRRPART runs this scan on the calling process's stack. The
 * frame landed in the physically adjacent page (a user heap page), and so did
 * every frame below it (block_add_partition_ex -> sysfs uevent), corrupting
 * that process's memory. */
static uint32_t gpt_range_cap(uint32_t num_entries) {
  if (num_entries > GPT_MAX_PARTITIONS)
    num_entries = GPT_MAX_PARTITIONS;
  return num_entries ? num_entries : 1;
}

int gpt_scan_partitions(struct block_device *dev) {
  if (!dev || !dev->read_sectors || dev->total_sectors < 34)
    return 0;

  uint32_t sector_size = dev->sector_size ? dev->sector_size : 512;

  // Check Protective MBR and warn if Hybrid MBR is detected
  enum pmbr_type pmbr = gpt_check_pmbr(dev, sector_size);
  if (pmbr == PMBR_HYBRID) {
    kprintf("[WARN] %s: Hybrid MBR detected! MBR and GPT partition tables may conflict.\n",
          dev->name);
  }

  uint8_t *hdr_buf = kmalloc(sector_size);
  if (!hdr_buf)
    return -1;

  struct rust_gpt_header active_hdr;
  uint8_t *entries = NULL;
  bool is_gpt = false;
  bool primary_corrupt = false;

  if (dev->read_sectors(dev, 1, 1, hdr_buf) == 0) {
    if (memcmp(hdr_buf, GPT_SIGNATURE, 8) == 0) {
      is_gpt = true;
      if (rust_gpt_validate_header(hdr_buf, sector_size, 1,
                                   dev->total_sectors, &active_hdr)) {
        entries = gpt_read_entries_rust(dev, &active_hdr, sector_size);
        if (!entries)
          primary_corrupt = true;
      } else {
        primary_corrupt = true;
      }
    }
  }

  if (!entries) {
    uint64_t backup_lba = dev->total_sectors - 1;
    if (dev->read_sectors(dev, backup_lba, 1, hdr_buf) == 0) {
      if (memcmp(hdr_buf, GPT_SIGNATURE, 8) == 0) {
        is_gpt = true;
        if (rust_gpt_validate_header(hdr_buf, sector_size, backup_lba,
                                     dev->total_sectors, &active_hdr)) {
          entries = gpt_read_entries_rust(dev, &active_hdr, sector_size);
          if (entries && primary_corrupt) {
            kprintf("%s", ("[WARN] Primary GPT corrupted. Recovered partition table "
                      "from Backup GPT!\n"));
          }
        }
      }
    }
  }

  kfree(hdr_buf);

  if (!entries) {
    if (is_gpt) {
      kprintf("%s", ("[FAIL] Both primary and backup GPT tables are corrupted!\n"));
    }
    return 0;
  }

  uint32_t range_cap = gpt_range_cap(active_hdr.num_partition_entries);
  struct partition_range *ranges = kmalloc(range_cap * sizeof(*ranges));
  if (!ranges) {
    kfree(entries);
    return -1;
  }
  int range_count = 0;
  int count = 0;

  for (uint32_t i = 0; i < active_hdr.num_partition_entries; i++) {
    const uint8_t *raw_entry =
        entries + ((size_t)i * active_hdr.partition_entry_size);
    struct rust_gpt_entry_parsed pe;
    if (!rust_gpt_parse_entry(raw_entry, active_hdr.partition_entry_size,
                              active_hdr.first_usable_lba,
                              active_hdr.last_usable_lba, &pe)) {
      continue;
    }

    bool overlap = false;
    for (int r = 0; r < range_count; r++) {
      if (!(pe.ending_lba < ranges[r].start ||
            pe.starting_lba > ranges[r].end)) {
        overlap = true;
        break;
      }
    }
    if (overlap) {
      kprintf("%s", ("[WARN] GPT partition overlap detected, skipping entry\n"));
      continue;
    }

    struct partition_meta meta = {
        .partuuid = pe.partuuid,
        .partlabel = pe.partlabel,
        .type_guid = pe.type_guid,
        .partition_type = pe.partition_type,
    };

    if (block_add_partition_ex(dev, i + 1, pe.starting_lba, pe.total_sectors,
                               &meta) == 0) {
      if ((uint32_t)range_count < range_cap) {
        ranges[range_count].start = pe.starting_lba;
        ranges[range_count].end = pe.ending_lba;
        range_count++;
      }
      kprintf("[  OK  ] %s: GPT part %u: \"%s\" [PARTUUID=%s] (%s)\n",
            dev->name, i + 1,
            pe.partlabel[0] ? pe.partlabel : "(unlabeled)",
            pe.partuuid, gpt_partition_type_str(pe.partition_type));
      count++;
    }
  }

  kfree(ranges);
  kfree(entries);
  return count;
}
