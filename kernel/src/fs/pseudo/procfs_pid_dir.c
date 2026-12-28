#include "procfs_pid_internal.h"

struct dirent *procfs_pid_ns_readdir(vfs_node_t *node, uint64_t index) {
  if (!procfs_pid_visible(node->impl)) return NULL;
  struct dirent *d = vfs_readdir_buffer();
  memset(d, 0, sizeof(*d));

  if (index == 0) {
    strcpy(d->name, ".");
    d->ino = node->inode;
    d->d_type = DT_DIR;
    return d;
  }
  if (index == 1) {
    strcpy(d->name, "..");
    d->ino = node->inode;
    d->d_type = DT_DIR;
    return d;
  }

  uint32_t i = index - 2;
  if (i >= PROCFS_NS_ENTRY_COUNT)
    return NULL;
  strncpy(d->name, procfs_ns_entries[i].name, sizeof(d->name) - 1);
  d->ino = procfs_ns_entries[i].inode;
  if (strcmp(procfs_ns_entries[i].name, "uts") == 0 ||
      strcmp(procfs_ns_entries[i].name, "ipc") == 0 || strcmp(procfs_ns_entries[i].name, "pid") == 0 || strcmp(procfs_ns_entries[i].name, "net") == 0 || strcmp(procfs_ns_entries[i].name, "mnt") == 0) {
    struct sched_thread_snapshot snapshot;
    if (!sched_get_thread_snapshot(node->impl, &snapshot)) return NULL;
    d->ino = strcmp(procfs_ns_entries[i].name, "uts") == 0 ? snapshot.uts_namespace_id :
             strcmp(procfs_ns_entries[i].name, "ipc") == 0 ? snapshot.ipc_namespace_id : strcmp(procfs_ns_entries[i].name, "pid") == 0 ? snapshot.pid_namespace_id : strcmp(procfs_ns_entries[i].name, "net") == 0 ? snapshot.net_namespace_id : snapshot.mount_namespace_id;
  }
  d->d_type = DT_REG;
  return d;
}

// Synthesise a /proc/<pid>/ directory node on demand

typedef struct procfs_pid_cache_entry {
  uint32_t pid;
  vfs_node_t *dir;
  struct procfs_pid_cache_entry *next;
} procfs_pid_cache_entry_t;

static procfs_pid_cache_entry_t *procfs_pid_cache;
static spinlock_t procfs_pid_cache_lock = SPINLOCK_INIT;

/* Linux owns the writable /proc/<pid> files (comm, setgroups, uid_map,
 * gid_map) by the task's effective ids, so a non-root process can write its
 * own. The pid dir is cached across exec and setuid transitions, so refresh
 * the owner on each lookup. The user-namespace handlers do their own
 * permission checks, so the owner does not widen access. */
static void procfs_pid_owner_refresh(vfs_node_t *node, uint32_t pid) {
  struct sched_thread_snapshot snap;
  if (!sched_get_thread_snapshot(pid, &snap)) return;
  node->uid = snap.euid;
  node->gid = snap.egid;
}

/* Dynamic PID trees own one reference to every contained node. Unlike the
 * normal persistent ramfs nodes, lookups need a separate caller reference. */
static vfs_node_t *procfs_pid_ramfs_finddir(vfs_node_t *node, char *name) {
  if (!node || (__atomic_load_n(&node->flags, __ATOMIC_ACQUIRE) & FS_DELETED))
    return NULL;
  if (!procfs_pid_visible(node->impl)) return NULL;
  if (!node->device)
    return NULL;
  if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
    vfs_open(node);
    return node;
  }

  ramfs_dir_t *dir = (ramfs_dir_t *)node->device;
  for (child_node_t *child = dir->children; child; child = child->next) {
    if (strcmp(child->node->name, name) == 0) {
      if (strcmp(name, "comm") == 0 || strcmp(name, "setgroups") == 0 ||
          strcmp(name, "uid_map") == 0 || strcmp(name, "gid_map") == 0 ||
          strcmp(name, "oom_score_adj") == 0)
        procfs_pid_owner_refresh(child->node, node->impl);
      vfs_open(child->node);
      return child->node;
    }
  }
  return NULL;
}

