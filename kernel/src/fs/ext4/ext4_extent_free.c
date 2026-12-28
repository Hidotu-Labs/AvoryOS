#include "ext4_extent_internal.h"
#define EXT4_EXTENT_MAX_DEPTH 5

/* Extent nodes one conversion may need: a leaf split and an index split for
 * each of its two inserts, plus room for the tree to grow. */
#define EXT4_CONVERT_SPARE_BLOCKS 16u

/* Marks [logical, logical + count) of one unwritten extent as written, which
 * can split it in up to three. The caller holds the journal and has already
 * written the data, so no reader is shown the blocks' old contents. */
int ext4_extent_mark_written(ext2_mount_t *mnt, ext2_inode_t *inode,
                             uint32_t inode_num, uint32_t logical,
                             uint32_t count) {
    ext4_extent_header_t *hdr = (ext4_extent_header_t *)inode->i_block;
    size_t node_bytes = sizeof(inode->i_block);
    uint16_t depth = hdr->eh_depth;
    uint64_t leaf_phys = 0;
    uint8_t *buf = NULL;
    int result = -1;

    if (depth > 2)
        return -1;
    for (;;) {
        if (!ext4_extent_node_valid(hdr, node_bytes, depth))
            goto done;
        if (!depth)
            break;
        ext4_extent_idx_t *idxs = (ext4_extent_idx_t *)(hdr + 1);
        uint16_t at = 0;
        while (at + 1 < hdr->eh_entries && idxs[at + 1].ei_block <= logical)
            at++;
        leaf_phys = ext4_idx_get_pblock(&idxs[at]);
        if (!leaf_phys || leaf_phys > EXT4_MAX_PHYS_BLOCK)
            goto done;
        if (!buf && !(buf = kmalloc(mnt->block_size)))
            goto done;
        if (ext2_read_block(mnt, leaf_phys, buf) != 0)
            goto done;
        hdr = (ext4_extent_header_t *)buf;
        node_bytes = mnt->block_size;
        depth--;
    }

    ext4_extent_t *exts = (ext4_extent_t *)(hdr + 1);
    uint16_t pos = 0;
    while (pos < hdr->eh_entries &&
           (logical < exts[pos].ee_block ||
            logical - exts[pos].ee_block >=
                ext4_extent_len_blocks(exts[pos].ee_len)))
        pos++;
    if (pos == hdr->eh_entries || !ext4_extent_len_unwritten(exts[pos].ee_len))
        goto done;

    ext4_extent_t *ex = &exts[pos];
    uint32_t first = ex->ee_block;
    uint32_t total = ext4_extent_len_blocks(ex->ee_len);
    uint64_t phys = ext4_extent_get_pblock(ex);
    uint32_t head = logical - first;
    if (!count || count > total - head)
        goto done;
    uint32_t tail = total - head - count;

    /* A nearly full disk may have no block for a tree split. Zero the rest of
     * the extent instead: marking all of it written needs no new entry. */
    if ((head || tail) && mnt->free_blocks_count < EXT4_CONVERT_SPARE_BLOCKS) {
        uint8_t *zero = kcalloc(1, mnt->block_size);
        if (!zero)
            goto done;
        for (uint32_t i = 0; i < total; i++) {
            if (i >= head && i < head + count)
                continue; /* the caller's data */
            if (ext2_write_blocks(mnt, phys + i, 1, zero) != 0) {
                kfree(zero);
                goto done;
            }
        }
        kfree(zero);
        logical = first;
        count = total;
        head = tail = 0;
    }

    if (!head && !tail) {
        /* Take the entry out and put it back written, so it can merge. */
        for (uint16_t i = pos; i + 1 < hdr->eh_entries; i++)
            exts[i] = exts[i + 1];
        hdr->eh_entries--;
    } else if (head) {
        ex->ee_len = (uint16_t)(head | EXT4_EXT_INIT_MAX_LEN);
    } else {
        ex->ee_block = logical + count;
        ex->ee_len = (uint16_t)(tail | EXT4_EXT_INIT_MAX_LEN);
        ext4_extent_set_pblock(ex, phys + count);
    }

    /* Usually the pieces fit this leaf and it is staged once. */
    bool tail_left = head && tail, written_left = true;
    if (ext4_extent_insert_leaf_entry(hdr, exts, logical, phys + head,
                                      (uint16_t)count) == 0)
        written_left = false;
    if (tail_left &&
        ext4_extent_insert_leaf_entry(
            hdr, exts, logical + count, phys + head + count,
            (uint16_t)(tail | EXT4_EXT_INIT_MAX_LEN)) == 0)
        tail_left = false;
    if (leaf_phys && ext4_extent_write_node(mnt, leaf_phys, hdr) != 0)
        goto done;
    if (written_left &&
        ext4_extent_insert(mnt, inode, inode_num, logical, phys + head,
                           (uint16_t)count) != 0)
        goto done;
    if (tail_left &&
        ext4_extent_insert(mnt, inode, inode_num, logical + count,
                           phys + head + count,
                           (uint16_t)(tail | EXT4_EXT_INIT_MAX_LEN)) != 0)
        goto done;
    result = 0;

done:
    kfree(buf);
    return result;
}

