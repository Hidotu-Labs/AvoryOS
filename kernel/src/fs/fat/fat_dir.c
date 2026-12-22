#include <ascension/fs/fat_internal.h>
#include "apic/lapic_timer.h"
#include "drivers/timer/rtc.h"

// Check if a directory entry is the end of the directory
static bool is_end_of_directory(fat_dir_entry_t *entry) {
  return entry->name[0] == 0x00;
}

// Check if a directory entry is deleted
static bool is_deleted_entry(fat_dir_entry_t *entry) {
  return entry->name[0] == 0xE5;
}

// Check if an entry is an LFN entry
static bool is_lfn_entry(fat_dir_entry_t *entry) {
  return entry->attr == FAT_ATTR_LFN;
}

// Current time for a directory entry: the realtime clock (RTC boot
// snapshot plus monotonic uptime, as ext2_current_time() does) in DOS
// format. With no clock data the timestamp is near zero and the
// conversion clamps it to 1980-01-01, still a valid entry.
static void get_fat_time(uint16_t *date, uint16_t *time) {
  uint64_t now = rtc_get_boot_timestamp() + lapic_timer_get_ms() / 1000;
  fat_unix_to_date_time(now, date, time);
}


/* Fixed FAT12/FAT16 root directory support and generic directory slot IO. */
bool fat_dir_is_fixed_root(const fat_mount_t *mnt, uint32_t cluster) {
  return mnt && mnt->variant->fixed_root && cluster == 0;
}

uint32_t fat_fixed_root_entries(const fat_mount_t *mnt) {
  if (mnt->root_entry_count)
    return mnt->root_entry_count;
  return (mnt->root_dir_sectors * mnt->bytes_per_sector) /
         sizeof(fat_dir_entry_t);
}

int fat_read_dir_slot(fat_mount_t *mnt, fat_dir_slot_t slot,
                      fat_dir_entry_t *out) {
  if (!mnt || !out || !slot.valid)
    return -1;

  uint8_t *buf;
  if (slot.cluster == 0) {
    if (!fat_dir_is_fixed_root(mnt, 0) || slot.index >= fat_fixed_root_entries(mnt))
      return -1;
    uint32_t eps = mnt->bytes_per_sector / sizeof(fat_dir_entry_t);
    uint32_t sector = mnt->root_dir_start + slot.index / eps;
    uint32_t idx = slot.index % eps;
    buf = kmalloc(mnt->bytes_per_sector);
    if (!buf)
      return -1;
    if (fat_rw_bpb_sectors(mnt, sector, 1, buf, false) != 0) {
      kfree(buf);
      return -1;
    }
    memcpy(out, buf + idx * sizeof(fat_dir_entry_t), sizeof(*out));
    kfree(buf);
    return 0;
  }

  if (!fat_is_valid_cluster(mnt, slot.cluster))
    return -1;
  uint32_t epc = mnt->bytes_per_cluster / sizeof(fat_dir_entry_t);
  if (slot.index >= epc)
    return -1;
  buf = kmalloc(mnt->bytes_per_cluster);
  if (!buf)
    return -1;
  if (fat_read_cluster(mnt, slot.cluster, buf) != 0) {
    kfree(buf);
    return -1;
  }
  memcpy(out, buf + slot.index * sizeof(fat_dir_entry_t), sizeof(*out));
  kfree(buf);
  return 0;
}

int fat_write_dir_slot(fat_mount_t *mnt, fat_dir_slot_t slot,
                       const fat_dir_entry_t *in) {
  if (!mnt || !in || !slot.valid || mnt->read_only)
    return -1;

  uint8_t *buf;
  if (slot.cluster == 0) {
    if (!fat_dir_is_fixed_root(mnt, 0) || slot.index >= fat_fixed_root_entries(mnt))
      return -1;
    uint32_t eps = mnt->bytes_per_sector / sizeof(fat_dir_entry_t);
    uint32_t sector = mnt->root_dir_start + slot.index / eps;
    uint32_t idx = slot.index % eps;
    buf = kmalloc(mnt->bytes_per_sector);
    if (!buf)
      return -1;
    if (fat_rw_bpb_sectors(mnt, sector, 1, buf, false) != 0) {
      kfree(buf);
      return -1;
    }
    memcpy(buf + idx * sizeof(fat_dir_entry_t), in, sizeof(*in));
    int rc = fat_rw_bpb_sectors(mnt, sector, 1, buf, true);
    kfree(buf);
    return rc;
  }

  if (!fat_is_valid_cluster(mnt, slot.cluster))
    return -1;
  uint32_t epc = mnt->bytes_per_cluster / sizeof(fat_dir_entry_t);
  if (slot.index >= epc)
    return -1;
  buf = kmalloc(mnt->bytes_per_cluster);
  if (!buf)
    return -1;
  if (fat_read_cluster(mnt, slot.cluster, buf) != 0) {
    kfree(buf);
    return -1;
  }
  memcpy(buf + slot.index * sizeof(fat_dir_entry_t), in, sizeof(*in));
  int rc = fat_write_cluster(mnt, slot.cluster, buf);
  kfree(buf);
  return rc;
}

void fat_sfn_to_str(const uint8_t raw[11], char out[13]) {
  int j = 0;
  for (int i = 0; i < 8 && raw[i] != ' '; i++) {
    char c = (char)raw[i];
    if (i == 0 && (unsigned char)c == 0x05)
      c = (char)0xE5;
    out[j++] = c;
  }
  if (raw[8] != ' ') {
    out[j++] = '.';
    for (int i = 8; i < 11 && raw[i] != ' '; i++) {
      out[j++] = (char)raw[i];
    }
  }
  out[j] = '\0';
}

static bool fat_is_valid_sfn_char(char c) {
  if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
    return true;
  switch (c) {
  case '$':
  case '%':
  case '\'':
  case '-':
  case '_':
  case '@':
  case '~':
  case '`':
  case '!':
  case '(':
  case ')':
  case '{':
  case '}':
  case '^':
  case '#':
  case '&':
    return true;
  default:
    return false;
  }
}

static char fat_to_upper(char c) {
  if (c >= 'a' && c <= 'z')
    return (char)(c - 'a' + 'A');
  return c;
}

