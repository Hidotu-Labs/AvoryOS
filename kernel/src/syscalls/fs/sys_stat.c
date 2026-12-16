// sys_stat.c — File metadata syscalls:
//   stat, fstat, lstat, newfstatat, statx, statfs, fstatfs,
//   getdents, getdents64
#include <ascension/syscalls/sys_io_shared.h>
#include "../../console/klog.h"
#include "../../drivers/storage/block.h"
#include "../../fb/framebuffer.h"
#include <ascension/fs/fuse.h>
#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/procfs.h>
#include <ascension/fs/vfs.h>
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include "../../smp/smp.h"
#include <ascension/syscalls/syscall.h>
#include <stdint.h>

/* Block-backed filesystem statfs handlers. When a file/dir carries one of
 * these, node->device points at a mount struct whose first word is the
 * backing struct block_device* (ext2_mount_t::dev, fat_mount_t::dev). */
extern int ext4_statfs_impl(vfs_node_t *, struct statfs_buf *);
extern int ext2_statfs_impl(vfs_node_t *, struct statfs_buf *);
extern int fat_statfs_impl(vfs_node_t *, struct statfs_buf *);
extern int exfat_statfs_impl(vfs_node_t *, struct statfs_buf *);

// ---------------------------------------------------------------------------
// fill_kstat — convert a vfs_node into a kstat structure
// ---------------------------------------------------------------------------

void fill_kstat(struct kstat *ks, vfs_node_t *node) {
    /* Mount views own path ancestry, while the inode owns its metadata. */
    node = vfs_backing_node(node);
    uint32_t fuse_minor = fuse_device_minor(node);
    ks->st_dev   = (fuse_minor & 0xffu) | ((uint64_t)(fuse_minor & ~0xffu) << 12);
    ks->st_ino   = (uint64_t)node->inode;
    ks->st_nlink = node->get_nlink ? node->get_nlink(node) : 1;

    uint32_t mode = node->mask & 07777;
    switch (node->flags & FS_TYPE_MASK) {
    case FS_FILE:      mode |= 0100000; break;
    case FS_DIRECTORY: mode |= 0040000; break;
    case FS_CHARDEV:   mode |= 0020000; break;
    case FS_BLOCKDEV:  mode |= 0060000; break;
    case FS_SYMLINK:   mode |= 0120000; break;
    case FS_SOCKET:    mode |= 0140000; break;
    case FS_PIPE:      mode |= 0010000; break;
    default:           mode |= 0100000; break;
    }
    ks->st_mode  = mode;
    ks->st_uid   = node->uid;
    ks->st_gid   = node->gid;
    ks->__pad0   = 0;
    ks->st_rdev  = 0;
    if ((node->flags & FS_TYPE_MASK) == FS_CHARDEV)
        ks->st_rdev = (uint64_t)node->inode;
    if ((node->flags & FS_TYPE_MASK) == FS_BLOCKDEV && node->device) {
        /* /dev/<disk> nodes: report the same major:minor that /sys/block,
         * /proc/partitions and /proc/self/mountinfo advertise. The inode
         * already carries the userspace dev_t (set in block_publish_node),
         * but older nodes registered before that change have inode 0, so
         * derive it from the block device when needed. */
        struct block_device *bd = (struct block_device *)node->device;
        uint32_t rdev = block_device_userspace_rdev(bd);
        ks->st_rdev = (uint64_t)(rdev ? rdev : node->inode);
    }
    /* st_dev for files on block filesystems: the filesystem's device number.
     * Qt/UDisks match stat().st_dev against mountinfo's devno to find the
     * mount a path belongs to; with st_dev 0 every file looks like it lives
     * on no device and the match falls back to pure path prefixing. */
    if (((node->flags & FS_TYPE_MASK) == FS_FILE ||
         (node->flags & FS_TYPE_MASK) == FS_DIRECTORY ||
         (node->flags & FS_TYPE_MASK) == FS_SYMLINK) &&
        node->device && node->statfs &&
        (node->statfs == ext4_statfs_impl ||
         node->statfs == ext2_statfs_impl ||
         node->statfs == fat_statfs_impl ||
         node->statfs == exfat_statfs_impl)) {
        struct block_device *bd = *(struct block_device **)node->device;
        if (bd && (bd->linux_major || bd->linux_minor))
            ks->st_dev = (uint64_t)block_device_userspace_rdev(bd);
    }

    ks->st_size    = (int64_t)vfs_size(node);
    ks->st_blksize = 4096;
    ks->st_blocks  = ks->st_size / 512 + (ks->st_size % 512 != 0);

    ks->st_atim_sec  = (int64_t)node->atime;
    ks->st_atim_nsec = 0;
    ks->st_mtim_sec  = (int64_t)node->mtime;
    ks->st_mtim_nsec = 0;
    ks->st_ctim_sec  = (int64_t)node->ctime;
    ks->st_ctim_nsec = 0;
    ks->__unused[0] = ks->__unused[1] = ks->__unused[2] = 0;
}

