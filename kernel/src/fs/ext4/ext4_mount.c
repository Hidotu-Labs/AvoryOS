#include "ext4_mount_internal.h"

static uint32_t ext4_write_kernel_locked(vfs_node_t *node, uint32_t offset,
                                         uint32_t size, uint8_t *buffer,
                                         uint8_t *block_buf,
                                         struct ext4_rmw_prefetch pre[2]);

int ext4_check_feature_flags(const ext2_superblock_t *sb,
                             bool require_extents, bool *read_only) {
    if (!sb || !read_only)
        return -1;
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
}

/* Largest read whose partial last block is folded into the run transfer
 * through a bounce buffer. */
#define EXT4_TAIL_FOLD_MAX (512u * 1024u)

/* These two hold the 4 KB block buffer only while they use it. In
 * ext4_read_impl it would also sit under the inode read, the extent lookup and
 * the readahead below them, which made page faults the deepest stack users. */
#define EXT4_READ_STACK_BUF 4096

/* Copies part of one block. Returns 0 or a positive error; *copied is set. */
static __attribute__((noinline)) int
ext4_read_partial(ext2_mount_t *mnt, uint64_t disk_block, bool metadata,
                  uint32_t off_in, uint32_t to_copy, uint8_t *dest,
                  bool is_user, uint32_t *copied) {
    uint8_t stack_buf[EXT4_READ_STACK_BUF] __attribute__((aligned(8)));
    uint8_t *block_buf = mnt->block_size > sizeof(stack_buf)
                             ? kmalloc(mnt->block_size) : stack_buf;
    int error = 0;
    *copied = 0;
    if (!block_buf) {
        static uint32_t alloc_errs;
        if (__atomic_add_fetch(&alloc_errs, 1, __ATOMIC_RELAXED) <= 8)
            kprintf("[EXT4] block buffer allocation failed\n");
        return 12;
    }
    if (metadata ? ext2_read_block(mnt, disk_block, block_buf)
                 : ext2_read_block_data(mnt, disk_block, block_buf)) {
        error = 5;
    } else if (is_user) {
        unsigned long uncopied = copy_to_user(dest, block_buf + off_in, to_copy);
        *copied = to_copy - (uint32_t)uncopied;
        if (uncopied)
            error = 14;
    } else {
        memcpy(dest, block_buf + off_in, to_copy);
        *copied = to_copy;
    }
    if (block_buf != stack_buf)
        kfree(block_buf);
    return error;
}

/* The blocks up to the end of the file, in one transfer. */
static __attribute__((noinline)) bool
ext4_read_short_tail(ext2_mount_t *mnt, uint64_t disk_block, uint32_t blocks,
                     uint8_t *dest, uint32_t bytes) {
    uint8_t buf[EXT4_READ_STACK_BUF] __attribute__((aligned(8)));
    if (!ext2_try_read_tail(mnt, disk_block, blocks, buf))
        return false;
    memcpy(dest, buf, bytes);
    return true;
}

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
            uint32_t copied;
            error = ext4_read_partial(mnt, disk_block,
                                      (inode.i_mode & 0xF000) == EXT2_S_IFLNK,
                                      off_in, to_copy, buffer + bytes_read,
                                      is_user, &copied);
            bytes_read += copied;
            if (error)
                break;
            continue;
        }

        /* A short file on a sub-page filesystem often spans several
         * blocks. Use the existing scratch space for one transfer without
         * copying padding past EOF or crossing an extent boundary. */
        uint32_t left = size - bytes_read;
        if (!is_user && left <= EXT4_READ_STACK_BUF &&
            left % mnt->block_size && (inode.i_mode & 0xF000) == EXT2_S_IFREG) {
            uint32_t blocks = left / mnt->block_size + 1;
            if (blocks <= run_blocks && blocks * mnt->block_size <= EXT4_READ_STACK_BUF &&
                ext4_read_short_tail(mnt, disk_block, blocks,
                                     buffer + bytes_read, left)) {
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
                uint8_t *img = with_tail ? kmalloc_try((size_t)lpos * bs) : dst;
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
                uint32_t copied;
                error = ext4_read_partial(mnt, disk_block + done_in_run, false,
                                          0, mnt->block_size, buffer + bytes_read,
                                          true, &copied);
                bytes_read += copied;
                if (error)
                    break;
                done_in_run++;
            }
            if (done_in_run < to_read_blocks)
                break;
        }
    }

    return bytes_read ? bytes_read : (error ? (uint32_t)-error : 0);
}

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
    const uint32_t batch = ext2_write_batch_blocks(mnt);
    while (bytes_written < size) {
        if (blocks_in_batch >= batch) {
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
        /* Reserved blocks hold old data: a partial write starts from zeros,
         * and they are marked written only once the new data is on disk. */
        bool reserved = false;
        uint64_t disk_block = ext4_get_extent_state(mnt, &inode, logical,
                                                    NULL, &reserved);
        bool read_existing = false;
        if (reserved) {
            memset(block_buf, 0, mnt->block_size);
        } else if (!disk_block) {
            uint64_t allocated = 0;
            uint32_t remaining = size - bytes_written;
            uint32_t blocks_needed = (remaining + in_block + mnt->block_size - 1) / mnt->block_size;
            /* Never publish a block this transaction will not also write:
             * a crash would leave its old disk contents in the file. */
            if (blocks_needed > batch - blocks_in_batch)
                blocks_needed = batch - blocks_in_batch;
            if (blocks_needed < 1) blocks_needed = 1;

            int allocation_error = ext4_alloc_extent(mnt, &inode, node->inode,
                                                      logical, blocks_needed,
                                                      &allocated,
                                                      &fresh_end);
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
            fresh_first = logical;
            fresh_end += logical;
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
            bool unwritten;
            uint64_t mapped = ext4_get_extent_state(mnt, &inode, logical, &run,
                                                    &unwritten);
            uint32_t wanted = (size - bytes_written) / mnt->block_size;
            uint32_t budget = batch - blocks_in_batch;
            if (run > wanted) run = wanted;
            if (run > budget) run = budget;
            if (mapped != disk_block || !run) {
                error = 5;
                break;
            }
            mnt->journal.phase = "write-data-run";
            if (ext2_write_blocks(mnt, disk_block, run,
                                   buffer + bytes_written) != 0 ||
                (reserved &&
                 ext4_extent_mark_written(mnt, &inode, node->inode, logical,
                                          run) != 0)) {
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
        if (reserved && ext4_extent_mark_written(mnt, &inode, node->inode,
                                                 logical, 1) != 0) {
            error = 5;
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
