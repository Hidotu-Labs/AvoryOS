#include "exfat_internal.h"

#define EXFAT_TYPE_EOD 0x00
#define EXFAT_TYPE_LABEL 0x83

spinlock_t exfat_mount_lock = SPINLOCK_INIT;
exfat_mount_t *exfat_mounts;

void exfat_mount_free(exfat_mount_t *mnt) {
  spinlock_acquire(&exfat_mount_lock);
  exfat_mount_t **link = &exfat_mounts;
  while (*link != mnt)
    link = &(*link)->next;
  *link = mnt->next;
  spinlock_release(&exfat_mount_lock);
  kfree(mnt->upcase);
  kfree(mnt->bitmap_chain);
  kfree(mnt->root_node);
  block_put(mnt->dev);
  kfree(mnt);
}

int exfat_read_vol_sectors(exfat_mount_t *mnt, uint64_t vol_lba,
                                  uint32_t count, void *buffer) {
  if (!mnt || !mnt->dev || !mnt->dev->read_sectors || !buffer || count == 0)
    return -1;

  uint32_t dev_ss = mnt->dev->sector_size ? mnt->dev->sector_size : 512;
  uint32_t vol_ss = mnt->bytes_per_sector;
  if (vol_ss % dev_ss == 0) {
    uint32_t scale = vol_ss / dev_ss;
    if (count > UINT32_MAX / scale || vol_lba > UINT64_MAX / scale)
      return -1;
    return mnt->dev->read_sectors(mnt->dev, vol_lba * scale, count * scale, buffer);
  }

  uint64_t byte_off = vol_lba * (uint64_t)vol_ss;
  uint64_t total_bytes = (uint64_t)count * (uint64_t)vol_ss;
  uint8_t *bounce = kmalloc(dev_ss);
  if (!bounce)
    return -1;

  uint8_t *dst = (uint8_t *)buffer;
  uint64_t done = 0;
  while (done < total_bytes) {
    uint64_t cur = byte_off + done;
    uint64_t dev_lba = cur / dev_ss;
    uint32_t in_sec = (uint32_t)(cur % dev_ss);
    uint32_t chunk = dev_ss - in_sec;
    if ((uint64_t)chunk > total_bytes - done)
      chunk = (uint32_t)(total_bytes - done);
    if (mnt->dev->read_sectors(mnt->dev, dev_lba, 1, bounce) != 0) {
      kfree(bounce);
      return -1;
    }
    memcpy(dst + done, bounce + in_sec, chunk);
    done += chunk;
  }
  kfree(bounce);
  return 0;
}

static int exfat_read_fat_entry(exfat_mount_t *mnt, uint32_t cluster,
                                uint8_t *sector, uint64_t *cached_lba,
                                uint32_t *next) {
  if (!exfat_is_valid_cluster(mnt, cluster))
    return -1;

  uint64_t fat_byte = (uint64_t)cluster * 4u;
  uint64_t lba = (uint64_t)mnt->fat_offset + fat_byte / mnt->bytes_per_sector;
  if (lba >= (uint64_t)mnt->fat_offset + mnt->fat_length)
    return -1;
  if (lba != *cached_lba) {
    if (exfat_read_vol_sectors(mnt, lba, 1, sector) != 0)
      return -1;
    *cached_lba = lba;
  }
  *next = exfat_le32(sector + fat_byte % mnt->bytes_per_sector);
  return 0;
}

uint32_t exfat_next_cluster(exfat_mount_t *mnt, uint32_t cluster,
                                   bool contig) {
  if (!exfat_is_valid_cluster(mnt, cluster))
    return 0xFFFFFFFFu;
  if (contig) {
    uint32_t next = cluster + 1u;
    return exfat_is_valid_cluster(mnt, next) ? next : 0xFFFFFFFFu;
  }

  uint8_t *sector = kmalloc(mnt->bytes_per_sector);
  if (!sector)
    return 0xFFFFFFFFu;
  uint64_t cached_lba = UINT64_MAX;
  uint32_t next;
  int rc = exfat_read_fat_entry(mnt, cluster, sector, &cached_lba, &next);
  kfree(sector);
  return rc == 0 ? next : 0xFFFFFFFFu;
}

