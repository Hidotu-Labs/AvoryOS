#include <ascension/fs/ext4/ext4.h>
#include <ascension/fs/ext4/ext4_extent.h>
#include "fs/ext2/ext2_internal.h"
#include "console/klog.h"
#include <ascension/mm/heap.h>
#include "lib/string.h"
#include "arch/uaccess.h"

#ifdef USE_RUST_EXT4
extern int rust_ext4_check_feature_flags(uint32_t log_block_size,
                                         uint16_t desc_size, uint32_t compat,
                                         uint32_t incompat, uint32_t ro_compat,
                                         bool require_extents,
                                         bool *out_read_only);
#endif

int ext4_check_feature_flags(const ext2_superblock_t *sb,
                             bool require_extents, bool *read_only) {
    if (!sb || !read_only)
        return -1;
#ifdef USE_RUST_EXT4
    if (rust_ext4_check_feature_flags(sb->s_log_block_size, sb->s_desc_size,
                                      sb->s_feature_compat,
                                      sb->s_feature_incompat,
                                      sb->s_feature_ro_compat,
                                      require_extents, read_only) != 0) {
        kprintf("%s", ("[EXT4] Superblock feature/geometry check failed.\n"));
        return -1;
    }
    if (*read_only) {
        kprintf("[EXT4] Mounting read-only for unsupported ro-compat features: "
              "0x%x\n", sb->s_feature_ro_compat);
    }
    return 0;
#else
    if (sb->s_log_block_size > 6) {
        kprintf("%s", ("[EXT4] Unsupported block size in superblock.\n"));
        return -1;
    }

    const uint32_t supported_incompat =
        EXT4_FEATURE_INCOMPAT_FILETYPE | EXT4_FEATURE_INCOMPAT_RECOVER |
        EXT4_FEATURE_INCOMPAT_EXTENTS | EXT4_FEATURE_INCOMPAT_64BIT |
        EXT4_FEATURE_INCOMPAT_FLEX_BG | EXT4_FEATURE_INCOMPAT_CSUM_SEED;
    uint32_t unknown_incompat =
        sb->s_feature_incompat & ~supported_incompat;
    if (unknown_incompat) {
        kprintf("[EXT4] Refusing unsupported incompat features: 0x%x\n",
              unknown_incompat);
        return -1;
    }
    if (require_extents &&
        !(sb->s_feature_incompat & EXT4_FEATURE_INCOMPAT_EXTENTS)) {
        kprintf("%s", ("[EXT4] Refusing filesystem without extents support.\n"));
        return -1;
    }
    if (sb->s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
        uint32_t block_size = 1024u << sb->s_log_block_size;
        if (sb->s_desc_size < 64 || sb->s_desc_size > block_size ||
            (sb->s_desc_size & 7u)) {
            kprintf("%s", ("[EXT4] Invalid 64-bit group descriptor size.\n"));
            return -1;
        }
    }
    if ((sb->s_feature_incompat & EXT4_FEATURE_INCOMPAT_RECOVER) &&
        !(sb->s_feature_compat & EXT4_FEATURE_COMPAT_HAS_JOURNAL)) {
        kprintf("%s", ("[EXT4] RECOVER is set but the journal feature is absent.\n"));
        return -1;
    }

    /* Sparse superblocks are understood: primary metadata locations come
     * from the primary superblock and group descriptors, and this driver does
     * not update backup superblocks. The legacy BTREE_DIR ro-compat flag uses
     * the HTree directory format handled by ext4_htree_*. */
    const uint32_t supported_ro_compat =
        EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER |
        EXT4_FEATURE_RO_COMPAT_LARGE_FILE |
        EXT4_FEATURE_RO_COMPAT_BTREE_DIR;
    uint32_t unknown_ro_compat =
        sb->s_feature_ro_compat & ~supported_ro_compat;
    bool force_ro =
        (sb->s_feature_incompat &
         (EXT4_FEATURE_INCOMPAT_FLEX_BG | EXT4_FEATURE_INCOMPAT_CSUM_SEED)) != 0;
    *read_only = force_ro || (unknown_ro_compat != 0);
    if (*read_only) {
        kprintf("[EXT4] Mounting read-only for unsupported ro-compat features: "
              "0x%x\n", unknown_ro_compat);
    }
    return 0;
#endif
}