int ext4_alloc_extent(ext2_mount_t *mnt, ext2_inode_t *inode,
                      uint32_t inode_num, uint32_t logical_block,
                      uint32_t num_blocks, uint64_t *out_phys,
                      uint32_t *out_count) {
    if (!mnt || !inode || !out_phys || !out_count || !num_blocks ||
        num_blocks > EXT4_EXT_MERGE_MAX_LEN)
        return -1;

    int fail_reason = 0;
    if (ext3_journal_start(mnt) != 0)
        return -1;

    /* A reservation must end at the next logical extent, even when enough
     * physical blocks are free. Sparse cache/database writes otherwise ask
     * insert to overlap the mapping on the far side of the hole. */
    uint32_t hole_blocks;
    bool unwritten;
    if (ext4_get_extent_state(mnt, inode, logical_block, &hole_blocks,
                              &unwritten)) {
        ext3_journal_stop(mnt);
        return -5;
    }
    if (num_blocks > hole_blocks)
        num_blocks = hole_blocks;

    uint64_t goal = ext4_alloc_goal(mnt, inode, inode_num, logical_block);

    /* One reservation publishes all bits in a contiguous run together.
     * The allocator may return a shorter run on fragmentation or a group
     * boundary; the write loop will request the remaining blocks later. */
    uint32_t count = 0;
    int result = -1;
    uint64_t first = ext2_alloc_run_hint(mnt, goal, num_blocks, &count);
    if (!first)
        count = 0;

    if (count == 0) {
        if (!fail_reason) fail_reason = 2;
        result = -28;
        goto done;
    }

    int insert_err = ext4_extent_insert(mnt, inode, inode_num, logical_block,
                                        first, (uint16_t)count);
    if (insert_err != 0) {
        fail_reason = 3; /* Extent tree insert failed */
        result = -5;
        goto done;
    }

    inode->i_blocks += count * (mnt->block_size / 512);
    *out_phys = first;
    *out_count = count;
    result = 0;

done:
    if (result != 0) {
        kprintf("%s", ("[EXT4] alloc_extent FAILED inode="));
        kprintf("%llu", (unsigned long long)(inode_num));
        kprintf("%s", (" logical="));
        kprintf("%llu", (unsigned long long)(logical_block));
        kprintf("%s", (" reason="));
        kprintf("%llu", (unsigned long long)(fail_reason));
        if (fail_reason == 2) {
            kprintf("%s", (" fs_free="));
            kprintf("%llu", (unsigned long long)(mnt->free_blocks_count));
        }
        kprintf("%s", ("\n"));
        for (uint32_t i = 0; i < count; i++)
            ext2_free_block(mnt, first + i);
    }
    if (ext3_journal_stop(mnt) != 0)
        result = -1;
    return result;
}
static void ext4_extent_unaccount(ext2_mount_t *mnt, ext2_inode_t *inode,
                                  uint32_t blocks) {
    uint32_t sectors = blocks * (mnt->block_size / 512);
    inode->i_blocks = inode->i_blocks > sectors ? inode->i_blocks - sectors : 0;
}

static uint32_t ext4_extent_first_logical(ext4_extent_header_t *hdr) {
    if (!hdr->eh_entries)
        return 0;
    if (hdr->eh_depth == 0)
        return ((ext4_extent_t *)(hdr + 1))[0].ee_block;
    return ((ext4_extent_idx_t *)(hdr + 1))[0].ei_block;
}

