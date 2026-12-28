#include "ext4_mount_internal.h"

static ext4_mount_t *ext4_init_mount(struct block_device *dev, bool read_only) {
    uint32_t dev_ss = dev->sector_size ? dev->sector_size : 512;
    if (dev_ss != 512) {
        kprintf("%s", ("[EXT4] Unsupported device sector size.\n"));
        return NULL;
    }
    uint8_t sb_buf[1024];
    if (dev->read_sectors(dev, 2, 2, sb_buf)) {
        kprintf("%s", ("[EXT4] Failed to read superblock sectors.\n"));
        return NULL;
    }

    ext2_superblock_t *sb = (ext2_superblock_t *)sb_buf;
    if (sb->s_magic != EXT2_MAGIC) {
        kprintf("%s", ("[EXT4] Invalid magic number.\n"));
        return NULL;
    }

    bool features_ro = false;
    if (ext4_check_feature_flags(sb, true, &features_ro) != 0) {
        return NULL;
    }

    ext4_mount_t *mnt = kmalloc(sizeof(ext4_mount_t));
    if (!mnt)
        return NULL;
    memset(mnt, 0, sizeof(ext4_mount_t));

    ext2_mount_t *base = &mnt->base;
    spinlock_init(&base->cache_lock);

    base->dev = dev;
    memcpy(&base->sb, sb, sizeof(ext2_superblock_t));
    base->read_only = read_only || features_ro;
    base->no_replay = read_only;
    base->block_size      = 1024 << base->sb.s_log_block_size;
    base->inodes_per_group = base->sb.s_inodes_per_group;
    base->inode_size      = (base->sb.s_rev_level >= 1)
                                ? base->sb.s_inode_size
                                : EXT2_GOOD_OLD_INODE_SIZE;
    base->blocks_count = ext2_sb_blocks_count(&base->sb);
    base->free_blocks_count = ext2_sb_free_blocks_count(&base->sb);
    base->reserved_blocks_count = ext2_sb_reserved_blocks_count(&base->sb);
    /* Validate the on-disk inode size (see ext2_mount): power of two,
     * at least sizeof(ext2_inode_t), no larger than the block size.
     * ext2_read_inode() memcpys a full inode at
     * (index*inode_size) % block_size within a block buffer. */
    if (base->inode_size < sizeof(ext2_inode_t) ||
        (base->inode_size & (base->inode_size - 1)) ||
        base->inode_size > base->block_size) {
        kprintf("%s", ("[EXT4] Invalid inode size in superblock.\n"));
        kfree(mnt);
        return NULL;
    }
    uint32_t sectors_per_block = base->block_size / 512;
    if (!base->sb.s_blocks_per_group ||
        base->blocks_count <= base->sb.s_first_data_block ||
        !sectors_per_block || base->block_size % 512 ||
        (dev->total_sectors &&
         base->blocks_count > dev->total_sectors / sectors_per_block)) {
        kfree(mnt);
        return NULL;
    }
    uint32_t bitmap_capacity = base->block_size * 8u;
    bool has_64bit =
        (base->sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) != 0;
    if (base->sb.s_blocks_per_group > bitmap_capacity ||
        !base->inodes_per_group || base->inodes_per_group > bitmap_capacity ||
        (!has_64bit && (base->sb.s_blocks_per_group > UINT16_MAX ||
                        base->inodes_per_group > UINT16_MAX))) {
        kprintf("%s", ("[EXT4] Invalid group geometry for descriptor format.\n"));
        kfree(mnt);
        return NULL;
    }
    uint64_t data_blocks =
        base->blocks_count - base->sb.s_first_data_block;
    uint64_t groups_count = 1 +
        (data_blocks - 1) / base->sb.s_blocks_per_group;
    if (!groups_count || groups_count > UINT32_MAX) {
        kfree(mnt);
        return NULL;
    }
    base->groups_count = (uint32_t)groups_count;

    kprintf("%s", ("[EXT4] Mounting... INCOMPAT: "));
    if (base->sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_EXTENTS) kprintf("%s", ("extents "));
    kprintf("%s", ("\n"));
    ext4_log_flags(mnt);

    kprintf("%s", ("[EXT4] Superblock validated:\n"));
    kprintf("%s", ("       Block size:   ")); kprintf("%llu", (unsigned long long)(base->block_size));  kprintf("%s", (" bytes\n"));
    kprintf("%s", ("       Total blocks: ")); kprintf("%llu", (unsigned long long)(base->blocks_count)); kprintf("%s", ("\n"));
    kprintf("%s", ("       Total inodes: ")); kprintf("%llu", (unsigned long long)(base->sb.s_inodes_count)); kprintf("%s", ("\n"));
    kprintf("%s", ("       Block groups: ")); kprintf("%llu", (unsigned long long)(base->groups_count)); kprintf("%s", ("\n"));
    kprintf("%s", ("       Inode size:   ")); kprintf("%llu", (unsigned long long)(base->inode_size));  kprintf("%s", (" bytes\n"));

    if (ext2_load_bgdt(base) != 0) {
        kprintf("%s", ("[EXT4] Failed to read BGDT.\n"));
        kfree(mnt);
        return NULL;
    }

    if (ext3_init_journal(base) != 0) {
        kprintf("%s", ("[EXT4] Journal setup/recovery failed; refusing mount.\n"));
        ext2_free_bgdt(base);
        kfree(mnt);
        return NULL;
    }
    kprintf("%s", ("[EXT4] Block Group Descriptor Table loaded.\n"));
    return mnt;
}