/* Largest read whose partial last block is folded into the run transfer
 * through a bounce buffer. */
#define EXT4_TAIL_FOLD_MAX (512u * 1024u)

uint32_t ext4_read_impl(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer) {
    ext2_mount_t *mnt = (ext2_mount_t *)node->device;
    if (!mnt) return (uint32_t)-5;

    ext2_inode_t inode;
    if (ext2_read_inode(mnt, node->inode, &inode)) {
        static uint32_t inode_errs;
        if (__atomic_add_fetch(&inode_errs, 1, __ATOMIC_RELAXED) <= 8)
            kprintf("[EXT4] inode %u read failed\n", node->inode);
        return (uint32_t)-5;
    }

    if (!ext4_inode_has_extents(&inode))
        return ext2_read_impl(node, offset, size, buffer);

    /* The VFS node size is normally the size visible to concurrent readers.
     * An extent-backed file can be extended while a page fault or readahead is
     * loading it, so never shrink the visible size from a separately-read
     * inode snapshot.  But dentry aliases can leave a VFS node behind after a
     * committed extension; in that case the on-disk inode is newer and must
     * repair the stale zero/small node length or mmap page fills fail at EOF. */
    uint32_t vnode_size = node->length;
    uint32_t file_size = vnode_size;
    if (inode.i_size > file_size) {
        file_size = inode.i_size;
        node->length = file_size;
        static uint32_t size_repairs;
        if (__atomic_add_fetch(&size_repairs, 1, __ATOMIC_RELAXED) <= 8)
            kprintf("[EXT4] repaired stale node size: inode=%u name='%s' "
                  "vnode_size=%u inode_size=%u blocks=%u block_size=%u\n",
                  node->inode, node->name[0] ? node->name : "?", vnode_size,
                  inode.i_size, inode.i_blocks, mnt->block_size);
    }
    if (offset >= file_size) {
        static uint32_t eof_errs;
        if (__atomic_add_fetch(&eof_errs, 1, __ATOMIC_RELAXED) <= 8)
            kprintf("[EXT4] read past EOF: inode=%u name='%s' "
                  "range=[%u,%llu) vnode_size=%u inode_size=%u "
                  "blocks=%u block_size=%u flags=0x%x\n",
                  node->inode, node->name[0] ? node->name : "?", offset,
                  (unsigned long long)offset + size, vnode_size, inode.i_size,
                  inode.i_blocks, mnt->block_size, inode.i_flags);
        return 0;
    }
    if (size > file_size - offset) size = file_size - offset;

    uint32_t bytes_read = 0;
    uint8_t stack_buf[4096];
    bool heap_used = (mnt->block_size > sizeof(stack_buf));
    uint8_t *block_buf = heap_used ? kmalloc(mnt->block_size) : stack_buf;
    if (!block_buf) {
        static uint32_t alloc_errs;
        if (__atomic_add_fetch(&alloc_errs, 1, __ATOMIC_RELAXED) <= 8)
            kprintf("[EXT4] block buffer allocation failed\n");
        return (uint32_t)-12;
    }

    bool is_user = is_user_ptr((uint64_t)buffer);

    int error = 0;
    while (bytes_read < size) {
        uint32_t cur = offset + bytes_read;
        uint32_t lblock = cur / mnt->block_size;
        uint32_t off_in = cur % mnt->block_size;
        uint32_t run_blocks = 1;
        uint64_t disk_block = ext4_get_extent_run_cached(mnt, &inode, node->inode, lblock, &run_blocks);

        if (disk_block == 0) {
            uint32_t hole_bytes = (run_blocks * mnt->block_size) - off_in;
            if (hole_bytes > size - bytes_read)
                hole_bytes = size - bytes_read;
            unsigned long uncopied = 0;
            if (is_user)
                uncopied = clear_user(buffer + bytes_read, hole_bytes);
            else
                memset(buffer + bytes_read, 0, hole_bytes);
            bytes_read += hole_bytes - (uint32_t)uncopied;
            if (uncopied) {
                error = 14;
                break;
            }
            continue;
        }

        if (off_in != 0 || (size - bytes_read) < mnt->block_size) {
            uint32_t to_copy = mnt->block_size - off_in;
            if (to_copy > size - bytes_read) to_copy = size - bytes_read;

            /* Long symlink targets are filesystem metadata. Keep them in
             * the coherent block cache across repeated path walks. */
            int rc = (inode.i_mode & 0xF000) == EXT2_S_IFLNK
                         ? ext2_read_block(mnt, disk_block, block_buf)
                         : ext2_read_block_data(mnt, disk_block, block_buf);
            if (rc) {
                error = 5;
                break;
            }
            if (is_user) {
                unsigned long uncopied = copy_to_user(buffer + bytes_read, block_buf + off_in, to_copy);
                if (uncopied > 0) {
                    error = 14;
                    bytes_read += (to_copy - (uint32_t)uncopied);
                    break;
                }
            } else {
                memcpy(buffer + bytes_read, block_buf + off_in, to_copy);
            }
            bytes_read += to_copy;
            continue;
        }

        /* A short file on a sub-page filesystem often spans several
         * blocks. Use the existing scratch space for one transfer without
         * copying padding past EOF or crossing an extent boundary. */
        uint32_t left = size - bytes_read;
        if (!is_user && left <= sizeof(stack_buf) &&
            left % mnt->block_size && (inode.i_mode & 0xF000) == EXT2_S_IFREG) {
            uint32_t blocks = left / mnt->block_size + 1;
            if (blocks <= run_blocks && blocks * mnt->block_size <= sizeof(stack_buf) &&
                ext2_try_read_tail(mnt, disk_block, blocks, stack_buf)) {
                memcpy(buffer + bytes_read, stack_buf, left);
                bytes_read += left;
                break;
            }
        }

        uint32_t blocks_wanted = (size - bytes_read) / mnt->block_size;
        uint32_t to_read_blocks = (run_blocks < blocks_wanted) ? run_blocks : blocks_wanted;
        if (to_read_blocks == 0) to_read_blocks = 1;

        /* Sparse binaries on small-block filesystems leave short holes
         * between extents that are physically adjacent on disk, and most
         * files end in a partial block. Reading each extent and the final
         * partial block separately turned one page-cache window into several
         * device round trips (Linux merges these adjacent bios when
         * plugging). Read the whole physical run once, then spread the data
         * to its logical positions and zero the holes. Full blocks land in
         * the kernel destination directly (the packed physical image is never
         * larger than the logical range); a run that ends in the file's
         * partial last block goes through a bounce buffer with the same
         * staged/cached/in-flight checks as ext2_try_read_tail(). */
        uint32_t bs = mnt->block_size;
        uint32_t left_bytes = size - bytes_read;
        uint32_t tail_bytes = left_bytes % bs;
        bool fold_tail = tail_bytes && left_bytes <= EXT4_TAIL_FOLD_MAX &&
                         (inode.i_mode & 0xF000) == EXT2_S_IFREG;
        uint32_t limit = blocks_wanted + (fold_tail ? 1 : 0);
        if (!is_user && to_read_blocks < limit) {
            enum { EXT4_COALESCE_SEGS = 32 };
            struct { uint32_t lpos, n; bool hole; } seg[EXT4_COALESCE_SEGS];
            uint32_t nseg = 1, lpos = to_read_blocks, packed = to_read_blocks;
            uint64_t next_phys = disk_block + to_read_blocks;
            seg[0].lpos = 0; seg[0].n = to_read_blocks; seg[0].hole = false;
            while (lpos < limit && nseg < EXT4_COALESCE_SEGS) {
                uint32_t rb = 1;
                uint64_t db = ext4_get_extent_run_cached(mnt, &inode, node->inode,
                                                         lblock + lpos, &rb);
                if (rb == 0)
                    break;
                uint32_t n = rb < limit - lpos ? rb : limit - lpos;
                if (db != 0 && db != next_phys)
                    break;
                seg[nseg].lpos = lpos; seg[nseg].n = n; seg[nseg].hole = (db == 0);
                nseg++;
                lpos += n;
                if (db) {
                    packed += n;
                    next_phys += n;
                }
            }
            while (nseg > 1 && seg[nseg - 1].hole) {
                nseg--;
                lpos = seg[nseg].lpos;
            }
            bool with_tail = fold_tail && lpos == limit;
            if (nseg > 1 && disk_block + packed <= mnt->blocks_count) {
                uint8_t *dst = buffer + bytes_read;
                uint8_t *img = with_tail ? kmalloc((size_t)lpos * bs) : dst;
                bool ok = false;
                if (img && with_tail)
                    ok = ext2_try_read_tail(mnt, disk_block, packed, img);
                else if (img)
                    ok = mnt->dev->read_sectors(mnt->dev,
                                                (uint64_t)disk_block * (bs / 512),
                                                packed * (bs / 512), img) == 0;
                if (ok) {
                    uint32_t p = packed;
                    for (uint32_t i = nseg; i-- > 0;) {
                        if (seg[i].hole) {
                            memset(img + (size_t)seg[i].lpos * bs, 0, (size_t)seg[i].n * bs);
                            continue;
                        }
                        p -= seg[i].n;
                        if (p != seg[i].lpos)
                            memmove(img + (size_t)seg[i].lpos * bs, img + (size_t)p * bs,
                                    (size_t)seg[i].n * bs);
                    }
                    if (with_tail) {
                        memcpy(dst, img, left_bytes);
                        kfree(img);
                        bytes_read += left_bytes;
                        break;
                    }
                    bytes_read += lpos * bs;
                    continue;
                }
                if (with_tail)
                    kfree(img);
                /* Fall through to the per-extent path, which reports errors. */
            }
        }

        if (!is_user) {
            uint64_t lba = (uint64_t)disk_block * (mnt->block_size / 512);
            uint32_t sectors = to_read_blocks * (mnt->block_size / 512);
            int err = mnt->dev->read_sectors(mnt->dev, lba, sectors, buffer + bytes_read);
            if (err != 0) {
                static uint32_t data_errs;
                if (__atomic_add_fetch(&data_errs, 1, __ATOMIC_RELAXED) <= 8)
                    kprintf("[EXT4] data read failed: off=%u lba=%llu sectors=%u err=%d\n",
                          offset + bytes_read, (unsigned long long)lba,
                          sectors, err);
                error = 5;
                break;
            }
            bytes_read += to_read_blocks * mnt->block_size;
        } else {
            uint32_t done_in_run = 0;
            while (done_in_run < to_read_blocks) {
                if (ext2_read_block_data(mnt, disk_block + done_in_run, block_buf)) {
                    error = 5;
                    break;
                }
                unsigned long uncopied = copy_to_user(buffer + bytes_read, block_buf, mnt->block_size);
                if (uncopied > 0) {
                    error = 14;
                    bytes_read += (mnt->block_size - (uint32_t)uncopied);
                    break;
                }
                bytes_read += mnt->block_size;
                done_in_run++;
            }
            if (done_in_run < to_read_blocks)
                break;
        }
    }

    if (heap_used)
        kfree(block_buf);
    return bytes_read ? bytes_read : (error ? (uint32_t)-error : 0);
}

