#ifndef FS_FAT_INTERNAL_H
#define FS_FAT_INTERNAL_H

#include <ascension/fs/fat.h>
#include <ascension/mm/heap.h>
#include <ascension/fs/vfs.h>
#include "lib/string.h"
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

/* Per-variant module operations.  FAT12, FAT16 and FAT32 each provide one
 * table in their own translation unit; the shared core dispatches through
 * this interface instead of sprinkling fat_type checks through the driver. */
typedef struct fat_variant_ops fat_variant_ops_t;
struct fat_variant_ops {
  uint8_t type;
  const char *name;
  bool fixed_root;  // FAT12/16 root directory occupies a fixed area
  bool has_fsinfo;  // FAT32 FSINFO sector
  uint32_t entry_mask;
  uint32_t entry_width; // bytes touched in the FAT for one entry (2 or 4)
  uint32_t eof_marker;
  uint32_t eof_min;
  uint32_t bad_marker;
  bool (*match_geometry)(const fat_bpb_t *bpb, uint32_t total_clusters);
  uint32_t (*fat_offset)(uint32_t cluster);
  uint32_t (*decode_entry)(uint32_t cluster, const uint8_t *buf,
                           uint32_t offset);
  void (*encode_entry)(uint32_t cluster, uint8_t *buf, uint32_t offset,
                       uint32_t value);
  void (*invalidate_fsinfo)(fat_mount_t *mnt);
};

/* Location of an on-disk directory entry.  cluster == 0 identifies an entry
 * in the fixed FAT12/FAT16 root directory, where index is relative to the
 * start of that directory.  Otherwise index is relative to the cluster. */
typedef struct {
  uint32_t cluster;
  uint32_t index;
  bool valid;
} fat_dir_slot_t;

/* First cluster of a deleted file, queued by its last close. */
typedef struct fat_orphan {
  struct fat_orphan *next;
  uint32_t cluster;
} fat_orphan_t;

/* One per file or directory: lookups of the same directory slot share the
 * node, so its size, first cluster and slot cannot go stale. */
typedef struct fat_node {
  vfs_node_t vfs;
  uint32_t parent_cluster;
  fat_dir_slot_t dir_slot;
  bool has_dir_entry;
  bool unlinked;        // name removed; dir_slot no longer belongs to this file
  fat_orphan_t *orphan; // set with unlinked: frees the chain on last close
  struct fat_node *next;
} fat_node_t;

