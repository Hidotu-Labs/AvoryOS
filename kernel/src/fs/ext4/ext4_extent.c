#include "ext4_extent_internal.h"
#define EXT4_EXTENT_STACK_BUF_MAX 4096

uint64_t ext4_extent_get_pblock(ext4_extent_t *ex) {
    return ((uint64_t)ex->ee_start_hi << 32) | (uint64_t)ex->ee_start_lo;
}

bool ext4_inode_has_extents(ext2_inode_t *inode) {
    return (inode->i_flags & EXT4_EXTENTS_FL) != 0;
}

#define RUST_EXT4_LOOKUP_ERR     0
#define RUST_EXT4_LOOKUP_HIT     1
#define RUST_EXT4_LOOKUP_HOLE    2
#define RUST_EXT4_LOOKUP_DESCEND 3
#define RUST_EXT4_LOOKUP_UNWRITTEN 4

uint64_t ext4_get_extent_run_cached(ext2_mount_t *mnt, ext2_inode_t *inode,
                                    uint32_t inode_num, uint32_t logical_block,
                                    uint32_t *out_run_len) {
    if (!mnt || !inode || inode_num == 0)
        return ext4_get_extent_run(mnt, inode, logical_block, out_run_len);

    uint32_t slot = inode_num & (EXT4_ECACHE_SLOTS - 1);
    spinlock_acquire(&mnt->ecache_lock);
    ext4_ecache_entry_t e = mnt->ecache[slot];
    spinlock_release(&mnt->ecache_lock);

    if (e.valid && e.inode_num == inode_num &&
        logical_block >= e.lblock && logical_block - e.lblock < e.len) {
        uint32_t off = logical_block - e.lblock;
        if (out_run_len)
            *out_run_len = e.len - off;
        return e.pblock ? (e.pblock + off) : 0;
    }

    uint32_t run_len = 1;
    uint64_t pblock = ext4_get_extent_run(mnt, inode, logical_block, &run_len);
    if (out_run_len)
        *out_run_len = run_len;

    /* Only real mappings are remembered. A gap or reserved space can be filled
     * between the lookup above and this store, after the writer has dropped
     * the entry, and the file would read as zeros there from then on. */
    if (pblock && run_len > 0) {
        spinlock_acquire(&mnt->ecache_lock);
        mnt->ecache[slot].inode_num = inode_num;
        mnt->ecache[slot].lblock = logical_block;
        mnt->ecache[slot].len = run_len;
        mnt->ecache[slot].pblock = pblock;
        mnt->ecache[slot].valid = true;
        spinlock_release(&mnt->ecache_lock);
    }
    return pblock;
}

uint64_t ext4_get_extent_run(ext2_mount_t *mnt, ext2_inode_t *inode,
                             uint32_t logical_block, uint32_t *out_run_len) {
    bool unwritten = false;
    uint64_t block = ext4_get_extent_state(mnt, inode, logical_block,
                                           out_run_len, &unwritten);
    return unwritten ? 0 : block;
}

/* One step of the lookup. Returns true when it is finished; otherwise *lk names
 * the child block to continue in. */
static bool extent_step(ext2_mount_t *mnt, const uint8_t *node,
                        size_t node_bytes, uint32_t logical_block,
                        uint32_t hole_limit, uint32_t *out_run_len,
                        bool *out_unwritten, uint64_t *result,
                        struct rust_ext4_extent_lookup *lk) {
    int status = rust_ext4_lookup_extent_node(node, node_bytes, logical_block,
                                              mnt->blocks_count, 5, hole_limit,
                                              lk);
    if (status == RUST_EXT4_LOOKUP_DESCEND)
        return false;
    if (status == RUST_EXT4_LOOKUP_HIT || status == RUST_EXT4_LOOKUP_UNWRITTEN ||
        status == RUST_EXT4_LOOKUP_HOLE) {
        *out_unwritten = status == RUST_EXT4_LOOKUP_UNWRITTEN;
        if (out_run_len)
            *out_run_len = lk->run_len;
        *result = status == RUST_EXT4_LOOKUP_HOLE ? 0 : lk->pblock;
    }
    return true;
}

