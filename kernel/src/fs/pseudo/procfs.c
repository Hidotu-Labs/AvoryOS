#include "procfs_internal.h"

static int procfs_statfs(vfs_node_t *node, struct statfs_buf *buf) {
  (void)node;
  if (!buf)
    return -1;
  memset(buf, 0, sizeof(*buf));
  buf->f_type = PROC_SUPER_MAGIC;
  buf->f_bsize = 4096;
  buf->f_blocks = 0;
  buf->f_bfree = 0;
  buf->f_bavail = 0;
  buf->f_files = 0;
  buf->f_ffree = 0;
  buf->f_fsid[0] = 0;
  buf->f_fsid[1] = 0;
  buf->f_namelen = 255;
  buf->f_frsize = 4096;
  buf->f_flags = 0;
  return 0;
}

/* proc files have no backing store. Linux accepts O_TRUNC on them (sysctl
 * tunables such as /proc/sys/vm/ksm_run are written with `echo x > file`, which
 * opens with O_TRUNC), so truncating to zero is a successful no-op. Other sizes
 * are refused as before. */
static int procfs_truncate(vfs_node_t *node, uint32_t size) {
  (void)node;
  return size == 0 ? 0 : -1;
}

/* Process trees are created on demand without being grafted under the proc
 * root. Set the filesystem handler before ramfs directory construction so
 * every dynamic directory, file and symlink retains procfs identity. */
void procfs_node_init(vfs_node_t *node) {
  vfs_node_init(node);
  node->statfs = procfs_statfs;
  node->truncate = procfs_truncate;
}