// ---------------------------------------------------------------------------
// stat / lstat / fstat
// ---------------------------------------------------------------------------

static uint64_t copy_statat_result(void *, const struct kstat *, bool);

static void stat_path_release(char **path) { if (*path) kfree(*path); }

static long stat_copy_user_path(const void *user_ptr, char *stack_buf,
                                size_t stack_cap, char **heap_out,
                                const char **path_out) {
    long length = strncpy_from_user(stack_buf, user_ptr, stack_cap);
    if (length < 0)
        return length;
    if ((size_t)length < stack_cap) {
        *heap_out = NULL;
        *path_out = stack_buf;
        return length;
    }
    char *heap = kmalloc(4096);
    if (!heap)
        return -12;
    length = strncpy_from_user(heap, user_ptr, 4096);
    if (length < 0) {
        kfree(heap);
        return length;
    }
    if (length >= 4096) {
        kfree(heap);
        return -36;
    }
    *heap_out = heap;
    *path_out = heap;
    return length;
}

static vfs_node_t *stat_resolve_node(vfs_node_t *base, const char *path) {
    vfs_node_t *node = vfs_resolve_path_at(base, path);
    if (node)
        return node;
    if (path && strncmp(path, "/proc/", 6) == 0) {
        vfs_node_t *link = vfs_resolve_symlink_node(base, path);
        if (!link)
            return NULL;
        node = procfs_socket_fd_stat_target(link);
        vfs_close(link);
        return node;
    }
    return NULL;
}

static uint64_t sys_stat(uint64_t path_ptr, uint64_t statbuf_ptr, uint64_t a2,
                          uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct kstat *ks  = (struct kstat *)statbuf_ptr;
    if (!path_ptr || !ks || !is_user_ptr((uint64_t)ks))
        return (uint64_t)-14;
    char stack_path[256];
    char *heap_path __attribute__((cleanup(stat_path_release))) = NULL;
    const char *path = NULL;
    long length = stat_copy_user_path((const void *)path_ptr, stack_path,
                                      sizeof(stack_path), &heap_path, &path);
    if (length < 0) return (uint64_t)length;

    struct thread *t = sched_get_current();
    vfs_node_t *node  = NULL;
    bool node_owned   = false;

    if (strncmp(path, "/dev/", 5) == 0)
        node = fb_lookup_device((char *)path + 5);

    if (!node) {
        vfs_node_t *cwd = (path[0] == '/') ? fs_root
                          : (t->cwd_node ? t->cwd_node : fs_root);
        node = stat_resolve_node(cwd, path);
        node_owned = node != NULL;
    }
    if (!node) {
        return (uint64_t)-2;
    }
    struct kstat result = {0};
    fill_kstat(&result, node);
    if (node_owned)
        vfs_close(node);
    return copy_statat_result(ks, &result, t && t->seccomp_compat_dispatch);
}

