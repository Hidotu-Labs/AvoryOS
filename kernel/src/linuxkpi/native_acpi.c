/* Native ACPI bridge implementation for LinuxKPI (Phase 5 C3).
 *
 * Compiled with native headers only; see linuxkpi/native_acpi.h. Tables come
 * from uACPI through acpi/acpi.h. */

#include "linuxkpi/native_acpi.h"

#include <ascension/acpi/acpi.h>

#include <stddef.h>

void *linuxkpi_acpi_find_table(const char *signature) {
  char sig[5];

  if (!signature)
    return NULL;
  for (int i = 0; i < 4; i++)
    sig[i] = signature[i];
  sig[4] = '\0';
  return acpi_find_table(sig);
}

void linuxkpi_acpi_format_table_signatures(char *buf, unsigned int buf_size) {
  acpi_format_table_signatures(buf, buf_size);
}

unsigned int linuxkpi_acpi_table_length(const void *header) {
  const struct acpi_sdt_hdr *h = header;

  return h ? h->length : 0;
}

/* ── Constant SystemMemory OperationRegions ─────────────────────────────────
 *
 * uACPI has no public accessor for an OperationRegion's bounds before a
 * handler attaches to it, and amdgpu needs them only to find the buffer that
 * _ATRM serves the dGPU VBIOS from. So this reads the AML bytes of the DSDT
 * and every SSDT for OperationRegion(name, SystemMemory, <const>, <const>).
 * It never touches the regions themselves. */

static bool aml_read_integer(const uint8_t *aml, size_t end, size_t *cursor,
                             uint64_t *value) {
  if (*cursor >= end)
    return false;
  uint8_t op = aml[(*cursor)++];
  if (op == 0x00 || op == 0x01) { // ZeroOp / OneOp
    *value = op;
    return true;
  }
  size_t bytes;
  switch (op) {
  case 0x0A: bytes = 1; break; // BytePrefix
  case 0x0B: bytes = 2; break; // WordPrefix
  case 0x0C: bytes = 4; break; // DWordPrefix
  case 0x0E: bytes = 8; break; // QWordPrefix
  default: return false;
  }
  if (bytes > end - *cursor)
    return false;
  uint64_t result = 0;
  for (size_t i = 0; i < bytes; i++)
    result |= (uint64_t)aml[(*cursor)++] << (i * 8);
  *value = result;
  return true;
}

/* Skip an AML NameString: root/parent prefixes, then a NullName, NameSeg,
 * DualNamePath or MultiNamePath. */
static bool aml_skip_name_string(const uint8_t *aml, size_t end, size_t *cur) {
  size_t p = *cur;
  while (p < end && (aml[p] == '\\' || aml[p] == '^'))
    p++;
  if (p >= end)
    return false;
  size_t segs;
  if (aml[p] == 0x00) { /* NullName */
    *cur = p + 1;
    return true;
  } else if (aml[p] == 0x2E) { /* DualNamePrefix */
    segs = 2;
    p++;
  } else if (aml[p] == 0x2F) { /* MultiNamePrefix */
    if (p + 1 >= end)
      return false;
    segs = aml[p + 1];
    p += 2;
  } else {
    segs = 1;
  }
  if (segs * 4 > end - p)
    return false;
  *cur = p + segs * 4;
  return true;
}

static void collect_sysmem_regions(const struct acpi_sdt_hdr *t,
                                   unsigned long long min_len,
                                   unsigned long long max_len,
                                   unsigned long long *base,
                                   unsigned long long *len,
                                   unsigned max, unsigned *n) {
  if (!t || t->length <= sizeof(*t))
    return;
  const uint8_t *aml = (const uint8_t *)t + sizeof(*t);
  size_t end = t->length - sizeof(*t);
  for (size_t i = 0; i + 2 < end && *n < max; i++) {
    if (aml[i] != 0x5B || aml[i + 1] != 0x80) /* OperationRegionOp */
      continue;
    size_t p = i + 2;
    uint64_t off = 0, size = 0;
    if (!aml_skip_name_string(aml, end, &p) || p >= end ||
        aml[p++] != 0x00 /* SystemMemory */ ||
        !aml_read_integer(aml, end, &p, &off) ||
        !aml_read_integer(aml, end, &p, &size))
      continue;
    if (!off || size < min_len || size > max_len || off + size < off)
      continue;
    bool dup = false;
    for (unsigned k = 0; k < *n; k++)
      dup |= base[k] == off;
    if (dup)
      continue;
    base[*n] = off;
    len[*n] = size;
    (*n)++;
  }
}

unsigned linuxkpi_acpi_find_sysmem_regions(unsigned long long min_len,
                                           unsigned long long max_len,
                                           unsigned long long *base,
                                           unsigned long long *len,
                                           unsigned max) {
  unsigned n = 0;
  uacpi_table table;

  if (!base || !len || !max)
    return 0;
  if (uacpi_table_find_by_signature(ACPI_DSDT_SIGNATURE, &table) ==
      UACPI_STATUS_OK) {
    collect_sysmem_regions(table.hdr, min_len, max_len, base, len, max, &n);
    uacpi_table_unref(&table);
  }
  if (uacpi_table_find_by_signature(ACPI_SSDT_SIGNATURE, &table) !=
      UACPI_STATUS_OK)
    return n;
  do {
    collect_sysmem_regions(table.hdr, min_len, max_len, base, len, max, &n);
  } while (n < max &&
           uacpi_table_find_next_with_same_signature(&table) ==
               UACPI_STATUS_OK);
  if (n >= max)
    uacpi_table_unref(&table);
  return n;
}