vfs_node_t *make_pid_dir(uint32_t pid) {
  vfs_node_t *dir = kmalloc(sizeof(vfs_node_t));
  if (!dir)
    return NULL;
  procfs_node_init(dir);
  snprintf(dir->name, sizeof(dir->name), "%u", pid);
  dir->flags = FS_DIRECTORY; // not FS_PERSISTENT — ephemeral
  dir->mask = 0555;
  dir->inode = 0x10000 + pid;
  ramfs_mount_on(dir);
  dir->impl = pid;
  procfs_make_pid_ramfs_ephemeral(dir);
  dir->flags |= FS_DENTRY_NOCACHE;

  // stat
  vfs_node_t *stat_node = kmalloc(sizeof(vfs_node_t));
  if (stat_node) {
    procfs_node_init(stat_node);
    strcpy(stat_node->name, "stat");
    stat_node->flags = FS_FILE;
    stat_node->mask = 0444;
    stat_node->impl = pid; // stash PID for the read callback
    stat_node->length = 128;
    stat_node->read = procfs_pid_stat_read;
    ramfs_mount_node(dir, stat_node);
  }

  // status
  vfs_node_t *status_node = kmalloc(sizeof(vfs_node_t));
  if (status_node) {
    procfs_node_init(status_node);
    strcpy(status_node->name, "status");
    status_node->flags = FS_FILE;
    status_node->mask = 0444;
    status_node->impl = pid;
    status_node->length = 256;
    status_node->read = procfs_pid_status_read;
    ramfs_mount_node(dir, status_node);
  }

  // syscall - last syscall number/args/return for spin diagnosis.
  // Sample twice: a stable nr with an instant-return error names the
  // spinning call without needing a SYSCALL_LOG rebuild.
  vfs_node_t *syscall_node = kmalloc(sizeof(vfs_node_t));
  if (syscall_node) {
    procfs_node_init(syscall_node);
    strcpy(syscall_node->name, "syscall");
    syscall_node->flags = FS_FILE;
    syscall_node->mask = 0444;
    syscall_node->impl = pid;
    syscall_node->length = 256;
    syscall_node->read = procfs_pid_syscall_read;
    ramfs_mount_node(dir, syscall_node);
  }

  // cmdline
  vfs_node_t *cmdline_node = kmalloc(sizeof(vfs_node_t));
  if (cmdline_node) {
    procfs_node_init(cmdline_node);
    strcpy(cmdline_node->name, "cmdline");
    cmdline_node->flags = FS_FILE;
    cmdline_node->mask = 0444;
    cmdline_node->impl = pid;
    cmdline_node->length = 256;
    cmdline_node->read = procfs_pid_cmdline_read;
    ramfs_mount_node(dir, cmdline_node);
  }

  // comm — what pgrep/pkill match without -f (distinct from cmdline)
  vfs_node_t *comm_node = kmalloc(sizeof(vfs_node_t));
  if (comm_node) {
    procfs_node_init(comm_node);
    strcpy(comm_node->name, "comm");
    comm_node->flags = FS_FILE;
    comm_node->mask = 0644;
    comm_node->impl = pid;
    comm_node->length = 16;
    comm_node->read = procfs_pid_comm_read;
    comm_node->write = procfs_pid_comm_write;
    ramfs_mount_node(dir, comm_node);
  }

  // cgroup — hybrid v1+v2 lines (elogind daemon + sessions)
  vfs_node_t *cgroup_node = kmalloc(sizeof(vfs_node_t));
  if (cgroup_node) {
    procfs_node_init(cgroup_node);
    strcpy(cgroup_node->name, "cgroup");
    cgroup_node->flags = FS_FILE;
    cgroup_node->mask = 0444;
    cgroup_node->impl = pid;
    cgroup_node->length = 74;
    cgroup_node->read = procfs_pid_cgroup_read;
    ramfs_mount_node(dir, cgroup_node);
  }

  // statm — memory usage in pages (VIRT/RES for htop)
  vfs_node_t *statm_node = kmalloc(sizeof(vfs_node_t));
  if (statm_node) {
    procfs_node_init(statm_node);
    strcpy(statm_node->name, "statm");
    statm_node->flags = FS_FILE;
    statm_node->mask = 0444;
    statm_node->impl = pid;
    statm_node->length = 64;
    statm_node->read = procfs_pid_statm_read;
    ramfs_mount_node(dir, statm_node);
  }

  // io — I/O stats stub (htop 3.x tries to open this)
  vfs_node_t *io_node = kmalloc(sizeof(vfs_node_t));
  if (io_node) {
    procfs_node_init(io_node);
    strcpy(io_node->name, "io");
    io_node->flags = FS_FILE;
    io_node->mask = 0444;
    io_node->impl = pid;
    io_node->length = 64;
    io_node->read = procfs_pid_io_read;
    ramfs_mount_node(dir, io_node);
  }

  // setgroups — used by bwrap/flatpak/containers before mapping IDs
  vfs_node_t *setgroups_node = kmalloc(sizeof(vfs_node_t));
  if (setgroups_node) {
    procfs_node_init(setgroups_node);
    strcpy(setgroups_node->name, "setgroups");
    setgroups_node->flags = FS_FILE;
    setgroups_node->mask = 0644;
    setgroups_node->impl = pid;
    setgroups_node->length = 6;
    setgroups_node->read = procfs_pid_setgroups_read;
    setgroups_node->write = procfs_pid_setgroups_write;
    ramfs_mount_node(dir, setgroups_node);
  }

  // uid_map — UID mapping for user namespaces
  vfs_node_t *uid_map_node = kmalloc(sizeof(vfs_node_t));
  if (uid_map_node) {
    procfs_node_init(uid_map_node);
    strcpy(uid_map_node->name, "uid_map");
    uid_map_node->flags = FS_FILE;
    uid_map_node->mask = 0644;
    uid_map_node->impl = pid;
    uid_map_node->length = 34;
    uid_map_node->read = procfs_pid_id_map_read;
    uid_map_node->write = procfs_pid_id_map_write;
    ramfs_mount_node(dir, uid_map_node);
  }

  // gid_map — GID mapping for user namespaces
  vfs_node_t *gid_map_node = kmalloc(sizeof(vfs_node_t));
  if (gid_map_node) {
    procfs_node_init(gid_map_node);
    strcpy(gid_map_node->name, "gid_map");
    gid_map_node->flags = FS_FILE;
    gid_map_node->mask = 0644;
    gid_map_node->impl = pid;
    gid_map_node->length = 34;
    gid_map_node->read = procfs_pid_id_map_read;
    gid_map_node->write = procfs_pid_id_map_write;
    ramfs_mount_node(dir, gid_map_node);
  }

  /* No OOM victim-selection policy is implemented yet. Expose the neutral
   * score so memory monitors can probe it without a missing-file loop. */
  vfs_node_t *score_node = kmalloc(sizeof(vfs_node_t));
  if (score_node) {
    procfs_node_init(score_node);
    strcpy(score_node->name, "oom_score");
    score_node->flags = FS_FILE;
    score_node->mask = 0444;
    score_node->impl = pid;
    score_node->length = 2;
    score_node->read = procfs_pid_oom_score_adj_read;
    ramfs_mount_node(dir, score_node);
  }

  // oom_score_adj — process OOM killer score adjustment
  vfs_node_t *oom_node = kmalloc(sizeof(vfs_node_t));
  if (oom_node) {
    procfs_node_init(oom_node);
    strcpy(oom_node->name, "oom_score_adj");
    oom_node->flags = FS_FILE;
    oom_node->mask = 0644;
    oom_node->impl = pid;
    oom_node->length = 2;
    oom_node->read = procfs_pid_oom_score_adj_read;
    oom_node->write = procfs_pid_oom_score_adj_write;
    ramfs_mount_node(dir, oom_node);
  }

  // auxv — ELF auxiliary vector
  vfs_node_t *auxv_node = kmalloc(sizeof(vfs_node_t));
  if (auxv_node) {
    procfs_node_init(auxv_node);
    strcpy(auxv_node->name, "auxv");
    auxv_node->flags = FS_FILE;
    auxv_node->mask = 0444;
    auxv_node->impl = pid;
    auxv_node->length = 512;
    auxv_node->read = procfs_pid_auxv_read;
    ramfs_mount_node(dir, auxv_node);
  }

  // maps — memory regions / VMAs
  vfs_node_t *maps_node = kmalloc(sizeof(vfs_node_t));
  if (maps_node) {
    procfs_node_init(maps_node);
    strcpy(maps_node->name, "maps");
    maps_node->flags = FS_FILE;
    maps_node->mask = 0444;
    maps_node->impl = pid;
    maps_node->length = 4096;
    maps_node->read = procfs_pid_maps_read;
    ramfs_mount_node(dir, maps_node);
  }

  // numa_maps — per-node NUMA page distribution
  vfs_node_t *numa_maps_node = kmalloc(sizeof(vfs_node_t));
  if (numa_maps_node) {
    procfs_node_init(numa_maps_node);
    strcpy(numa_maps_node->name, "numa_maps");
    numa_maps_node->flags = FS_FILE;
    numa_maps_node->mask = 0444;
    numa_maps_node->impl = pid;
    numa_maps_node->length = 4096;
    numa_maps_node->read = procfs_pid_numa_maps_read;
    ramfs_mount_node(dir, numa_maps_node);
  }

  // mountinfo — libmount kernel monitor needs /proc/self/mountinfo.
  // /proc/self is a symlink to /proc/<pid>, so this serves both.
  vfs_node_t *mountinfo_node = kmalloc(sizeof(vfs_node_t));
  if (mountinfo_node) {
    procfs_node_init(mountinfo_node);
    strcpy(mountinfo_node->name, "mountinfo");
    mountinfo_node->flags = FS_FILE;
    mountinfo_node->mask = 0444;
    mountinfo_node->impl = pid;
    mountinfo_node->length = 65536;
    mountinfo_node->read = procfs_pid_mountinfo_read;
    mountinfo_node->open_instance = procfs_pid_mountinfo_open;
    ramfs_mount_node(dir, mountinfo_node);
  }

  // mountstats — Linux exposes /proc/self/mountstats alongside mountinfo.
  // Per-mount I/O monitors open it unconditionally; without it they take
  // ENOENT error paths and report no disks.
  vfs_node_t *mountstats_node = kmalloc(sizeof(vfs_node_t));
  if (mountstats_node) {
    procfs_node_init(mountstats_node);
    strcpy(mountstats_node->name, "mountstats");
    mountstats_node->flags = FS_FILE;
    mountstats_node->mask = 0444;
    mountstats_node->impl = pid;
    mountstats_node->length = 65536;
    mountstats_node->read = procfs_pid_mountstats_read;
    ramfs_mount_node(dir, mountstats_node);
  }

  // mounts — same table as global /proc/mounts, per-pid alias
  vfs_node_t *pid_mounts_node = kmalloc(sizeof(vfs_node_t));
  if (pid_mounts_node) {
    procfs_node_init(pid_mounts_node);
    strcpy(pid_mounts_node->name, "mounts");
    pid_mounts_node->flags = FS_FILE;
    pid_mounts_node->mask = 0444;
    pid_mounts_node->impl = pid;
    pid_mounts_node->length = 65536;
    pid_mounts_node->read = procfs_mounts_read;
    ramfs_mount_node(dir, pid_mounts_node);
  }

  // fd directory
  vfs_node_t *fd_dir = kmalloc(sizeof(vfs_node_t));
  if (fd_dir) {
    procfs_node_init(fd_dir);
    strcpy(fd_dir->name, "fd");
    fd_dir->flags = FS_DIRECTORY | FS_DENTRY_NOCACHE;
    fd_dir->mask = 0555;
    fd_dir->impl = pid;
    fd_dir->readdir = procfs_pid_fd_readdir;
    fd_dir->finddir = procfs_pid_fd_finddir;
    ramfs_mount_node(dir, fd_dir);
  }

  // fdinfo directory
  vfs_node_t *fdinfo_dir = kmalloc(sizeof(vfs_node_t));
  if (fdinfo_dir) {
    procfs_node_init(fdinfo_dir);
    strcpy(fdinfo_dir->name, "fdinfo");
    fdinfo_dir->flags = FS_DIRECTORY | FS_DENTRY_NOCACHE;
    fdinfo_dir->mask = 0555;
    fdinfo_dir->impl = pid;
    fdinfo_dir->readdir = procfs_pid_fdinfo_readdir;
    fdinfo_dir->finddir = procfs_pid_fdinfo_finddir;
    ramfs_mount_node(dir, fdinfo_dir);
  }

  // ns directory — namespace identity files.  bwrap opens this directory and
  // fstatat()s the entries before starting a sandbox; without it the sandbox
  // launcher dies with "open /proc/<pid>/ns failed" before it can fall back.
  vfs_node_t *ns_dir = kmalloc(sizeof(vfs_node_t));
  if (ns_dir) {
    procfs_node_init(ns_dir);
    strcpy(ns_dir->name, "ns");
    ns_dir->flags = FS_DIRECTORY | FS_DENTRY_NOCACHE;
    ns_dir->mask = 0555;
    ns_dir->impl = pid;
    ns_dir->readdir = procfs_pid_ns_readdir;
    ns_dir->finddir = procfs_pid_ns_finddir;
    ramfs_mount_node(dir, ns_dir);
  }

  // task/<tid>/ entries follow live thread-group membership.
  vfs_node_t *task_dir = kmalloc(sizeof(vfs_node_t));
  if (task_dir) {
    procfs_node_init(task_dir);
    strcpy(task_dir->name, "task");
    task_dir->flags = FS_DIRECTORY;
    task_dir->mask = 0555;
    ramfs_mount_on(task_dir);
    procfs_make_pid_ramfs_ephemeral(task_dir);
    task_dir->flags |= FS_DENTRY_NOCACHE;

    struct sched_thread_snapshot snap;
    task_dir->impl = sched_get_thread_snapshot(pid, &snap) && snap.tgid
                         ? snap.tgid : pid;
    task_dir->get_nlink = procfs_task_nlink;
    task_dir->readdir = procfs_task_readdir;
    task_dir->finddir = procfs_task_finddir;

    ramfs_mount_node(dir, task_dir);
  }

  // exe symlink — /proc/<pid>/exe
  vfs_node_t *exe_link = kmalloc(sizeof(vfs_node_t));
  if (exe_link) {
    procfs_node_init(exe_link);
    strcpy(exe_link->name, "exe");
    exe_link->flags = FS_SYMLINK;
    exe_link->mask = 0777;
    exe_link->impl = pid;
    exe_link->readlink = procfs_pid_exe_readlink;
    ramfs_mount_node(dir, exe_link);
  }

  // cwd symlink — /proc/<pid>/cwd
  vfs_node_t *cwd_link = kmalloc(sizeof(vfs_node_t));
  if (cwd_link) {
    procfs_node_init(cwd_link);
    strcpy(cwd_link->name, "cwd");
    cwd_link->flags = FS_SYMLINK;
    cwd_link->mask = 0777;
    cwd_link->impl = pid;
    cwd_link->readlink = procfs_pid_cwd_readlink;
    ramfs_mount_node(dir, cwd_link);
  }

  // root symlink — /proc/<pid>/root
  vfs_node_t *root_link = kmalloc(sizeof(vfs_node_t));
  if (root_link) {
    procfs_node_init(root_link);
    strcpy(root_link->name, "root");
    root_link->flags = FS_SYMLINK;
    root_link->mask = 0777;
    root_link->impl = pid;
    root_link->readlink = procfs_pid_root_readlink;
    ramfs_mount_node(dir, root_link);
  }

  return dir;
}