static void procfs_pid_dir_close(vfs_node_t *node) {
  ramfs_dir_t *dir = (ramfs_dir_t *)node->device;
  if (!dir)
    return;

  node->device = NULL;
  child_node_t *child = dir->children;
  while (child) {
    child_node_t *next = child->next;
    vfs_close(child->node);
    kfree(child);
    child = next;
  }
  vfs_dirindex_destroy(dir);
  kfree(dir);
}

int procfs_pid_exe_readlink(vfs_node_t *node, char *buf, uint32_t size) {
  if (!procfs_pid_visible(node->impl)) return -2;
  uint32_t pid = node->impl;
  struct sched_thread_snapshot snapshot;
  if (!sched_get_thread_snapshot(pid, &snapshot))
    return -2; // ENOENT
  const char *target = snapshot.exe_path[0] ? snapshot.exe_path : "/init";
  uint32_t len = (uint32_t)strlen(target);
  if (len > size)
    len = size;
  memcpy(buf, target, len);
  return (int)len;
}

int procfs_pid_cwd_readlink(vfs_node_t *node, char *buf, uint32_t size) {
  if (!procfs_pid_visible(node->impl)) return -2;
  uint32_t pid = node->impl;
  struct sched_thread_snapshot snapshot;
  if (!sched_get_thread_snapshot(pid, &snapshot))
    return -2; // ENOENT
  const char *target = snapshot.cwd_path[0] ? snapshot.cwd_path : "/";
  uint32_t len = (uint32_t)strlen(target);
  if (len > size)
    len = size;
  memcpy(buf, target, len);
  return (int)len;
}

// root symlink — /proc/<pid>/root. AvoryOS has a single global root
// (chroot confinement is unimplemented and returns EPERM), so the target
// is always "/". Needed by pipewire (peer-root checks via /proc/<pid>/root),
// containers, and anything resolving fds across processes.
int procfs_pid_root_readlink(vfs_node_t *node, char *buf, uint32_t size) {
  if (!procfs_pid_visible(node->impl)) return -2;
  uint32_t pid = node->impl;
  struct sched_thread_snapshot snapshot;
  if (!sched_get_thread_snapshot(pid, &snapshot))
    return -2; // ENOENT
  if (size < 1)
    return 0;
  buf[0] = '/';
  return 1;
}

/* At most 4 mountinfo notifications per 1000ms window (t=0, 0, 350, 700),
 * staying strictly below systemd's 5/sec mount-monitor-dispatch rate limit
 * while keeping isolated mounts and mount+umount pairs at 0ms latency. */
#define MOUNTINFO_NOTIFY_BURST 2u
#define MOUNTINFO_COALESCE_MS 350ULL

struct procfs_mountinfo_file {
  struct list_head link;
  vfs_node_t *node;
  uint32_t namespace_id;
  uint32_t changed;
  uint32_t tokens;
  bool pending;
  uint64_t last_refill_ms;
  uint64_t due_ms;
};

static spinlock_t procfs_mountinfo_lock = SPINLOCK_INIT;
static struct list_head procfs_mountinfo_files = {
    .next = &procfs_mountinfo_files,
    .prev = &procfs_mountinfo_files,
};
static struct thread *procfs_mountinfo_worker_thread;
static volatile uint32_t procfs_mountinfo_worker_state; /* 0=uninit, 1=starting, 2=ready */

static void procfs_mountinfo_refill(struct procfs_mountinfo_file *file,
                                    uint64_t now) {
  if (file->tokens < MOUNTINFO_NOTIFY_BURST && now >= file->last_refill_ms) {
    uint64_t added = (now - file->last_refill_ms) / MOUNTINFO_COALESCE_MS;
    if (added > 0) {
      if (added >= MOUNTINFO_NOTIFY_BURST - file->tokens) {
        file->tokens = MOUNTINFO_NOTIFY_BURST;
        file->last_refill_ms = now;
      } else {
        file->tokens += (uint32_t)added;
        file->last_refill_ms += added * MOUNTINFO_COALESCE_MS;
      }
    }
  }
}

static void procfs_mountinfo_deliver_locked(struct procfs_mountinfo_file *file,
                                            uint64_t now) {
  if (file->tokens == MOUNTINFO_NOTIFY_BURST)
    file->last_refill_ms = now;
  file->tokens--;
  file->pending = false;
  file->due_ms = 0;
  __atomic_store_n(&file->changed, 1, __ATOMIC_RELEASE);
  epoll_notify_event(file->node, POLLPRI | POLLERR);
}

