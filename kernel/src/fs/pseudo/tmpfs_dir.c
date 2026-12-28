#include "tmpfs_internal.h"

static int tmpfs_statfs(vfs_node_t *node, struct statfs_buf *buf);

static int tmpfs_create(vfs_node_t *node, char *name, uint16_t permission);
static int tmpfs_mkdir(vfs_node_t *node, char *name, uint16_t permission);
static int tmpfs_rmdir(vfs_node_t *node, char *name);
static int tmpfs_symlink(vfs_node_t *node, char *name, char *target);
static int tmpfs_readlink(vfs_node_t *node, char *buf, uint32_t size);
static int tmpfs_mknod(vfs_node_t *node, char *name, uint16_t permission,
                        uint32_t flags, void *device);

static uint32_t tmpfs_next_inode = 1;

static void tmpfs_payload_get(tmpfs_sb_t *sb) {
    __atomic_add_fetch(&sb->payloads, 1, __ATOMIC_RELAXED);
}

static uint32_t tmpfs_alloc_inode(tmpfs_sb_t *sb) {
    spinlock_acquire(&sb->lock);
    if (sb->used_inodes >= sb->max_inodes) {
        spinlock_release(&sb->lock);
        return 0;
    }
    sb->used_inodes++;
    spinlock_release(&sb->lock);
    return __atomic_fetch_add(&tmpfs_next_inode, 1, __ATOMIC_RELAXED);
}

static void tmpfs_free_inode(tmpfs_sb_t *sb) {
    spinlock_acquire(&sb->lock);
    if (sb->used_inodes > 0)
        sb->used_inodes--;
    spinlock_release(&sb->lock);
}

bool tmpfs_owns_node(const vfs_node_t *node) {
    return node && VFS_OP(node, statfs) == tmpfs_statfs;
}