static uint64_t sys_lstat(uint64_t path_ptr, uint64_t statbuf_ptr, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct kstat *ks  = (struct kstat *)statbuf_ptr;
    if (!path_ptr || !ks || !is_user_ptr((uint64_t)ks))
        return (uint64_t)-14;
    char stack_path[256];
    char *heap_path __attribute__((cleanup(stat_path_release))) = NULL;
    const char *path = NULL;
    long length = stat_copy_user_path((const void *)path_ptr, stack_path,
                                      sizeof(stack_path), &heap_path, &path);
    if (length < 0) return (uint64_t)length;

    struct thread *t = sched_get_current();
    vfs_node_t *base  = (t && t->cwd_node && path[0] != '/') ? t->cwd_node : fs_root;

    vfs_node_t *node = vfs_resolve_symlink_node(base, path);
    if (!node) {
        return sys_stat(path_ptr, statbuf_ptr, a2, a3, a4, a5);
    }

    struct kstat result = {0};
    fill_kstat(&result, node);
    vfs_close(node);
    return copy_statat_result(ks, &result, t && t->seccomp_compat_dispatch);
}

static uint64_t sys_fstat(uint64_t fd, uint64_t statbuf_ptr, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct kstat *ks = (struct kstat *)statbuf_ptr;
    if (!ks || !is_user_ptr((uint64_t)ks)) return (uint64_t)-14;

    struct thread *t = sched_get_current();
    if (!FD_IN_RANGE(t, fd) || !fd_is_valid_node(t->fds[fd])) return (uint64_t)-9;

    struct kstat result = {0};
    fill_kstat(&result, t->fds[fd]);
    return copy_statat_result(ks, &result, t->seccomp_compat_dispatch);
}

// ---------------------------------------------------------------------------
// statx
// ---------------------------------------------------------------------------

