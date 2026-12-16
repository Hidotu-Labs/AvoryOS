#include <ascension/fs/fat_internal.h>

/* FAT12: 12-bit entries packed two per three bytes, fixed root directory. */
static bool fat12_match_geometry(const fat_bpb_t *bpb,
                                 uint32_t total_clusters) {
  bool fixed_root = !(bpb->fat_size_16 == 0 && bpb->root_entry_count == 0);
  return fixed_root && total_clusters < 4085u;
}

static uint32_t fat12_fat_offset(uint32_t cluster) {
  return cluster + (cluster / 2u);
}

static uint32_t fat12_decode_entry(uint32_t cluster, const uint8_t *buf,
                                   uint32_t offset) {
  uint16_t raw = fat_le16(buf + offset);
  return (cluster & 1u) ? (raw >> 4) : (raw & 0x0FFFu);
}

static void fat12_encode_entry(uint32_t cluster, uint8_t *buf, uint32_t offset,
                               uint32_t value) {
  if ((cluster & 1u) == 0) {
    buf[offset] = (uint8_t)(value & 0xFFu);
    buf[offset + 1] =
        (uint8_t)((buf[offset + 1] & 0xF0u) | ((value >> 8) & 0x0Fu));
  } else {
    buf[offset] =
        (uint8_t)((buf[offset] & 0x0Fu) | ((value & 0x0Fu) << 4));
    buf[offset + 1] = (uint8_t)((value >> 4) & 0xFFu);
  }
}

const fat_variant_ops_t fat12_variant = {
    .type = 12,
    .name = "FAT12",
    .fixed_root = true,
    .has_fsinfo = false,
    .entry_mask = 0x0FFFu,
    .entry_width = 2,
    .eof_marker = FAT12_EOF_MARKER,
    .eof_min = FAT12_EOF_CLUSTER_MIN,
    .bad_marker = FAT12_BAD_CLUSTER,
    .match_geometry = fat12_match_geometry,
    .fat_offset = fat12_fat_offset,
    .decode_entry = fat12_decode_entry,
    .encode_entry = fat12_encode_entry,
    .invalidate_fsinfo = NULL,
};
