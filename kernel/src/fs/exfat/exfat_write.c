#include "exfat_internal.h"

static void exfat_store64(uint8_t *p, uint64_t value) {
  exfat_store32(p, (uint32_t)value);
  exfat_store32(p + 4, (uint32_t)(value >> 32));
}

static bool exfat_name_equal(exfat_mount_t *mnt, const char *a, const char *b) {
  if (!mnt->upcase)
    return strcasecmp(a, b) == 0;
  uint16_t left[255], right[255];
  int n = exfat_utf8_to_utf16(a, left, false);
  if (n < 0 || n != exfat_utf8_to_utf16(b, right, false))
    return false;
  for (int i = 0; i < n; i++) {
    if (mnt->upcase[left[i]] != mnt->upcase[right[i]])
      return false;
  }
  return true;
}

static int exfat_tx_bitmap(exfat_transaction_t *tx, uint32_t cluster,
                            bool modify, bool allocated) {
  if (!exfat_is_valid_cluster(tx->mnt, cluster)) {
    tx->error = -EIO;
    return -1;
  }
  uint32_t bit = cluster - 2;
  uint32_t byte = bit / 8;
  exfat_mount_t *mnt = tx->mnt;
  uint32_t bitmap = mnt->bitmap_chain[byte / mnt->bytes_per_cluster];
  uint32_t offset = byte % mnt->bytes_per_cluster;
  uint64_t lba = exfat_cluster_lba(mnt, bitmap) + offset / mnt->bytes_per_sector;
  uint8_t *sector = exfat_tx_sector(tx, lba, modify);
  if (!sector)
    return -1;
  uint8_t *map = sector + offset % mnt->bytes_per_sector;
  uint8_t mask = (uint8_t)(1u << (bit % 8));
  if (modify) {
    if (allocated)
      *map |= mask;
    else
      *map &= (uint8_t)~mask;
  }
  return (*map & mask) != 0;
}

static uint32_t exfat_alloc_cluster(exfat_transaction_t *tx) {
  exfat_mount_t *mnt = tx->mnt;
  uint32_t cluster = mnt->alloc_hint;
  for (uint32_t i = 0; i < mnt->cluster_count; i++) {
    if (!exfat_is_valid_cluster(mnt, cluster))
      cluster = 2;
    int used = exfat_tx_bitmap(tx, cluster, false, false);
    if (used < 0)
      return 0;
    if (!used) {
      exfat_tx_bitmap(tx, cluster, true, true);
      exfat_tx_fat(tx, cluster, true, EXFAT_EOC);
      mnt->alloc_hint = cluster + 1;
      return tx->error ? 0 : cluster;
    }
    cluster++;
  }
  tx->error = -ENOSPC;
  return 0;
}

void exfat_apply_stream(exfat_node_t *entry, const exfat_stream_t *stream) {
  entry->node.impl = stream->first;
  __atomic_store_n(&entry->data_length, stream->length, __ATOMIC_RELEASE);
  entry->valid_data_length = stream->valid;
  entry->fat_verified = true;
  if (stream->contiguous)
    entry->node.flags |= FS_EXFAT_CONTIG;
  else
    entry->node.flags &= ~FS_EXFAT_CONTIG;
  __atomic_store_n(&entry->node.length, stream->length > UINT32_MAX
                       ? UINT32_MAX : (uint32_t)stream->length, __ATOMIC_RELEASE);
}

static uint32_t exfat_tx_next(exfat_transaction_t *tx,
                              const exfat_stream_t *stream, uint32_t cluster) {
  return stream->contiguous ? cluster + 1 : exfat_tx_fat(tx, cluster, false, 0);
}

