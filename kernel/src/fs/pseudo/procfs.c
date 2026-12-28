#include "procfs_parts.h"

int procfs_statfs(vfs_node_t *node, struct statfs_buf *buf) {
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
int procfs_truncate(vfs_node_t *node, uint32_t size) {
  (void)node;
  return size == 0 ? 0 : -1;
}

/* Process trees are created on demand without being grafted under the proc
 * root. Set the filesystem handler before ramfs directory construction so
 * every dynamic directory, file and symlink retains procfs identity. */
void procfs_node_init(vfs_node_t *node) {
  vfs_node_init(node);
  static const struct vfs_node_ops procfs_default_ops = {
      .statfs = procfs_statfs,
      .truncate = procfs_truncate,
  };
  node->ops = &procfs_default_ops;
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

  // oom_score — how likely mm/vmm/vmm_oom.c is to pick this process
  vfs_node_t *score_node = kmalloc(sizeof(vfs_node_t));
  if (score_node) {
    procfs_node_init(score_node);
    strcpy(score_node->name, "oom_score");
    score_node->flags = FS_FILE;
    score_node->mask = 0444;
    score_node->impl = pid;
    score_node->length = 2;
    score_node->read = procfs_pid_oom_score_read;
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

  // smaps — the ranges of maps with their resident and 2 MB page sizes
  vfs_node_t *smaps_node = kmalloc(sizeof(vfs_node_t));
  if (smaps_node) {
    procfs_node_init(smaps_node);
    strcpy(smaps_node->name, "smaps");
    smaps_node->flags = FS_FILE;
    smaps_node->mask = 0444;
    smaps_node->impl = pid;
    smaps_node->length = 4096;
    smaps_node->read = procfs_pid_smaps_read;
    ramfs_mount_node(dir, smaps_node);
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
    task_dir->flags = FS_DIRECTORY | FS_DENTRY_NOCACHE;
    task_dir->mask = 0555;
    task_dir->inode = 0x20000 + pid;

    struct sched_thread_snapshot snap;
    task_dir->impl = sched_get_thread_snapshot(pid, &snap) && snap.tgid
                         ? snap.tgid : pid;
    static const struct vfs_node_ops procfs_task_dir_ops = {
        .statfs = procfs_statfs,
        .truncate = procfs_truncate,
        .get_nlink = procfs_task_nlink,
    };
    task_dir->ops = &procfs_task_dir_ops;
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
    static const struct vfs_node_ops procfs_exe_ops = {
        .statfs = procfs_statfs,
        .truncate = procfs_truncate,
        .readlink = procfs_pid_exe_readlink,
    };
    exe_link->ops = &procfs_exe_ops;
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
    static const struct vfs_node_ops procfs_cwd_ops = {
        .statfs = procfs_statfs,
        .truncate = procfs_truncate,
        .readlink = procfs_pid_cwd_readlink,
    };
    cwd_link->ops = &procfs_cwd_ops;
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
    static const struct vfs_node_ops procfs_root_link_ops = {
        .statfs = procfs_statfs,
        .truncate = procfs_truncate,
        .readlink = procfs_pid_root_readlink,
    };
    root_link->ops = &procfs_root_link_ops;
    ramfs_mount_node(dir, root_link);
  }

  return dir;
}

int procfs_self_readlink(vfs_node_t *node, char *buf, uint32_t size) {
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
