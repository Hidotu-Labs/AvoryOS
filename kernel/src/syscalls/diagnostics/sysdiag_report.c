#include "sysdiag_internal.h"

/* Lock-free repeats of a published key, for report output. */
static uint64_t sysdiag_seen_repeats(uint64_t num, int64_t err, const char *comm) {
  uint64_t sig = sysdiag_err_sig(num, err, comm);
  uint32_t slot = sysdiag_seen_slot(sig);
  if (__atomic_load_n(&g_seen_sig[slot], __ATOMIC_ACQUIRE) != sig)
    return 0;
  return __atomic_load_n(&g_seen_repeats[slot], __ATOMIC_RELAXED);
}

/* Safe serial-direct output helper for emergency dump (just like lockdiag) */
static void sd_put(const char *s) {
  if (s) {
    serial_write_sync(s, strlen(s));
  }
}

static void sd_dec(uint64_t v) {
  char buf[24];
  int i = (int)sizeof(buf);
  do {
    buf[--i] = (char)('0' + (v % 10));
    v /= 10;
  } while (v != 0 && i > 0);
  serial_write_sync(&buf[i], (size_t)(sizeof(buf) - (size_t)i));
}

static void sd_hex32(uint32_t v) {
  char buf[10];
  const char *hex = "0123456789ABCDEF";
  for (int i = 0; i < 8; i++) {
    buf[i] = hex[(v >> ((7 - i) * 4)) & 0xF];
  }
  serial_write_sync(buf, 8);
}

static void sd_hex64(uint64_t v) {
  char buf[18];
  buf[0] = '0';
  buf[1] = 'x';
  const char *hex = "0123456789ABCDEF";
  for (int i = 0; i < 16; i++) {
    buf[2 + i] = hex[(v >> ((15 - i) * 4)) & 0xF];
  }
  serial_write_sync(buf, 18);
}

/* Join-stall error set from the audit trail: extent-insert EIO, ENOSPC,
 * cross-device rename EXDEV, peer timeout, broken pipe. EAGAIN/EINTR and
 * futex timeouts are ordinary event-loop results and stay out. */
static bool sysdiag_err_is_join_signature(const sysdiag_syscall_error_t *e) {
  if (!e || !e->used)
    return false;
  int err = (int)-e->error_code;
  /* A timed condition wait expiring or a nonblocking receive finding no
   * data is normal progress. Network ETIMEDOUT remains a candidate. */
  if (err == 11 || err == 4 || (e->syscall_num == 202 && err == 110))
    return false;
  return err == 5 || err == 28 || err == 18 || err == 110 || err == 32;
}

