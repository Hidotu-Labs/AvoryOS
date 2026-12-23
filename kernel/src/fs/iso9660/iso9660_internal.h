#ifndef FS_ISO9660_INTERNAL_H
#define FS_ISO9660_INTERNAL_H

#include <ascension/fs/iso9660.h>
#include <ascension/fs/vfs.h>
#include <ascension/mm/heap.h>
#include "lib/string.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ISO9660_NAME_MAX VFS_NAME_MAX
#define ISO9660_SYMLINK_MAX 4095
#define ISO9660_MAX_SUSP_DEPTH 4
#define ISO9660_MAX_EXTENTS 256

/* ISO 9660 directory record flags. */
#define ISO_REC_FLAG_HIDDEN 0x01
#define ISO_REC_FLAG_DIR 0x02
#define ISO_REC_FLAG_ASSOCIATED 0x04
#define ISO_REC_FLAG_RECORD 0x08
#define ISO_REC_FLAG_PROTECTION 0x10
#define ISO_REC_FLAG_MULTI_EXTENT 0x80

/* Rock Ridge / POSIX file type bits. */
#define ISO_S_IFMT 0170000
#define ISO_S_IFIFO 0010000
#define ISO_S_IFCHR 0020000
#define ISO_S_IFDIR 0040000
#define ISO_S_IFBLK 0060000
#define ISO_S_IFREG 0100000
#define ISO_S_IFLNK 0120000
#define ISO_S_IFSOCK 0140000

typedef struct iso_extent {
  uint32_t lba;
  uint32_t length;
} iso_extent_t;

typedef struct iso_mount {
  struct block_device *dev; /* Must stay first (sys_stat st_dev lookup). */
  uint32_t sector_size;
  uint64_t total_bytes;
  uint32_t volume_blocks;
  uint32_t root_lba;
  uint32_t root_size;
  vfs_node_t *root_point;
  uint32_t refs;
  uint8_t joliet_level; /* 0 = none, 1/2/3 = Joliet level. */
  bool rock_ridge;
  uint8_t rr_skip;

  /* Mount options. */
  bool opt_nojoliet;
  bool opt_norock;
  bool opt_map_off;
  bool opt_set_uid;
  bool opt_set_gid;
  bool opt_set_mode;
  bool opt_set_dmode;
  bool opt_set_fmode;
  uint32_t opt_uid;
  uint32_t opt_gid;
  uint32_t opt_mode;
  uint32_t opt_dmode;
  uint32_t opt_fmode;
} iso_mount_t;

typedef struct iso_node {
  vfs_node_t vfs; /* Must stay first. */
  iso_mount_t *mnt;
  iso_extent_t *extents;
  uint32_t extent_count;
  char *symlink;
  uint32_t symlink_len;
} iso_node_t;

typedef struct iso_entry {
  char name[ISO9660_NAME_MAX + 1];
  uint32_t lba;
  uint32_t size;
  uint32_t ino;
  uint32_t mode; /* Permission bits only after parse_dir_record(). */
  uint32_t uid;
  uint32_t gid;
  uint32_t nlink;
  uint32_t atime;
  uint32_t mtime;
  uint32_t ctime;
  uint8_t flags;
  bool is_dir;
  bool is_symlink;
  bool has_rr_name;
  bool has_rr_mode;
  bool has_sl;
  bool hidden; /* Rock Ridge RE marker: relocated placeholder, hide it. */
  bool multi_extent;

  /* Rock Ridge parsed values consumed by parse_dir_record(). */
  uint32_t rr_mode;
  bool cl_present;
  uint32_t cl_lba;
  bool pl_present;
  uint32_t pl_lba;

  char *symlink;
  uint32_t symlink_len;
  uint32_t symlink_cap;
} iso_entry_t;

_Static_assert(offsetof(iso_node_t, vfs) == 0,
               "iso_node_t.vfs must be the first member");

static inline uint16_t iso_le16(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint16_t iso_be16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] << 8) | (uint16_t)p[1];
}

static inline uint32_t iso_le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static inline uint32_t iso_be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* Block device byte I/O (iso9660.c).  Returns 0 on success or negative errno. */
int iso_dev_read_bytes(iso_mount_t *mnt, uint64_t offset, uint32_t size,
                       uint8_t *dst, bool user_dst);
int iso_read_logical_block(iso_mount_t *mnt, uint32_t lba, uint8_t *buf);
int iso_read_dir_size(iso_mount_t *mnt, uint32_t lba, uint32_t *size_out);

/* Date conversion helpers (iso9660.c). */
uint32_t iso_unix_time(int year, int month, int day, int hour, int minute,
                       int second, int tz_15min);
uint32_t iso_date_to_unix(const uint8_t *d);
uint32_t iso_long_date_to_unix(const uint8_t *d);

/* Entry cleanup (iso9660.c). */
void iso_entry_cleanup(iso_entry_t *entry);

/* Rock Ridge / SUSP parsing (iso9660_rockridge.c). */
bool iso_rr_find_sp(const uint8_t *su, uint32_t su_len, uint8_t *skip_out);
int iso_rr_parse_entry(iso_mount_t *mnt, const uint8_t *su, uint32_t su_len,
                       bool want_symlink, iso_entry_t *entry);

#endif /* FS_ISO9660_INTERNAL_H */
