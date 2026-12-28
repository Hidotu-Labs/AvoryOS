#include "sys_stat_internal.h"

// ---------------------------------------------------------------------------
// getdents / getdents64
// ---------------------------------------------------------------------------

struct linux_dirent64 {
    uint64_t d_ino;
    uint64_t d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
};

struct linux_dirent {
    uint64_t d_ino;
    uint64_t d_off;
    uint16_t d_reclen;
    char     d_name[];
};

/* getdents fills a kernel bounce buffer through the batched readdir walk and
 * copies it out once: one backend walk and one user copy per call instead of
 * one of each per entry. */
#define GETDENTS_BOUNCE_MAX (64u * 1024u)

enum getdents_abi { GETDENTS_64, GETDENTS_LEGACY, GETDENTS_LEGACY_COMPAT };

struct getdents_ctx {
    uint8_t *kbuf;
    size_t cap;
    size_t written;
    uint64_t cookie;
    enum getdents_abi abi;
};

static int getdents_emit(void *opaque, const struct dirent *de) {
    struct getdents_ctx *c = opaque;
    size_t name_len = strlen(de->name);
    size_t entry_size;
    switch (c->abi) {
    case GETDENTS_64:
        entry_size = (sizeof(struct linux_dirent64) + name_len + 1 + 7) & ~(size_t)7;
        break;
    case GETDENTS_LEGACY:
        entry_size = (8 + 8 + 2 + name_len + 2 + 7) & ~(size_t)7;
        break;
    default: /* i386 getdents (141) uses 32-bit d_ino/d_off and 4-byte records. */
        entry_size = (4 + 4 + 2 + name_len + 2 + 3) & ~(size_t)3;
        break;
    }
    if (c->written + entry_size > c->cap)
        return 1;
    uint8_t *e = c->kbuf + c->written;
    memset(e, 0, entry_size);
    if (c->abi == GETDENTS_64) {
        struct linux_dirent64 *d = (struct linux_dirent64 *)e;
        d->d_ino    = de->ino;
        d->d_off    = de->d_off;
        d->d_reclen = (uint16_t)entry_size;
        /* The backend already classified the entry; asking the VFS to resolve
         * every name again was the quadratic part of a directory listing. */
        d->d_type   = de->d_type;
        memcpy(d->d_name, de->name, name_len + 1);
    } else if (c->abi == GETDENTS_LEGACY) {
        struct linux_dirent *d = (struct linux_dirent *)e;
        d->d_ino    = de->ino;
        d->d_off    = de->d_off;
        d->d_reclen = (uint16_t)entry_size;
        memcpy(d->d_name, de->name, name_len + 1);
    } else {
        uint32_t ino32 = (uint32_t)de->ino, off32 = (uint32_t)de->d_off;
        uint16_t reclen = (uint16_t)entry_size;
        memcpy(e, &ino32, 4);
        memcpy(e + 4, &off32, 4);
        memcpy(e + 8, &reclen, 2);
        memcpy(e + 10, de->name, name_len + 1);
    }
    c->written += entry_size;
    c->cookie = de->d_off;
    return 0;
}

static uint64_t getdents_common(uint64_t fd, uint64_t dirp, uint64_t count,
                                enum getdents_abi abi) {
    struct thread *t = sched_get_current();
    if (!FD_IN_RANGE(t, fd) || !t->files->fds[fd]) return (uint64_t)-9;

    vfs_node_t *node = t->files->fds[fd];
    if (t->files->fd_flags[fd] & O_PATH) return (uint64_t)-9; // EBADF: O_PATH fds are not readable
    if ((node->flags & FS_TYPE_MASK) != FS_DIRECTORY) return (uint64_t)-20;

    uint8_t *buf = (uint8_t *)dirp;
    if (!buf || !is_user_range(buf, count)) return (uint64_t)-14;

    struct getdents_ctx c = {
        .cap = count < GETDENTS_BOUNCE_MAX ? count : GETDENTS_BOUNCE_MAX,
        .cookie = fd_offset_get(t, fd),
        .abi = abi,
    };
    if (!c.cap) return 0;

    static void *getdents_pcpu_buf[MAX_CPUS];
    static uint32_t getdents_pcpu_busy[MAX_CPUS];
    uint8_t stack_buf[4096];
    int pcpu_idx = -1;
    bool heap_buf = false;

    if (c.cap <= sizeof(stack_buf)) {
        c.kbuf = stack_buf;
    } else {
        struct cpu_info *cpu = cpu_get_current();
        if (cpu && cpu->cpu_id < MAX_CPUS &&
            __atomic_exchange_n(&getdents_pcpu_busy[cpu->cpu_id], 1,
                                __ATOMIC_ACQUIRE) == 0) {
            void *pbuf = __atomic_load_n(&getdents_pcpu_buf[cpu->cpu_id],
                                         __ATOMIC_ACQUIRE);
            if (!pbuf) {
                pbuf = kmalloc(GETDENTS_BOUNCE_MAX);
                if (pbuf)
                    __atomic_store_n(&getdents_pcpu_buf[cpu->cpu_id], pbuf,
                                     __ATOMIC_RELEASE);
            }
            if (pbuf) {
                c.kbuf = pbuf;
                pcpu_idx = (int)cpu->cpu_id;
            } else {
                __atomic_store_n(&getdents_pcpu_busy[cpu->cpu_id], 0,
                                 __ATOMIC_RELEASE);
            }
        }
        if (!c.kbuf) {
            c.kbuf = kmalloc(c.cap);
            if (!c.kbuf) return (uint64_t)-12;
            heap_buf = true;
        }
    }

    vfs_readdir_batch(node, c.cookie, getdents_emit, &c);

    int copy_err = (c.written && copy_to_user(buf, c.kbuf, c.written) != 0);
    if (pcpu_idx >= 0)
        __atomic_store_n(&getdents_pcpu_busy[pcpu_idx], 0, __ATOMIC_RELEASE);
    else if (heap_buf)
        kfree(c.kbuf);
    if (copy_err)
        return (uint64_t)-14;
    fd_offset_set(t, fd, c.cookie);
    return c.written;
}