int exfat_validate_stream(exfat_transaction_t *tx, exfat_node_t *entry) {
  if (entry->fat_verified)
    return 0;
  exfat_stream_t stream = exfat_node_stream(entry);
  if (!stream.length)
    return stream.first ? -EIO : 0;
  uint32_t cluster = stream.first;
  uint32_t count = (stream.length - 1) / tx->mnt->bytes_per_cluster + 1;
  for (uint32_t i = 0; i < count; i++) {
    if (exfat_tx_bitmap(tx, cluster, false, false) != 1)
      return tx->error ? tx->error : -EIO;
    cluster = exfat_tx_next(tx, &stream, cluster);
  }
  if (tx->error || (!stream.contiguous && cluster != EXFAT_EOC))
    return -EIO;
  entry->fat_verified = true;
  return 0;
}

int exfat_resize_stream(exfat_transaction_t *tx, exfat_stream_t *stream,
                                uint64_t length) {
  uint32_t cluster_size = tx->mnt->bytes_per_cluster;
  uint64_t capacity = (uint64_t)tx->mnt->cluster_count * cluster_size;
  if (length > capacity)
    return -ENOSPC;
  if (stream->length > capacity)
    return -EIO;
  uint32_t old_count = stream->length ? (stream->length - 1) / cluster_size + 1 : 0;
  uint32_t new_count = length ? (length - 1) / cluster_size + 1 : 0;
  uint32_t last = 0;
  if (old_count != new_count) {
    uint32_t cluster = stream->first;
    for (uint32_t i = 0; i < old_count; i++) {
      if (exfat_tx_bitmap(tx, cluster, false, false) != 1)
        return tx->error ? tx->error : -EIO;
      uint32_t next = exfat_tx_next(tx, stream, cluster);
      if (i >= new_count) {
        exfat_tx_bitmap(tx, cluster, true, false);
        exfat_tx_fat(tx, cluster, true, 0);
      } else {
        last = cluster;
        if (stream->contiguous && new_count > old_count)
          exfat_tx_fat(tx, cluster, true, EXFAT_EOC);
      }
      if (stream->contiguous && new_count > old_count && i + 1 < old_count)
        exfat_tx_fat(tx, cluster, true, next);
      cluster = next;
    }
    if (old_count && !stream->contiguous && cluster != EXFAT_EOC)
      return -EIO;
    if (new_count < old_count && last && !stream->contiguous)
      exfat_tx_fat(tx, last, true, EXFAT_EOC);
    for (uint32_t i = old_count; i < new_count && !tx->error; i++) {
      uint32_t allocated = exfat_alloc_cluster(tx);
      if (!allocated)
        break;
      if (last)
        exfat_tx_fat(tx, last, true, allocated);
      else
        stream->first = allocated;
      last = allocated;
    }
    if (!new_count)
      stream->first = 0;
    if (new_count > old_count || !new_count)
      stream->contiguous = false;
  }
  stream->length = length;
  if (stream->valid > length)
    stream->valid = length;
  return tx->error;
}

int exfat_load_set(exfat_transaction_t *tx,
                          const exfat_entry_location_t *location,
                          uint8_t set[EXFAT_MAX_ENTRIES][EXFAT_ENTRY_SIZE]) {
  for (uint8_t i = 0; i < location->count; i++) {
    const uint8_t *slot = exfat_tx_slot(tx, location->slots[i], false);
    if (!slot)
      return tx->error;
    memcpy(set[i], slot, EXFAT_ENTRY_SIZE);
  }
  return 0;
}

int exfat_store_set(exfat_transaction_t *tx,
                           const exfat_entry_location_t *location,
                           uint8_t set[EXFAT_MAX_ENTRIES][EXFAT_ENTRY_SIZE]) {
  uint16_t sum = 0;
  for (uint8_t i = 0; i < location->count; i++)
    sum = exfat_entry_checksum(sum, set[i], i == 0);
  exfat_store16(set[0] + 2, sum);
  for (uint8_t i = 0; i < location->count; i++) {
    uint8_t *slot = exfat_tx_slot(tx, location->slots[i], true);
    if (!slot)
      return tx->error;
    memcpy(slot, set[i], EXFAT_ENTRY_SIZE);
  }
  return 0;
}

unsigned exfat_month_days(unsigned year, unsigned month) {
  static const uint8_t days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  bool leap = !(year % 4) && ((year % 100) || !(year % 400));
  return days[month - 1] + (month == 2 && leap);
}

