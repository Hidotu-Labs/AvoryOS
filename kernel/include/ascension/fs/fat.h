#ifndef FS_FAT_H
#define FS_FAT_H

#include "drivers/storage/block.h"
#include <ascension/fs/vfs.h>
#include <ascension/sched/wait.h>
#include <stdbool.h>
#include <stdint.h>

/* Unified FAT12/FAT16/FAT32 driver.
 *
 * The on-disk type is selected from the BPB geometry, matching the FAT
 * specification's cluster-count thresholds.  All three variants share the
 * same directory, LFN, file and allocation code paths. */

#define FAT12_EOF_MARKER 0x0FFF
#define FAT12_BAD_MARKER 0x0FF7
#define FAT12_EOF_CLUSTER_MIN 0x0FF8
#define FAT12_BAD_CLUSTER 0x0FF7

#define FAT16_EOF_MARKER 0xFFFF
#define FAT16_BAD_MARKER 0xFFF7
#define FAT16_EOF_CLUSTER_MIN 0xFFF8
#define FAT16_BAD_CLUSTER 0xFFF7

#define FAT32_EOF_MARKER 0x0FFFFFFF
#define FAT32_BAD_MARKER 0x0FFFFFF7
#define FAT32_EOF_CLUSTER_MIN 0x0FFFFFF8
#define FAT32_BAD_CLUSTER 0x0FFFFFF7

/* FAT12/16 BPB (common 36-byte BIOS Parameter Block). */
typedef struct __attribute__((packed)) {
  uint8_t jmp_boot[3];       // Jump instruction
  uint8_t oem_name[8];       // OEM name
  uint16_t bytes_per_sector; // Bytes per sector (512, 1024, 2048, 4096)
  uint8_t
      sectors_per_cluster; // Sectors per cluster (1, 2, 4, 8, 16, 32, 64, 128)
  uint16_t reserved_sectors;  // Reserved sectors from sector 0
  uint8_t num_fats;           // Number of FATs (usually 2)
  uint16_t root_entry_count;  // Number of root directory entries
  uint16_t total_sectors_16;  // Total sectors if < 65536
  uint8_t media_type;         // Media type (0xF8 for fixed disk)
  uint16_t fat_size_16;       // Sectors per FAT (FAT12/16)
  uint16_t sectors_per_track; // Sectors per track
  uint16_t num_heads;         // Number of heads
  uint32_t hidden_sectors;    // Hidden sectors
  uint32_t total_sectors_32;  // Total sectors (if total_sectors_16 is 0)
} fat_bpb_t;

/* Extended BIOS Parameter Block as laid out in a FAT32 boot sector.
 * FAT12/16 have a shorter EBPB in the same 512-byte sector; only the common
 * BPB fields are interpreted for those variants. */
typedef struct __attribute__((packed)) {
  uint32_t fat_size_32;        // Sectors per FAT (FAT32)
  uint16_t ext_flags;          // Extended flags
  uint16_t fs_version;         // Filesystem version (0:0)
  uint32_t root_cluster;       // First cluster of root directory (FAT32)
  uint16_t fs_info_sector;     // Sector number of FSINFO structure
  uint16_t backup_boot_sector; // Sector number of backup boot sector
  uint8_t reserved[12];        // Reserved
  uint8_t drive_number;        // Drive number
  uint8_t reserved1;           // Reserved
  uint8_t boot_signature;      // Extended boot signature (0x29)
  uint32_t volume_serial;      // Volume serial number
  uint8_t volume_label[11];    // Volume label
  uint8_t fs_type[8];          // "FAT32   "
} fat_ebpb_t;

typedef struct __attribute__((packed)) {
  fat_bpb_t bpb;
  fat_ebpb_t ebpb;
  uint8_t boot_code[420]; // Boot code
  uint16_t signature;     // Boot signature (0xAA55)
} fat_boot_sector_t;

#define FAT_ATTR_READ_ONLY 0x01
#define FAT_ATTR_HIDDEN 0x02
#define FAT_ATTR_SYSTEM 0x04
#define FAT_ATTR_VOLUME_ID 0x08
#define FAT_ATTR_DIRECTORY 0x10
#define FAT_ATTR_ARCHIVE 0x20
#define FAT_ATTR_LFN 0x0F // LFN entry marker (RHSV bits set)

typedef struct __attribute__((packed)) {
  uint8_t name[11];          // 8.3 filename (space-padded)
  uint8_t attr;              // Attributes
  uint8_t reserved;          // Reserved (used for NTRes)
  uint8_t create_time_tenth; // Creation time, tenths of a second
  uint16_t create_time;      // Creation time
  uint16_t create_date;      // Creation date
  uint16_t last_access_date; // Last access date
  uint16_t cluster_high;     // High 16 bits of first cluster (FAT32)
  uint16_t modify_time;      // Modification time
  uint16_t modify_date;      // Modification date
  uint16_t cluster_low;      // Low 16 bits of first cluster
  uint32_t file_size;        // File size in bytes
} fat_dir_entry_t;

#define FAT_LFN_LAST_ENTRY 0x40 // Last LFN entry in sequence

