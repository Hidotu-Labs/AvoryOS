#include "sys_fd_internal.h"

// Minimal cgroup2 hierarchy: tmpfs-backed mount with empty controller files
// so elogind can determine root cgroup ("0::/\n" + mountinfo entry) and
// allocate its manager. Without this, mount is a no-op stub and elogind
// fails with "Cannot determine cgroup ...: No data available".
#define CGROUP2_SUPER_MAGIC 0x63677270
#define CGROUP_SUPER_MAGIC 0x27e0eb

static int cgroup2_statfs(struct vfs_node *node, struct statfs_buf *buf) {
  (void)node;
  if (!buf)
    return -1;
  buf->f_type = CGROUP2_SUPER_MAGIC;
  buf->f_bsize = 4096;
  buf->f_blocks = (int64_t)(64ULL * 1024 * 1024 / 4096);
  buf->f_bfree = buf->f_blocks;
  buf->f_bavail = buf->f_blocks;
  buf->f_files = 65536;
  buf->f_ffree = 65500;
  buf->f_fsid[0] = 0;
  buf->f_fsid[1] = 0;
  buf->f_namelen = 255;
  buf->f_frsize = 4096;
  buf->f_flags = 0;
  return 0;
}

static int cgroup1_statfs(struct vfs_node *node, struct statfs_buf *buf) {
  int r = cgroup2_statfs(node, buf);
  if (r == 0)
    buf->f_type = CGROUP_SUPER_MAGIC;
  return r;
}

// Resolve /proc/self/fd/N and /proc/<pid>/fd/N to the fd's canonical path
// (libmount/OpenRC mount via fd to avoid TOCTOU). Returns buf when resolved,
// else the original target. Used so mountinfo shows real paths and tmpfs
// mounts can be guarded against shadowing /sys/fs/cgroup.
static const char *mount_canonicalize(const char *target, char *buf,
                                      uint32_t bufsz) {
  if (!target || strncmp(target, "/proc/", 6) != 0 ||
      strstr(target, "/fd/") == NULL)
    return target;
  const char *fdpart = strstr(target, "/fd/");
  uint32_t fd = 0;
  for (const char *p = fdpart + 4; *p >= '0' && *p <= '9'; p++)
    fd = fd * 10 + (uint32_t)(*p - '0');
  uint32_t pid = 0;
  struct thread *cur = sched_get_current();
  uint32_t self = cur ? (cur->tgid ? cur->tgid : cur->tid) : 0;
  if (strncmp(target, "/proc/self/fd/", 14) == 0) {
    pid = self;
  } else {
    for (const char *p = target + 6; *p >= '0' && *p <= '9'; p++)
      pid = pid * 10 + (uint32_t)(*p - '0');
  }
  /* The caller's own descriptors come straight from its file table: PID 1's
   * tid is rewritten after creation, so a tid lookup can miss it (systemd
   * mounts everything through /proc/self/fd/N). */
  if (cur && cur->files && pid == self) {
    bool ok = false;
    spinlock_acquire(&cur->files->lock);
    if (FD_IN_RANGE(cur, fd) && fd_is_valid_node(cur->files->fds[fd])) {
      const char *value = fd_path_value(cur, (int)fd);
      if (value && value[0] == '/') {
        strncpy(buf, value, bufsz - 1);
        buf[bufsz - 1] = '\0';
        ok = true;
      }
    }
    spinlock_release(&cur->files->lock);
    return ok ? buf : target;
  }
  if (pid && sched_get_fd_path_snapshot(pid, fd, buf, bufsz) && buf[0] == '/')
    return buf;
  return target;
}

static void cgroup2_populate(vfs_node_t *dir, const char *controllers) {
  (void)controllers;
  struct cgroupfs_group *root_group = cgroupfs_group_create(NULL);
  if (root_group)
    tmpfs_cgroup_populate_group(dir, root_group);
  /* Legacy v1 names for hybrid submounts (elogind/OpenRC). */
  vfs_create(dir, "tasks", 0644);
  vfs_create(dir, "notify_on_release", 0644);
}

