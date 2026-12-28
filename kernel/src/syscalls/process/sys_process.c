#include "sys_process_internal.h"
#define TSC_PROBES_ENABLE
void process_mount_cleanup(struct mount_namespace **ns) { vfs_namespace_put(*ns); }
// Path Normalization
static void path_normalize(const char *base, const char *rel, char *out) {
  char temp[512] = {0};

  // If relative path starts with '/', it replaces base entirely
  if (rel[0] == '/') {
    strcpy(temp, rel);
  } else {
    strcpy(temp, base);
    if (temp[strlen(temp) - 1] != '/')
      strcat(temp, "/");
    strcat(temp, rel);
  }

  // Collapse elements
  char *collapsed[128];
  int count = 0;

  char *p = temp;
  while (*p) {
    while (*p == '/')
      *p++ = '\0';
    if (!*p)
      break;

    char *elem = p;
    while (*p && *p != '/') {
      p++;
    }
    if (*p == '/') {
      *p = '\0';
      p++;
    }

    if (strcmp(elem, ".") == 0) {
      continue;
    } else if (strcmp(elem, "..") == 0) {
      if (count > 0)
        count--;
    } else {
      if (count < 128) {
        collapsed[count++] = elem;
      }
    }
  }

  // Rebuild out path
  out[0] = '\0';
  for (int i = 0; i < count; i++) {
    strcat(out, "/");
    strcat(out, collapsed[i]);
  }
  if (count == 0)
    strcpy(out, "/");
}

uint64_t sys_gettid(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                           uint64_t a4, uint64_t a5) {
  (void)a0;
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  struct thread *current = sched_get_current();
  if (current && current->is_main_session)
    return 1;
  return current ? pid_namespace_tid(current, current) : 0;
}

uint64_t sys_getpid(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                           uint64_t a4, uint64_t a5) {
  (void)a0;
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  struct thread *current = sched_get_current();
  if (current) {
    if (current->is_main_session)
      return 1;
    return pid_namespace_visible(current, current->tgid ? current->tgid : current->tid);
  }
  return 0;
}
// sys_getcwd
uint64_t sys_getcwd(uint64_t buf_ptr, uint64_t size, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  char *buf = (char *)buf_ptr;
  if (!buf)
    return (uint64_t)-14; // EFAULT

  struct thread *current = sched_get_current();
  if (!current)
    return (uint64_t)-1;

  size_t len = strlen(current->cwd_path) + 1;
  if (size < len)
    return (uint64_t)-34; // ERANGE
  if (!is_user_range(buf, len))
    return (uint64_t)-14; // EFAULT

  if (copy_to_user(buf, current->cwd_path, len) != 0)
    return (uint64_t)-14; // EFAULT
  return len; // Linux getcwd syscall returns length of copied bytes
}

