#include "sys_fs_internal.h"
#ifndef AT_SYMLINK_NOFOLLOW
#define AT_SYMLINK_NOFOLLOW 0x100  /* fchmodat2 / fstatat: do not follow symlinks */
#endif
/* faccessat2 flag namespace (shares the 0x200 value with AT_REMOVEDIR,
 * which lives in the unlinkat namespace): use effective IDs for the check. */
#define AT_EACCESS          0x200

// ---------------------------------------------------------------------------
// chmod / chown / fchmod / fchmodat / fchownat
// ---------------------------------------------------------------------------

static uint64_t sys_chmod(uint64_t pathname_ptr, uint64_t mode, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    char path[512];
    int err = fs_copy_user_path((const char *)pathname_ptr, path, sizeof(path));
    if (err < 0) return (uint64_t)err;
    struct thread *t = sched_get_current();
    vfs_node_t *base  = (t && t->cwd_node && path[0] != '/') ? t->cwd_node : fs_root;
    vfs_node_t *base_owned = NULL;
    vfs_node_t *node = vfs_resolve_path_at(base, path);
    if (!node) {
        if (base_owned) vfs_close(base_owned);
        return (uint64_t)-2;
    }
    if (t && !capability_has(t, CAP_FOWNER) && t->fsuid != node->uid) {
        vfs_close(node);
        if (base_owned) vfs_close(base_owned);
        return (uint64_t)-1;
    }
    int rc = vfs_chmod(node, (uint16_t)mode);
    vfs_close(node);
    if (base_owned) vfs_close(base_owned);
    return rc;
}

/* Return an owned node for metadata operations. Empty paths address the fd
 * itself (including O_PATH handles); nofollow applies only to the final link. */
static vfs_node_t *metadata_node_at(int dirfd, const char *user_path, unsigned flags,
                                    int *error) {
    struct thread *t = sched_get_current();
    char path[512];
    int err = fs_copy_user_path(user_path, path, sizeof(path));
    if (err < 0) { *error = err; return NULL; }
    if (!path[0] && !(flags & AT_EMPTY_PATH)) {
        *error = -2;
        return NULL;
    }
    vfs_node_t *base;
    if (path[0] == '/' || dirfd == AT_FDCWD) {
        base = path[0] == '/' ? fs_root
               : (t && t->cwd_node ? t->cwd_node : fs_root);
        vfs_node_ref(base);
    } else {
        base = fd_node_get(t, (uint64_t)(unsigned)dirfd);
        if (!base) { *error = -9; return NULL; }
    }
    if (!path[0]) return base;
    if ((base->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
        vfs_close(base);
        *error = -20;
        return NULL;
    }
    vfs_node_t *node = (flags & AT_SYMLINK_NOFOLLOW)
        ? vfs_resolve_symlink_node(base, path)
        : vfs_resolve_path_at(base, path);
    vfs_close(base);
    if (!node) *error = -2;
    return node;
}

static uint64_t chown_node(vfs_node_t *node, uint32_t owner, uint32_t group) {
    struct thread *t = sched_get_current();
    uint32_t uid = owner == UINT32_MAX ? node->uid : owner;
    uint32_t gid = group == UINT32_MAX ? node->gid : group;
    if (t && !capability_has(t, CAP_CHOWN) &&
        (t->fsuid != node->uid || uid != node->uid || !vfs_in_group(gid)))
        return (uint64_t)-1;
    if ((uid != node->uid || gid != node->gid) && (node->mask & 06000) &&
        (node->flags & FS_TYPE_MASK) != FS_SYMLINK)
        if (vfs_chmod(node, (uint16_t)(node->mask & ~06000)) != 0)
            return (uint64_t)-1;
    return vfs_chown(node, uid, gid) == 0 ? 0 : (uint64_t)-1;
}

static uint64_t do_chownat(int dirfd, const char *path, uint32_t owner,
                            uint32_t group, unsigned flags) {
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) return (uint64_t)-22;
    int error = 0;
    vfs_node_t *node = metadata_node_at(dirfd, path, flags, &error);
    if (!node) return (uint64_t)error;
    uint64_t result = chown_node(node, owner, group);
    vfs_close(node);
    return result;
}