static void procfs_mountinfo_worker(void) {
  struct thread *self = sched_get_current();
  strcpy(self->comm, "mountinfo");

  for (;;) {
    uint64_t now = lapic_timer_get_ticks();
    uint64_t next_due = 0;

    spinlock_acquire(&procfs_mountinfo_lock);
    struct list_head *pos;
    list_for_each(pos, &procfs_mountinfo_files) {
      struct procfs_mountinfo_file *file =
          list_entry(pos, struct procfs_mountinfo_file, link);
      if (!file->pending)
        continue;
      procfs_mountinfo_refill(file, now);
      if (file->tokens > 0) {
        procfs_mountinfo_deliver_locked(file, now);
      } else {
        uint64_t due = file->last_refill_ms + MOUNTINFO_COALESCE_MS;
        file->due_ms = due;
        if (next_due == 0 || due < next_due)
          next_due = due;
      }
    }
    if (next_due == 0) {
      self->wakeup_ticks = 0;
      __atomic_store_n(&self->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
    } else {
      sched_prepare_sleep(self, next_due);
    }
    spinlock_release(&procfs_mountinfo_lock);

    sched_yield();
  }
}

static bool procfs_mountinfo_kick_worker(void) {
  uint32_t state =
      __atomic_load_n(&procfs_mountinfo_worker_state, __ATOMIC_ACQUIRE);
  if (state == 2) {
    struct thread *worker =
        __atomic_load_n(&procfs_mountinfo_worker_thread, __ATOMIC_ACQUIRE);
    if (worker)
      sched_wakeup(worker);
    return true;
  }
  if (state == 0) {
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(&procfs_mountinfo_worker_state, &expected,
                                    1, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE)) {
      struct thread *worker =
          sched_create_kernel_thread(procfs_mountinfo_worker, NULL, false);
      if (!worker) {
        __atomic_store_n(&procfs_mountinfo_worker_state, 0, __ATOMIC_RELEASE);
        return false;
      }
      __atomic_store_n(&procfs_mountinfo_worker_thread, worker,
                       __ATOMIC_RELEASE);
      __atomic_store_n(&procfs_mountinfo_worker_state, 2, __ATOMIC_RELEASE);
      sched_enqueue_thread(worker, NULL);
      return true;
    }
  }
  return true;
}

static int procfs_pid_mountinfo_poll(vfs_node_t *node, int events) {
  struct procfs_mountinfo_file *file = node->device;
  int revents = POLLIN;

  /* Acknowledge on poll: GLib monitors this fd and reads the table through
   * separate opens. Leaving the event asserted makes its main loop spin. */
  if (__atomic_exchange_n(&file->changed, 0, __ATOMIC_ACQ_REL))
    revents |= POLLPRI | POLLERR;
  return revents & (events | POLLERR);
}

static void procfs_pid_mountinfo_close(vfs_node_t *node) {
  struct procfs_mountinfo_file *file = node->device;
  spinlock_acquire(&procfs_mountinfo_lock);
  list_del(&file->link);
  spinlock_release(&procfs_mountinfo_lock);
  kfree(file);
}

vfs_node_t *procfs_pid_mountinfo_open(vfs_node_t *metadata) {
  vfs_node_t *node = kmalloc(sizeof(*node));
  if (!node)
    return NULL;
  struct procfs_mountinfo_file *file = kmalloc(sizeof(*file));
  if (!file) {
    kfree(node);
    return NULL;
  }

  procfs_node_init(node);
  strcpy(node->name, metadata->name);
  node->flags = FS_FILE | FS_POLL_NOTIFY_EDGES | FS_POLL_NOTIFIES;
  node->mask = metadata->mask;
  node->uid = metadata->uid;
  node->gid = metadata->gid;
  node->inode = metadata->inode;
  node->impl = metadata->impl;
  node->length = metadata->length;
  node->read = metadata->read;
  node->poll = procfs_pid_mountinfo_poll;
  node->close = procfs_pid_mountinfo_close;
  node->device = file;
  file->node = node;
  file->changed = 0;
  file->tokens = MOUNTINFO_NOTIFY_BURST;
  file->pending = false;
  file->last_refill_ms = lapic_timer_get_ticks();
  file->due_ms = 0;
  /* Like Linux, the file watches the namespace its task is in at open. */
  struct sched_thread_snapshot snapshot;
  file->namespace_id =
      metadata->impl && sched_get_thread_snapshot(metadata->impl, &snapshot)
          ? snapshot.mount_namespace_id
          : vfs_namespace_id(sched_get_current());

  spinlock_acquire(&procfs_mountinfo_lock);
  list_add_tail(&file->link, &procfs_mountinfo_files);
  spinlock_release(&procfs_mountinfo_lock);
  return node;
}

