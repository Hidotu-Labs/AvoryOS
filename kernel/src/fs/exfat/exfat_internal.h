/* Shared by exfat.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_EXFAT_EXFAT_INTERNAL_H
#define SRC_FS_EXFAT_EXFAT_INTERNAL_H

#include <ascension/fs/exfat.h>
#include "arch/uaccess.h"
#include "console/klog.h"
#include "drivers/timer/rtc.h"
#include "lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/sched/sched.h>
#include <ascension/fs/vfs.h>
#include <linux/errno.h>
#include <stddef.h>
#define EXFAT_TYPE_BITMAP 0x81
#define EXFAT_TYPE_FILE 0x85
#define EXFAT_TYPE_STREAM 0xC0
#define EXFAT_TYPE_NAME 0xC1

#define EXFAT_ATTR_READONLY 0x0001
#define EXFAT_ATTR_DIR 0x0010
#define EXFAT_FLAG_NO_FAT_CHAIN 0x02
#define EXFAT_ENTRY_SIZE 32u
#define EXFAT_MAX_ENTRIES 19u
#define EXFAT_EOC 0xFFFFFFFFu

typedef struct {
  exfat_mount_t *mnt;
  uint32_t cluster;
  bool contig;
  uint32_t offset_in_cluster;
  uint32_t entries_per_cluster;
  uint8_t *buf;
  uint32_t clusters_left;
  bool bounded;
  int error;
  bool eod;
} exfat_dir_cursor_t;

typedef struct {
  uint64_t slots[EXFAT_MAX_ENTRIES];
  uint8_t count;
} exfat_entry_location_t;

typedef struct {
  char name[768];
  exfat_entry_location_t location;
  uint32_t first_cluster;
  uint64_t valid_data_length;
  uint64_t data_length;
  uint16_t attributes;
  bool contig;
  bool checksum_ok;
  uint32_t ctime;
  uint32_t mtime;
  uint32_t atime;
} exfat_entry_info_t;

typedef struct exfat_node {
  vfs_node_t node;
  exfat_entry_location_t location;
  struct exfat_node *next;
  uint32_t parent_cluster;
  uint64_t data_length;
  uint64_t valid_data_length;
  bool fat_verified;
  bool unlinked;
} exfat_node_t;

typedef struct exfat_sector_change {
  struct exfat_sector_change *next;
  uint64_t lba;
  uint8_t data[]; /* original sector followed by the proposed sector */
} exfat_sector_change_t;

typedef struct {
  exfat_mount_t *mnt;
  exfat_sector_change_t *changes;
  uint8_t *read_cache;
  uint64_t cached_lba;
  int error;
  int orphan_delta;
} exfat_transaction_t;

typedef struct {
  uint32_t first;
  uint64_t length;
  uint64_t valid;
  bool contiguous;
} exfat_stream_t;

extern spinlock_t exfat_mount_lock;
extern exfat_mount_t *exfat_mounts;
void exfat_mount_free(exfat_mount_t *mnt);
int exfat_read_vol_sectors(exfat_mount_t *mnt, uint64_t vol_lba,
                                  uint32_t count, void *buffer);
uint32_t exfat_next_cluster(exfat_mount_t *mnt, uint32_t cluster,
                                   bool contig);
int exfat_utf8_to_utf16(const char *name, uint16_t *out, bool creating);
int exfat_cursor_init(exfat_dir_cursor_t *cur, exfat_mount_t *mnt,
                             uint32_t cluster, bool contig);
const uint8_t *exfat_cursor_raw_next(exfat_dir_cursor_t *cur);
bool exfat_cursor_next_item(exfat_dir_cursor_t *cur,
                                   exfat_entry_info_t *out);
uint32_t exfat_read_impl(vfs_node_t *node, uint64_t offset,
                                uint32_t size, uint8_t *buffer);
int exfat_lock(exfat_mount_t *mnt, bool interruptible);
uint8_t *exfat_tx_sector(exfat_transaction_t *tx, uint64_t lba,
                                 bool modify);
int exfat_tx_commit(exfat_transaction_t *tx);
uint32_t exfat_tx_fat(exfat_transaction_t *tx, uint32_t cluster,
                             bool modify, uint32_t value);
void exfat_apply_stream(exfat_node_t *entry, const exfat_stream_t *stream);
int exfat_validate_stream(exfat_transaction_t *tx, exfat_node_t *entry);
int exfat_resize_stream(exfat_transaction_t *tx, exfat_stream_t *stream,
                                uint64_t length);
int exfat_load_set(exfat_transaction_t *tx,
                          const exfat_entry_location_t *location,
                          uint8_t set[EXFAT_MAX_ENTRIES][EXFAT_ENTRY_SIZE]);
int exfat_store_set(exfat_transaction_t *tx,
                           const exfat_entry_location_t *location,
                           uint8_t set[EXFAT_MAX_ENTRIES][EXFAT_ENTRY_SIZE]);
unsigned exfat_month_days(unsigned year, unsigned month);
uint32_t exfat_disk_time(uint64_t timestamp);
int exfat_update_stream(exfat_transaction_t *tx, const exfat_node_t *entry,
                                const exfat_stream_t *stream, uint32_t now);
uint32_t exfat_write_file(vfs_node_t *node, uint64_t offset,
                                 uint32_t size, uint8_t *buffer,
                                 uint64_t *append_end, bool writeback);
uint32_t exfat_write_impl(vfs_node_t *node, uint64_t offset,
                                 uint32_t size, uint8_t *data);