static int tmpfs_statfs(vfs_node_t *node, struct statfs_buf *buf) {
    if (!node || !buf)
        return -1;
    tmpfs_sb_t *sb = tmpfs_sb_from_node(node);
    /* Device nodes created via tmpfs_mknod() carry the driver's payload in
     * ->device, not a tmpfs_sb, so sb lookup fails. Report the default
     * budget rather than -1 (which would surface as 0 B in df/Plasma). */
    uint64_t max_bytes = sb ? sb->max_bytes : TMPFS_DEFAULT_MAX_BYTES;
    uint64_t max_inodes = sb ? sb->max_inodes : TMPFS_DEFAULT_MAX_INODES;
    uint64_t used_bytes = 0, used_inodes = 0;
    if (sb) {
      spinlock_acquire(&sb->lock);
      used_bytes = sb->used_bytes;
      used_inodes = sb->used_inodes;
      spinlock_release(&sb->lock);
    }

    uint64_t total_pages = max_bytes / PAGE_SIZE;
    uint64_t used_pages  = (used_bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t free_pages  = total_pages > used_pages ? total_pages - used_pages : 0;
    uint64_t free_inodes = max_inodes > used_inodes
                               ? max_inodes - used_inodes : 0;

    buf->f_type    = TMPFS_MAGIC;
    buf->f_bsize   = PAGE_SIZE;
    buf->f_blocks  = (int64_t)total_pages;
    buf->f_bfree   = (int64_t)free_pages;
    buf->f_bavail  = (int64_t)free_pages;
    buf->f_files   = (int64_t)max_inodes;
    buf->f_ffree   = (int64_t)free_inodes;
    buf->f_fsid[0] = 0;
    buf->f_fsid[1] = 0;
    buf->f_namelen = 255;
    buf->f_frsize  = PAGE_SIZE;
    buf->f_flags   = 0;
    return 0;
}

static struct dirent *tmpfs_readdir(vfs_node_t *node, uint64_t index) {
    if (!node || !node->device)
        return NULL;

    struct dirent *d = vfs_readdir_buffer();
    memset(d, 0, sizeof(struct dirent));

    if (index == 0) {
        strcpy(d->name, ".");
        d->ino = node->inode;
        d->d_type = DT_DIR;
        d->d_off = 1;
        return d;
    }
    if (index == 1) {
        strcpy(d->name, "..");
        d->ino = node->inode;
        d->d_type = DT_DIR;
        d->d_off = 2;
        return d;
    }

    tmpfs_dir_t   *dir  = (tmpfs_dir_t *)node->device;

    /* Stable cookies let this descriptor resume after siblings are removed.
     * The pointer cursor keeps sequential reads O(1); stale or interleaved
     * positions find the next older cookie under the index lock. */
    vfs_dirindex_lock(&dir->di);
    tmpfs_child_t *cursor = dir->di.cursor;
    tmpfs_child_t *curr;
    if (index == 2) {
        curr = dir->di.children;
    } else if (cursor && index == dir->di.cursor_cookie) {
        curr = cursor->next;
    } else {
        curr = dir->di.children;
        while (curr && curr->cookie >= index)
            curr = curr->next;
    }
    dir->di.cursor = curr;
    dir->di.cursor_cookie = curr ? curr->cookie : 0;

    if (curr) {
        strncpy(d->name, curr->node->name, VFS_NAME_MAX);
        d->name[VFS_NAME_MAX] = '\0';
        d->ino = curr->node->inode;
        d->d_type = vfs_dtype(curr->node->flags);
        d->d_off = curr->cookie;
    }
    vfs_dirindex_unlock(&dir->di);

    if (curr)
        return d;
    return NULL;
}

/* Name lookup is the shared dirindex implementation (dirindex.h): "." and
 * ".." resolve to the node itself, a found child is returned bare - both
 * exactly as the old list-walk did. */

static bool tmpfs_add_child(vfs_node_t *parent, vfs_node_t *child) {
    tmpfs_child_t *cn  = kmalloc(sizeof(tmpfs_child_t));
    if (!cn)
        return false;
    cn->node = child;
    if (!vfs_dirindex_insert(&((tmpfs_dir_t *)parent->device)->di, cn)) {
        kfree(cn);
        return false;
    }
    return true;
}

/* Creation failed after the node was built: release payload + node and put
 * back the inode quota.  `sb` is passed explicitly because tmpfs_sb_from_node()
 * cannot see it for every node type (mknod devices report NULL).  destroy is
 * invoked only when the node carries one - mknod nodes deliberately do not,
 * since their device payload belongs to the driver. */
static void tmpfs_discard_node(vfs_node_t *n, tmpfs_sb_t *sb) {
    if (n->destroy)
        n->destroy(n);
    kfree(n);
    if (sb)
        tmpfs_free_inode(sb);
}

static int tmpfs_chmod(vfs_node_t *node, uint16_t permission) {
    if (!node)
        return -1;
    node->mask = permission & 0x0FFF;
    return 0;
}

static int tmpfs_chown(vfs_node_t *node, uint32_t uid, uint32_t gid) {
    if (!node)
        return -1;
    node->uid = uid;
    node->gid = gid;
    return 0;
}

/* Anonymous shmem shares the page-backed storage implementation, without
 * a directory entry or mount lifetime. Its mappings pin the vnode normally. */
static tmpfs_sb_t memfd_sb = {
    .max_bytes = UINT64_MAX, .max_inodes = UINT32_MAX,
    .lock = SPINLOCK_INIT
};
static void tmpfs_destroy_memfd(vfs_node_t *node) {
    tmpfs_destroy_node(node);
    tmpfs_free_inode(&memfd_sb);
}
vfs_node_t *tmpfs_create_memfd(const char *name) {
    vfs_node_t *node = tmpfs_make_node(&memfd_sb, name, 0600, FS_FILE);
    if (!node) return NULL;
    node->flags = FS_FILE | FS_AUTODESTROY;
    node->destroy = tmpfs_destroy_memfd;
    node->mmap_shared_only = false;
    node->mmap_private_pmm_refs = true;
    return node;
}

void tmpfs_wire_dir_ops(vfs_node_t *n) {
    static const struct vfs_node_ops tmpfs_dir_ops = {
        .create  = tmpfs_create,
        .mkdir   = tmpfs_mkdir,
        .unlink  = tmpfs_unlink,
        .rmdir   = tmpfs_rmdir,
        .rename  = tmpfs_rename,
        .symlink = tmpfs_symlink,
        .mknod   = tmpfs_mknod,
        .chmod   = tmpfs_chmod,
        .chown   = tmpfs_chown,
        .statfs  = tmpfs_statfs,
    };
    n->ops = &tmpfs_dir_ops;
}

vfs_node_t *tmpfs_make_node(tmpfs_sb_t *sb, const char *name,
                                    uint16_t perm, uint32_t type) {
    uint32_t ino = tmpfs_alloc_inode(sb);
    if (!ino)
        return NULL;

    vfs_node_t *n = kmalloc(sizeof(vfs_node_t));
    if (!n) {
        tmpfs_free_inode(sb);
        return NULL;
    }
    vfs_node_init(n);
    strncpy(n->name, name, VFS_NAME_MAX);
    n->name[VFS_NAME_MAX] = '\0';
    n->mask      = perm;
    n->uid       = 0;
    n->gid       = 0;
    n->flags     = type | FS_PERSISTENT;
    n->inode     = ino;
    n->length    = 0;
    n->impl      = 0;
    n->ptr       = NULL;
    static const struct vfs_node_ops tmpfs_base_ops = {
        .chmod  = tmpfs_chmod,
        .chown  = tmpfs_chown,
        .statfs = tmpfs_statfs,
    };
    static const struct vfs_node_ops tmpfs_file_ops = {
        .truncate  = tmpfs_truncate,
        .fallocate = tmpfs_fallocate,
        .chmod     = tmpfs_chmod,
        .chown     = tmpfs_chown,
        .statfs    = tmpfs_statfs,
    };
    n->ops       = (type == FS_FILE) ? &tmpfs_file_ops : &tmpfs_base_ops;
    n->destroy   = tmpfs_destroy_node;

    if (type == FS_FILE) {
        tmpfs_file_t *f = kmalloc(sizeof(tmpfs_file_t));
        if (!f) {
            kfree(n);
            tmpfs_free_inode(sb);
            return NULL;
        }
        rave_init(&f->pages);
        f->num_pages = 0;
        f->sb        = sb;
        spinlock_init(&f->lock);
        n->device   = f;
        tmpfs_payload_get(sb);
        n->read     = tmpfs_read;
        n->write    = tmpfs_write;
        n->mmap     = tmpfs_mmap;
        n->mmap_shared_only = true;
        n->mmap_shared_pmm_refs = true;
    } else if (type == FS_DIRECTORY) {
        tmpfs_dir_t *d = kmalloc(sizeof(tmpfs_dir_t));
        if (!d) {
            kfree(n);
            tmpfs_free_inode(sb);
            return NULL;
        }
        vfs_dirindex_init(&d->di);
        d->sb       = sb;
        d->cgroup   = NULL;
        n->device   = d;
        tmpfs_payload_get(sb);
        n->readdir  = tmpfs_readdir;
        n->finddir  = vfs_dirindex_finddir_ref;
    }

    return n;
}

static int tmpfs_create(vfs_node_t *node, char *name, uint16_t permission) {
    if (!node || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY)
        return -1;
    if (vfs_dirindex_finddir(node, name))
        return -1;

    tmpfs_sb_t *sb    = ((tmpfs_dir_t *)node->device)->sb;
    vfs_node_t *child = tmpfs_make_node(sb, name, permission, FS_FILE);
    if (!child)
        return -1;

    if (!tmpfs_add_child(node, child)) {
        tmpfs_discard_node(child, sb);
        return -1;
    }
    return 0;
}

/* cgroup2 mounts are tmpfs with stub control files (cgroup2_mount_at seeds
 * the root). A cgroup directory needs its own set: systemd creates init.scope
 * and writes its PID to init.scope/cgroup.procs before allocating the manager.
 * cgroup.procs, cgroup.threads and cgroup.events are bound to cgroupfs.c and
 * read back live membership; writes to the others land in the stub files and
 * have no effect. Child cgroups also get the cpu/memory/pids interface files
 * the root advertises, holding Linux's defaults: systemd reads them back and
 * an empty file is ENODATA. There is no cgroup.kill: a no-op one would make
 * systemd skip killing processes itself, so it uses cgroup.procs + kill(). */
static const struct {
    const char *name;
    enum cgroupfs_file kind;
} tmpfs_cgroup_bound_files[] = {
    {"cgroup.controllers", CGROUPFS_CONTROLLERS},
    {"cgroup.procs", CGROUPFS_PROCS},
    {"cgroup.threads", CGROUPFS_THREADS},
    {"cgroup.subtree_control", CGROUPFS_SUBTREE_CONTROL},
    {"cgroup.events", CGROUPFS_EVENTS},
    {"cgroup.kill", CGROUPFS_KILL},
    {"cgroup.freeze", CGROUPFS_FREEZE},
    {"cpu.weight", CGROUPFS_CPU_WEIGHT},
    {"cpu.max", CGROUPFS_CPU_MAX},
    {"cpu.stat", CGROUPFS_CPU_STAT},
    {"cpu.pressure", CGROUPFS_CPU_PRESSURE},
    {"memory.current", CGROUPFS_MEM_CURRENT},
    {"memory.min", CGROUPFS_MEM_MIN},
    {"memory.low", CGROUPFS_MEM_LOW},
    {"memory.high", CGROUPFS_MEM_HIGH},
    {"memory.max", CGROUPFS_MEM_MAX},
    {"memory.oom.group", CGROUPFS_MEM_OOM_GROUP},
    {"memory.events", CGROUPFS_MEM_EVENTS},
    {"memory.stat", CGROUPFS_MEM_STAT},
    {"memory.pressure", CGROUPFS_MEM_PRESSURE},
    {"pids.current", CGROUPFS_PIDS_CURRENT},
    {"pids.max", CGROUPFS_PIDS_MAX},
    {"pids.events", CGROUPFS_PIDS_EVENTS},
    {"io.pressure", CGROUPFS_IO_PRESSURE},
    {NULL, 0}};

static const struct {
    const char *name;
    const char *init;
} tmpfs_cgroup_static_files[] = {
    {"cgroup.type", "domain\n"},
    {"memory.swap.max", "max\n"},
    {"memory.zswap.max", "max\n"},
    {"memory.zswap.writeback", "1\n"},
    {NULL, NULL}};

static void tmpfs_cgroup_bind(vfs_node_t *dir, char *name,
                              struct cgroupfs_group *group,
                              enum cgroupfs_file kind) {
    vfs_node_t *f = vfs_finddir(dir, name);
    if (f) {
        cgroupfs_bind_file(f, group, kind);
        vfs_close(f);
    }
}

void tmpfs_cgroup_populate_group(vfs_node_t *dir, struct cgroupfs_group *group) {
    if (!dir || !group)
        return;
    ((tmpfs_dir_t *)dir->device)->cgroup = group;

    for (int i = 0; tmpfs_cgroup_bound_files[i].name; i++) {
        char *name = (char *)tmpfs_cgroup_bound_files[i].name;
        if (tmpfs_create(dir, name, 0644) == 0)
            tmpfs_cgroup_bind(dir, name, group, tmpfs_cgroup_bound_files[i].kind);
    }
    for (int i = 0; tmpfs_cgroup_static_files[i].name; i++) {
        char *name = (char *)tmpfs_cgroup_static_files[i].name;
        const char *init = tmpfs_cgroup_static_files[i].init;
        if (tmpfs_create(dir, name, 0644) != 0 || !init)
            continue;
        vfs_node_t *f = vfs_finddir(dir, name);
        if (f) {
            vfs_write(f, 0, (uint32_t)strlen(init), (uint8_t *)init);
            vfs_close(f);
        }
    }
}

/* Linux gives every interface file of a new cgroup the creator's fsuid and
 * fsgid. A delegated manager (systemd --user, uid 1000) mkdirs
 * session.slice/dbus-broker.service and must then write that cgroup's
 * cgroup.procs; root-owned 0644 files made every child exit 219/CGROUP. */
static void tmpfs_cgroup_own_file(vfs_node_t *dir, const char *name,
                                  uint32_t uid, uint32_t gid) {
    vfs_node_t *f = vfs_finddir(dir, (char *)name);
    if (f) {
        if ((f->flags & FS_TYPE_MASK) == FS_FILE) {
            f->uid = uid;
            f->gid = gid;
        }
        vfs_close(f);
    }
}

static void tmpfs_cgroup_own_files(vfs_node_t *dir, uint32_t uid, uint32_t gid) {
    for (int i = 0; tmpfs_cgroup_bound_files[i].name; i++)
        tmpfs_cgroup_own_file(dir, tmpfs_cgroup_bound_files[i].name, uid, gid);
    for (int i = 0; tmpfs_cgroup_static_files[i].name; i++)
        tmpfs_cgroup_own_file(dir, tmpfs_cgroup_static_files[i].name, uid, gid);
}

static void tmpfs_cgroup_populate(vfs_node_t *parent, vfs_node_t *dir) {
    tmpfs_dir_t *pdir = (tmpfs_dir_t *)parent->device;
    if (!pdir->cgroup)
        pdir->cgroup = cgroupfs_group_create(NULL);
    struct cgroupfs_group *group = cgroupfs_group_create(pdir->cgroup);
    if (!group)
        return;
    cgroupfs_group_set_name(group, dir->name);
    tmpfs_cgroup_populate_group(dir, group);
    struct thread *t = sched_get_current();
    if (t && (t->fsuid || t->fsgid))
        tmpfs_cgroup_own_files(dir, t->fsuid, t->fsgid);
}

struct cgroupfs_group *tmpfs_cgroup_of(vfs_node_t *dir) {
    if (dir && dir->view_backing)
        dir = dir->view_backing;
    if (!dir || (dir->flags & FS_TYPE_MASK) != FS_DIRECTORY ||
        VFS_OP(dir, mkdir) != tmpfs_mkdir || !dir->device)
        return NULL;
    tmpfs_dir_t *d = (tmpfs_dir_t *)dir->device;
    return d->sb && d->sb->cgroupfs ? d->cgroup : NULL;
}

/* rmdir on a real cgroup ignores its control files. Drop the stubs when they
 * are all that is left and no live process is still in the cgroup, so the
 * emptiness check in tmpfs_rmdir passes; a cgroup that still has child
 * cgroups or member processes keeps its files and fails rmdir. */
static void tmpfs_cgroup_clear(vfs_node_t *parent, char *name) {
    vfs_node_t *dir = vfs_finddir(parent, name);
    if (!dir)
        return;
    if ((dir->flags & FS_TYPE_MASK) == FS_DIRECTORY && dir->device) {
        uint32_t stubs = 0;
        for (int i = 0; tmpfs_cgroup_bound_files[i].name; i++) {
            vfs_node_t *f = vfs_finddir(dir, (char *)tmpfs_cgroup_bound_files[i].name);
            if (f) {
                if ((f->flags & FS_TYPE_MASK) == FS_FILE)
                    stubs++;
                vfs_close(f);
            }
        }
        for (int i = 0; tmpfs_cgroup_static_files[i].name; i++) {
            vfs_node_t *f = vfs_finddir(dir, (char *)tmpfs_cgroup_static_files[i].name);
            if (f) {
                if ((f->flags & FS_TYPE_MASK) == FS_FILE)
                    stubs++;
                vfs_close(f);
            }
        }
        vfs_dirindex_t *di = vfs_dirindex_of(dir);
        vfs_dirindex_lock(di);
        bool only_stubs = di->count == stubs;
        vfs_dirindex_unlock(di);
        if (only_stubs &&
            cgroupfs_group_remove(((tmpfs_dir_t *)dir->device)->cgroup)) {
            for (int i = 0; tmpfs_cgroup_bound_files[i].name; i++)
                tmpfs_unlink(dir, (char *)tmpfs_cgroup_bound_files[i].name);
            for (int i = 0; tmpfs_cgroup_static_files[i].name; i++)
                tmpfs_unlink(dir, (char *)tmpfs_cgroup_static_files[i].name);
        }
    }
    vfs_close(dir);
}

static int tmpfs_mkdir(vfs_node_t *node, char *name, uint16_t permission) {
    if (!node || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY)
        return -1;
    if (vfs_dirindex_finddir(node, name))
        return -1;

    tmpfs_sb_t *sb    = ((tmpfs_dir_t *)node->device)->sb;
    vfs_node_t *child = tmpfs_make_node(sb, name, permission, FS_DIRECTORY);
    if (!child)
        return -1;

    tmpfs_wire_dir_ops(child);
    if (!tmpfs_add_child(node, child)) {
        tmpfs_discard_node(child, sb);
        return -1;
    }
    if (sb->cgroupfs)
        tmpfs_cgroup_populate(node, child);
    return 0;
}

static int tmpfs_symlink(vfs_node_t *node, char *name, char *target) {
    if (!node || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY)
        return -1;
    if (vfs_dirindex_finddir(node, name))
        return -1;

    tmpfs_sb_t *sb  = ((tmpfs_dir_t *)node->device)->sb;
    uint32_t    ino = tmpfs_alloc_inode(sb);
    if (!ino)
        return -1;

    vfs_node_t *child = kmalloc(sizeof(vfs_node_t));
    if (!child) {
        tmpfs_free_inode(sb);
        return -1;
    }
    vfs_node_init(child);
    strncpy(child->name, name, VFS_NAME_MAX);
    child->name[VFS_NAME_MAX] = '\0';
    child->mask      = 0777;
    child->flags     = FS_SYMLINK | FS_PERSISTENT;
    child->inode     = ino;
    child->impl      = 0;
    static const struct vfs_node_ops tmpfs_symlink_ops = {
        .chmod    = tmpfs_chmod,
        .chown    = tmpfs_chown,
        .statfs   = tmpfs_statfs,
        .readlink = tmpfs_readlink,
    };
    child->ops = &tmpfs_symlink_ops;

    tmpfs_symlink_t *sl = kmalloc(sizeof(tmpfs_symlink_t));
    if (!sl) {
        kfree(child);
        tmpfs_free_inode(sb);
        return -1;
    }
    strncpy(sl->target, target, 511);
    sl->target[511] = '\0';
    sl->sb          = sb;
    child->device   = sl;
    tmpfs_payload_get(sb);
    child->length   = (uint32_t)strlen(sl->target);
    /* Let the standard teardown release the target buffer.  Without this the
     * last close of an unlinked symlink freed the node but leaked sl - and a
     * failed insert would leak it immediately. */
    child->destroy  = tmpfs_destroy_node;

    if (!tmpfs_add_child(node, child)) {
        tmpfs_discard_node(child, sb);
        return -1;
    }
    return 0;
}

static int tmpfs_readlink(vfs_node_t *node, char *buf, uint32_t size) {
    if (!node || !node->device || !buf || size == 0)
        return -1;
    tmpfs_symlink_t *sl  = (tmpfs_symlink_t *)node->device;
    uint32_t         len = (uint32_t)strlen(sl->target);
    if (len > size)
        len = size;
    memcpy(buf, sl->target, len);
    return (int)len;
}

static int tmpfs_mknod(vfs_node_t *node, char *name, uint16_t permission,
                        uint32_t flags, void *device) {
    if (!node || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY)
        return -1;
    if (vfs_dirindex_finddir(node, name))
        return -1;

    tmpfs_sb_t *sb  = ((tmpfs_dir_t *)node->device)->sb;
    uint32_t    ino = tmpfs_alloc_inode(sb);
    if (!ino)
        return -1;

    vfs_node_t *child = kmalloc(sizeof(vfs_node_t));
    if (!child) {
        tmpfs_free_inode(sb);
        return -1;
    }
    vfs_node_init(child);
    strncpy(child->name, name, VFS_NAME_MAX);
    child->name[VFS_NAME_MAX] = '\0';
    child->mask      = permission & 0x0FFF;
    child->flags     = (flags & FS_TYPE_MASK) | FS_PERSISTENT;
    child->inode     = ino;
    child->impl      = 0;
    child->device    = device;
    static const struct vfs_node_ops tmpfs_mknod_ops = {
        .chmod  = tmpfs_chmod,
        .chown  = tmpfs_chown,
        .statfs = tmpfs_statfs,
    };
    child->ops = &tmpfs_mknod_ops;

    if (!tmpfs_add_child(node, child)) {
        /* No destroy on mknod nodes: device is the caller's payload.
         * The inode quota is put back explicitly. */
        kfree(child);
        tmpfs_free_inode(sb);
        return -1;
    }
    return 0;
}

int tmpfs_unlink(vfs_node_t *node, char *name) {
    if (!node || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY || !node->device)
        return -1;

    tmpfs_dir_t *dir = (tmpfs_dir_t *)node->device;

    vfs_dirindex_lock(&dir->di);
    tmpfs_child_t *curr = vfs_dirindex_find_locked(&dir->di, name);
    if (!curr) {
        vfs_dirindex_unlock(&dir->di);
        return -1;
    }
    uint32_t type = curr->node->flags & FS_TYPE_MASK;
    if (type == FS_DIRECTORY) {
        vfs_dirindex_unlock(&dir->di);
        return -1;
    }
    vfs_dirindex_detach_locked(&dir->di, curr);
    vfs_dirindex_unlock(&dir->di);

    /* Past the lock: retire can run ->destroy (page teardown) and the
     * wrapper free needs no exclusion once it is out of both views. */
    tmpfs_sb_t *sb = tmpfs_sb_from_node(curr->node);
    if (sb)
        tmpfs_free_inode(sb);

    /* The name is gone, but descriptors and mappings may still hold
     * references: mark deleted and release the directory's reference. */
    curr->node->flags |= FS_DELETED;
    vfs_close(curr->node);
    kfree(curr);
    return 0;
}

static int tmpfs_rmdir(vfs_node_t *node, char *name) {
    if (!node || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY || !node->device)
        return -1;

    tmpfs_dir_t *dir = (tmpfs_dir_t *)node->device;
    if (dir->sb && dir->sb->cgroupfs)
        tmpfs_cgroup_clear(node, name);

    vfs_dirindex_lock(&dir->di);
    tmpfs_child_t *curr = vfs_dirindex_find_locked(&dir->di, name);
    if (!curr || (curr->node->flags & FS_TYPE_MASK) != FS_DIRECTORY ||
        !curr->node->device) {
        vfs_dirindex_unlock(&dir->di);
        return -1;
    }
    /* Emptiness is the child's count; nesting child under parent (depth
     * order, the only nesting here) makes the check atomic against a
     * concurrent create inside the child. */
    vfs_dirindex_t *child_di = vfs_dirindex_of(curr->node);
    vfs_dirindex_lock(child_di);
    bool empty = child_di->count == 0;
    if (empty)
        vfs_dirindex_detach_locked(&dir->di, curr);
    vfs_dirindex_unlock(child_di);
    vfs_dirindex_unlock(&dir->di);
    if (!empty)
        return -1;

    tmpfs_sb_t *sb = tmpfs_sb_from_node(curr->node);
    if (sb)
        tmpfs_free_inode(sb);
    /* Same deferred teardown as unlink: an open directory descriptor
     * keeps the node (and its child list) alive. Drop the directory's
     * ownership reference; the last close releases payload + node. */
    curr->node->flags |= FS_DELETED;
    vfs_close(curr->node);
    kfree(curr);
    return 0;
}