static bool fat_validate_filename(const char *name) {
  if (!name || !name[0])
    return false;
  if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
    return false;
  size_t len = strlen(name);
  if (len > 255)
    return false;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)name[i];
    if (c < 0x20)
      return false;
    switch (c) {
    case '/':
    case '\\':
    case ':':
    case '*':
    case '?':
    case '"':
    case '<':
    case '>':
    case '|':
      return false;
    default:
      break;
    }
  }
  return true;
}

static bool fat_is_strict_8_3(const char *name) {
  if (!fat_validate_filename(name))
    return false;
  int base_len = 0;
  int ext_len = 0;
  bool seen_dot = false;
  for (const char *p = name; *p; p++) {
    if (*p == '.') {
      if (seen_dot || base_len == 0)
        return false;
      seen_dot = true;
      continue;
    }
    if (!fat_is_valid_sfn_char(*p))
      return false;
    if (!seen_dot) {
      if (++base_len > 8)
        return false;
    } else {
      if (++ext_len > 3)
        return false;
    }
  }
  if (base_len == 0)
    return false;
  if (seen_dot && ext_len == 0)
    return false;
  return true;
}

typedef struct {
  bool found;
  fat_dir_entry_t sfn_entry;
  fat_dir_slot_t sfn_slot;
  fat_dir_slot_t lfn_slots[20];
  int lfn_count;
  char lfn_name[261];
} fat_lookup_t;

static int fat_dir_lookup_raw(fat_mount_t *mnt, uint32_t dir_cluster,
                              const char *name, fat_lookup_t *out);
static int fat_dir_mark_deleted(fat_mount_t *mnt,
                                const fat_dir_slot_t *lfn_slots, int lfn_count,
                                fat_dir_slot_t sfn_slot);
static int fat_dir_insert_entry(fat_mount_t *mnt, uint32_t dir_cluster,
                                const char *name, const fat_dir_entry_t *tpl,
                                fat_dir_slot_t *slot_out);
static bool fat_dir_is_empty(fat_mount_t *mnt, uint32_t dir_cluster);

int fat_update_dir_entry(vfs_node_t *node) {
  fat_node_t *fn = (fat_node_t *)node;
  fat_mount_t *mnt = node ? (fat_mount_t *)node->device : NULL;
  if (!mnt || mnt->read_only || !fn->has_dir_entry)
    return -1;
  if (fn->unlinked)
    return 0; // the slot may already describe another file

  fat_dir_entry_t entry;
  if (fat_read_dir_slot(mnt, fn->dir_slot, &entry) != 0)
    return -1;
  if (entry.name[0] == 0x00 || entry.name[0] == 0xE5 ||
      entry.attr == FAT_ATTR_LFN)
    return -1;

  entry.cluster_low = (uint16_t)(node->impl & 0xFFFFu);
  entry.cluster_high =
      (mnt->variant->type == 32) ? (uint16_t)((node->impl >> 16) & 0xFFFFu)
                                 : 0;
  entry.file_size = node->length;
  uint16_t md = 0, mt = 0;
  get_fat_time(&md, &mt);
  entry.modify_date = md;
  entry.modify_time = mt;
  entry.last_access_date = md;
  return fat_write_dir_slot(mnt, fn->dir_slot, &entry);
}


/* Deleting a file somebody still has open must keep its clusters until the
 * last close, or its writes land in whatever file gets them next.  Prepare
 * reserves everything that can fail before the directory is touched. */
typedef struct {
  fat_node_t *live;
  fat_orphan_t *orphan;
} fat_removal_t;

static int fat_removal_prepare(fat_mount_t *mnt, fat_dir_slot_t slot,
                               fat_removal_t *rm) {
  rm->orphan = kmalloc(sizeof(*rm->orphan));
  if (!rm->orphan)
    return -12; // -ENOMEM
  rm->live = fat_live_ref(mnt, slot);
  return 0;
}

/* The name is gone: hand the chain to the live node, or free it now. */
static void fat_removal_commit(fat_mount_t *mnt, fat_removal_t *rm,
                               uint32_t cluster) {
  if (rm->live) {
    fat_nodes_lock(mnt);
    rm->live->orphan = rm->orphan;
    rm->live->unlinked = true;
    fat_nodes_unlock(mnt);
    rm->orphan = NULL;
  } else if (fat_is_valid_cluster(mnt, cluster)) {
    fat_free_cluster_chain(mnt, cluster);
  }
}

/* After fat_unlock(): the last close takes the mount lock itself. */
static void fat_removal_finish(fat_removal_t *rm) {
  kfree(rm->orphan);
  if (rm->live)
    vfs_close(&rm->live->vfs);
}

static int fat_unlink_locked(vfs_node_t *parent, char *name,
                             fat_removal_t *rm) {
  fat_mount_t *mnt = parent ? (fat_mount_t *)parent->device : NULL;
  if (!mnt || !name)
    return -1;
  if (mnt->read_only)
    return -30; // -EROFS

  uint32_t dir_cluster = parent->impl;
  if (dir_cluster == 0)
    dir_cluster = mnt->root_cluster;

  fat_lookup_t found;
  if (fat_dir_lookup_raw(mnt, dir_cluster, name, &found) != 0 || !found.found)
    return -2; // -ENOENT

  if (found.sfn_entry.attr & FAT_ATTR_DIRECTORY)
    return -21; // -EISDIR

  uint32_t file_cluster = fat_entry_cluster(mnt, &found.sfn_entry);
  int rc = fat_removal_prepare(mnt, found.sfn_slot, rm);
  if (rc)
    return rc;
  if (fat_dir_mark_deleted(mnt, found.lfn_slots, found.lfn_count,
                           found.sfn_slot) != 0)
    return -5; // -EIO

  fat_removal_commit(mnt, rm, file_cluster);

  return 0;
}