static uint64_t sys_chown(uint64_t pathname_ptr, uint64_t owner,
                           uint64_t group, uint64_t a3, uint64_t a4,
                           uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    return do_chownat(AT_FDCWD, (const char *)pathname_ptr, owner, group, 0);
}

static uint64_t sys_fchown(uint64_t fd, uint64_t owner, uint64_t group,
                            uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    vfs_node_t *node = fd_node_get(sched_get_current(), fd);
    if (!node) return (uint64_t)-9;
    uint64_t result = chown_node(node, owner, group);
    vfs_close(node);
    return result;
}

static uint64_t sys_lchown(uint64_t pathname_ptr, uint64_t owner,
                            uint64_t group, uint64_t a3, uint64_t a4,
                            uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    return do_chownat(AT_FDCWD, (const char *)pathname_ptr, owner, group,
                      AT_SYMLINK_NOFOLLOW);
}

static uint64_t sys_fchmod(uint64_t fd, uint64_t mode, uint64_t a2,
                            uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct thread *t = sched_get_current();
    if (!FD_IN_RANGE(t, fd) || !fd_is_valid_node(t->files->fds[fd])) return (uint64_t)-9;
    if (!capability_has(t, CAP_FOWNER) && t->fsuid != t->files->fds[fd]->uid) return (uint64_t)-1;
    return (uint64_t)vfs_chmod(t->files->fds[fd], (uint16_t)mode);
}

static uint64_t sys_fchmodat(uint64_t dirfd, uint64_t pathname_ptr,
                              uint64_t mode, uint64_t flags, uint64_t a4,
                              uint64_t a5) {
    (void)flags; (void)a4; (void)a5;
    char path[512];
    int err = fs_copy_user_path((const char *)pathname_ptr, path, sizeof(path));
    if (err < 0) return (uint64_t)err;
    struct thread *t = sched_get_current();
    vfs_node_t *base  = fs_root;
    vfs_node_t *base_owned = NULL;
    if (path[0] != '/') {
        if ((int)dirfd == AT_FDCWD) {
            base = (t && t->cwd_node) ? t->cwd_node : fs_root;
        } else {
            if (!FD_IN_RANGE(t, dirfd) || !fd_is_valid_node(t->files->fds[dirfd])) return (uint64_t)-9;
            base = t->files->fds[dirfd];
        }
    }
    vfs_node_t *node = vfs_resolve_path_at(base, path);
    if (!node) {
        if (base_owned) vfs_close(base_owned);
        return (uint64_t)-2;
    }
    if (t && !capability_has(t, CAP_FOWNER) && t->fsuid != node->uid) {
        vfs_close(node);
        if (base_owned) vfs_close(base_owned);
        return (uint64_t)-1;
    }
    int rc = vfs_chmod(node, (uint16_t)mode);
    vfs_close(node);
    if (base_owned) vfs_close(base_owned);
    return rc;
}

// fchmodat2 — Linux 6.6+ (syscall 452)
// Identical to fchmodat(268) but the flags argument is officially supported.
// AT_SYMLINK_NOFOLLOW (0x100): do not chmod a symlink's target; instead operate
// on the symlink node itself (which on most filesystems is a no-op/EOPNOTSUPP).
static uint64_t sys_fchmodat2(uint64_t dirfd, uint64_t pathname_ptr,
                               uint64_t mode, uint64_t flags,
                               uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) return (uint64_t)-22;
    int error = 0;
    vfs_node_t *node = metadata_node_at((int)dirfd,
        (const char *)pathname_ptr, (unsigned)flags, &error);
    if (!node) return (uint64_t)error;
    struct thread *t = sched_get_current();
    uint64_t result;
    if ((node->flags & FS_TYPE_MASK) == FS_SYMLINK)
        result = (uint64_t)-95; // Linux does not change symlink permissions.
    else if (t && !capability_has(t, CAP_FOWNER) && t->fsuid != node->uid)
        result = (uint64_t)-1;
    else
        result = (uint64_t)vfs_chmod(node, (uint16_t)mode);
    vfs_close(node);
    return result;
}

static uint64_t sys_fchownat(uint64_t dirfd, uint64_t pathname_ptr,
                              uint64_t owner, uint64_t group, uint64_t flags,
                              uint64_t a5) {
    (void)a5;
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) return (uint64_t)-22;
    return do_chownat((int)dirfd, (const char *)pathname_ptr, owner, group,
                      (unsigned)flags);
}