/* Not inlined: files whose extents fit in the inode never need this 4 KB. */
static __attribute__((noinline)) uint64_t
extent_descend(ext2_mount_t *mnt, uint32_t logical_block, uint32_t *out_run_len,
               bool *out_unwritten, struct rust_ext4_extent_lookup *lk) {
    uint8_t stack_buf[EXT4_EXTENT_STACK_BUF_MAX] __attribute__((aligned(8)));
    uint8_t *buf = mnt->block_size <= sizeof(stack_buf)
                       ? stack_buf : kmalloc(mnt->block_size);
    uint64_t result = 0;
    if (!buf)
        return 0;
    for (int depth = 0; depth < 4; depth++) {
        uint32_t hole_limit = lk->hole_limit;
        if (ext2_read_block(mnt, lk->child_phys, buf) != 0 ||
            extent_step(mnt, buf, mnt->block_size, logical_block, hole_limit,
                        out_run_len, out_unwritten, &result, lk))
            break;
    }
    if (buf != stack_buf)
        kfree(buf);
    return result;
}

uint64_t ext4_get_extent_state(ext2_mount_t *mnt, ext2_inode_t *inode,
                               uint32_t logical_block, uint32_t *out_run_len,
                               bool *out_unwritten) {
    if (out_run_len)
        *out_run_len = 1;
    *out_unwritten = false;
    uint32_t hole_limit = UINT32_MAX - logical_block;
    if (!hole_limit) hole_limit = 1;

    struct rust_ext4_extent_lookup lk;
    uint64_t result = 0;
    if (extent_step(mnt, (const uint8_t *)inode->i_block,
                    sizeof(inode->i_block), logical_block, hole_limit,
                    out_run_len, out_unwritten, &result, &lk))
        return result;
    return extent_descend(mnt, logical_block, out_run_len, out_unwritten, &lk);
}

uint64_t ext4_get_block_num(ext2_mount_t *mnt, ext2_inode_t *inode, uint32_t logical_block) {
    return ext4_get_extent_run(mnt, inode, logical_block, NULL);
}

void ext4_extent_init_inode(ext2_inode_t *inode) {
    memset(inode->i_block, 0, sizeof(inode->i_block));
    ext4_extent_header_t *hdr = (ext4_extent_header_t *)inode->i_block;
    hdr->eh_magic = EXT4_EXT_MAGIC;
    hdr->eh_max = 4;
    inode->i_flags |= EXT4_EXTENTS_FL;
}

static uint16_t ext4_extent_block_max(ext2_mount_t *mnt) {
    return (uint16_t)((mnt->block_size - sizeof(ext4_extent_header_t)) /
                      sizeof(ext4_extent_t));
}

/* Extent nodes come from disk and are untrusted. The editing code below trusts
 * eh_entries and eh_max, so both must fit the node's real size (60 bytes in
 * the inode, one block elsewhere) before anything is shifted or copied. An
 * index node must also have a child to descend into. */
bool ext4_extent_node_valid(const ext4_extent_header_t *hdr,
                                   size_t node_bytes, uint16_t depth) {
    size_t capacity = (node_bytes - sizeof(*hdr)) / sizeof(ext4_extent_t);
    return hdr->eh_magic == EXT4_EXT_MAGIC && hdr->eh_depth == depth &&
           hdr->eh_max != 0 && hdr->eh_max <= capacity &&
           hdr->eh_entries <= hdr->eh_max && (!depth || hdr->eh_entries);
}

static void ext4_idx_set_pblock(ext4_extent_idx_t *idx, uint64_t phys_block) {
    idx->ei_leaf_lo = (uint32_t)phys_block;
    idx->ei_leaf_hi = (uint16_t)(phys_block >> 32);
}