// sys_chdir
uint64_t sys_chdir(uint64_t path_ptr, uint64_t a1, uint64_t a2,
                          uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  if (!path_ptr || !is_user_range((const void *)path_ptr, 1))
    return (uint64_t)-14; // EFAULT

  char path[512];
  long copied = strncpy_from_user(path, (const char *)path_ptr, sizeof(path));
  if (copied < 0)
    return (uint64_t)-14; // EFAULT
  if ((size_t)copied >= sizeof(path))
    return (uint64_t)-36; // ENAMETOOLONG

  struct thread *current = sched_get_current();
  if (!current)
    return (uint64_t)-1;

  char new_path[256];
  path_normalize(current->cwd_path, path, new_path);

  // Validate the directory exists!
  // Note: we want an absolute lookup here
  vfs_node_t *node = vfs_resolve_path_at(current->cwd_node, path);
  if (!node)
    return (uint64_t)-2; // ENOENT

  if ((node->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
    vfs_close(node);
    return (uint64_t)-20; // ENOTDIR
  }
  if (!vfs_access(node, 1)) {
    vfs_close(node);
    return (uint64_t)-13;
  }

  // If validation passes, update thread
  sched_set_cwd(current, node, new_path);

  return 0; // Success
}
// sys_sysinfo
struct sysinfo {
  int64_t uptime;
  uint64_t loads[3];
  uint64_t totalram;
  uint64_t freeram;
  uint64_t sharedram;
  uint64_t bufferram;
  uint64_t totalswap;
  uint64_t freeswap;
  uint16_t procs;
  uint16_t pad;
  /* Natural x86-64 alignment places totalhigh at 88, not 82. */
  uint64_t totalhigh;
  uint64_t freehigh;
  uint32_t mem_unit;
};

_Static_assert(sizeof(struct sysinfo) == 112, "x86-64 sysinfo ABI size");
_Static_assert(offsetof(struct sysinfo, totalram) == 32 &&
               offsetof(struct sysinfo, procs) == 80 &&
               offsetof(struct sysinfo, totalhigh) == 88 &&
               offsetof(struct sysinfo, freehigh) == 96 &&
               offsetof(struct sysinfo, mem_unit) == 104,
               "x86-64 sysinfo ABI offsets");

struct compat_sysinfo {
  int32_t uptime;
  uint32_t loads[3];
  uint32_t totalram, freeram, sharedram, bufferram, totalswap, freeswap;
  uint16_t procs, pad;
  uint32_t totalhigh, freehigh, mem_unit;
  uint8_t padding[8];
};
_Static_assert(sizeof(struct compat_sysinfo) == 64, "i386 sysinfo ABI size");
_Static_assert(offsetof(struct compat_sysinfo, mem_unit) == 52,
               "i386 sysinfo memory unit offset");

uint64_t sys_sysinfo(uint64_t info_ptr, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  struct sysinfo info;
  /* Initialize ABI padding too. In the packed layout mem_unit occupied byte
   * 98, leaving libc's byte-104 read uninitialized and corrupting RAM sizes
   * returned by sysconf(_SC_PHYS_PAGES). */
  memset(&info, 0, sizeof(info));
  info.uptime = (int64_t)(lapic_timer_get_ms() / 1000);
  /* 16 fraction bits here: getloadavg() and through it btop read this. */
  sched_get_load(info.loads);
  for (int i = 0; i < 3; i++)
    info.loads[i] <<= 16 - SCHED_LOAD_SHIFT;
  info.totalram = pmm_get_total_memory();
  info.freeram = (uint64_t)pmm_get_free_pages() * PAGE_SIZE;

  extern uint64_t shm_total_pages(void) __attribute__((weak));
  extern uint64_t tmpfs_total_pages(void) __attribute__((weak));
  uint64_t shm_pages = shm_total_pages ? shm_total_pages() : 0;
  uint64_t tmpfs_pages = tmpfs_total_pages ? tmpfs_total_pages() : 0;
  info.sharedram = (shm_pages + tmpfs_pages) * PAGE_SIZE;

  extern size_t ext2_buffer_cache_total_kb(void) __attribute__((weak));
  info.bufferram = ext2_buffer_cache_total_kb ? (uint64_t)ext2_buffer_cache_total_kb() * 1024 : 0;

  info.procs = sched_get_thread_count();
  uint64_t swap_total, swap_free;
  zram_swap_totals(&swap_total, &swap_free);
  info.totalswap = swap_total * PAGE_SIZE;
  info.freeswap = swap_free * PAGE_SIZE;
  info.mem_unit = 1;
  struct thread *current = sched_get_current();
  if (current && current->seccomp_compat_dispatch) {
    /* Keep all memory counters in one common unit instead of truncating
     * byte counts when the machine has more than 4 GiB of RAM. */
    uint64_t values[8] = {info.totalram, info.freeram, info.sharedram,
        info.bufferram, info.totalswap, info.freeswap, info.totalhigh, info.freehigh};
    uint64_t largest = 0;
    for (unsigned i=0; i<8; i++) if (values[i]>largest) largest=values[i];
    unsigned shift=0;
    while ((largest >> shift)>UINT32_MAX && shift<31) shift++;
    struct compat_sysinfo out = {
        .uptime=(int32_t)info.uptime,
        .loads={(uint32_t)info.loads[0],(uint32_t)info.loads[1],(uint32_t)info.loads[2]},
        .totalram=values[0]>>shift, .freeram=values[1]>>shift,
        .sharedram=values[2]>>shift, .bufferram=values[3]>>shift,
        .totalswap=values[4]>>shift, .freeswap=values[5]>>shift,
        .procs=info.procs, .totalhigh=values[6]>>shift,
        .freehigh=values[7]>>shift, .mem_unit=1U<<shift
    };
    return copy_to_user((void *)info_ptr, &out, sizeof(out)) ? (uint64_t)-14 : 0;
  }
  if (copy_to_user((void *)info_ptr, &info, sizeof(info)) != 0)
    return (uint64_t)-14; // EFAULT
  return 0;
}

/* System hostname: set by sethostname(2), reported back through uname(2).
 * OpenRC's `hostname` service fails the whole boot runlevel without it. */
/* Hostname and domain belong to the calling thread's UTS namespace. */

static uint64_t process_set_utsname(uint64_t name_ptr, uint64_t len, int domain) {
  if (len > 64)
    return (uint64_t)-22; // EINVAL: Linux caps the hostname at 64 bytes
  if (len && !name_ptr)
    return (uint64_t)-14; // EFAULT

  char tmp[65];
  if (len && copy_from_user(tmp, (const void *)name_ptr, len) != 0)
    return (uint64_t)-14;
  tmp[len] = '\0';

  return (uint64_t)uts_namespace_set(sched_get_current(), tmp, len, domain);
}

uint64_t sys_sethostname(uint64_t name_ptr, uint64_t len, uint64_t a2,
                                uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  return process_set_utsname(name_ptr, len, 0);
}

uint64_t sys_setdomainname(uint64_t name_ptr, uint64_t len, uint64_t a2,
                                  uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  return process_set_utsname(name_ptr, len, 1);
}

/* Adaptive sysname: programs see "Ascension" by default. When a program
 * exits with a plain error soon after it - or a process it started - saw
 * "Ascension" (Steam's steam.sh runs `uname` and refuses anything but
 * "Linux"; the JVM/LWJGL rejects an unknown os.name), that program is
 * remembered and later launches see "Linux".
 *
 * Programs are identified by uname_key: the script for interpreted programs
 * (kept across `#!/usr/bin/env bash`), otherwise the executable. A verdict
 * learned for a script also covers everything that script starts, so its
 * `uname` child answers "Linux"; a verdict for a plain binary covers only that
 * binary, so a flipped shell does not turn the whole desktop to "Linux".
 *
 * The confirmed list is exported at /proc/sys/kernel/uname_linux so userspace
 * can save it across reboots and load it back at boot. */
#define UNAME_POLICY_MAX 128
#define UNAME_DIAG_WINDOW_MS 30000
#define UNAME_SILENT_WINDOW_MS 500

enum uname_policy_state {
  UNAME_STATE_FREE = 0,
  UNAME_STATE_TRIAL,     /* Provisional "Linux" on next launch to verify */
  UNAME_STATE_CONFIRMED, /* Verified: failed on Ascension, succeeded on Linux */
  UNAME_STATE_REJECTED,  /* Failed even on Linux; do not retry "Linux" */
};

static struct {
  char path[256];
  enum uname_policy_state state;
} uname_policy[UNAME_POLICY_MAX];
static spinlock_t uname_policy_lock = SPINLOCK_INIT;
static int uname_policy_reject_cursor = 0;

/* uname_policy_lock held. */
static int uname_policy_find_locked(const char *path) {
  for (int i = 0; i < UNAME_POLICY_MAX; i++)
    if (uname_policy[i].state != UNAME_STATE_FREE &&
        uname_policy[i].path[0] &&
        strcmp(uname_policy[i].path, path) == 0)
      return i;
  return -1;
}

static enum uname_policy_state uname_policy_get_state(const char *path) {
  if (!path || !path[0]) return UNAME_STATE_FREE;
  spinlock_acquire(&uname_policy_lock);
  int i = uname_policy_find_locked(path);
  enum uname_policy_state st = (i >= 0) ? uname_policy[i].state : UNAME_STATE_FREE;
  spinlock_release(&uname_policy_lock);
  return st;
}

/* uname_policy_lock held. Allocates a slot (evicting REJECTED if full). */
static int uname_policy_alloc_locked(const char *path) {
  int i = uname_policy_find_locked(path);
  if (i >= 0) return i;
  for (int j = 0; j < UNAME_POLICY_MAX; j++) {
    if (uname_policy[j].state == UNAME_STATE_FREE)
      return j;
  }
  for (int n = 0; n < UNAME_POLICY_MAX; n++) {
    int idx = (uname_policy_reject_cursor + n) % UNAME_POLICY_MAX;
    if (uname_policy[idx].state == UNAME_STATE_REJECTED) {
      uname_policy_reject_cursor = (idx + 1) % UNAME_POLICY_MAX;
      return idx;
    }
  }
  return -1;
}

/* Returns true when newly added or promoted to CONFIRMED. */
bool uname_policy_add(const char *path) {
  if (!path || path[0] != '/') return false;
  bool changed = false;
  spinlock_acquire(&uname_policy_lock);
  int i = uname_policy_alloc_locked(path);
  if (i >= 0) {
    if (uname_policy[i].state != UNAME_STATE_CONFIRMED ||
        strcmp(uname_policy[i].path, path) != 0) {
      strncpy(uname_policy[i].path, path, sizeof(uname_policy[i].path) - 1);
      uname_policy[i].path[sizeof(uname_policy[i].path) - 1] = 0;
      uname_policy[i].state = UNAME_STATE_CONFIRMED;
      changed = true;
    }
  }
  spinlock_release(&uname_policy_lock);
  return changed;
}

static bool uname_policy_set_state(const char *path,
                                   enum uname_policy_state expected,
                                   enum uname_policy_state next) {
  if (!path || path[0] != '/') return false;
  bool changed = false;
  spinlock_acquire(&uname_policy_lock);
  int i = uname_policy_find_locked(path);
  if (expected == UNAME_STATE_FREE) {
    if (i < 0) {
      i = uname_policy_alloc_locked(path);
      if (i >= 0) {
        strncpy(uname_policy[i].path, path, sizeof(uname_policy[i].path) - 1);
        uname_policy[i].path[sizeof(uname_policy[i].path) - 1] = 0;
        uname_policy[i].state = next;
        changed = true;
      }
    }
  } else if (i >= 0 && uname_policy[i].state == expected) {
    uname_policy[i].state = next;
    changed = true;
  }
  spinlock_release(&uname_policy_lock);
  return changed;
}

void uname_policy_remove(const char *path) {
  spinlock_acquire(&uname_policy_lock);
  int i = uname_policy_find_locked(path);
  if (i >= 0) {
    uname_policy[i].path[0] = 0;
    uname_policy[i].state = UNAME_STATE_FREE;
  }
  spinlock_release(&uname_policy_lock);
}

/* Write confirmed paths, one per line, into buf; returns bytes used. */
uint32_t uname_policy_dump(char *buf, uint32_t cap) {
  uint32_t n = 0;
  spinlock_acquire(&uname_policy_lock);
  for (int i = 0; i < UNAME_POLICY_MAX; i++) {
    if (uname_policy[i].state != UNAME_STATE_CONFIRMED) continue;
    size_t len = strlen(uname_policy[i].path);
    if (!len || n + len + 1 > cap) continue;
    memcpy(buf + n, uname_policy[i].path, len);
    n += (uint32_t)len;
    buf[n++] = '\n';
  }
  spinlock_release(&uname_policy_lock);
  return n;
}

void uname_policy_on_fork(struct thread *child, const struct thread *parent) {
  if (!child || !parent) return;
  memcpy(child->uname_key, parent->uname_key, sizeof(child->uname_key));
  child->uname_key_script = parent->uname_key_script;
  child->uname_force = parent->uname_force;
  child->uname_force_children = parent->uname_force_children;
  child->uname_trial = (child->tgid == parent->tgid) ? parent->uname_trial : false;
  child->uname_seen_ms = 0;
  child->uname_diag_ms = 0;
  child->uname_group_exit = false;
  child->uname_diag_match = false;
  child->uname_ascension_calls = 0;
  child->uname_post_writes = 0;
}

/* After a successful exec: decide what this image sees. */
void uname_policy_on_exec(struct thread *t) {
  if (!t) return;
  bool inherited = t->uname_force_children; // from the parent or pre-exec image
  enum uname_policy_state st = uname_policy_get_state(t->uname_key);
  bool own = (st == UNAME_STATE_CONFIRMED || st == UNAME_STATE_TRIAL);
  t->uname_force = inherited || own;
  t->uname_force_children = inherited || (own && t->uname_key_script);
  t->uname_trial = !inherited && (st == UNAME_STATE_TRIAL);
  t->uname_seen_ms = 0;
  t->uname_diag_ms = 0;
  t->uname_group_exit = false;
  t->uname_diag_match = false;
  t->uname_ascension_calls = 0;
  t->uname_post_writes = 0;
}

const char *uname_policy_sysname(struct thread *t) {
  extern const char *kernel_boot_cmdline;
  if (kernel_boot_cmdline && strstr(kernel_boot_cmdline, "uname=linux") != NULL)
    return "Linux";
  if (!t) return "Ascension";
  if (t->uname_force) return "Linux";
  /* Remember who saw "Ascension": this process and its ancestors (a script
   * that runs `uname` sees the answer through its child). */
  extern spinlock_t tid_lock;
  uint64_t now = lapic_timer_get_ms();
  spinlock_acquire(&tid_lock);
  struct thread *p = t;
  for (int depth = 0; p && depth < 8; depth++, p = p->parent) {
    p->uname_seen_ms = now;
    if (p->uname_ascension_calls < 0xFFFF)
      p->uname_ascension_calls++;
  }
  spinlock_release(&tid_lock);
  return "Ascension";
}

static char uname_ascii_lower(char c) {
  return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static bool uname_contains_ci(const char *hay, size_t hay_len, const char *needle) {
  size_t nlen = strlen(needle);
  if (!nlen || hay_len < nlen) return false;
  for (size_t i = 0; i <= hay_len - nlen; i++) {
    size_t j = 0;
    while (j < nlen && uname_ascii_lower(hay[i + j]) == needle[j])
      j++;
    if (j == nlen) return true;
  }
  return false;
}

static bool uname_diag_is_match(const char *buf, size_t len, int fd, const char *comm) {
  if (!buf || !len) return false;
  if (comm && strcmp(comm, "uname") == 0) return false;
  size_t n = len < 4096 ? len : 4096;

  static const char *const strong_phrases[] = {
      "unsupported os",
      "unsupported operating system",
      "unsupported platform",
      "unsupported system",
      "unsupported kernel",
      "unknown os",
      "unknown operating system",
      "unknown platform",
      "unknown system",
      "unrecognized os",
      "unrecognized operating system",
      "unrecognized system",
      "requires linux",
      "only supported on linux",
      "linux only",
      "expected linux",
      "incompatible os",
      "invalid os",
      "not supported on",
      "cannot run on",
  };
  for (size_t i = 0; i < sizeof(strong_phrases) / sizeof(strong_phrases[0]); i++) {
    if (uname_contains_ci(buf, n, strong_phrases[i]))
      return true;
  }

  /* "Ascension" in an error/OS context (skip bare "Ascension\n" on stdout). */
  if ((fd == 2 || n > 12) && uname_contains_ci(buf, n, "ascension")) {
    static const char *const ctx_words[] = {
        "error", "unsupport", "unknown", "invalid", "fail",
        "not ", "cannot", "can't", "only", "linux",
        "os", "system", "platform", "kernel", "uname",
    };
    for (size_t i = 0; i < sizeof(ctx_words) / sizeof(ctx_words[0]); i++) {
      if (uname_contains_ci(buf, n, ctx_words[i]))
        return true;
    }
  }
  return false;
}

void uname_policy_on_write(struct thread *t, int fd, const char *buf, size_t len) {
  if (!uname_policy_watch_write(t))
    return;
  if (fd != 1 && fd != 2)
    return;
  if (t->uname_trial) {
    /* A trial process already sees "Linux"; a diagnostic now means Linux
     * did not help.  Keep it on this process (exit_group gathers it). */
    if (uname_diag_is_match(buf, len, fd, t->comm)) {
      t->uname_diag_match = true;
      t->uname_diag_ms = lapic_timer_get_ms();
    }
    return;
  }
  if (uname_diag_is_match(buf, len, fd, t->comm)) {
    extern spinlock_t tid_lock;
    spinlock_acquire(&tid_lock);
    uint64_t now = lapic_timer_get_ms();
    struct thread *p = t;
    for (int depth = 0; p && depth < 8; depth++, p = p->parent) {
      p->uname_diag_match = true;
      p->uname_diag_ms = now;
    }
    spinlock_release(&tid_lock);
  } else if (fd == 2 && len > 0) {
    t->uname_post_writes++;
  }
}

/* exit_group() runs process_do_exit() only on the calling thread; siblings
 * are marked dead and reaped without it.  The thread that saw "Ascension" and
 * printed the diagnostic is often not the one that exits: HotSpot's
 * System.exit() ends the process from the VM Thread, while uname() and the
 * crash report ran on the main thread.  Fold the whole group's evidence into
 * the exiting thread before the siblings disappear. */
void uname_policy_gather_group(struct thread *t) {
  if (!t) return;
  extern spinlock_t tid_lock;
  extern struct thread *global_thread_list;
  spinlock_acquire(&tid_lock);
  for (struct thread *s = global_thread_list; s; s = s->global_next) {
    if (s == t || s->tgid != t->tgid || s->is_idle)
      continue;
    if (s->uname_seen_ms > t->uname_seen_ms)
      t->uname_seen_ms = s->uname_seen_ms;
    if (s->uname_diag_ms > t->uname_diag_ms)
      t->uname_diag_ms = s->uname_diag_ms;
    t->uname_diag_match |= s->uname_diag_match;
    t->uname_trial |= s->uname_trial;
    uint32_t calls = (uint32_t)t->uname_ascension_calls + s->uname_ascension_calls;
    t->uname_ascension_calls = calls > 0xFFFF ? 0xFFFF : (uint16_t)calls;
    t->uname_post_writes += s->uname_post_writes;
  }
  t->uname_group_exit = true;
  spinlock_release(&tid_lock);
}

static bool uname_is_external_signal(uint8_t sig) {
  return sig == SIGHUP || sig == SIGINT || sig == SIGQUIT ||
         sig == SIGKILL || sig == SIGPIPE || sig == SIGTERM;
}

/* Called from process_do_exit() for both normal exits and signal deaths. */
void uname_policy_on_exit(struct thread *t, uint64_t status) {
  if (!t || !t->uname_key[0])
    return;

  uint8_t sig = t->termination_signal;
  if (!sig && status > 128 && status <= 128 + 64)
    sig = (uint8_t)(status - 128);

  bool external_stop = (sig != 0) && uname_is_external_signal(sig);
  bool failed = (status != 0 || sig != 0) && !external_stop;

  /* Verify provisional "Linux" trial verdicts. */
  if (t->uname_trial) {
    /* A worker thread exiting cleanly should not confirm the whole process. */
    if (!failed && t->tid != t->tgid && !t->uname_group_exit)
      return;
    if (!failed) {
      if (uname_policy_set_state(t->uname_key, UNAME_STATE_TRIAL,
                                 UNAME_STATE_CONFIRMED)) {
        kprintf("%s", ("[UNAME] "));
        kprintf("%s", (t->uname_key));
        kprintf("%s", (" succeeded with Linux; confirmed\n"));
      }
    } else if (t->uname_diag_match) {
      if (uname_policy_set_state(t->uname_key, UNAME_STATE_TRIAL,
                                 UNAME_STATE_REJECTED)) {
        kprintf("%s", ("[UNAME] "));
        kprintf("%s", (t->uname_key));
        kprintf("%s", (" still reported an OS problem with Linux; reverting to Ascension\n"));
      }
    } else {
      /* Failing for an unrelated reason (a game hitting GL_OUT_OF_MEMORY
       * minutes in) says nothing about the OS name: keep trialling Linux. */
      kprintf("%s", ("[UNAME] "));
      kprintf("%s", (t->uname_key));
      kprintf("%s", (" failed with Linux but without an OS diagnostic; trial kept\n"));
    }
    return;
  }

  /* Detection on "Ascension" processes. */
  if (t->uname_force || !t->uname_seen_ms || !failed)
    return;

  uint64_t now = lapic_timer_get_ms();
  uint64_t elapsed = now - t->uname_seen_ms;
  /* A JVM asks uname() once at startup and may only reach the code that
   * rejects os.name much later, so time a diagnostic from when it was
   * printed, not from the uname() call. */
  bool causal_diag = t->uname_diag_match && t->uname_diag_ms &&
                     (now - t->uname_diag_ms <= UNAME_DIAG_WINDOW_MS);
  bool causal_silent = !t->uname_diag_match &&
                       t->uname_post_writes == 0 &&
                       (elapsed <= UNAME_SILENT_WINDOW_MS) &&
                       (t->uname_ascension_calls >= 2 || sig == SIGABRT ||
                        t->last_error_code == 0);
  if (!causal_diag && !causal_silent)
    return;

  if (uname_policy_set_state(t->uname_key, UNAME_STATE_FREE, UNAME_STATE_TRIAL)) {
    kprintf("%s", ("[UNAME] "));
    kprintf("%s", (t->uname_key));
    kprintf("%s", (causal_diag ? " failed with OS/uname diagnostic after Ascension; "
                          : " aborted/exited immediately after Ascension; "));
    kprintf("%s", ("will trial Linux on next launch\n"));
  }
}