// ---------------------------------------------------------------------------
// access / faccessat2
// ---------------------------------------------------------------------------

static uint64_t do_sys_access(int dirfd, const char *user_path, uint64_t mode,
                               int flags) {
    struct thread *t = sched_get_current();
    if (t) t->last_access_nonexec_probe = false;
    // faccessat2 accepts only these flag bits (access/faccessat pass 0);
    // anything else is EINVAL, matching Linux.
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EACCESS | AT_EMPTY_PATH))
        return (uint64_t)-22;
    char path[512];
    int err = fs_copy_user_path(user_path, path, sizeof(path));
    if (err < 0) return (uint64_t)err;
    // AT_EACCESS selects effective-ID semantics, which is what vfs_access()
    // already keys off (fsuid/fsgid). Plain access() per POSIX uses real
    // IDs; for setuid processes this is a known minor deviation (behavior
    // matches EACCESS). Non-setuid processes are unaffected (ids equal).

    vfs_node_t *node  = NULL;
    bool node_owned = false;
    vfs_node_t *base_owned = NULL;

    // AT_EMPTY_PATH with an empty path operates on dirfd itself — the O_PATH
    // fd accessibility probe. AT_FDCWD + "" means the cwd. The node is
    // borrowed (fd table / fs_root) except for the resolved-cwd case.
    if ((flags & AT_EMPTY_PATH) && path[0] == '\0') {
        if (dirfd == AT_FDCWD) {
            node = (t && t->cwd_node) ? t->cwd_node : fs_root;
        } else {
            if (!FD_IN_RANGE(t, dirfd) || !fd_is_valid_node(t->files->fds[dirfd]))
                return (uint64_t)-9; // EBADF
            node = t->files->fds[dirfd]; // borrowed; must not close
        }
    } else if (path[0] == '/') {
        node = (flags & AT_SYMLINK_NOFOLLOW)
               ? vfs_resolve_symlink_node(fs_root, path)
               : vfs_resolve_path_at(fs_root, path);
        node_owned = node != NULL;
        /* Dynamic /dev nodes (ttyN, ptmx, pts/N, dri/cardN) are not in the
         * VFS tree; open() and stat() find them through fb_lookup_device, so
         * access() must too. systemd's ConditionPathExists=/dev/tty1 (the
         * login unit) is an faccessat() probe. Borrowed node: no ref. */
        if (!node && strncmp(path, "/dev/", 5) == 0)
            node = fb_lookup_device((char *)path + 5);
    }

    if (!node) {
        vfs_node_t *base_dir = fs_root;
        if (dirfd == AT_FDCWD) {
            base_dir = (t && t->cwd_node) ? t->cwd_node : fs_root;
        } else {
            if (!FD_IN_RANGE(t, dirfd) || !fd_is_valid_node(t->files->fds[dirfd]))
                return (uint64_t)-9;
            base_dir = t->files->fds[dirfd];
            if ((base_dir->flags & FS_TYPE_MASK) != FS_DIRECTORY)
                return (uint64_t)-20;
        }
        node = (flags & AT_SYMLINK_NOFOLLOW)
               ? vfs_resolve_symlink_node(base_dir, path)
               : vfs_resolve_path_at(base_dir, path);
        node_owned = node != NULL;
    }
    if (!node) {
        if (base_owned) vfs_close(base_owned);
        return (uint64_t)-2;
    }

    if (mode & ~7) {
        if (node_owned) vfs_close(node);
        if (base_owned) vfs_close(base_owned);
        return (uint64_t)-22;
    }
    if (mode && !vfs_access(node, (uint32_t)mode)) {
        /* A negative executable-file query is normal Qt metadata collection.
         * Tag only a resolved regular file with no execute bits, never a
         * directory search denial or a read/write failure. Diagnostics must
         * not resolve paths again to infer this after releasing the node. */
        if (t && mode == 1 && (node->flags & FS_TYPE_MASK) == FS_FILE &&
            !(node->mask & 0111))
            t->last_access_nonexec_probe = true;
        if (node_owned) vfs_close(node);
        if (base_owned) vfs_close(base_owned);
        return (uint64_t)-13;
    }
    if (node_owned) vfs_close(node);
    if (base_owned) vfs_close(base_owned);
    return 0;
}