// Delete an empty directory
static int fat_rmdir_locked(vfs_node_t *parent, char *name,
                            fat_removal_t *rm) {
  fat_mount_t *mnt = parent ? (fat_mount_t *)parent->device : NULL;
  if (!mnt || !name)
    return -1;
  if (mnt->read_only)
    return -30; // -EROFS
  if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
    return -22; // -EINVAL

  uint32_t parent_cluster = parent->impl;
  if (parent_cluster == 0)
    parent_cluster = mnt->root_cluster;

  fat_lookup_t found;
  if (fat_dir_lookup_raw(mnt, parent_cluster, name, &found) != 0 ||
      !found.found)
    return -2; // -ENOENT

  if (!(found.sfn_entry.attr & FAT_ATTR_DIRECTORY))
    return -20; // -ENOTDIR

  uint32_t dir_cluster = fat_entry_cluster(mnt, &found.sfn_entry);
  if (fat_is_valid_cluster(mnt, dir_cluster) &&
      !fat_dir_is_empty(mnt, dir_cluster))
    return -39; // -ENOTEMPTY

  int rc = fat_removal_prepare(mnt, found.sfn_slot, rm);
  if (rc)
    return rc;
  if (fat_dir_mark_deleted(mnt, found.lfn_slots, found.lfn_count,
                           found.sfn_slot) != 0)
    return -5;

  fat_removal_commit(mnt, rm, dir_cluster);

  return 0;
}


// Create a new file or directory in `parent`
static int fat_create_locked(vfs_node_t *parent, char *name, uint8_t attr) {
  fat_mount_t *mnt = parent ? (fat_mount_t *)parent->device : NULL;
  if (!mnt || !fat_validate_filename(name))
    return -22; // -EINVAL
  if (mnt->read_only)
    return -30; // -EROFS
  if (fat_node_unlinked(parent))
    return -2; // -ENOENT: directory was removed

  uint32_t dir_cluster = parent->impl;
  if (dir_cluster == 0)
    dir_cluster = mnt->root_cluster;

  fat_lookup_t existing;
  if (fat_dir_lookup_raw(mnt, dir_cluster, name, &existing) == 0 &&
      existing.found) {
    return -17; // -EEXIST
  }

  fat_dir_entry_t tpl;
  memset(&tpl, 0, sizeof(tpl));
  tpl.attr = attr;
  uint16_t cdate = 0, ctime = 0;
  get_fat_time(&cdate, &ctime);
  tpl.create_date = cdate;
  tpl.create_time = ctime;
  tpl.last_access_date = cdate;
  tpl.modify_date = cdate;
  tpl.modify_time = ctime;

  uint32_t sub = 0;
  if (attr & FAT_ATTR_DIRECTORY) {
    sub = fat_alloc_cluster(mnt, 0);
    uint8_t *sub_buf = sub ? kmalloc(mnt->bytes_per_cluster) : NULL;
    if (!sub_buf) {
      if (sub)
        fat_free_cluster_chain(mnt, sub);
      return -28;
    }
    memset(sub_buf, 0, mnt->bytes_per_cluster);
    fat_dir_entry_t *dot = (fat_dir_entry_t *)sub_buf;
    /* ".." of a root-level directory points at cluster 0 by the FAT spec. */
    uint32_t up = dir_cluster == mnt->root_cluster ? 0 : dir_cluster;
    for (int i = 0; i < 2; i++) {
      memset(dot[i].name, ' ', 11);
      dot[i].name[0] = '.';
      if (i == 1)
        dot[i].name[1] = '.';
      uint32_t c = i == 0 ? sub : up;
      dot[i].attr = FAT_ATTR_DIRECTORY;
      dot[i].create_date = tpl.create_date;
      dot[i].create_time = tpl.create_time;
      dot[i].modify_date = tpl.modify_date;
      dot[i].modify_time = tpl.modify_time;
      dot[i].last_access_date = tpl.create_date;
      dot[i].cluster_high =
          (mnt->variant->type == 32) ? (uint16_t)(c >> 16) : 0;
      dot[i].cluster_low = (uint16_t)(c & 0xFFFF);
    }
    int wr = fat_write_cluster(mnt, sub, sub_buf);
    kfree(sub_buf);
    if (wr != 0) {
      fat_free_cluster_chain(mnt, sub);
      return -5;
    }
    tpl.cluster_high =
        (mnt->variant->type == 32) ? (uint16_t)(sub >> 16) : 0;
    tpl.cluster_low = (uint16_t)(sub & 0xFFFF);
  }

  if (fat_dir_insert_entry(mnt, dir_cluster, name, &tpl, NULL) != 0) {
    if (sub)
      fat_free_cluster_chain(mnt, sub);
    return -28;
  }

  return 0;
}


/* Repoint the live node of a renamed file at its new directory slot. */
static void fat_node_moved(fat_mount_t *mnt, fat_dir_slot_t from,
                           fat_dir_slot_t to, const char *name) {
  fat_nodes_lock(mnt);
  for (fat_node_t *fn = mnt->nodes; fn; fn = fn->next) {
    if (!fn->unlinked && fn->dir_slot.cluster == from.cluster &&
        fn->dir_slot.index == from.index) {
      fn->dir_slot = to;
      strncpy(fn->vfs.name, name, sizeof(fn->vfs.name) - 1);
      fn->vfs.name[sizeof(fn->vfs.name) - 1] = '\0';
    }
  }
  fat_nodes_unlock(mnt);
}