static uint32_t exfat_dos_time_to_unix(uint32_t dt, uint8_t utc_offset,
                                       uint8_t centiseconds) {
  uint32_t sec = (dt & 0x1Fu) * 2u;
  uint32_t min = (dt >> 5) & 0x3Fu;
  uint32_t hour = (dt >> 11) & 0x1Fu;
  uint32_t day = (dt >> 16) & 0x1Fu;
  uint32_t month = (dt >> 21) & 0x0Fu;
  uint32_t year = 1980u + ((dt >> 25) & 0x7Fu);
  if (month < 1 || month > 12 || day < 1 || day > exfat_month_days(year, month) ||
      hour > 23 || min > 59 || sec > 58)
    return 0;
  uint32_t days = day - 1;
  for (unsigned y = 1970; y < year; y++)
    days += 337 + exfat_month_days(y, 2);
  for (unsigned m = 1; m < month; m++)
    days += exfat_month_days(year, m);
  int32_t quarters = utc_offset & 0x7f;
  if (quarters & 0x40)
    quarters -= 128;
  uint64_t time = (uint64_t)days * 86400 + hour * 3600 + min * 60 + sec +
                  (centiseconds >= 100);
  if (utc_offset & 0x80)
    time -= quarters * 900;
  return time > UINT32_MAX ? UINT32_MAX : (uint32_t)time;
}

static bool exfat_append_utf8(char *out, size_t cap, size_t *pos, uint32_t ch) {
  size_t needed = ch < 0x80 ? 1 : (ch < 0x800 ? 2 : (ch < 0x10000 ? 3 : 4));
  if (*pos + needed >= cap)
    return false;
  if (ch < 0x80u) {
    out[(*pos)++] = (char)ch;
  } else if (ch < 0x800u) {
    out[(*pos)++] = (char)(0xC0u | (ch >> 6));
    out[(*pos)++] = (char)(0x80u | (ch & 0x3Fu));
  } else if (ch < 0x10000) {
    out[(*pos)++] = (char)(0xE0u | (ch >> 12));
    out[(*pos)++] = (char)(0x80u | ((ch >> 6) & 0x3Fu));
    out[(*pos)++] = (char)(0x80u | (ch & 0x3Fu));
  } else {
    out[(*pos)++] = (char)(0xf0u | (ch >> 18));
    out[(*pos)++] = (char)(0x80u | ((ch >> 12) & 0x3fu));
    out[(*pos)++] = (char)(0x80u | ((ch >> 6) & 0x3fu));
    out[(*pos)++] = (char)(0x80u | (ch & 0x3fu));
  }
  return true;
}

int exfat_utf8_to_utf16(const char *name, uint16_t *out, bool creating) {
  unsigned count = 0;
  const uint8_t *p = (const uint8_t *)name;
  while (*p) {
    uint32_t ch = *p++;
    if (ch >= 0x80) {
      unsigned extra;
      uint32_t minimum;
      if (ch >= 0xc2 && ch <= 0xdf) {
        ch &= 0x1f;
        extra = 1;
        minimum = 0x80;
      } else if (ch >= 0xe0 && ch <= 0xef) {
        ch &= 0x0f;
        extra = 2;
        minimum = 0x800;
      } else if (ch >= 0xf0 && ch <= 0xf4) {
        ch &= 7;
        extra = 3;
        minimum = 0x10000;
      } else {
        return -EINVAL;
      }
      for (unsigned i = 0; i < extra; i++) {
        if ((*p & 0xc0) != 0x80)
          return -EINVAL;
        ch = (ch << 6) | (*p++ & 0x3f);
      }
      if (ch < minimum || ch > 0x10ffff || (ch >= 0xd800 && ch <= 0xdfff))
        return -EINVAL;
    }
    if (creating && (ch < 32 || (ch < 128 && strchr("\"*/:<>?\\|", ch))))
      return -EINVAL;
    if (count + (ch > 0xffff ? 2u : 1u) > 255)
      return -ENAMETOOLONG;
    if (ch > 0xffff) {
      ch -= 0x10000;
      out[count++] = 0xd800 | (ch >> 10);
      ch = 0xdc00 | (ch & 0x3ff);
    }
    out[count++] = (uint16_t)ch;
  }
  if (!count || (creating && (out[count - 1] == '.' || out[count - 1] == ' ')))
    return -EINVAL;
  return (int)count;
}

