#include "iso9660_parts.h"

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

int iso_parse_dir_record(iso_mount_t *mnt, const uint8_t *rec,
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