static int fat_rename_locked(vfs_node_t *dir, char *old_name, char *new_name,
                             fat_removal_t *rm) {
  fat_mount_t *mnt = dir ? (fat_mount_t *)dir->device : NULL;
  if (!mnt)
    return -22;
  if (mnt->read_only)
    return -30; // -EROFS
  if (!fat_validate_filename(old_name) || !fat_validate_filename(new_name))
    return -22; // -EINVAL

  uint32_t dir_cluster = dir->impl;
  if (dir_cluster == 0)
    dir_cluster = mnt->root_cluster;

  fat_lookup_t old_res;
  if (fat_dir_lookup_raw(mnt, dir_cluster, old_name, &old_res) != 0 ||
      !old_res.found)
    return -2; // -ENOENT

  fat_lookup_t new_res;
  uint32_t replaced_cluster = 0;
  bool replace = false;
  bool same_entry = false;

  if (fat_dir_lookup_raw(mnt, dir_cluster, new_name, &new_res) == 0 &&
      new_res.found) {
    if (new_res.sfn_slot.valid && old_res.sfn_slot.valid &&
        new_res.sfn_slot.cluster == old_res.sfn_slot.cluster &&
        new_res.sfn_slot.index == old_res.sfn_slot.index) {
      if (strcmp(old_name, new_name) == 0)
        return 0;
      same_entry = true;
    } else {
      bool old_is_dir = (old_res.sfn_entry.attr & FAT_ATTR_DIRECTORY) != 0;
      bool new_is_dir = (new_res.sfn_entry.attr & FAT_ATTR_DIRECTORY) != 0;
      if (old_is_dir && !new_is_dir)
        return -20; // -ENOTDIR
      if (!old_is_dir && new_is_dir)
        return -21; // -EISDIR
      if (new_is_dir) {
        uint32_t nc = fat_entry_cluster(mnt, &new_res.sfn_entry);
        if (fat_is_valid_cluster(mnt, nc) && !fat_dir_is_empty(mnt, nc))
          return -39; // -ENOTEMPTY
      }
      replaced_cluster = fat_entry_cluster(mnt, &new_res.sfn_entry);
      replace = true;
    }
  }

  fat_dir_slot_t slot;
  if (same_entry) {
    if (fat_dir_mark_deleted(mnt, old_res.lfn_slots, old_res.lfn_count,
                             old_res.sfn_slot) != 0)
      return -5;
    if (fat_dir_insert_entry(mnt, dir_cluster, new_name,
                             &old_res.sfn_entry, &slot) != 0)
      return -28;
    fat_node_moved(mnt, old_res.sfn_slot, slot, new_name);
    return 0;
  }

  if (replace) {
    int rc = fat_removal_prepare(mnt, new_res.sfn_slot, rm);
    if (rc)
      return rc;
    /* Point the existing entry at the new contents with one sector write.
     * Deleting it first would leave no file under this name (such as the
     * kernel being replaced) if the machine stopped in between. */
    fat_dir_entry_t entry = old_res.sfn_entry;
    memcpy(entry.name, new_res.sfn_entry.name, sizeof(entry.name));
    slot = new_res.sfn_slot;
    if (fat_write_dir_slot(mnt, slot, &entry) != 0)
      return -5;
    fat_removal_commit(mnt, rm, replaced_cluster);
  } else if (fat_dir_insert_entry(mnt, dir_cluster, new_name,
                                  &old_res.sfn_entry, &slot) != 0) {
    return -28;
  }
  /* From here on the file lives at the new slot; its open node must stop
   * updating the old one, which the next create may reuse. */
  fat_node_moved(mnt, old_res.sfn_slot, slot, new_name);

  if (fat_dir_mark_deleted(mnt, old_res.lfn_slots, old_res.lfn_count,
                           old_res.sfn_slot) != 0)
    return -5;

  return 0;
}

static int fat_create_entry(vfs_node_t *parent, char *name, uint8_t attr) {
  fat_mount_t *mnt = parent ? (fat_mount_t *)parent->device : NULL;
  if (!mnt || !fat_lock(mnt))
    return -5;
  int rc = fat_create_locked(parent, name, attr);
  fat_unlock(mnt);
  return rc;
}

int fat_unlink_impl(vfs_node_t *parent, char *name) {
  fat_mount_t *mnt = parent ? (fat_mount_t *)parent->device : NULL;
  if (!mnt || !fat_lock(mnt))
    return -5;
  fat_removal_t rm = {0};
  int rc = fat_unlink_locked(parent, name, &rm);
  fat_unlock(mnt);
  fat_removal_finish(&rm);
  return rc;
}

int fat_rmdir_impl(vfs_node_t *parent, char *name) {
  fat_mount_t *mnt = parent ? (fat_mount_t *)parent->device : NULL;
  if (!mnt || !fat_lock(mnt))
    return -5;
  fat_removal_t rm = {0};
  int rc = fat_rmdir_locked(parent, name, &rm);
  fat_unlock(mnt);
  fat_removal_finish(&rm);
  return rc;
}

int fat_rename_impl(vfs_node_t *dir, char *old_name, char *new_name) {
  fat_mount_t *mnt = dir ? (fat_mount_t *)dir->device : NULL;
  if (!mnt || !fat_lock(mnt))
    return -5;
  fat_removal_t rm = {0};
  int rc = fat_rename_locked(dir, old_name, new_name, &rm);
  fat_unlock(mnt);
  fat_removal_finish(&rm);
  return rc;
}

int fat_create_impl(vfs_node_t *parent, char *name,
                             uint16_t permission) {
  (void)permission;
  return fat_create_entry(parent, name, 0);
}

int fat_mkdir_impl(vfs_node_t *parent, char *name,
                            uint16_t permission) {
  (void)permission;
  return fat_create_entry(parent, name, FAT_ATTR_DIRECTORY);
}


// LFN Support

// Calculate checksum for LFN entries
static uint8_t lfn_checksum(uint8_t *sfn) {
  uint8_t sum = 0;
  for (int i = 0; i < 11; i++) {
    sum = ((sum & 1) << 7) | (sum >> 1);
    sum += sfn[i];
  }
  return sum;
}

// Decode LFN entries into a string
static int decode_lfn(fat_lfn_entry_t *entries, int count, char *out,
                      size_t out_cap, uint8_t *sfn) {
  if (!out || out_cap == 0)
    return -1;
  uint8_t expected_checksum = lfn_checksum(sfn);
  size_t out_pos = 0;
  bool done = false;

  // Entries are stored by sequence number: entries[0] = seq 1, entries[1] = seq
  // 2, etc. Process in forward order (seq 1 first, then seq 2, etc.)
  for (int i = 0; i < count && !done; i++) {
    fat_lfn_entry_t *lfn = &entries[i];

    // Verify checksum
    if (lfn->checksum != expected_checksum) {
      out[0] = '\0';
      return -1;
    }

    for (int j = 0; j < 5 && !done; j++) {
      uint16_t ch = lfn->name1[j];
      if (ch == 0 || ch == 0xFFFF) {
        done = true;
        break;
      }
      if (out_pos + 1 < out_cap)
        out[out_pos++] = (char)(ch & 0xFF);
    }
    for (int j = 0; j < 6 && !done; j++) {
      uint16_t ch = lfn->name2[j];
      if (ch == 0 || ch == 0xFFFF) {
        done = true;
        break;
      }
      if (out_pos + 1 < out_cap)
        out[out_pos++] = (char)(ch & 0xFF);
    }
    for (int j = 0; j < 2 && !done; j++) {
      uint16_t ch = lfn->name3[j];
      if (ch == 0 || ch == 0xFFFF) {
        done = true;
        break;
      }
      if (out_pos + 1 < out_cap)
        out[out_pos++] = (char)(ch & 0xFF);
    }
  }

  out[out_pos] = '\0';
  return (int)out_pos;
}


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
  fat_lfn_entry_t lfn_entries[20]; // Buffer for LFN entries
  int lfn_count;                     // Number of LFN entries accumulated
} dir_iter_t;