int ext4_extent_write_node(ext2_mount_t *mnt, uint64_t block,
                                  void *buffer) {
    /* Extent nodes belong to the same transaction as their inode/bitmap
     * changes. ext2_read_block() consults the staged journal images before
     * the evictable block cache, so later tree walks see new leaves without
     * a synchronous home write and device-wide flush for each insertion.
     * Repeated changes collapse into the transaction's final block image. */
    if (mnt->journal.active && mnt->journal.journal_blocks)
        return ext3_journal_block(mnt, block, buffer);

    /* Unjournaled mounts still need the original synchronous visibility and
     * durability contract. */
    int result = ext2_write_block(mnt, block, buffer);
    if (result != 0)
        return result;

    return block_flush(mnt->dev);
}

int ext4_extent_insert_leaf_entry(ext4_extent_header_t *hdr,
                                         ext4_extent_t *exts,
                                         uint32_t logical_block,
                                         uint64_t phys_block,
                                         uint16_t raw_len) {
    bool unwritten = ext4_extent_len_unwritten(raw_len);
    uint16_t flag = unwritten ? EXT4_EXT_INIT_MAX_LEN : 0;
    uint32_t len = ext4_extent_len_blocks(raw_len);
    uint16_t pos = 0;
    while (pos < hdr->eh_entries && exts[pos].ee_block < logical_block)
        pos++;

    if (pos > 0) {
        ext4_extent_t *left = &exts[pos - 1];
        uint32_t left_len = ext4_extent_len_blocks(left->ee_len);
        uint64_t left_phys = ext4_extent_get_pblock(left);
        if (left->ee_block + left_len > logical_block)
            return -1;
        if (left->ee_block + left_len == logical_block &&
            ext4_extent_len_unwritten(left->ee_len) == unwritten &&
            left_phys + left_len == phys_block &&
            left_len + len <= EXT4_EXT_MERGE_MAX_LEN) {
            left_len += len;
            left->ee_len = (uint16_t)(left_len | flag);
            if (pos < hdr->eh_entries) {
                ext4_extent_t *right = &exts[pos];
                uint32_t right_len = ext4_extent_len_blocks(right->ee_len);
                if (logical_block + len == right->ee_block &&
                    ext4_extent_len_unwritten(right->ee_len) == unwritten &&
                    phys_block + len == ext4_extent_get_pblock(right) &&
                    left_len + right_len <= EXT4_EXT_MERGE_MAX_LEN) {
                    left->ee_len = (uint16_t)((left_len + right_len) | flag);
                    for (uint16_t i = pos; i + 1 < hdr->eh_entries; i++)
                        exts[i] = exts[i + 1];
                    hdr->eh_entries--;
                }
            }
            return 0;
        }
    }

    if (pos < hdr->eh_entries) {
        ext4_extent_t *right = &exts[pos];
        uint32_t right_len = ext4_extent_len_blocks(right->ee_len);
        if (logical_block + len > right->ee_block)
            return -1;
        if (logical_block + len == right->ee_block &&
            ext4_extent_len_unwritten(right->ee_len) == unwritten &&
            phys_block + len == ext4_extent_get_pblock(right) &&
            right_len + len <= EXT4_EXT_MERGE_MAX_LEN) {
            right->ee_block = logical_block;
            right->ee_len = (uint16_t)((right_len + len) | flag);
            ext4_extent_set_pblock(right, phys_block);
            return 0;
        }
    }

    if (hdr->eh_entries >= hdr->eh_max)
        return 1;

    for (uint16_t i = hdr->eh_entries; i > pos; i--)
        exts[i] = exts[i - 1];
    memset(&exts[pos], 0, sizeof(*exts));
    exts[pos].ee_block = logical_block;
    exts[pos].ee_len = raw_len;
    ext4_extent_set_pblock(&exts[pos], phys_block);
    hdr->eh_entries++;
    return 0;
}

