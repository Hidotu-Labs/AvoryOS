#include "iso9660_internal.h"

/* Rock Ridge is carried in the SUSP System Use area that follows the file
 * identifier of each ISO 9660 directory record.  It is a chain of short
 * signature/length/version entries, optionally continued through CE entries
 * stored in separate blocks. */

typedef struct rr_ctx {
  iso_mount_t *mnt;
  iso_entry_t *entry;
  bool want_symlink;
  uint32_t name_len;
  bool sl_started;
  bool sl_prev_continue;
  bool sl_saw_root;
} rr_ctx_t;

static bool susp_sig(const uint8_t *p, char a, char b) {
  return p[0] == (uint8_t)a && p[1] == (uint8_t)b;
}

static void rr_name_reset(iso_entry_t *e, uint32_t *name_len, const char *s) {
  uint32_t len = (uint32_t)strlen(s);
  if (len > ISO9660_NAME_MAX)
    len = ISO9660_NAME_MAX;
  memcpy(e->name, s, len);
  e->name[len] = '\0';
  *name_len = len;
  e->has_rr_name = true;
}

static void rr_name_append(iso_entry_t *e, uint32_t *name_len,
                           const uint8_t *data, uint32_t len) {
  uint32_t avail = ISO9660_NAME_MAX - *name_len;
  uint32_t take = len < avail ? len : avail;
  if (take) {
    memcpy(e->name + *name_len, data, take);
    *name_len += take;
  }
  e->name[*name_len] = '\0';
  e->has_rr_name = true;
}

static int rr_symlink_append(iso_entry_t *e, const uint8_t *data, uint32_t len) {
  if (len == 0)
    return 0;
  if (len > ISO9660_SYMLINK_MAX - e->symlink_len)
    return -36; /* ENAMETOOLONG */
  uint32_t needed = e->symlink_len + len + 1;
  if (needed > e->symlink_cap) {
    uint32_t cap = e->symlink_cap ? e->symlink_cap : 32;
    while (cap < needed && cap <= ISO9660_SYMLINK_MAX)
      cap <<= 1;
    if (cap < needed)
      cap = needed;
    char *grown = kmalloc(cap);
    if (!grown)
      return -12;
    if (e->symlink) {
      memcpy(grown, e->symlink, e->symlink_len);
      kfree(e->symlink);
    }
    e->symlink = grown;
    e->symlink_cap = cap;
  }
  memcpy(e->symlink + e->symlink_len, data, len);
  e->symlink_len += len;
  e->symlink[e->symlink_len] = '\0';
  return 0;
}

