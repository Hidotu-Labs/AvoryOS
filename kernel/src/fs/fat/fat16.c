#include <ascension/fs/fat_internal.h>

/* FAT16: 16-bit entries, fixed root directory. */
static bool fat16_match_geometry(const fat_bpb_t *bpb,
                                 uint32_t total_clusters) {
  bool fixed_root = !(bpb->fat_size_16 == 0 && bpb->root_entry_count == 0);
  return fixed_root && total_clusters >= 4085u && total_clusters < 65525u;
}

static uint32_t fat16_fat_offset(uint32_t cluster) { return cluster * 2u; }

static uint32_t fat16_decode_entry(uint32_t cluster, const uint8_t *buf,
                                   uint32_t offset) {
  (void)cluster;
  return fat_le16(buf + offset);
}

static void fat16_encode_entry(uint32_t cluster, uint8_t *buf, uint32_t offset,
                               uint32_t value) {
  (void)cluster;
  fat_store16(buf + offset, (uint16_t)value);
}

const fat_variant_ops_t fat16_variant = {
    .type = 16,
    .name = "FAT16",
    .fixed_root = true,
    .has_fsinfo = false,
    .entry_mask = 0xFFFFu,
    .entry_width = 2,
    .eof_marker = FAT16_EOF_MARKER,
    .eof_min = FAT16_EOF_CLUSTER_MIN,
    .bad_marker = FAT16_BAD_CLUSTER,
    .match_geometry = fat16_match_geometry,
    .fat_offset = fat16_fat_offset,
    .decode_entry = fat16_decode_entry,
    .encode_entry = fat16_encode_entry,
    .invalidate_fsinfo = NULL,
};