static int ext4_extent_grow_root(ext2_mount_t *mnt, ext2_inode_t *inode) {
    ext4_extent_header_t *root = (ext4_extent_header_t *)inode->i_block;
    uint64_t child_block = ext2_alloc_block_extent(mnt);
    if (!child_block)
        return -1;

    uint8_t *child = kcalloc(1, mnt->block_size);
    if (!child) {
        ext2_free_block(mnt, child_block);
        return -1;
    }

    ext4_extent_header_t *child_hdr = (ext4_extent_header_t *)child;
    child_hdr->eh_magic = EXT4_EXT_MAGIC;
    child_hdr->eh_entries = root->eh_entries;
    child_hdr->eh_max = ext4_extent_block_max(mnt);
    child_hdr->eh_depth = root->eh_depth;
    child_hdr->eh_generation = root->eh_generation;
    memcpy(child + sizeof(*child_hdr),
           (uint8_t *)root + sizeof(*root),
           root->eh_entries * sizeof(ext4_extent_t));

    if (ext4_extent_write_node(mnt, child_block, child) != 0) {
        kfree(child);
        ext2_free_block(mnt, child_block);
        return -1;
    }

    uint32_t first_block = 0;
    if (child_hdr->eh_entries) {
        if (child_hdr->eh_depth == 0)
            first_block = ((ext4_extent_t *)(child + sizeof(*child_hdr)))->ee_block;
        else
            first_block = ((ext4_extent_idx_t *)(child + sizeof(*child_hdr)))->ei_block;
    }

    memset(inode->i_block, 0, sizeof(inode->i_block));
    root = (ext4_extent_header_t *)inode->i_block;
    root->eh_magic = EXT4_EXT_MAGIC;
    root->eh_entries = 1;
    root->eh_max = 4;
    root->eh_depth = child_hdr->eh_depth + 1;
    root->eh_generation = child_hdr->eh_generation;
    ext4_extent_idx_t *idx = (ext4_extent_idx_t *)(root + 1);
    idx->ei_block = first_block;
    ext4_idx_set_pblock(idx, child_block);
    inode->i_blocks += mnt->block_size / 512;
    kfree(child);
    return 0;
}

static int ext4_extent_insert_index_entry(ext4_extent_header_t *hdr,
                                          ext4_extent_idx_t *idxs,
                                          uint32_t logical_block,
                                          uint64_t phys_block) {
    if (hdr->eh_entries >= hdr->eh_max)
        return 1;

    uint16_t pos = 0;
    while (pos < hdr->eh_entries && idxs[pos].ei_block < logical_block)
        pos++;
    for (uint16_t i = hdr->eh_entries; i > pos; i--)
        idxs[i] = idxs[i - 1];
    memset(&idxs[pos], 0, sizeof(*idxs));
    idxs[pos].ei_block = logical_block;
    ext4_idx_set_pblock(&idxs[pos], phys_block);
    hdr->eh_entries++;
    return 0;
}

static int ext4_extent_split_index(ext2_mount_t *mnt,
                                   ext2_inode_t *inode,
                                   ext4_extent_header_t *idx_hdr,
                                   uint64_t idx_phys,
                                   uint32_t logical_block,
                                   uint64_t child_phys) {
    uint16_t total = idx_hdr->eh_entries + 1;
    ext4_extent_idx_t *all = kmalloc(total * sizeof(*all));
    if (!all)
        return -1;

    ext4_extent_idx_t *old = (ext4_extent_idx_t *)(idx_hdr + 1);
    uint16_t pos = 0;
    while (pos < idx_hdr->eh_entries && old[pos].ei_block < logical_block)
        pos++;
    memcpy(all, old, pos * sizeof(*all));
    memset(&all[pos], 0, sizeof(*all));
    all[pos].ei_block = logical_block;
    ext4_idx_set_pblock(&all[pos], child_phys);
    memcpy(&all[pos + 1], &old[pos],
           (idx_hdr->eh_entries - pos) * sizeof(*all));

    uint64_t new_idx_block = ext2_alloc_block_extent_hint(mnt, idx_phys + 1);
    uint8_t *new_idx_buf = new_idx_block ? kcalloc(1, mnt->block_size) : NULL;
    if (!new_idx_buf) {
        if (new_idx_block) ext2_free_block(mnt, new_idx_block);
        kfree(all);
        return -1;
    }

    uint16_t left_count = total / 2;
    uint16_t right_count = total - left_count;
    idx_hdr->eh_entries = left_count;
    memcpy(old, all, left_count * sizeof(*old));

    ext4_extent_header_t *new_hdr = (ext4_extent_header_t *)new_idx_buf;
    new_hdr->eh_magic = EXT4_EXT_MAGIC;
    new_hdr->eh_entries = right_count;
    new_hdr->eh_max = ext4_extent_block_max(mnt);
    new_hdr->eh_depth = idx_hdr->eh_depth;
    new_hdr->eh_generation = idx_hdr->eh_generation;
    memcpy(new_hdr + 1, &all[left_count], right_count * sizeof(*all));

    int result = ext4_extent_write_node(mnt, idx_phys, idx_hdr);
    if (result == 0)
        result = ext4_extent_write_node(mnt, new_idx_block, new_idx_buf);

    if (result == 0) {
        ext4_extent_header_t *root = (ext4_extent_header_t *)inode->i_block;
        result = ext4_extent_insert_index_entry(
            root, (ext4_extent_idx_t *)(root + 1),
            all[left_count].ei_block, new_idx_block);
    }

    if (result == 0)
        inode->i_blocks += mnt->block_size / 512;
    else
        ext2_free_block(mnt, new_idx_block);

    kfree(new_idx_buf);
    kfree(all);
    return result;
}

