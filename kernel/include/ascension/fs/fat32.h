#ifndef FS_FAT32_H
#define FS_FAT32_H

/* Compatibility shim for the former FAT32-only driver.  New code should
 * include <ascension/fs/fat.h> and use the unified fat_* API. */
#include <ascension/fs/fat.h>

#define FAT32_ATTR_READ_ONLY FAT_ATTR_READ_ONLY
#define FAT32_ATTR_HIDDEN FAT_ATTR_HIDDEN
#define FAT32_ATTR_SYSTEM FAT_ATTR_SYSTEM
#define FAT32_ATTR_VOLUME_ID FAT_ATTR_VOLUME_ID
#define FAT32_ATTR_DIRECTORY FAT_ATTR_DIRECTORY
#define FAT32_ATTR_ARCHIVE FAT_ATTR_ARCHIVE
#define FAT32_ATTR_LFN FAT_ATTR_LFN
#define FAT32_LFN_LAST_ENTRY FAT_LFN_LAST_ENTRY

#define FAT32_FREE_CLUSTER 0x00000000u
#define FAT32_RESERVED_CLUSTER 0x0FFFFFF0u
#define FAT32_EOF_CLUSTER_MAX 0x0FFFFFFFu
#define FAT32_IS_EOF(c) ((c) >= FAT32_EOF_CLUSTER_MIN)
#define FAT32_IS_VALID(c) (((c) >= 2u) && ((c) < FAT32_EOF_CLUSTER_MIN))

typedef fat_bpb_t fat32_bpb_t;
typedef fat_ebpb_t fat32_ebpb_t;
typedef fat_boot_sector_t fat32_boot_sector_t;
typedef fat_dir_entry_t fat32_dir_entry_t;
typedef fat_lfn_entry_t fat32_lfn_entry_t;
typedef fat_fsinfo_t fat32_fsinfo_t;
typedef fat_mount_t fat32_mount_t;
typedef struct fat_ioctl_dirent fat32_ioctl_dirent;

static inline int fat32_mount(struct block_device *dev, vfs_node_t *mountpoint) {
  return fat_mount(dev, mountpoint);
}
static inline void fat32_unmount(vfs_node_t *root) { fat_unmount(root); }
static inline int fat32_live_nodes(vfs_node_t *root) {
  return fat_live_nodes(root);
}
static inline int fat32_mount_root(struct block_device *dev) {
  return fat_mount_root(dev);
}
static inline int fat32_statfs_impl(vfs_node_t *node, struct statfs_buf *buf) {
  return fat_statfs_impl(node, buf);
}
static inline int fat32_read_cluster(fat_mount_t *mnt, uint32_t cluster,
                                     void *buffer) {
  return fat_read_cluster(mnt, cluster, buffer);
}
static inline uint32_t fat32_get_next_cluster(fat_mount_t *mnt,
                                              uint32_t cluster) {
  return fat_get_next_cluster(mnt, cluster);
}
static inline int fat32_read_aliases(vfs_node_t *node, uint32_t index,
                                     bool short_only,
                                     struct fat_ioctl_dirent result[2]) {
  return fat_read_aliases(node, index, short_only, result);
}
static inline void fat32_self_test(void) { fat_self_test(); }

#endif // FS_FAT32_H