uint32_t exfat_append_impl(vfs_node_t *node, uint32_t size, uint8_t *data,
                                  uint64_t *end);
int exfat_truncate_impl(vfs_node_t *node, uint64_t length);
int exfat_dir_init(exfat_dir_cursor_t *cur, vfs_node_t *dir);
int exfat_lookup_info(vfs_node_t *dir, const char *name,
                              exfat_entry_info_t *info);
int exfat_find_slots(exfat_transaction_t *tx, vfs_node_t *dir,
                             uint8_t count, exfat_entry_location_t *location,
                             exfat_stream_t *grown);
void exfat_set_name(exfat_mount_t *mnt,
                           uint8_t set[EXFAT_MAX_ENTRIES][EXFAT_ENTRY_SIZE],
                           const uint16_t *name, unsigned length);
int exfat_create_impl(vfs_node_t *node, char *name, uint16_t permission);
int exfat_mkdir_impl(vfs_node_t *node, char *name, uint16_t permission);
void exfat_node_destroy(vfs_node_t *node);
void exfat_set_dir_ops(vfs_node_t *node, exfat_mount_t *mnt);
struct dirent *exfat_readdir_impl(vfs_node_t *node, uint64_t index);
vfs_node_t *exfat_finddir_impl(vfs_node_t *node, char *name);

static inline uint16_t exfat_le16(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t exfat_le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static inline uint64_t exfat_le64(const uint8_t *p) {
  return (uint64_t)exfat_le32(p) | ((uint64_t)exfat_le32(p + 4) << 32);
}

static inline void exfat_store16(uint8_t *p, uint16_t value) {
  p[0] = (uint8_t)value;
  p[1] = (uint8_t)(value >> 8);
}

static inline void exfat_store32(uint8_t *p, uint32_t value) {
  exfat_store16(p, (uint16_t)value);
  exfat_store16(p + 2, (uint16_t)(value >> 16));
}

static inline uint16_t exfat_entry_checksum(uint16_t sum, const uint8_t *entry,
                                     bool primary) {
  for (unsigned i = 0; i < 32; i++) {
    if (!primary || (i != 2 && i != 3))
      sum = (uint16_t)((sum >> 1) + ((sum & 1u) << 15) + entry[i]);
  }
  return sum;
}

static inline void exfat_mount_put(exfat_mount_t *mnt) {
  if (__atomic_sub_fetch(&mnt->refs, 1, __ATOMIC_ACQ_REL) == 0)
    exfat_mount_free(mnt);
}

static inline int exfat_write_sector(exfat_mount_t *mnt, uint64_t lba, const void *buffer) {
  uint32_t dev_size = mnt->dev->sector_size ? mnt->dev->sector_size : 512;
  uint32_t scale = mnt->bytes_per_sector / dev_size;
  if (!scale || lba >= mnt->volume_length || lba > UINT64_MAX / scale)
    return -EIO;
  return block_write_fua(mnt->dev, lba * scale, scale, buffer);
}

static inline bool exfat_is_valid_cluster(const exfat_mount_t *mnt, uint32_t cluster) {
  return cluster >= 2 && cluster < mnt->cluster_count + 2;
}

static inline uint64_t exfat_cluster_lba(const exfat_mount_t *mnt, uint32_t cluster) {
  return (uint64_t)mnt->cluster_heap_offset +
         (uint64_t)(cluster - 2u) * mnt->sectors_per_cluster;
}

static inline int exfat_read_cluster(exfat_mount_t *mnt, uint32_t cluster,
                              void *buffer) {
  if (!exfat_is_valid_cluster(mnt, cluster))
    return -1;
  uint64_t lba = exfat_cluster_lba(mnt, cluster);
  return exfat_read_vol_sectors(mnt, lba, mnt->sectors_per_cluster, buffer);
}

static inline void exfat_cursor_free(exfat_dir_cursor_t *cur) {
  kfree(cur->buf);
  cur->buf = NULL;
}

static inline int exfat_begin_write(exfat_mount_t *mnt) {
  return exfat_lock(mnt, true);
}

static inline void exfat_end_write(exfat_mount_t *mnt) {
  spinlock_acquire(&mnt->write_lock);
  mnt->writing = false;
  wait_queue_wake_all(&mnt->write_waiters);
  spinlock_release(&mnt->write_lock);
}

static inline void exfat_tx_discard(exfat_transaction_t *tx) {
  while (tx->changes) {
    exfat_sector_change_t *sector = tx->changes;
    tx->changes = sector->next;
    kfree(sector);
  }
  kfree(tx->read_cache);
}

static inline exfat_stream_t exfat_node_stream(const exfat_node_t *entry) {
  return (exfat_stream_t){entry->node.impl, entry->data_length,
                         entry->valid_data_length,
                         (entry->node.flags & FS_EXFAT_CONTIG) != 0};
}

static inline uint8_t *exfat_tx_slot(exfat_transaction_t *tx, uint64_t position,
                              bool modify) {
  uint32_t size = tx->mnt->bytes_per_sector;
  uint8_t *sector = exfat_tx_sector(tx, position / size, modify);
  return sector ? sector + position % size : NULL;
}

static inline uint8_t exfat_disk_cs(uint32_t ts) {
  return (ts >= 315532800u && (ts & 1u)) ? 100u : 0u;
}

static inline bool exfat_is_root(exfat_mount_t *mnt, vfs_node_t *dir) {
  return dir->impl == mnt->root_cluster;
}

#endif