static int ext4_extent_add_root_index(ext2_mount_t *mnt,
                                      ext2_inode_t *inode,
                                      uint32_t logical_block,
                                      uint64_t child_block) {
    ext4_extent_header_t *root = (ext4_extent_header_t *)inode->i_block;
    if (root->eh_entries < root->eh_max) {
        return ext4_extent_insert_index_entry(
            root, (ext4_extent_idx_t *)(root + 1), logical_block, child_block);
    }

    /* Root is full. If depth == 1, grow root to depth 2 */
    if (root->eh_depth != 1)
        return -1;

    if (ext4_extent_grow_root(mnt, inode) != 0)
        return -1;

    /* Root is now depth 2, with 1 index entry pointing to the new index block */
    root = (ext4_extent_header_t *)inode->i_block;
    ext4_extent_idx_t *root_idxs = (ext4_extent_idx_t *)(root + 1);
    uint64_t idx_phys = ext4_idx_get_pblock(&root_idxs[0]);

    uint8_t *idx_buf = kmalloc(mnt->block_size);
    if (!idx_buf)
        return -1;

    if (ext2_read_block(mnt, idx_phys, idx_buf) != 0) {
        kfree(idx_buf);
        return -1;
    }

    ext4_extent_header_t *idx_hdr = (ext4_extent_header_t *)idx_buf;
    if (!ext4_extent_node_valid(idx_hdr, mnt->block_size, 1)) {
        kfree(idx_buf);
        return -1;
    }
    int res = ext4_extent_insert_index_entry(
        idx_hdr, (ext4_extent_idx_t *)(idx_hdr + 1), logical_block, child_block);
    if (res == 0)
        res = ext4_extent_write_node(mnt, idx_phys, idx_buf);

    kfree(idx_buf);
    return res;
}