/* Only watchers of the namespace that changed are told, and bursts of mount
 * events in the same namespace are coalesced to stay under systemd's 5/sec
 * mount-monitor-dispatch rate limit. Early-boot units with ImportCredential=
 * mount and unmount /run/credentials/<unit> in the initial namespace; letting
 * every event wake PID 1 immediately exhausted its budget and stalled
 * local-fs.target for the rest of the second. */
void procfs_notify_mountinfo(uint32_t namespace_id) {
  uint64_t now = lapic_timer_get_ticks();
  bool need_worker = false;

  spinlock_acquire(&procfs_mountinfo_lock);
  struct list_head *pos;
  list_for_each(pos, &procfs_mountinfo_files) {
    struct procfs_mountinfo_file *file =
        list_entry(pos, struct procfs_mountinfo_file, link);
    if (file->namespace_id != namespace_id)
      continue;
    procfs_mountinfo_refill(file, now);
    if (file->tokens > 0) {
      procfs_mountinfo_deliver_locked(file, now);
    } else {
      file->pending = true;
      file->due_ms = file->last_refill_ms + MOUNTINFO_COALESCE_MS;
      need_worker = true;
    }
  }
  spinlock_release(&procfs_mountinfo_lock);

  if (need_worker && !procfs_mountinfo_kick_worker()) {
    /* OOM fallback: flush pending notifications immediately rather than drop. */
    spinlock_acquire(&procfs_mountinfo_lock);
    list_for_each(pos, &procfs_mountinfo_files) {
      struct procfs_mountinfo_file *file =
          list_entry(pos, struct procfs_mountinfo_file, link);
      if (file->namespace_id != namespace_id || !file->pending)
        continue;
      file->pending = false;
      __atomic_store_n(&file->changed, 1, __ATOMIC_RELEASE);
      epoll_notify_event(file->node, POLLPRI | POLLERR);
    }
    spinlock_release(&procfs_mountinfo_lock);
  }
}

/* /proc/<pid>/mountinfo — libmount's kernel monitor opens _PATH_PROC_MOUNTINFO
 * (/proc/self/mountinfo). Without it open() fails with ENOENT and every KDE
 * Solid / systemsettings mount query takes untested error paths. Emit minimal
 * mountinfo-format lines from the same table as /proc/mounts. */
uint32_t procfs_pid_mountinfo_read(vfs_node_t *node, uint32_t offset,
                                          uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_visible(node->impl)) return 0;
  int count;
  vfs_mount_info_t *mounts = procfs_mount_snapshot(node->impl, &count);
  if (!mounts)
    return 0;
  const size_t cap = procfs_mount_buffer_size(count);
  char *buf = kmalloc_fallback(cap);
  if (!buf) {
    kfree(mounts);
    return 0;
  }
  size_t pos = 0;

  for (int i = 0; i < count && pos < cap - 256; i++) {
    const char *mnt = mounts[i].mountpoint[0] ? mounts[i].mountpoint : "/";
    const char *rawdev = mounts[i].dev_name[0] ? mounts[i].dev_name : "none";
    const char *fst = mounts[i].fs_type[0] ? mounts[i].fs_type : "auto";
    const char *root = "/";
    /* Source must be the /dev/ path UDisks advertises ("/dev/nvme0n1p1"),
     * not the bare kernel name, or Solid's libmount string match
     * (mnt_fs_get_srcpath == Device) fails and the volume gets no
     * MountPoints. Devno must be the real block major:minor for the same
     * reason; pseudo filesystems keep 0:N like Linux. */
    char srcbuf[80];
    const char *dev = procfs_mount_src(rawdev, srcbuf, sizeof(srcbuf));
    uint32_t major = 0, minor = mounts[i].anonymous_minor;
    if (!minor) minor = (uint32_t)(i + 1);
    struct block_device *bd = NULL;
    if (rawdev[0] != '/' && strcmp(rawdev, "none") != 0)
      bd = block_get_by_name(rawdev);
    if (bd) {
      /* procfs_mount_src already rewrote dev to /dev/<name> when bd exists. */
      major = bd->linux_major;
      minor = bd->linux_minor;
      block_put(bd);
    }
    /* id parent major:minor root mountpoint opts optional - fstype src super */
    char options[80]; procfs_mount_options(mounts[i].flags, options);
    int w = snprintf(buf + pos, cap - pos,
        "%llu %llu %u:%u %s %s %s - %s %s %s%s\n",
        (unsigned long long)mounts[i].mount_id,
        (unsigned long long)mounts[i].parent_id, major, minor, root, mnt, options, fst, dev,
        mounts[i].flags & 1 ? "ro" : "rw", mounts[i].fs_opts);
    if (w < 0 || (size_t)w >= cap - pos)
      break;
    pos += (size_t)w;
  }

  if (count == 0 && pos < cap - 128) {
    int w = snprintf(buf + pos, cap - pos,
                     "1 1 0:1 / / rw,relatime - ext4 none rw\n");
    if (w > 0 && (size_t)w < cap - pos)
      pos += (size_t)w;
  }

  kfree(mounts);
  if (offset >= (uint32_t)pos) {
    kfree(buf);
    return 0;
  }
  if (offset + size > (uint32_t)pos)
    size = (uint32_t)pos - offset;
  memcpy(buffer, buf + offset, size);
  kfree(buf);
  return size;
}