int exfat_cursor_init(exfat_dir_cursor_t *cur, exfat_mount_t *mnt,
                             uint32_t cluster, bool contig) {
  memset(cur, 0, sizeof(*cur));
  cur->mnt = mnt;
  cur->cluster = cluster;
  cur->contig = contig;
  cur->entries_per_cluster = mnt->bytes_per_cluster / 32u;
  cur->clusters_left = mnt->cluster_count - 1;
  if (!exfat_is_valid_cluster(mnt, cluster))
    return -1;
  cur->buf = kmalloc(mnt->bytes_per_cluster);
  if (!cur->buf)
    return -1;
  if (exfat_read_cluster(mnt, cluster, cur->buf) != 0) {
    kfree(cur->buf);
    cur->buf = NULL;
    return -1;
  }
  return 0;
}

const uint8_t *exfat_cursor_raw_next(exfat_dir_cursor_t *cur) {
  if (cur->eod)
    return NULL;
  if (cur->offset_in_cluster >= cur->entries_per_cluster) {
    if (cur->bounded && cur->contig && !cur->clusters_left) {
      cur->eod = true;
      return NULL;
    }
    cur->cluster = exfat_next_cluster(cur->mnt, cur->cluster, cur->contig);
    if (!cur->clusters_left && exfat_is_valid_cluster(cur->mnt, cur->cluster)) {
      cur->error = -EIO;
      cur->eod = true;
      return NULL;
    }
    if (!exfat_is_valid_cluster(cur->mnt, cur->cluster)) {
      cur->eod = true;
      return NULL;
    }
    if (exfat_read_cluster(cur->mnt, cur->cluster, cur->buf) != 0) {
      cur->error = -EIO;
      cur->eod = true;
      return NULL;
    }
    cur->offset_in_cluster = 0;
    cur->clusters_left--;
  }
  const uint8_t *e = cur->buf + cur->offset_in_cluster * 32u;
  cur->offset_in_cluster++;
  if (e[0] == EXFAT_TYPE_EOD) {
    cur->eod = true;
    return NULL;
  }
  return e;
}

static uint64_t exfat_cursor_slot(const exfat_dir_cursor_t *cur) {
  return exfat_cluster_lba(cur->mnt, cur->cluster) * cur->mnt->bytes_per_sector +
         (cur->offset_in_cluster - 1) * EXFAT_ENTRY_SIZE;
}