static uint64_t sys_getdents64(uint64_t fd, uint64_t dirp, uint64_t count,
                                uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    return getdents_common(fd, dirp, count, GETDENTS_64);
}

static uint64_t sys_getdents(uint64_t fd, uint64_t dirp, uint64_t count,
                              uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    struct thread *t = sched_get_current();
    return getdents_common(fd, dirp, count,
                           t && t->seccomp_compat_dispatch
                               ? GETDENTS_LEGACY_COMPAT : GETDENTS_LEGACY);
}

// ---------------------------------------------------------------------------
// statfs / fstatfs
// ---------------------------------------------------------------------------

#define PIPEFS_MAGIC 0x50495045
#define SOCKFS_MAGIC 0x534F434B
#define ANON_INODE_FS_MAGIC 0x09041934
#define DEVTMPFS_MAGIC 0x01021994 /* devtmpfs reports the tmpfs magic */

/* Non-storage nodes (pipes, sockets, epoll) carry no filesystem handler.
 * Linux reports them as 0-block pseudo filesystems instead of failing, so
 * do the same: truthful "no storage here", not an error retry loop. */
static void statfs_pseudo(struct statfs_buf *buf, int64_t magic) {
    buf->f_type    = magic;
    buf->f_bsize   = 4096;
    buf->f_blocks  = 0;
    buf->f_bfree   = 0;
    buf->f_bavail  = 0;
    buf->f_files   = 0;
    buf->f_ffree   = 0;
    buf->f_fsid[0] = 0;
    buf->f_fsid[1] = 0;
    buf->f_namelen = 255;
    buf->f_frsize  = 4096;
    buf->f_flags   = 0;
}

/* A regular file/dir without a handler is a real coverage gap. The old code
 * filled in fake 2 GiB disk values and returned success, which made df lie.
 * Be loud instead: rate-limited klog plus ENOSYS so the gap gets fixed. */
static uint32_t statfs_nohandler_count;

static int64_t statfs_handle_missing(vfs_node_t *node, struct statfs_buf *buf) {
    uint32_t type = node ? (node->flags & FS_TYPE_MASK) : 0;
    if (type == FS_PIPE)   { statfs_pseudo(buf, PIPEFS_MAGIC); return 0; }
    if (type == FS_SOCKET) { statfs_pseudo(buf, SOCKFS_MAGIC); return 0; }
    if (type == FS_EPOLL)  { statfs_pseudo(buf, ANON_INODE_FS_MAGIC); return 0; }
    /* Device nodes live in /dev, which Linux reports as devtmpfs. udev and
     * libudev fstatfs() the node they just opened and treated ENOSYS as a
     * failure; a zero-block memory filesystem is the truthful answer. */
    if (type == FS_CHARDEV || type == FS_BLOCKDEV) {
        statfs_pseudo(buf, DEVTMPFS_MAGIC);
        return 0;
    }
    if (__atomic_add_fetch(&statfs_nohandler_count, 1, __ATOMIC_RELAXED) <= 8) {
        kprintf("[STATFS] no handler: type=%u inode=%u\n", type,
              node ? node->inode : 0);
    }
    return -38; /* ENOSYS */
}