static int rr_parse_susp(rr_ctx_t *ctx, const uint8_t *data, uint32_t len,
                         unsigned depth) {
  uint32_t p = 0;
  while (p + 4 <= len) {
    const uint8_t *entry = data + p;
    uint32_t elen = entry[2];
    if (elen < 4 || elen > len - p)
      break;

    if (susp_sig(entry, 'S', 'T'))
      break;

    if (susp_sig(entry, 'P', 'X')) {
      if (elen >= 36) {
        ctx->entry->rr_mode = iso_le32(entry + 4);
        ctx->entry->nlink = iso_le32(entry + 12);
        ctx->entry->uid = iso_le32(entry + 20);
        ctx->entry->gid = iso_le32(entry + 28);
        ctx->entry->has_rr_mode = true;
      } else if (elen >= 20) {
        /* Some producers use plain 4-byte fields instead of both-endian. */
        ctx->entry->rr_mode = iso_le32(entry + 4);
        ctx->entry->nlink = iso_le32(entry + 8);
        ctx->entry->uid = iso_le32(entry + 12);
        ctx->entry->gid = iso_le32(entry + 16);
        ctx->entry->has_rr_mode = true;
      }
    } else if (susp_sig(entry, 'N', 'M')) {
      if (elen >= 5) {
        uint8_t flags = entry[4];
        if (flags & 0x02)
          rr_name_reset(ctx->entry, &ctx->name_len, ".");
        else if (flags & 0x04)
          rr_name_reset(ctx->entry, &ctx->name_len, "..");
        else
          rr_name_append(ctx->entry, &ctx->name_len, entry + 5, elen - 5);
      }
    } else if (susp_sig(entry, 'S', 'L')) {
      ctx->entry->has_sl = true;
      if (ctx->want_symlink && elen >= 5) {
        uint32_t sp = 5;
        while (sp + 2 <= elen) {
          uint8_t comp_flags = entry[sp];
          uint8_t comp_len = entry[sp + 1];
          sp += 2;
          if (sp + comp_len > elen)
            break;
          const uint8_t *comp = entry + sp;
          sp += comp_len;

          if (!ctx->sl_started)
            ctx->sl_started = true;
          else if (!ctx->sl_prev_continue) {
            static const uint8_t slash = '/';
            int rc = rr_symlink_append(ctx->entry, &slash, 1);
            if (rc < 0)
              return rc;
          }

          const uint8_t *text = NULL;
          uint32_t text_len = 0;
          static const uint8_t dot[] = ".";
          static const uint8_t dotdot[] = "..";
          if (comp_flags & 0x08) {
            /* Root component: empty text gives a leading slash once the
             * next component is joined with '/'. */
            ctx->sl_saw_root = true;
          } else if (comp_flags & 0x04) {
            text = dotdot;
            text_len = 2;
          } else if (comp_flags & 0x02) {
            text = dot;
            text_len = 1;
          } else {
            text = comp;
            text_len = comp_len;
          }
          if (text_len) {
            int rc = rr_symlink_append(ctx->entry, text, text_len);
            if (rc < 0)
              return rc;
          }
          ctx->sl_prev_continue = (comp_flags & 0x01) != 0;
        }
      }
    } else if (susp_sig(entry, 'T', 'F')) {
      if (elen >= 5) {
        uint8_t tf_flags = entry[4];
        bool long_form = (tf_flags & 0x80) != 0;
        uint32_t stride = long_form ? 17 : 7;
        uint32_t tp = 5;
        for (unsigned bit = 0; bit < 7; bit++) {
          if (!(tf_flags & (1u << bit)))
            continue;
          if (tp + stride > elen)
            break;
          uint32_t ts = long_form
                            ? iso_long_date_to_unix(entry + tp)
                            : iso_date_to_unix(entry + tp);
          if (bit == 0)
            ctx->entry->ctime = ts;
          else if (bit == 1)
            ctx->entry->mtime = ts;
          else if (bit == 2)
            ctx->entry->atime = ts;
          tp += stride;
        }
      }
    } else if (susp_sig(entry, 'C', 'L')) {
      if (elen >= 12) {
        ctx->entry->cl_present = true;
        ctx->entry->cl_lba = iso_le32(entry + 4);
      }
    } else if (susp_sig(entry, 'P', 'L')) {
      if (elen >= 12) {
        ctx->entry->pl_present = true;
        ctx->entry->pl_lba = iso_le32(entry + 4);
      }
    } else if (susp_sig(entry, 'R', 'E')) {
      ctx->entry->hidden = true;
    } else if (susp_sig(entry, 'C', 'E')) {
      if (elen >= 28 && depth < ISO9660_MAX_SUSP_DEPTH) {
        uint32_t block = iso_le32(entry + 4);
        uint32_t offset = iso_le32(entry + 12);
        uint32_t clen = iso_le32(entry + 20);
        if (clen == 0 || clen > 65535)
          break;
        uint8_t *cont = kmalloc(clen);
        if (!cont)
          return -12;
        int rc = iso_dev_read_bytes(ctx->mnt,
                                    (uint64_t)block * ISO9660_BLOCK_SIZE + offset,
                                    clen, cont, false);
        if (rc == 0)
          rc = rr_parse_susp(ctx, cont, clen, depth + 1);
        kfree(cont);
        if (rc < 0)
          return rc;
      }
    }

    p += elen;
  }
  return 0;
}

bool iso_rr_find_sp(const uint8_t *su, uint32_t su_len, uint8_t *skip_out) {
  if (!su || !skip_out)
    return false;
  uint32_t p = 0;
  while (p + 4 <= su_len) {
    uint32_t elen = su[p + 2];
    if (elen < 4 || elen > su_len - p)
      break;
    if (su[p] == 'S' && su[p + 1] == 'P' && elen >= 7 && su[p + 3] == 1 &&
        su[p + 4] == 0xBE && su[p + 5] == 0xEF) {
      *skip_out = su[p + 6];
      return true;
    }
    p += elen;
  }
  return false;
}

int iso_rr_parse_entry(iso_mount_t *mnt, const uint8_t *su, uint32_t su_len,
                       bool want_symlink, iso_entry_t *entry) {
  if (!mnt || !entry)
    return -22;
  if (!su || su_len < 4)
    return 0;

  rr_ctx_t ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.mnt = mnt;
  ctx.entry = entry;
  ctx.want_symlink = want_symlink;

  int rc = rr_parse_susp(&ctx, su, su_len, 0);
  if (rc < 0)
    return rc;

  /* A root-only SL component denotes "/". */
  if (want_symlink && ctx.sl_started && ctx.sl_saw_root &&
      entry->symlink_len == 0) {
    static const uint8_t slash = '/';
    int append_rc = rr_symlink_append(entry, &slash, 1);
    if (append_rc < 0)
      return append_rc;
  }
  return 0;
}
