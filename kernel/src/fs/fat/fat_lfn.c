#include "fat_dir_internal.h"

// Check if a directory entry is the end of the directory
static bool is_end_of_directory(fat_dir_entry_t *entry) {
  return entry->name[0] == 0x00;
}

// Check if a directory entry is deleted
static bool is_deleted_entry(fat_dir_entry_t *entry) {
  return entry->name[0] == 0xE5;
}

// LFN Support

// Calculate checksum for LFN entries
uint8_t lfn_checksum(uint8_t *sfn) {
  uint8_t sum = 0;
  for (int i = 0; i < 11; i++) {
    sum = ((sum & 1) << 7) | (sum >> 1);
    sum += sfn[i];
  }
  return sum;
}

/* Long names are UTF-16 on disk and UTF-8 in the VFS.  Unpaired surrogates
 * pass through as three bytes in both directions, so that two different names
 * on disk never turn into the same string. */
static bool fat_append_utf8(char *out, size_t cap, size_t *pos, uint32_t ch) {
  size_t len = ch < 0x80 ? 1 : ch < 0x800 ? 2 : ch < 0x10000 ? 3 : 4;
  static const uint8_t lead[] = {0, 0, 0xC0, 0xE0, 0xF0};
  if (*pos + len >= cap)
    return false;
  for (size_t i = len - 1; i > 0; i--) {
    out[*pos + i] = (char)(0x80 | (ch & 0x3F));
    ch >>= 6;
  }
  out[*pos] = (char)(lead[len] | ch);
  *pos += len;
  return true;
}

/* Returns the number of UTF-16 units, or a negative errno. */
int fat_name_to_utf16(const char *name, uint16_t out[255]) {
  const uint8_t *p = (const uint8_t *)name;
  int count = 0;
  while (*p) {
    uint32_t ch = *p++;
    if (ch >= 0x80) {
      int extra = ch >= 0xF0 ? 3 : ch >= 0xE0 ? 2 : 1;
      static const uint32_t minimum[] = {0, 0x80, 0x800, 0x10000};
      if (ch < 0xC2 || ch > 0xF4)
        return -22; // -EINVAL
      ch &= 0x3Fu >> extra;
      for (int i = 0; i < extra; i++) {
        if ((*p & 0xC0) != 0x80)
          return -22;
        ch = (ch << 6) | (*p++ & 0x3F);
      }
      if (ch < minimum[extra] || ch > 0x10FFFF)
        return -22;
    }
    if (count + (ch > 0xFFFF ? 2 : 1) > 255)
      return -36; // -ENAMETOOLONG
    if (ch > 0xFFFF) {
      ch -= 0x10000;
      out[count++] = (uint16_t)(0xD800 | (ch >> 10));
      ch = 0xDC00 | (ch & 0x3FF);
    }
    out[count++] = (uint16_t)ch;
  }
  return count;
}