typedef struct __attribute__((packed)) {
  uint8_t seq;       // Sequence number (OR with 0x40 for last)
  uint16_t name1[5]; // First 5 characters of name portion
  uint8_t attr;      // Always 0x0F for LFN
  uint8_t type;      // Always 0
  uint8_t checksum;  // Checksum of SFN
  uint16_t name2[6]; // Next 6 characters
  uint16_t reserved; // Always 0
  uint16_t name3[2]; // Last 2 characters
} fat_lfn_entry_t;

typedef struct __attribute__((packed)) {
  uint32_t lead_signature;   // 0x41615252
  uint8_t reserved1[480];    // Reserved
  uint32_t struct_signature; // 0x61417272
  uint32_t free_clusters;    // Count of free clusters (0xFFFFFFFF if unknown)
  uint32_t next_free;        // First free cluster hint
  uint8_t reserved2[12];     // Reserved
  uint32_t trail_signature;  // 0xAA550000
} fat_fsinfo_t;

struct fat_variant_ops;
struct fat_node;
struct fat_orphan;
struct thread;

typedef struct fat_mount {
  struct block_device *dev; // Must stay first (sys_stat.c st_dev lookup)
  const struct fat_variant_ops *variant; // FAT12/FAT16/FAT32 module
  fat_boot_sector_t boot;   // Cached boot sector
  uint32_t bytes_per_sector;
  uint32_t sectors_per_cluster;
  uint32_t bytes_per_cluster;
  uint32_t fat_start_sector;  // First sector of the (active) FAT
  uint32_t fat_copies;        // FATs to keep in step, from fat_start_sector
  uint32_t fat_size_sectors;  // Size of one FAT in sectors
  uint32_t data_start_sector; // First sector of data area
  uint32_t root_cluster;      // Root directory cluster (FAT32) or 0 (FAT12/16)
  uint32_t root_dir_start;    // First sector of fixed root directory (FAT12/16)
  uint32_t root_dir_sectors;  // Sectors in fixed root directory
  uint32_t root_entry_count;  // Entries in fixed root directory
  uint32_t total_clusters;    // Total data clusters
  uint8_t fat_type;           // 12, 16, or 32
  bool read_only;
  vfs_node_t *root_node; // VFS node for root directory
  /* One for the mount plus one per node made by fat_make_vfs_node() and
   * not yet released.  The last fat_mount_put() frees the state.  While
   * mounted, refs - 1 is the in-place umount busy count (fat_live_nodes). */
  uint32_t refs;
  uint32_t next_free_hint;
  bool fsinfo_invalidated;
  vfs_node_t *cursor_node;
  uint32_t cursor_offset;
  uint32_t cursor_cluster;
  uint32_t fat_cache_sector;
  bool fat_cache_valid;
  uint8_t *fat_cache_buf;

  /* Serializes every operation on the mount; see fat_lock.c. */
  spinlock_t lock;
  bool busy;
  struct thread *owner;
  wait_queue_t waiters;

  /* Live nodes and the chains of deleted files whose last reference is gone,
   * both under nodes_lock (taken inside the mount lock, never around it). */
  spinlock_t nodes_lock;
  struct fat_node *nodes;
  struct fat_orphan *orphans;
  struct fat_mount *next; // fat_mounts list
} fat_mount_t;

/* Native x86_64 VFAT directory ioctl ABI. Names are lengths, not record sizes. */
struct fat_ioctl_dirent {
  uint64_t ino, offset;
  uint16_t reclen;
  char name[256];
};
_Static_assert(sizeof(struct fat_ioctl_dirent) == 280, "VFAT dirent ABI");

int fat_read_aliases(vfs_node_t *node, uint32_t index, bool short_only,
                     struct fat_ioctl_dirent result[2]);

/* Mount any FAT12/FAT16/FAT32 filesystem from the given block device. */
int fat_mount(struct block_device *dev, vfs_node_t *mountpoint);
int fat_mount_ex(struct block_device *dev, vfs_node_t *mountpoint,
                 bool read_only);

/* Drop the mount's reference on the state of a FAT root mounted by
 * fat_mount().  The state is freed now if no node is alive, otherwise when
 * the last one is released.  FAT writes through, so there is no dirty state
 * to flush first. */
void fat_unmount(vfs_node_t *root);

/* sync(2): FAT writes go straight to the device, so flushing its write cache
 * is what makes them durable. */
void fat_sync_all(void);

/* fsync(2) counterpart for one node.  0 for nodes of other filesystems. */
int fat_sync_node(vfs_node_t *node);

/* Number of fat nodes of this mount still alive (excludes the root node). */
int fat_live_nodes(vfs_node_t *root);

/* Mount FAT as the root filesystem, replacing the current fs_root. */
int fat_mount_root(struct block_device *dev);
int fat_statfs_impl(vfs_node_t *node, struct statfs_buf *buf);

/* Read/write a cluster and follow chains through the FAT. */
int fat_read_cluster(fat_mount_t *mnt, uint32_t cluster, void *buffer);
int fat_write_cluster(fat_mount_t *mnt, uint32_t cluster, void *buffer);
uint32_t fat_get_next_cluster(fat_mount_t *mnt, uint32_t cluster);

void fat_self_test(void);

#endif // FS_FAT_H
