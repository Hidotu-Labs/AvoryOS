#include "fat_dir_internal.h"

static char fat_to_upper(char c) {
  if (c >= 'a' && c <= 'z')
    return (char)(c - 'a' + 'A');
  return c;
}

static int fat_generate_sfn(fat_mount_t *mnt, uint32_t dir_cluster,
                            const char *name, const fat_dir_slot_t *ignore,
                            uint8_t sfn[11]) {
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
    return 0;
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
    int taken = fat_sfn_exists(mnt, dir_cluster, sfn, ignore);
    if (taken <= 0)
      return taken;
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
    int taken = fat_sfn_exists(mnt, dir_cluster, sfn, ignore);
    if (taken <= 0)
      return taken;
  }
  return -28; // -ENOSPC: every numbered alias is taken
}

static uint16_t fat_lfn_char(const uint16_t *name, int name_len, int idx) {
  if (idx < name_len)
    return name[idx];
  if (idx == name_len)
    return 0x0000;
  return 0xFFFF;
}

/* Search for a run of free slots. */
typedef struct {
  fat_dir_slot_t slots[21];
  int run, needed;
  bool ended;           // passed the 0x00 end marker
  fat_dir_slot_t after; // slot after the run, valid if it must become the marker
} fat_slot_search_t;

/* Offer the next slot; true when the search is over.  Everything after the
 * end marker is free but holds undefined bytes, so a run that takes the place
 * of the marker needs a new one behind it. */
static bool fat_slot_offer(fat_slot_search_t *s, fat_dir_slot_t slot,
                           const fat_dir_entry_t *entry) {
  if (s->run == s->needed) {
    if (entry->name[0] != 0x00)
      s->after = slot;
    return true;
  }
  if (entry->name[0] == 0x00)
    s->ended = true;
  if (s->ended || entry->name[0] == 0xE5)
    s->slots[s->run++] = slot;
  else
    s->run = 0;
  return s->run == s->needed && !s->ended;
}

/* `replaces` is the slot of the same file's current entry when renaming it to
 * another spelling of its own name. */