bool exfat_cursor_next_item(exfat_dir_cursor_t *cur,
                                   exfat_entry_info_t *out) {
  for (;;) {
    const uint8_t *e = exfat_cursor_raw_next(cur);
    if (!e)
      return false;

    if (e[0] == EXFAT_TYPE_BITMAP && cur->mnt->bitmap_cluster == 0) {
      cur->mnt->bitmap_cluster = exfat_le32(e + 20);
      cur->mnt->bitmap_length = exfat_le64(e + 24);
      continue;
    }

    if (e[0] != EXFAT_TYPE_FILE)
      continue;

    uint8_t sec_count = e[1];
    if (sec_count < 2 || sec_count > 18)
      continue;

    exfat_entry_location_t location = {.count = sec_count + 1};
    location.slots[0] = exfat_cursor_slot(cur);
    uint16_t attrs = exfat_le16(e + 4);
    uint16_t expected_checksum = exfat_le16(e + 2);
    uint16_t checksum = exfat_entry_checksum(0, e, true);
    uint32_t ctime = exfat_dos_time_to_unix(exfat_le32(e + 8), e[22], e[20]);
    uint32_t mtime = exfat_dos_time_to_unix(exfat_le32(e + 12), e[23], e[21]);
    uint32_t atime = exfat_dos_time_to_unix(exfat_le32(e + 16), e[24], 0);

    const uint8_t *stream = exfat_cursor_raw_next(cur);
    if (!stream)
      return false;
    location.slots[1] = exfat_cursor_slot(cur);
    uint8_t remaining = sec_count - 1u;
    if (stream[0] != EXFAT_TYPE_STREAM) {
      for (uint8_t i = 0; i < remaining; i++)
        if (!exfat_cursor_raw_next(cur))
          return false;
      continue;
    }

    bool contig = (stream[1] & EXFAT_FLAG_NO_FAT_CHAIN) != 0;
    checksum = exfat_entry_checksum(checksum, stream, false);
    uint8_t name_len = stream[3];
    uint64_t valid_data_len = exfat_le64(stream + 8);
    uint32_t first_cluster = exfat_le32(stream + 20);
    uint64_t data_len = exfat_le64(stream + 24);

    char name[768];
    size_t pos = 0;
    uint16_t chars_left = name_len;
    uint16_t high = 0;
    bool ok = name_len > 0 && valid_data_len <= data_len &&
              (data_len == 0 || exfat_is_valid_cluster(cur->mnt, first_cluster));

    for (uint8_t i = 0; i < remaining; i++) {
      const uint8_t *ne = exfat_cursor_raw_next(cur);
      if (!ne)
        return false;
      location.slots[i + 2] = exfat_cursor_slot(cur);
      checksum = exfat_entry_checksum(checksum, ne, false);
      if (ne[0] != EXFAT_TYPE_NAME) {
        if (chars_left || (ne[0] & 0xe0) != 0xe0)
          ok = false;
        continue;
      }
      for (int k = 0; k < 15 && chars_left > 0; k++) {
        uint16_t ch = exfat_le16(ne + 2 + k * 2);
        if (high) {
          if (ch < 0xdc00 || ch > 0xdfff ||
              !exfat_append_utf8(name, sizeof(name), &pos,
                  0x10000u + ((high - 0xd800u) << 10) + (ch - 0xdc00u)))
            ok = false;
          high = 0;
        } else if (ch >= 0xd800 && ch <= 0xdbff) {
          high = ch;
        } else if (!ch || (ch >= 0xdc00 && ch <= 0xdfff) ||
                   !exfat_append_utf8(name, sizeof(name), &pos, ch)) {
          ok = false;
        }
        chars_left--;
      }
    }

    if (!ok || !pos || chars_left || high || pos >= sizeof(out->name))
      continue;
    name[pos] = '\0';

    memset(out, 0, sizeof(*out));
    out->location = location;
    memcpy(out->name, name, pos + 1);
    out->first_cluster = first_cluster;
    out->valid_data_length = valid_data_len;
    out->data_length = data_len;
    out->attributes = attrs;
    out->contig = contig;
    out->checksum_ok = checksum == expected_checksum;
    out->ctime = ctime;
    out->mtime = mtime;
    out->atime = atime;
    return true;
  }
}