static int ext4_extent_split_leaf(ext2_mount_t *mnt, ext2_inode_t *inode,
                                  ext4_extent_header_t *leaf,
                                  uint64_t leaf_block, uint32_t logical_block,
                                  uint64_t phys_block, uint16_t len) {
    uint16_t total = leaf->eh_entries + 1;
    ext4_extent_t *all = kmalloc(total * sizeof(*all));
    if (!all)
        return -1;

    ext4_extent_t *old = (ext4_extent_t *)(leaf + 1);
    uint16_t pos = 0;
    while (pos < leaf->eh_entries && old[pos].ee_block < logical_block)
        pos++;
    memcpy(all, old, pos * sizeof(*all));
    memset(&all[pos], 0, sizeof(*all));
    all[pos].ee_block = logical_block;
    all[pos].ee_len = len;
    ext4_extent_set_pblock(&all[pos], phys_block);
    memcpy(&all[pos + 1], &old[pos],
           (leaf->eh_entries - pos) * sizeof(*all));

    uint64_t new_block = ext2_alloc_block_extent_hint(mnt, leaf_block + 1);
    uint8_t *new_buf = new_block ? kcalloc(1, mnt->block_size) : NULL;
    if (!new_buf) {
        if (new_block)
            ext2_free_block(mnt, new_block);
        kfree(all);
        return -1;
    }

    uint16_t left_count = total / 2;
    uint16_t right_count = total - left_count;
    leaf->eh_entries = left_count;
    memcpy(old, all, left_count * sizeof(*old));

    ext4_extent_header_t *new_hdr = (ext4_extent_header_t *)new_buf;
    new_hdr->eh_magic = EXT4_EXT_MAGIC;
    new_hdr->eh_entries = right_count;
    new_hdr->eh_max = ext4_extent_block_max(mnt);
    new_hdr->eh_depth = 0;
    new_hdr->eh_generation = leaf->eh_generation;
    memcpy(new_hdr + 1, &all[left_count], right_count * sizeof(*all));

    int result = ext4_extent_write_node(mnt, leaf_block, leaf);
    if (result == 0)
        result = ext4_extent_write_node(mnt, new_block, new_buf);
    if (result == 0)
        result = ext4_extent_add_root_index(mnt, inode, all[left_count].ee_block,
                                            new_block);
    if (result == 0)
        inode->i_blocks += mnt->block_size / 512;
    else
        ext2_free_block(mnt, new_block);

    kfree(new_buf);
    kfree(all);
    return result;
}