static int ext4_extent_free_node(ext2_mount_t *mnt,
                                 ext4_extent_header_t *hdr,
                                 size_t node_bytes, uint16_t depth,
                                 ext2_inode_t *inode) {
    /* The exact depth also bounds the recursion on a tree with a loop. */
    if (!ext4_extent_node_valid(hdr, node_bytes, depth))
        return -1;

    if (hdr->eh_depth == 0) {
        ext4_extent_t *exts = (ext4_extent_t *)(hdr + 1);
        for (uint16_t i = 0; i < hdr->eh_entries; i++) {
            uint16_t len = ext4_extent_len_blocks(exts[i].ee_len);
            uint64_t phys = ext4_extent_get_pblock(&exts[i]);
            if (!phys || phys > EXT4_MAX_PHYS_BLOCK ||
                (uint64_t)len - 1 > EXT4_MAX_PHYS_BLOCK - phys)
                return -1;
            for (uint16_t block = 0; block < len; block++) {
                if (ext2_free_block(mnt, phys + block) != 0)
                    return -1;
            }
            ext4_extent_unaccount(mnt, inode, len);
        }
        hdr->eh_entries = 0;
        return 0;
    }

    ext4_extent_idx_t *idxs = (ext4_extent_idx_t *)(hdr + 1);
    uint8_t *buf = kmalloc(mnt->block_size);
    if (!buf)
        return -1;

    for (uint16_t i = 0; i < hdr->eh_entries; i++) {
        uint64_t phys = ext4_idx_get_pblock(&idxs[i]);
        if (!phys || phys > EXT4_MAX_PHYS_BLOCK ||
            ext2_read_block(mnt, phys, buf) != 0) {
            kfree(buf);
            return -1;
        }
        if (ext4_extent_free_node(mnt, (ext4_extent_header_t *)buf,
                                  mnt->block_size, depth - 1, inode) != 0 ||
            ext2_free_block(mnt, phys) != 0) {
            kfree(buf);
            return -1;
        }
        ext4_extent_unaccount(mnt, inode, 1);
    }

    hdr->eh_entries = 0;
    kfree(buf);
    return 0;
}

int ext4_extent_free_all(ext2_mount_t *mnt, ext2_inode_t *inode) {
    if (!mnt || !inode || !ext4_inode_has_extents(inode))
        return -1;
    ext4_extent_header_t *root = (ext4_extent_header_t *)inode->i_block;
    if (root->eh_depth <= EXT4_EXTENT_MAX_DEPTH)
        ext4_extent_free_node(mnt, root, sizeof(inode->i_block),
                              root->eh_depth, inode);
    ext4_extent_init_inode(inode);
    inode->i_blocks = 0;
    inode->i_size = 0;
    return 0;
}

static int ext4_extent_trim_node(ext2_mount_t *mnt,
                                 ext4_extent_header_t *hdr,
                                 size_t node_bytes, uint16_t depth,
                                 uint32_t keep_blocks,
                                 ext2_inode_t *inode) {
    if (!ext4_extent_node_valid(hdr, node_bytes, depth))
        return -1;

    if (hdr->eh_depth == 0) {
        ext4_extent_t *exts = (ext4_extent_t *)(hdr + 1);
        uint16_t index = 0;
        while (index < hdr->eh_entries) {
            ext4_extent_t *ex = &exts[index];
            uint16_t len = ext4_extent_len_blocks(ex->ee_len);
            uint32_t end = ex->ee_block + len;
            uint16_t free_from = len;

            if (ex->ee_block >= keep_blocks)
                free_from = 0;
            else if (end > keep_blocks)
                free_from = (uint16_t)(keep_blocks - ex->ee_block);

            if (free_from == len) {
                index++;
                continue;
            }

            uint64_t phys = ext4_extent_get_pblock(ex);
            if (!phys || phys > EXT4_MAX_PHYS_BLOCK ||
                (uint64_t)len - 1 > EXT4_MAX_PHYS_BLOCK - phys)
                return -1;
            uint16_t free_count = len - free_from;
            for (uint16_t block = free_from; block < len; block++) {
                if (ext2_free_block(mnt, phys + block) != 0)
                    return -1;
            }
            ext4_extent_unaccount(mnt, inode, free_count);

            if (free_from) {
                ex->ee_len = ext4_extent_len_unwritten(ex->ee_len)
                                 ? free_from | EXT4_EXT_INIT_MAX_LEN
                                 : free_from;
                index++;
            } else {
                for (uint16_t move = index;
                     move + 1 < hdr->eh_entries; move++)
                    exts[move] = exts[move + 1];
                hdr->eh_entries--;
            }
        }
        return 0;
    }

    ext4_extent_idx_t *idxs = (ext4_extent_idx_t *)(hdr + 1);
    uint8_t *buf = kmalloc(mnt->block_size);
    if (!buf)
        return -1;

    uint16_t index = 0;
    while (index < hdr->eh_entries) {
        uint64_t phys = ext4_idx_get_pblock(&idxs[index]);
        if (!phys || phys > EXT4_MAX_PHYS_BLOCK ||
            ext2_read_block(mnt, phys, buf) != 0) {
            kfree(buf);
            return -1;
        }

        ext4_extent_header_t *child = (ext4_extent_header_t *)buf;
        if (ext4_extent_trim_node(mnt, child, mnt->block_size, depth - 1,
                                  keep_blocks, inode) != 0) {
            kfree(buf);
            return -1;
        }

        if (!child->eh_entries) {
            if (ext2_free_block(mnt, phys) != 0) {
                kfree(buf);
                return -1;
            }
            ext4_extent_unaccount(mnt, inode, 1);
            for (uint16_t move = index;
                 move + 1 < hdr->eh_entries; move++)
                idxs[move] = idxs[move + 1];
            hdr->eh_entries--;
            continue;
        }

        idxs[index].ei_block = ext4_extent_first_logical(child);
        if (ext4_extent_write_node(mnt, phys, buf) != 0) {
            kfree(buf);
            return -1;
        }
        index++;
    }

    kfree(buf);
    return 0;
}