/* /proc/<pid>/mountstats — Linux exposes this alongside mountinfo; tools
 * that poll per-mount I/O (nfsiostat-style monitors, some Qt storage
 * probes) open it unconditionally and fall into error paths on ENOENT.
 * Emit the standard "device ... mounted on ... with fstype ..." line per
 * mount so parsers see a Linux-shaped file. Usage numbers come from
 * statfs; this file stays strictly compatible. */
uint32_t procfs_pid_mountstats_read(vfs_node_t *node, uint32_t offset,
                                           uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_visible(node->impl)) return 0;
  int count;
  vfs_mount_info_t *mounts = procfs_mount_snapshot(node->impl, &count);
  if (!mounts)
    return 0;
  const size_t cap = procfs_mount_buffer_size(count);
  char *buf = kmalloc_fallback(cap);
  if (!buf) {
    kfree(mounts);
    return 0;
  }
  size_t pos = 0;

  for (int i = 0; i < count && pos < cap - 256; i++) {
    const char *mnt = mounts[i].mountpoint[0] ? mounts[i].mountpoint : "/";
    const char *fst = mounts[i].fs_type[0] ? mounts[i].fs_type : "auto";
    const char *rawsrc =
        mounts[i].dev_name[0] ? mounts[i].dev_name : "none";
    char srcbuf[80];
    const char *src = procfs_mount_src(rawsrc, srcbuf, sizeof(srcbuf));
    int w = snprintf(buf + pos, cap - pos,
        "device %s mounted on %s with fstype %s\n",
        src, mnt, fst);
    if (w < 0 || (size_t)w >= cap - pos)
      break;
    pos += (size_t)w;
  }

  if (count == 0 && pos < cap - 64) {
    int w = snprintf(buf + pos, cap - pos,
                     "device none mounted on / with fstype ext4\n");
    if (w > 0 && (size_t)w < cap - pos)
      pos += (size_t)w;
  }

  kfree(mounts);
  if (offset >= (uint32_t)pos) {
    kfree(buf);
    return 0;
  }
  if (offset + size > (uint32_t)pos)
    size = (uint32_t)pos - offset;
  memcpy(buffer, buf + offset, size);
  kfree(buf);
  return size;
}

int procfs_thread_self_readlink(vfs_node_t *node, char *buf, uint32_t size) {
  (void)node;
  struct thread *t = sched_get_current();
  if (!t)
    return -1;
  char link_str[32];
  uint32_t tgid = pid_namespace_visible(t, t->tgid ? t->tgid : t->tid);
  snprintf(link_str, sizeof(link_str), "%u/task/%u", tgid, pid_namespace_tid(t, t));
  uint32_t len = (uint32_t)strlen(link_str);
  if (len > size)
    len = size;
  memcpy(buf, link_str, len);
  return (int)len;
}

