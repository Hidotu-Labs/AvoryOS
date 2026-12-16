#include <ascension/fs/iso9660.h>
#include "iso9660_internal.h"
#include "arch/uaccess.h"
#include "console/klog.h"
#include <ascension/mm/heap.h>
#include <ascension/fs/vfs.h>
#include <stddef.h>
#include <stdint.h>

static void iso_node_destroy(vfs_node_t *node);
static struct dirent *iso_readdir_impl(vfs_node_t *node, uint64_t cookie);
static int iso_readdir_batch_impl(vfs_node_t *node, uint64_t cookie,
                                  readdir_emit_t emit, void *ctx);
static vfs_node_t *iso_finddir_impl(vfs_node_t *node, char *name);

/* ------------------------------------------------------------------------- */
/* Basic helpers                                                             */
/* ------------------------------------------------------------------------- */

static bool iso_leap_year(int year) {
  return (year % 4 == 0) && ((year % 100 != 0) || (year % 400 == 0));
}

static unsigned iso_month_days(int year, int month) {
  static const uint8_t days[12] = {31, 28, 31, 30, 31, 30,
                                   31, 31, 30, 31, 30, 31};
  if (month == 2 && iso_leap_year(year))
    return 29;
  return days[month - 1];
}

static int64_t iso_days_from_civil(int year, unsigned month, unsigned day) {
  year -= month <= 2;
  const int era = (year >= 0 ? year : year - 399) / 400;
  const unsigned yoe = (unsigned)(year - era * 400);
  const unsigned doy =
      (153u * (month + (month > 2 ? (unsigned)-3 : 9u)) + 2u) / 5u + day - 1u;
  const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
  return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

uint32_t iso_unix_time(int year, int month, int day, int hour, int minute,
                       int second, int tz_15min) {
  if (month < 1 || month > 12)
    return 0;
  unsigned mdays = iso_month_days(year, month);
  if (day < 1)
    day = 1;
  if ((unsigned)day > mdays)
    day = (int)mdays;
  if (hour < 0)
    hour = 0;
  if (hour > 23)
    hour = 23;
  if (minute < 0)
    minute = 0;
  if (minute > 59)
    minute = 59;
  if (second < 0)
    second = 0;
  if (second > 59)
    second = 59;

  int64_t days = iso_days_from_civil(year, (unsigned)month, (unsigned)day);
  int64_t ts = days * 86400 + hour * 3600 + minute * 60 + second -
               (int64_t)tz_15min * 15 * 60;
  if (ts <= 0)
    return 0;
  if (ts > (int64_t)UINT32_MAX)
    return UINT32_MAX;
  return (uint32_t)ts;
}

uint32_t iso_date_to_unix(const uint8_t *d) {
  return iso_unix_time(1900 + d[0], d[1], d[2], d[3], d[4], d[5],
                       (int8_t)d[6]);
}

static int iso_ascii_digits(const uint8_t *p, unsigned digits) {
  int value = 0;
  for (unsigned i = 0; i < digits; i++) {
    if (p[i] < '0' || p[i] > '9')
      return -1;
    value = value * 10 + (p[i] - '0');
  }
  return value;
}

uint32_t iso_long_date_to_unix(const uint8_t *d) {
  int year = iso_ascii_digits(d, 4);
  int month = iso_ascii_digits(d + 4, 2);
  int day = iso_ascii_digits(d + 6, 2);
  int hour = iso_ascii_digits(d + 8, 2);
  int minute = iso_ascii_digits(d + 10, 2);
  int second = iso_ascii_digits(d + 12, 2);
  if (year < 0 || month < 0 || day < 0 || hour < 0 || minute < 0 ||
      second < 0)
    return 0;
  return iso_unix_time(year, month, day, hour, minute, second, (int8_t)d[16]);
}

void iso_entry_cleanup(iso_entry_t *entry) {
  if (!entry)
    return;
  kfree(entry->symlink);
  entry->symlink = NULL;
  entry->symlink_len = 0;
  entry->symlink_cap = 0;
}

/* ------------------------------------------------------------------------- */
/* Block device I/O                                                          */
/* ------------------------------------------------------------------------- */

int iso_dev_read_bytes(iso_mount_t *mnt, uint64_t offset, uint32_t size,
                       uint8_t *dst, bool user_dst) {
  if (!mnt || !mnt->dev || !mnt->dev->read_sectors || !dst)
    return -5;
  if (size == 0)
    return 0;
  if (offset > mnt->total_bytes || (uint64_t)size > mnt->total_bytes - offset)
    return -5;

  uint32_t ss = mnt->sector_size ? mnt->sector_size : 512;
  uint8_t *bounce = NULL;
  uint32_t done = 0;
  int rc = 0;
  while (done < size) {
    uint64_t pos = offset + done;
    uint64_t lba = pos / ss;
    uint32_t in = (uint32_t)(pos % ss);
    uint32_t left = size - done;

    if (!user_dst && in == 0 && left >= ss) {
      uint32_t count = left / ss;
      if (count > 256)
        count = 256;
      if (mnt->dev->read_sectors(mnt->dev, lba, count, dst + done) != 0) {
        rc = -5;
        break;
      }
      done += count * ss;
      continue;
    }

    if (!bounce) {
      bounce = kmalloc(ss);
      if (!bounce) {
        rc = -12;
        break;
      }
    }
    if (mnt->dev->read_sectors(mnt->dev, lba, 1, bounce) != 0) {
      rc = -5;
      break;
    }
    uint32_t chunk = ss - in;
    if (chunk > left)
      chunk = left;
    if (user_dst) {
      if (copy_to_user(dst + done, bounce + in, chunk) != 0) {
        rc = -14;
        break;
      }
    } else {
      memcpy(dst + done, bounce + in, chunk);
    }
    done += chunk;
  }
  kfree(bounce);
  return rc;
}

int iso_read_logical_block(iso_mount_t *mnt, uint32_t lba, uint8_t *buf) {
  if (!mnt || !buf)
    return -22;
  uint64_t off = (uint64_t)lba * ISO9660_BLOCK_SIZE;
  if (off > mnt->total_bytes ||
      mnt->total_bytes - off < ISO9660_BLOCK_SIZE)
    return -5;
  return iso_dev_read_bytes(mnt, off, ISO9660_BLOCK_SIZE, buf, false);
}

int iso_read_dir_size(iso_mount_t *mnt, uint32_t lba, uint32_t *size_out) {
  if (!mnt || !size_out)
    return -22;
  if (lba >= mnt->volume_blocks)
    return -5;
  uint8_t *buf = kmalloc(ISO9660_BLOCK_SIZE);
  if (!buf)
    return -12;
  int rc = iso_read_logical_block(mnt, lba, buf);
  if (rc < 0) {
    kfree(buf);
    return rc;
  }
  if (buf[0] < 34 || buf[32] != 1 || buf[33] != 0 ||
      !(buf[25] & ISO_REC_FLAG_DIR)) {
    kfree(buf);
    return -5;
  }
  uint32_t size = iso_le32(buf + 10);
  if (size == 0 || iso_le32(buf + 2) != lba) {
    kfree(buf);
    return -5;
  }
  uint64_t blocks = ((uint64_t)size + ISO9660_BLOCK_SIZE - 1) /
                    ISO9660_BLOCK_SIZE;
  if (blocks > (uint64_t)mnt->volume_blocks - lba) {
    kfree(buf);
    return -5;
  }
  kfree(buf);
  *size_out = size;
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Name decoding                                                             */
/* ------------------------------------------------------------------------- */

static bool iso_utf8_append(char *out, size_t cap, size_t *pos, uint32_t cp) {
  uint8_t bytes[4];
  size_t n;
  if (cp <= 0x7F) {
    bytes[0] = (uint8_t)cp;
    n = 1;
  } else if (cp <= 0x7FF) {
    bytes[0] = (uint8_t)(0xC0 | (cp >> 6));
    bytes[1] = (uint8_t)(0x80 | (cp & 0x3F));
    n = 2;
  } else if (cp <= 0xFFFF) {
    if (cp >= 0xD800 && cp <= 0xDFFF)
      cp = 0xFFFD;
    bytes[0] = (uint8_t)(0xE0 | (cp >> 12));
    bytes[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
    bytes[2] = (uint8_t)(0x80 | (cp & 0x3F));
    n = 3;
  } else if (cp <= 0x10FFFF) {
    bytes[0] = (uint8_t)(0xF0 | (cp >> 18));
    bytes[1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
    bytes[2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
    bytes[3] = (uint8_t)(0x80 | (cp & 0x3F));
    n = 4;
  } else {
    return iso_utf8_append(out, cap, pos, 0xFFFD);
  }
  if (*pos + n >= cap)
    return false;
  memcpy(out + *pos, bytes, n);
  *pos += n;
  out[*pos] = '\0';
  return true;
}

static void iso_decode_plain(const uint8_t *id, uint32_t len, char *out,
                             size_t cap, bool map_off) {
  if (map_off) {
    size_t pos = 0;
    out[0] = '\0';
    for (uint32_t i = 0; i < len && pos + 1 < cap; i++) {
      if (id[i] == 0)
        break;
      out[pos++] = (char)id[i];
      out[pos] = '\0';
    }
    return;
  }
  uint32_t end = len;
  for (uint32_t i = 0; i < len; i++) {
    if (id[i] != ';')
      continue;
    bool digits = (i + 1 < len);
    for (uint32_t j = i + 1; j < len; j++) {
      if (id[j] < '0' || id[j] > '9') {
        digits = false;
        break;
      }
    }
    if (digits) {
      end = i;
      break;
    }
  }
  while (end > 0 && id[end - 1] == '.')
    end--;
  size_t pos = 0;
  out[0] = '\0';
  for (uint32_t i = 0; i < end && pos + 1 < cap; i++) {
    uint8_t c = id[i];
    if (c == 0)
      break;
    if (c >= 'A' && c <= 'Z')
      c = (uint8_t)(c + ('a' - 'A'));
    out[pos++] = (char)c;
    out[pos] = '\0';
  }
}

static void iso_decode_joliet(const uint8_t *id, uint32_t len, char *out,
                              size_t cap) {
  uint32_t units = len / 2;
  if (units > 127)
    units = 127;
  uint16_t buf[128];
  uint32_t count = 0;
  for (uint32_t i = 0; i < units; i++) {
    uint16_t u = iso_be16(id + i * 2);
    if (u == 0)
      break;
    buf[count++] = u;
  }
  uint32_t end = count;
  for (uint32_t i = 0; i < count; i++) {
    if (buf[i] != ';')
      continue;
    bool digits = (i + 1 < count);
    for (uint32_t j = i + 1; j < count; j++) {
      if (buf[j] < '0' || buf[j] > '9') {
        digits = false;
        break;
      }
    }
    if (digits) {
      end = i;
      break;
    }
  }
  size_t pos = 0;
  out[0] = '\0';
  for (uint32_t i = 0; i < end; i++) {
    uint32_t cp = buf[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < end &&
        buf[i + 1] >= 0xDC00 && buf[i + 1] <= 0xDFFF) {
      cp = 0x10000 + ((cp - 0xD800) << 10) + (buf[i + 1] - 0xDC00);
      i++;
    }
    if (!iso_utf8_append(out, cap, &pos, cp))
      break;
  }
}

/* ------------------------------------------------------------------------- */
/* Directory record parsing                                                  */
/* ------------------------------------------------------------------------- */

static int iso_parse_dir_record(iso_mount_t *mnt, const uint8_t *rec,
                                uint32_t rec_len, uint32_t fallback_ino,
                                bool want_symlink, iso_entry_t *e) {
  memset(e, 0, sizeof(*e));
  if (!mnt || !rec || rec_len < 34)
    return -22;
  uint8_t id_len = rec[32];
  if (id_len == 0 || (uint32_t)33 + id_len > rec_len)
    return -22;
  if (rec[26] != 0 || rec[27] != 0)
    return -22; /* interleaved files are not supported */

  const uint8_t *id = rec + 33;
  e->lba = iso_le32(rec + 2);
  e->size = iso_le32(rec + 10);
  e->flags = rec[25];
  e->is_dir = (e->flags & ISO_REC_FLAG_DIR) != 0;
  e->multi_extent = (e->flags & ISO_REC_FLAG_MULTI_EXTENT) != 0;
  e->nlink = 1;
  e->atime = e->mtime = e->ctime = iso_date_to_unix(rec + 18);

  if (mnt->rock_ridge) {
    uint32_t su_off =
        33u + id_len + (((id_len & 1u) == 0u) ? 1u : 0u);
    if (su_off < rec_len) {
      uint32_t skip = mnt->rr_skip;
      if (skip < rec_len - su_off) {
        int rc = iso_rr_parse_entry(mnt, rec + su_off + skip,
                                    rec_len - su_off - skip, want_symlink, e);
        if (rc < 0) {
          iso_entry_cleanup(e);
          return rc;
        }
      }
    }
  }

  bool dot = (id_len == 1 && id[0] == 0x00);
  bool dotdot = (id_len == 1 && id[0] == 0x01);
  if (dot) {
    strcpy(e->name, ".");
  } else if (dotdot) {
    strcpy(e->name, "..");
  } else if (!e->has_rr_name) {
    if (mnt->joliet_level)
      iso_decode_joliet(id, id_len, e->name, sizeof(e->name));
    else
      iso_decode_plain(id, id_len, e->name, sizeof(e->name),
                       mnt->opt_map_off);
  }
  if (e->name[0] == '\0') {
    iso_entry_cleanup(e);
    return -22;
  }

  bool force_dir = false;
  if (e->cl_present) {
    uint32_t dir_size = 0;
    int rc = iso_read_dir_size(mnt, e->cl_lba, &dir_size);
    if (rc < 0) {
      iso_entry_cleanup(e);
      return rc;
    }
    e->lba = e->cl_lba;
    e->size = dir_size;
    e->is_dir = true;
    e->is_symlink = false;
    e->has_sl = false;
    force_dir = true;
  }
  if (e->pl_present && dotdot)
    e->lba = e->pl_lba;

  uint32_t perms;
  if (e->has_rr_mode) {
    uint32_t fmt = e->rr_mode & ISO_S_IFMT;
    if (fmt == ISO_S_IFDIR) {
      e->is_dir = true;
      e->is_symlink = false;
    } else if (fmt == ISO_S_IFLNK) {
      e->is_symlink = true;
      e->is_dir = false;
    } else if (fmt == ISO_S_IFREG) {
      e->is_dir = false;
      e->is_symlink = false;
    }
    perms = e->rr_mode & 07777;
  } else {
    perms = e->is_symlink ? 0777 : (e->is_dir ? 0555 : 0444);
  }
  if (force_dir) {
    e->is_dir = true;
    e->is_symlink = false;
  }
  if (e->has_sl) {
    e->is_symlink = true;
    e->is_dir = false;
  }
  if (e->is_symlink)
    e->is_dir = false;
  if (e->is_symlink && !e->has_rr_mode)
    perms = 0777;
  if (e->is_dir && !e->has_rr_mode)
    perms = 0555;
  if (!e->is_dir && !e->is_symlink && !e->has_rr_mode)
    perms = 0444;
  if (e->is_dir) {
    if (mnt->opt_set_dmode)
      perms = mnt->opt_dmode;
    else if (mnt->opt_set_mode)
      perms = mnt->opt_mode;
  } else {
    if (mnt->opt_set_fmode)
      perms = mnt->opt_fmode;
    else if (mnt->opt_set_mode)
      perms = mnt->opt_mode;
  }
  if (mnt->opt_set_uid)
    e->uid = mnt->opt_uid;
  if (mnt->opt_set_gid)
    e->gid = mnt->opt_gid;
  e->mode = perms & 07777;

  if (e->is_dir) {
    if (e->size == 0) {
      iso_entry_cleanup(e);
      return -5;
    }
  }
  if (!e->is_symlink && e->size > 0) {
    if (e->lba >= mnt->volume_blocks) {
      iso_entry_cleanup(e);
      return -5;
    }
    uint64_t blocks =
        ((uint64_t)e->size + ISO9660_BLOCK_SIZE - 1) / ISO9660_BLOCK_SIZE;
    if (blocks > (uint64_t)mnt->volume_blocks - e->lba) {
      iso_entry_cleanup(e);
      return -5;
    }
  }

  if (e->is_dir && e->lba != 0)
    e->ino = e->lba;
  else if (!e->is_symlink && e->size > 0 && e->lba != 0)
    e->ino = e->lba;
  else
    e->ino = (fallback_ino ? fallback_ino : 1u) | 0x80000000u;
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Directory iteration                                                       */
/* ------------------------------------------------------------------------- */

typedef struct iso_dir_stream {
  iso_mount_t *mnt;
  iso_extent_t root_extent;
  const iso_extent_t *extents;
  uint32_t extent_count;
  uint32_t size;
  uint32_t pos;
  uint32_t loaded_block;
  bool loaded_valid;
  uint8_t *buf;
} iso_dir_stream_t;

static iso_node_t *iso_node_payload(vfs_node_t *node) {
  if (!node || node->destroy != iso_node_destroy)
    return NULL;
  return (iso_node_t *)node;
}

static int iso_dir_stream_init(iso_dir_stream_t *it, iso_mount_t *mnt,
                               vfs_node_t *node) {
  memset(it, 0, sizeof(*it));
  it->mnt = mnt;
  if (!node)
    return -22;
  it->size = node->length;
  iso_node_t *payload = iso_node_payload(node);
  if (!payload || node == mnt->root_point) {
    it->root_extent.lba = mnt->root_lba;
    it->root_extent.length = mnt->root_size;
    it->extents = &it->root_extent;
    it->extent_count = 1;
  } else {
    if (!payload->extents || payload->extent_count == 0)
      return -5;
    it->extents = payload->extents;
    it->extent_count = payload->extent_count;
  }
  it->buf = kmalloc(ISO9660_BLOCK_SIZE);
  if (!it->buf)
    return -12;
  it->loaded_block = UINT32_MAX;
  return 0;
}

static void iso_dir_stream_free(iso_dir_stream_t *it) {
  if (!it)
    return;
  kfree(it->buf);
  it->buf = NULL;
}

static int iso_dir_stream_read_block(iso_dir_stream_t *it, uint32_t block_idx) {
  if (it->loaded_valid && it->loaded_block == block_idx)
    return 0;
  uint32_t block_start = block_idx * ISO9660_BLOCK_SIZE;
  if (block_start >= it->size)
    return -5;
  uint32_t read_len = it->size - block_start;
  if (read_len > ISO9660_BLOCK_SIZE)
    read_len = ISO9660_BLOCK_SIZE;
  memset(it->buf, 0, ISO9660_BLOCK_SIZE);
  int rc = 0;
  uint32_t done = 0;
  uint32_t skip = block_start;
  for (uint32_t i = 0; i < it->extent_count && done < read_len; i++) {
    uint32_t len = it->extents[i].length;
    if (skip >= len) {
      skip -= len;
      continue;
    }
    uint32_t avail = len - skip;
    uint32_t take = read_len - done;
    if (take > avail)
      take = avail;
    rc = iso_dev_read_bytes(
        it->mnt,
        (uint64_t)it->extents[i].lba * ISO9660_BLOCK_SIZE + skip, take,
        it->buf + done, false);
    if (rc < 0)
      return rc;
    done += take;
    skip = 0;
  }
  if (done != read_len)
    return -5;
  it->loaded_block = block_idx;
  it->loaded_valid = true;
  return 0;
}

static int iso_dir_next_raw(iso_dir_stream_t *it, const uint8_t **rec_out,
                            uint32_t *len_out, uint32_t *pos_out,
                            uint32_t *fallback_ino_out) {
  for (;;) {
    if (it->pos >= it->size)
      return 1;
    uint32_t block_idx = it->pos / ISO9660_BLOCK_SIZE;
    uint32_t in_block = it->pos % ISO9660_BLOCK_SIZE;
    int rc = iso_dir_stream_read_block(it, block_idx);
    if (rc < 0)
      return rc;
    uint8_t len = it->buf[in_block];
    if (len == 0) {
      uint32_t next = (block_idx + 1u) * ISO9660_BLOCK_SIZE;
      if (next <= it->pos)
        return -5;
      it->pos = next;
      continue;
    }
    if (len < 34 || in_block + len > ISO9660_BLOCK_SIZE ||
        it->pos + len > it->size)
      return -5;
    uint32_t rec_pos = it->pos;
    it->pos += len;
    uint32_t dir_lba = it->extents[0].lba;
    uint32_t h = dir_lba * 2654435761u ^
                 (rec_pos * 2246822519u) ^ (dir_lba >> 3);
    if (h == 0)
      h = 1;
    *rec_out = it->buf + in_block;
    *len_out = len;
    *pos_out = rec_pos;
    *fallback_ino_out = h;
    return 0;
  }
}

static int iso_consume_multi_tail(iso_dir_stream_t *it) {
  for (;;) {
    const uint8_t *rec;
    uint32_t len, pos, fino;
    int rc = iso_dir_next_raw(it, &rec, &len, &pos, &fino);
    if (rc != 0)
      return rc < 0 ? rc : 0;
    if (!(rec[25] & ISO_REC_FLAG_MULTI_EXTENT))
      return 0;
  }
}

static int iso_dir_next_logical(iso_dir_stream_t *it, iso_entry_t *out,
                                uint32_t *next_pos, bool want_symlink) {
  for (;;) {
    const uint8_t *rec;
    uint32_t len, pos, fino;
    int rc = iso_dir_next_raw(it, &rec, &len, &pos, &fino);
    if (rc != 0)
      return rc > 0 ? 0 : rc;
    bool multi = (rec[25] & ISO_REC_FLAG_MULTI_EXTENT) != 0;
    rc = iso_parse_dir_record(it->mnt, rec, len, fino, want_symlink, out);
    if (rc < 0) {
      iso_entry_cleanup(out);
      if (multi) {
        int sr = iso_consume_multi_tail(it);
        if (sr < 0)
          return sr;
      }
      if (rc == -12)
        return rc;
      continue;
    }
    if (multi) {
      int sr = iso_consume_multi_tail(it);
      if (sr < 0) {
        iso_entry_cleanup(out);
        return sr;
      }
    }
    if (out->hidden) {
      iso_entry_cleanup(out);
      continue;
    }
    *next_pos = it->pos;
    return 1;
  }
}

/* ------------------------------------------------------------------------- */
/* Node operations                                                           */
/* ------------------------------------------------------------------------- */

static void iso_mount_free(iso_mount_t *mnt) {
  if (!mnt)
    return;
  block_put(mnt->dev);
  kfree(mnt);
}

static void iso_mount_put(iso_mount_t *mnt) {
  if (!mnt)
    return;
  if (__atomic_sub_fetch(&mnt->refs, 1, __ATOMIC_ACQ_REL) == 0)
    iso_mount_free(mnt);
}

static void iso_node_destroy(vfs_node_t *node) {
  if (!node)
    return;
  iso_mount_t *mnt = (iso_mount_t *)node->device;
  iso_node_t *in = iso_node_payload(node);
  if (!mnt)
    return;
  if ((node->flags & FS_PERSISTENT) && !(node->flags & FS_DELETED))
    return;
  if (in) {
    kfree(in->extents);
    kfree(in->symlink);
    in->extents = NULL;
    in->extent_count = 0;
    in->symlink = NULL;
  }
  node->device = NULL;
  iso_mount_put(mnt);
}

static uint32_t iso_read_impl(vfs_node_t *node, uint32_t offset,
                              uint32_t size, uint8_t *buffer) {
  iso_mount_t *mnt = node ? (iso_mount_t *)node->device : NULL;
  iso_node_t *in = iso_node_payload(node);
  if (!mnt || !in || !in->extents || in->extent_count == 0)
    return (uint32_t)-5;
  if (offset >= node->length || size == 0)
    return 0;
  if (size > node->length - offset)
    size = node->length - offset;
  if (!buffer)
    return (uint32_t)-14;

  bool user_dst = is_user_ptr((uint64_t)buffer);
  uint32_t done = 0;
  uint32_t skip = offset;
  for (uint32_t i = 0; i < in->extent_count && done < size; i++) {
    uint32_t len = in->extents[i].length;
    if (skip >= len) {
      skip -= len;
      continue;
    }
    uint32_t avail = len - skip;
    uint32_t take = size - done;
    if (take > avail)
      take = avail;
    int rc = iso_dev_read_bytes(
        mnt,
        (uint64_t)in->extents[i].lba * ISO9660_BLOCK_SIZE + skip, take,
        buffer + done, user_dst);
    if (rc < 0)
      return done ? done : (uint32_t)rc;
    done += take;
    skip = 0;
  }
  return done;
}

static int iso_readlink_impl(vfs_node_t *node, char *buf, uint32_t size) {
  if (!node || !buf || size == 0)
    return -1;
  iso_node_t *in = iso_node_payload(node);
  if (!in || !in->symlink)
    return -1;
  uint32_t len = in->symlink_len;
  if (len > size)
    len = size;
  memcpy(buf, in->symlink, len);
  return (int)len;
}

static vfs_node_t *iso_make_node(iso_mount_t *mnt, const iso_entry_t *e,
                                 iso_extent_t *extents, uint32_t extent_count) {
  iso_node_t *in = kcalloc(1, sizeof(*in));
  if (!in)
    return NULL;
  vfs_node_t *node = &in->vfs;
  vfs_node_init(node);
  in->mnt = mnt;
  in->extents = extents;
  in->extent_count = extent_count;

  size_t nlen = strlen(e->name);
  if (nlen > ISO9660_NAME_MAX)
    nlen = ISO9660_NAME_MAX;
  memcpy(node->name, e->name, nlen);
  node->name[nlen] = '\0';
  node->device = mnt;
  node->inode = e->ino ? e->ino : 1;
  node->uid = e->uid;
  node->gid = e->gid;
  node->atime = e->atime;
  node->mtime = e->mtime;
  node->ctime = e->ctime;
  node->mask = e->mode ? e->mode : (e->is_dir ? 0555 : 0444);
  node->statfs = iso9660_statfs_impl;
  node->destroy = iso_node_destroy;
  node->flags = FS_READONLY | FS_AUTODESTROY;

  if (e->is_symlink) {
    node->flags |= FS_SYMLINK;
    in->symlink = e->symlink;
    in->symlink_len = e->symlink_len;
    node->length = e->symlink_len;
    node->readlink = iso_readlink_impl;
  } else if (e->is_dir) {
    node->flags |= FS_DIRECTORY;
    node->length = e->size;
    node->impl = (extents && extent_count) ? extents[0].lba : e->lba;
    node->readdir = iso_readdir_impl;
    node->readdir_batch = iso_readdir_batch_impl;
    node->finddir = iso_finddir_impl;
  } else {
    node->flags |= FS_FILE | FS_PAGE_CACHE;
    node->length = e->size;
    node->impl = (extents && extent_count) ? extents[0].lba : e->lba;
    node->read = iso_read_impl;
  }
  __atomic_add_fetch(&mnt->refs, 1, __ATOMIC_ACQ_REL);
  return node;
}

static int iso_extents_append(iso_extent_t **list, uint32_t *count,
                              uint32_t *cap, uint32_t lba, uint32_t length) {
  if (*count >= ISO9660_MAX_EXTENTS)
    return -27; /* EFBIG */
  if (*count == *cap) {
    uint32_t new_cap = *cap ? *cap * 2u : 4u;
    if (new_cap > ISO9660_MAX_EXTENTS)
      new_cap = ISO9660_MAX_EXTENTS;
    iso_extent_t *grown = kmalloc(new_cap * sizeof(iso_extent_t));
    if (!grown)
      return -12;
    if (*list) {
      memcpy(grown, *list, *count * sizeof(iso_extent_t));
      kfree(*list);
    }
    *list = grown;
    *cap = new_cap;
  }
  (*list)[*count].lba = lba;
  (*list)[*count].length = length;
  (*count)++;
  return 0;
}

static vfs_node_t *iso_finddir_impl(vfs_node_t *node, char *name) {
  iso_mount_t *mnt = node ? (iso_mount_t *)node->device : NULL;
  if (!mnt || !name || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY)
    return NULL;

  iso_dir_stream_t it;
  int rc = iso_dir_stream_init(&it, mnt, node);
  if (rc < 0)
    return NULL;

  bool plain =
      !mnt->rock_ridge && !mnt->joliet_level && !mnt->opt_map_off;
  iso_extent_t *extents = NULL;
  uint32_t extent_count = 0, extent_cap = 0;
  iso_entry_t found_entry;
  memset(&found_entry, 0, sizeof(found_entry));
  bool found = false;

  for (;;) {
    const uint8_t *rec;
    uint32_t len, pos, fino;
    rc = iso_dir_next_raw(&it, &rec, &len, &pos, &fino);
    if (rc != 0)
      break;
    bool multi = (rec[25] & ISO_REC_FLAG_MULTI_EXTENT) != 0;
    iso_entry_t e;
    rc = iso_parse_dir_record(mnt, rec, len, fino, true, &e);
    if (rc < 0) {
      iso_entry_cleanup(&e);
      if (multi) {
        int sr = iso_consume_multi_tail(&it);
        if (sr < 0) {
          rc = sr;
          break;
        }
      }
      if (rc == -12)
        break;
      continue;
    }
    bool match = false;
    if (!e.hidden) {
      if (plain)
        match = strcasecmp(e.name, name) == 0;
      else
        match = strcmp(e.name, name) == 0;
    }
    if (!match) {
      iso_entry_cleanup(&e);
      if (multi) {
        int sr = iso_consume_multi_tail(&it);
        if (sr < 0) {
          rc = sr;
          break;
        }
      }
      continue;
    }

    found = true;
    found_entry = e;
    memset(&e, 0, sizeof(e));

    rc = iso_extents_append(&extents, &extent_count, &extent_cap,
                            found_entry.lba, found_entry.size);
    if (rc < 0)
      break;
    uint64_t total = found_entry.size;

    if (multi) {
      bool more = true;
      while (more) {
        const uint8_t *crec;
        uint32_t clen, cpos, cfino;
        rc = iso_dir_next_raw(&it, &crec, &clen, &cpos, &cfino);
        if (rc != 0) {
          if (rc > 0)
            rc = -5;
          break;
        }
        more = (crec[25] & ISO_REC_FLAG_MULTI_EXTENT) != 0;
        iso_entry_t ce;
        rc = iso_parse_dir_record(mnt, crec, clen, cfino, false, &ce);
        if (rc < 0) {
          iso_entry_cleanup(&ce);
          break;
        }
        total += ce.size;
        if (total > UINT32_MAX) {
          iso_entry_cleanup(&ce);
          rc = -27;
          break;
        }
        rc = iso_extents_append(&extents, &extent_count, &extent_cap, ce.lba,
                                ce.size);
        iso_entry_cleanup(&ce);
        if (rc < 0)
          break;
      }
      found_entry.size = (uint32_t)total;
      if (rc < 0)
        break;
    }
    break;
  }

  iso_dir_stream_free(&it);
  if (!found || rc < 0) {
    if (found)
      iso_entry_cleanup(&found_entry);
    kfree(extents);
    return NULL;
  }
  if (found_entry.is_symlink && !found_entry.symlink) {
    iso_entry_cleanup(&found_entry);
    kfree(extents);
    return NULL;
  }

  vfs_node_t *result =
      iso_make_node(mnt, &found_entry, extents, extent_count);
  if (!result) {
    iso_entry_cleanup(&found_entry);
    kfree(extents);
    return NULL;
  }
  found_entry.symlink = NULL;
  found_entry.symlink_len = 0;
  found_entry.symlink_cap = 0;
  iso_entry_cleanup(&found_entry);
  return result;
}

static struct dirent *iso_readdir_impl(vfs_node_t *node, uint64_t cookie) {
  iso_mount_t *mnt = node ? (iso_mount_t *)node->device : NULL;
  if (!mnt || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY ||
      cookie > UINT32_MAX)
    return NULL;
  iso_dir_stream_t it;
  if (iso_dir_stream_init(&it, mnt, node) < 0)
    return NULL;
  if (cookie > it.size) {
    iso_dir_stream_free(&it);
    return NULL;
  }
  it.pos = (uint32_t)cookie;

  iso_entry_t e;
  uint32_t next_pos = 0;
  int rc = iso_dir_next_logical(&it, &e, &next_pos, false);
  iso_dir_stream_free(&it);
  if (rc <= 0)
    return NULL;

  struct dirent *d = vfs_readdir_buffer();
  memset(d, 0, sizeof(*d));
  size_t nlen = strlen(e.name);
  if (nlen > sizeof(d->name) - 1)
    nlen = sizeof(d->name) - 1;
  memcpy(d->name, e.name, nlen);
  d->name[nlen] = '\0';
  d->ino = e.ino;
  d->d_type = e.is_symlink ? DT_LNK : (e.is_dir ? DT_DIR : DT_REG);
  d->d_off = next_pos;
  iso_entry_cleanup(&e);
  return d;
}

static int iso_readdir_batch_impl(vfs_node_t *node, uint64_t cookie,
                                  readdir_emit_t emit, void *ctx) {
  iso_mount_t *mnt = node ? (iso_mount_t *)node->device : NULL;
  if (!mnt || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY ||
      cookie > UINT32_MAX)
    return 0;
  iso_dir_stream_t it;
  int rc = iso_dir_stream_init(&it, mnt, node);
  if (rc < 0)
    return rc;
  if (cookie > it.size) {
    iso_dir_stream_free(&it);
    return 0;
  }
  it.pos = (uint32_t)cookie;

  struct dirent d;
  for (;;) {
    memset(&d, 0, sizeof(d));
    iso_entry_t e;
    uint32_t next_pos = 0;
    rc = iso_dir_next_logical(&it, &e, &next_pos, false);
    if (rc < 0)
      break;
    if (rc == 0) {
      rc = 0;
      break;
    }
    size_t nlen = strlen(e.name);
    if (nlen > sizeof(d.name) - 1)
      nlen = sizeof(d.name) - 1;
    memcpy(d.name, e.name, nlen);
    d.name[nlen] = '\0';
    d.ino = e.ino;
    d.d_type = e.is_symlink ? DT_LNK : (e.is_dir ? DT_DIR : DT_REG);
    d.d_off = next_pos;
    iso_entry_cleanup(&e);
    if (emit(ctx, &d))
      break;
  }
  iso_dir_stream_free(&it);
  return rc < 0 ? rc : 0;
}

int iso9660_statfs_impl(vfs_node_t *node, struct statfs_buf *buf) {
  iso_mount_t *mnt = node ? (iso_mount_t *)node->device : NULL;
  if (!mnt || !buf)
    return -1;
  memset(buf, 0, sizeof(*buf));
  buf->f_type = 0x9660; /* ISOFS_SUPER_MAGIC */
  buf->f_bsize = ISO9660_BLOCK_SIZE;
  buf->f_frsize = ISO9660_BLOCK_SIZE;
  buf->f_blocks = mnt->volume_blocks;
  buf->f_bfree = 0;
  buf->f_bavail = 0;
  buf->f_files = 0;
  buf->f_ffree = 0;
  buf->f_namelen = 255;
  buf->f_flags = 1; /* read-only */
  return 0;
}

int iso9660_live_nodes(vfs_node_t *root) {
  iso_mount_t *mnt = root ? (iso_mount_t *)root->device : NULL;
  if (!mnt)
    return 0;
  return (int)__atomic_load_n(&mnt->refs, __ATOMIC_ACQUIRE) - 1;
}

void iso9660_unmount(vfs_node_t *root) {
  iso_mount_t *mnt = root ? (iso_mount_t *)root->device : NULL;
  if (mnt)
    iso_mount_put(mnt);
}

/* ------------------------------------------------------------------------- */
/* Mount                                                                     */
/* ------------------------------------------------------------------------- */

static void iso_clear_ops(vfs_node_t *node) {
  node->read = NULL;
  node->write = NULL;
  node->io64 = NULL;
  node->append = NULL;
  node->open = NULL;
  node->close = NULL;
  node->destroy = NULL;
  node->open_instance = NULL;
  node->readdir = NULL;
  node->readdir_batch = NULL;
  node->finddir = NULL;
  node->create = NULL;
  node->mkdir = NULL;
  node->mknod = NULL;
  node->unlink = NULL;
  node->rmdir = NULL;
  node->readlink = NULL;
  node->get_link = NULL;
  node->symlink = NULL;
  node->link = NULL;
  node->rename = NULL;
  node->chmod = NULL;
  node->chown = NULL;
  node->truncate = NULL;
  node->mmap = NULL;
  node->mmap_shared_only = false;
  node->mmap_private_pmm_refs = false;
  node->mmap_shared_pmm_refs = false;
  node->mmap_phys_pte_flags = 0;
  node->mmap_phys_fault = NULL;
  node->poll = NULL;
  node->statfs = NULL;
  node->get_nlink = NULL;
  node->ioctl = NULL;
  node->fallocate = NULL;
  node->wait_queue = NULL;
}

static bool iso_parse_volume_descriptor(iso_mount_t *mnt, const uint8_t *buf,
                                        uint32_t *blocks_out,
                                        uint32_t *root_lba_out,
                                        uint32_t *root_size_out) {
  uint16_t bs_le = iso_le16(buf + 128);
  uint16_t bs_be = iso_be16(buf + 130);
  if (bs_le != ISO9660_BLOCK_SIZE || bs_be != ISO9660_BLOCK_SIZE)
    return false;
  uint32_t blocks_le = iso_le32(buf + 80);
  uint32_t blocks_be = iso_be32(buf + 84);
  if (blocks_le == 0 || blocks_le != blocks_be)
    return false;
  if ((uint64_t)blocks_le * ISO9660_BLOCK_SIZE > mnt->total_bytes)
    return false;

  const uint8_t *root = buf + 156;
  if (root[0] < 34 || root[32] != 1 || root[33] != 0 ||
      !(root[25] & ISO_REC_FLAG_DIR))
    return false;
  uint32_t root_lba = iso_le32(root + 2);
  uint32_t root_size = iso_le32(root + 10);
  if (root_lba == 0 || root_lba >= blocks_le || root_size == 0)
    return false;
  uint64_t root_blocks =
      ((uint64_t)root_size + ISO9660_BLOCK_SIZE - 1) / ISO9660_BLOCK_SIZE;
  if (root_blocks > (uint64_t)blocks_le - root_lba)
    return false;

  *blocks_out = blocks_le;
  *root_lba_out = root_lba;
  *root_size_out = root_size;
  return true;
}

static bool iso_parse_uint_option(const char *s, size_t len, unsigned base,
                                  uint32_t max, uint32_t *out) {
  if (len == 0)
    return false;
  uint32_t value = 0;
  for (size_t i = 0; i < len; i++) {
    unsigned digit;
    char c = s[i];
    if (c >= '0' && c <= '9')
      digit = (unsigned)(c - '0');
    else if (c >= 'a' && c <= 'f')
      digit = (unsigned)(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F')
      digit = (unsigned)(c - 'A' + 10);
    else
      return false;
    if (digit >= base || value > (max - digit) / base)
      return false;
    value = value * base + digit;
  }
  *out = value;
  return true;
}

static int iso_parse_mount_options(iso_mount_t *mnt, const char *options) {
  if (!options)
    return 0;
  const char *p = options;
  while (*p) {
    const char *end = p;
    while (*end && *end != ',')
      end++;
    size_t len = (size_t)(end - p);
    if (len == 8 && strncmp(p, "nojoliet", 8) == 0) {
      mnt->opt_nojoliet = true;
    } else if (len == 6 && strncmp(p, "norock", 6) == 0) {
      mnt->opt_norock = true;
    } else if (len >= 4 && strncmp(p, "map=", 4) == 0) {
      if (len == 7 && strncmp(p + 4, "off", 3) == 0)
        mnt->opt_map_off = true;
      else if (len == 10 && strncmp(p + 4, "normal", 6) == 0)
        mnt->opt_map_off = false;
      else
        return -22;
    } else if (len > 4 && strncmp(p, "uid=", 4) == 0) {
      uint32_t v = 0;
      if (!iso_parse_uint_option(p + 4, len - 4, 10, UINT32_MAX - 1, &v))
        return -22;
      mnt->opt_set_uid = true;
      mnt->opt_uid = v;
    } else if (len > 4 && strncmp(p, "gid=", 4) == 0) {
      uint32_t v = 0;
      if (!iso_parse_uint_option(p + 4, len - 4, 10, UINT32_MAX - 1, &v))
        return -22;
      mnt->opt_set_gid = true;
      mnt->opt_gid = v;
    } else if (len > 5 && strncmp(p, "mode=", 5) == 0) {
      uint32_t v = 0;
      if (!iso_parse_uint_option(p + 5, len - 5, 8, 07777, &v))
        return -22;
      mnt->opt_set_mode = true;
      mnt->opt_mode = v;
    } else if (len > 6 && strncmp(p, "dmode=", 6) == 0) {
      uint32_t v = 0;
      if (!iso_parse_uint_option(p + 6, len - 6, 8, 07777, &v))
        return -22;
      mnt->opt_set_dmode = true;
      mnt->opt_dmode = v;
    } else if (len > 6 && strncmp(p, "fmode=", 6) == 0) {
      uint32_t v = 0;
      if (!iso_parse_uint_option(p + 6, len - 6, 8, 07777, &v))
        return -22;
      mnt->opt_set_fmode = true;
      mnt->opt_fmode = v;
    }
    p = *end ? end + 1 : end;
  }
  return 0;
}

int iso9660_mount_ex(struct block_device *dev, vfs_node_t *mountpoint,
                     const char *options) {
  if (!dev || !dev->read_sectors || !mountpoint)
    return -1;
  uint32_t dev_ss = dev->sector_size ? dev->sector_size : 512;
  if (dev->total_sectors > UINT64_MAX / dev_ss)
    return -1;
  uint64_t total_bytes = dev->total_sectors * (uint64_t)dev_ss;
  if (total_bytes < (uint64_t)(16 + 1) * ISO9660_BLOCK_SIZE)
    return -1;

  iso_mount_t *mnt = kcalloc(1, sizeof(*mnt));
  if (!mnt)
    return -1;
  mnt->dev = dev; /* temporary probe pointer, no reference taken yet */
  mnt->sector_size = dev_ss;
  mnt->total_bytes = total_bytes;
  int opt_rc = iso_parse_mount_options(mnt, options);
  if (opt_rc < 0) {
    kfree(mnt);
    return opt_rc;
  }

  uint8_t *buf = kmalloc(ISO9660_BLOCK_SIZE);
  if (!buf) {
    kfree(mnt);
    return -1;
  }

  bool have_pvd = false, have_joliet = false;
  uint32_t pvd_blocks = 0, pvd_root_lba = 0, pvd_root_size = 0;
  uint32_t joliet_blocks = 0, joliet_root_lba = 0, joliet_root_size = 0;
  uint8_t joliet_level = 0;
  uint32_t max_lba = (uint32_t)(total_bytes / ISO9660_BLOCK_SIZE);

  for (uint32_t lba = 16; lba < 16u + 64u && lba < max_lba; lba++) {
    if (iso_read_logical_block(mnt, lba, buf) < 0)
      break;
    if (memcmp(buf + 1, "CD001", 5) != 0 || buf[6] != 1)
      break;
    uint8_t type = buf[0];
    if (type == 0x01 && !have_pvd) {
      uint32_t blocks, root_lba, root_size;
      if (iso_parse_volume_descriptor(mnt, buf, &blocks, &root_lba,
                                      &root_size)) {
        have_pvd = true;
        pvd_blocks = blocks;
        pvd_root_lba = root_lba;
        pvd_root_size = root_size;
      }
    } else if (type == 0x02 && !have_joliet) {
      uint8_t level = 0;
      if (buf[88] == 0x25 && buf[89] == 0x2F) {
        if (buf[90] == '@')
          level = 1;
        else if (buf[90] == 'C')
          level = 2;
        else if (buf[90] == 'E')
          level = 3;
      }
      if (level) {
        uint32_t blocks, root_lba, root_size;
        if (iso_parse_volume_descriptor(mnt, buf, &blocks, &root_lba,
                                        &root_size)) {
          have_joliet = true;
          joliet_blocks = blocks;
          joliet_root_lba = root_lba;
          joliet_root_size = root_size;
          joliet_level = level;
        }
      }
    } else if (type == 0xFF) {
      break;
    }
  }

  if (!have_pvd) {
    kfree(buf);
    kfree(mnt);
    return -1;
  }

  /* Rock Ridge lives in the SUSP SP entry of the root directory's "." record
   * in the primary tree.  Prefer it over Joliet when both are present. */
  bool rock_ridge = false;
  uint8_t rr_skip = 0;
  if (!mnt->opt_norock && pvd_root_lba < pvd_blocks &&
      iso_read_logical_block(mnt, pvd_root_lba, buf) == 0) {
    uint8_t rlen = buf[0];
    if (rlen >= 34 && buf[32] == 1 && buf[33] == 0) {
      uint32_t su_off = 33u + 1u;
      if (su_off < rlen &&
          iso_rr_find_sp(buf + su_off, rlen - su_off, &rr_skip))
        rock_ridge = true;
    }
  }

  uint32_t root_lba, root_size;
  if (rock_ridge) {
    mnt->rock_ridge = true;
    mnt->rr_skip = rr_skip;
    root_lba = pvd_root_lba;
    root_size = pvd_root_size;
  } else if (!mnt->opt_nojoliet && have_joliet &&
             joliet_root_lba < pvd_blocks && joliet_root_size > 0 &&
             ((uint64_t)joliet_root_size + ISO9660_BLOCK_SIZE - 1) /
                     ISO9660_BLOCK_SIZE <=
                 (uint64_t)pvd_blocks - joliet_root_lba) {
    mnt->joliet_level = joliet_level;
    root_lba = joliet_root_lba;
    root_size = joliet_root_size;
    (void)joliet_blocks;
  } else {
    root_lba = pvd_root_lba;
    root_size = pvd_root_size;
  }
  mnt->volume_blocks = pvd_blocks;
  mnt->root_lba = root_lba;
  mnt->root_size = root_size;

  if (iso_read_logical_block(mnt, root_lba, buf) < 0) {
    kfree(buf);
    kfree(mnt);
    return -1;
  }
  if (buf[0] < 34) {
    kfree(buf);
    kfree(mnt);
    return -1;
  }
  iso_entry_t root_entry;
  bool root_parsed = false;
  if (iso_parse_dir_record(mnt, buf, buf[0], 1, false, &root_entry) == 0)
    root_parsed = true;
  uint32_t root_mode = root_parsed ? root_entry.mode : 0555;
  uint32_t root_uid = root_parsed ? root_entry.uid : 0;
  uint32_t root_gid = root_parsed ? root_entry.gid : 0;
  uint32_t root_atime = root_parsed ? root_entry.atime : 0;
  uint32_t root_mtime = root_parsed ? root_entry.mtime : 0;
  uint32_t root_ctime = root_parsed ? root_entry.ctime : 0;
  if (root_parsed) {
    iso_entry_cleanup(&root_entry);
  } else {
    if (mnt->opt_set_mode)
      root_mode = mnt->opt_mode;
    if (mnt->opt_set_dmode)
      root_mode = mnt->opt_dmode;
    if (mnt->opt_set_uid)
      root_uid = mnt->opt_uid;
    if (mnt->opt_set_gid)
      root_gid = mnt->opt_gid;
  }
  if (root_mode == 0)
    root_mode = 0555;
  kfree(buf);

  mnt->dev = block_ref(dev);
  mnt->refs = 1;
  mnt->root_point = mountpoint;

  iso_clear_ops(mountpoint);
  mountpoint->flags = FS_DIRECTORY | FS_READONLY;
  mountpoint->device = mnt;
  mountpoint->inode = root_lba ? root_lba : 1;
  mountpoint->impl = root_lba;
  mountpoint->length = root_size;
  mountpoint->mask = root_mode & 07777;
  mountpoint->uid = root_uid;
  mountpoint->gid = root_gid;
  mountpoint->atime = root_atime;
  mountpoint->mtime = root_mtime;
  mountpoint->ctime = root_ctime;
  mountpoint->readdir = iso_readdir_impl;
  mountpoint->readdir_batch = iso_readdir_batch_impl;
  mountpoint->finddir = iso_finddir_impl;
  mountpoint->statfs = iso9660_statfs_impl;

  kprintf("[OK] ISO9660 filesystem mounted (%s, read-only).\n",
          mnt->rock_ridge ? "Rock Ridge"
                          : (mnt->joliet_level ? "Joliet" : "ISO 9660"));
  return 0;
}

int iso9660_mount(struct block_device *dev, vfs_node_t *mountpoint) {
  return iso9660_mount_ex(dev, mountpoint, NULL);
}