/* Read-modify-write source for a partial head or tail block, read before the
 * journal is taken. The journal is a single owner: a disk read inside it made
 * every other writer (and the commit) wait out the seek, which on a hard disk
 * under boot-time readahead reached seconds ("JBD2 wait >5s" in phase
 * write-data-read). The image is used only if, under the journal, the block
 * maps to the same disk block and its write sequence has not moved. */
struct ext4_rmw_prefetch {
    uint32_t logical;
    uint64_t disk_block;
    uint64_t seq;
    uint8_t *data;
};

static void ext4_prefetch_one(ext2_mount_t *mnt, ext2_inode_t *inode,
                              uint32_t logical, struct ext4_rmw_prefetch *p) {
    uint64_t disk_block = ext4_get_block_num(mnt, inode, logical);
    if (!disk_block)
        return; /* hole: the write allocates and zero-fills it */
    uint8_t *data = kmalloc(mnt->block_size);
    if (!data)
        return;
    uint64_t seq = EXT2_NO_SEQ;
    if (ext2_read_block_data_seq(mnt, disk_block, data, &seq) != 0 ||
        seq == EXT2_NO_SEQ) {
        kfree(data);
        return;
    }
    p->logical = logical;
    p->disk_block = disk_block;
    p->seq = seq;
    p->data = data;
}