int ext4_extent_insert(ext2_mount_t *mnt, ext2_inode_t *inode,
                       uint32_t inode_num, uint32_t logical_block,
                       uint64_t phys_block, uint16_t len) {
    /* len is the raw on-disk length, so it can name an unwritten extent. */
    uint16_t blocks = ext4_extent_len_blocks(len);
    if (!mnt || !inode || !blocks || blocks > EXT4_EXT_MERGE_MAX_LEN ||
        phys_block > EXT4_MAX_PHYS_BLOCK ||
        (uint64_t)blocks - 1 > EXT4_MAX_PHYS_BLOCK - phys_block)
        return -1;
    if (!ext4_inode_has_extents(inode))
        ext4_extent_init_inode(inode);

retry:
    ext4_extent_header_t *root = (ext4_extent_header_t *)inode->i_block;
    if (root->eh_depth > 2 ||
        !ext4_extent_node_valid(root, sizeof(inode->i_block), root->eh_depth))
        return -1;

    if (root->eh_depth == 0) {
        int result = ext4_extent_insert_leaf_entry(
            root, (ext4_extent_t *)(root + 1), logical_block, phys_block, len);
        if (result != 1)
            return result;
        if (ext4_extent_grow_root(mnt, inode) != 0)
            return -1;
        if (inode_num)
            ext2_write_inode(mnt, inode_num, inode);
        goto retry;
    }

    if (root->eh_depth == 2) {
        /* Level 2: find intermediate index block */
        ext4_extent_idx_t *root_idxs = (ext4_extent_idx_t *)(root + 1);
        ext4_extent_idx_t *best_root = NULL;
        for (uint16_t i = 0; i < root->eh_entries; i++) {
            if (root_idxs[i].ei_block <= logical_block)
                best_root = &root_idxs[i];
        }
        if (!best_root)
            best_root = &root_idxs[0];
        uint64_t idx_phys = ext4_idx_get_pblock(best_root);
        if (!idx_phys || idx_phys > EXT4_MAX_PHYS_BLOCK)
            return -1;

        uint8_t *idx_buf = kmalloc(mnt->block_size);
        if (!idx_buf)
            return -1;
        if (ext2_read_block(mnt, idx_phys, idx_buf) != 0) {
            kfree(idx_buf);
            return -1;
        }

        ext4_extent_header_t *idx_hdr = (ext4_extent_header_t *)idx_buf;
        if (!ext4_extent_node_valid(idx_hdr, mnt->block_size, 1)) {
            kfree(idx_buf);
            return -1;
        }

        /* Level 1: find leaf block */
        ext4_extent_idx_t *mid_idxs = (ext4_extent_idx_t *)(idx_hdr + 1);
        ext4_extent_idx_t *best_mid = NULL;
        for (uint16_t i = 0; i < idx_hdr->eh_entries; i++) {
            if (mid_idxs[i].ei_block <= logical_block)
                best_mid = &mid_idxs[i];
        }
        if (!best_mid)
            best_mid = &mid_idxs[0];
        /* Out-of-order writes can extend the first child to the left.
         * Keep every ancestor's lower bound consistent with that child,
         * including when the insertion below splits a leaf or index. */
        bool lowered_mid = logical_block < best_mid->ei_block;
        if (lowered_mid)
            best_mid->ei_block = logical_block;
        if (logical_block < best_root->ei_block)
            best_root->ei_block = logical_block;
        uint64_t leaf_phys = ext4_idx_get_pblock(best_mid);
        if (!leaf_phys || leaf_phys > EXT4_MAX_PHYS_BLOCK) {
            kfree(idx_buf);
            return -1;
        }

        uint8_t *leaf_buf = kmalloc(mnt->block_size);
        if (!leaf_buf) {
            kfree(idx_buf);
            return -1;
        }
        if (ext2_read_block(mnt, leaf_phys, leaf_buf) != 0) {
            kfree(leaf_buf);
            kfree(idx_buf);
            return -1;
        }

        ext4_extent_header_t *leaf = (ext4_extent_header_t *)leaf_buf;
        if (!ext4_extent_node_valid(leaf, mnt->block_size, 0)) {
            kfree(leaf_buf);
            kfree(idx_buf);
            return -1;
        }

        int result = ext4_extent_insert_leaf_entry(
            leaf, (ext4_extent_t *)(leaf + 1), logical_block, phys_block, len);
        if (result == 0) {
            result = ext4_extent_write_node(mnt, leaf_phys, leaf_buf);
            if (result == 0 && lowered_mid)
                result = ext4_extent_write_node(mnt, idx_phys, idx_buf);
        } else if (result == 1) {
            /* Leaf is full. Split leaf into leaf and new_leaf */
            uint16_t total = leaf->eh_entries + 1;
            ext4_extent_t *all = kmalloc(total * sizeof(*all));
            if (!all) {
                kfree(leaf_buf);
                kfree(idx_buf);
                return -1;
            }
            ext4_extent_t *old = (ext4_extent_t *)(leaf + 1);
            uint16_t pos = 0;
            while (pos < leaf->eh_entries && old[pos].ee_block < logical_block)
                pos++;
            memcpy(all, old, pos * sizeof(*all));
            memset(&all[pos], 0, sizeof(*all));
            all[pos].ee_block = logical_block;
            all[pos].ee_len = len;
            ext4_extent_set_pblock(&all[pos], phys_block);
            memcpy(&all[pos + 1], &old[pos],
                   (leaf->eh_entries - pos) * sizeof(*all));

            uint64_t new_block = ext2_alloc_block_extent_hint(mnt, leaf_phys + 1);
            uint8_t *new_buf = new_block ? kcalloc(1, mnt->block_size) : NULL;
            if (!new_buf) {
                if (new_block) ext2_free_block(mnt, new_block);
                kfree(all);
                kfree(leaf_buf);
                kfree(idx_buf);
                return -1;
            }

            uint16_t left_count = total / 2;
            uint16_t right_count = total - left_count;
            leaf->eh_entries = left_count;
            memcpy(old, all, left_count * sizeof(*old));

            ext4_extent_header_t *new_hdr = (ext4_extent_header_t *)new_buf;
            new_hdr->eh_magic = EXT4_EXT_MAGIC;
            new_hdr->eh_entries = right_count;
            new_hdr->eh_max = ext4_extent_block_max(mnt);
            new_hdr->eh_depth = 0;
            new_hdr->eh_generation = leaf->eh_generation;
            memcpy(new_hdr + 1, &all[left_count], right_count * sizeof(*all));

            result = ext4_extent_write_node(mnt, leaf_phys, leaf);
            if (result == 0)
                result = ext4_extent_write_node(mnt, new_block, new_buf);

            if (result == 0) {
                result = ext4_extent_insert_index_entry(
                    idx_hdr, (ext4_extent_idx_t *)(idx_hdr + 1),
                    all[left_count].ee_block, new_block);
                if (result == 0) {
                    result = ext4_extent_write_node(mnt, idx_phys, idx_buf);
                } else if (result == 1) {
                    /* Intermediate index block is full. Split index block into root */
                    result = ext4_extent_split_index(
                        mnt, inode, idx_hdr, idx_phys,
                        all[left_count].ee_block, new_block);
                }
            }

            if (result == 0)
                inode->i_blocks += mnt->block_size / 512;
            else
                ext2_free_block(mnt, new_block);

            kfree(new_buf);
            kfree(all);
        }

        kfree(leaf_buf);
        kfree(idx_buf);
        return result;
    }

    ext4_extent_idx_t *idxs = (ext4_extent_idx_t *)(root + 1);
    ext4_extent_idx_t *best = NULL;
    for (uint16_t i = 0; i < root->eh_entries; i++) {
        if (idxs[i].ei_block <= logical_block)
            best = &idxs[i];
    }
    if (!best)
        best = &idxs[0];
    if (logical_block < best->ei_block)
        best->ei_block = logical_block;
    uint64_t leaf_phys = ext4_idx_get_pblock(best);
    if (!leaf_phys || leaf_phys > EXT4_MAX_PHYS_BLOCK) {
        return -1;
    }

    uint8_t *buf = kmalloc(mnt->block_size);
    if (!buf) {
        return -1;
    }
    if (ext2_read_block(mnt, leaf_phys, buf) != 0) {
        kfree(buf);
        return -1;
    }

    ext4_extent_header_t *leaf = (ext4_extent_header_t *)buf;
    if (leaf->eh_magic != EXT4_EXT_MAGIC || leaf->eh_depth != 0 ||
        leaf->eh_entries > leaf->eh_max ||
        leaf->eh_max > ext4_extent_block_max(mnt)) {
        kprintf("%s", ("[EXT4] invalid extent leaf block="));
        kprintf("%llu", (unsigned long long)(leaf_phys));
        kprintf("%s", (" magic="));
        kprintf("%llu", (unsigned long long)(leaf->eh_magic));
        kprintf("%s", (" - reinitializing corrupt leaf\n"));
        memset(buf, 0, mnt->block_size);
        leaf->eh_magic = EXT4_EXT_MAGIC;
        leaf->eh_entries = 0;
        leaf->eh_max = ext4_extent_block_max(mnt);
        leaf->eh_depth = 0;
        leaf->eh_generation = 0;
    }

    int result = ext4_extent_insert_leaf_entry(
        leaf, (ext4_extent_t *)(leaf + 1), logical_block, phys_block, len);
    if (result == 0)
        result = ext4_extent_write_node(mnt, leaf_phys, buf);
    else if (result == 1)
        result = ext4_extent_split_leaf(mnt, inode, leaf,
                                        leaf_phys, logical_block,
                                        phys_block, len);
    kfree(buf);
    return result;
}

uint64_t ext4_alloc_goal(ext2_mount_t *mnt, ext2_inode_t *inode,
                         uint32_t inode_num, uint32_t logical_block) {
    if (logical_block > 0) {
        bool unwritten;
        uint64_t prev = ext4_get_extent_state(mnt, inode, logical_block - 1,
                                              NULL, &unwritten);
        if (prev)
            return prev + 1;
    }
    if (!inode_num)
        return 0;
    uint64_t group = (inode_num - 1) / mnt->inodes_per_group;
    return group * mnt->sb.s_blocks_per_group + mnt->sb.s_first_data_block +
           ((inode_num % 64) * 64);
}