static int procfs_self_readlink(vfs_node_t *node, char *buf, uint32_t size) {
  (void)node;
  struct thread *t = sched_get_current();
  if (!t)
    return -1;
  char pid_str[16];
  uint32_t pid = pid_namespace_visible(t, t->tgid ? t->tgid : t->tid);
  snprintf(pid_str, sizeof(pid_str), "%u", pid);
  uint32_t len = (uint32_t)strlen(pid_str);
  if (len > size)
    len = size;
  memcpy(buf, pid_str, len);
  return (int)len;
}

/* Keep /proc/self's normal readlink text for readlink(2), while path lookup
 * follows directly to the caller's live PID directory. This avoids making
 * /proc/self/... depend on round-tripping a namespace-visible PID. */
static vfs_node_t *procfs_self_get_link(vfs_node_t *node) {
  struct thread *t = sched_get_current();
  if (!t)
    return NULL;
  uint32_t pid = t->tgid ? t->tgid : t->tid;
  vfs_node_t *target = procfs_get_pid_dir(pid);
  if (target) {
    if (node->mount_id)
      target->mount_id = node->mount_id;
    vfs_node_set_parent(target, (vfs_node_t *)node->ptr);
  }
  return target;
}

// Custom readdir for /proc
//
// Index layout:
//   0        → "."
//   1        → ".."
//   2..N+1   → static ramfs children (all nodes mounted in procfs_root)
//   N+2 ..   → live PID entries (one per thread in global_thread_list)


