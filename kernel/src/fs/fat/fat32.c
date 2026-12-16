#include <ascension/fs/fat_internal.h>

/* FAT32: 28-bit entries, root directory is a cluster chain, FSINFO sector. */
static bool fat32_match_geometry(const fat_bpb_t *bpb,
                                 uint32_t total_clusters) {
  bool fat32_bpb = (bpb->fat_size_16 == 0 && bpb->root_entry_count == 0);
  return fat32_bpb || total_clusters >= 65525u;
}

static uint32_t fat32_fat_offset(uint32_t cluster) { return cluster * 4u; }

static uint32_t fat32_decode_entry(uint32_t cluster, const uint8_t *buf,
                                   uint32_t offset) {
  (void)cluster;
  return fat_le32(buf + offset) & 0x0FFFFFFFu;
}

static void fat32_encode_entry(uint32_t cluster, uint8_t *buf, uint32_t offset,
                               uint32_t value) {
  (void)cluster;
  uint32_t old = fat_le32(buf + offset);
  fat_store32(buf + offset,
              (old & 0xF0000000u) | (value & 0x0FFFFFFFu));
}

static void fat32_invalidate_fsinfo(fat_mount_t *mnt) {
  if (!mnt || mnt->fsinfo_invalidated || !mnt->variant->has_fsinfo)
    return;
  uint32_t fsi_sec = mnt->boot.ebpb.fs_info_sector;
  if (fsi_sec == 0 || fsi_sec >= mnt->boot.bpb.reserved_sectors ||
      mnt->bytes_per_sector < sizeof(fat_fsinfo_t)) {
    mnt->fsinfo_invalidated = true;
    return;
  }

  uint8_t *sec = kmalloc(mnt->bytes_per_sector);
  if (!sec)
    return;
  if (fat_rw_bpb_sectors(mnt, fsi_sec, 1, sec, false) == 0) {
    fat_fsinfo_t *fsi = (fat_fsinfo_t *)sec;
    if (fsi->lead_signature == 0x41615252u &&
        fsi->struct_signature == 0x61417272u &&
        fsi->trail_signature == 0xAA550000u) {
      fsi->free_clusters = 0xFFFFFFFFu;
      fsi->next_free = 0xFFFFFFFFu;
      fat_rw_bpb_sectors(mnt, fsi_sec, 1, sec, true);
    }
  }
  kfree(sec);
  mnt->fsinfo_invalidated = true;
}

const fat_variant_ops_t fat32_variant = {
    .type = 32,
    .name = "FAT32",
    .fixed_root = false,
    .has_fsinfo = true,
    .entry_mask = 0x0FFFFFFFu,
    .entry_width = 4,
    .eof_marker = FAT32_EOF_MARKER,
    .eof_min = FAT32_EOF_CLUSTER_MIN,
    .bad_marker = FAT32_BAD_CLUSTER,
    .match_geometry = fat32_match_geometry,
    .fat_offset = fat32_fat_offset,
    .decode_entry = fat32_decode_entry,
    .encode_entry = fat32_encode_entry,
    .invalidate_fsinfo = fat32_invalidate_fsinfo,
};