static void ext4_prefetch_partial(ext2_mount_t *mnt, uint32_t ino,
                                  uint32_t offset, uint32_t size,
                                  struct ext4_rmw_prefetch pre[2]) {
    uint32_t bs = mnt->block_size;
    uint32_t end = offset + size;
    bool head = (offset % bs) != 0 || size < bs;
    bool tail = (end % bs) != 0 && (end / bs) != (offset / bs);
    if (!head && !tail)
        return;
    /* Lookup only: a stale snapshot just fails the match below. */
    ext2_inode_t inode;
    if (ext2_read_inode(mnt, ino, &inode) ||
        (inode.i_mode & 0xF000) != EXT2_S_IFREG ||
        !ext4_inode_has_extents(&inode))
        return;
    if (head && offset / bs < (inode.i_size + bs - 1) / bs)
        ext4_prefetch_one(mnt, &inode, offset / bs, &pre[0]);
    if (tail && end / bs < (inode.i_size + bs - 1) / bs)
        ext4_prefetch_one(mnt, &inode, end / bs, &pre[1]);
}

/* Fill `out` from a prefetched image if it is still current. Caller holds the
 * journal. A journal-staged image takes precedence, exactly as in
 * ext2_read_block_data(). */
static bool ext4_use_prefetch(ext2_mount_t *mnt, struct ext4_rmw_prefetch pre[2],
                              uint32_t logical, uint64_t disk_block,
                              uint8_t *out) {
    for (int i = 0; i < 2; i++) {
        struct ext4_rmw_prefetch *p = &pre[i];
        if (!p->data || p->logical != logical || p->disk_block != disk_block)
            continue;
        if (ext3_journal_read_staged(mnt, disk_block, out))
            return true;
        if (!ext2_block_seq_unchanged(mnt, disk_block, p->seq))
            return false;
        memcpy(out, p->data, mnt->block_size);
        return true;
    }
    return false;
}