// Initialize a directory iterator
static int dir_iter_init(dir_iter_t *iter, fat_mount_t *mnt,
                         uint32_t cluster) {
  memset(iter, 0, sizeof(*iter));
  iter->mnt = mnt;
  iter->cluster = cluster;

  if (fat_dir_is_fixed_root(mnt, cluster)) {
    if (mnt->root_dir_sectors == 0)
      return -1;
    iter->is_fixed_root = true;
    iter->entries_in_buf = mnt->bytes_per_sector / sizeof(fat_dir_entry_t);
    iter->cluster_buf = kmalloc(mnt->bytes_per_sector);
    if (!iter->cluster_buf)
      return -1;
    if (fat_rw_bpb_sectors(mnt, mnt->root_dir_start, 1, iter->cluster_buf,
                           false) != 0) {
      kfree(iter->cluster_buf);
      iter->cluster_buf = NULL;
      return -1;
    }
    iter->root_sector = mnt->root_dir_start + 1u;
    iter->root_sectors_left = mnt->root_dir_sectors - 1u;
    return 0;
  }

  iter->entries_in_buf = mnt->bytes_per_cluster / sizeof(fat_dir_entry_t);
  iter->cluster_buf = kmalloc(mnt->bytes_per_cluster);
  if (!iter->cluster_buf)
    return -1;

  if (fat_read_cluster(mnt, cluster, iter->cluster_buf) != 0) {
    kfree(iter->cluster_buf);
    iter->cluster_buf = NULL;
    return -1;
  }

  return 0;
}

// Free a directory iterator
static void dir_iter_free(dir_iter_t *iter) {
  if (iter->cluster_buf) {
    kfree(iter->cluster_buf);
    iter->cluster_buf = NULL;
  }
}

// Get the next directory entry
static fat_dir_entry_t *dir_iter_next(dir_iter_t *iter) {
  while (true) {
    // Check if we need to move to next cluster/sector
    if (iter->cluster_offset >= iter->entries_in_buf) {
      if (iter->is_fixed_root) {
        if (iter->root_sectors_left == 0)
          return NULL;
        if (fat_rw_bpb_sectors(iter->mnt, iter->root_sector, 1,
                               iter->cluster_buf, false) != 0)
          return NULL;
        iter->root_sector++;
        iter->root_sectors_left--;
        iter->cluster_offset = 0;
      } else {
        iter->cluster = fat_get_next_cluster(iter->mnt, iter->cluster);
        if (!fat_is_valid_cluster(iter->mnt, iter->cluster)) {
          return NULL; // End of directory or error
        }
        iter->cluster_offset = 0;

        if (fat_read_cluster(iter->mnt, iter->cluster, iter->cluster_buf) !=
            0) {
          return NULL;
        }
      }
    }

    fat_dir_entry_t *entry =
        (fat_dir_entry_t *)iter->cluster_buf + iter->cluster_offset;
    iter->current_slot.valid = true;
    if (iter->is_fixed_root) {
      iter->current_slot.cluster = 0;
      iter->current_slot.index = iter->entry_index;
    } else {
      iter->current_slot.cluster = iter->cluster;
      iter->current_slot.index = iter->cluster_offset;
    }
    iter->cluster_offset++;
    iter->entry_index++;

    // Check for end of directory
    if (is_end_of_directory(entry)) {
      return NULL;
    }

    // Skip deleted entries
    if (is_deleted_entry(entry)) {
      iter->lfn_count = 0; // Reset LFN accumulation
      continue;
    }

    return entry;
  }
}

// Read a directory entry
static struct dirent *fat_readdir_locked(vfs_node_t *node, uint64_t index) {
  fat_mount_t *mnt = (fat_mount_t *)node->device;
  if (!mnt)
    return NULL;

  uint32_t cluster = node->impl;
  if (cluster == 0)
    cluster = mnt->root_cluster;

  dir_iter_t iter;
  if (dir_iter_init(&iter, mnt, cluster) != 0) {
    return NULL;
  }

  struct dirent *dirent = NULL;
  struct dirent *dre = vfs_readdir_buffer();
  memset(dre, 0, sizeof(*dre));
  uint32_t current_index = 0;

  while (true) {
    fat_dir_entry_t *entry = dir_iter_next(&iter);
    if (!entry)
      break;

    // Handle LFN entries
    if (is_lfn_entry(entry)) {
      fat_lfn_entry_t *lfn = (fat_lfn_entry_t *)entry;
      int seq = lfn->seq & 0x1F;

      if (seq > 0 && seq <= 20) {
        // Store in reverse order
        iter.lfn_entries[seq - 1] = *lfn;
        if (lfn->seq & FAT_LFN_LAST_ENTRY) {
          iter.lfn_count = seq;
        }
      }
      continue;
    }

    // Skip volume labels
    if (entry->attr & FAT_ATTR_VOLUME_ID) {
      iter.lfn_count = 0;
      continue;
    }

    if (current_index == index) {
      dirent = dre;
      {
        // Decode LFN if present
        char lfn_name[261] = {0};
        if (iter.lfn_count > 0) {
          decode_lfn(iter.lfn_entries, iter.lfn_count, lfn_name,
                     sizeof(lfn_name), entry->name);
        }

        // Set name
        if (lfn_name[0]) {
          int _lfn_len = strlen(lfn_name);
          if (_lfn_len > 127)
            _lfn_len = 127;
          memcpy(dirent->name, lfn_name, _lfn_len);
          dirent->name[_lfn_len] = '\0';
        } else {
          fat_sfn_to_str(entry->name, dirent->name);
        }

        uint32_t entry_cluster = fat_entry_cluster(mnt, entry);
        dirent->ino = entry_cluster ? entry_cluster : mnt->root_cluster;
        dirent->d_type = (entry->attr & FAT_ATTR_DIRECTORY) ? DT_DIR : DT_REG;
      }
      break;
    }

    current_index++;
    iter.lfn_count = 0;
  }