uint64_t cgroup2_mount_at(const char *target, const char *fstype) {
  // OpenRC mounts via /proc/self/fd/N to avoid TOCTOU: canonicalize to the
  // real path so mountinfo shows /sys/fs/cgroup, not /proc/self/fd/N.
  // Otherwise elogind never finds the hierarchy (ENOMEDIUM).
  char canon[256];
  const char *ctarget = mount_canonicalize(target, canon, sizeof(canon));

  vfs_node_t *mountpoint = vfs_resolve_path(ctarget);
  if (!mountpoint) {
    // Auto-create leaf subdir for cgroup subhierarchies (e.g. .../unified)
    // when parent tmpfs root exists but leaf doesn't yet. Mirrors
    // OpenRC mkdir-before-mount without failing the mount.
    if (strncmp(ctarget, "/sys/fs/cgroup/", 15) == 0) {
      const char *leaf = ctarget + 15;
      // Single-level names only (unified/elogind/openrc); deeper paths fail.
      if (leaf[0] && strchr(leaf, '/') == NULL) {
        vfs_node_t *parent = vfs_resolve_path("/sys/fs/cgroup");
        if (parent) {
          if (VFS_OP(parent, mkdir))
            parent->ops->mkdir(parent, (char *)leaf, 0755);
          vfs_close(parent);
          mountpoint = vfs_resolve_path(ctarget);
        }
      }
    }
    if (!mountpoint)
      return (uint64_t)-2;
  }
  if ((mountpoint->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
    vfs_close(mountpoint);
    return (uint64_t)-20; // ENOTDIR: never mount over /proc fd files/sockets
  }
  vfs_close(mountpoint);

  // Hybrid layout: /sys/fs/cgroup itself is tmpfs (mounted by OpenRC/elogind),
  // subdirs are cgroup2/v1 hierarchies. Do NOT auto-mount parent as cgroup2:
  // that would shadow the tmpfs container. Submounts only need the parent dir
  // to exist (ensured by sysfs_init + tmpfs root mount).
  mountpoint = vfs_resolve_path(ctarget);
  if (!mountpoint)
    return (uint64_t)-2;

  // Already has a cgroup mount? vfs_get_mounts is the mountinfo source, so
  // check for an existing entry to make mount idempotent.
  {
    /* Heap, not stack: 16 entries are ~8 KiB of a 24 KiB kernel stack. */
    vfs_mount_info_t *mounts = kmalloc(16 * sizeof(*mounts));
    if (!mounts) {
      vfs_close(mountpoint);
      return (uint64_t)-12;
    }
    int n = vfs_get_mounts(mounts, 16);
    bool exists = false;
    for (int i = 0; i < n; i++) {
      if (strcmp(mounts[i].mountpoint, ctarget) == 0 &&
          (strcmp(mounts[i].fs_type, "cgroup") == 0 ||
           strcmp(mounts[i].fs_type, "cgroup2") == 0)) {
        exists = true;
        break;
      }
    }
    kfree(mounts);
    if (exists) {
      vfs_close(mountpoint);
      return 0;
    }
  }

  tmpfs_sb_t *sb = kmalloc(sizeof(tmpfs_sb_t));
  if (!sb) {
    vfs_close(mountpoint);
    return (uint64_t)-12;
  }
  memset(sb, 0, sizeof(*sb));
  sb->max_bytes = 64ULL * 1024 * 1024;
  sb->max_inodes = 65536;
  sb->cgroupfs = true;
  spinlock_init(&sb->lock);

  vfs_node_t *root = tmpfs_create_root(sb);
  if (!root) {
    kfree(sb);
    vfs_close(mountpoint);
    return (uint64_t)-12;
  }
  const char *name = ctarget;
  for (const char *p = ctarget; *p; p++)
    if (*p == '/')
      name = p + 1;
  strncpy(root->name, name, VFS_NAME_MAX);
  root->name[VFS_NAME_MAX] = '\0';
  // statfs magic decides unified vs legacy in cg_all_unified():
  // tmpfs magic => not unified => ENODATA. Report real cgroup magics.
  static struct vfs_node_ops cgroup1_node_ops;
  static struct vfs_node_ops cgroup2_node_ops;
  if (fstype && strcmp(fstype, "cgroup") == 0) {
    if (root->ops)
      cgroup1_node_ops = *root->ops;
    cgroup1_node_ops.statfs = cgroup1_statfs;
    root->ops = &cgroup1_node_ops;
  } else {
    if (root->ops)
      cgroup2_node_ops = *root->ops;
    cgroup2_node_ops.statfs = cgroup2_statfs;
    root->ops = &cgroup2_node_ops;
  }

  if (vfs_mount_ex(mountpoint, root, "cgroup2", fstype ? fstype : "cgroup2",
                   ctarget) != 0) {
    vfs_close(mountpoint);
    return (uint64_t)-12;
  }
  vfs_close(mountpoint);

  // Stub control files: elogind 252 expects unified hierarchy with usable
  // controllers. Empty controllers => root deemed unusable => hybrid fallback
  // => ENODATA. Pre-populate with fake controller list; writes (e.g. "+cpu"
  // to subtree_control, PIDs to procs) succeed via tmpfs and are ignored.
  // Include v1 names (tasks) so hybrid submounts don't fail on missing files.
  vfs_node_t *cgroup_root = vfs_resolve_path(ctarget);
  if (cgroup_root) {
    cgroup2_populate(cgroup_root, "cpu memory pids\n");
    vfs_close(cgroup_root);
  }
  kprintf("%s", ("[  OK  ] cgroup2 mounted at "));
  kprintf("%s", (ctarget));
  kprintf("%s", (" fstype="));
  kprintf("%s", (fstype ? fstype : "?"));
  kprintf("%s", ("\n"));
  return 0;
}

/* Mount one block filesystem type on `dev` in place.  False leaves
 * mountpoint untouched.  The mount entry and fat/exfat hold their own device
 * references.  ext2/ext4 never free their mount state, which keeps a raw
 * device pointer, so it pins the device for good. */
static bool sys_mount_block_try(struct block_device *dev, vfs_node_t *mountpoint,
                                vfs_node_t *saved, const char *target,
                                const char *type, uint64_t flags,
                                bool exfat_overwrite, const char *data) {
    if (strcmp(type, "vfat") == 0) {
        if (fat_mount_ex(dev, mountpoint, (flags & 1) != 0) != 0)
            return false;
        vfs_mount_inplace(mountpoint, saved, dev, dev->name, "vfat", target, NULL, fat_unmount, fat_live_nodes);
        return true;
    }
    if (strcmp(type, "exfat") == 0) {
        if (exfat_mount(dev, mountpoint, (flags & 1) != 0, exfat_overwrite) != 0)
            return false;
        vfs_mount_inplace(mountpoint, saved, dev, dev->name, "exfat", target, NULL, exfat_unmount, exfat_live_nodes);
        return true;
    }
    if (strcmp(type, "iso9660") == 0) {
        if (iso9660_mount_ex(dev, mountpoint, data) != 0)
            return false;
        vfs_mount_inplace(mountpoint, saved, dev, dev->name, "iso9660", target, NULL, iso9660_unmount, iso9660_live_nodes);
        return true;
    }
    bool ext4 = strcmp(type, "ext4") == 0;
    bool read_only = (flags & 1) != 0 || dev->read_only || !dev->write_sectors;
    if ((ext4 ? ext4_mount(dev, mountpoint, read_only)
              : ext2_mount(dev, mountpoint, read_only)) != 0)
        return false;
    block_ref(dev);
    vfs_mount_inplace(mountpoint, saved, dev, dev->name, type, target, ext4 ? ext4_unmount : ext2_unmount, NULL, NULL);
    return true;
}

/* The runtime-dir service supplies uid, gid and mode in the legacy mount
 * data. Set them before publishing the filesystem so the user manager can
 * open its bus socket as soon as the mount syscall succeeds. */
/* Parse tmpfs mode=/uid=/gid= options. Defaults follow Linux: a sticky,
 * world-writable root owned by the mounting task's fs credentials. bwrap
 * (Steam, Flatpak) mounts an option-less tmpfs as an unprivileged user and
 * then mkdir()s its new root inside it. */
static int tmpfs_parse_root_options(uint64_t data_ptr, uint32_t *mode_out,
                                    uint32_t *uid_out, uint32_t *gid_out) {
    struct thread *cur = sched_get_current();
    uint32_t mode = 01777;
    uint32_t uid = cur ? cur->fsuid : 0, gid = cur ? cur->fsgid : 0;
    if (data_ptr) {
        char options[512];
        long n = strncpy_from_user(options, (const void *)data_ptr, sizeof(options));
        if (n < 0) return -14;
        if ((size_t)n >= sizeof(options)) return -36;
        const char *option = options;
        while (*option) {
            const char *end = option;
            while (*end && *end != ',') end++;
            size_t length = end - option;
            uint32_t *out = NULL;
            unsigned base = 10, prefix = 4;
            uint32_t max = UINT32_MAX - 1;
            if (length >= 5 && !strncmp(option, "mode=", 5)) {
                out = &mode;
                base = 8;
                prefix = 5;
                max = 07777;
            } else if (length >= 4 && !strncmp(option, "uid=", 4)) {
                out = &uid;
            } else if (length >= 4 && !strncmp(option, "gid=", 4)) {
                out = &gid;
            }
            if (out) {
                const char *digit = option + prefix;
                if (digit == end) return -22;
                uint32_t value = 0;
                while (digit < end) {
                    unsigned d = (unsigned)(*digit++ - '0');
                    if (d >= base || value > (max - d) / base) return -22;
                    value = value * base + d;
                }
                *out = value;
            }
            option = *end ? end + 1 : end;
        }
    }
    *mode_out = mode; *uid_out = uid; *gid_out = gid;
    return 0;
}

static int mount_tmpfs_at(vfs_node_t *point, const char *target,
                          uint64_t data_ptr) {
    uint32_t mode, uid, gid;
    int parsed = tmpfs_parse_root_options(data_ptr, &mode, &uid, &gid);
    if (parsed) return parsed;
    if ((point->flags & FS_TYPE_MASK) != FS_DIRECTORY) return -20;
    vfs_node_t *root = tmpfs_create_private_root();
    if (!root) return -12;
    const char *name = strrchr(target, '/');
    strncpy(root->name, name ? name + 1 : target, sizeof(root->name) - 1);
    root->name[sizeof(root->name) - 1] = '\0';
    root->mask = mode;
    root->uid = uid;
    root->gid = gid;
    int result = vfs_mount_ex(point, root, "tmpfs", "tmpfs", target);
    if (result) {
        vfs_close(root);
        return -12;
    }
    return 0;
}

static uint64_t sys_mount(uint64_t source_ptr, uint64_t target_ptr,
                          uint64_t fstype_ptr, uint64_t flags,
                          uint64_t data_ptr, uint64_t a5) {
    (void)a5;

    /* Legacy libc mount magic occupies the propagation-bit range. Linux
     * strips MS_MGC_VAL before interpreting modern mount flags. */
    if ((flags & 0xffff0000ULL) == 0xc0ed0000ULL) flags &= 0xffffULL;

    char source_buf[512], target_buf[512], type_buf[64];
    const char *source = NULL, *target = target_buf, *fstype = NULL;
    if (!target_ptr || !is_user_range((void *)target_ptr, 1)) return (uint64_t)-14;
    long n = strncpy_from_user(target_buf, (void *)target_ptr, sizeof(target_buf));
    if (n < 0) return (uint64_t)-14;
    if ((uint64_t)n >= sizeof(target_buf)) return (uint64_t)-36;
    if (source_ptr) {
        if (!is_user_range((void *)source_ptr, 1)) return (uint64_t)-14;
        n = strncpy_from_user(source_buf, (void *)source_ptr, sizeof(source_buf));
        if (n < 0) return (uint64_t)-14;
        if ((uint64_t)n >= sizeof(source_buf)) return (uint64_t)-36;
        source = source_buf;
    }
    if (fstype_ptr) {
        if (!is_user_range((void *)fstype_ptr, 1)) return (uint64_t)-14;
        n = strncpy_from_user(type_buf, (void *)fstype_ptr, sizeof(type_buf));
        if (n < 0) return (uint64_t)-14;
        if ((uint64_t)n >= sizeof(type_buf)) return (uint64_t)-36;
        fstype = type_buf;
    }

    struct thread *task = sched_get_current();
    /* Inside an owned mount namespace, changes stay in that namespace's
     * table; everything else needs full CAP_SYS_ADMIN. */
    bool ns_ok = vfs_namespace_active() && capability_mount_ns_admin(task);
    if (!ns_ok && !capability_has_init_ns(task, CAP_SYS_ADMIN)) return (uint64_t)-1;
    vfs_node_t *base = task && task->cwd_node ? task->cwd_node : fs_root;
    /* MS_REMOUNT (32): systemd-remount-fs remounts / and fstab entries rw;
     * mounted filesystems are already writable when supported. A bind
     * remount only concerns its own view, never the filesystem. */
    if (flags & 32ULL) {
        vfs_node_t *point = vfs_resolve_path_at(base, target);
        if (!point) return (uint64_t)-2;
        int result = (flags & 0x1000) || vfs_namespace_active() ? 0 :
            vfs_inplace_remount(point, (flags & 1) != 0);
        vfs_close(point);
        return (uint64_t)(int64_t)result;
    }
    if (fstype && (!strcmp(fstype, "fuse") || !strncmp(fstype, "fuse.", 5))) {
        if (!capability_has_init_ns(task, CAP_SYS_ADMIN)) return (uint64_t)-1;
        char options[1024];
        if (!data_ptr) return (uint64_t)-22;
        long length = strncpy_from_user(options, (void *)data_ptr, sizeof(options));
        if (length < 0) return (uint64_t)-14;
        if ((uint64_t)length >= sizeof(options)) return (uint64_t)-36;
        vfs_node_t *point = vfs_resolve_path_at(base, target);
        if (!point) return (uint64_t)-2;
        /* fusermount changes into its target directory and mounts on ".".
         * Keep that lookup semantics but expose the absolute mountpoint. */
        char reported_path[256];
        const char *mount_path = target;
        if (fd_make_path(reported_path, sizeof(reported_path),
                         task ? task->cwd_path : NULL, target))
            mount_path = reported_path;
        int result = fuse_mount_at(point, source, fstype, mount_path, flags, options);
        kprintf("[FUSE] mount path=%s type=%s result=%d\n", mount_path, fstype, result);
        vfs_close(point);
        return (uint64_t)result;
    }
    if (fstype && !strcmp(fstype, "overlay")) {
        char options[1024];
        if (!data_ptr) return (uint64_t)-22;
        long length = strncpy_from_user(options, (void *)data_ptr, sizeof(options));
        if (length < 0) return (uint64_t)-14;
        if ((uint64_t)length >= sizeof(options)) return (uint64_t)-36;
        vfs_node_t *point = vfs_resolve_path_at(base, target);
        if (!point) return (uint64_t)-2;
        /* Absolute mountpoint path for /proc/self/mountinfo, as with FUSE. */
        char reported_path[256];
        const char *mount_path = target;
        if (fd_make_path(reported_path, sizeof(reported_path),
                         task ? task->cwd_path : NULL, target))
            mount_path = reported_path;
        int result = overlay_mount_at(point, mount_path, source, options,
                                      flags, base);
        vfs_close(point);
        return (uint64_t)result;
    }
    /* Namespace mount operations resolve relative to the actual directory
     * handle: after pivot_root the saved textual cwd is deliberately stale. */
    if (vfs_namespace_active()) {
        vfs_node_t *point = vfs_resolve_path_at(base, target);
        if (!point) return (uint64_t)-2;
        int result = -95;
        if (flags & ((1 << 17) | (1 << 18) | (1 << 19) | (1 << 20))) {
            /* Tables are private by construction. Shared propagation needs
             * peer groups, which do not exist: MS_SHARED is accepted as a
             * no-op because systemd-executor re-shares "/" after building
             * every sandbox and fails the unit otherwise. Mounts made later
             * elsewhere will not propagate in. MS_UNBINDABLE stays refused. */
            result = (flags & (1 << 17)) ? -95 : 0;
        } else if (flags & 0x20) {
            result = vfs_namespace_remount(point, flags);
        } else if (flags & 0x2000) {
            vfs_node_t *src = source ? vfs_resolve_path_at(base, source) : NULL;
            result = src ? vfs_namespace_move(src, point) : -2;
            if (src) vfs_close(src);
        } else if (flags & 0x1000) {
            vfs_node_t *src = source ? vfs_resolve_path_at(base, source) : NULL;
            if (!src) result = source ? -2 : -14;
            else {
                result = vfs_namespace_mount(point, src, source, "bind", target, flags);
                vfs_close(src);
            }
        } else if (fstype && (!strcmp(fstype, "tmpfs") || !strcmp(fstype, "ramfs"))) {
            uint32_t mode, uid, gid;
            if ((point->flags & FS_TYPE_MASK) != FS_DIRECTORY) result = -20;
            else if ((result = tmpfs_parse_root_options(data_ptr, &mode, &uid, &gid)) == 0) {
                vfs_node_t *root = tmpfs_create_private_root();
                if (!root) result = -12;
                else {
                    root->mask = mode & 07777;
                    root->uid = uid;
                    root->gid = gid;
                    result = vfs_namespace_mount(point, root, source, fstype, target, flags);
                    vfs_close(root);
                }
            }
        } else if (fstype && !strcmp(fstype, "devpts")) {
            vfs_node_t *root = devpts_create_root();
            result = root ? vfs_namespace_mount(point, root, source, "devpts", target, flags) : -12;
            if (root) vfs_close(root);
        } else if (fstype && !strcmp(fstype, "proc")) {
            vfs_node_t *root = vfs_initial_filesystem("proc");
            result = root ? vfs_namespace_mount(point, root, source, "proc", target, flags) : -19;
            if (root) vfs_close(root);
        } else if (fstype && !strcmp(fstype, "sysfs")) {
            /* sysfs has a single instance, like proc here; systemd sandboxes
             * (ProtectKernelTunables=, PrivateNetwork=) mount a fresh one. */
            vfs_node_t *root = vfs_initial_filesystem("sysfs");
            result = root ? vfs_namespace_mount(point, root, source, "sysfs", target, flags) : -19;
            if (root) vfs_close(root);
        }
        vfs_close(point);
        return (uint64_t)result;
    }
    /* systemd mounts on /proc/self/fd/N (an O_PATH handle on the target).
     * The legacy paths below resolve and record targets by name. */
    char target_canon[256];
    target = mount_canonicalize(target, target_canon, sizeof(target_canon));

    /* Initial-namespace propagation remains private; unsupported mutations
     * are rejected rather than silently claiming isolation or read-only. */
    /* MS_SHARED: same no-op as in a private namespace (see above). */
    if (flags & ((1 << 18) | (1 << 19) | (1 << 20))) return 0;
    if (flags & (0x20 | (1 << 17))) return (uint64_t)-95;
    if (flags & 0x1000) {
        vfs_node_t *src = source ? vfs_resolve_path_at(base, source) : NULL;
        vfs_node_t *point = vfs_resolve_path_at(base, target);
        if (!src || !point) { if (src) vfs_close(src); if (point) vfs_close(point); return (uint64_t)-2; }
        int result = vfs_mount_ex(point, src, source, "bind", target);
        vfs_close(point);
        if (result)
            vfs_close(src);
        return (uint64_t)result;
    }

    /* Pseudo-filesystems handling */
    if (fstype) {
        if (strcmp(fstype, "proc") == 0 ||
            strcmp(fstype, "sysfs") == 0 ||
            strcmp(fstype, "devtmpfs") == 0 ||
            strcmp(fstype, "devfs") == 0) {
            vfs_node_t *mountpoint = vfs_resolve_path(target);
            if (mountpoint) {
                vfs_close(mountpoint);
                return 0;
            }
            return (uint64_t)-2;
        }

        if (strcmp(fstype, "devpts") == 0) {
            vfs_node_t *point = vfs_resolve_path(target);
            if (!point) return (uint64_t)-2;
            if ((point->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
                vfs_close(point);
                return (uint64_t)-20;
            }
            vfs_node_t *root = devpts_create_root();
            if (!root) { vfs_close(point); return (uint64_t)-12; }
            int result = vfs_mount_ex(point, root, source, "devpts", target);
            vfs_close(point);
            /* Initial mounts retain the root's initial reference. */
            if (result) vfs_close(root);
            return (uint64_t)result;
        }

        if (strcmp(fstype, "tmpfs") == 0 || strcmp(fstype, "ramfs") == 0) {
            char tcanon[256];
            const char *ct = mount_canonicalize(target, tcanon, sizeof(tcanon));
            vfs_node_t *mountpoint = vfs_resolve_path(ct);
            if (!mountpoint)
                return (uint64_t)-2;
            if (!strcmp(fstype, "tmpfs")) {
                int result = mount_tmpfs_at(mountpoint, ct, data_ptr);
                vfs_close(mountpoint);
                return (uint64_t)result;
            }
            vfs_close(mountpoint);
            tmpfs_mount_at(ct);
            return 0;
        }

        if (strcmp(fstype, "cgroup2") == 0) {
            return cgroup2_mount_at(target, fstype);
        }

        if (strcmp(fstype, "cgroup") == 0) {
            return cgroup2_mount_at(target, fstype);
        }

        if (strcmp(fstype, "securityfs") == 0 ||
            strcmp(fstype, "debugfs") == 0 ||
            strcmp(fstype, "pstore") == 0 ||
            strcmp(fstype, "configfs") == 0 ||
            strcmp(fstype, "mqueue") == 0 ||
            strcmp(fstype, "fusectl") == 0) {
            vfs_node_t *mountpoint = vfs_resolve_path(target);
            if (mountpoint) {
                vfs_close(mountpoint);
                return 0;
            }
            return (uint64_t)-2;
        }
    }

    /* retain the earlier restricted overwrite mount mode */
    bool exfat_overwrite = false;
    if (fstype && !strcmp(fstype, "exfat") && data_ptr && !(flags & 1)) {
        char option[sizeof("overwrite")];
        long len = strncpy_from_user(option, (const void *)data_ptr, sizeof(option));
        if (len < 0)
            return (uint64_t)-14;
        exfat_overwrite = len == sizeof("overwrite") - 1 &&
                          memcmp(option, "overwrite", sizeof(option)) == 0;
    }
    if (!source)
        return (uint64_t)-14;

    vfs_node_t *mountpoint = vfs_resolve_path(target);
    if (!mountpoint)
        return (uint64_t)-2;
    if ((mountpoint->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
        vfs_close(mountpoint);
        return (uint64_t)-20;
    }

    char data_buf[512];
    const char *mount_data = NULL;
    if (data_ptr) {
        if (!is_user_range((void *)data_ptr, 1)) {
            vfs_close(mountpoint);
            return (uint64_t)-14;
        }
        long dlen = strncpy_from_user(data_buf, (const void *)data_ptr,
                                      sizeof(data_buf));
        if (dlen < 0) {
            vfs_close(mountpoint);
            return (uint64_t)-14;
        }
        if ((uint64_t)dlen >= sizeof(data_buf)) {
            vfs_close(mountpoint);
            return (uint64_t)-36;
        }
        mount_data = data_buf;
    }

    struct block_device *dev = block_get_by_name(source);
    if (!dev) {
        vfs_close(mountpoint);
        return (uint64_t)-6;
    }

    /* The block filesystems adopt mountpoint in place.  Keep the pre-mount
     * image so umount can put the directory back. */
    vfs_node_t *saved = kmalloc(sizeof(vfs_node_t));
    if (!saved) {
        block_put(dev);
        vfs_close(mountpoint);
        return (uint64_t)-12;
    }
    memcpy(saved, mountpoint, sizeof(vfs_node_t));

    static const char *const fat_order[] = {"vfat", NULL};
    static const char *const exfat_order[] = {"exfat", NULL};
    static const char *const iso_order[] = {"iso9660", NULL};
    static const char *const ext4_order[] = {"ext4", "ext2", NULL};
    static const char *const ext2_order[] = {"ext2", "ext4", NULL};
    static const char *const any_order[] = {"ext4", "ext2", "vfat", "exfat", "iso9660", NULL};
    const char *const *order = any_order;
    if (fstype) {
        if (strcmp(fstype, "vfat") == 0 || strcmp(fstype, "fat32") == 0 ||
            strcmp(fstype, "fat16") == 0 || strcmp(fstype, "fat12") == 0 ||
            strcmp(fstype, "msdos") == 0)
            order = fat_order;
        else if (strcmp(fstype, "exfat") == 0)
            order = exfat_order;
        else if (strcmp(fstype, "iso9660") == 0 || strcmp(fstype, "iso") == 0)
            order = iso_order;
        else if (strcmp(fstype, "ext4") == 0)
            order = ext4_order;
        else if (strcmp(fstype, "ext2") == 0 || strcmp(fstype, "ext3") == 0)
            order = ext2_order;
    }

    /* The lookup reference is ours alone; mounts take their own. */
    for (; *order; order++) {
        if (sys_mount_block_try(dev, mountpoint, saved, target, *order,
                                flags, exfat_overwrite, mount_data)) {
            block_put(dev);
            return 0;
        }
    }

    /* All probes failed before touching mountpoint: drop our resolver ref.
     * On success the filesystem adopts the node in place (clearing
     * FS_PERSISTENT), so that reference is what keeps the mounted root alive
     * and must not be dropped. */
    block_put(dev);
    kfree(saved);
    vfs_close(mountpoint);
    return (uint64_t)-22;
}

static uint64_t sys_umount2(uint64_t target_ptr, uint64_t flags,
                            uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
    (void)a3; (void)a4; (void)a5; (void)a6;
    struct thread *task = sched_get_current();
    bool ns_ok = vfs_namespace_active() && capability_mount_ns_admin(task);
    if (!ns_ok && !capability_has_init_ns(task, CAP_SYS_ADMIN)) return (uint64_t)-1;
    char path[512];
    if (!target_ptr || !is_user_range((void *)target_ptr, 1)) return (uint64_t)-14;
    long n = strncpy_from_user(path, (void *)target_ptr, sizeof(path));
    if (n < 0) return (uint64_t)-14;
    if ((uint64_t)n >= sizeof(path)) return (uint64_t)-36;
    vfs_node_t *point = vfs_resolve_path_at(task && task->cwd_node ? task->cwd_node : fs_root, path);
    if (!point) return (uint64_t)-2;
    int result;
    if (fuse_is_root(point)) {
        if (!capability_has_init_ns(task, CAP_SYS_ADMIN)) {
            vfs_close(point);
            return (uint64_t)-1;
        }
        result = !(flags & 2) && fuse_mount_busy(point) ? -16 :
            vfs_initial_unmount(point, (unsigned)flags);
        if (!result) fuse_detach_mount(point);
        kprintf("[FUSE] umount2 path=%s flags=0x%llx comm=%s result=%d\n", path,
                (unsigned long long)flags, task ? task->comm : "?", result);
    } else if (overlay_is_mount_root(point) && !vfs_namespace_active()) {
        /* Initial-namespace overlay roots are ordinary mount-table roots
         * (not in-place block mounts): detach like FUSE roots. The
         * refcount check inside vfs_initial_unmount() reports EBUSY
         * while files below the mount are open. */
        result = vfs_initial_unmount(vfs_backing_node(point),
                                     (unsigned)flags);
    } else if (vfs_namespace_active()) result = vfs_namespace_umount(point, (unsigned)flags);
    else {
        if (!capability_has_init_ns(task, CAP_SYS_ADMIN)) result = -1;
        else if (vfs_initial_is_tmpfs_root(point))
            result = vfs_initial_unmount(point, (unsigned)flags);
        else result = vfs_inplace_unmount(point, (unsigned)flags);
    }
    vfs_close(point);
    return (uint64_t)result;
}

void syscall_register_fd(void) {
  syscall_register(SYS_READ, sys_read);
  syscall_register(SYS_WRITE, sys_write);
  syscall_register(SYS_PREAD64, sys_pread64);
  syscall_register(SYS_PWRITE64, sys_pwrite64);
  syscall_register(SYS_READV, sys_readv);
  syscall_register(SYS_WRITEV, sys_writev);
  syscall_register(SYS_PREADV, sys_preadv);
  syscall_register(SYS_PWRITEV, sys_pwritev);
  syscall_register(SYS_OPEN, sys_open);
  syscall_register(SYS_CREAT, sys_creat);
  syscall_register(SYS_OPENAT, sys_openat);
  syscall_register(437, sys_openat2);
  syscall_register(442, sys_mount_setattr);
  syscall_register(SYS_CLOSE, sys_close);
  syscall_register(SYS_CLOSE_RANGE, sys_close_range);
  syscall_register(SYS_DUP, sys_dup);
  syscall_register(SYS_DUP2, sys_dup2);
  syscall_register(SYS_DUP3, sys_dup3);
  syscall_register(SYS_LSEEK, sys_lseek);
  syscall_register(SYS_FCNTL, sys_fcntl);
  syscall_register(SYS_FTRUNCATE, sys_ftruncate);
  syscall_register(SYS_FALLOCATE, sys_fallocate);
  syscall_register(SYS_FLOCK, sys_flock);
  syscall_register(SYS_FSYNC, sys_fsync);
  syscall_register(SYS_FDATASYNC, sys_fdatasync);
  syscall_register(SYS_SYNC, sys_sync);
  syscall_register(SYS_SYNCFS, sys_syncfs);
  syscall_register(SYS_SYNC_FILE_RANGE, sys_sync_file_range);
  syscall_register(SYS_MOUNT, sys_mount);
  syscall_register(SYS_UMOUNT2, sys_umount2);
  syscall_register(SYS_SENDFILE, sys_sendfile);
  syscall_register(SYS_COPY_FILE_RANGE, sys_copy_file_range);
  syscall_register(SYS_SPLICE, sys_splice);
  syscall_register(SYS_FADVISE64, sys_fadvise64);
  syscall_register(SYS_READAHEAD, sys_readahead);
}