uint32_t exfat_disk_time(uint64_t timestamp) {
  if (timestamp < 315532800)
    timestamp = 315532800;
  if (timestamp >= 4354819200ULL)
    timestamp = 4354819199ULL;
  uint32_t days = (uint32_t)(timestamp / 86400);
  unsigned year = 1970;
  while (days >= 337 + exfat_month_days(year, 2)) {
    days -= 337 + exfat_month_days(year, 2);
    year++;
  }
  unsigned month = 1;
  while (days >= exfat_month_days(year, month))
    days -= exfat_month_days(year, month++);
  return ((year - 1980) << 25) | (month << 21) | ((days + 1) << 16) |
         ((timestamp / 3600 % 24) << 11) | ((timestamp / 60 % 60) << 5) |
         (timestamp % 60 / 2);
}

static void exfat_set_stream(uint8_t *entry, const exfat_stream_t *stream) {
  entry[1] = 1u | (stream->contiguous ? EXFAT_FLAG_NO_FAT_CHAIN : 0);
  exfat_store64(entry + 8, stream->valid);
  exfat_store32(entry + 20, stream->first);
  exfat_store64(entry + 24, stream->length);
}

int exfat_update_stream(exfat_transaction_t *tx, const exfat_node_t *entry,
                                const exfat_stream_t *stream, uint32_t now) {
  if (entry->unlinked)
    return 0;
  uint8_t set[EXFAT_MAX_ENTRIES][EXFAT_ENTRY_SIZE];
  int rc = exfat_load_set(tx, &entry->location, set);
  if (rc)
    return rc;
  if (entry->location.count < 3 || set[0][0] != EXFAT_TYPE_FILE ||
      set[1][0] != EXFAT_TYPE_STREAM)
    return -EIO;
  exfat_set_stream(set[1], stream);
  exfat_store32(set[0] + 12, exfat_disk_time(now));
  set[0][21] = exfat_disk_cs(now);
  set[0][23] = 0x80; /* UTC */
  if (!(exfat_le16(set[0] + 4) & EXFAT_ATTR_DIR))
    set[0][4] |= 0x20; /* Archive */
  return exfat_store_set(tx, &entry->location, set);
}

static uint64_t exfat_write_range(exfat_transaction_t *tx, const exfat_stream_t *stream,
                                  uint64_t offset, uint64_t size,
                                  const uint8_t *data, uint8_t *sector) {
  exfat_mount_t *mnt = tx->mnt;
  uint32_t cluster_size = mnt->bytes_per_cluster;
  uint32_t sector_size = mnt->bytes_per_sector;
  uint32_t cluster = stream->first;
  uint64_t skip = offset / cluster_size;
  if (!exfat_is_valid_cluster(mnt, cluster) || skip >= mnt->cluster_count)
    return 0;
  if (stream->contiguous) {
    if (skip > mnt->cluster_count + 1 - cluster)
      return 0;
    cluster += (uint32_t)skip;
  } else {
    while (skip-- > 0 && !tx->error)
      cluster = exfat_tx_next(tx, stream, cluster);
  }

  uint32_t within = offset % cluster_size;
  uint64_t done = 0;
  while (done < size && exfat_tx_bitmap(tx, cluster, false, false) == 1) {
    uint32_t start = within % sector_size;
    uint32_t chunk = sector_size - start;
    if (chunk > size - done)
      chunk = size - done;
    uint64_t lba = exfat_cluster_lba(mnt, cluster) + within / sector_size;
    if (chunk < sector_size && exfat_read_vol_sectors(mnt, lba, 1, sector) != 0)
      break;
    if (data)
      memcpy(sector + start, data + done, chunk);
    else
      memset(sector + start, 0, chunk);
    if (exfat_write_sector(mnt, lba, sector) != 0)
      break;
    done += chunk;
    within += chunk;
    if (within == cluster_size && done < size) {
      within = 0;
      cluster = exfat_tx_next(tx, stream, cluster);
    }
  }
  return done;
}