static uint32_t ext4_write_kernel_locked(vfs_node_t *node, uint32_t offset,
                                         uint32_t size, uint8_t *buffer,
                                         uint8_t *block_buf,
                                         struct ext4_rmw_prefetch pre[2]);

/* Owns block_buf from here: the locked half frees it on every path. */
static uint32_t ext4_write_kernel(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer) {
    ext2_mount_t *mnt = (ext2_mount_t *)node->device;
    if (!mnt || !buffer)
        return (uint32_t)-14;
    if (mnt->read_only)
        return (uint32_t)-30;
    if (size == 0)
        return 0;
    if (size > UINT32_MAX - offset)
        return (uint32_t)-27;

    uint8_t *block_buf = kmalloc(mnt->block_size);
    if (!block_buf) return (uint32_t)-12;
    struct ext4_rmw_prefetch pre[2] = {{0}};
    ext4_prefetch_partial(mnt, node->inode, offset, size, pre);
    uint32_t result = ext4_write_kernel_locked(node, offset, size, buffer,
                                               block_buf, pre);
    kfree(pre[0].data);
    kfree(pre[1].data);
    return result;
}

static uint32_t ext4_write_kernel_locked(vfs_node_t *node, uint32_t offset,
                                         uint32_t size, uint8_t *buffer,
                                         uint8_t *block_buf,
                                         struct ext4_rmw_prefetch pre[2]) {
    ext2_mount_t *mnt = (ext2_mount_t *)node->device;
    ext2_inode_t inode;
    if (ext3_journal_start(mnt) != 0) {
        kfree(block_buf);
        return (uint32_t)-5;
    }
    /* Every inode snapshot belongs to the transaction that will publish it.
     * Taking it before journal ownership loses another writer's mappings. */
    mnt->journal.phase = "write-inode-read";
    if (ext2_read_inode(mnt, node->inode, &inode)) {
        ext3_journal_stop(mnt);
        kfree(block_buf);
        return (uint32_t)-5;
    }
    if ((inode.i_mode & 0xF000) != EXT2_S_IFREG) {
        /* File data only: never append data blocks to a symlink, directory
         * or socket inode reached through a stale or mistyped node. */
        kprintf("[EXT4] refused data write to non-regular inode %u mode=%o\n",
              node->inode, inode.i_mode);
        ext3_journal_stop(mnt);
        kfree(block_buf);
        return (uint32_t)-22;
    }
    if (!ext4_inode_has_extents(&inode)) {
        ext3_journal_stop(mnt);
        kfree(block_buf);
        return ext2_write_impl(node, offset, size, buffer);
    }

    uint32_t bytes_written = 0;
    uint32_t blocks_in_batch = 0;
    int error = 0;
    bool transaction_active = true;
    bool inode_valid = true;
    /* Logical blocks this call allocated. Their disk contents are whatever a
     * previous owner left there, so a partial write into one starts from
     * zeros instead of reading that stale block back. */
    uint32_t fresh_first = 0, fresh_end = 0;
    while (bytes_written < size) {
        if (blocks_in_batch >= 32) {
            if (offset + bytes_written > inode.i_size)
                inode.i_size = offset + bytes_written;
            uint32_t now = ext2_current_time();
            inode.i_mtime = now;
            inode.i_ctime = now;
            mnt->journal.phase = "write-inode-update";
            if (ext2_write_inode(mnt, node->inode, &inode)) {
                error = 5;
                break;
            }
            node->length = inode.i_size;
            transaction_active = false;
            if (ext3_journal_stop(mnt) || ext3_journal_start(mnt)) {
                error = 5;
                break;
            }
            transaction_active = true;
            inode_valid = false;
            mnt->journal.phase = "write-inode-read";
            if (ext2_read_inode(mnt, node->inode, &inode)) {
                error = 5;
                break;
            }
            inode_valid = true;
            blocks_in_batch = 0;
        }

        uint32_t current = offset + bytes_written;
        uint32_t logical = current / mnt->block_size;
        uint32_t in_block = current % mnt->block_size;
        uint32_t count = mnt->block_size - in_block;
        if (count > size - bytes_written) count = size - bytes_written;

        mnt->journal.phase = "write-mapping";
        uint64_t disk_block = ext4_get_block_num(mnt, &inode, logical);
        bool read_existing = false;
        if (!disk_block) {
            uint64_t allocated = 0;
            uint32_t remaining = size - bytes_written;
            uint32_t blocks_needed = (remaining + in_block + mnt->block_size - 1) / mnt->block_size;
            if (blocks_needed > 32) blocks_needed = 32;
            if (blocks_needed < 1) blocks_needed = 1;

            int allocation_error = ext4_alloc_extent(mnt, &inode, node->inode,
                                                      logical, blocks_needed,
                                                      &allocated);
            if (allocation_error) {
                error = allocation_error == -28 ? 28 : 5;
                kprintf("%s", ("[EXT4] extent allocation failed inode="));
                kprintf("%llu", (unsigned long long)(node->inode));
                kprintf("%s", (" logical="));
                kprintf("%llu", (unsigned long long)(logical));
                kprintf("%s", (" size="));
                kprintf("%llu", (unsigned long long)(inode.i_size));
                kprintf("%s", ("\n"));
                break;
            }
            disk_block = allocated;
            /* The extent covers this block and possibly the following ones. */
            uint32_t run = 0;
            if (ext4_get_extent_run(mnt, &inode, logical, &run) == allocated &&
                run) {
                fresh_first = logical;
                fresh_end = logical + (run < blocks_needed ? run : blocks_needed);
            } else {
                fresh_first = logical;
                fresh_end = logical + 1;
            }
            memset(block_buf, 0, mnt->block_size);
        } else if ((in_block || count < mnt->block_size) &&
                   logical >= fresh_first && logical < fresh_end) {
            memset(block_buf, 0, mnt->block_size);
        } else if ((in_block || count < mnt->block_size) &&
                   ext4_use_prefetch(mnt, pre, logical, disk_block, block_buf)) {
            read_existing = true;
        } else if (in_block || count < mnt->block_size) {
            mnt->journal.phase = "write-data-read";
            if (ext2_read_block_data(mnt, disk_block, block_buf) != 0) {
                error = 5;
                break;
            }
            read_existing = true;
        }

        /* The staged source is kernel memory. Batch only complete blocks
         * within one verified extent and the current transaction budget. */
        if (!in_block && count == mnt->block_size) {
            uint32_t run = 0;
            uint64_t mapped = ext4_get_extent_run(mnt, &inode, logical, &run);
            uint32_t wanted = (size - bytes_written) / mnt->block_size;
            uint32_t budget = 32 - blocks_in_batch;
            if (run > wanted) run = wanted;
            if (run > budget) run = budget;
            if (mapped != disk_block || !run) {
                error = 5;
                break;
            }
            mnt->journal.phase = "write-data-run";
            if (ext2_write_blocks(mnt, disk_block, run,
                                   buffer + bytes_written) != 0) {
                error = 5;
                break;
            }
            bytes_written += run * mnt->block_size;
            blocks_in_batch += run;
            continue;
        }

        /* The journal serializes writers and the partial-block image was
         * revalidated above. An identical overwrite still updates inode
         * times and the VFS cache. Never elide initialization of new blocks
         * or writes extending the file. */
        if (read_existing && current < inode.i_size &&
            count <= inode.i_size - current &&
            !memcmp(block_buf + in_block, buffer + bytes_written, count)) {
            bytes_written += count;
            blocks_in_batch++;
            continue;
        }
        memcpy(block_buf + in_block, buffer + bytes_written, count);
        mnt->journal.phase = "write-data";
        if (ext2_write_block_nocache(mnt, disk_block, block_buf, NULL, NULL) != 0) {
            error = 5;
            kprintf("%s", ("[EXT4] data write failed inode="));
            kprintf("%llu", (unsigned long long)(node->inode));
            kprintf("%s", (" logical="));
            kprintf("%llu", (unsigned long long)(logical));
            kprintf("%s", (" physical="));
            kprintf("%llu", (unsigned long long)(disk_block));
            kprintf("%s", ("\n"));
            break;
        }
        bytes_written += count;
        blocks_in_batch++;
    }

    if (bytes_written && offset + bytes_written > inode.i_size)
        inode.i_size = offset + bytes_written;
    uint32_t now = ext2_current_time();
    inode.i_mtime = now;
    inode.i_ctime = now;
    if (transaction_active) {
        mnt->journal.phase = "write-inode-update";
        if (inode_valid && ext2_write_inode(mnt, node->inode, &inode)) error = 5;
        if (ext3_journal_stop(mnt)) error = 5;
        if (error != 5) node->length = inode.i_size;
    }
    kfree(block_buf);
    if (error == 5 || !bytes_written)
        return (uint32_t)-(error ? error : 5);
    return bytes_written;
}