static uint64_t sys_statx(uint64_t dirfd, uint64_t path_ptr, uint64_t flags,
                           uint64_t mask, uint64_t statxbuf_ptr, uint64_t a5) {
    (void)a5; (void)mask;
    const char *path = (const char *)path_ptr;
    if (!path_ptr) return (uint64_t)-14; /* NULL pathname: EFAULT like Linux */
    if (!statxbuf_ptr ||
        !vmm_is_user_addr_range_valid(statxbuf_ptr, sizeof(struct statx)))
        return (uint64_t)-14;

    struct thread *t = sched_get_current();
    if (!t) return (uint64_t)-1;

    vfs_node_t *node = NULL;
    bool node_owned = false;
    vfs_node_t *base_owned = NULL;
    /* Fault-safe empty check: a user string running into an unmapped page
     * still yields its valid prefix via strncpy_from_user. */
    char kpath_head[1];
    if (strncpy_from_user(kpath_head, path, 1) < 0)
        return (uint64_t)-14;
    if (kpath_head[0] != '\0') {
        /* Copy the full pathname into a kernel buffer so the VFS walk below
         * never dereferences user memory directly. */
        char kpath[512];
        long klen = strncpy_from_user(kpath, path, (long)sizeof(kpath));
        if (klen < 0)
            return (uint64_t)-14;
        if ((size_t)klen >= sizeof(kpath))
            return (uint64_t)-36; /* ENAMETOOLONG */
        kpath[sizeof(kpath) - 1] = '\0';
        const char *kpathp = kpath;
        /* Dynamic /dev nodes (ptmx, pts/N, dri/card0) are not in the VFS
         * tree: mirror newfstatat's fb_lookup_device fast path so statx on
         * /dev/pts/N agrees with fstatat instead of ENOENT. */
        if (strncmp(kpath, "/dev/", 5) == 0) {
            node = fb_lookup_device(kpath + 5);
            node_owned = false; /* fb node: no extra ref to drop */
        }
        if (!node) {
            vfs_node_t *base_dir = fs_root;
            if (kpathp[0] != '/') {
                if ((int)dirfd == AT_FDCWD) {
                    base_dir = (t && t->cwd_node) ? t->cwd_node : fs_root;
                } else {
                    if (!FD_IN_RANGE(t, (int)dirfd) || !t->fds[(int)dirfd]) {
                        if (base_owned) vfs_close(base_owned);
                        return (uint64_t)-9;
                    }
                    base_dir = t->fds[(int)dirfd];
                }
            }
            if ((flags & AT_SYMLINK_NOFOLLOW) && kpathp[0] != '/') {
                node = vfs_resolve_symlink_node(base_dir, kpathp);
            } else if ((flags & AT_SYMLINK_NOFOLLOW) && kpathp[0] == '/') {
                node = vfs_resolve_symlink_node(fs_root, kpathp);
            } else {
                node = stat_resolve_node(base_dir, kpathp);
            }
            node_owned = node != NULL;
        }
    } else {
        if (flags & AT_EMPTY_PATH) {
            if ((int)dirfd == AT_FDCWD) {
                node = (t && t->cwd_node) ? t->cwd_node : fs_root;
                if (node) {
                    vfs_open(node);
                    node_owned = true;
                }
            } else {
                if (!FD_IN_RANGE(t, (int)dirfd) || !t->fds[(int)dirfd])
                    return (uint64_t)-9;
                node = t->fds[(int)dirfd];
            }
        } else {
            /* Empty string without AT_EMPTY_PATH: ENOENT like Linux, not
             * EFAULT (which is reserved for a NULL pointer). */
            if (base_owned) vfs_close(base_owned);
            return (uint64_t)-2;
        }
    }
    if (!node) {
        if (base_owned) vfs_close(base_owned);
        return (uint64_t)-2;
    }

    /* Build the result in kernel memory, then copy it out: direct stores to
     * the user buffer fault without extable cover on some paths. */
    struct statx kstx;
    memset(&kstx, 0, sizeof(kstx));
    kstx.stx_mask    = STATX_BASIC_STATS;
    /* libudev's path canonicalization requires mount identity. IDs are
     * never reused, so the same VFS identity also satisfies UNIQUE. */
    kstx.stx_mnt_id = node->mount_id ? node->mount_id : 1;
    if (mask & STATX_MNT_ID_UNIQUE)
        kstx.stx_mask |= STATX_MNT_ID_UNIQUE;
    else
        kstx.stx_mask |= STATX_MNT_ID;
    /* systemd >= 258 decides "is this a mount point" from this attribute
     * alone and fails with EUNATCH when the kernel does not report it. */
    kstx.stx_attributes_mask = STATX_ATTR_MOUNT_ROOT;
    if (vfs_is_mount_root(node))
        kstx.stx_attributes |= STATX_ATTR_MOUNT_ROOT;
    vfs_node_t *view = node;
    node = vfs_backing_node(view);
    kstx.stx_blksize = 4096;
    kstx.stx_nlink   = node->get_nlink ? node->get_nlink(node) : 1;
    kstx.stx_uid     = node->uid;
    kstx.stx_gid     = node->gid;

    uint32_t mode = node->mask & 07777;
    switch (node->flags & FS_TYPE_MASK) {
    case FS_FILE:      mode |= 0100000; break;
    case FS_DIRECTORY: mode |= 0040000; break;
    case FS_CHARDEV:   mode |= 0020000; break;
    case FS_BLOCKDEV:  mode |= 0060000; break;
    case FS_SYMLINK:   mode |= 0120000; break;
    /* Same table as fill_kstat(): statx used to report FIFOs and sockets as
     * regular files, so coreutils/glibc callers saw "regular empty file". */
    case FS_SOCKET:    mode |= 0140000; break;
    case FS_PIPE:      mode |= 0010000; break;
    default:           mode |= 0100000; break;
    }
    kstx.stx_mode   = (uint16_t)mode;
    kstx.stx_ino    = node->inode;
    kstx.stx_size   = vfs_size(node);
    kstx.stx_blocks = (kstx.stx_size + 511) / 512;
    kstx.stx_atime.tv_sec = (int64_t)node->atime;
    kstx.stx_mtime.tv_sec = (int64_t)node->mtime;
    kstx.stx_ctime.tv_sec = (int64_t)node->ctime;
    kstx.stx_dev_minor = fuse_device_minor(node);
    /* Device numbers for Qt's mount matching (see fill_kstat): block devices
     * report their own number as rdev, files on block filesystems report
     * their filesystem's number as dev. */
    if ((node->flags & FS_TYPE_MASK) == FS_CHARDEV) {
        kstx.stx_rdev_major = (node->inode >> 8) & 0xfffU;
        kstx.stx_rdev_minor = (node->inode & 0xffU) |
                             ((node->inode >> 12) & 0xfff00U);
    } else if ((node->flags & FS_TYPE_MASK) == FS_BLOCKDEV && node->device) {
        struct block_device *bd = (struct block_device *)node->device;
        if (bd && (bd->linux_major || bd->linux_minor)) {
            kstx.stx_rdev_major = bd->linux_major;
            kstx.stx_rdev_minor = bd->linux_minor;
        }
    } else if (((node->flags & FS_TYPE_MASK) == FS_FILE ||
                (node->flags & FS_TYPE_MASK) == FS_DIRECTORY) &&
               node->device && node->statfs &&
               (node->statfs == ext4_statfs_impl ||
                node->statfs == ext2_statfs_impl ||
                node->statfs == fat_statfs_impl ||
                node->statfs == exfat_statfs_impl)) {
        struct block_device *bd = *(struct block_device **)node->device;
        if (bd && (bd->linux_major || bd->linux_minor)) {
            kstx.stx_dev_major = bd->linux_major;
            kstx.stx_dev_minor = bd->linux_minor;
        }
    }
    if (node_owned) vfs_close(view);
    if (base_owned) vfs_close(base_owned);
    if (copy_to_user((void *)statxbuf_ptr, &kstx, sizeof(kstx)) != 0)
        return (uint64_t)-14;
    return 0;
}

