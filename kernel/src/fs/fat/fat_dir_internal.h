/* Shared by fat_dir.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_FAT_FAT_DIR_INTERNAL_H
#define SRC_FS_FAT_FAT_DIR_INTERNAL_H

#include <ascension/fs/fat_internal.h>
#include "apic/lapic_timer.h"
#include "drivers/timer/rtc.h"
#include <ascension/sched/sched.h>

/* FAT caps a directory at 65536 entries (2 MiB).  A chain that goes on past
 * that is damaged, most likely a loop. */
#define FAT_MAX_DIR_ENTRIES 65536u

typedef struct {
  bool found;
  fat_dir_entry_t sfn_entry;
  fat_dir_slot_t sfn_slot;
  fat_dir_slot_t lfn_slots[20];
  int lfn_count;
  char lfn_name[VFS_NAME_MAX + 1]; // empty when there is none or it does not fit a node
} fat_lookup_t;

// Context for directory iteration
typedef struct {
  fat_mount_t *mnt;
  bool is_fixed_root;                // FAT12/16 fixed root directory
  uint32_t cluster;                  // Current cluster being read
  uint32_t root_sector;              // Next fixed root sector to read
  uint32_t root_sectors_left;        // Remaining fixed root sectors
  uint32_t entries_in_buf;           // Entries per loaded buffer
  uint32_t entry_index;              // Entry index within directory
  uint32_t cluster_offset;           // Offset within current buffer
  fat_dir_slot_t current_slot;       // Slot of the last returned entry
  uint8_t *cluster_buf;              // Buffer for current cluster/sector
  fat_lfn_entry_t lfn_entries[20];   // Long name being read, by sequence
  fat_dir_slot_t lfn_slots[20];      // Where those entries are
  int lfn_count;                     // Entries in that name, 0 for none
  int lfn_missing;                   // How many of them are yet to come
  int error;                         // Why iteration stopped, 0 at the end
} dir_iter_t;

bool fat_dir_is_fixed_root(const fat_mount_t *mnt, uint32_t cluster);
uint32_t fat_fixed_root_entries(const fat_mount_t *mnt);
int fat_read_dir_slot(fat_mount_t *mnt, fat_dir_slot_t slot,
                      fat_dir_entry_t *out);
int fat_write_dir_slot(fat_mount_t *mnt, fat_dir_slot_t slot,
                       const fat_dir_entry_t *in);
void fat_sfn_to_str(const uint8_t raw[11], char out[13]);
bool fat_is_valid_sfn_char(char c);
bool fat_is_strict_8_3(const char *name);
uint8_t lfn_checksum(uint8_t *sfn);
int fat_name_to_utf16(const char *name, uint16_t out[255]);
int dir_iter_init(dir_iter_t *iter, fat_mount_t *mnt,
                         uint32_t cluster);
fat_dir_entry_t *dir_iter_next(dir_iter_t *iter);
int fat_dir_lookup_raw(fat_mount_t *mnt, uint32_t dir_cluster,
                                const char *name, fat_lookup_t *out);
int fat_dir_mark_deleted(fat_mount_t *mnt,
                                const fat_dir_slot_t *lfn_slots, int lfn_count,
                                fat_dir_slot_t sfn_slot);
int fat_sfn_exists(fat_mount_t *mnt, uint32_t dir_cluster,
                          const uint8_t sfn[11],
                          const fat_dir_slot_t *ignore);
int fat_dir_insert_entry(fat_mount_t *mnt, uint32_t dir_cluster,
                                const char *name,
                                const fat_dir_entry_t *tpl,
                                const fat_dir_slot_t *replaces,
                                fat_dir_slot_t *slot_out);

// Check if an entry is an LFN entry
static inline bool is_lfn_entry(fat_dir_entry_t *entry) {
  return entry->attr == FAT_ATTR_LFN;
}

/* Let the last close of a node finish; see fat_live_ref(). */
static inline void fat_relock(fat_mount_t *mnt) {
  fat_unlock(mnt);
  sched_yield();
  fat_lock(mnt);
}

// Free a directory iterator
static inline void dir_iter_free(dir_iter_t *iter) {
  if (iter->cluster_buf) {
    kfree(iter->cluster_buf);
    iter->cluster_buf = NULL;
  }
}

#endif