static struct dirent *procfs_root_readdir(vfs_node_t *node, uint64_t index) {
  struct dirent *procfs_dent = vfs_readdir_buffer();
  memset(procfs_dent, 0, sizeof(*procfs_dent));

  if (index == 0) {
    strcpy(procfs_dent->name, ".");
    procfs_dent->ino = node->inode;
    procfs_dent->d_type = DT_DIR;
    return procfs_dent;
  }
  if (index == 1) {
    strcpy(procfs_dent->name, "..");
    procfs_dent->ino = node->inode;
    procfs_dent->d_type = DT_DIR;
    return procfs_dent;
  }

  // Walk the ramfs child list
  typedef struct child_node_s {
    vfs_node_t *node;
    struct child_node_s *next;
  } child_node_t;
  typedef struct {
    child_node_t *children;
  } ramfs_dir_t;
  ramfs_dir_t *rdir = (ramfs_dir_t *)node->device;
  if (!rdir)
    return NULL;

  uint32_t static_idx = index - 2;
  child_node_t *curr = rdir->children;
  for (uint32_t i = 0; i < static_idx && curr; i++)
    curr = curr->next;
  if (curr) {
    strcpy(procfs_dent->name, curr->node->name);
    procfs_dent->ino = curr->node->inode;
    procfs_dent->d_type = vfs_dtype(curr->node->flags);
    return procfs_dent;
  }

  // Count total static children
  uint32_t num_static = 0;
  for (child_node_t *c = rdir->children; c; c = c->next)
    num_static++;

  // PID entries
  uint32_t pid;
  if (!pid_namespace_nth(sched_get_current(), static_idx - num_static, &pid))
    return NULL;
  snprintf(procfs_dent->name, sizeof(procfs_dent->name), "%u", pid_namespace_visible(sched_get_current(), pid));
  procfs_dent->ino = 0x10000 + pid;
  procfs_dent->d_type = DT_DIR;
  return procfs_dent;
}

// Custom finddir for /proc

static vfs_node_t *procfs_self_node = NULL;
static vfs_node_t *procfs_thread_self_node = NULL;

static vfs_node_t *procfs_root_finddir(vfs_node_t *node, char *name) {
  if (strcmp(name, "self") == 0) {
    if (procfs_self_node) {
      vfs_open(procfs_self_node);
      return procfs_self_node;
    }
    vfs_node_t *self_link = kmalloc(sizeof(vfs_node_t));
    if (!self_link)
      return NULL;
    procfs_node_init(self_link);
    strcpy(self_link->name, "self");
    self_link->flags = FS_SYMLINK;
    self_link->mask = 0777;
    self_link->ptr = node;
    self_link->readlink = procfs_self_readlink;
    self_link->get_link = procfs_self_get_link;
    return self_link;
  }
  if (strcmp(name, "thread-self") == 0) {
    if (procfs_thread_self_node) {
      vfs_open(procfs_thread_self_node);
      return procfs_thread_self_node;
    }
    vfs_node_t *tself_link = kmalloc(sizeof(vfs_node_t));
    if (!tself_link)
      return NULL;
    procfs_node_init(tself_link);
    strcpy(tself_link->name, "thread-self");
    tself_link->flags = FS_SYMLINK;
    tself_link->mask = 0777;
    tself_link->readlink = procfs_thread_self_readlink;
    return tself_link;
  }

  // First try the static ramfs children
  typedef struct child_node_s {
    vfs_node_t *node;
    struct child_node_s *next;
  } child_node_t;
  typedef struct {
    child_node_t *children;
  } ramfs_dir_t;
  ramfs_dir_t *rdir = (ramfs_dir_t *)node->device;
  if (rdir) {
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
      vfs_open(node);
      return node;
    }
    child_node_t *curr = rdir->children;
    while (curr) {
      if (strcmp(curr->node->name, name) == 0) {
        vfs_open(curr->node);
        return curr->node;
      }
      curr = curr->next;
    }
  }

  // Check if it's a numeric PID
  uint32_t pid = pid_namespace_global(sched_get_current(), str_to_pid(name));
  if (pid == 0)
    return NULL;

  // Verify the thread actually exists
  struct sched_thread_snapshot snapshot;
  if (!sched_get_thread_snapshot(pid, &snapshot))
    return NULL;

  // Reuse one generated tree for the lifetime of this task. htop polls these
  // paths every refresh; rebuilding the tree here leaked kernel heap steadily.
  return procfs_get_pid_dir(pid);
}

static uint32_t procfs_psi_read(enum psi_resource res, uint32_t offset,
                                uint32_t size, uint8_t *buffer) {
  char text[256];
  uint32_t len = psi_format(res, NULL, text, sizeof(text));
  if (offset >= len)
    return 0;
  if (size > len - offset)
    size = len - offset;
  memcpy(buffer, text + offset, size);
  return size;
}

static uint32_t procfs_pressure_cpu_read(vfs_node_t *node, uint32_t offset,
                                         uint32_t size, uint8_t *buffer) {
  (void)node;
  return procfs_psi_read(PSI_CPU, offset, size, buffer);
}