int ext4_mount(struct block_device *dev, vfs_node_t *mountpoint, bool read_only) {
    if (!dev || !mountpoint)
        return -1;

    kprintf("%s", ("[EXT4] Probing block device '"));
    kprintf("%s", (dev->name));
    kprintf("%s", ("' for ext4 filesystem...\n"));

    ext4_mount_t *mnt = ext4_init_mount(dev, read_only);
    if (!mnt)
        return -1;

    ext2_mount_t *base = &mnt->base;

    ext2_inode_t root_inode;
    if (ext2_read_inode(base, EXT2_ROOT_INODE, &root_inode)) {
        kprintf("%s", ("[EXT4] Failed to read root inode.\n"));
        ext2_free_bgdt(base);
        kfree(mnt);
        return -1;
    }

    if ((root_inode.i_mode & 0xF000) != EXT2_S_IFDIR) {
        kprintf("%s", ("[EXT4] Root inode is not a directory!\n"));
        ext2_free_bgdt(base);
        kfree(mnt);
        return -1;
    }

    vfs_node_t *root_vfs = ext2_make_vfs_node(base, EXT2_ROOT_INODE, &root_inode);
    if (!root_vfs) {
        ext2_free_bgdt(base);
        kfree(mnt);
        return -1;
    }

    strcpy(root_vfs->name, "mnt");
    base->root_node = root_vfs;

    mountpoint->flags   = FS_DIRECTORY |
                          (base->read_only ? FS_READONLY : 0);
    mountpoint->inode   = EXT2_ROOT_INODE;
    mountpoint->length  = root_inode.i_size;
    mountpoint->device  = base;
    mountpoint->read    = ext4_read_impl;
    mountpoint->write   = ext4_write_impl;
    mountpoint->readdir = ext2_readdir_impl;
    mountpoint->readdir_batch = ext2_readdir_batch_impl;
    mountpoint->finddir = ext2_finddir_vfs;
    mountpoint->fresh_lookups = true;
    static const struct vfs_node_ops ext4_mount_dir_ops = {
        .create = ext4_create_impl,
        .mkdir = ext4_mkdir_impl,
        .unlink = ext2_unlink_impl,
        .rmdir = ext2_rmdir_impl,
        .symlink = ext2_symlink_impl,
        .link = ext2_link_impl,
        .rename = ext2_rename_impl,
        .chmod = ext2_chmod_impl,
        .chown = ext2_chown_impl,
        .statfs = ext4_statfs_impl,
    };
    mountpoint->ops = &ext4_mount_dir_ops;

    ext2_register_mount(base);
    return 0;
}