// Initialize a directory iterator
int dir_iter_init(dir_iter_t *iter, fat_mount_t *mnt,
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

/* Get the next directory entry.  NULL is the end of the directory only if
 * iter->error is 0; taking a failed read for the end hides files. */
fat_dir_entry_t *dir_iter_next(dir_iter_t *iter) {
  while (true) {
    // Check if we need to move to next cluster/sector
    if (iter->cluster_offset >= iter->entries_in_buf) {
      if (iter->is_fixed_root) {
        if (iter->root_sectors_left == 0)
          return NULL;
        if (fat_rw_bpb_sectors(iter->mnt, iter->root_sector, 1,
                               iter->cluster_buf, false) != 0) {
          iter->error = -5; // -EIO
          return NULL;
        }
        iter->root_sector++;
        iter->root_sectors_left--;
        iter->cluster_offset = 0;
      } else {
        uint32_t next = 0;
        int end = fat_follow(iter->mnt, iter->cluster, &next);
        if (end > 0)
          return NULL;
        if (end < 0 || iter->entry_index >= FAT_MAX_DIR_ENTRIES ||
            fat_read_cluster(iter->mnt, next, iter->cluster_buf) != 0) {
          iter->error = -5; // -EIO
          return NULL;
        }
        iter->cluster = next;
        iter->cluster_offset = 0;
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

/* Collect one long name entry.  A name is stored last part first and must be
 * complete; anything else is left over from a deleted file. */
static void dir_iter_add_lfn(dir_iter_t *iter, const fat_dir_entry_t *entry) {
  const fat_lfn_entry_t *lfn = (const fat_lfn_entry_t *)entry;
  int seq = lfn->seq & 0x1F;
  if ((lfn->seq & FAT_LFN_LAST_ENTRY) && seq >= 1 && seq <= 20) {
    iter->lfn_count = seq;
  } else if (iter->lfn_count == 0 || seq == 0 || seq != iter->lfn_missing) {
    iter->lfn_count = 0;
    return;
  }
  iter->lfn_missing = seq - 1;
  iter->lfn_entries[seq - 1] = *lfn;
  iter->lfn_slots[seq - 1] = iter->current_slot;
}

static uint16_t dir_iter_lfn_unit(const dir_iter_t *iter, int i) {
  const fat_lfn_entry_t *lfn = &iter->lfn_entries[i / 13];
  i %= 13;
  return i < 5 ? lfn->name1[i] : i < 11 ? lfn->name2[i - 5] : lfn->name3[i - 11];
}

/* Length in UTF-16 units of the long name of the short entry just returned,
 * or 0 when it has none. */
static int dir_iter_lfn_len(const dir_iter_t *iter, uint8_t *sfn) {
  if (iter->lfn_count == 0 || iter->lfn_missing != 0)
    return 0;
  uint8_t checksum = lfn_checksum(sfn);
  for (int i = 0; i < iter->lfn_count; i++)
    if (iter->lfn_entries[i].checksum != checksum)
      return 0;
  int len = 0;
  while (len < iter->lfn_count * 13) {
    uint16_t unit = dir_iter_lfn_unit(iter, len);
    if (unit == 0 || unit == 0xFFFF)
      break;
    len++;
  }
  return len <= 255 ? len : 0;
}

/* The long name as UTF-8.  Returns its length in bytes, or 0 with `out` empty
 * when it does not fit.  Callers then use the short name: a truncated one
 * could not be opened, or would name some other file. */
static int dir_iter_lfn_utf8(const dir_iter_t *iter, int len, char *out,
                             size_t cap) {
  size_t pos = 0;
  for (int i = 0; i < len; i++) {
    uint32_t ch = dir_iter_lfn_unit(iter, i);
    if ((ch & 0xFC00) == 0xD800 && i + 1 < len) {
      uint32_t low = dir_iter_lfn_unit(iter, i + 1);
      if ((low & 0xFC00) == 0xDC00) {
        ch = 0x10000 + ((ch & 0x3FF) << 10) + (low & 0x3FF);
        i++;
      }
    }
    if (ch == '/' || !fat_append_utf8(out, cap, &pos, ch)) {
      pos = 0;
      break;
    }
  }
  out[pos] = '\0';
  return (int)pos;
}

static uint16_t fat_fold_unit(uint16_t c) {
  return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

static bool dir_iter_lfn_equal(const dir_iter_t *iter, int len,
                               const uint16_t *name, int name_len) {
  if (len == 0 || len != name_len)
    return false;
  for (int i = 0; i < len; i++)
    if (fat_fold_unit(dir_iter_lfn_unit(iter, i)) != fat_fold_unit(name[i]))
      return false;
  return true;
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
      dir_iter_add_lfn(&iter, entry);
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
        if (!dir_iter_lfn_utf8(&iter, dir_iter_lfn_len(&iter, entry->name),
                               dirent->name, sizeof(dirent->name)))
          fat_sfn_to_str(entry->name, dirent->name);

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
      dir_iter_add_lfn(&iter, entry);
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
      if (!short_only) {
        int length =
            dir_iter_lfn_utf8(&iter, dir_iter_lfn_len(&iter, entry->name),
                              result[1].name, sizeof(result[1].name));
        if (length > 0) {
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
  if (iter.error)
    ret = iter.error;
  dir_iter_free(&iter);
  fat_unlock(mnt);
  return ret;
}

/* Look a name up.  0 with out->found set or clear, or a negative errno when
 * the directory could not be read to a conclusion. */
int fat_dir_lookup_raw(fat_mount_t *mnt, uint32_t dir_cluster,
                                const char *name, fat_lookup_t *out) {
  if (!mnt || !name || !out)
    return -22; // -EINVAL
  memset(out, 0, sizeof(*out));

  /* An invalid sequence can still match a short name byte for byte. */
  uint16_t name16[255];
  int name_len = fat_name_to_utf16(name, name16);

  dir_iter_t iter;
  if (dir_iter_init(&iter, mnt, dir_cluster) != 0)
    return -5; // -EIO

  while (true) {
    fat_dir_entry_t *entry = dir_iter_next(&iter);
    if (!entry)
      break;

    if (is_lfn_entry(entry)) {
      dir_iter_add_lfn(&iter, entry);
      continue;
    }

    if (entry->attr & FAT_ATTR_VOLUME_ID) {
      iter.lfn_count = 0;
      continue;
    }

    char sfn_name[13];
    fat_sfn_to_str(entry->name, sfn_name);
    int lfn_len = dir_iter_lfn_len(&iter, entry->name);

    if (dir_iter_lfn_equal(&iter, lfn_len, name16, name_len) ||
        strcasecmp(name, sfn_name) == 0) {
      out->found = true;
      out->sfn_entry = *entry;
      out->sfn_slot = iter.current_slot;
      if (lfn_len > 0) {
        out->lfn_count = iter.lfn_count;
        memcpy(out->lfn_slots, iter.lfn_slots,
               sizeof(fat_dir_slot_t) * (size_t)iter.lfn_count);
        dir_iter_lfn_utf8(&iter, lfn_len, out->lfn_name,
                          sizeof(out->lfn_name));
      }
      break;
    }

    iter.lfn_count = 0;
  }

  dir_iter_free(&iter);
  return iter.error;
}

/* Remove an entry.  The short entry goes first because it is the file: if its
 * write fails nothing has changed, and once it is gone any long name entries
 * left behind are ignored. */
int fat_dir_mark_deleted(fat_mount_t *mnt,
                                const fat_dir_slot_t *lfn_slots, int lfn_count,
                                fat_dir_slot_t sfn_slot) {
  if (!mnt || mnt->read_only || !sfn_slot.valid)
    return -1;

  fat_dir_entry_t e;
  if (fat_read_dir_slot(mnt, sfn_slot, &e) != 0)
    return -1;
  e.name[0] = 0xE5;
  if (fat_write_dir_slot(mnt, sfn_slot, &e) != 0)
    return -1;

  for (int i = 0; i < lfn_count; i++) {
    if (!lfn_slots[i].valid || fat_read_dir_slot(mnt, lfn_slots[i], &e) != 0)
      continue;
    e.name[0] = 0xE5;
    fat_write_dir_slot(mnt, lfn_slots[i], &e);
  }
  return 0;
}

/* 1 when the short name is taken, 0 when free, negative when unknown.  The
 * entry at `ignore` does not count: a rename is about to delete it. */
int fat_sfn_exists(fat_mount_t *mnt, uint32_t dir_cluster,
                          const uint8_t sfn[11],
                          const fat_dir_slot_t *ignore) {
  dir_iter_t iter;
  if (dir_iter_init(&iter, mnt, dir_cluster) != 0)
    return -5; // -EIO

  int exists = 0;
  fat_dir_entry_t *entry;
  while ((entry = dir_iter_next(&iter)) != NULL) {
    if (is_lfn_entry(entry) || (entry->attr & FAT_ATTR_VOLUME_ID))
      continue;
    if (ignore && iter.current_slot.cluster == ignore->cluster &&
        iter.current_slot.index == ignore->index)
      continue;
    if (memcmp(entry->name, sfn, 11) == 0) {
      exists = 1;
      break;
    }
  }
  dir_iter_free(&iter);
  return iter.error ? iter.error : exists;
}
