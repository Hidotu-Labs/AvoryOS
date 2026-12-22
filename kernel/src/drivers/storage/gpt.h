#ifndef STORAGE_GPT_H
#define STORAGE_GPT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "drivers/storage/block.h"

#define GPT_SIGNATURE "EFI PART"
#define GPT_MAX_PARTITIONS 1024

/* The GPT header/entry layouts are parsed in Rust (kernel/rust/src/storage);
 * the C side only consumes the parsed results. */

/* Return human-readable string for partition type */
const char *gpt_partition_type_str(uint8_t partition_type);

/* Scan and register GPT partitions on a block device.
 * Checks primary GPT, verifies CRC32 checksums, falls back to backup GPT
 * if primary is corrupted, validates partition intervals, and registers
 * child block devices via block_add_partition_ex.
 *
 * Returns number of partitions registered (>0 on success, 0 if not GPT, <0 on error). */
int gpt_scan_partitions(struct block_device *dev);

#endif /* STORAGE_GPT_H */
