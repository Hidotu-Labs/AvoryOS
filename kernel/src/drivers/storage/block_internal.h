/* Shared by block.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_STORAGE_BLOCK_INTERNAL_H
#define SRC_DRIVERS_STORAGE_BLOCK_INTERNAL_H

#include "drivers/storage/block.h"
#include "drivers/storage/gpt.h"
#include "drivers/storage/mbr.h"
#include <stddef.h>
#include <ascension/fs/devfs.h>
#include <ascension/fs/sysfs.h>
#include "lock/spinlock.h"
#include <ascension/fs/ramfs.h>
#include <ascension/fs/vfs.h>
#include "lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/vmm.h>
#include "arch/uaccess.h"

// Partition Wrapper

struct partition_wrapper {
  struct block_device *parent;
  uint64_t start_lba;
  int index; /* 1-based table slot, the BLKPG pno */
};

extern bool devfs_is_ready(void);

extern struct block_device *block_registered[BLOCK_MAX_DEVICES];
extern int num_devices;
extern spinlock_t block_table_lock;
uint32_t block_vfs_read(struct vfs_node *node, uint32_t offset,
                               uint32_t size, uint8_t *buffer);
uint32_t block_vfs_write(struct vfs_node *node, uint32_t offset,
                                uint32_t size, uint8_t *buffer);
int block_add_partition_ex(struct block_device *parent, int part_index,
                           uint64_t start_lba, uint64_t total_sectors,
                           const struct partition_meta *meta);
bool block_is_partition(const struct block_device *dev);
struct block_device *block_find_partition(struct block_device *disk, int pno);
bool block_is_mounted(const struct block_device *dev);
void block_put(struct block_device *dev);
int block_register(struct block_device *dev);
int block_flush(struct block_device *dev);
int block_read_batch(struct block_device *dev, struct block_io_req *reqs,
                     unsigned n);
int block_write_batch(struct block_device *dev, struct block_io_req *reqs,
                      unsigned n);

static inline struct block_device *partition_parent(const struct block_device *dev) {
  const struct partition_wrapper *wrap =
      (const struct partition_wrapper *)dev->driver_data;
  return wrap ? wrap->parent : NULL;
}

/* Batch members must each get a verdict, even when the whole batch fails. */
static inline void block_batch_fail(struct block_io_req *reqs, unsigned n) {
  for (unsigned i = 0; i < n; i++)
    reqs[i].result = -1;
}

#endif