static inline uint16_t fat_le16(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t fat_le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static inline void fat_store16(uint8_t *p, uint16_t value) {
  p[0] = (uint8_t)value;
  p[1] = (uint8_t)(value >> 8);
}

static inline void fat_store32(uint8_t *p, uint32_t value) {
  fat_store16(p, (uint16_t)value);
  fat_store16(p + 2, (uint16_t)(value >> 16));
}

static inline uint32_t fat_entry_cluster(const fat_mount_t *mnt,
                                         const fat_dir_entry_t *entry) {
  uint32_t c = entry->cluster_low;
  if (mnt->variant->type == 32)
    c |= ((uint32_t)entry->cluster_high << 16);
  return c;
}

/* Variant modules. */
extern const fat_variant_ops_t fat12_variant;
extern const fat_variant_ops_t fat16_variant;
extern const fat_variant_ops_t fat32_variant;
const fat_variant_ops_t *fat_variant_for_type(uint8_t type);
bool fat_variant_detect(const fat_bpb_t *bpb, uint32_t total_clusters,
                        const fat_variant_ops_t **out);

/* Mount lock (fat_lock.c). */
bool fat_lock(fat_mount_t *mnt);
void fat_unlock(fat_mount_t *mnt);
void fat_nodes_lock(fat_mount_t *mnt);
void fat_nodes_unlock(fat_mount_t *mnt);

/* Live nodes (fat.c). */
/* Internal: drop the mount lock, let another thread run, and start over. */
#define FAT_RETRY (-11)
int fat_live_ref(fat_mount_t *mnt, fat_dir_slot_t slot, fat_node_t **out);
bool fat_node_unlinked(const vfs_node_t *node);
void fat_free_orphans(fat_mount_t *mnt);

/* FAT table and cluster IO (fat_table.c). */
/* Follow a chain: 0 with *next set, 1 at end of chain, negative when the
 * entry cannot be read or is not a valid link.  Writers must not treat the
 * last case as end of chain: relinking there would cut off the file's tail. */
int fat_follow(fat_mount_t *mnt, uint32_t cluster, uint32_t *next);
int fat_rw_bpb_sectors(fat_mount_t *mnt, uint64_t bpb_lba, uint32_t count,
                       void *buffer, bool write);
uint32_t fat_entry_mask(const fat_mount_t *mnt);
uint32_t fat_eof_marker(const fat_mount_t *mnt);
bool fat_is_eof_cluster(const fat_mount_t *mnt, uint32_t cluster);
bool fat_is_valid_cluster(const fat_mount_t *mnt, uint32_t cluster);
int fat_read_entry(fat_mount_t *mnt, uint32_t cluster, uint32_t *value_out);
uint32_t fat_get_next_cluster(fat_mount_t *mnt, uint32_t cluster);
int fat_read_cluster(fat_mount_t *mnt, uint32_t cluster, void *buffer);
int fat_write_cluster(fat_mount_t *mnt, uint32_t cluster, void *buffer);
int fat_set_fat_entry(fat_mount_t *mnt, uint32_t cluster, uint32_t value);
uint32_t fat_alloc_cluster(fat_mount_t *mnt, uint32_t prev_cluster);
int fat_free_cluster_chain(fat_mount_t *mnt, uint32_t start_cluster);
int fat_cut_chain(fat_mount_t *mnt, uint32_t cluster);
int fat_statfs_impl(vfs_node_t *node, struct statfs_buf *buf);

/* Directory and node operations (fat_dir.c). */
bool fat_dir_is_fixed_root(const fat_mount_t *mnt, uint32_t cluster);
uint32_t fat_fixed_root_entries(const fat_mount_t *mnt);
int fat_read_dir_slot(fat_mount_t *mnt, fat_dir_slot_t slot,
                      fat_dir_entry_t *out);
int fat_write_dir_slot(fat_mount_t *mnt, fat_dir_slot_t slot,
                       const fat_dir_entry_t *in);
int fat_update_dir_entry(vfs_node_t *node);
void fat_sfn_to_str(const uint8_t raw[11], char out[13]);
struct dirent *fat_readdir_impl(vfs_node_t *node, uint64_t index);
vfs_node_t *fat_finddir_impl(vfs_node_t *node, char *name);
int fat_create_impl(vfs_node_t *parent, char *name, uint16_t permission);
int fat_mkdir_impl(vfs_node_t *parent, char *name, uint16_t permission);
int fat_unlink_impl(vfs_node_t *parent, char *name);
int fat_rmdir_impl(vfs_node_t *parent, char *name);
int fat_rename_impl(vfs_node_t *dir, char *old_name, char *new_name);

/* File operations (fat_file.c). */
uint32_t fat_read_impl(vfs_node_t *node, uint32_t offset, uint32_t size,
                       uint8_t *buffer);
uint32_t fat_write_impl(vfs_node_t *node, uint32_t offset, uint32_t size,
                        uint8_t *buffer);
int fat_truncate_impl(vfs_node_t *node, uint32_t new_size);

/* Core node and mount lifetime helpers (fat.c). */
void fat_unix_to_date_time(uint64_t unix_time, uint16_t *date, uint16_t *time);
vfs_node_t *fat_make_vfs_node(fat_mount_t *mnt, const fat_dir_entry_t *entry,
                              uint32_t cluster, const char *lfn_name,
                              uint32_t parent_cluster, fat_dir_slot_t dir_slot,
                              bool has_dir_entry);
void fat_mount_free(fat_mount_t *mnt);

#endif // FS_FAT_INTERNAL_H