static uint64_t sys_access(uint64_t pathname_ptr, uint64_t mode, uint64_t a2,
                            uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    return do_sys_access(AT_FDCWD, (const char *)pathname_ptr, mode, 0);
}

static uint64_t sys_faccessat(uint64_t dirfd, uint64_t pathname_ptr,
                              uint64_t mode, uint64_t a3, uint64_t a4,
                              uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    return do_sys_access((int)dirfd, (const char *)pathname_ptr, mode, 0);
}

static uint64_t sys_faccessat2(uint64_t dirfd, uint64_t pathname_ptr,
                                uint64_t mode, uint64_t flags, uint64_t a4,
                                uint64_t a5) {
    (void)a4; (void)a5;
    return do_sys_access((int)dirfd, (const char *)pathname_ptr, mode, (int)flags);
}

// ---------------------------------------------------------------------------
// chdir / fchdir
// ---------------------------------------------------------------------------

static uint64_t sys_fchdir(uint64_t fd, uint64_t a2, uint64_t a3, uint64_t a4,
                            uint64_t a5, uint64_t a6) {
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    struct thread *t = sched_get_current();
    if (!FD_IN_RANGE(t, fd) || !fd_is_valid_node(t->files->fds[fd])) return (uint64_t)-9;
    if ((t->files->fds[fd]->flags & FS_TYPE_MASK) != FS_DIRECTORY) return (uint64_t)-20;
    if (!vfs_access(t->files->fds[fd], 1)) return (uint64_t)-13;

    const char *fd_path = fd_path_value(t, (int)fd);
    if (fd_path && fd_path[0]) {
        vfs_node_t *node = t->files->fds[fd];
        vfs_open(node);
        sched_set_cwd(t, node, fd_path);
        return 0;
    }
    return (uint64_t)-9;
}

// ---------------------------------------------------------------------------
// chroot: change the task root used by every absolute and symlink lookup.
// ---------------------------------------------------------------------------

static uint64_t sys_chroot(uint64_t path_ptr, uint64_t a1, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    if (!path_ptr) return (uint64_t)-14; // EFAULT
    char path[512];
    if (!is_user_range((void *)path_ptr, 1)) return (uint64_t)-14;
    long copied = strncpy_from_user(path, (void *)path_ptr, sizeof(path));
    if (copied < 0) return (uint64_t)-14;
    if ((uint64_t)copied >= sizeof(path)) return (uint64_t)-36;
    size_t len = (size_t)copied;
    if (len == 0) return (uint64_t)-2; // ENOENT
    if (len >= 4096) return (uint64_t)-36; // ENAMETOOLONG
    struct thread *task = sched_get_current();
    if (!capability_has(task, CAP_SYS_CHROOT)) return (uint64_t)-1;
    vfs_node_t *node = vfs_resolve_path_at(task && task->cwd_node ? task->cwd_node : fs_root, path);
    if (!node) return (uint64_t)-2;
    int result = (node->flags & FS_TYPE_MASK) == FS_DIRECTORY ? vfs_namespace_chroot(node) : -20;
    vfs_close(node);
    return (uint64_t)result;
}