void sysdiag_dump_report(void) {
  sd_put("\n[SYSDIAG] ================= UNHANDLED / MISSING COMPAT =================\n");

  spinlock_acquire(&g_sysdiag_lock);

  /* Missing syscalls */
  sd_put("[SYSDIAG] missing syscalls (unique: ");
  sd_dec(g_syscall_miss_count);
  sd_put(", total invocations: ");
  sd_dec(g_syscall_miss_total_calls);
  sd_put("):\n");

  if (g_syscall_miss_count == 0) {
    sd_put("[SYSDIAG]   (none)\n");
  } else {
    for (size_t i = 0; i < g_syscall_miss_count; i++) {
      sysdiag_syscall_entry_t *e = &g_syscall_misses[i];
      sd_put("[SYSDIAG]   #");
      sd_dec(i + 1);
      sd_put(": syscall ");
      sd_dec(e->syscall_num);
      sd_put(" (");
      sd_put(e->name);
      sd_put(") called ");
      sd_dec(e->total_calls);
      sd_put("x by comm='");
      sd_put(e->comm[0] ? e->comm : "?");
      sd_put("' pid=");
      sd_dec(e->last_tgid);
      sd_put(" rip=");
      sd_hex64(e->last_rip);
      sd_put(" args=(");
      sd_hex64(e->last_args[0]);
      sd_put(", ");
      sd_hex64(e->last_args[1]);
      sd_put(", ");
      sd_hex64(e->last_args[2]);
      sd_put(")\n");
    }
  }

  /* Unhandled ioctls */
  sd_put("[SYSDIAG] unhandled ioctls (unique: ");
  sd_dec(g_ioctl_miss_count);
  sd_put(", total invocations: ");
  sd_dec(g_ioctl_miss_total_calls);
  sd_put("):\n");

  if (g_ioctl_miss_count == 0) {
    sd_put("[SYSDIAG]   (none)\n");
  } else {
    for (size_t i = 0; i < g_ioctl_miss_count; i++) {
      sysdiag_ioctl_entry_t *e = &g_ioctl_misses[i];
      sd_put("[SYSDIAG]   #");
      sd_dec(i + 1);
      sd_put(": ioctl 0x");
      sd_hex32(e->request);
      sd_put(" (");
      sd_put(e->name);
      sd_put(") on node='");
      sd_put(e->node_name[0] ? e->node_name : "anon");
      sd_put("' called ");
      sd_dec(e->total_calls);
      sd_put("x by comm='");
      sd_put(e->comm[0] ? e->comm : "?");
      sd_put("' pid=");
      sd_dec(e->last_tgid);
      sd_put(" fd=");
      sd_dec(e->fd);
      sd_put(" last_arg=");
      sd_hex64(e->last_arg);
      sd_put(e->handler_called ? " [-ENOTTY]\n" : " [no-handler]\n");
    }
  }

  /* Unimplemented features */
  if (g_feature_miss_count > 0) {
    sd_put("[SYSDIAG] unimplemented features / flags (unique: ");
    sd_dec(g_feature_miss_count);
    sd_put("):\n");
    for (size_t i = 0; i < g_feature_miss_count; i++) {
      sysdiag_feature_entry_t *e = &g_feature_misses[i];
      sd_put("[SYSDIAG]   #");
      sd_dec(i + 1);
      sd_put(": ");
      sd_put(e->subsystem);
      sd_put("::");
      sd_put(e->feature);
      sd_put(" called ");
      sd_dec(e->total_calls);
      sd_put("x by comm='");
      sd_put(e->comm[0] ? e->comm : "?");
      sd_put("' pid=");
      sd_dec(e->last_tgid);
      sd_put(" ret=");
      if (e->return_code < 0) {
        sd_put("-");
        sd_dec((uint64_t)-e->return_code);
      } else {
        sd_dec((uint64_t)e->return_code);
      }
      sd_put("\n");
    }
  }

  /* Missing /proc & /sys pseudo-fs nodes */
  if (g_fs_miss_count > 0) {
    sd_put("[SYSDIAG] missing /proc & /sys nodes (unique: ");
    sd_dec(g_fs_miss_count);
    sd_put(", total hits: ");
    sd_dec(g_fs_miss_total_calls);
    sd_put("):\n");
    for (size_t i = 0; i < g_fs_miss_count; i++) {
      sysdiag_fs_entry_t *e = &g_fs_misses[i];
      sd_put("[SYSDIAG]   #");
      sd_dec(i + 1);
      sd_put(": [");
      sd_put(e->op);
      sd_put("] '");
      sd_put(e->path);
      sd_put("' hits=");
      sd_dec(e->total_calls);
      sd_put(" comm='");
      sd_put(e->comm[0] ? e->comm : "?");
      sd_put("' pid=");
      sd_dec(e->last_tgid);
      sd_put(" ret=");
      if (e->error_code < 0) {
        sd_put("-");
        sd_dec((uint64_t)-e->error_code);
      } else {
        sd_dec((uint64_t)e->error_code);
      }
      const char *en = sysdiag_lookup_errno_name(e->error_code);
      if (en) {
        sd_put(" (");
        sd_put(en);
        sd_put(")");
      }
      sd_put("\n");
    }
  }

  /* Frequent / Recent Syscall Errors */
  if (g_syscall_error_count > 0) {
    sd_put("[SYSDIAG] recent / frequent syscall errors (tracked keys: ");
    sd_dec(g_syscall_error_count);
    sd_put(", total errors: ");
    sd_dec(g_syscall_error_total_calls +
           __atomic_load_n(&g_seen_total, __ATOMIC_RELAXED));
    sd_put(", evicted keys: ");
    sd_dec(g_syscall_error_evictions);
    sd_put("):\n");
    for (size_t i = 0; i < g_syscall_error_count; i++) {
      sysdiag_syscall_error_t *e = &g_syscall_errors[i];
      sd_put("[SYSDIAG]   #");
      sd_dec(i + 1);
      sd_put(": ");
      sd_put(e->name);
      sd_put("(#");
      sd_dec(e->syscall_num);
      sd_put(") -> -");
      sd_dec((uint64_t)-e->error_code);
      const char *en = sysdiag_lookup_errno_name(e->error_code);
      if (en) {
        sd_put(" (");
        sd_put(en);
        sd_put(")");
      }
      if (e->via_seccomp)
        sd_put(" via-seccomp-deny");
      sd_put(" count=");
      sd_dec(e->total_calls +
             sysdiag_seen_repeats(e->syscall_num, e->error_code, e->comm));
      sd_put(" comm='");
      sd_put(e->comm[0] ? e->comm : "?");
      sd_put("' pid=");
      sd_dec(e->last_tgid);
      sd_put(" rip=");
      sd_hex64(e->last_rip);
      sd_put(" args=(");
      sd_hex64(e->last_args[0]);
      sd_put(", ");
      sd_hex64(e->last_args[1]);
      sd_put(", ");
      sd_hex64(e->last_args[2]);
      sd_put(")");
      if (e->syscall_num == 45) {
        sd_put(" recv-flags=");
        sd_hex64(e->last_args[3]);
      }
      if (e->detail[0]) {
        sd_put(" detail='");
        sd_put(e->detail);
        sd_put("'");
      }
      if (e->path[0]) {
        sd_put(" path='");
        sd_put(e->path);
        sd_put("'");
      }
      sd_put("\n");
    }
    /* Join-stall signatures: re-list the entries that matter when a game
     * client wedges on entry. Game-client comms plus the error codes the
     * audit trail ties to join (extent EIO, no-space, cross-device rename,
     * peer timeout) so they are not buried under 128 startup probes.
     * Normal event-loop results (EAGAIN/EINTR/timeout) are excluded here. */
    {
      int sig_n = 0;
      for (size_t i = 0; i < g_syscall_error_count; i++) {
        const sysdiag_syscall_error_t *e = &g_syscall_errors[i];
        if (sysdiag_err_is_join_signature(e))
          sig_n++;
      }
      sd_put("[SYSDIAG] join investigation candidates (game comms + I/O errors; excludes EAGAIN/EINTR/futex timeouts, ");
      sd_dec((uint64_t)sig_n);
      sd_put(" matching):\n");
      if (!sig_n) {
        sd_put("[SYSDIAG]   (none: no game-client or join-error keys recorded)\n");
      } else {
        for (size_t i = 0; i < g_syscall_error_count; i++) {
          const sysdiag_syscall_error_t *e = &g_syscall_errors[i];
          if (!sysdiag_err_is_join_signature(e))
            continue;
          sd_put("[SYSDIAG]   sig: ");
          sd_put(e->name);
          sd_put("(#");
          sd_dec(e->syscall_num);
          sd_put(") -> -");
          sd_dec((uint64_t)-e->error_code);
          sd_put(" count=");
          sd_dec(e->total_calls);
          sd_put(" comm='");
          sd_put(e->comm[0] ? e->comm : "?");
          sd_put("' pid=");
          sd_dec(e->last_tgid);
          sd_put(" rip=");
          sd_hex64(e->last_rip);
          if (e->path[0]) {
            sd_put(" path='");
            sd_put(e->path);
            sd_put("'");
          }
          sd_put("\n");
        }
      }
    }
  }

  spinlock_release(&g_sysdiag_lock);
  sd_put("[SYSDIAG] =============================================================\n");
}