uint32_t exfat_read_impl(vfs_node_t *node, uint64_t offset,
                                uint32_t size, uint8_t *buffer) {
  exfat_mount_t *mnt = (exfat_mount_t *)node->device;
  if (!mnt || !buffer)
    return 0;

  exfat_node_t *entry = (exfat_node_t *)node;
  uint64_t file_size = entry->data_length;
  if (offset >= file_size || size == 0)
    return 0;
  if (size > file_size - offset)
    size = file_size - offset;

  bool to_user = is_user_ptr((uint64_t)buffer);
  uint64_t available = offset < entry->valid_data_length ? entry->valid_data_length - offset : 0;
  uint32_t initialized = available > size ? size : (uint32_t)available;

  uint32_t bytes_read = 0;
  if (initialized > 0) {
    bool contig = (node->flags & FS_EXFAT_CONTIG) != 0;
    uint32_t cluster_size = mnt->bytes_per_cluster;
    uint32_t cluster = node->impl;
    uint64_t skip = offset / cluster_size;
    if (skip >= mnt->cluster_count)
      return 0;
    if (contig) {
      if (skip > mnt->cluster_count + 1 - cluster)
        return 0;
      cluster += skip;
    } else {
      while (skip > 0 && exfat_is_valid_cluster(mnt, cluster)) {
        cluster = exfat_next_cluster(mnt, cluster, false);
        skip--;
      }
    }

    uint8_t *cluster_buf = kmalloc(cluster_size);
    if (!cluster_buf)
      return 0;

    uint32_t cluster_offset = offset % cluster_size;
    while (bytes_read < initialized && exfat_is_valid_cluster(mnt, cluster)) {
      if (exfat_read_cluster(mnt, cluster, cluster_buf) != 0)
        break;

      uint32_t to_copy = cluster_size - cluster_offset;
      if (to_copy > initialized - bytes_read)
        to_copy = initialized - bytes_read;

      if (to_user) {
        unsigned long uncopied = copy_to_user(buffer + bytes_read,
                                            cluster_buf + cluster_offset, to_copy);
        bytes_read += to_copy - (uint32_t)uncopied;
        if (uncopied > 0)
          break;
      } else {
        memcpy(buffer + bytes_read, cluster_buf + cluster_offset, to_copy);
        bytes_read += to_copy;
      }

      if (bytes_read == initialized)
        break;
      cluster_offset = 0;
      cluster = exfat_next_cluster(mnt, cluster, contig);
    }
    kfree(cluster_buf);
  }

  /* DataLength includes allocated bytes that have never been initialized. */
  if (bytes_read < initialized || bytes_read == size)
    return bytes_read;
  if (to_user)
    return size - (uint32_t)clear_user(buffer + bytes_read, size - bytes_read);
  memset(buffer + bytes_read, 0, size - bytes_read);
  return size;
}

int exfat_lock(exfat_mount_t *mnt, bool interruptible) {
  spinlock_acquire(&mnt->write_lock);
  while (mnt->writing) {
    struct thread *thread = sched_get_current();
    if (!thread || (interruptible && thread_has_pending_signal(thread))) {
      spinlock_release(&mnt->write_lock);
      return thread ? -EINTR : -EAGAIN;
    }
    wait_queue_entry_t waiter = {.thread = thread};
    thread->state = THREAD_BLOCKED;
    wait_queue_add(&mnt->write_waiters, &waiter);
    if (interruptible && thread_has_pending_signal(thread)) {
      thread->state = THREAD_RUNNING;
      wait_queue_remove(&mnt->write_waiters, &waiter);
      spinlock_release(&mnt->write_lock);
      return -EINTR;
    }
    spinlock_release(&mnt->write_lock);
    sched_yield();
    thread->state = THREAD_RUNNING;
    wait_queue_remove(&mnt->write_waiters, &waiter);
    spinlock_acquire(&mnt->write_lock);
  }
  mnt->writing = true;
  spinlock_release(&mnt->write_lock);
  return 0;
}