// ---------------------------------------------------------------------------
// pivot_root: change the root mount
// ---------------------------------------------------------------------------
static uint64_t sys_pivot_root(uint64_t new_root_ptr, uint64_t put_old_ptr,
                               uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
    (void)a3; (void)a4; (void)a5; (void)a6;
    if (!new_root_ptr || !put_old_ptr) return (uint64_t)-14; // EFAULT
    char new_root[512], put_old[512];
    if (!is_user_range((void *)new_root_ptr, 1) || !is_user_range((void *)put_old_ptr, 1)) return (uint64_t)-14;
    long n = strncpy_from_user(new_root, (void *)new_root_ptr, sizeof(new_root));
    if (n < 0) return (uint64_t)-14;
    if ((uint64_t)n >= sizeof(new_root)) return (uint64_t)-36;
    n = strncpy_from_user(put_old, (void *)put_old_ptr, sizeof(put_old));
    if (n < 0) return (uint64_t)-14;
    if ((uint64_t)n >= sizeof(put_old)) return (uint64_t)-36;

    struct thread *task = sched_get_current();
    /* pivot_root only rewrites the caller's own mount namespace, so the same
     * rule as mount() applies: owning that namespace is enough. bwrap (Steam,
     * Flatpak) keeps the host network, so it never owns a net namespace and
     * cannot get the full CAP_SYS_ADMIN that capability_has() demands. */
    bool ns_ok = vfs_namespace_active() && capability_mount_ns_admin(task);
    if (!ns_ok && !capability_has_init_ns(task, CAP_SYS_ADMIN)) return (uint64_t)-1;
    vfs_node_t *base = task && task->cwd_node ? task->cwd_node : fs_root;
    vfs_node_t *n_node = vfs_resolve_path_at(base, new_root);
    if (!n_node) return (uint64_t)-2;
    vfs_node_t *o_node = vfs_resolve_path_at(base, put_old);
    if (!o_node) { vfs_close(n_node); return (uint64_t)-2; }
    int result = ((n_node->flags & FS_TYPE_MASK) != FS_DIRECTORY ||
                  (o_node->flags & FS_TYPE_MASK) != FS_DIRECTORY) ? -20
                   : vfs_namespace_pivot(n_node, o_node);
    vfs_close(n_node); vfs_close(o_node);
    return (uint64_t)result;
}

// ---------------------------------------------------------------------------
// utimensat / futimesat / utimes / utime
// ---------------------------------------------------------------------------

struct sys_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

struct sys_timeval {
    int64_t tv_sec;
    int64_t tv_usec;
};

struct sys_utimbuf {
    int64_t actime;
    int64_t modtime;
};

#define UTIMENS_NOW  ((1l << 30) - 1l)
#define UTIMENS_OMIT ((1l << 30) - 2l)

static int vfs_set_node_times(vfs_node_t *node, uint32_t atime, uint32_t mtime) {
    if (!node) return -1;
    if (vfs_attributes_readonly(node)) return -30;
    struct thread *task = sched_get_current();
    if (task && task->fsuid != node->uid && !capability_has(task, CAP_FOWNER) && !vfs_access(node, 2)) return -13;
    node->atime = atime;
    node->mtime = mtime;
    node = vfs_backing_node(node);
    node->atime = atime; node->mtime = mtime;
    if (fuse_is_inode(node))
        return fuse_set_times(node, atime, mtime);

    extern int ext2_statfs_impl(vfs_node_t *, struct statfs_buf *);
    extern int ext4_statfs_impl(vfs_node_t *, struct statfs_buf *);
    extern int exfat_statfs_impl(vfs_node_t *, struct statfs_buf *);
    statfs_type_t sfs = VFS_OP(node, statfs);
    if (sfs) {
        if (sfs == ext2_statfs_impl || sfs == ext4_statfs_impl) {
            extern int ext2_utime_impl(vfs_node_t *node, uint32_t atime, uint32_t mtime);
            ext2_utime_impl(node, atime, mtime);
        } else if (sfs == exfat_statfs_impl) {
            extern int exfat_utime_impl(vfs_node_t *node, uint32_t atime, uint32_t mtime);
            int rc = exfat_utime_impl(node, atime, mtime);
            if (rc < 0)
                return rc;
        }
    }
    return 0;
}