static int ext4_extent_collapse_root(ext2_mount_t *mnt,
                                     ext2_inode_t *inode) {
    ext4_extent_header_t *root = (ext4_extent_header_t *)inode->i_block;
    if (!root->eh_depth || root->eh_entries != 1)
        return 0;

    ext4_extent_idx_t *idx = (ext4_extent_idx_t *)(root + 1);
    uint64_t phys = ext4_idx_get_pblock(idx);
    if (!phys || phys > EXT4_MAX_PHYS_BLOCK)
        return -1;

    uint8_t *buf = kmalloc(mnt->block_size);
    if (!buf)
        return -1;
    if (ext2_read_block(mnt, phys, buf) != 0) {
        kfree(buf);
        return -1;
    }

    ext4_extent_header_t *child = (ext4_extent_header_t *)buf;
    if (!ext4_extent_node_valid(child, mnt->block_size, root->eh_depth - 1) ||
        child->eh_entries > 4) {
        kfree(buf);
        return 0;
    }

    uint16_t entries = child->eh_entries;
    uint16_t depth = child->eh_depth;
    uint32_t generation = child->eh_generation;
    memset(inode->i_block, 0, sizeof(inode->i_block));
    root = (ext4_extent_header_t *)inode->i_block;
    root->eh_magic = EXT4_EXT_MAGIC;
    root->eh_entries = entries;
    root->eh_max = 4;
    root->eh_depth = depth;
    root->eh_generation = generation;
    memcpy(root + 1, child + 1, entries * sizeof(ext4_extent_t));

    int result = ext2_free_block(mnt, phys);
    if (result == 0)
        ext4_extent_unaccount(mnt, inode, 1);
    kfree(buf);
    return result;
}

int ext4_extent_truncate(ext2_mount_t *mnt, ext2_inode_t *inode,
                         uint32_t new_len) {
    if (!mnt || !inode || !ext4_inode_has_extents(inode))
        return -1;
    if (new_len >= inode->i_size) {
        inode->i_size = new_len;
        return 0;
    }

    if (!new_len)
        return ext4_extent_free_all(mnt, inode);

    uint32_t keep_blocks = (new_len + mnt->block_size - 1) / mnt->block_size;
    uint32_t tail = new_len % mnt->block_size;
    if (tail) {
        uint64_t disk_block =
            ext4_get_block_num(mnt, inode, keep_blocks - 1);
        if (disk_block) {
            uint8_t *buf = kmalloc(mnt->block_size);
            if (!buf)
                return -1;
            if (ext2_read_block(mnt, disk_block, buf) != 0) {
                kfree(buf);
                return -1;
            }
            memset(buf + tail, 0, mnt->block_size - tail);
            if (ext2_write_block(mnt, disk_block, buf) != 0) {
                kfree(buf);
                return -1;
            }
            kfree(buf);
        }
    }

    ext4_extent_header_t *root = (ext4_extent_header_t *)inode->i_block;
    if (root->eh_depth > EXT4_EXTENT_MAX_DEPTH ||
        ext4_extent_trim_node(mnt, root, sizeof(inode->i_block),
                              root->eh_depth, keep_blocks, inode) != 0)
        return -1;
    if (!root->eh_entries)
        ext4_extent_init_inode(inode);
    else if (ext4_extent_collapse_root(mnt, inode) != 0)
        return -1;
    inode->i_size = new_len;
    return 0;
}