int fat_dir_insert_entry(fat_mount_t *mnt, uint32_t dir_cluster,
                                const char *name,
                                const fat_dir_entry_t *tpl,
                                const fat_dir_slot_t *replaces,
                                fat_dir_slot_t *slot_out) {
  if (!mnt || mnt->read_only || !name || !tpl)
    return -22; // -EINVAL
  bool fixed_root = fat_dir_is_fixed_root(mnt, dir_cluster);
  if (!fixed_root && !fat_is_valid_cluster(mnt, dir_cluster))
    return -5; // -EIO

  uint16_t name16[255];
  int name_len = fat_name_to_utf16(name, name16);
  if (name_len <= 0)
    return name_len ? name_len : -22;

  bool need_lfn = !fat_is_strict_8_3(name);
  int num_lfn = need_lfn ? (name_len + 12) / 13 : 0;
  int slots_needed = num_lfn + 1;

  uint8_t sfn[11];
  int rc = fat_generate_sfn(mnt, dir_cluster, name, replaces, sfn);
  if (rc)
    return rc;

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
        lfn->name1[j] = fat_lfn_char(name16, name_len, base_idx + j);
      for (int j = 0; j < 6; j++)
        lfn->name2[j] = fat_lfn_char(name16, name_len, base_idx + 5 + j);
      for (int j = 0; j < 2; j++)
        lfn->name3[j] = fat_lfn_char(name16, name_len, base_idx + 11 + j);
    }
  }
  entries[num_lfn] = *tpl;
  memcpy(entries[num_lfn].name, sfn, 11);

  fat_slot_search_t search;
  memset(&search, 0, sizeof(search));
  search.needed = slots_needed;
  uint8_t *dir_buf =
      kmalloc(fixed_root ? mnt->bytes_per_sector : mnt->bytes_per_cluster);
  if (!dir_buf)
    return -12; // -ENOMEM

  bool done = false;
  if (fixed_root) {
    uint32_t eps = mnt->bytes_per_sector / sizeof(fat_dir_entry_t);
    uint32_t max_entries = fat_fixed_root_entries(mnt);
    for (uint32_t i = 0; i < max_entries && !done; i++) {
      if (i % eps == 0 &&
          fat_rw_bpb_sectors(mnt, mnt->root_dir_start + i / eps, 1, dir_buf,
                             false) != 0) {
        rc = -5; // -EIO
        break;
      }
      done = fat_slot_offer(&search, (fat_dir_slot_t){0, i, true},
                            (fat_dir_entry_t *)dir_buf + i % eps);
    }
  } else {
    uint32_t epc = mnt->bytes_per_cluster / sizeof(fat_dir_entry_t);
    uint32_t cluster = dir_cluster;
    for (uint32_t seen = 0;;) {
      if (fat_read_cluster(mnt, cluster, dir_buf) != 0) {
        rc = -5;
        break;
      }
      for (uint32_t i = 0; i < epc && !done; i++)
        done = fat_slot_offer(&search, (fat_dir_slot_t){cluster, i, true},
                              (fat_dir_entry_t *)dir_buf + i);
      if (done)
        break;
      seen += epc;
      uint32_t next = 0;
      int end = fat_follow(mnt, cluster, &next);
      if (end < 0 || (end == 0 && seen >= FAT_MAX_DIR_ENTRIES)) {
        rc = -5;
        break;
      }
      if (end > 0) {
        if (search.run == slots_needed)
          break; // the run fills the directory; no marker needed
        next = seen < FAT_MAX_DIR_ENTRIES ? fat_alloc_cluster(mnt, cluster) : 0;
        if (next == 0) {
          rc = -28; // -ENOSPC
          break;
        }
      }
      cluster = next;
    }
  }
  kfree(dir_buf);
  if (rc)
    return rc;
  if (search.run < slots_needed)
    return -28; // -ENOSPC: fixed root is full

  if (search.after.valid) {
    fat_dir_entry_t end_marker;
    memset(&end_marker, 0, sizeof(end_marker));
    if (fat_write_dir_slot(mnt, search.after, &end_marker) != 0)
      return -5;
  }
  /* The short entry comes last: until it is written there is no file. */
  for (int i = 0; i < slots_needed; i++) {
    if (fat_write_dir_slot(mnt, search.slots[i], &entries[i]) != 0) {
      for (; i >= 0; i--)
        fat_dir_mark_deleted(mnt, NULL, 0, search.slots[i]);
      return -5;
    }
  }
  if (slot_out)
    *slot_out = search.slots[slots_needed - 1];
  return 0;
}

// Find a file in a directory
static int fat_finddir_locked(fat_mount_t *mnt, vfs_node_t *node, char *name,
                              vfs_node_t **out) {
  uint32_t cluster = node->impl;
  if (cluster == 0)
    cluster = mnt->root_cluster;

  fat_lookup_t found;
  if (fat_dir_lookup_raw(mnt, cluster, name, &found) != 0 || !found.found)
    return 0;

  fat_node_t *live;
  int rc = fat_live_ref(mnt, found.sfn_slot, &live);
  if (rc)
    return rc;
  if (live) {
    *out = &live->vfs;
    return 0;
  }

  uint32_t entry_cluster = fat_entry_cluster(mnt, &found.sfn_entry);
  *out = fat_make_vfs_node(mnt, &found.sfn_entry, entry_cluster,
                           found.lfn_name, cluster, found.sfn_slot, true);
  return 0;
}

vfs_node_t *fat_finddir_impl(vfs_node_t *node, char *name) {
  fat_mount_t *mnt = node ? (fat_mount_t *)node->device : NULL;
  if (!mnt || !name || !fat_lock(mnt))
    return NULL;
  vfs_node_t *found = NULL;
  while (fat_finddir_locked(mnt, node, name, &found) == FAT_RETRY)
    fat_relock(mnt);
  fat_unlock(mnt);
  return found;
}