static uint64_t do_utimensat_impl(uint64_t dirfd, uint64_t pathname,
                                  const struct sys_timespec *ts_in,
                                  bool have_times, uint64_t flags) {
    char path[512];
    path[0] = '\0';
    if (pathname) {
        int err = fs_copy_user_path((const char *)pathname, path, sizeof(path));
        if (err < 0)
            return (uint64_t)(int64_t)err;
    }
    struct thread *t = sched_get_current();
    vfs_node_t *node = NULL;
    vfs_node_t *base_owned = NULL;

    if (path[0] == '\0') {
        if ((int)dirfd == AT_FDCWD) {
            node = (t && t->cwd_node) ? t->cwd_node : fs_root;
            vfs_node_ref(node);
        } else if (FD_IN_RANGE(t, (int)dirfd) && fd_is_valid_node(t->files->fds[(int)dirfd])) {
            node = t->files->fds[(int)dirfd];
            vfs_node_ref(node);
        } else {
            return (uint64_t)-9; // EBADF
        }
    } else {
        vfs_node_t *base = fs_root;
        if (path[0] != '/') {
            if ((int)dirfd == AT_FDCWD) {
                base = (t && t->cwd_node) ? t->cwd_node : fs_root;
            } else {
                if (!FD_IN_RANGE(t, (int)dirfd) || !fd_is_valid_node(t->files->fds[(int)dirfd]))
                    return (uint64_t)-9; // EBADF
                base = t->files->fds[(int)dirfd];
            }
        }
        if (flags & AT_SYMLINK_NOFOLLOW) {
            node = vfs_resolve_symlink_node(base, path);
        } else {
            node = vfs_resolve_path_at(base, (char *)path);
        }
        if (base_owned)
            vfs_close(base_owned);
        if (!node)
            return (uint64_t)-2; // ENOENT
    }

    extern uint64_t rtc_get_boot_timestamp(void);
    extern uint64_t lapic_timer_get_ms(void);
    uint64_t now_sec = rtc_get_boot_timestamp() + (lapic_timer_get_ms() / 1000);
    uint32_t atime = node->atime;
    uint32_t mtime = node->mtime;

    if (!have_times || !ts_in) {
        atime = (uint32_t)now_sec;
        mtime = (uint32_t)now_sec;
    } else {
        if (ts_in[0].tv_nsec == UTIMENS_NOW) {
            atime = (uint32_t)now_sec;
        } else if (ts_in[0].tv_nsec != UTIMENS_OMIT) {
            atime = (uint32_t)ts_in[0].tv_sec;
        }
        if (ts_in[1].tv_nsec == UTIMENS_NOW) {
            mtime = (uint32_t)now_sec;
        } else if (ts_in[1].tv_nsec != UTIMENS_OMIT) {
            mtime = (uint32_t)ts_in[1].tv_sec;
        }
    }

    int result = vfs_set_node_times(node, atime, mtime);
    vfs_close(node);
    return (uint64_t)result;
}

static uint64_t sys_utimensat(uint64_t dirfd, uint64_t pathname, uint64_t times,
                               uint64_t flags, uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    if (times) {
        if (!is_user_ptr(times)) return (uint64_t)-14;
        struct sys_timespec ts[2];
        struct thread *caller = sched_get_current();
        if (caller && caller->seccomp_compat_dispatch) {
            /* i386 utimensat (320) takes two 32-bit {sec, nsec} pairs. */
            int32_t t32[4];
            if (copy_from_user(t32, (const void *)times, sizeof(t32)) != 0)
                return (uint64_t)-14;
            for (int i = 0; i < 2; i++) {
                ts[i].tv_sec = t32[i * 2];
                ts[i].tv_nsec = t32[i * 2 + 1];
            }
        } else if (copy_from_user(ts, (const void *)times, sizeof(ts)) != 0) {
            return (uint64_t)-14;
        }
        return do_utimensat_impl(dirfd, pathname, ts, true, flags);
    }
    return do_utimensat_impl(dirfd, pathname, NULL, false, flags);
}

static uint64_t sys_futimesat(uint64_t dirfd, uint64_t pathname, uint64_t times,
                               uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    if (!pathname) return (uint64_t)-14;
    if (times) {
        if (!is_user_ptr(times)) return (uint64_t)-14;
        struct sys_timeval tv[2];
        if (copy_from_user(tv, (const void *)times, sizeof(tv)) != 0)
            return (uint64_t)-14;
        struct sys_timespec ts[2];
        ts[0].tv_sec = tv[0].tv_sec;
        ts[0].tv_nsec = tv[0].tv_usec * 1000;
        ts[1].tv_sec = tv[1].tv_sec;
        ts[1].tv_nsec = tv[1].tv_usec * 1000;
        return do_utimensat_impl(dirfd, pathname, ts, true, 0);
    }
    return do_utimensat_impl(dirfd, pathname, NULL, false, 0);
}

static uint64_t sys_utimes(uint64_t pathname, uint64_t times, uint64_t a2,
                            uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    return sys_futimesat((uint64_t)AT_FDCWD, pathname, times, 0, 0, 0);
}