uint32_t exfat_write_file(vfs_node_t *node, uint64_t offset,
                                 uint32_t size, uint8_t *buffer,
                                 uint64_t *append_end, bool writeback) {
  if (!size)
    return 0;
  exfat_mount_t *mnt = node->device;
  exfat_node_t *entry = (exfat_node_t *)node;
  uint8_t *staged = NULL;
  if (is_user_ptr((uint64_t)buffer)) {
    staged = kmalloc(size);
    if (!staged)
      return (uint32_t)-ENOMEM;
    if (copy_from_user(staged, buffer, size)) {
      kfree(staged);
      return (uint32_t)-EFAULT;
    }
    buffer = staged;
  }
  uint32_t written = 0;
  int rc = exfat_begin_write(mnt);
  if (rc) {
    kfree(staged);
    return (uint32_t)rc;
  }
  exfat_transaction_t tx = {.mnt = mnt};
  uint8_t *sector = NULL;
  exfat_stream_t stream = exfat_node_stream(entry);
  uint64_t old_length = stream.length;
  uint64_t old_valid = stream.valid;
  if (append_end)
    offset = stream.length;
  if (mnt->write_failed) {
    rc = -EROFS;
    goto out;
  }
  if (offset > INT64_MAX || size > (uint64_t)INT64_MAX - offset) {
    rc = -EFBIG;
    goto out;
  }
  uint64_t end = offset + size;
  if (mnt->overwrite_only && end > old_valid) {
    rc = -EOPNOTSUPP;
    goto out;
  }
  rc = exfat_validate_stream(&tx, entry);
  if (rc)
    goto out;
  uint32_t now = (uint32_t)rtc_get_timestamp();
  if (end > stream.length && (rc = exfat_resize_stream(&tx, &stream, end)) != 0)
    goto out;
  if (end > stream.valid)
    stream.valid = end;
  rc = mnt->overwrite_only ? 0 : exfat_update_stream(&tx, entry, &stream, now);
  if (rc)
    goto out;
  sector = kmalloc(mnt->bytes_per_sector);
  if (!sector) {
    rc = -ENOMEM;
    goto out;
  }
  if (offset > old_valid &&
      exfat_write_range(&tx, &stream, old_valid, offset - old_valid, NULL, sector) !=
          offset - old_valid) {
    rc = -EIO;
    goto out;
  }
  written = exfat_write_range(&tx, &stream, offset, size, buffer, sector);
  rc = written == size ? exfat_tx_commit(&tx) : -EIO;
  if (!rc) {
    exfat_apply_stream(entry, &stream);
    if (!mnt->overwrite_only)
      node->mtime = node->ctime = now;
  } else {
    uint64_t visible = offset < old_valid ? old_valid - offset : 0;
    if (written > visible)
      written = visible;
  }
  if (written && append_end)
    *append_end = offset + written;
  if (!writeback && written && (node->flags & FS_PAGE_CACHE)) {
    if (old_length <= UINT32_MAX && stream.length > UINT32_MAX)
      vfs_cache_invalidate(node, 0xFFFFF000u);
    if (offset < 0x100000000ULL) {
      uint64_t pc_limit = stream.length > UINT32_MAX ? 0xFFFFF000ULL : 0x100000000ULL;
      if (offset < pc_limit) {
        uint64_t max_len = pc_limit - offset;
        uint32_t cache_len = written < max_len ? written : (uint32_t)max_len;
        vfs_cache_update_or_invalidate(node, (uint32_t)offset, cache_len, buffer);
      }
      if (pc_limit == 0xFFFFF000ULL && offset + written > 0xFFFFF000ULL)
        vfs_cache_invalidate(node, 0xFFFFF000u);
    }
  }
out:
  exfat_tx_discard(&tx);
  kfree(sector);
  exfat_end_write(mnt);
  kfree(staged);
  return written ? written : (uint32_t)rc;
}

uint32_t exfat_write_impl(vfs_node_t *node, uint64_t offset,
                                 uint32_t size, uint8_t *data) {
  return exfat_write_file(node, offset, size, data, NULL, false);
}