// ---------------------------------------------------------------------------
// newfstatat
// ---------------------------------------------------------------------------

static uint64_t fill_statat(uint64_t dirfd, uint64_t pathname_ptr,
                                uint64_t statbuf_ptr, uint64_t flags,
                                uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    const char *path = (const char *)pathname_ptr;
    struct kstat *ks  = (struct kstat *)statbuf_ptr;
    if (!ks) return (uint64_t)-14;

    struct thread *t = sched_get_current();
    if (!t) return (uint64_t)-1;

    if ((flags & AT_EMPTY_PATH) && path && path[0] == '\0') {
        if ((int)dirfd == AT_FDCWD) {
            vfs_node_t *cwd = (t && t->cwd_node) ? t->cwd_node : fs_root;
            fill_kstat(ks, cwd);
            return 0;
        }
        if (!FD_IN_RANGE(t, (int)dirfd) || !fd_is_valid_node(t->fds[(int)dirfd]))
            return (uint64_t)-9;
        fill_kstat(ks, t->fds[(int)dirfd]);
        return 0;
    }
    if (!path) return (uint64_t)-14;

    vfs_node_t *base_dir = fs_root;
    vfs_node_t *base_owned = NULL;
    if (path[0] != '/') {
        if ((int)dirfd == AT_FDCWD) {
            base_dir = (t && t->cwd_node) ? t->cwd_node : fs_root;
        } else {
            if (!FD_IN_RANGE(t, (int)dirfd) || !fd_is_valid_node(t->fds[(int)dirfd]))
                return (uint64_t)-9;
            base_dir = t->fds[(int)dirfd];
            if ((base_dir->flags & FS_TYPE_MASK) != FS_DIRECTORY)
                return (uint64_t)-20;
        }
    }

    vfs_node_t *node = NULL;
    bool node_owned = false;
    if (strncmp(path, "/dev/", 5) == 0)
        node = fb_lookup_device((char *)path + 5);

    if (!node) {
        node = (flags & AT_SYMLINK_NOFOLLOW)
               ? vfs_resolve_symlink_node(base_dir, path)
               : stat_resolve_node(base_dir, path);
        node_owned = node != NULL;
        if (!node) {
            if (base_owned) vfs_close(base_owned);
            return (uint64_t)-2;
        }
    }

    fill_kstat(ks, node);
    if (node_owned) vfs_close(node);
    if (base_owned) vfs_close(base_owned);
    return 0;
}