uint8_t *exfat_tx_sector(exfat_transaction_t *tx, uint64_t lba,
                                 bool modify) {
  if (tx->error)
    return NULL;
  uint32_t size = tx->mnt->bytes_per_sector;
  for (exfat_sector_change_t *s = tx->changes; s; s = s->next) {
    if (s->lba == lba)
      return s->data + size;
  }
  if (!tx->read_cache) {
    tx->read_cache = kmalloc(size);
    if (!tx->read_cache) {
      tx->error = -ENOMEM;
      return NULL;
    }
    tx->cached_lba = UINT64_MAX;
  }
  if (lba != tx->cached_lba) {
    if (lba >= tx->mnt->volume_length ||
        exfat_read_vol_sectors(tx->mnt, lba, 1, tx->read_cache) != 0) {
      tx->error = -EIO;
      return NULL;
    }
    tx->cached_lba = lba;
  }
  if (!modify)
    return tx->read_cache;

  exfat_sector_change_t *change = kmalloc(sizeof(*change) + 2 * size);
  if (!change) {
    tx->error = -ENOMEM;
    return NULL;
  }
  change->lba = lba;
  memcpy(change->data, tx->read_cache, size);
  memcpy(change->data + size, tx->read_cache, size);
  change->next = tx->changes;
  tx->changes = change;
  return change->data + size;
}

int exfat_tx_commit(exfat_transaction_t *tx) {
  if (tx->error)
    return tx->error;
  exfat_mount_t *mnt = tx->mnt;
  if (!tx->changes && !tx->orphan_delta)
    return 0;
  uint32_t size = mnt->bytes_per_sector;
  if (!tx->read_cache) {
    tx->read_cache = kmalloc(size);
    if (!tx->read_cache)
      return -ENOMEM;
  }
  uint8_t *boot = tx->read_cache;
  if (exfat_read_vol_sectors(mnt, 0, 1, boot) != 0)
    return -EIO;
  uint16_t flags = exfat_le16(boot + 106);
  if ((flags & 2) && !mnt->dirty)
    return -EIO;

  /* VolumeFlags is excluded from the boot checksum. Keep VolumeDirty set
   * until all metadata writes, or all rollback writes, have reached disk. */
  if (!mnt->dirty) {
    exfat_store16(boot + 106, flags | 2u);
    boot[112] = 0xff; /* Allocation bitmap is authoritative. */
    if (exfat_write_sector(mnt, 0, boot) != 0) {
      mnt->write_failed = true;
      return -EIO;
    }
    mnt->dirty = true;
  }
  exfat_sector_change_t *failed = NULL;
  for (exfat_sector_change_t *s = tx->changes; s; s = s->next) {
    if (exfat_write_sector(mnt, s->lba, s->data + size) != 0) {
      failed = s;
      break;
    }
  }
  if (failed) {
    for (exfat_sector_change_t *s = tx->changes; s; s = s->next) {
      if (exfat_write_sector(mnt, s->lba, s->data) != 0)
        mnt->write_failed = true;
      if (s == failed)
        break;
    }
  }
  if (mnt->write_failed)
    return -EIO;
  if (!failed)
    mnt->orphans += tx->orphan_delta;
  if (!mnt->orphans) {
    exfat_store16(boot + 106, flags & ~2u);
    if (exfat_write_sector(mnt, 0, boot) != 0) {
      /* Publish the committed metadata, but stop further mutations. */
      mnt->write_failed = true;
    } else {
      mnt->dirty = false;
    }
  }
  return failed ? -EIO : 0;
}

uint32_t exfat_tx_fat(exfat_transaction_t *tx, uint32_t cluster,
                             bool modify, uint32_t value) {
  if (!exfat_is_valid_cluster(tx->mnt, cluster)) {
    tx->error = -EIO;
    return EXFAT_EOC;
  }
  uint64_t byte = (uint64_t)cluster * 4;
  uint32_t size = tx->mnt->bytes_per_sector;
  uint8_t *sector = exfat_tx_sector(tx, tx->mnt->fat_offset + byte / size, modify);
  if (!sector)
    return EXFAT_EOC;
  uint8_t *entry = sector + byte % size;
  if (modify)
    exfat_store32(entry, value);
  return exfat_le32(entry);
}
