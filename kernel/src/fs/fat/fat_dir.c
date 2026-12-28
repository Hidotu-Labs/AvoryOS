#include "fat_dir_internal.h"

static int fat_dir_check_empty(fat_mount_t *mnt, uint32_t dir_cluster);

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

bool fat_is_valid_sfn_char(char c) {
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

bool fat_is_strict_8_3(const char *name) {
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
  int rc = fat_live_ref(mnt, slot, &rm->live);
  if (rc) {
    kfree(rm->orphan);
    rm->orphan = NULL;
  }
  return rc;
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
  int rc = fat_dir_lookup_raw(mnt, dir_cluster, name, &found);
  if (rc)
    return rc;
  if (!found.found)
    return -2; // -ENOENT

  if (found.sfn_entry.attr & FAT_ATTR_DIRECTORY)
    return -21; // -EISDIR

  uint32_t file_cluster = fat_entry_cluster(mnt, &found.sfn_entry);
  rc = fat_removal_prepare(mnt, found.sfn_slot, rm);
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
  int rc = fat_dir_lookup_raw(mnt, parent_cluster, name, &found);
  if (rc)
    return rc;
  if (!found.found)
    return -2; // -ENOENT

  if (!(found.sfn_entry.attr & FAT_ATTR_DIRECTORY))
    return -20; // -ENOTDIR

  uint32_t dir_cluster = fat_entry_cluster(mnt, &found.sfn_entry);
  if (fat_is_valid_cluster(mnt, dir_cluster)) {
    rc = fat_dir_check_empty(mnt, dir_cluster);
    if (rc)
      return rc;
  }

  rc = fat_removal_prepare(mnt, found.sfn_slot, rm);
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
  int rc = fat_dir_lookup_raw(mnt, dir_cluster, name, &existing);
  if (rc)
    return rc; // unreadable is not the same as absent
  if (existing.found)
    return -17; // -EEXIST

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

  rc = fat_dir_insert_entry(mnt, dir_cluster, name, &tpl, NULL, NULL);
  if (rc && sub)
    fat_free_cluster_chain(mnt, sub);
  return rc;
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
  int rc = fat_dir_lookup_raw(mnt, dir_cluster, old_name, &old_res);
  if (rc)
    return rc;
  if (!old_res.found)
    return -2; // -ENOENT

  fat_lookup_t new_res;
  uint32_t replaced_cluster = 0;
  bool replace = false;
  bool same_entry = false;

  rc = fat_dir_lookup_raw(mnt, dir_cluster, new_name, &new_res);
  if (rc)
    return rc;
  if (new_res.found) {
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
        rc = fat_is_valid_cluster(mnt, nc) ? fat_dir_check_empty(mnt, nc) : 0;
        if (rc)
          return rc;
      }
      replaced_cluster = fat_entry_cluster(mnt, &new_res.sfn_entry);
      replace = true;
    }
  }

  fat_dir_slot_t slot;
  if (replace) {
    rc = fat_removal_prepare(mnt, new_res.sfn_slot, rm);
    if (rc)
      return rc;
    /* Point the existing entry at the new contents with one sector write.
     * Deleting it first would leave no file under this name (such as the
     * kernel being replaced) if the machine stopped in between. */
    fat_dir_entry_t entry = old_res.sfn_entry;
    memcpy(entry.name, new_res.sfn_entry.name, sizeof(entry.name));
    entry.reserved = new_res.sfn_entry.reserved; // case flags of that name
    slot = new_res.sfn_slot;
    if (fat_write_dir_slot(mnt, slot, &entry) != 0)
      return -5;
    fat_removal_commit(mnt, rm, replaced_cluster);
  } else {
    /* Also for a case-only rename: the new entry can need more slots than
     * the old one, and the directory may have no room for them.  The case
     * flags describe the old short name. */
    fat_dir_entry_t entry = old_res.sfn_entry;
    entry.reserved = 0;
    rc = fat_dir_insert_entry(mnt, dir_cluster, new_name, &entry,
                              same_entry ? &old_res.sfn_slot : NULL, &slot);
    if (rc)
      return rc;
  }
  /* From here on the file lives at the new slot; its open node must stop
   * updating the old one, which the next create may reuse. */
  fat_node_moved(mnt, old_res.sfn_slot, slot, new_name);

  if (fat_dir_mark_deleted(mnt, old_res.lfn_slots, old_res.lfn_count,
                           old_res.sfn_slot) != 0) {
    /* Two names now share one chain, and deleting either would free the
     * other's data.  Take the new one back if the disk still allows it. */
    if (!replace && fat_dir_mark_deleted(mnt, NULL, 0, slot) == 0)
      fat_node_moved(mnt, slot, old_res.sfn_slot, old_name);
    return -5;
  }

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
  int rc;
  while ((rc = fat_unlink_locked(parent, name, &rm)) == FAT_RETRY)
    fat_relock(mnt);
  fat_unlock(mnt);
  fat_removal_finish(&rm);
  return rc;
}

int fat_rmdir_impl(vfs_node_t *parent, char *name) {
  fat_mount_t *mnt = parent ? (fat_mount_t *)parent->device : NULL;
  if (!mnt || !fat_lock(mnt))
    return -5;
  fat_removal_t rm = {0};
  int rc;
  while ((rc = fat_rmdir_locked(parent, name, &rm)) == FAT_RETRY)
    fat_relock(mnt);
  fat_unlock(mnt);
  fat_removal_finish(&rm);
  return rc;
}

int fat_rename_impl(vfs_node_t *dir, char *old_name, char *new_name) {
  fat_mount_t *mnt = dir ? (fat_mount_t *)dir->device : NULL;
  if (!mnt || !fat_lock(mnt))
    return -5;
  fat_removal_t rm = {0};
  int rc;
  while ((rc = fat_rename_locked(dir, old_name, new_name, &rm)) == FAT_RETRY)
    fat_relock(mnt);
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

/* 0 when the directory is empty, -ENOTEMPTY when not, -EIO when unknown. */
static int fat_dir_check_empty(fat_mount_t *mnt, uint32_t dir_cluster) {
  dir_iter_t iter;
  if (dir_iter_init(&iter, mnt, dir_cluster) != 0)
    return -5; // -EIO

  int rc = 0;
  fat_dir_entry_t *entry;
  while ((entry = dir_iter_next(&iter)) != NULL) {
    if (is_lfn_entry(entry) || (entry->attr & FAT_ATTR_VOLUME_ID))
      continue;
    char sfn[13];
    fat_sfn_to_str(entry->name, sfn);
    if (strcmp(sfn, ".") != 0 && strcmp(sfn, "..") != 0) {
      rc = -39; // -ENOTEMPTY
      break;
    }
  }
  dir_iter_free(&iter);
  return iter.error ? iter.error : rc;
}