void procfs_make_pid_ramfs_ephemeral(vfs_node_t *dir) {
  /* ramfs_mount_on() defaults to persistent nodes. The proc cache owns these
   * instead, while open paths/FDs may keep them alive past cache removal. */
  dir->flags &= ~FS_PERSISTENT;
  dir->finddir = procfs_pid_ramfs_finddir;
  dir->close = procfs_pid_dir_close;
}

/* Linux's task directory has two base links plus one per live thread.
 * Chromium uses this count to check that sandbox setup is single-threaded.
 * Both lookup and readdir must stay live even through an already-open fd. */
uint32_t procfs_task_nlink(vfs_node_t *node) {
  return 2 + sched_get_group_threads(node->impl, 0, NULL);
}

struct dirent *procfs_task_readdir(vfs_node_t *node, uint64_t index) {
  struct dirent *dent = vfs_readdir_buffer();
  memset(dent, 0, sizeof(*dent));
  dent->d_type = DT_DIR;
  if (index < 2) {
    strcpy(dent->name, index ? ".." : ".");
    dent->ino = node->inode;
  } else {
    uint32_t tid;
    sched_get_group_threads(node->impl, index - 2, &tid);
    if (!tid) return NULL;
    snprintf(dent->name, sizeof(dent->name), "%u", pid_namespace_visible(sched_get_current(), tid));
    dent->ino = 0x10000 + tid;
  }
  return dent;
}

static const struct {
  const char *name;
  uint16_t mask;
  uint32_t length;
  read_type_t read;
  write_type_t write;
  bool refresh_owner;
} procfs_task_tid_entries[] = {
    {"statm", 0444, 64, procfs_pid_statm_read, NULL, false},
    {"stat", 0444, 128, procfs_tid_stat_read, NULL, false},
    {"status", 0444, 768, procfs_pid_status_read, NULL, false},
    {"comm", 0644, 16, procfs_pid_comm_read, procfs_pid_comm_write, true},
    {"syscall", 0444, 256, procfs_pid_syscall_read, NULL, false},
    {"pollhist", 0444, 2048, procfs_pid_pollhist_read, NULL, false},
};

#define PROCFS_TASK_TID_ENTRY_COUNT \
  (sizeof(procfs_task_tid_entries) / sizeof(procfs_task_tid_entries[0]))

static struct dirent *procfs_task_tid_readdir(vfs_node_t *node, uint64_t index) {
  if (!procfs_pid_visible(node->impl))
    return NULL;
  struct dirent *dent = vfs_readdir_buffer();
  memset(dent, 0, sizeof(*dent));
  if (index < 2) {
    strcpy(dent->name, index ? ".." : ".");
    dent->ino = node->inode;
    dent->d_type = DT_DIR;
    return dent;
  }
  uint64_t entry_idx = index - 2;
  if (entry_idx >= PROCFS_TASK_TID_ENTRY_COUNT)
    return NULL;
  strcpy(dent->name, procfs_task_tid_entries[entry_idx].name);
  dent->ino = 0x30000 + node->impl * 16 + (uint32_t)entry_idx;
  dent->d_type = DT_REG;
  return dent;
}

static vfs_node_t *procfs_task_tid_finddir(vfs_node_t *node, char *name) {
  if (!procfs_pid_visible(node->impl))
    return NULL;
  if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
    vfs_open(node);
    return node;
  }
  for (uint32_t i = 0; i < PROCFS_TASK_TID_ENTRY_COUNT; i++) {
    if (strcmp(name, procfs_task_tid_entries[i].name) != 0)
      continue;
    vfs_node_t *child = kmalloc(sizeof(*child));
    if (!child)
      return NULL;
    procfs_node_init(child);
    strcpy(child->name, procfs_task_tid_entries[i].name);
    child->flags = FS_FILE;
    child->mask = procfs_task_tid_entries[i].mask;
    child->impl = node->impl;
    child->inode = 0x30000 + node->impl * 16 + i;
    child->length = procfs_task_tid_entries[i].length;
    child->read = procfs_task_tid_entries[i].read;
    child->write = procfs_task_tid_entries[i].write;
    if (procfs_task_tid_entries[i].refresh_owner)
      procfs_pid_owner_refresh(child, node->impl);
    return child;
  }
  return NULL;
}