uint32_t exfat_append_impl(vfs_node_t *node, uint32_t size, uint8_t *data,
                                  uint64_t *end) {
  return exfat_write_file(node, 0, size, data, end, false);
}

int exfat_truncate_impl(vfs_node_t *node, uint64_t length) {
  exfat_mount_t *mnt = node->device;
  exfat_node_t *entry = (exfat_node_t *)node;
  vfs_cache_sync(node);
  int rc = exfat_begin_write(mnt);
  if (rc)
    return rc;
  exfat_transaction_t tx = {.mnt = mnt};
  exfat_stream_t stream = exfat_node_stream(entry);
  uint32_t now = (uint32_t)rtc_get_timestamp();
  rc = mnt->write_failed ? -EROFS : exfat_validate_stream(&tx, entry);
  if (!rc)
    rc = exfat_resize_stream(&tx, &stream, length);
  if (!rc)
    rc = exfat_update_stream(&tx, entry, &stream, now);
  if (!rc)
    rc = exfat_tx_commit(&tx);
  if (!rc) {
    exfat_apply_stream(entry, &stream);
    node->mtime = node->ctime = now;
    vfs_cache_clear(node);
  }
  exfat_tx_discard(&tx);
  exfat_end_write(mnt);
  return rc;
}

int exfat_dir_init(exfat_dir_cursor_t *cur, vfs_node_t *dir) {
  exfat_mount_t *mnt = dir->device;
  bool root = exfat_is_root(mnt, dir);
  if (!root && ((exfat_node_t *)dir)->unlinked)
    return -ENOENT;
  int rc = exfat_cursor_init(cur, mnt, dir->impl,
                            !root && (dir->flags & FS_EXFAT_CONTIG));
  if (!rc && !root) {
    if (!dir->length || dir->length % mnt->bytes_per_cluster) {
      exfat_cursor_free(cur);
      return -EIO;
    }
    uint32_t remaining = dir->length / mnt->bytes_per_cluster - 1;
    cur->bounded = true;
    if (remaining < cur->clusters_left)
      cur->clusters_left = remaining;
  }
  return rc ? -EIO : 0;
}

/* Called under the mount's mutation gate when directory contents can change. */
int exfat_lookup_info(vfs_node_t *dir, const char *name,
                              exfat_entry_info_t *info) {
  exfat_dir_cursor_t cursor;
  int rc = exfat_dir_init(&cursor, dir);
  if (rc)
    return rc;
  rc = -ENOENT;
  while (exfat_cursor_next_item(&cursor, info)) {
    if (exfat_name_equal(cursor.mnt, info->name, name)) {
      rc = 0;
      break;
    }
  }
  if (cursor.error)
    rc = cursor.error;
  exfat_cursor_free(&cursor);
  return rc;
}

static int exfat_zero_cluster(exfat_mount_t *mnt, uint32_t cluster) {
  uint8_t *zero = kcalloc(1, mnt->bytes_per_sector);
  if (!zero)
    return -ENOMEM;
  uint64_t lba = exfat_cluster_lba(mnt, cluster);
  int rc = 0;
  for (uint32_t i = 0; i < mnt->sectors_per_cluster; i++) {
    if (exfat_write_sector(mnt, lba + i, zero) != 0) {
      rc = -EIO;
      break;
    }
  }
  kfree(zero);
  return rc;
}