  dir_iter_free(&iter);
  return dirent;
}

struct dirent *fat_readdir_impl(vfs_node_t *node, uint64_t index) {
  fat_mount_t *mnt = node ? (fat_mount_t *)node->device : NULL;
  if (!mnt || !fat_lock(mnt))
    return NULL;
  struct dirent *entry = fat_readdir_locked(node, index);
  fat_unlock(mnt);
  return entry;
}

/* Return one on-disk alias pair using the same indexed cursor as readdir.
 * Local result storage avoids the legacy readdir static-buffer race. */
int fat_read_aliases(vfs_node_t *node, uint32_t index, bool short_only,
                       struct fat_ioctl_dirent result[2]) {
  if (!node || node->readdir != fat_readdir_impl)
    return -25; /* ENOTTY: only FAT directories have stored short aliases */
  fat_mount_t *mnt = node->device;
  if (!mnt)
    return -5;
  if (!fat_lock(mnt))
    return -5;
  dir_iter_t iter;
  if (dir_iter_init(&iter, mnt, node->impl ? node->impl : mnt->root_cluster)) {
    fat_unlock(mnt);
    return -5;
  }
  memset(result, 0, sizeof(*result) * 2);
  uint32_t ordinal = 0;
  int ret = 0;
  fat_dir_entry_t *entry;
  while ((entry = dir_iter_next(&iter))) {
    if (is_lfn_entry(entry)) {
      fat_lfn_entry_t *lfn = (void *)entry;
      unsigned seq = lfn->seq & 0x1f;
      if (seq && seq <= 20) {
        iter.lfn_entries[seq - 1] = *lfn;
        if (lfn->seq & FAT_LFN_LAST_ENTRY)
          iter.lfn_count = seq;
      }
      continue;
    }
    if (entry->attr & FAT_ATTR_VOLUME_ID) {
      iter.lfn_count = 0;
      continue;
    }
    if (ordinal++ == index) {
      unsigned len = 0;
      for (unsigned i = 0; i < 8 && entry->name[i] != ' '; i++)
        result[0].name[len++] = entry->name[i];
      if (entry->name[8] != ' ') {
        result[0].name[len++] = '.';
        for (unsigned i = 8; i < 11 && entry->name[i] != ' '; i++)
          result[0].name[len++] = entry->name[i];
      }
      /* FAT encodes an initial 0xe5 byte as 0x05 to avoid the deletion marker. */
      if ((unsigned char)result[0].name[0] == 0x05)
        result[0].name[0] = (char)0xe5;
      result[0].reclen = len;
      result[0].offset = (uint64_t)index + 1;
      result[0].ino = fat_entry_cluster(mnt, entry);
      if (!short_only && iter.lfn_count) {
        /* The legacy decoder can emit all 20*13 UTF-16 slots from a
         * malformed chain. Keep that scratch space outside the ioctl ABI,
         * and ignore invalid/checksum-failed names rather than overflowing. */
        char decoded[20 * 13 + 1] = {0};
        int length = decode_lfn(iter.lfn_entries, iter.lfn_count, decoded,
                                sizeof(decoded), entry->name);
        if (length > 0 && length < (int)sizeof(result[1].name)) {
          memcpy(result[1].name, decoded, (size_t)length + 1);
          result[1].reclen = (uint16_t)length;
          result[1].offset = result[0].offset;
          result[1].ino = result[0].ino;
        }
      }
      ret = 1;
      break;
    }
    iter.lfn_count = 0;
  }
  dir_iter_free(&iter);
  fat_unlock(mnt);
  return ret;
}

static int fat_dir_lookup_raw(fat_mount_t *mnt, uint32_t dir_cluster,
                                const char *name, fat_lookup_t *out) {
  if (!mnt || !name || !out)
    return -1;
  memset(out, 0, sizeof(*out));

  dir_iter_t iter;
  if (dir_iter_init(&iter, mnt, dir_cluster) != 0)
    return -1;

  fat_dir_slot_t lfn_slots[20];
  memset(lfn_slots, 0, sizeof(lfn_slots));

  while (true) {
    fat_dir_entry_t *entry = dir_iter_next(&iter);
    if (!entry)
      break;

    if (is_lfn_entry(entry)) {
      fat_lfn_entry_t *lfn = (fat_lfn_entry_t *)entry;
      int seq = lfn->seq & 0x1F;
      if (seq > 0 && seq <= 20) {
        if (lfn->seq & FAT_LFN_LAST_ENTRY) {
          memset(lfn_slots, 0, sizeof(lfn_slots));
          iter.lfn_count = seq;
        }
        iter.lfn_entries[seq - 1] = *lfn;
        lfn_slots[seq - 1] = iter.current_slot;
      }
      continue;
    }

    if (entry->attr & FAT_ATTR_VOLUME_ID) {
      iter.lfn_count = 0;
      continue;
    }

    char lfn_name[261] = {0};
    int lfn_len = 0;
    if (iter.lfn_count > 0) {
      lfn_len = decode_lfn(iter.lfn_entries, iter.lfn_count, lfn_name,
                           sizeof(lfn_name), entry->name);
      if (lfn_len < 0)
        lfn_name[0] = '\0';
    }

    char sfn_name[13];
    fat_sfn_to_str(entry->name, sfn_name);

    bool match = false;
    if (lfn_name[0])
      match = (strcasecmp(name, lfn_name) == 0);
    if (!match)
      match = (strcasecmp(name, sfn_name) == 0);

    if (match) {
      out->found = true;
      out->sfn_entry = *entry;
      out->sfn_slot = iter.current_slot;
      if (lfn_len > 0 && iter.lfn_count > 0 && iter.lfn_count <= 20) {
        out->lfn_count = iter.lfn_count;
        memcpy(out->lfn_slots, lfn_slots,
               sizeof(fat_dir_slot_t) * (size_t)iter.lfn_count);
        memcpy(out->lfn_name, lfn_name, (size_t)lfn_len + 1);
      }
      break;
    }

    iter.lfn_count = 0;
  }

  dir_iter_free(&iter);
  return 0;
}