uint32_t ext4_write_impl(vfs_node_t *node, uint32_t offset, uint32_t size,
                         uint8_t *buffer) {
    return ext2_write_staged(node, offset, size, buffer, ext4_write_kernel);
}

int ext4_create_impl(vfs_node_t *node, char *name, uint16_t permission) {
    ext2_mount_t *mnt = (ext2_mount_t *)node->device;
    if (!mnt)
        return -1;
    if (mnt->read_only)
        return -30;
    if (ext3_journal_start(mnt) != 0)
        return -1;
    int result = ext2_create_impl(node, name, permission);
    ext3_journal_stop(mnt);
    return result;
}

void ext4_log_flags(ext4_mount_t *mnt) {
    kprintf("%s", ("[EXT4] compat=0x"));
    kprintf("%llu", (unsigned long long)(mnt->base.sb.s_feature_compat));
    kprintf("%s", (" incompat=0x"));
    kprintf("%llu", (unsigned long long)(mnt->base.sb.s_feature_incompat));
    kprintf("%s", (" ro_compat=0x"));
    kprintf("%llu", (unsigned long long)(mnt->base.sb.s_feature_ro_compat));
    kprintf("%s", (mnt->base.read_only ? " (read-only)\n" : "\n"));
}

static ext4_mount_t *ext4_init_mount(struct block_device *dev) {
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

    bool read_only = false;
    if (ext4_check_feature_flags(sb, true, &read_only) != 0) {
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
    base->read_only = read_only;
    base->block_size      = 1024 << base->sb.s_log_block_size;
    base->inodes_per_group = base->sb.s_inodes_per_group;
    base->inode_size      = (base->sb.s_rev_level >= 1)
                                ? base->sb.s_inode_size
                                : EXT2_GOOD_OLD_INODE_SIZE;
    base->blocks_count = ext2_sb_blocks_count(&base->sb);
    base->free_blocks_count = ext2_sb_free_blocks_count(&base->sb);
    base->reserved_blocks_count = ext2_sb_reserved_blocks_count(&base->sb);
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

int ext4_mount(struct block_device *dev, vfs_node_t *mountpoint) {
    if (!dev || !mountpoint)
        return -1;

    kprintf("%s", ("[EXT4] Probing block device '"));
    kprintf("%s", (dev->name));
    kprintf("%s", ("' for ext4 filesystem...\n"));

    ext4_mount_t *mnt = ext4_init_mount(dev);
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
    mountpoint->create  = ext4_create_impl;
    mountpoint->mkdir   = ext4_mkdir_impl;
    mountpoint->unlink  = ext2_unlink_impl;
    mountpoint->rmdir   = ext2_rmdir_impl;
    mountpoint->symlink = ext2_symlink_impl;
    mountpoint->link    = ext2_link_impl;
    mountpoint->rename  = ext2_rename_impl;
    mountpoint->chmod   = ext2_chmod_impl;
    mountpoint->chown   = ext2_chown_impl;
    mountpoint->statfs  = ext4_statfs_impl;

    ext2_register_mount(base);
    return 0;
}

int ext4_mount_root(struct block_device *dev) {
    if (!dev)
        return -1;

    kprintf("%s", ("[EXT4] Probing block device '"));
    kprintf("%s", (dev->name));
    kprintf("%s", ("' for ext4 filesystem (as root)...\n"));

    ext4_mount_t *mnt = ext4_init_mount(dev);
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
    root_vfs->statfs = ext4_statfs_impl;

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
    ext2_inode_t inode;
    if (ext2_read_inode(mnt, node->inode, &inode) != 0)
        return -1;
    if (!ext4_inode_has_extents(&inode))
        return ext2_truncate_impl(node, new_len);
    if (ext3_journal_start(mnt) != 0)
        return -1;

    int result = ext4_extent_truncate(mnt, &inode, new_len);
    if (result == 0) {
        uint32_t now = ext2_current_time();
        inode.i_mtime = now;
        inode.i_ctime = now;
        result = ext2_write_inode(mnt, node->inode, &inode);
    }
    ext3_journal_stop(mnt);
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
  return base ? ext2_flush_metadata(base) : 0;
}