int exfat_find_slots(exfat_transaction_t *tx, vfs_node_t *dir,
                             uint8_t count, exfat_entry_location_t *location,
                             exfat_stream_t *grown) {
  exfat_mount_t *mnt = tx->mnt;
  bool root = exfat_is_root(mnt, dir);
  exfat_stream_t stream = root ? (exfat_stream_t){.first = mnt->root_cluster}
                               : exfat_node_stream((exfat_node_t *)dir);
  uint32_t cluster = stream.first;
  uint32_t seen = 0;
  uint32_t slots_per_cluster = mnt->bytes_per_cluster / EXFAT_ENTRY_SIZE;
  bool end = false;
  location->count = 0;
  while (seen++ < mnt->cluster_count && exfat_is_valid_cluster(mnt, cluster)) {
    uint32_t capacity = root ? mnt->cluster_count : stream.length / mnt->bytes_per_cluster;
    uint64_t start = exfat_cluster_lba(mnt, cluster) * mnt->bytes_per_sector;
    uint32_t next = stream.contiguous && seen == capacity ? EXFAT_EOC
                    : exfat_tx_next(tx, &stream, cluster);
    if (tx->error)
      return tx->error;
    if ((!root && seen == capacity && next != EXFAT_EOC) ||
        (!root && seen < capacity && next == EXFAT_EOC))
      return -EIO;
    for (uint32_t i = 0; i < slots_per_cluster; i++) {
      uint64_t position = start + (uint64_t)i * EXFAT_ENTRY_SIZE;
      uint8_t *slot = exfat_tx_slot(tx, position, false);
      if (!slot)
        return tx->error;
      if (!slot[0])
        end = true;
      if (!end && (slot[0] & 0x80)) {
        location->count = 0;
        continue;
      }
      location->slots[location->count++] = position;
      if (location->count == count) {
        if (end && (i + 1 < slots_per_cluster || exfat_is_valid_cluster(mnt, next))) {
          uint64_t after = i + 1 < slots_per_cluster
              ? position + EXFAT_ENTRY_SIZE
              : exfat_cluster_lba(mnt, next) * mnt->bytes_per_sector;
          uint8_t *marker = exfat_tx_slot(tx, after, true);
          if (!marker)
            return tx->error;
          memset(marker, 0, EXFAT_ENTRY_SIZE);
        }
        return 0;
      }
    }
    if (next == EXFAT_EOC) {
      if (root) {
        next = exfat_alloc_cluster(tx);
        if (next)
          exfat_tx_fat(tx, cluster, true, next);
      } else {
        if (stream.length > UINT32_MAX - mnt->bytes_per_cluster)
          return -ENOSPC;
        int rc = exfat_resize_stream(tx, &stream, stream.length + mnt->bytes_per_cluster);
        if (rc)
          return rc;
        next = exfat_tx_fat(tx, cluster, false, 0);
        stream.valid = stream.length;
        *grown = stream;
      }
      if (!next || tx->error)
        return tx->error ? tx->error : -EIO;
      int rc = exfat_zero_cluster(mnt, next);
      if (rc)
        return rc;
      /* Allocation may have cached a sector before the direct zeroing. */
      tx->cached_lba = UINT64_MAX;
    }
    cluster = next;
  }
  return -EIO;
}

void exfat_set_name(exfat_mount_t *mnt,
                           uint8_t set[EXFAT_MAX_ENTRIES][EXFAT_ENTRY_SIZE],
                           const uint16_t *name, unsigned length) {
  uint16_t hash = 0;
  unsigned entries = (length + 14) / 15;
  set[0][1] = (uint8_t)(entries + 1);
  set[1][3] = (uint8_t)length;
  memset(set[2], 0, entries * EXFAT_ENTRY_SIZE);
  for (unsigned i = 0; i < entries; i++)
    set[i + 2][0] = EXFAT_TYPE_NAME;
  for (unsigned i = 0; i < length; i++) {
    uint16_t upper = mnt->upcase[name[i]];
    exfat_store16(set[2 + i / 15] + 2 + i % 15 * 2, name[i]);
    hash = (uint16_t)((hash >> 1) + ((hash & 1u) << 15) + (upper & 255));
    hash = (uint16_t)((hash >> 1) + ((hash & 1u) << 15) + (upper >> 8));
  }
  exfat_store16(set[1] + 4, hash);
}