/* Helper to write string to buffer with bounds checking */
static size_t b_write(char *dst, size_t dst_sz, size_t pos, const char *src) {
  if (!src) return pos;
  while (*src && pos + 1 < dst_sz) {
    dst[pos++] = *src++;
  }
  dst[pos] = '\0';
  return pos;
}

static size_t b_dec(char *dst, size_t dst_sz, size_t pos, uint64_t v) {
  char buf[24];
  int i = 0;
  do {
    buf[i++] = (char)('0' + (v % 10));
    v /= 10;
  } while (v && i < 23);
  while (i > 0 && pos + 1 < dst_sz) {
    dst[pos++] = buf[--i];
  }
  dst[pos] = '\0';
  return pos;
}

static size_t b_hex32(char *dst, size_t dst_sz, size_t pos, uint32_t v) {
  const char *h = "0123456789ABCDEF";
  for (int i = 7; i >= 0 && pos + 1 < dst_sz; i--) {
    dst[pos++] = h[(v >> (i * 4)) & 0xF];
  }
  dst[pos] = '\0';
  return pos;
}

static size_t b_hex64(char *dst, size_t dst_sz, size_t pos, uint64_t v) {
  const char *h = "0123456789ABCDEF";
  for (int i = 15; i >= 0 && pos + 1 < dst_sz; i--) {
    dst[pos++] = h[(v >> (i * 4)) & 0xF];
  }
  dst[pos] = '\0';
  return pos;
}

