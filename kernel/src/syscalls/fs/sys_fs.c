// sys_fs.c — Filesystem namespace syscalls:
//   mkdir, mkdirat, unlink, unlinkat, rmdir, rename, symlink, readlink,
//   link, linkat, chmod, chown, fchmod, fchmodat, fchmodat2, fchownat, access,
//   faccessat2, getcwd, chdir, fchdir, utimensat, futimesat, utimes, readlinkat

#include "sys_fs_internal.h"
#define AT_SYMLINK_FOLLOW   0x400  /* linkat: follow symlinks on old path */

/* Copy a NUL-terminated path string from user space into dst.
 * Returns 0 on success, or negative errno (-14 EFAULT, -36 ENAMETOOLONG). */
int fs_copy_user_path(const char *user_path, char *dst, size_t dst_size) {
    if (!user_path || !dst || dst_size == 0)
        return -14;
    if (!is_user_range(user_path, 1))
        return -14;
    long copied = strncpy_from_user(dst, user_path, (long)dst_size);
    if (copied < 0)
        return -14;
    if ((size_t)copied >= dst_size)
        return -36;
    return 0;
}

// ---------------------------------------------------------------------------
// vfs_resolve_symlink_node — resolve WITHOUT following the final symlink
// ---------------------------------------------------------------------------

vfs_node_t *vfs_resolve_symlink_node(vfs_node_t *base, const char *path) {
    if (!path || !path[0]) return NULL;
    /* Dot components denote directories, not literal ramfs entries. */
    size_t path_len = strlen(path);
    const char *final = path;
    for (const char *p = path; *p; p++)
        if (*p == '/') final = p + 1;
    if (!strcmp(final, ".") || !strcmp(final, "..") ||
        (path_len && path[path_len - 1] == '/'))
        return vfs_resolve_path_at(base ? base : fs_root, path);

    const char *last_slash = NULL;
    for (const char *p = path; *p; p++)
        if (*p == '/') last_slash = p;

    vfs_node_t *parent;
    const char *last_comp;
    bool parent_owned = false;

    if (!last_slash) {
        parent    = base ? base : fs_root;
        last_comp = path;
    } else if (last_slash == path) {
        parent    = fs_root;
        last_comp = last_slash + 1;
    } else {
        size_t parent_len = (size_t)(last_slash - path);
        char parent_path[512];
        if (parent_len >= sizeof(parent_path)) return NULL;
        memcpy(parent_path, path, parent_len);
        parent_path[parent_len] = '\0';
        parent = vfs_resolve_path_at(base ? base : fs_root, parent_path);
        if (!parent) return NULL;
        parent_owned = true;
        last_comp = last_slash + 1;
    }

    if (!last_comp || !last_comp[0]) {
        if (!parent_owned)
            vfs_node_ref(parent); // keep the "always owned" contract uniform
        return parent;
    }
    vfs_node_t *node = vfs_finddir(parent, (char *)last_comp);
    if (parent_owned) vfs_close(parent);
    return node;
}

// ---------------------------------------------------------------------------
// resolve_parent_and_name helper
//
// Returns an owned reference to the parent directory (even when the parent is
// fs_root or the caller's cwd, which is reffed here), or NULL.  Callers must
// vfs_close() it on every path.
// ---------------------------------------------------------------------------

vfs_node_t *resolve_parent_and_name(const char *path, char *name_out,
                                     size_t name_size) {
    return resolve_parent_and_name_at(NULL, path, name_out, name_size);
}