/* i386 stat64 has 4-byte alignment and a different field order from kstat.
 * Never forward the native 144-byte output into its 96-byte userspace buffer. */
struct compat_stat64 {
    uint64_t dev;
    uint8_t pad0[4];
    uint32_t ino_low, mode, nlink, uid, gid;
    uint64_t rdev;
    uint8_t pad1[4];
    int64_t size;
    uint32_t blksize;
    uint64_t blocks;
    uint32_t atime_sec, atime_nsec, mtime_sec, mtime_nsec, ctime_sec, ctime_nsec;
    uint64_t ino;
} __attribute__((packed, aligned(4)));
_Static_assert(sizeof(struct compat_stat64) == 96, "i386 stat64 size");
_Static_assert(__builtin_offsetof(struct compat_stat64, size) == 44,
               "i386 stat64 size offset");
_Static_assert(__builtin_offsetof(struct compat_stat64, ino) == 88,
               "i386 stat64 inode offset");

static uint64_t copy_statat_result(void *out, const struct kstat *ks, bool compat) {
    if (!compat)
        return copy_to_user(out, ks, sizeof(*ks)) ? (uint64_t)-14 : 0;
    if (ks->st_nlink > UINT32_MAX || (uint64_t)ks->st_blksize > UINT32_MAX)
        return (uint64_t)-75;
    struct compat_stat64 result = {
        .dev=ks->st_dev, .ino_low=(uint32_t)ks->st_ino,
        .mode=ks->st_mode, .nlink=ks->st_nlink, .uid=ks->st_uid, .gid=ks->st_gid,
        .rdev=ks->st_rdev, .size=ks->st_size, .blksize=ks->st_blksize,
        .blocks=ks->st_blocks, .atime_sec=ks->st_atim_sec,
        .atime_nsec=ks->st_atim_nsec, .mtime_sec=ks->st_mtim_sec,
        .mtime_nsec=ks->st_mtim_nsec, .ctime_sec=ks->st_ctim_sec,
        .ctime_nsec=ks->st_ctim_nsec, .ino=ks->st_ino
    };
    return copy_to_user(out, &result, sizeof(result)) ? (uint64_t)-14 : 0;
}


static uint64_t sys_newfstatat(uint64_t dirfd, uint64_t pathname_ptr,
                                uint64_t statbuf_ptr, uint64_t flags,
                                uint64_t a4, uint64_t a5) {
    if (flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW | 0x800 /* AT_NO_AUTOMOUNT */))
        return (uint64_t)-22;
    char stack_path[256];
    char *heap_path __attribute__((cleanup(stat_path_release))) = NULL;
    const char *path = NULL;
    long length = stat_copy_user_path((const void *)pathname_ptr, stack_path,
                                      sizeof(stack_path), &heap_path, &path);
    if (length < 0) return (uint64_t)(length == -36 ? -36 : -14);
    if (!path[0] && !(flags & AT_EMPTY_PATH)) return (uint64_t)-2;
    struct kstat ks = {0};
    uint64_t ret = fill_statat(dirfd, (uint64_t)path, (uint64_t)&ks,
                              flags, a4, a5);
    if (ret) return ret;
    struct thread *t = sched_get_current();
    return copy_statat_result((void *)statbuf_ptr, &ks,
                              t && t->seccomp_compat_dispatch);
}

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
    if (!FD_IN_RANGE(t, fd) || !t->fds[fd]) return (uint64_t)-9;

    vfs_node_t *node = t->fds[fd];
    if (t->fd_flags[fd] & O_PATH) return (uint64_t)-9; // EBADF: O_PATH fds are not readable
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
    if (!FD_IN_RANGE(t, fd) || !t->fds[fd]) return (uint64_t)-9;
    if (!buf_ptr ||
        !vmm_is_user_addr_range_valid(buf_ptr, statfs_user_size()))
        return (uint64_t)-14;

    vfs_node_t        *node = t->fds[fd];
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