static int exfat_create_node(vfs_node_t *dir, const char *name,
                              uint16_t permission, bool directory) {
  if (strlen(name) >= sizeof(dir->name))
    return -ENAMETOOLONG;
  uint16_t utf16[255];
  int len = exfat_utf8_to_utf16(name, utf16, true);
  if (len < 0)
    return len;
  exfat_mount_t *mnt = dir->device;
  int rc = exfat_begin_write(mnt);
  if (rc)
    return rc;
  exfat_transaction_t tx = {.mnt = mnt};
  exfat_entry_info_t info;
  exfat_stream_t stream = {0}, grown = {0};
  exfat_entry_location_t location;
  uint8_t set[EXFAT_MAX_ENTRIES][EXFAT_ENTRY_SIZE] = {{0}};
  rc = mnt->write_failed ? -EROFS : exfat_lookup_info(dir, name, &info);
  if (rc != -ENOENT) {
    if (!rc)
      rc = -EEXIST;
    goto out;
  }
  if (directory) {
    rc = exfat_resize_stream(&tx, &stream, mnt->bytes_per_cluster);
    if (rc || (rc = exfat_zero_cluster(mnt, stream.first)) != 0)
      goto out;
    stream.valid = stream.length;
  }
  rc = exfat_find_slots(&tx, dir, 2 + (len + 14) / 15, &location, &grown);
  if (rc)
    goto out;
  uint32_t now = (uint32_t)rtc_get_timestamp();
  if (grown.length && (rc = exfat_update_stream(&tx, (exfat_node_t *)dir, &grown, now)))
    goto out;
  set[0][0] = EXFAT_TYPE_FILE;
  uint16_t attributes = directory ? EXFAT_ATTR_DIR : 0x20;
  if (!directory && !(permission & 0222))
    attributes |= EXFAT_ATTR_READONLY;
  exfat_store16(set[0] + 4, attributes);
  uint32_t stamp = exfat_disk_time(now);
  uint8_t cs = exfat_disk_cs(now);
  for (unsigned i = 0; i < 3; i++) {
    exfat_store32(set[0] + 8 + i * 4, stamp);
    set[0][22 + i] = 0x80;
  }
  set[0][20] = cs;
  set[0][21] = cs;
  set[1][0] = EXFAT_TYPE_STREAM;
  exfat_set_stream(set[1], &stream);
  exfat_set_name(mnt, set, utf16, (unsigned)len);
  rc = exfat_store_set(&tx, &location, set);
  if (!rc)
    rc = exfat_tx_commit(&tx);
  if (!rc && grown.length)
    exfat_apply_stream((exfat_node_t *)dir, &grown);
out:
  exfat_tx_discard(&tx);
  exfat_end_write(mnt);
  return rc;
}

int exfat_create_impl(vfs_node_t *node, char *name, uint16_t permission) {
  return exfat_create_node(node, name, permission, false);
}

int exfat_mkdir_impl(vfs_node_t *node, char *name, uint16_t permission) {
  return exfat_create_node(node, name, permission, true);
}

void exfat_node_destroy(vfs_node_t *node) {
  exfat_mount_t *mnt = node->device;
  if (!mnt || ((node->flags & FS_PERSISTENT) && !(node->flags & FS_DELETED)))
    return;
  exfat_node_t *entry = (exfat_node_t *)node;
  if (mnt->writable && !mnt->overwrite_only) {
    spinlock_acquire(&mnt->nodes_lock);
    exfat_node_t **link = &mnt->nodes;
    while (*link && *link != entry)
      link = &(*link)->next;
    if (*link)
      *link = entry->next;
    spinlock_release(&mnt->nodes_lock);
    if (entry->unlinked) {
      int rc = exfat_lock(mnt, false);
      if (!rc) {
        exfat_transaction_t tx = {.mnt = mnt, .orphan_delta = -1};
        exfat_stream_t stream = exfat_node_stream(entry);
        rc = mnt->write_failed ? -EROFS : exfat_resize_stream(&tx, &stream, 0);
        if (!rc)
          rc = exfat_tx_commit(&tx);
        if (rc)
          mnt->write_failed = true;
        exfat_tx_discard(&tx);
        exfat_end_write(mnt);
      }
    }
  }
  node->device = NULL;
  exfat_mount_put(mnt);
}