/* As above, with relative paths resolved against `dir` (NULL: the cwd). */
vfs_node_t *resolve_parent_and_name_at(vfs_node_t *dir, const char *path,
                                        char *name_out, size_t name_size) {
    if (!path) return NULL;
    size_t len = strlen(path);
    if (len == 0) return NULL;

    struct thread *t = sched_get_current();
    vfs_node_t *cwd   = dir ? dir : (t->cwd_node ? t->cwd_node : fs_root);
    vfs_node_t *base  = (path[0] == '/') ? fs_root : cwd;

    const char *last_slash = NULL;
    for (const char *p = path; *p; p++)
        if (*p == '/') last_slash = p;

    vfs_node_t *parent;
    const char *basename;

    if (last_slash) {
        size_t parent_len = (size_t)(last_slash - path);
        if (parent_len == 0) {
            parent = fs_root;
            vfs_node_ref(parent);
        } else {
            char parent_path[512];
            if (parent_len >= sizeof(parent_path)) return NULL;
            memcpy(parent_path, path, parent_len);
            parent_path[parent_len] = '\0';
            parent = vfs_resolve_path_at(base, parent_path);
        }
        basename = last_slash + 1;
    } else {
        parent   = base;
        vfs_node_ref(parent);
        basename = path;
    }

    if (!parent || (parent->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
        if (parent) vfs_close(parent);
        return NULL;
    }

    size_t blen = strlen(basename);
    if (blen == 0 || blen >= name_size) {
        vfs_close(parent);
        return NULL;
    }
    strcpy(name_out, basename);
    return parent;
}

uint64_t sys_mkdir(uint64_t pathname, uint64_t mode, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    return sys_mkdirat((uint64_t)AT_FDCWD, pathname, mode, 0, 0, 0);
}

uint64_t sys_mkdirat(uint64_t dirfd, uint64_t pathname, uint64_t mode,
                             uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    const char *path = (const char *)pathname;
    if (!path) return (uint64_t)-14;

    struct thread *t = sched_get_current();
    if (!t) return (uint64_t)-1;

    char clean_path[512];
    if (!is_user_range(path, 1)) return (uint64_t)-14;
    long copied = strncpy_from_user(clean_path, path, sizeof(clean_path));
    if (copied < 0) return (uint64_t)-14;
    if ((size_t)copied >= sizeof(clean_path)) return (uint64_t)-36;
    size_t len = (size_t)copied;
    if (len == 0) return (uint64_t)-2;
    while (len > 1 && clean_path[len - 1] == '/') { clean_path[--len] = '\0'; }
    if (strcmp(clean_path, "/") == 0) return (uint64_t)-17;

    vfs_node_t *base_dir = fs_root;
    vfs_node_t *base_owned = NULL;
    if (clean_path[0] != '/') {
        if ((int)dirfd == AT_FDCWD) {
            base_dir = (t && t->cwd_node) ? t->cwd_node : fs_root;
        } else if (FD_IN_RANGE(t, (int)dirfd) && fd_is_valid_node(t->files->fds[(int)dirfd])) {
            base_dir = t->files->fds[(int)dirfd];
            if ((base_dir->flags & FS_TYPE_MASK) != FS_DIRECTORY)
                return (uint64_t)-20;
        } else {
            return (uint64_t)-9;
        }
    }

    char parent_path[512], dir_name[VFS_NAME_MAX + 1];

    TSC_BEGIN(mkdir_resolve);
    const char *slash = 0;
    for (const char *p = clean_path; *p; p++)
        if (*p == '/') slash = p;

    vfs_node_t *parent = base_dir;
    bool parent_owned = false;
    if (slash) {
        size_t parent_len = (size_t)(slash - clean_path);
        if (parent_len == 0) {
            parent = fs_root;
        } else {
            if (parent_len >= sizeof(parent_path)) {
                if (base_owned) vfs_close(base_owned);
                TSC_END(mkdir_resolve);
                return (uint64_t)-14;
            }
            for (size_t i = 0; i < parent_len; i++)
                parent_path[i] = clean_path[i];
            parent_path[parent_len] = '\0';
            parent = vfs_resolve_path_at(base_dir, parent_path);
            parent_owned = parent != NULL;
        }
        size_t dlen = strlen(slash + 1);
        if (dlen == 0 || dlen >= sizeof(dir_name)) {
            if (parent_owned) vfs_close(parent);
            if (base_owned) vfs_close(base_owned);
            TSC_END(mkdir_resolve);
            return (uint64_t)(dlen ? -36 : -22);
        }
        strcpy(dir_name, slash + 1);
    } else {
        if (len >= sizeof(dir_name)) {
            if (base_owned) vfs_close(base_owned);
            TSC_END(mkdir_resolve);
            return (uint64_t)-36; // ENAMETOOLONG
        }
        strcpy(dir_name, clean_path);
    }
    TSC_END(mkdir_resolve);

    if (!parent) {
        if (base_owned) vfs_close(base_owned);
        return (uint64_t)-2; // ENOENT
    }
    TSC_BEGIN(mkdir_op);
    if ((parent->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
        if (parent_owned) vfs_close(parent);
        if (base_owned) vfs_close(base_owned);
        TSC_END(mkdir_op);
        return (uint64_t)-20; // ENOTDIR
    }
    vfs_node_t *existing = vfs_finddir(parent, dir_name);
    if (existing) {
        vfs_close(existing);
        if (parent_owned) vfs_close(parent);
        if (base_owned) vfs_close(base_owned);
        TSC_END(mkdir_op);
        return (uint64_t)-17;
    }
    if (!vfs_access(parent, 3)) {
        if (parent_owned) vfs_close(parent);
        if (base_owned) vfs_close(base_owned);
        TSC_END(mkdir_op);
        return (uint64_t)-13;
    }
    mode &= ~t->umask;
    if (parent->mask & 02000) mode |= 02000;
    int mkdir_rc = vfs_mkdir(parent, dir_name, (uint16_t)mode);
    if (mkdir_rc != 0) {
        if (parent_owned) vfs_close(parent);
        if (base_owned) vfs_close(base_owned);
        TSC_END(mkdir_op);
        return (uint64_t)(mkdir_rc < 0 ? mkdir_rc : -17);
    }
    vfs_node_t *created = vfs_finddir(parent, dir_name);
    if (created) {
        vfs_chown(created, t->fsuid,
            (parent->mask & 02000) ? parent->gid : t->fsgid);
        vfs_close(created);
    }
    if (parent_owned) vfs_close(parent);
    if (base_owned) vfs_close(base_owned);
    TSC_END(mkdir_op);
    return 0;
}

// ---------------------------------------------------------------------------
// unlink / unlinkat / rmdir
// ---------------------------------------------------------------------------

uint64_t sys_unlinkat(uint64_t dirfd, uint64_t pathname, uint64_t flags,
                              uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    char path[512];
    int err = fs_copy_user_path((const char *)pathname, path, sizeof(path));
    if (err < 0) return (uint64_t)err;

    struct thread *t = sched_get_current();
    if (!t) return (uint64_t)-1;

    TSC_BEGIN(unlink_resolve);
    vfs_node_t *base_dir = fs_root;
    vfs_node_t *base_owned = NULL;
    if (path[0] != '/') {
        if ((int)dirfd == AT_FDCWD) {
            base_dir = (t && t->cwd_node) ? t->cwd_node : fs_root;
        } else if (FD_IN_RANGE(t, (int)dirfd) && fd_is_valid_node(t->files->fds[(int)dirfd])) {
            base_dir = t->files->fds[(int)dirfd];
            if ((base_dir->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
                if (base_owned) vfs_close(base_owned);
                TSC_END(unlink_resolve);
                return (uint64_t)-20;
            }
        } else {
            TSC_END(unlink_resolve);
            return (uint64_t)-9;
        }
    }

    char file_name[VFS_NAME_MAX + 1];
    size_t len = strlen(path);
    if (len == 0) {
        if (base_owned) vfs_close(base_owned);
        return (uint64_t)-2; // ENOENT
    }
    if (flags & AT_REMOVEDIR) {
        while (len > 1 && path[len - 1] == '/')
            path[--len] = '\0';
        if (strcmp(path, "/") == 0) {
            if (base_owned) vfs_close(base_owned);
            return (uint64_t)-16; // EBUSY
        }
    }

    char *slash = strrchr(path, '/');

    vfs_node_t *parent = base_dir;
    bool parent_owned = false;
    if (slash) {
        if (slash == path) {
            parent = fs_root;
        } else {
            *slash = '\0'; /* the path is the parent's for a moment */
            parent = vfs_resolve_path_at(base_dir, path);
            *slash = '/';
            parent_owned = parent != NULL;
        }
        size_t flen = strlen(slash + 1);
        if (flen == 0 || flen >= sizeof(file_name)) {
            if (parent_owned) vfs_close(parent);
            if (base_owned) vfs_close(base_owned);
            return (uint64_t)(flen ? -36 : -22);
        }
        strcpy(file_name, slash + 1);
    } else {
        if (len >= sizeof(file_name)) {
            if (base_owned) vfs_close(base_owned);
            return (uint64_t)-36; // ENAMETOOLONG
        }
        strcpy(file_name, path);
    }
    TSC_END(unlink_resolve);

    if (!parent || (parent->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
        if (parent_owned) vfs_close(parent);
        if (base_owned) vfs_close(base_owned);
        return (uint64_t)-2;
    }
    TSC_BEGIN(unlink_op);
    vfs_node_t *victim = vfs_finddir(parent, file_name);
    if (!victim) {
        if (parent_owned) vfs_close(parent);
        if (base_owned) vfs_close(base_owned);
        TSC_END(unlink_op);
        return (uint64_t)-2;
    }
    if (flags & AT_REMOVEDIR) {
        if ((victim->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
            vfs_close(victim);
            if (parent_owned) vfs_close(parent);
            if (base_owned) vfs_close(base_owned);
            TSC_END(unlink_op);
            return (uint64_t)-20; // ENOTDIR
        }
    } else {
        if ((victim->flags & FS_TYPE_MASK) == FS_DIRECTORY) {
            vfs_close(victim);
            if (parent_owned) vfs_close(parent);
            if (base_owned) vfs_close(base_owned);
            TSC_END(unlink_op);
            return (uint64_t)-21; // EISDIR
        }
    }
    if (!vfs_may_remove(parent, victim)) {
        vfs_close(victim);
        if (parent_owned) vfs_close(parent);
        if (base_owned) vfs_close(base_owned);
        TSC_END(unlink_op);
        return (uint64_t)-13;
    }

    // Build full path for socket unbinding
    char full_path[256];
    if (path[0] == '/') {
        strncpy(full_path, path, sizeof(full_path) - 1);
        full_path[sizeof(full_path) - 1] = '\0';
    } else {
        if (t->cwd_path[0]) {
            strncpy(full_path, t->cwd_path, sizeof(full_path) - 1);
            full_path[sizeof(full_path) - 1] = '\0';
            strncat(full_path, "/", sizeof(full_path) - strlen(full_path) - 1);
            strncat(full_path, path, sizeof(full_path) - strlen(full_path) - 1);
        } else {
            strncpy(full_path, "/", sizeof(full_path) - 1);
            strncat(full_path, path, sizeof(full_path) - strlen(full_path) - 1);
        }
    }

    unix_unbind_by_path(full_path);
    /* Release the check reference before the backend frees the node: ramfs and
     * tmpfs kfree() the directory entry outright on unlink. */
    vfs_close(victim);
    int result = (flags & AT_REMOVEDIR) ? vfs_rmdir(parent, file_name)
                                        : vfs_unlink(parent, file_name);
    if (result == 0) {
        /* Release the exact (base_dir, path) fast-path entry as well. The VFS
         * layer already dropped (parent, file_name); this covers the aliased
         * key used when the path was resolved (absolute "/tmp/x" via fs_root
         * or multi-component "a/b" via base_dir), so the deleted node+pages
         * are freed immediately instead of lingering until eviction. */
        vfs_path_cache_drop(base_dir, path);
    }
    if (parent_owned) vfs_close(parent);
    if (base_owned) vfs_close(base_owned);
    TSC_END(unlink_op);
    return result > 0 || result == -1 ? (uint64_t)-2 : (uint64_t)result;
}
