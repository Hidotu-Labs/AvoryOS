#include "iso9660_parts.h"

/* ------------------------------------------------------------------------- */
/* Mount                                                                     */
/* ------------------------------------------------------------------------- */

static void iso_clear_ops(vfs_node_t *node) {
  node->read = NULL;
  node->write = NULL;
  node->io64 = NULL;
  node->open = NULL;
  node->close = NULL;
  node->destroy = NULL;
  node->open_instance = NULL;
  node->readdir = NULL;
  node->readdir_batch = NULL;
  node->finddir = NULL;
  node->mmap = NULL;
  node->mmap_shared_only = false;
  node->mmap_private_pmm_refs = false;
  node->mmap_shared_pmm_refs = false;
  node->mmap_phys_pte_flags = 0;
  node->poll = NULL;
  node->ioctl = NULL;
  node->ops = NULL;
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
  static const struct vfs_node_ops iso_mount_ops = {
      .statfs = iso9660_statfs_impl,
  };
  mountpoint->ops = &iso_mount_ops;

  kprintf("[OK] ISO9660 filesystem mounted (%s, read-only).\n",
          mnt->rock_ridge ? "Rock Ridge"
                          : (mnt->joliet_level ? "Joliet" : "ISO 9660"));
  return 0;
}

int iso9660_mount(struct block_device *dev, vfs_node_t *mountpoint) {
  return iso9660_mount_ex(dev, mountpoint, NULL);
}