static bool fat_dir_is_empty(fat_mount_t *mnt, uint32_t dir_cluster) {
  dir_iter_t iter;
  if (dir_iter_init(&iter, mnt, dir_cluster) != 0)
    return false;

  bool empty = true;
  fat_dir_entry_t *entry;
  while ((entry = dir_iter_next(&iter)) != NULL) {
    if (is_lfn_entry(entry) || (entry->attr & FAT_ATTR_VOLUME_ID))
      continue;
    char sfn[13];
    fat_sfn_to_str(entry->name, sfn);
    if (strcmp(sfn, ".") != 0 && strcmp(sfn, "..") != 0) {
      empty = false;
      break;
    }
  }
  dir_iter_free(&iter);
  return empty;
}

static int fat_dir_mark_deleted(fat_mount_t *mnt,
                                const fat_dir_slot_t *lfn_slots, int lfn_count,
                                fat_dir_slot_t sfn_slot) {
  if (!mnt || mnt->read_only || !sfn_slot.valid)
    return -1;

  fat_dir_slot_t all_slots[21];
  int total = 0;
  for (int i = 0; i < lfn_count && i < 20; i++) {
    if (lfn_slots[i].valid)
      all_slots[total++] = lfn_slots[i];
  }
  all_slots[total++] = sfn_slot;

  int rc = 0;
  for (int i = 0; i < total; i++) {
    fat_dir_entry_t e;
    if (fat_read_dir_slot(mnt, all_slots[i], &e) != 0) {
      rc = -1;
      break;
    }
    e.name[0] = 0xE5;
    if (fat_write_dir_slot(mnt, all_slots[i], &e) != 0) {
      rc = -1;
      break;
    }
  }
  return rc;
}

static bool fat_sfn_exists(fat_mount_t *mnt, uint32_t dir_cluster,
                             const uint8_t sfn[11]) {
  dir_iter_t iter;
  if (dir_iter_init(&iter, mnt, dir_cluster) != 0)
    return false;

  bool exists = false;
  fat_dir_entry_t *entry;
  while ((entry = dir_iter_next(&iter)) != NULL) {
    if (is_lfn_entry(entry) || (entry->attr & FAT_ATTR_VOLUME_ID))
      continue;
    if (memcmp(entry->name, sfn, 11) == 0) {
      exists = true;
      break;
    }
  }
  dir_iter_free(&iter);
  return exists;
}

static void fat_generate_sfn(fat_mount_t *mnt, uint32_t dir_cluster,
                               const char *name, uint8_t sfn[11]) {
  memset(sfn, ' ', 11);

  if (fat_is_strict_8_3(name)) {
    const char *dot = strchr(name, '.');
    int base_len = dot ? (int)(dot - name) : (int)strlen(name);
    for (int i = 0; i < base_len; i++)
      sfn[i] = (uint8_t)name[i];
    if (dot) {
      dot++;
      for (int i = 0; dot[i] && i < 3; i++)
        sfn[8 + i] = (uint8_t)dot[i];
    }
    return;
  }

  const char *last_dot = strrchr(name, '.');
  if (last_dot == name)
    last_dot = NULL;

  char base[8];
  int base_len = 0;
  bool lossy = false;
  for (const char *p = name; *p && p != last_dot; p++) {
    if (*p == ' ' || *p == '.') {
      lossy = true;
      continue;
    }
    char u = fat_to_upper(*p);
    if (!fat_is_valid_sfn_char(u)) {
      u = '_';
      lossy = true;
    }
    if (base_len < 8)
      base[base_len++] = u;
    else
      lossy = true;
  }
  if (base_len == 0) {
    base[0] = '_';
    base_len = 1;
    lossy = true;
  }

  char ext[3];
  int ext_len = 0;
  if (last_dot && last_dot[1]) {
    for (const char *p = last_dot + 1; *p; p++) {
      if (*p == ' ' || *p == '.') {
        lossy = true;
        continue;
      }
      char u = fat_to_upper(*p);
      if (!fat_is_valid_sfn_char(u)) {
        u = '_';
        lossy = true;
      }
      if (ext_len < 3)
        ext[ext_len++] = u;
      else
        lossy = true;
    }
  } else if (last_dot) {
    lossy = true;
  }

  if (!lossy) {
    for (int i = 0; i < base_len; i++)
      sfn[i] = (uint8_t)base[i];
    for (int i = 0; i < ext_len; i++)
      sfn[8 + i] = (uint8_t)ext[i];
    if (!fat_sfn_exists(mnt, dir_cluster, sfn))
      return;
  }

  for (uint32_t n = 1; n <= 999999; n++) {
    char tail[8];
    int tlen = snprintf(tail, sizeof(tail), "~%u", n);
    int keep = 8 - tlen;
    if (keep > base_len)
      keep = base_len;
    memset(sfn, ' ', 11);
    for (int i = 0; i < keep; i++)
      sfn[i] = (uint8_t)base[i];
    for (int i = 0; i < tlen; i++)
      sfn[keep + i] = (uint8_t)tail[i];
    for (int i = 0; i < ext_len; i++)
      sfn[8 + i] = (uint8_t)ext[i];
    if (!fat_sfn_exists(mnt, dir_cluster, sfn))
      return;
  }
}

static uint16_t fat_lfn_char(const char *name, int name_len, int idx) {
  if (idx < name_len)
    return (uint16_t)(uint8_t)name[idx];
  if (idx == name_len)
    return 0x0000;
  return 0xFFFF;
}

