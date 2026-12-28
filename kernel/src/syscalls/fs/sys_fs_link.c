#include "sys_fs_internal.h"

static uint64_t do_sys_readlink_at(vfs_node_t *base, const char *path,
                                    char *buf, uint64_t bufsiz);

static uint64_t do_sys_readlink_at(vfs_node_t *base, const char *path,
                                    char *user_buf, uint64_t bufsiz);

uint64_t sys_unlink(uint64_t pathname_ptr, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return sys_unlinkat((uint64_t)AT_FDCWD, pathname_ptr, 0, 0, 0, 0);
}

uint64_t sys_rmdir(uint64_t pathname_ptr, uint64_t a1, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return sys_unlinkat((uint64_t)AT_FDCWD, pathname_ptr, AT_REMOVEDIR, 0, 0, 0);
}

uint64_t sys_rename(uint64_t oldpath_ptr, uint64_t newpath_ptr,
                            uint64_t a2, uint64_t a3, uint64_t a4,
                            uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    return sys_renameat((uint64_t)AT_FDCWD, oldpath_ptr, (uint64_t)AT_FDCWD, newpath_ptr, 0, 0);
}

uint64_t sys_renameat(uint64_t olddfd, uint64_t oldname_ptr,
                             uint64_t newdfd, uint64_t newname_ptr,
                             uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    char oldname[512];
    char newname[512];
    int err = fs_copy_user_path((const char *)oldname_ptr, oldname, sizeof(oldname));
    if (err < 0) return (uint64_t)err;
    err = fs_copy_user_path((const char *)newname_ptr, newname, sizeof(newname));
    if (err < 0) return (uint64_t)err;

    struct thread *t = sched_get_current();
    if (!t) return (uint64_t)-1;

    vfs_node_t *old_base = fs_root;
    if (oldname[0] != '/') {
        if ((int)olddfd == AT_FDCWD) {
            old_base = (t->cwd_node ? t->cwd_node : fs_root);
        } else if (FD_IN_RANGE(t, (int)olddfd) && fd_is_valid_node(t->files->fds[(int)olddfd])) {
            old_base = t->files->fds[(int)olddfd];
        } else {
            return (uint64_t)-9; // EBADF
        }
    }

    vfs_node_t *new_base = fs_root;
    if (newname[0] != '/') {
        if ((int)newdfd == AT_FDCWD) {
            new_base = (t->cwd_node ? t->cwd_node : fs_root);
        } else if (FD_IN_RANGE(t, (int)newdfd) && fd_is_valid_node(t->files->fds[(int)newdfd])) {
            new_base = t->files->fds[(int)newdfd];
        } else {
            return (uint64_t)-9; // EBADF
        }
    }

    char old_bn[VFS_NAME_MAX + 1], new_bn[VFS_NAME_MAX + 1];
    TSC_BEGIN(rename_resolve);
    char *old_slash = strrchr(oldname, '/');
    char *new_slash = strrchr(newname, '/');
    const char *old_last = old_slash ? old_slash + 1 : oldname;
    const char *new_last = new_slash ? new_slash + 1 : newname;
    if (strlen(old_last) > VFS_NAME_MAX || strlen(new_last) > VFS_NAME_MAX) {
        TSC_END(rename_resolve);
        return (uint64_t)-36; // ENAMETOOLONG
    }
    strcpy(old_bn, old_last);
    strcpy(new_bn, new_last);

    /* Each path is cut at its last slash while its parent is resolved. */
    vfs_node_t *old_parent = old_base;
    bool old_parent_owned = false;
    if (old_slash == oldname) {
        old_parent = fs_root;
    } else if (old_slash) {
        *old_slash = '\0';
        old_parent = vfs_resolve_path_at(old_base, oldname);
        *old_slash = '/';
        old_parent_owned = old_parent != NULL;
    }

    vfs_node_t *new_parent = new_base;
    bool new_parent_owned = false;
    if (new_slash == newname) {
        new_parent = fs_root;
    } else if (new_slash) {
        size_t plen = (size_t)(new_slash - newname);
        /* Same-directory fast path: identical parent dirs share one
         * resolution (the common rename-in-place case).  Bases match
         * whenever both paths are absolute or were resolved from the
         * same base above; comparing the dir strings covers both. */
        if (old_slash && old_parent && old_base == new_base &&
            plen == (size_t)(old_slash - oldname) &&
            memcmp(newname, oldname, plen) == 0) {
            new_parent = old_parent;
        } else {
            *new_slash = '\0';
            new_parent = vfs_resolve_path_at(new_base, newname);
            *new_slash = '/';
            new_parent_owned = new_parent != NULL;
        }
    }
    TSC_END(rename_resolve);

    if (!old_parent || !new_parent) {
        if (old_parent_owned) vfs_close(old_parent);
        if (new_parent_owned) vfs_close(new_parent);
        return (uint64_t)-2; // ENOENT
    }
    TSC_BEGIN(rename_op);
    vfs_node_t *old_node = vfs_finddir(old_parent, old_bn);
    if (!old_node) {
        if (old_parent_owned) vfs_close(old_parent);
        if (new_parent_owned) vfs_close(new_parent);
        TSC_END(rename_op);
        return (uint64_t)-2;
    }

    /* Same directory: classic in-place rename (see sys_rename: inode
     * numbers alone cannot prove two resolutions share a filesystem). */
    if (old_parent == new_parent) {
        int rc = vfs_rename(old_parent, old_bn, new_bn);
        if (rc == 0) {
            vfs_path_cache_drop(old_base, oldname);
            if (new_base != old_base || strcmp(oldname, newname) != 0)
                vfs_path_cache_drop(new_base, newname);
        }
        vfs_close(old_node);
        if (old_parent_owned) vfs_close(old_parent);
        if (new_parent_owned) vfs_close(new_parent);
        TSC_END(rename_op);
        return rc < 0 ? (uint64_t)rc : 0;
    }

    /* Different directories: same-filesystem move when the backend
     * supports it, EXDEV otherwise (see sys_rename). */
    {
        int rc = vfs_rename_cross(old_parent, old_bn, new_parent, new_bn);
        if (rc == 0) {
            vfs_path_cache_drop(old_base, oldname);
            if (new_base != old_base || strcmp(oldname, newname) != 0)
                vfs_path_cache_drop(new_base, newname);
        }
        vfs_close(old_node);
        if (old_parent_owned) vfs_close(old_parent);
        if (new_parent_owned) vfs_close(new_parent);
        TSC_END(rename_op);
        return rc < 0 ? (uint64_t)rc : 0;
    }
}