size_t sysdiag_format_report(char *buf, size_t max_size) {
  if (!buf || max_size == 0) return 0;
  size_t p = 0;

  p = b_write(buf, max_size, p, "=== AvoryOS Compatibility & Missing Syscall/Ioctl Diagnostics ===\n\n");

  spinlock_acquire(&g_sysdiag_lock);

  /* Missing syscalls */
  p = b_write(buf, max_size, p, "Missing Syscalls (unique: ");
  p = b_dec(buf, max_size, p, g_syscall_miss_count);
  p = b_write(buf, max_size, p, ", total: ");
  p = b_dec(buf, max_size, p, g_syscall_miss_total_calls);
  p = b_write(buf, max_size, p, "):\n");

  if (g_syscall_miss_count == 0) {
    p = b_write(buf, max_size, p, "  (none recorded)\n");
  } else {
    for (size_t i = 0; i < g_syscall_miss_count && p + 128 < max_size; i++) {
      sysdiag_syscall_entry_t *e = &g_syscall_misses[i];
      p = b_write(buf, max_size, p, "  #");
      p = b_dec(buf, max_size, p, i + 1);
      p = b_write(buf, max_size, p, ": syscall ");
      p = b_dec(buf, max_size, p, e->syscall_num);
      p = b_write(buf, max_size, p, " (");
      p = b_write(buf, max_size, p, e->name);
      p = b_write(buf, max_size, p, ") count=");
      p = b_dec(buf, max_size, p, e->total_calls);
      p = b_write(buf, max_size, p, " comm='");
      p = b_write(buf, max_size, p, e->comm[0] ? e->comm : "?");
      p = b_write(buf, max_size, p, "' pid=");
      p = b_dec(buf, max_size, p, e->last_tgid);
      p = b_write(buf, max_size, p, " rip=0x");
      p = b_hex64(buf, max_size, p, e->last_rip);
      p = b_write(buf, max_size, p, " args=(0x");
      p = b_hex64(buf, max_size, p, e->last_args[0]);
      p = b_write(buf, max_size, p, ", 0x");
      p = b_hex64(buf, max_size, p, e->last_args[1]);
      p = b_write(buf, max_size, p, ")\n");
    }
  }

  p = b_write(buf, max_size, p, "\nUnhandled Ioctls (unique: ");
  p = b_dec(buf, max_size, p, g_ioctl_miss_count);
  p = b_write(buf, max_size, p, ", total: ");
  p = b_dec(buf, max_size, p, g_ioctl_miss_total_calls);
  p = b_write(buf, max_size, p, "):\n");

  if (g_ioctl_miss_count == 0) {
    p = b_write(buf, max_size, p, "  (none recorded)\n");
  } else {
    for (size_t i = 0; i < g_ioctl_miss_count && p + 128 < max_size; i++) {
      sysdiag_ioctl_entry_t *e = &g_ioctl_misses[i];
      p = b_write(buf, max_size, p, "  #");
      p = b_dec(buf, max_size, p, i + 1);
      p = b_write(buf, max_size, p, ": ioctl 0x");
      p = b_hex32(buf, max_size, p, e->request);
      p = b_write(buf, max_size, p, " (");
      p = b_write(buf, max_size, p, e->name);
      p = b_write(buf, max_size, p, ") node='");
      p = b_write(buf, max_size, p, e->node_name[0] ? e->node_name : "anon");
      p = b_write(buf, max_size, p, "' count=");
      p = b_dec(buf, max_size, p, e->total_calls);
      p = b_write(buf, max_size, p, " comm='");
      p = b_write(buf, max_size, p, e->comm[0] ? e->comm : "?");
      p = b_write(buf, max_size, p, "' pid=");
      p = b_dec(buf, max_size, p, e->last_tgid);
      p = b_write(buf, max_size, p, " fd=");
      p = b_dec(buf, max_size, p, e->fd);
      p = b_write(buf, max_size, p, " arg=0x");
      p = b_hex64(buf, max_size, p, e->last_arg);
      p = b_write(buf, max_size, p, e->handler_called ? " [returned ENOTTY]\n" : " [no handler]\n");
    }
  }

  if (g_feature_miss_count > 0) {
    p = b_write(buf, max_size, p, "\nUnimplemented Features (unique: ");
    p = b_dec(buf, max_size, p, g_feature_miss_count);
    p = b_write(buf, max_size, p, "):\n");
    for (size_t i = 0; i < g_feature_miss_count && p + 128 < max_size; i++) {
      sysdiag_feature_entry_t *e = &g_feature_misses[i];
      p = b_write(buf, max_size, p, "  #");
      p = b_dec(buf, max_size, p, i + 1);
      p = b_write(buf, max_size, p, ": ");
      p = b_write(buf, max_size, p, e->subsystem);
      p = b_write(buf, max_size, p, "::");
      p = b_write(buf, max_size, p, e->feature);
      p = b_write(buf, max_size, p, " count=");
      p = b_dec(buf, max_size, p, e->total_calls);
      p = b_write(buf, max_size, p, " comm='");
      p = b_write(buf, max_size, p, e->comm[0] ? e->comm : "?");
      p = b_write(buf, max_size, p, "' pid=");
      p = b_dec(buf, max_size, p, e->last_tgid);
      p = b_write(buf, max_size, p, "\n");
    }
  }

  if (g_fs_miss_count > 0) {
    p = b_write(buf, max_size, p, "\nMissing /proc & /sys Nodes (unique: ");
    p = b_dec(buf, max_size, p, g_fs_miss_count);
    p = b_write(buf, max_size, p, ", total: ");
    p = b_dec(buf, max_size, p, g_fs_miss_total_calls);
    p = b_write(buf, max_size, p, "):\n");
    for (size_t i = 0; i < g_fs_miss_count && p + 128 < max_size; i++) {
      sysdiag_fs_entry_t *e = &g_fs_misses[i];
      p = b_write(buf, max_size, p, "  #");
      p = b_dec(buf, max_size, p, i + 1);
      p = b_write(buf, max_size, p, ": [");
      p = b_write(buf, max_size, p, e->op);
      p = b_write(buf, max_size, p, "] '");
      p = b_write(buf, max_size, p, e->path);
      p = b_write(buf, max_size, p, "' hits=");
      p = b_dec(buf, max_size, p, e->total_calls);
      p = b_write(buf, max_size, p, " comm='");
      p = b_write(buf, max_size, p, e->comm[0] ? e->comm : "?");
      p = b_write(buf, max_size, p, "' pid=");
      p = b_dec(buf, max_size, p, e->last_tgid);
      p = b_write(buf, max_size, p, " ret=");
      if (e->error_code < 0) {
        p = b_write(buf, max_size, p, "-");
        p = b_dec(buf, max_size, p, (uint64_t)-e->error_code);
      } else {
        p = b_dec(buf, max_size, p, (uint64_t)e->error_code);
      }
      const char *en = sysdiag_lookup_errno_name(e->error_code);
      if (en) {
        p = b_write(buf, max_size, p, " (");
        p = b_write(buf, max_size, p, en);
        p = b_write(buf, max_size, p, ")");
      }
      p = b_write(buf, max_size, p, "\n");
    }
  }

  if (g_syscall_error_count > 0) {
    p = b_write(buf, max_size, p, "\nRecent / Frequent Syscall Errors (unique: ");
    p = b_dec(buf, max_size, p, g_syscall_error_count);
    p = b_write(buf, max_size, p, ", total: ");
    p = b_dec(buf, max_size, p, g_syscall_error_total_calls +
              __atomic_load_n(&g_seen_total, __ATOMIC_RELAXED));
    p = b_write(buf, max_size, p, "):\n");
    for (size_t i = 0; i < g_syscall_error_count && p + 256 < max_size; i++) {
      sysdiag_syscall_error_t *e = &g_syscall_errors[i];
      p = b_write(buf, max_size, p, "  #");
      p = b_dec(buf, max_size, p, i + 1);
      p = b_write(buf, max_size, p, ": ");
      p = b_write(buf, max_size, p, e->name);
      p = b_write(buf, max_size, p, "(#");
      p = b_dec(buf, max_size, p, e->syscall_num);
      p = b_write(buf, max_size, p, ") -> -");
      p = b_dec(buf, max_size, p, (uint64_t)-e->error_code);
      const char *en = sysdiag_lookup_errno_name(e->error_code);
      if (en) {
        p = b_write(buf, max_size, p, " (");
        p = b_write(buf, max_size, p, en);
        p = b_write(buf, max_size, p, ")");
      }
      if (e->via_seccomp)
        p = b_write(buf, max_size, p, " via-seccomp-deny");
      p = b_write(buf, max_size, p, " count=");
      p = b_dec(buf, max_size, p, e->total_calls +
                sysdiag_seen_repeats(e->syscall_num, e->error_code, e->comm));
      p = b_write(buf, max_size, p, " comm='");
      p = b_write(buf, max_size, p, e->comm[0] ? e->comm : "?");
      p = b_write(buf, max_size, p, "' pid=");
      p = b_dec(buf, max_size, p, e->last_tgid);
      p = b_write(buf, max_size, p, " rip=0x");
      p = b_hex64(buf, max_size, p, e->last_rip);
      p = b_write(buf, max_size, p, " args=(0x");
      p = b_hex64(buf, max_size, p, e->last_args[0]);
      p = b_write(buf, max_size, p, ", 0x");
      p = b_hex64(buf, max_size, p, e->last_args[1]);
      p = b_write(buf, max_size, p, ", 0x");
      p = b_hex64(buf, max_size, p, e->last_args[2]);
      p = b_write(buf, max_size, p, ")");
      if (e->detail[0]) {
        p = b_write(buf, max_size, p, " detail='");
        p = b_write(buf, max_size, p, e->detail);
        p = b_write(buf, max_size, p, "'");
      }
      if (e->path[0]) {
        p = b_write(buf, max_size, p, " path='");
        p = b_write(buf, max_size, p, e->path);
        p = b_write(buf, max_size, p, "'");
      }
      p = b_write(buf, max_size, p, "\n");
    }
  }

  spinlock_release(&g_sysdiag_lock);
  return p;
}