static uint32_t procfs_pressure_mem_read(vfs_node_t *node, uint32_t offset,
                                         uint32_t size, uint8_t *buffer) {
  (void)node;
  return procfs_psi_read(PSI_MEMORY, offset, size, buffer);
}

static uint32_t procfs_pressure_io_read(vfs_node_t *node, uint32_t offset,
                                        uint32_t size, uint8_t *buffer) {
  (void)node;
  return procfs_psi_read(PSI_IO, offset, size, buffer);
}

void procfs_init(void) {
  if (!fs_root)
    return;

  // Try to find /proc, create if it doesn't exist (assuming ext2/3 supports
  // root->mkdir)
  vfs_node_t *proc_dir = vfs_finddir(fs_root, "proc");
  if (!proc_dir && fs_root->mkdir) {
    fs_root->mkdir(fs_root, "proc", 0755);
    proc_dir = vfs_finddir(fs_root, "proc");
  }

  if (proc_dir) {
    // Stage a new virtual root for procfs
    vfs_node_t *procfs_root = kmalloc(sizeof(vfs_node_t));
    procfs_node_init(procfs_root);
    strcpy(procfs_root->name, "proc");
    procfs_root->flags = FS_DIRECTORY;
    procfs_root->mask = 0555;
    ramfs_mount_on(procfs_root);
    procfs_root->statfs = procfs_statfs;

    extern const char *kernel_boot_cmdline;
    const char *diag_option = kernel_boot_cmdline;
    while (diag_option && *diag_option) {
      if ((diag_option == kernel_boot_cmdline || diag_option[-1] == ' ') &&
          !strncmp(diag_option, "gpu_diag=", 9) &&
          diag_option[9] >= '0' && diag_option[9] <= '4' &&
          (!diag_option[10] || diag_option[10] == ' ')) {
        gpu_diag_control(1, (const unsigned char *)&diag_option[9]);
        break;
      }
      diag_option++;
    }
    vfs_open(procfs_root); // Permanent reference for the mount entry

    // Apply the mount: anyone looking up 'proc' will now get our virtual root
    vfs_mount_ex(proc_dir, procfs_root, "proc", "proc", "/proc");
    vfs_close(proc_dir);

    // Add /proc/meminfo
    vfs_node_t *gpu_debug_node=kmalloc(sizeof(vfs_node_t));
    if (gpu_debug_node) {
      procfs_node_init(gpu_debug_node);
      strncpy(gpu_debug_node->name,"gpu_debug",127);
      gpu_debug_node->flags=FS_FILE|FS_PERSISTENT;
      gpu_debug_node->mask=0600;
      gpu_debug_node->read=procfs_gpu_debug_read;
      gpu_debug_node->write=procfs_gpu_debug_write;
      gpu_debug_node->length=512*1024;
      ramfs_mount_node(procfs_root,gpu_debug_node);
      kprintf("%s", ("[GPUDBG] native recorder active; /proc/gpu_debug (1 metadata, 2 pixel checks, dump freezes to serial)\n"));
    }

    // Add /proc/meminfo
    vfs_node_t *meminfo_node = kmalloc(sizeof(vfs_node_t));
    if (meminfo_node) {
      procfs_node_init(meminfo_node);
      strncpy(meminfo_node->name, "meminfo", 127);
      meminfo_node->flags = FS_FILE | FS_PERSISTENT;
      meminfo_node->mask = 0444; // Read-only
      meminfo_node->read = procfs_meminfo_read;
      meminfo_node->length = 1024; // Dummy size, redefined on read

      ramfs_mount_node(procfs_root, meminfo_node);
    }

    // Add /proc/vmstat — page-cache reclaim and writeback counters.
    vfs_node_t *vmstat_node = kmalloc(sizeof(vfs_node_t));
    if (vmstat_node) {
      procfs_node_init(vmstat_node);
      strncpy(vmstat_node->name, "vmstat", 127);
      vmstat_node->flags = FS_FILE | FS_PERSISTENT;
      vmstat_node->mask = 0444; // Read-only
      vmstat_node->read = procfs_vmstat_read;
      vmstat_node->length = 512; // Dummy size, redefined on read

      ramfs_mount_node(procfs_root, vmstat_node);
    }

    // Add /proc/zoneinfo — PMM zone watermarks/free pages.  WebKit's
    // memory-pressure monitor opens it unconditionally; htop/btop read it.
    vfs_node_t *zoneinfo_node = kmalloc(sizeof(vfs_node_t));
    if (zoneinfo_node) {
      procfs_node_init(zoneinfo_node);
      strncpy(zoneinfo_node->name, "zoneinfo", 127);
      zoneinfo_node->flags = FS_FILE | FS_PERSISTENT;
      zoneinfo_node->mask = 0444;
      zoneinfo_node->read = procfs_zoneinfo_read;
      zoneinfo_node->length = 256; // Dummy size, redefined on read

      ramfs_mount_node(procfs_root, zoneinfo_node);
    }

    // Add /proc/numainfo — NUMA topology and per-node memory/CPU statistics
    vfs_node_t *numainfo_node = kmalloc(sizeof(vfs_node_t));
    if (numainfo_node) {
      procfs_node_init(numainfo_node);
      strncpy(numainfo_node->name, "numainfo", 127);
      numainfo_node->flags = FS_FILE | FS_PERSISTENT;
      numainfo_node->mask = 0444;
      numainfo_node->read = procfs_numainfo_read;
      numainfo_node->length = 512;

      ramfs_mount_node(procfs_root, numainfo_node);
    }

    // Add /proc/pressure/{cpu,memory,io} (PSI)
    vfs_node_t *pressure_dir = kmalloc(sizeof(vfs_node_t));
    if (pressure_dir) {
      procfs_node_init(pressure_dir);
      strncpy(pressure_dir->name, "pressure", 127);
      pressure_dir->flags = FS_DIRECTORY | FS_PERSISTENT;
      pressure_dir->mask = 0555;
      ramfs_mount_on(pressure_dir);
      ramfs_mount_node(procfs_root, pressure_dir);

      const struct {
        const char *name;
        uint32_t (*fn)(vfs_node_t *, uint32_t, uint32_t, uint8_t *);
      } psi_entries[] = {
          {"cpu", procfs_pressure_cpu_read},
          {"memory", procfs_pressure_mem_read},
          {"io", procfs_pressure_io_read},
      };
      for (int pi = 0; pi < 3; pi++) {
        vfs_node_t *pn = kmalloc(sizeof(vfs_node_t));
        if (!pn)
          continue;
        procfs_node_init(pn);
        strncpy(pn->name, psi_entries[pi].name, 127);
        pn->flags = FS_FILE | FS_PERSISTENT;
        pn->mask = 0444;
        pn->read = psi_entries[pi].fn;
        pn->length = 256;
        ramfs_mount_node(pressure_dir, pn);
      }
    }

    // Add /proc/klog: the persistent boot-log ring (console/klog.c).  Serial
    // capture is not always available on real hardware; this makes the boot
    // log readable after the machine is up.
    vfs_node_t *klog_node = kmalloc(sizeof(vfs_node_t));
    if (klog_node) {
      procfs_node_init(klog_node);
      strncpy(klog_node->name, "klog", 127);
      klog_node->flags = FS_FILE | FS_PERSISTENT;
      klog_node->mask = 0444;
      klog_node->read = procfs_klog_read;
      klog_node->length = 65536;
      ramfs_mount_node(procfs_root, klog_node);
    }

    // Add /proc/boot_kernel: the running kernel's file, for the installer.
    extern uint64_t kernel_boot_image_size;
    vfs_node_t *bk_node = kernel_boot_image_size ? kmalloc(sizeof(vfs_node_t)) : NULL;
    if (bk_node) {
      procfs_node_init(bk_node);
      strncpy(bk_node->name, "boot_kernel", 127);
      bk_node->flags = FS_FILE | FS_PERSISTENT;
      bk_node->mask = 0400;
      bk_node->read = procfs_boot_kernel_read;
      bk_node->length = (uint32_t)kernel_boot_image_size;
      ramfs_mount_node(procfs_root, bk_node);
    }

    // Add /proc/bootlog: frozen snapshot of the boot log up to the first
    // userspace exec, so driver bring-up lines survive userland log spam.
    vfs_node_t *bootlog_node = kmalloc(sizeof(vfs_node_t));
    if (bootlog_node) {
      procfs_node_init(bootlog_node);
      strncpy(bootlog_node->name, "bootlog", 127);
      bootlog_node->flags = FS_FILE | FS_PERSISTENT;
      bootlog_node->mask = 0444;
      bootlog_node->read = procfs_bootlog_read;
      bootlog_node->length = 262144;
      ramfs_mount_node(procfs_root, bootlog_node);
    }

    // Add /proc/usb: USB host-controller, device and HID-driver state.
    // The driver's probe decisions survive boot here, so a machine without a
    // serial capture can still show why a mouse was not claimed.
    vfs_node_t *usb_node = kmalloc(sizeof(vfs_node_t));
    if (usb_node) {
      procfs_node_init(usb_node);
      strncpy(usb_node->name, "usb", 127);
      usb_node->flags = FS_FILE | FS_PERSISTENT;
      usb_node->mask = 0444;
      usb_node->read = procfs_usb_read;
      usb_node->length = 16384;
      ramfs_mount_node(procfs_root, usb_node);
    }

    // Add /proc/usb_mouse and /proc/usb_xhci: short focused views of the same
    // state, so one `cat` on a screen without scrollback is enough.
    vfs_node_t *usb_mouse_node = kmalloc(sizeof(vfs_node_t));
    if (usb_mouse_node) {
      procfs_node_init(usb_mouse_node);
      strncpy(usb_mouse_node->name, "usb_mouse", 127);
      usb_mouse_node->flags = FS_FILE | FS_PERSISTENT;
      usb_mouse_node->mask = 0444;
      usb_mouse_node->read = procfs_usb_mouse_read;
      usb_mouse_node->length = 16384;
      ramfs_mount_node(procfs_root, usb_mouse_node);
    }

    vfs_node_t *usb_xhci_node = kmalloc(sizeof(vfs_node_t));
    if (usb_xhci_node) {
      procfs_node_init(usb_xhci_node);
      strncpy(usb_xhci_node->name, "usb_xhci", 127);
      usb_xhci_node->flags = FS_FILE | FS_PERSISTENT;
      usb_xhci_node->mask = 0444;
      usb_xhci_node->read = procfs_usb_xhci_read;
      usb_xhci_node->length = 32768;
      ramfs_mount_node(procfs_root, usb_xhci_node);
    }

    // Add /proc/drmstats
    vfs_node_t *drmstats_node = kmalloc(sizeof(vfs_node_t));
    if (drmstats_node) {
      procfs_node_init(drmstats_node);
      strncpy(drmstats_node->name, "drmstats", 127);
      drmstats_node->flags = FS_FILE | FS_PERSISTENT;
      drmstats_node->mask = 0444;
      drmstats_node->read = procfs_drmstats_read;
      drmstats_node->length = 4096;
      ramfs_mount_node(procfs_root, drmstats_node);
    }

    // Add /proc/drmstalls
    vfs_node_t *drmstalls_node = kmalloc(sizeof(vfs_node_t));
    if (drmstalls_node) {
      procfs_node_init(drmstalls_node);
      strncpy(drmstalls_node->name, "drmstalls", 127);
      drmstalls_node->flags = FS_FILE | FS_PERSISTENT;
      drmstalls_node->mask = 0444;
      drmstalls_node->read = procfs_drmstalls_read;
      drmstalls_node->length = 4096;
      ramfs_mount_node(procfs_root, drmstalls_node);
    }

    // Add /proc/virglstats
    vfs_node_t *virglstats_node = kmalloc(sizeof(vfs_node_t));
    if (virglstats_node) {
      procfs_node_init(virglstats_node);
      strncpy(virglstats_node->name, "virglstats", 127);
      virglstats_node->flags = FS_FILE | FS_PERSISTENT;
      virglstats_node->mask = 0444;
      virglstats_node->read = procfs_virglstats_read;
      virglstats_node->length = 1536;
      ramfs_mount_node(procfs_root, virglstats_node);
    }

    // Add /proc/tlbstats: what TLB invalidation costs (mm/tlb_shootdown.c)
    vfs_node_t *tlbstats_node = kmalloc(sizeof(vfs_node_t));
    if (tlbstats_node) {
      procfs_node_init(tlbstats_node);
      strncpy(tlbstats_node->name, "tlbstats", 127);
      tlbstats_node->flags = FS_FILE | FS_PERSISTENT;
      tlbstats_node->mask = 0444;
      tlbstats_node->read = procfs_tlbstats_read;
      tlbstats_node->length = 512;
      ramfs_mount_node(procfs_root, tlbstats_node);
    }

    // Add /proc/cpuinfo
    vfs_node_t *cpuinfo_node = kmalloc(sizeof(vfs_node_t));
    if (cpuinfo_node) {
      procfs_node_init(cpuinfo_node);
      strncpy(cpuinfo_node->name, "cpuinfo", 127);
      cpuinfo_node->flags = FS_FILE | FS_PERSISTENT;
      cpuinfo_node->mask = 0444; // Read-only
      cpuinfo_node->read = procfs_cpuinfo_read;
      cpuinfo_node->length = 2048; // Dummy size

      ramfs_mount_node(procfs_root, cpuinfo_node);
    }

    // Add /proc/interrupts: per-CPU interrupt-vector delivery counts.
    vfs_node_t *interrupts_node = kmalloc(sizeof(vfs_node_t));
    if (interrupts_node) {
      procfs_node_init(interrupts_node);
      strncpy(interrupts_node->name, "interrupts", 127);
      interrupts_node->flags = FS_FILE | FS_PERSISTENT;
      interrupts_node->mask = 0444;
      interrupts_node->read = procfs_interrupts_read;
      interrupts_node->length = 1024; // Recomputed on read
      ramfs_mount_node(procfs_root, interrupts_node);
    }

    // Add /proc/partitions
    vfs_node_t *part_node = kmalloc(sizeof(vfs_node_t));
    if (part_node) {
      procfs_node_init(part_node);
      strncpy(part_node->name, "partitions", 127);
      part_node->flags = FS_FILE | FS_PERSISTENT;
      part_node->mask = 0444; // Read-only
      part_node->read = procfs_partitions_read;
      part_node->length = 1024; // Dummy size

      ramfs_mount_node(procfs_root, part_node);
    }

    vfs_node_t *storage_perf_node = kmalloc(sizeof(vfs_node_t));
    if (storage_perf_node) {
      procfs_node_init(storage_perf_node);
      strncpy(storage_perf_node->name, "storage_perf", 127);
      storage_perf_node->flags = FS_FILE | FS_PERSISTENT;
      storage_perf_node->mask = 0444;
      storage_perf_node->read = procfs_storage_perf_read;
      storage_perf_node->length = 32768;
      ramfs_mount_node(procfs_root, storage_perf_node);
    }

    // Add /proc/diskstats (see procfs_diskstats_read: real names, zero
    // counters until the block layer tracks I/O stats)
    vfs_node_t *diskstats_node = kmalloc(sizeof(vfs_node_t));
    if (diskstats_node) {
      procfs_node_init(diskstats_node);
      strncpy(diskstats_node->name, "diskstats", 127);
      diskstats_node->flags = FS_FILE | FS_PERSISTENT;
      diskstats_node->mask = 0444;
      diskstats_node->read = procfs_diskstats_read;
      diskstats_node->length = 1024;

      ramfs_mount_node(procfs_root, diskstats_node);
    }

    // Add /proc/mounts
    vfs_node_t *mounts_node = kmalloc(sizeof(vfs_node_t));
    if (mounts_node) {
      procfs_node_init(mounts_node);
      strncpy(mounts_node->name, "mounts", 127);
      mounts_node->flags = FS_FILE | FS_PERSISTENT;
      mounts_node->mask = 0444;
      mounts_node->read = procfs_mounts_read;
      mounts_node->length = 65536;
      ramfs_mount_node(procfs_root, mounts_node);
    }

    // Add /proc/uptime
    vfs_node_t *uptime_node = kmalloc(sizeof(vfs_node_t));
    if (uptime_node) {
      procfs_node_init(uptime_node);
      strncpy(uptime_node->name, "uptime", 127);
      uptime_node->flags = FS_FILE | FS_PERSISTENT;
      uptime_node->mask = 0444;
      uptime_node->read = procfs_uptime_read;
      ramfs_mount_node(procfs_root, uptime_node);
    }

    // Add /proc/stat
    vfs_node_t *static_node = kmalloc(sizeof(vfs_node_t));
    if (static_node) {
      procfs_node_init(static_node);
      strncpy(static_node->name, "stat", 127);
      static_node->flags = FS_FILE | FS_PERSISTENT;
      static_node->mask = 0444;
      static_node->read = procfs_stat_read;
      ramfs_mount_node(procfs_root, static_node);
    }

    // Add /proc/sched_debug
    vfs_node_t *sched_node = kmalloc(sizeof(vfs_node_t));
    if (sched_node) {
      procfs_node_init(sched_node);
      strncpy(sched_node->name, "sched_debug", 127);
      sched_node->flags = FS_FILE | FS_PERSISTENT;
      sched_node->mask = 0444;
      sched_node->read = procfs_sched_debug_read;
      ramfs_mount_node(procfs_root, sched_node);
    }

    // Add /proc/sysdiag
    vfs_node_t *sysdiag_node = kmalloc(sizeof(vfs_node_t));
    if (sysdiag_node) {
      procfs_node_init(sysdiag_node);
      strncpy(sysdiag_node->name, "sysdiag", 127);
      sysdiag_node->flags = FS_FILE | FS_PERSISTENT;
      sysdiag_node->mask = 0444;
      sysdiag_node->read = procfs_sysdiag_read;
      ramfs_mount_node(procfs_root, sysdiag_node);
    }

    // Add /proc/sysprof
    vfs_node_t *sysprof_node = kmalloc(sizeof(vfs_node_t));
    if (sysprof_node) {
      procfs_node_init(sysprof_node);
      strncpy(sysprof_node->name, "sysprof", 127);
      sysprof_node->flags = FS_FILE | FS_PERSISTENT;
      sysprof_node->mask = 0644;
      sysprof_node->read = procfs_sysprof_read;
      sysprof_node->write = procfs_sysprof_write;
      ramfs_mount_node(procfs_root, sysprof_node);
    }

    // Add /proc/loadavg
    vfs_node_t *loadavg_node = kmalloc(sizeof(vfs_node_t));
    if (loadavg_node) {
      procfs_node_init(loadavg_node);
      strncpy(loadavg_node->name, "loadavg", 127);
      loadavg_node->flags = FS_FILE | FS_PERSISTENT;
      loadavg_node->mask = 0444;
      loadavg_node->read = procfs_loadavg_read;
      ramfs_mount_node(procfs_root, loadavg_node);
    }

    const char *zram_names[] = {"zram", "swaps"};
    for (unsigned i = 0; i < 2; i++) {
      vfs_node_t *zn = kmalloc(sizeof(*zn));
      if (zn) {
        procfs_node_init(zn); strcpy(zn->name, zram_names[i]);
        zn->flags = FS_FILE | FS_PERSISTENT; zn->mask = 0444;
        zn->read = procfs_zram_read; ramfs_mount_node(procfs_root, zn);
      }
    }

    // Add /proc/heapinfo
    vfs_node_t *heapinfo_node = kmalloc(sizeof(vfs_node_t));
    if (heapinfo_node) {
      procfs_node_init(heapinfo_node);
      strncpy(heapinfo_node->name, "heapinfo", 127);
      heapinfo_node->flags = FS_FILE | FS_PERSISTENT;
      heapinfo_node->mask = 0444;
      heapinfo_node->read = procfs_heapinfo_read;
      ramfs_mount_node(procfs_root, heapinfo_node);
    }

    // Add /proc/cmdline
    vfs_node_t *cmdline_node = kmalloc(sizeof(vfs_node_t));
    if (cmdline_node) {
      procfs_node_init(cmdline_node);
      strncpy(cmdline_node->name, "cmdline", 127);
      cmdline_node->flags = FS_FILE | FS_PERSISTENT;
      cmdline_node->mask = 0444;
      cmdline_node->read = procfs_cmdline_read;
      ramfs_mount_node(procfs_root, cmdline_node);
    }

    // Add /proc/version
    vfs_node_t *version_node = kmalloc(sizeof(vfs_node_t));
    if (version_node) {
      procfs_node_init(version_node);
      strncpy(version_node->name, "version", 127);
      version_node->flags = FS_FILE | FS_PERSISTENT;
      version_node->mask = 0444;
      version_node->read = procfs_version_read;
      version_node->length = 256;
      ramfs_mount_node(procfs_root, version_node);
    }

    // Add /proc/filesystems
    vfs_node_t *filesystems_node = kmalloc(sizeof(vfs_node_t));
    if (filesystems_node) {
      procfs_node_init(filesystems_node);
      strncpy(filesystems_node->name, "filesystems", 127);
      filesystems_node->flags = FS_FILE | FS_PERSISTENT;
      filesystems_node->mask = 0444;
      filesystems_node->read = procfs_filesystems_read;
      filesystems_node->length = 128;
      ramfs_mount_node(procfs_root, filesystems_node);
    }

    // /proc/cgroups: v1 hierarchy IDs matching pid/cgroup v1 lines.
    // elogind legacy lookup needs the elogind controller entry; missing file
    // pushes callers into unified-only assumptions that break hybrid setup.
    extern uint32_t procfs_cgroups_read(vfs_node_t *, uint32_t, uint32_t,
                                        uint8_t *);
    vfs_node_t *cgroups_node = kmalloc(sizeof(vfs_node_t));
    if (cgroups_node) {
      procfs_node_init(cgroups_node);
      strncpy(cgroups_node->name, "cgroups", 127);
      cgroups_node->flags = FS_FILE | FS_PERSISTENT;
      cgroups_node->mask = 0444;
      cgroups_node->read = procfs_cgroups_read;
      cgroups_node->length = 128;
      ramfs_mount_node(procfs_root, cgroups_node);
    }

    // Add /proc/net/ subdirectory
    procfs_net_init(procfs_root);

    // Add /proc/sys/ subdirectory
    procfs_sys_init(procfs_root);

    procfs_self_node = kmalloc(sizeof(vfs_node_t));
    if (procfs_self_node) {
      procfs_node_init(procfs_self_node);
      strcpy(procfs_self_node->name, "self");
      procfs_self_node->flags = FS_SYMLINK | FS_PERSISTENT;
      procfs_self_node->mask = 0777;
      procfs_self_node->ptr = procfs_root;
      procfs_self_node->readlink = procfs_self_readlink;
      procfs_self_node->get_link = procfs_self_get_link;
    }
    procfs_thread_self_node = kmalloc(sizeof(vfs_node_t));
    if (procfs_thread_self_node) {
      procfs_node_init(procfs_thread_self_node);
      strcpy(procfs_thread_self_node->name, "thread-self");
      procfs_thread_self_node->flags = FS_SYMLINK | FS_PERSISTENT;
      procfs_thread_self_node->mask = 0777;
      procfs_thread_self_node->readlink = procfs_thread_self_readlink;
    }

    // Install dynamic PID hooks on top of the ramfs root.
    // These wrap the ramfs readdir/finddir to also expose live per-PID dirs.
    procfs_root->flags |= FS_DENTRY_NOCACHE;
    procfs_root->readdir = procfs_root_readdir;
    procfs_root->finddir = procfs_root_finddir;
  }
}

// =============================================================================
// /proc/net/
// =============================================================================