static int fat_dir_insert_entry(fat_mount_t *mnt, uint32_t dir_cluster,
                                const char *name,
                                const fat_dir_entry_t *tpl,
                                fat_dir_slot_t *slot_out) {
  if (!mnt || mnt->read_only || !name || !tpl)
    return -1;
  bool fixed_root = fat_dir_is_fixed_root(mnt, dir_cluster);
  if (!fixed_root && !fat_is_valid_cluster(mnt, dir_cluster))
    return -1;

  int name_len = (int)strlen(name);
  if (name_len <= 0 || name_len > 255)
    return -1;

  bool need_lfn = !fat_is_strict_8_3(name);
  int num_lfn = need_lfn ? (name_len + 12) / 13 : 0;
  int slots_needed = num_lfn + 1;

  uint8_t sfn[11];
  fat_generate_sfn(mnt, dir_cluster, name, sfn);

  fat_dir_entry_t entries[21];
  memset(entries, 0, sizeof(entries));

  if (num_lfn > 0) {
    uint8_t csum = lfn_checksum(sfn);
    for (int k = 0; k < num_lfn; k++) {
      int seq = num_lfn - k;
      fat_lfn_entry_t *lfn = (fat_lfn_entry_t *)&entries[k];
      lfn->seq = (uint8_t)(seq | (k == 0 ? FAT_LFN_LAST_ENTRY : 0));
      lfn->attr = FAT_ATTR_LFN;
      lfn->type = 0;
      lfn->checksum = csum;
      lfn->reserved = 0;
      int base_idx = (seq - 1) * 13;
      for (int j = 0; j < 5; j++)
        lfn->name1[j] = fat_lfn_char(name, name_len, base_idx + j);
      for (int j = 0; j < 6; j++)
        lfn->name2[j] = fat_lfn_char(name, name_len, base_idx + 5 + j);
      for (int j = 0; j < 2; j++)
        lfn->name3[j] = fat_lfn_char(name, name_len, base_idx + 11 + j);
    }
  }
  entries[num_lfn] = *tpl;
  memcpy(entries[num_lfn].name, sfn, 11);

  fat_dir_slot_t slots[21];
  int run = 0;

  if (fixed_root) {
    uint32_t eps = mnt->bytes_per_sector / sizeof(fat_dir_entry_t);
    uint32_t max_entries = fat_fixed_root_entries(mnt);
    uint8_t *sec_buf = kmalloc(mnt->bytes_per_sector);
    if (!sec_buf)
      return -1;
    uint32_t sector = 0xFFFFFFFFu;
    for (uint32_t global = 0;
         global < max_entries && run < slots_needed; global++) {
      uint32_t cur_sector = mnt->root_dir_start + global / eps;
      uint32_t idx = global % eps;
      if (cur_sector != sector) {
        if (fat_rw_bpb_sectors(mnt, cur_sector, 1, sec_buf, false) != 0) {
          kfree(sec_buf);
          return -1;
        }
        sector = cur_sector;
      }
      fat_dir_entry_t *e = (fat_dir_entry_t *)sec_buf + idx;
      if (e->name[0] == 0x00 || e->name[0] == 0xE5) {
        slots[run].valid = true;
        slots[run].cluster = 0;
        slots[run].index = global;
        run++;
      } else {
        run = 0;
      }
    }
    kfree(sec_buf);
  } else {
    uint32_t entries_per_cluster =
        mnt->bytes_per_cluster / sizeof(fat_dir_entry_t);
    uint8_t *cluster_buf = kmalloc(mnt->bytes_per_cluster);
    if (!cluster_buf)
      return -1;

    uint32_t cur_cluster = dir_cluster;
    uint32_t last_cluster = dir_cluster;
    while (run < slots_needed && fat_is_valid_cluster(mnt, cur_cluster)) {
      if (fat_read_cluster(mnt, cur_cluster, cluster_buf) != 0) {
        kfree(cluster_buf);
        return -1;
      }

      for (uint32_t i = 0; i < entries_per_cluster && run < slots_needed;
           i++) {
        fat_dir_entry_t *e = (fat_dir_entry_t *)cluster_buf + i;
        if (e->name[0] == 0x00 || e->name[0] == 0xE5) {
          slots[run].valid = true;
          slots[run].cluster = cur_cluster;
          slots[run].index = i;
          run++;
        } else {
          run = 0;
        }
      }

      if (run >= slots_needed)
        break;

      last_cluster = cur_cluster;
      uint32_t next = 0;
      int end = fat_follow(mnt, cur_cluster, &next);
      if (end) {
        next = end > 0 ? fat_alloc_cluster(mnt, last_cluster) : 0;
        if (next == 0) {
          kfree(cluster_buf);
          return -1;
        }
      }
      cur_cluster = next;
    }
    kfree(cluster_buf);
  }

  if (run < slots_needed)
    return -1;

  for (int i = 0; i < slots_needed; i++) {
    if (fat_write_dir_slot(mnt, slots[i], &entries[i]) != 0)
      return -1;
  }
  if (slot_out)
    *slot_out = slots[slots_needed - 1];
  return 0;
}

// Find a file in a directory
static vfs_node_t *fat_finddir_locked(fat_mount_t *mnt, vfs_node_t *node,
                                      char *name) {
  uint32_t cluster = node->impl;
  if (cluster == 0)
    cluster = mnt->root_cluster;

  fat_lookup_t found;
  if (fat_dir_lookup_raw(mnt, cluster, name, &found) != 0 || !found.found)
    return NULL;

  fat_node_t *live = fat_live_ref(mnt, found.sfn_slot);
  if (live)
    return &live->vfs;

  uint32_t entry_cluster = fat_entry_cluster(mnt, &found.sfn_entry);
  return fat_make_vfs_node(mnt, &found.sfn_entry, entry_cluster,
                           found.lfn_name, cluster, found.sfn_slot, true);
}

vfs_node_t *fat_finddir_impl(vfs_node_t *node, char *name) {
  fat_mount_t *mnt = node ? (fat_mount_t *)node->device : NULL;
  if (!mnt || !name || !fat_lock(mnt))
    return NULL;
  vfs_node_t *found = fat_finddir_locked(mnt, node, name);
  fat_unlock(mnt);
  return found;
}