static uint64_t sys_utime(uint64_t pathname, uint64_t times, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    if (!pathname) return (uint64_t)-14;
    if (times) {
        if (!is_user_ptr(times)) return (uint64_t)-14;
        struct sys_utimbuf ub;
        if (copy_from_user(&ub, (const void *)times, sizeof(ub)) != 0)
            return (uint64_t)-14;
        struct sys_timespec ts[2];
        ts[0].tv_sec = ub.actime;
        ts[0].tv_nsec = 0;
        ts[1].tv_sec = ub.modtime;
        ts[1].tv_nsec = 0;
        return do_utimensat_impl((uint64_t)AT_FDCWD, pathname, ts, true, 0);
    }
    return do_utimensat_impl((uint64_t)AT_FDCWD, pathname, NULL, false, 0);
}

// ---------------------------------------------------------------------------
// name_to_handle_at / open_by_handle_at
// Returning -EOPNOTSUPP (95) tells elogind/systemd to fallback to stat/fstat.
// ---------------------------------------------------------------------------

static uint64_t sys_name_to_handle_at(uint64_t dfd, uint64_t name, uint64_t handle,
                                      uint64_t mount_id, uint64_t flags, uint64_t a5) {
    (void)dfd; (void)name; (void)handle; (void)mount_id; (void)flags; (void)a5;
    return (uint64_t)(-(int64_t)95);
}

static uint64_t sys_open_by_handle_at(uint64_t mountdirfd, uint64_t handle, uint64_t flags,
                                      uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)mountdirfd; (void)handle; (void)flags; (void)a3; (void)a4; (void)a5;
    return (uint64_t)(-(int64_t)95);
}

static uint64_t sys_nosys_mount_api(uint64_t a0, uint64_t a1, uint64_t a2,
                                    uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return (uint64_t)(-(int64_t)38);
}

// ---------------------------------------------------------------------------
// Disk Quota syscalls (quotactl, quotactl_fd)
// ---------------------------------------------------------------------------

// quotactl: syscall 179
static uint64_t sys_quotactl(uint64_t cmd_val, uint64_t special_ptr,
                            uint64_t id_val, uint64_t addr_ptr,
                            uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    uint32_t cmd = (uint32_t)cmd_val;
    uint32_t subcmd = cmd >> 8;
    (void)id_val;

    // Validate special pathname if provided
    if (special_ptr) {
        if (!is_user_ptr(special_ptr))
            return (uint64_t)-14; // EFAULT
    } else {
        // Q_SYNC allows a NULL special to sync all filesystems; other commands require special
        if (subcmd != 0x800001 /* Q_SYNC */ && subcmd != (('X' << 8) | 7) /* Q_XQUOTASYNC */)
            return (uint64_t)-14; // EFAULT
    }

    // Validate addr pointer if command returns data to user
    if (subcmd == 0x800007 /* Q_GETQUOTA */ ||
        subcmd == 0x800005 /* Q_GETINFO */ ||
        subcmd == 0x800009 /* Q_GETNEXTQUOTA */ ||
        subcmd == (('X' << 8) | 3) /* Q_XGETQUOTA */ ||
        subcmd == (('X' << 8) | 5) /* Q_XGETQSTAT */ ||
        subcmd == (('X' << 8) | 8) /* Q_XGETQSTATV */ ||
        subcmd == (('X' << 8) | 9) /* Q_XGETNEXTQUOTA */) {
        if (!addr_ptr || !is_user_ptr(addr_ptr))
            return (uint64_t)-14; // EFAULT
        // Quotas are not active on this filesystem.
        // Returning ESRCH indicates to callers (Firefox Cache2, glibc, coreutils)
        // that no quota limits are configured on this filesystem.
        return (uint64_t)-3; // ESRCH
    }

    if (subcmd == 0x800001 /* Q_SYNC */ || subcmd == (('X' << 8) | 7) /* Q_XQUOTASYNC */) {
        return 0; // No-op success for syncing unmetered filesystems
    }

    struct thread *current = sched_get_current();
    if (current && current->euid != 0) {
        return (uint64_t)-1; // EPERM for administrative quota commands
    }

    return (uint64_t)-95; // ENOTSUP / EOPNOTSUPP: Quota operations not supported
}