int ext4_mount_root(struct block_device *dev) {
    if (!dev)
        return -1;

    kprintf("%s", ("[EXT4] Probing block device '"));
    kprintf("%s", (dev->name));
    kprintf("%s", ("' for ext4 filesystem (as root)...\n"));

    ext4_mount_t *mnt = ext4_init_mount(dev, false);
    if (!mnt)
        return -1;

    ext2_mount_t *base = &mnt->base;

    ext2_inode_t root_inode;
    if (ext2_read_inode(base, EXT2_ROOT_INODE, &root_inode)) {
        kprintf("%s", ("[EXT4] Failed to read root inode.\n"));
        ext2_free_bgdt(base);
        kfree(mnt);
        return -1;
    }

    if ((root_inode.i_mode & 0xF000) != EXT2_S_IFDIR) {
        kprintf("%s", ("[EXT4] Root inode is not a directory!\n"));
        ext2_free_bgdt(base);
        kfree(mnt);
        return -1;
    }

    vfs_node_t *root_vfs = ext2_make_vfs_node(base, EXT2_ROOT_INODE, &root_inode);
    if (!root_vfs) {
        ext2_free_bgdt(base);
        kfree(mnt);
        return -1;
    }

    strcpy(root_vfs->name, "/");
    base->root_node = root_vfs;
    /* root_vfs already has ext4_dir_ops with ext4_statfs_impl */

    fs_root = root_vfs;

    if (vfs_mount_ex(NULL, root_vfs, dev->name, "ext4", "/") != 0)
        kprintf("%s", ("[WARN] Failed to register ext4 root mount metadata.\n"));

    ext2_register_mount(base);

    kprintf("%s", ("[OK] Ext4 filesystem mounted as root (/)\n"));
    return 0;
}
int ext4_mkdir_impl(vfs_node_t *node, char *name, uint16_t permission) {
    ext2_mount_t *mnt = (ext2_mount_t *)node->device;
    if (!mnt)
        return -1;
    if (mnt->read_only)
        return -30;
    if (ext3_journal_start(mnt) != 0)
        return -1;
    int result = ext2_mkdir_impl(node, name, permission);
    ext3_journal_stop(mnt);
    return result;
}

int ext4_truncate_impl(vfs_node_t *node, uint32_t new_len) {
    if (!node || (node->flags & FS_TYPE_MASK) != FS_FILE || !node->device)
        return -1;

    ext2_mount_t *mnt = (ext2_mount_t *)node->device;
    if (mnt->read_only)
        return -30;
    /* Read the inode only as journal owner. An older copy let two truncates
     * free the same blocks, which two files then shared, and undid an unlink
     * that ran in between by writing the old link count back. */
    if (ext3_journal_start(mnt) != 0)
        return -1;
    ext2_inode_t inode;
    if (ext2_read_inode(mnt, node->inode, &inode) != 0) {
        ext3_journal_stop(mnt);
        return -1;
    }
    if (!ext4_inode_has_extents(&inode)) {
        int mapped = ext2_truncate_impl(node, new_len);
        return ext3_journal_stop(mnt) != 0 ? -1 : mapped;
    }

    int result = ext4_extent_truncate(mnt, &inode, new_len);
    if (result == 0) {
        uint32_t now = ext2_current_time();
        inode.i_mtime = now;
        inode.i_ctime = now;
        result = ext2_write_inode(mnt, node->inode, &inode);
    }
    if (ext3_journal_stop(mnt) != 0)
        result = -1;
    if (result == 0)
        node->length = new_len;
    return result;
}

int ext4_statfs_impl(vfs_node_t *node, struct statfs_buf *buf) {
    if (!node || !node->device || !buf)
        return -1;

    ext2_mount_t *mnt = (ext2_mount_t *)node->device;
    /* Free counts are maintained in memory between flushes; re-reading the
     * on-disk superblock here would resurrect stale values. */
    uint64_t block_size = 1024ULL << mnt->sb.s_log_block_size;
    buf->f_type = 0xEF53;
    buf->f_bsize = block_size;
    buf->f_blocks = mnt->blocks_count;
    buf->f_bfree = mnt->free_blocks_count;
    buf->f_bavail =
        mnt->free_blocks_count > mnt->reserved_blocks_count
            ? mnt->free_blocks_count - mnt->reserved_blocks_count
            : 0;
    buf->f_files = mnt->sb.s_inodes_count;
    buf->f_ffree = mnt->sb.s_free_inodes_count;
    buf->f_fsid[0] = 0;
    buf->f_fsid[1] = 0;
    buf->f_namelen = 255;
    buf->f_frsize = block_size;
    buf->f_flags = mnt->read_only ? 1 : 0; /* ST_RDONLY */
    return 0;
}

int ext4_unmount(vfs_node_t *root) {
  ext2_mount_t *base = root ? (ext2_mount_t *)root->device : NULL;
  return base ? ext3_commit_mount(base) : 0;
}