uint64_t sys_renameat2(uint64_t olddfd, uint64_t oldname_ptr,
                              uint64_t newdfd, uint64_t newname_ptr,
                              uint64_t flags, uint64_t a5) {
    (void)flags; (void)a5;
    return sys_renameat(olddfd, oldname_ptr, newdfd, newname_ptr, 0, 0);
}

// ---------------------------------------------------------------------------
// symlink / readlink / readlinkat
// ---------------------------------------------------------------------------

static uint64_t do_sys_symlinkat(const char *target_user, int newdirfd, const char *linkpath_user) {
    char target[512];
    char linkpath[512];
    int err = fs_copy_user_path(target_user, target, sizeof(target));
    if (err < 0) return (uint64_t)err;
    err = fs_copy_user_path(linkpath_user, linkpath, sizeof(linkpath));
    if (err < 0) return (uint64_t)err;
    if (!linkpath[0]) return (uint64_t)-2;

    struct thread *t = sched_get_current();
    vfs_node_t *base_dir = fs_root;
    if (linkpath[0] != '/') {
        if (newdirfd == AT_FDCWD) {
            base_dir = (t && t->cwd_node) ? t->cwd_node : fs_root;
        } else if (FD_IN_RANGE(t, newdirfd) && fd_is_valid_node(t->files->fds[newdirfd])) {
            base_dir = t->files->fds[newdirfd];
            if ((base_dir->flags & FS_TYPE_MASK) != FS_DIRECTORY)
                return (uint64_t)-20;
        } else {
            return (uint64_t)-9;
        }
    }

    char link_name[VFS_NAME_MAX + 1];
    TSC_BEGIN(symlink_resolve);
    char *last_slash = strrchr(linkpath, '/');

    vfs_node_t *parent = NULL;
    bool parent_owned = false;
    if (last_slash) {
        if (last_slash == linkpath) {
            parent = fs_root;
        } else {
            *last_slash = '\0';
            parent = vfs_resolve_path_at(base_dir, linkpath);
            *last_slash = '/';
            parent_owned = parent != NULL;
        }
        size_t nlen = strlen(last_slash + 1);
        if (nlen == 0 || nlen >= sizeof(link_name)) {
            if (parent_owned) vfs_close(parent);
            TSC_END(symlink_resolve);
            return (uint64_t)(nlen ? -36 : -22);
        }
        strcpy(link_name, last_slash + 1);
    } else {
        if (strlen(linkpath) >= sizeof(link_name)) {
            TSC_END(symlink_resolve);
            return (uint64_t)-36;
        }
        strcpy(link_name, linkpath);
        parent = base_dir;
    }
    TSC_END(symlink_resolve);

    if (!parent) return (uint64_t)-2;
    TSC_BEGIN(symlink_op);
    if ((parent->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
        if (parent_owned) vfs_close(parent);
        TSC_END(symlink_op);
        return (uint64_t)-20;
    }
    if (!vfs_access(parent, 3)) {
        if (parent_owned) vfs_close(parent);
        TSC_END(symlink_op);
        return (uint64_t)-13;
    }
    vfs_node_t *existing = vfs_finddir(parent, link_name);
    if (existing) {
        vfs_close(existing);
        if (parent_owned) vfs_close(parent);
        TSC_END(symlink_op);
        return (uint64_t)-17;
    }

    char target_buf[256];
    size_t t_len = strlen(target);
    if (t_len == 0 || t_len >= sizeof(target_buf)) {
        if (parent_owned) vfs_close(parent);
        TSC_END(symlink_op);
        return (uint64_t)-14;
    }
    strcpy(target_buf, target);

    int rc = vfs_symlink(parent, link_name, target_buf) == 0 ? 0 : (uint64_t)-1;
    if (parent_owned) vfs_close(parent);
    TSC_END(symlink_op);
    return rc;
}

uint64_t sys_symlink(uint64_t target_ptr, uint64_t linkpath_ptr,
                             uint64_t a2, uint64_t a3, uint64_t a4,
                             uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    return do_sys_symlinkat((const char *)target_ptr, AT_FDCWD, (const char *)linkpath_ptr);
}

uint64_t sys_symlinkat(uint64_t target_ptr, uint64_t newdirfd,
                              uint64_t linkpath_ptr, uint64_t a3, uint64_t a4,
                              uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    return do_sys_symlinkat((const char *)target_ptr, (int)newdirfd, (const char *)linkpath_ptr);
}

// ---------------------------------------------------------------------------
// mknod
// ---------------------------------------------------------------------------

/* Linux mknod(2).  AvoryOS has no major/minor driver registry: the created
 * node carries the type so stat() reports it and the rdev is kept in inode
 * for userland that inspects it.  Services such as dmesg create /dev/kmsg
 * this way; without the syscall they fail with ENOSYS. */
static uint64_t do_mknodat(vfs_node_t *dir, uint64_t pathname_ptr,
                           uint64_t mode, uint64_t dev) {
    char path[512];
    int err = fs_copy_user_path((const char *)pathname_ptr, path, sizeof(path));
    if (err < 0) return (uint64_t)err;

    uint32_t type;
    switch ((uint32_t)mode & 0170000u) {
        case 0000000u:                            // regular (type omitted)
        case 0100000u: type = FS_FILE;     break; // S_IFREG: systemd file mount points
        case 0010000u: type = FS_PIPE;     break; // S_IFIFO
        case 0020000u: type = FS_CHARDEV;  break; // S_IFCHR
        case 0060000u: type = FS_BLOCKDEV; break; // S_IFBLK
        default:       return (uint64_t)-22;      // EINVAL (dirs use mkdir)
    }

    char name[VFS_NAME_MAX + 1];
    vfs_node_t *parent =
        resolve_parent_and_name_at(dir, path, name, sizeof(name));
    if (!parent) return (uint64_t)-2;
    if (!vfs_access(parent, 3)) {
        vfs_close(parent);
        return (uint64_t)-13;
    }
    vfs_node_t *existing = vfs_finddir(parent, name);
    if (existing) {
        vfs_close(existing);
        vfs_close(parent);
        return (uint64_t)-17; // EEXIST
    }

    struct thread *t = sched_get_current();
    uint16_t permissions = (uint16_t)(mode & 07777);
    if (t) permissions &= ~t->umask;
    /* A regular file is plain creation; every writable backend has create,
     * not all of them implement mknod. */
    int rc = type == FS_FILE ? vfs_create(parent, name, permissions)
                             : vfs_mknod(parent, name, permissions, type, NULL);
    if (rc == 0) {
        vfs_node_t *created = vfs_finddir(parent, name);
        if (created) {
            if (t)
                vfs_chown(created, t->fsuid,
                          (parent->mask & 02000) ? parent->gid : t->fsgid);
            if (type == FS_CHARDEV || type == FS_BLOCKDEV)
                created->inode = (uint32_t)dev; // st_rdev for stat()
            vfs_close(created);
        }
    }
    vfs_close(parent);
    return rc == 0 ? 0 : rc < -1 ? (uint64_t)(int64_t)rc : (uint64_t)-1;
}

uint64_t sys_mknod(uint64_t pathname_ptr, uint64_t mode, uint64_t dev,
                          uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    return do_mknodat(NULL, pathname_ptr, mode, dev);
}

uint64_t sys_mknodat(uint64_t dirfd, uint64_t pathname_ptr, uint64_t mode,
                            uint64_t dev, uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    if ((int)dirfd == AT_FDCWD)
        return do_mknodat(NULL, pathname_ptr, mode, dev);
    /* systemd creates its notify FIFOs relative to an open /run directory. */
    struct thread *t = sched_get_current();
    vfs_node_t *dir = fd_node_get(t, dirfd);
    if (!dir)
        return (uint64_t)-9; // EBADF
    uint64_t ret = (dir->flags & FS_TYPE_MASK) == FS_DIRECTORY
                       ? do_mknodat(dir, pathname_ptr, mode, dev)
                       : (uint64_t)-20; // ENOTDIR
    fd_node_put(&dir);
    return ret;
}

uint64_t sys_readlink(uint64_t pathname_ptr, uint64_t buf_ptr,
                              uint64_t bufsiz, uint64_t a3, uint64_t a4,
                              uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    char path[512];
    int err = fs_copy_user_path((const char *)pathname_ptr, path, sizeof(path));
    if (err < 0) return (uint64_t)err;
    char *buf = (char *)buf_ptr;
    if (!buf) return (uint64_t)-14;
    if (bufsiz == 0)   return (uint64_t)-22;
    if (!is_user_range(buf, bufsiz)) return (uint64_t)-14;

    if (strcmp(path, "/proc/self/exe") == 0) {
        struct thread *ct = sched_get_current();
        const char *exe_path = (ct && ct->exe_path[0]) ? ct->exe_path : "/init";
        size_t len = strlen(exe_path);
        if (len > bufsiz) len = bufsiz;
        if (copy_to_user(buf, exe_path, len) != 0)
            return (uint64_t)-14;
        return len;
    }

    struct thread *t = sched_get_current();
    vfs_node_t *base  = (t && t->cwd_node && path[0] != '/') ? t->cwd_node : fs_root;

    return do_sys_readlink_at(base, path, buf, bufsiz);
}

// Shared resolver for readlink/readlinkat: base is already selected
// (fs_root, cwd, or an open dirfd). Returns byte count or a negative errno
// (propagated verbatim: dead-pid/fd ENOENT must not become EINVAL).
static uint64_t readlink_node_to_user(vfs_node_t *node, char *user_buf,
                                      uint64_t bufsiz) {
    char stack_buf[512];
    uint32_t cap = bufsiz < 4096 ? (uint32_t)bufsiz : 4096U;
    bool heap_used = (cap > sizeof(stack_buf));
    char *kbuf = heap_used ? (char *)kmalloc_fallback(cap) : stack_buf;
    if (!kbuf)
        return (uint64_t)-12; // ENOMEM

    int ret = vfs_readlink(node, kbuf, cap);
    if (ret >= 0 && copy_to_user(user_buf, kbuf, (size_t)ret) != 0)
        ret = -14;
    if (heap_used)
        kfree(kbuf);
    return (uint64_t)ret;
}

static uint64_t do_sys_readlink_at(vfs_node_t *base, const char *path,
                                    char *user_buf, uint64_t bufsiz) {
    vfs_node_t *node = vfs_resolve_symlink_node(base, path);
    if (!node) {
        return (uint64_t)-2;
    }
    if ((node->flags & FS_TYPE_MASK) != FS_SYMLINK) {
        vfs_close(node);
        return (uint64_t)-22;
    }

    uint64_t ret = readlink_node_to_user(node, user_buf, bufsiz);
    vfs_close(node);
    return ret;
}

uint64_t sys_readlinkat(uint64_t dirfd, uint64_t pathname_ptr,
                                uint64_t buf_ptr, uint64_t bufsiz,
                                uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    char path[512];
    int err = fs_copy_user_path((const char *)pathname_ptr, path, sizeof(path));
    if (err < 0) return (uint64_t)err;
    char *buf = (char *)buf_ptr;
    if (!buf) return (uint64_t)-14;
    if (bufsiz == 0)   return (uint64_t)-22;
    if (!is_user_range(buf, bufsiz)) return (uint64_t)-14;

    // Absolute paths ignore dirfd, exactly like Linux.
    if (path[0] == '/' || (int)dirfd == AT_FDCWD)
        return sys_readlink(pathname_ptr, buf_ptr, bufsiz, 0, 0, 0);

    // Relative to an open directory fd (libudev/libdrm pass device-dir fds
    // with relative names like "subsystem" or "driver").
    struct thread *t = sched_get_current();
    if (!FD_IN_RANGE(t, dirfd) || !fd_is_valid_node(t->files->fds[dirfd]))
        return (uint64_t)-9; // EBADF
    vfs_node_t *base = t->files->fds[dirfd];
    /* Linux readlinkat(fd, "", ...) reads an O_PATH|O_NOFOLLOW link.
     * libudev uses this while canonicalizing /sys/class aliases. */
    if (path[0] == '\0') {
        if ((base->flags & FS_TYPE_MASK) != FS_SYMLINK)
            return (uint64_t)-22;
        return readlink_node_to_user(base, buf, bufsiz);
    }
    if ((base->flags & FS_TYPE_MASK) != FS_DIRECTORY)
        return (uint64_t)-20; // ENOTDIR
    return do_sys_readlink_at(base, path, buf, bufsiz);
}

// ---------------------------------------------------------------------------
// link
// ---------------------------------------------------------------------------

/* Native hard link when the filesystem has one.  Returns 1 when it does not
 * (the caller falls back to the old create+copy emulation), else 0 or a
 * negative errno.  Mount-namespace views are unwrapped to their backing
 * nodes, which own the link operation and the device identity. */
static int fs_try_native_link(vfs_node_t *parent, const char *name,
                              vfs_node_t *src) {
    vfs_node_t *bp = vfs_backing_node(parent);
    vfs_node_t *bs = vfs_backing_node(src);
    if (!bp || !bs || !VFS_OP(bp, link))
        return 1;
    /* FUSE inodes carry per-inode payloads; dir_link checks the connection. */
    if (bp->device != bs->device && !(fuse_is_inode(bp) && fuse_is_inode(bs)))
        return -18; /* EXDEV */
    if (vfs_mount_readonly(parent))
        return -30;
    char nm[256];
    strncpy(nm, name, sizeof(nm) - 1);
    nm[sizeof(nm) - 1] = 0;
    int rc = bp->ops->link(bp, nm, bs);
    if (rc == 0) {
        vfs_dentry_invalidate_created(parent, nm);
        if (bp != parent)
            vfs_dentry_invalidate_created(bp, nm);
    }
    return rc;
}

static int fs_link_or_copy(vfs_node_t *parent, const char *name,
                           vfs_node_t *src) {
    int nrc = fs_try_native_link(parent, name, src);
    if (nrc != 1)
        return nrc;

    // Fallback: create the destination entry with the source's mode and owner,
    // then copy its contents. Without vfs_chown(), tmpfs/ramfs leave the new
    // node owned by root (uid=0, gid=0), which breaks non-root callers such as
    // iceauth linking 0600 ICEauthority files under /tmp/runtime-$UID.
    if (vfs_create(parent, (char *)name, src->mask & 0777) != 0)
        return -1;

    vfs_node_t *dst = vfs_finddir(parent, (char *)name);
    if (dst) {
        vfs_chown(dst, src->uid, src->gid);
        if (src->mask & 07000)
            vfs_chmod(dst, src->mask & 07777);
        if (src->length > 0) {
            uint8_t buf[512];
            uint32_t offset = 0;
            while (offset < src->length) {
                uint32_t chunk = src->length - offset;
                if (chunk > sizeof(buf)) chunk = sizeof(buf);
                uint32_t rd = vfs_read(src, offset, chunk, buf);
                if (rd == 0) break;
                vfs_write(dst, offset, rd, buf);
                offset += rd;
            }
        }
        vfs_close(dst);
    }
    return 0;
}

uint64_t sys_link(uint64_t oldpath_ptr, uint64_t newpath_ptr,
                          uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    char oldpath[512];
    char newpath[512];
    int err = fs_copy_user_path((const char *)oldpath_ptr, oldpath, sizeof(oldpath));
    if (err < 0) return (uint64_t)err;
    err = fs_copy_user_path((const char *)newpath_ptr, newpath, sizeof(newpath));
    if (err < 0) return (uint64_t)err;

    struct thread *t = sched_get_current();
    vfs_node_t *base = (oldpath[0] == '/') ? fs_root
                       : (t && t->cwd_node ? t->cwd_node : fs_root);
    vfs_node_t *src = vfs_resolve_path_at(base, oldpath);
    if (!src) return (uint64_t)-2;
    if ((src->flags & FS_TYPE_MASK) != FS_FILE) {
        vfs_close(src);
        return (uint64_t)-1;
    }

    // Only the destination *basename* has to fit in file_name[].  The old
    // check compared strlen(newpath) against sizeof(file_name), so any link
    // whose full destination path did not fit in it failed with ENAMETOOLONG
    // even though the name itself was short.  That broke every WebKit cache
    // link: .../WebKitCache/Version 17/Records/<40 hex>/Resource/<40
    // hex>-blob is ~150 bytes with a 45-byte basename.
    char file_name[VFS_NAME_MAX + 1];
    const char *dst_slash = NULL;
    for (const char *p = newpath; *p; p++)
        if (*p == '/') dst_slash = p;
    const char *dst_base = dst_slash ? dst_slash + 1 : newpath;
    if (!dst_base[0] || strlen(dst_base) >= sizeof(file_name)) {
        vfs_close(src);
        return (uint64_t)-36; // ENAMETOOLONG
    }

    vfs_node_t *parent =
        resolve_parent_and_name(newpath, file_name, sizeof(file_name));

    if (!parent) {
        vfs_close(src);
        return (uint64_t)-2; // ENOENT
    }
    if ((parent->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
        vfs_close(parent);
        vfs_close(src);
        return (uint64_t)-20; // ENOTDIR
    }
    if (!vfs_access(parent, 3)) {
        vfs_close(parent);
        vfs_close(src);
        return (uint64_t)-13;
    }
    vfs_node_t *existing = vfs_finddir(parent, file_name);
    if (existing) {
        vfs_close(existing);
        vfs_close(parent);
        vfs_close(src);
        return (uint64_t)-17;
    }
    int rc = fs_link_or_copy(parent, file_name, src);
    vfs_close(parent);
    vfs_close(src);
    return (uint64_t)(int64_t)rc;
}

// ---------------------------------------------------------------------------
// linkat (265)
// linkat(olddirfd, oldpath, newdirfd, newpath, flags)
//   flags: AT_SYMLINK_FOLLOW (0x400) – follow symlinks on oldpath (default)
//          AT_EMPTY_PATH     (0x1000) – use olddirfd node directly when oldpath==""
// ---------------------------------------------------------------------------

uint64_t sys_linkat(uint64_t olddirfd, uint64_t oldpath_ptr,
                            uint64_t newdirfd, uint64_t newpath_ptr,
                            uint64_t flags, uint64_t a5) {
    (void)a5;
    char oldpath[512];
    char newpath[512];
    int err = fs_copy_user_path((const char *)oldpath_ptr, oldpath, sizeof(oldpath));
    if (err < 0) return (uint64_t)err;
    err = fs_copy_user_path((const char *)newpath_ptr, newpath, sizeof(newpath));
    if (err < 0) return (uint64_t)err;

    struct thread *t = sched_get_current();

    // ---- Resolve source node -----------------------------------------------
    vfs_node_t *src = NULL;
    bool src_owned = false;

    if ((flags & AT_EMPTY_PATH) && oldpath[0] == '\0') {
        // Use the fd referred to by olddirfd directly as the source.
        if ((int32_t)olddirfd == AT_FDCWD) {
            src = t ? t->cwd_node : fs_root;
        } else if (FD_IN_RANGE(t, olddirfd) && fd_is_valid_node(t->files->fds[olddirfd])) {
            src = t->files->fds[olddirfd];
        } else {
            return (uint64_t)-9; // EBADF
        }
    } else {
        // Normal path resolution relative to olddirfd.
        vfs_node_t *old_base;
        if (oldpath[0] == '/') {
            old_base = fs_root;
        } else if ((int32_t)olddirfd == AT_FDCWD) {
            old_base = (t && t->cwd_node) ? t->cwd_node : fs_root;
        } else if (FD_IN_RANGE(t, olddirfd) && fd_is_valid_node(t->files->fds[olddirfd])) {
            old_base = t->files->fds[olddirfd];
            if ((old_base->flags & FS_TYPE_MASK) != FS_DIRECTORY)
                return (uint64_t)-20; // ENOTDIR
        } else {
            return (uint64_t)-9; // EBADF
        }

        // AT_SYMLINK_FOLLOW: follow the final symlink (vfs_resolve_path_at already does).
        // Without AT_SYMLINK_FOLLOW we'd need to avoid following the final component,
        // but hard-linking a symlink is EPERM on Linux anyway, so either way we
        // resolve the symlink target for the source node.
        src = vfs_resolve_path_at(old_base, oldpath);
        if (!src) return (uint64_t)-2; // ENOENT
        src_owned = true;
    }

    // Hard-linking directories is not allowed.
    if ((src->flags & FS_TYPE_MASK) == FS_DIRECTORY) {
        if (src_owned) vfs_close(src);
        return (uint64_t)-1; // EPERM
    }

    // ---- Resolve destination parent + name ---------------------------------
    vfs_node_t *new_base;
    if (newpath[0] == '/') {
        new_base = fs_root;
    } else if ((int32_t)newdirfd == AT_FDCWD) {
        new_base = (t && t->cwd_node) ? t->cwd_node : fs_root;
    } else if (FD_IN_RANGE(t, newdirfd) && fd_is_valid_node(t->files->fds[newdirfd])) {
        new_base = t->files->fds[newdirfd];
        if ((new_base->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
            if (src_owned) vfs_close(src);
            return (uint64_t)-20; // ENOTDIR
        }
    } else {
        if (src_owned) vfs_close(src);
        return (uint64_t)-9; // EBADF
    }

    // file_name[] only has to hold the destination *basename*; the full
    // newpath may be much longer (see the comment in sys_link).  The length
    // is validated below, right before the basename is copied into file_name.
    char file_name[VFS_NAME_MAX + 1];

    // Temporarily override the cwd so resolve_parent_and_name picks up new_base.
    // Instead, parse the new path manually the same way sys_link does.
    char *slash = strrchr(newpath, '/');

    vfs_node_t *new_parent;
    const char *basename;
    bool new_parent_owned = false;

    if (slash) {
        if (slash == newpath) {
            new_parent = fs_root;
        } else {
            *slash = '\0';
            new_parent = vfs_resolve_path_at(new_base, newpath);
            *slash = '/';
            new_parent_owned = new_parent != NULL;
        }
        basename = slash + 1;
    } else {
        new_parent = new_base;
        basename   = newpath;
    }

    size_t blen = strlen(basename);
    if (blen == 0 || blen >= sizeof(file_name)) {
        if (src_owned) vfs_close(src);
        if (new_parent_owned) vfs_close(new_parent);
        return (uint64_t)-36;
    }
    memcpy(file_name, basename, blen + 1);

    if (!new_parent) {
        if (src_owned) vfs_close(src);
        return (uint64_t)-2; // ENOENT
    }
    if ((new_parent->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
        if (src_owned) vfs_close(src);
        if (new_parent_owned) vfs_close(new_parent);
        return (uint64_t)-20; // ENOTDIR
    }
    if (!vfs_access(new_parent, 3)) {
        if (src_owned) vfs_close(src);
        if (new_parent_owned) vfs_close(new_parent);
        return (uint64_t)-13;  // EACCES
    }
    vfs_node_t *existing = vfs_finddir(new_parent, file_name);
    if (existing) {
        vfs_close(existing);
        if (src_owned) vfs_close(src);
        if (new_parent_owned) vfs_close(new_parent);
        return (uint64_t)-17; // EEXIST
    }

    int rc = fs_link_or_copy(new_parent, file_name, src);
    if (src_owned) vfs_close(src);
    if (new_parent_owned) vfs_close(new_parent);
    return (uint64_t)(int64_t)rc;
}