// quotactl_fd: syscall 443
static uint64_t sys_quotactl_fd(uint64_t fd_val, uint64_t cmd_val,
                               uint64_t id_val, uint64_t addr_ptr,
                               uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    struct thread *current = sched_get_current();
    if (!current)
        return (uint64_t)-9; // EBADF
    int fd = (int)fd_val;
    if (!FD_IN_RANGE(current, fd) || !fd_is_valid_node(current->files->fds[fd]))
        return (uint64_t)-9; // EBADF

    uint32_t cmd = (uint32_t)cmd_val;
    uint32_t subcmd = cmd >> 8;
    (void)id_val;

    if (subcmd == 0x800007 /* Q_GETQUOTA */ ||
        subcmd == 0x800005 /* Q_GETINFO */ ||
        subcmd == 0x800009 /* Q_GETNEXTQUOTA */ ||
        subcmd == (('X' << 8) | 3) /* Q_XGETQUOTA */ ||
        subcmd == (('X' << 8) | 5) /* Q_XGETQSTAT */ ||
        subcmd == (('X' << 8) | 8) /* Q_XGETQSTATV */ ||
        subcmd == (('X' << 8) | 9) /* Q_XGETNEXTQUOTA */) {
        if (!addr_ptr || !is_user_ptr(addr_ptr))
            return (uint64_t)-14; // EFAULT
        return (uint64_t)-3; // ESRCH
    }

    if (subcmd == 0x800001 /* Q_SYNC */ || subcmd == (('X' << 8) | 7) /* Q_XQUOTASYNC */) {
        return 0;
    }

    if (current->euid != 0) {
        return (uint64_t)-1; // EPERM
    }

    return (uint64_t)-95; // ENOTSUP
}

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------

void syscall_register_fs(void) {
    syscall_register(SYS_MKDIR,      sys_mkdir);
    syscall_register(SYS_MKDIRAT,    sys_mkdirat);
    syscall_register(SYS_MKNOD,      sys_mknod);
    syscall_register(SYS_MKNODAT,    sys_mknodat);
    syscall_register(SYS_UNLINK,     sys_unlink);
    syscall_register(SYS_UNLINKAT,   sys_unlinkat);
    syscall_register(SYS_RMDIR,      sys_rmdir);
    syscall_register(SYS_RENAME,     sys_rename);
    syscall_register(SYS_RENAMEAT,   sys_renameat);
    syscall_register(SYS_RENAMEAT2,  sys_renameat2);
    syscall_register(SYS_SYMLINK,    sys_symlink);
    syscall_register(SYS_SYMLINKAT,  sys_symlinkat);
    syscall_register(SYS_READLINK,   sys_readlink);
    syscall_register(SYS_READLINKAT, sys_readlinkat);
    syscall_register(SYS_LINK,       sys_link);
    syscall_register(SYS_LINKAT,     sys_linkat);
    syscall_register(SYS_CHMOD,      sys_chmod);
    syscall_register(SYS_CHOWN,      sys_chown);
    syscall_register(SYS_FCHOWN,     sys_fchown);
    syscall_register(SYS_LCHOWN,     sys_lchown);
    syscall_register(SYS_FCHMOD,     sys_fchmod);
    syscall_register(SYS_FCHMODAT,   sys_fchmodat);
    syscall_register(SYS_FCHMODAT2,  sys_fchmodat2);
    syscall_register(SYS_FCHOWNAT,   sys_fchownat);
    syscall_register(SYS_ACCESS,     sys_access);
    syscall_register(SYS_FACCESSAT,  sys_faccessat);
    syscall_register(SYS_FACCESSAT2, sys_faccessat2);
    syscall_register(SYS_FCHDIR,     sys_fchdir);
    syscall_register(SYS_PIVOT_ROOT, sys_pivot_root);
    syscall_register(SYS_CHROOT,     sys_chroot);
    syscall_register(SYS_UTIMENSAT,  sys_utimensat);
    syscall_register(SYS_FUTIMESAT,  sys_futimesat);
    syscall_register(SYS_UTIMES,     sys_utimes);
    syscall_register(SYS_UTIME,      sys_utime);
    syscall_register(SYS_NAME_TO_HANDLE_AT, sys_name_to_handle_at);
    syscall_register(SYS_OPEN_BY_HANDLE_AT, sys_open_by_handle_at);
    syscall_register(SYS_FSPICK,      sys_nosys_mount_api);
    syscall_register_mount_api(); /* fsopen/fsconfig/fsmount/move_mount/open_tree */
    syscall_register(SYS_QUOTACTL,    sys_quotactl);
    syscall_register(SYS_QUOTACTL_FD, sys_quotactl_fd);
}