struct compat_statfs64 {
    uint32_t type, bsize;
    uint64_t blocks, bfree, bavail, files, ffree;
    int32_t fsid[2];
    uint32_t namelen, frsize, flags, spare[4];
} __attribute__((packed, aligned(4)));
_Static_assert(sizeof(struct compat_statfs64) == 84, "i386 statfs64 ABI");
static size_t statfs_user_size(void) {
    struct thread *t = sched_get_current();
    return t && t->seccomp_compat_dispatch ? 84 : sizeof(struct statfs_buf);
}
static int statfs_copy_result(uint64_t ptr, const struct statfs_buf *b) {
    if (statfs_user_size() == 84) {
        struct compat_statfs64 out = {
            .type=b->f_type, .bsize=b->f_bsize, .blocks=b->f_blocks,
            .bfree=b->f_bfree, .bavail=b->f_bavail, .files=b->f_files,
            .ffree=b->f_ffree, .fsid={b->f_fsid[0],b->f_fsid[1]},
            .namelen=b->f_namelen, .frsize=b->f_frsize, .flags=b->f_flags
        };
        return copy_to_user((void *)ptr, &out, sizeof(out));
    }
    return copy_to_user((void *)ptr, b, sizeof(*b));
}

static uint64_t sys_statfs(uint64_t path_ptr, uint64_t buf_ptr, uint64_t a3,
                            uint64_t a4, uint64_t a5, uint64_t a6) {
    (void)a3; (void)a4; (void)a5; (void)a6;
    if (!path_ptr || !buf_ptr || !is_user_ptr(path_ptr))
        return (uint64_t)-14;
    if (!vmm_is_user_addr_range_valid(buf_ptr, statfs_user_size()))
        return (uint64_t)-14;

    /* Copy the pathname into kernel memory first: the VFS walk below
     * (strlen/strstr per component) must never dereference user memory
     * directly, and the result must be built in a kernel buffer and
     * copied out (see sys_statx) — direct stores to the user buffer
     * fault without extable cover on some paths, which is exactly how
     * Qt's QStorageInfo (statvfs → statfs) ended up with Total 0 B. */
    char kpath[512];
    long klen = strncpy_from_user(kpath, (const char *)path_ptr,
                                  (long)sizeof(kpath));
    if (klen < 0)
        return (uint64_t)-14;
    if ((size_t)klen >= sizeof(kpath))
        return (uint64_t)-36; /* ENAMETOOLONG */
    kpath[sizeof(kpath) - 1] = '\0';

    struct thread *t = sched_get_current();
    vfs_node_t *cwd = (kpath[0] == '/')
                          ? fs_root
                          : (t && t->cwd_node ? t->cwd_node : fs_root);
    vfs_node_t *node = vfs_resolve_path_at(cwd, kpath);
    if (!node) return (uint64_t)-2;

    struct statfs_buf kbuf;
    memset(&kbuf, 0, sizeof(kbuf));
    int ret = vfs_statfs(node, &kbuf);
    if (ret != 0)
        ret = (int)statfs_handle_missing(node, &kbuf);
    vfs_close(node);
    if (ret != 0)
        return (uint64_t)ret;
    if (statfs_copy_result(buf_ptr, &kbuf) != 0)
        return (uint64_t)-14;
    return 0;
}

static uint64_t sys_fstatfs(uint64_t fd, uint64_t buf_ptr, uint64_t a3,
                             uint64_t a4, uint64_t a5, uint64_t a6) {
    (void)a3; (void)a4; (void)a5; (void)a6;
    struct thread *t = sched_get_current();
    if (!FD_IN_RANGE(t, fd) || !t->files->fds[fd]) return (uint64_t)-9;
    if (!buf_ptr ||
        !vmm_is_user_addr_range_valid(buf_ptr, statfs_user_size()))
        return (uint64_t)-14;

    vfs_node_t        *node = t->files->fds[fd];
    struct statfs_buf kbuf;
    memset(&kbuf, 0, sizeof(kbuf));
    int ret = vfs_statfs(node, &kbuf);
    if (ret != 0)
        ret = (int)statfs_handle_missing(node, &kbuf);
    if (ret != 0)
        return (uint64_t)ret;
    if (statfs_copy_result(buf_ptr, &kbuf) != 0)
        return (uint64_t)-14;
    return 0;
}

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------

void syscall_register_stat(void) {
    syscall_register(SYS_STAT,       sys_stat);
    syscall_register(SYS_FSTAT,      sys_fstat);
    syscall_register(SYS_LSTAT,      sys_lstat);
    syscall_register(SYS_NEWFSTATAT, sys_newfstatat);
    syscall_register(SYS_STATX,      sys_statx);
    syscall_register(SYS_GETDENTS64, sys_getdents64);
    syscall_register(SYS_GETDENTS,   sys_getdents);
    syscall_register(SYS_STATFS,     sys_statfs);
    syscall_register(SYS_FSTATFS,    sys_fstatfs);
}
