#include "tmpfs_internal.h"

int tmpfs_rename(vfs_node_t *node, char *old_name, char *new_name) {
    if (!node || (node->flags & FS_TYPE_MASK) != FS_DIRECTORY || !node->device)
        return -1;

    vfs_node_t *existing = vfs_dirindex_finddir(node, new_name);
    if (existing) {
        if ((existing->flags & FS_TYPE_MASK) == FS_DIRECTORY)
            return -1;
        tmpfs_unlink(node, new_name);
    }

    vfs_node_t *child = vfs_dirindex_finddir(node, old_name);
    if (!child)
        return -1;

    /* Re-key the entry in the hash under the same lock as the lookup, so a
     * concurrent find cannot see the node under its old bucket and name at
     * once. */
    tmpfs_dir_t *dir = (tmpfs_dir_t *)node->device;
    vfs_dirindex_lock(&dir->di);
    tmpfs_child_t *entry = vfs_dirindex_find_locked(&dir->di, old_name);
    if (entry)
        vfs_dirindex_rename_locked(&dir->di, entry, new_name);
    vfs_dirindex_unlock(&dir->di);
    return entry ? 0 : -1;
}

/* Cross-directory rename within one tmpfs instance: /tmp/.XXXX/s ->
 * /tmp/sddm-... is the Qt QLocalServer pattern (bind to a tempdir socket,
 * chmod, rename into place) that SDDM's greeter socket relies on.  The plain
 * rename op only spans one directory, and the syscall layer used to answer
 * EXDEV for anything else - even on the same filesystem.
 *
 * Directories are refused (-EXDEV, as before): without parent links a move
 * of a directory into its own subtree cannot be detected and would cycle
 * path resolution.  Files, symlinks, sockets and other leaf nodes move by
 * detaching one dirindex wrapper and inserting it in the other directory,
 * so the node object (and any open references, epoll watches, or socket
 * bindings on it) survives the move untouched. */
int tmpfs_rename_cross(vfs_node_t *old_parent, char *old_name,
                       vfs_node_t *new_parent, char *new_name) {
    if (!old_parent || !new_parent || !old_name || !new_name)
        return -22; // EINVAL
    if ((old_parent->flags & FS_TYPE_MASK) != FS_DIRECTORY ||
        (new_parent->flags & FS_TYPE_MASK) != FS_DIRECTORY ||
        !old_parent->device || !new_parent->device)
        return -22; // EINVAL
    /* Same backend (both wired to tmpfs_rename) on the same mount. */
    if (VFS_OP(old_parent, rename) != tmpfs_rename ||
        VFS_OP(new_parent, rename) != tmpfs_rename)
        return -18; // EXDEV
    tmpfs_sb_t *old_sb = tmpfs_sb_from_node(old_parent);
    tmpfs_sb_t *new_sb = tmpfs_sb_from_node(new_parent);
    if (!old_sb || old_sb != new_sb)
        return -18; // EXDEV: different filesystems

    /* Replace an existing non-directory destination first, mirroring
     * tmpfs_rename (own locking, like the same-directory path). */
    vfs_node_t *existing = vfs_dirindex_finddir(new_parent, new_name);
    if (existing) {
        if ((existing->flags & FS_TYPE_MASK) == FS_DIRECTORY)
            return -21; // EISDIR
        if (tmpfs_unlink(new_parent, new_name) != 0)
            return -1;
    }

    tmpfs_dir_t *odir = (tmpfs_dir_t *)old_parent->device;
    tmpfs_dir_t *ndir = (tmpfs_dir_t *)new_parent->device;

    /* One lock at a time: detach from the source first (the entry is then
     * privately owned), rename the node, and insert it into the
     * destination, which handles its own locking and bucket growth.
     * Nesting both index locks would deadlock against insert's own
     * acquisition, and allocating bucket growth under an IRQ-masked
     * spinlock is forbidden - hence this order.  The lookup gaps match
     * the pre-existing races of create/unlink on these backends. */
    vfs_dirindex_lock(&odir->di);
    tmpfs_child_t *entry = vfs_dirindex_find_locked(&odir->di, old_name);
    if (!entry) {
        vfs_dirindex_unlock(&odir->di);
        return -2; // ENOENT: vanished under us
    }
    if ((entry->node->flags & FS_TYPE_MASK) == FS_DIRECTORY) {
        vfs_dirindex_unlock(&odir->di);
        return -18; // EXDEV: directory moves across dirs unsupported
    }
    vfs_dirindex_detach_locked(&odir->di, (vfs_child_t *)entry);
    vfs_dirindex_unlock(&odir->di);

    /* A concurrent create may have repopulated the destination after the
     * pre-lock unlink above; never index two entries under one name. */
    if (vfs_dirindex_find(&ndir->di, new_name)) {
        strncpy(entry->node->name, old_name, VFS_NAME_MAX);
        entry->node->name[VFS_NAME_MAX] = '\0';
        vfs_dirindex_insert(&odir->di, (vfs_child_t *)entry);
        return -17; // EEXIST
    }

    strncpy(entry->node->name, new_name, VFS_NAME_MAX);
    entry->node->name[VFS_NAME_MAX] = '\0';
    if (!vfs_dirindex_insert(&ndir->di, (vfs_child_t *)entry)) {
        /* Only fails when the destination's first bucket array could not
         * be allocated; the source still has its buckets, so roll back. */
        strncpy(entry->node->name, old_name, VFS_NAME_MAX);
        entry->node->name[VFS_NAME_MAX] = '\0';
        vfs_dirindex_insert(&odir->di, (vfs_child_t *)entry);
        return -12; // ENOMEM
    }
    return 0;
}