vfs_node_t *procfs_task_finddir(vfs_node_t *node, char *name) {
  uint32_t tid = pid_namespace_global(sched_get_current(), str_to_pid(name));
  struct sched_thread_snapshot snap;
  if (!tid || !sched_get_thread_snapshot(tid, &snap) ||
      (snap.tgid ? snap.tgid : snap.tid) != node->impl ||
      snap.state == THREAD_DEAD || snap.state == THREAD_ZOMBIE)
    return NULL;

  vfs_node_t *dir = kmalloc(sizeof(*dir));
  if (!dir) return NULL;
  procfs_node_init(dir);
  snprintf(dir->name, sizeof(dir->name), "%u", tid);
  dir->flags = FS_DIRECTORY | FS_DENTRY_NOCACHE;
  dir->mask = 0555;
  dir->inode = 0x10000 + tid;
  dir->impl = tid;
  dir->readdir = procfs_task_tid_readdir;
  dir->finddir = procfs_task_tid_finddir;
  /* top -H / ps -L read a thread's user from this directory's owner and its
   * VIRT/RES from statm; without them every thread showed as root with 0. */
  procfs_pid_owner_refresh(dir, tid);
  return dir;
}

vfs_node_t *procfs_get_pid_dir(uint32_t pid) {
  spinlock_acquire(&procfs_pid_cache_lock);
  for (procfs_pid_cache_entry_t *e = procfs_pid_cache; e; e = e->next) {
    if (e->pid == pid) {
      vfs_node_t *dir = e->dir;
      vfs_open(dir);
      spinlock_release(&procfs_pid_cache_lock);
      procfs_pid_owner_refresh(dir, pid);
      return dir;
    }
  }
  spinlock_release(&procfs_pid_cache_lock);

  vfs_node_t *new_dir = make_pid_dir(pid);
  if (!new_dir)
    return NULL;
  procfs_pid_cache_entry_t *new_entry =
      kmalloc(sizeof(procfs_pid_cache_entry_t));
  if (!new_entry) {
    vfs_close(new_dir);
    return NULL;
  }

  spinlock_acquire(&procfs_pid_cache_lock);
  /* Another CPU may have populated this PID while allocations were made. */
  for (procfs_pid_cache_entry_t *e = procfs_pid_cache; e; e = e->next) {
    if (e->pid == pid) {
      vfs_node_t *dir = e->dir;
      vfs_open(dir);
      spinlock_release(&procfs_pid_cache_lock);
      vfs_close(new_dir);
      kfree(new_entry);
      procfs_pid_owner_refresh(dir, pid);
      return dir;
    }
  }
  new_entry->pid = pid;
  new_entry->dir = new_dir;
  new_entry->next = procfs_pid_cache;
  procfs_pid_cache = new_entry;
  vfs_open(new_dir); /* reference returned to the path walker */
  spinlock_release(&procfs_pid_cache_lock);
  procfs_pid_owner_refresh(new_dir, pid);
  return new_dir;
}

/* Children pinned their parent dir during path lookup (vfs_node_set_parent).
 * Drop those back-links after marking dir FS_DELETED so the cache drop frees
 * the tree once open references close. */
static void procfs_pid_drop_parent_links(vfs_node_t *dir) {
  ramfs_dir_t *rdir = (ramfs_dir_t *)dir->device;
  if (!rdir)
    return;
  for (child_node_t *child = rdir->children; child; child = child->next)
    vfs_node_release_parent(child->node);
}

void procfs_release_pid_dir(uint32_t pid) {
  procfs_pid_cache_entry_t *victim = NULL;

  spinlock_acquire(&procfs_pid_cache_lock);
  procfs_pid_cache_entry_t **link = &procfs_pid_cache;
  while (*link) {
    if ((*link)->pid == pid) {
      victim = *link;
      *link = victim->next;
      break;
    }
    link = &(*link)->next;
  }
  spinlock_release(&procfs_pid_cache_lock);

  if (victim) {
    /* Mark deleted before breaking child->parent links so concurrent lookups
     * cannot re-pin this retired tree. Open paths and descriptors keep the
     * tree alive until their final vfs_close(). */
    __atomic_or_fetch(&victim->dir->flags, FS_DELETED, __ATOMIC_RELEASE);
    procfs_pid_drop_parent_links(victim->dir);
    vfs_close(victim->dir);
    kfree(victim);
  }
}