vfs_node_t *tmpfs_create_root(tmpfs_sb_t *sb) {
    vfs_node_t *root = tmpfs_make_node(sb, "tmp", 0777, FS_DIRECTORY);
    if (!root)
        return NULL;
    tmpfs_wire_dir_ops(root);
    return root;
}

/* A namespace root is pinned by every open path view below it. When the
 * final mount, FD and mapping drops it, retire the directory-owned inode tree
 * and return its data pages rather than leaving persistent boot tmpfs nodes. */
static void tmpfs_retire_private_children(vfs_node_t *node) {
    if ((node->flags & FS_TYPE_MASK) != FS_DIRECTORY || !node->device) return;
    tmpfs_dir_t *dir = node->device;
    for (;;) {
        vfs_dirindex_lock(&dir->di);
        tmpfs_child_t *child = dir->di.children;
        if (child) vfs_dirindex_detach_locked(&dir->di, child);
        vfs_dirindex_unlock(&dir->di);
        if (!child) break;
        tmpfs_retire_private_children(child->node);
        child->node->flags |= FS_DELETED;
        vfs_close(child->node);
        kfree(child);
    }
}
static void tmpfs_destroy_private_root(vfs_node_t *node) {
    tmpfs_retire_private_children(node);
    tmpfs_destroy_node(node);
}

#define TMPFS_TREE_MAX_DEPTH 32

/* A looked-up child holds a reference on its directory for as long as it
 * exists; those are not users. */
static bool tmpfs_dir_busy(vfs_node_t *node, uint32_t base_refs, int depth) {
    if (depth >= TMPFS_TREE_MAX_DEPTH)
        return true;
    tmpfs_dir_t *dir = node->device;
    uint32_t expected = base_refs;
    bool busy = false;
    vfs_dirindex_lock(&dir->di);
    for (tmpfs_child_t *c = dir->di.children; c && !busy; c = c->next) {
        vfs_node_t *n = c->node;
        if (__atomic_load_n(&n->parent_node, __ATOMIC_ACQUIRE) == node)
            expected++;
        if ((n->flags & FS_TYPE_MASK) == FS_DIRECTORY && n->device)
            busy = tmpfs_dir_busy(n, 1, depth + 1);
        else
            busy = __atomic_load_n(&n->refcount, __ATOMIC_ACQUIRE) > 1;
    }
    vfs_dirindex_unlock(&dir->di);
    return busy || __atomic_load_n(&node->refcount, __ATOMIC_ACQUIRE) > expected;
}

bool tmpfs_tree_busy(vfs_node_t *root, uint32_t base_refs) {
    return root->device && tmpfs_dir_busy(root, base_refs, 0);
}

/* Directories own their children and looked-up children pin their directory.
 * Drop the second half, or the root's last user never leaves. */
static void tmpfs_drop_parent_links(vfs_node_t *node, int depth) {
    if (depth >= TMPFS_TREE_MAX_DEPTH)
        return;
    tmpfs_dir_t *dir = node->device;
    vfs_dirindex_lock(&dir->di);
    for (tmpfs_child_t *c = dir->di.children; c; c = c->next) {
        if ((c->node->flags & FS_TYPE_MASK) == FS_DIRECTORY && c->node->device)
            tmpfs_drop_parent_links(c->node, depth + 1);
        vfs_node_release_parent(c->node);
    }
    vfs_dirindex_unlock(&dir->di);
}

static void tmpfs_make_private(vfs_node_t *root) {
    tmpfs_sb_from_node(root)->private = true;
    root->destroy = tmpfs_destroy_private_root;
    __atomic_or_fetch(&root->flags, FS_AUTODESTROY, __ATOMIC_RELEASE);
}

void tmpfs_tree_detach(vfs_node_t *root) {
    if (!root->device)
        return;
    tmpfs_make_private(root);
    tmpfs_drop_parent_links(root, 0);
}
uint64_t tmpfs_default_max_bytes(void) {
    uint64_t half_ram = pmm_get_total_memory() / 2;
    return half_ram > TMPFS_DEFAULT_MAX_BYTES ? half_ram : TMPFS_DEFAULT_MAX_BYTES;
}

vfs_node_t *tmpfs_create_private_root(void) {
    tmpfs_sb_t *sb = kmalloc(sizeof(*sb));
    if (!sb) return NULL;
    memset(sb, 0, sizeof(*sb));
    sb->max_bytes = tmpfs_default_max_bytes();
    sb->max_inodes = TMPFS_DEFAULT_MAX_INODES;
    spinlock_init(&sb->lock);
    vfs_node_t *root = tmpfs_create_root(sb);
    if (!root) { kfree(sb); return NULL; }
    root->flags &= ~FS_PERSISTENT;
    tmpfs_make_private(root);
    root->mask = 0755;
    return root;
}

void tmpfs_mount_at_sized(const char *path, uint64_t max_bytes,
                           uint64_t max_inodes) {
    tmpfs_sb_t *sb = kmalloc(sizeof(tmpfs_sb_t));
    if (!sb)
        return;

    memset(sb, 0, sizeof(*sb));
    sb->max_bytes   = max_bytes  ? max_bytes  : tmpfs_default_max_bytes();
    sb->max_inodes  = max_inodes ? max_inodes : TMPFS_DEFAULT_MAX_INODES;
    spinlock_init(&sb->lock);

    vfs_node_t *mountpoint = vfs_resolve_path(path);
    if (!mountpoint) {
        if (fs_root && VFS_OP(fs_root, mkdir)) {
            const char *base = path;
            for (const char *p = path; *p; p++)
                if (*p == '/')
                    base = p + 1;
            fs_root->ops->mkdir(fs_root, (char *)base, 0777);
            mountpoint = vfs_resolve_path(path);
        }
    }

    if (!mountpoint) {
        kfree(sb);
        kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                               " tmpfs: mountpoint not found: "));
        kprintf("%s", (path));
        kprintf("%s", ("\n"));
        return;
    }

    vfs_node_t *root = tmpfs_create_root(sb);
    if (!root) {
        vfs_close(mountpoint);
        kfree(sb);
        kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                               " tmpfs: failed to create root node\n"));
        return;
    }

    const char *name = path;
    for (const char *p = path; *p; p++)
        if (*p == '/')
            name = p + 1;
    strncpy(root->name, name, VFS_NAME_MAX);
    root->name[VFS_NAME_MAX] = '\0';

    vfs_mount_ex(mountpoint, root, "tmpfs", "tmpfs", path);

    kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " tmpfs mounted at "));
    kprintf("%s", (path));
    kprintf("%s", (" (max="));
    kprintf("%llu", (unsigned long long)(sb->max_bytes / (1024 * 1024)));
    kprintf("%s", ("MB inodes="));
    kprintf("%llu", (unsigned long long)(sb->max_inodes));
    kprintf("%s", (")\n"));
    vfs_close(mountpoint);
}

void tmpfs_mount_at(const char *path) {
    tmpfs_mount_at_sized(path, tmpfs_default_max_bytes(),
                         TMPFS_DEFAULT_MAX_INODES);
}
