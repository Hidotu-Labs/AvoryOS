#include "drivers/storage/ramdisk.h"
#include "apic/lapic_timer.h"
#include "drivers/storage/block.h"
#include "console/klog.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include "mm/zram/lz4.h"
#include "lib/string.h"
#include "hal/hal.h"

#define LZ4_FRAME_MAGIC 0x184D2204U

/* Per-chunk decode state.  Only the reader that wins the EMPTY -> BUSY
 * transition decodes a chunk; every other reader waits for READY or FAILED. */
#define CHUNK_EMPTY  0  /* not decoded yet; the next read decodes it */
#define CHUNK_BUSY   1  /* one reader is decoding it */
#define CHUNK_READY  2  /* chunks[idx] holds the decoded bytes */
#define CHUNK_FAILED 3  /* the LZ4 block is corrupt; reads of it fail */

/* A chunk that was ever written has no other copy and must stay resident.
 * Clean chunks are a pure cache of the compressed frame: they are dropped
 * under pressure (and above clean_cap) and decoded again on the next read.
 * Without this, copying the live root (the installer) decoded the entire
 * image into RAM on top of the compressed frame and exhausted memory; the
 * journal owner then spun in reclaim that could free nothing. */
#define CHUNK_F_DIRTY 0x01
#define CHUNK_F_REF   0x02

#define RAMDISK_CLEAN_CAP_MIN (64ULL << 20)
#define RAMDISK_CLEAN_CAP_MAX (512ULL << 20)

#define RAMDISK_VMAP_BASE 0xFFFFC00000000000ULL
#define RAMDISK_VMAP_END  0xFFFFE00000000000ULL

static struct ramdisk *g_ramdisk;

/* One independent LZ4 block of the frame.  Blocks can decode in any order. */
struct lz4_block {
    uint64_t src_off;   /* payload offset within the frame */
    uint32_t len;       /* payload bytes, compressed or raw */
    uint32_t out_len;   /* bytes this block decodes to */
    bool     raw;
};

/* One ramdisk instance.  A flat image (lz4_src == NULL) is read in place.  An
 * LZ4 image keeps its compressed frame resident and decodes each block into a
 * chunk the first time something reads it. */
struct ramdisk {
    uint8_t *base;            // flat HHDM address, when not LZ4-backed
    const uint8_t *lz4_src;   // compressed frame, kept resident
    struct lz4_block *blocks; // one per chunk, from the boot-time header scan
    uint8_t **chunks;         // decoded chunk pointers, valid once READY
    uint8_t *state;           // CHUNK_* per chunk, accessed atomically
    uint32_t *users;          // readers/writers currently copying a chunk
    uint8_t *flags;           // CHUNK_F_* per chunk, accessed atomically
    uint64_t clean_bytes;     // decoded chunks that eviction may drop
    uint64_t clean_cap;       // keep at most this much clean data decoded
    uint32_t hand;            // eviction clock hand (under `evicting`)
    uint32_t evicting;        // one evictor at a time
    uint32_t chunk_size;      // bytes per chunk (LZ4 block max size)
    uint32_t num_chunks;
    uint64_t size_bytes;      // total uncompressed byte size of the image
    uint64_t hhdm;
};

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_le64(const uint8_t *p)
{
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

/* Decode one block into `dst` (chunk_size bytes, allocated by the caller
 * before it claimed the chunk).  Returns 0 on success or -2 when the block
 * data is corrupt (permanent).  Nothing here allocates: a reclaim pass
 * entered from an allocation could otherwise read this same chunk back while
 * it is BUSY and spin on itself forever. */
static int ramdisk_decode_chunk(struct ramdisk *rd, uint32_t idx, uint8_t *dst)
{
    const struct lz4_block *b = &rd->blocks[idx];
    if (b->raw) {
        memcpy(dst, rd->lz4_src + b->src_off, b->len);
    } else {
        size_t out_len = 0;
        if (zram_lz4_decompress_partial(rd->lz4_src + b->src_off, b->len, dst,
                                        b->out_len, &out_len) != 0 ||
            out_len != b->out_len)
            return -2;
    }
    return 0;
}

static bool ramdisk_can_free_now(const void *p)
{
    /* vfree may need a TLB shootdown; never start one with IRQs masked. */
    uint64_t a = (uint64_t)(uintptr_t)p;
    return a < RAMDISK_VMAP_BASE || a >= RAMDISK_VMAP_END || hal_irq_enabled();
}

/* Drop up to `want` bytes of clean, unpinned decoded chunks.  Lock-free and
 * allocation-free, so it is safe from OOM reclaim inside any allocation.
 * Never waits on a BUSY chunk. */
static uint64_t ramdisk_evict(struct ramdisk *rd, uint64_t want)
{
    if (!rd || !rd->lz4_src || !want ||
        __atomic_exchange_n(&rd->evicting, 1, __ATOMIC_ACQUIRE))
        return 0;
    uint64_t freed = 0;
    uint32_t n = rd->num_chunks;
    for (uint64_t scanned = 0; scanned < 2ULL * n && freed < want; scanned++) {
        uint32_t idx = rd->hand++ % n;
        if (__atomic_load_n(&rd->state[idx], __ATOMIC_ACQUIRE) != CHUNK_READY)
            continue;
        uint8_t f = __atomic_load_n(&rd->flags[idx], __ATOMIC_ACQUIRE);
        if (f & CHUNK_F_DIRTY)
            continue;
        if (f & CHUNK_F_REF) { /* second chance for recently used chunks */
            __atomic_fetch_and(&rd->flags[idx], (uint8_t)~CHUNK_F_REF,
                               __ATOMIC_RELAXED);
            continue;
        }
        if (__atomic_load_n(&rd->users[idx], __ATOMIC_SEQ_CST))
            continue;
        if (!ramdisk_can_free_now(rd->chunks[idx]))
            continue;
        uint8_t expected = CHUNK_READY;
        if (!__atomic_compare_exchange_n(&rd->state[idx], &expected, CHUNK_BUSY,
                                         false, __ATOMIC_SEQ_CST,
                                         __ATOMIC_RELAXED))
            continue;
        /* Pairs with the pin in ramdisk_chunk_get(): a user that raced in
         * before the claim is visible here; one after it sees BUSY. */
        if (__atomic_load_n(&rd->users[idx], __ATOMIC_SEQ_CST) ||
            (__atomic_load_n(&rd->flags[idx], __ATOMIC_SEQ_CST) &
             CHUNK_F_DIRTY)) {
            __atomic_store_n(&rd->state[idx], CHUNK_READY, __ATOMIC_RELEASE);
            continue;
        }
        uint8_t *p = rd->chunks[idx];
        rd->chunks[idx] = NULL;
        __atomic_store_n(&rd->state[idx], CHUNK_EMPTY, __ATOMIC_RELEASE);
        __atomic_sub_fetch(&rd->clean_bytes, rd->chunk_size, __ATOMIC_RELAXED);
        kfree(p);
        freed += rd->chunk_size;
    }
    __atomic_store_n(&rd->evicting, 0, __ATOMIC_RELEASE);
    return freed;
}

/* Reclaim hook (heap OOM, kswapd): returns pages released. */
size_t ramdisk_reclaim_pages(size_t target_pages)
{
    struct ramdisk *rd = __atomic_load_n(&g_ramdisk, __ATOMIC_ACQUIRE);
    if (!rd || !target_pages)
        return 0;
    uint64_t want = (uint64_t)target_pages * PAGE_SIZE;
    if (want / PAGE_SIZE != target_pages)
        want = UINT64_MAX;
    return (size_t)(ramdisk_evict(rd, want) / PAGE_SIZE);
}

/* Return the decoded chunk pinned against eviction, decoding it on first use
 * (or after it was evicted).  NULL means the chunk cannot be read right now
 * (corrupt, or out of memory for a moment).  Pair with ramdisk_chunk_put(). */
static uint8_t *ramdisk_chunk_get(struct ramdisk *rd, uint32_t idx)
{
    for (;;) {
        __atomic_add_fetch(&rd->users[idx], 1, __ATOMIC_SEQ_CST);
        uint8_t st = __atomic_load_n(&rd->state[idx], __ATOMIC_SEQ_CST);
        if (st == CHUNK_READY) {
            if (!(__atomic_load_n(&rd->flags[idx], __ATOMIC_RELAXED) &
                  CHUNK_F_REF))
                __atomic_fetch_or(&rd->flags[idx], CHUNK_F_REF,
                                  __ATOMIC_RELAXED);
            return __atomic_load_n(&rd->chunks[idx], __ATOMIC_ACQUIRE);
        }
        __atomic_sub_fetch(&rd->users[idx], 1, __ATOMIC_RELEASE);
        if (st == CHUNK_FAILED)
            return NULL;
        if (st == CHUNK_BUSY) {
            /* Another reader is decoding this block (a few ms) or an evictor
             * is dropping it.  Spin rather than yield: this path can run
             * with a lock held. */
            hal_cpu_relax();
            continue;
        }

        /* Make room first, then allocate before claiming, so any reclaim the
         * allocation triggers never sees this chunk BUSY on our behalf. */
        uint64_t clean = __atomic_load_n(&rd->clean_bytes, __ATOMIC_RELAXED);
        if (clean + rd->chunk_size > rd->clean_cap)
            ramdisk_evict(rd, clean + rd->chunk_size - rd->clean_cap);
        /* A 4 MiB physically contiguous run is much harder to find after
         * boot than during it, and the decoder only needs virtual
         * addresses. */
        uint8_t *dst = kmalloc_fallback(rd->chunk_size);
        if (!dst) {
            ramdisk_evict(rd, (uint64_t)rd->chunk_size * 4);
            dst = kmalloc_fallback(rd->chunk_size);
            if (!dst)
                return NULL;
        }

        uint8_t expected = CHUNK_EMPTY;
        if (!__atomic_compare_exchange_n(&rd->state[idx], &expected, CHUNK_BUSY,
                                         false, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE)) {
            kfree(dst);
            continue;
        }

        int rc = ramdisk_decode_chunk(rd, idx, dst);
        if (rc == 0) {
            __atomic_store_n(&rd->chunks[idx], dst, __ATOMIC_RELEASE);
            __atomic_add_fetch(&rd->clean_bytes, rd->chunk_size,
                               __ATOMIC_RELAXED);
            __atomic_store_n(&rd->state[idx], CHUNK_READY, __ATOMIC_RELEASE);
            continue; /* pin it through the normal path */
        }
        kfree(dst);
        kprintf("[RAMDISK] LZ4 block ");
        kprintf("%llu", (unsigned long long)idx);
        kprintf("%s", (" is corrupt; reads of it fail\n"));
        __atomic_store_n(&rd->state[idx], CHUNK_FAILED, __ATOMIC_RELEASE);
        return NULL;
    }
}

static void ramdisk_chunk_put(struct ramdisk *rd, uint32_t idx)
{
    __atomic_sub_fetch(&rd->users[idx], 1, __ATOMIC_RELEASE);
}

static int ramdisk_rw(struct ramdisk *rd, uint64_t offset, uint64_t len,
                      void *buf, bool write)
{
    if (!rd->lz4_src) {
        if (write)
            memcpy(rd->base + offset, buf, len);
        else
            memcpy(buf, rd->base + offset, len);
        return 0;
    }

    uint8_t *ubuf = (uint8_t *)buf;
    uint64_t off = offset;
    uint64_t rem = len;
    while (rem > 0) {
        uint32_t idx = (uint32_t)(off / rd->chunk_size);
        uint32_t in_chunk = (uint32_t)(off % rd->chunk_size);
        uint32_t room = rd->chunk_size - in_chunk;
        size_t chunk_len = rem < room ? (size_t)rem : (size_t)room;
        if (idx >= rd->num_chunks)
            return -1;
        const struct lz4_block *block = &rd->blocks[idx];
        if (!write && block->raw &&
            __atomic_load_n(&rd->state[idx], __ATOMIC_ACQUIRE) == CHUNK_EMPTY) {
            /* A raw LZ4 block already contains the requested bytes. An
             * EMPTY observation orders this read before a racing write:
             * writers first materialize a private chunk, and dirty chunks
             * never return to EMPTY. The boot image itself is immutable. */
            memcpy(ubuf, rd->lz4_src + block->src_off + in_chunk, chunk_len);
            ubuf += chunk_len;
            off += chunk_len;
            rem -= chunk_len;
            continue;
        }
        uint8_t *chunk = ramdisk_chunk_get(rd, idx);
        if (!chunk)
            return -1;
        if (write) {
            /* Mark dirty while pinned, before the data changes: the chunk
             * then never returns to EMPTY, since it has no other copy. */
            uint8_t old = __atomic_fetch_or(&rd->flags[idx], CHUNK_F_DIRTY,
                                            __ATOMIC_SEQ_CST);
            if (!(old & CHUNK_F_DIRTY))
                __atomic_sub_fetch(&rd->clean_bytes, rd->chunk_size,
                                   __ATOMIC_RELAXED);
            memcpy(chunk + in_chunk, ubuf, chunk_len);
        } else {
            memcpy(ubuf, chunk + in_chunk, chunk_len);
        }
        ramdisk_chunk_put(rd, idx);
        ubuf += chunk_len;
        off += chunk_len;
        rem -= chunk_len;
    }
    return 0;
}

static int ramdisk_read(struct block_device *dev, uint64_t lba,
                        uint32_t count, void *buf)
{
    struct ramdisk *rd = (struct ramdisk *)dev->driver_data;
    uint64_t offset = lba * BLOCK_SECTOR_SIZE;
    uint64_t len    = (uint64_t)count * BLOCK_SECTOR_SIZE;

    if (offset >= rd->size_bytes)
        return -1;
    if (len > rd->size_bytes - offset)
        len = rd->size_bytes - offset;

    if (ramdisk_rw(rd, offset, len, buf, false) != 0)
        return -1;
    block_stat_read(dev, (uint32_t)(len / BLOCK_SECTOR_SIZE));
    return 0;
}

static int ramdisk_write(struct block_device *dev, uint64_t lba,
                         uint32_t count, const void *buf)
{
    struct ramdisk *rd = (struct ramdisk *)dev->driver_data;
    uint64_t offset = lba * BLOCK_SECTOR_SIZE;
    uint64_t len    = (uint64_t)count * BLOCK_SECTOR_SIZE;

    if (offset >= rd->size_bytes)
        return -1;
    if (len > rd->size_bytes - offset)
        len = rd->size_bytes - offset;

    if (ramdisk_rw(rd, offset, len, (void *)buf, true) != 0)
        return -1;
    block_stat_write(dev, (uint32_t)(len / BLOCK_SECTOR_SIZE));
    return 0;
}

/* Parse the LZ4 frame and record every block; decode nothing.  Returns 1 when
 * src is an LZ4 frame that was indexed, 0 when it is not an LZ4 frame, or -1
 * on malformed data or out of memory.  The frame must stay mapped, because
 * reads decode from it on demand. */
static int ramdisk_index_lz4(struct ramdisk *rd, const uint8_t *src,
                             uint64_t src_size, uint64_t hhdm)
{
    if (src_size < 15 || rd_le32(src) != LZ4_FRAME_MAGIC)
        return 0;

    uint8_t flg = src[4];
    uint8_t bd  = src[5];
    if (((flg >> 6) & 3U) != 1U || !(flg & 0x20U) || !(flg & 0x08U)) {
        kprintf("%s", ("[RAMDISK] Unsupported LZ4 frame flags\n"));
        return -1;
    }

    uint32_t block_max_size = 0;
    switch ((bd >> 4) & 7U) {
    case 4: block_max_size = 65536U; break;
    case 5: block_max_size = 262144U; break;
    case 6: block_max_size = 1048576U; break;
    case 7: block_max_size = 4194304U; break;
    default:
        kprintf("%s", ("[RAMDISK] Unsupported LZ4 block size\n"));
        return -1;
    }

    uint64_t content_size = rd_le64(src + 6);
    if (content_size == 0 || (block_max_size % PAGE_SIZE) != 0) {
        kprintf("%s", ("[RAMDISK] Invalid LZ4 content/block size\n"));
        return -1;
    }

    uint64_t pos = 14;
    if (flg & 0x01U) { /* DictID */
        if (pos + 4 > src_size)
            return -1;
        pos += 4;
    }
    if (pos + 1 > src_size)
        return -1;
    pos += 1; /* Header Checksum */

    uint64_t chunks_u64 = (content_size + block_max_size - 1) / block_max_size;
    if (chunks_u64 > 0xFFFFFFFFULL)
        return -1;
    uint32_t num_chunks = (uint32_t)chunks_u64;

    /* Every block but the last decodes to exactly block_max_size bytes, and a
     * raw block carries its bytes verbatim, so each block's output size is
     * known from its header alone. */
    struct lz4_block *blocks = kmalloc_fallback((size_t)num_chunks * sizeof(*blocks));
    if (!blocks) {
        kprintf("%s", ("[RAMDISK] Out of memory for LZ4 block table\n"));
        return -1;
    }
    uint32_t blk_count = 0;
    uint64_t total_out = 0;

    for (;;) {
        if (pos + 4 > src_size)
            goto fail_blocks;
        uint32_t blk_hdr = rd_le32(src + pos);
        pos += 4;
        if (blk_hdr == 0)
            break;
        if (blk_count >= num_chunks)
            goto fail_blocks;

        uint64_t rem_out = content_size - total_out;
        uint32_t expected = rem_out < block_max_size ? (uint32_t)rem_out
                                                     : block_max_size;
        struct lz4_block *b = &blocks[blk_count];
        b->raw = (blk_hdr & 0x80000000U) != 0;
        b->len = blk_hdr & 0x7FFFFFFFU;
        if (b->len == 0 || b->len > src_size - pos)
            goto fail_blocks;
        if (b->raw && b->len != expected)
            goto fail_blocks;
        b->src_off = pos;
        b->out_len = expected;
        pos += b->len;

        if (flg & 0x10U) { /* Block Checksum */
            if (pos + 4 > src_size)
                goto fail_blocks;
            pos += 4;
        }

        total_out += expected;
        blk_count++;
    }

    if (total_out != content_size || blk_count != num_chunks)
        goto fail_blocks;

    /* Tables for ~50k blocks of a full image are over 1 MiB: use the fallback
     * allocator so they do not need a contiguous run. */
    uint8_t **chunks = kmalloc_fallback((size_t)num_chunks * sizeof(uint8_t *));
    uint8_t *state   = kmalloc_fallback(num_chunks);
    uint32_t *users  = kmalloc_fallback((size_t)num_chunks * sizeof(uint32_t));
    uint8_t *flags   = kmalloc_fallback(num_chunks);
    if (!chunks || !state || !users || !flags) {
        kfree(chunks);
        kfree(state);
        kfree(users);
        kfree(flags);
        kprintf("%s", ("[RAMDISK] Out of memory for LZ4 chunk table\n"));
        goto fail_blocks;
    }
    memset(chunks, 0, (size_t)num_chunks * sizeof(uint8_t *));
    memset(state, CHUNK_EMPTY, num_chunks);
    memset(users, 0, (size_t)num_chunks * sizeof(uint32_t));
    memset(flags, 0, num_chunks);

    uint64_t cap = pmm_get_total_memory() / 8;
    if (cap < RAMDISK_CLEAN_CAP_MIN)
        cap = RAMDISK_CLEAN_CAP_MIN;
    if (cap > RAMDISK_CLEAN_CAP_MAX)
        cap = RAMDISK_CLEAN_CAP_MAX;
    if (cap < 4ULL * block_max_size)
        cap = 4ULL * block_max_size;

    rd->base       = NULL;
    rd->lz4_src    = src;
    rd->blocks     = blocks;
    rd->chunks     = chunks;
    rd->state      = state;
    rd->users      = users;
    rd->flags      = flags;
    rd->clean_bytes = 0;
    rd->clean_cap  = cap;
    rd->chunk_size = block_max_size;
    rd->num_chunks = num_chunks;
    rd->size_bytes = content_size;
    rd->hhdm       = hhdm;
    return 1;

fail_blocks:
    kfree(blocks);
    kprintf("%s", ("[RAMDISK] LZ4 index failed\n"));
    return -1;
}

/* Free a ramdisk and any chunks decoded so far.  Works on a flat ramdisk too,
 * whose table pointers are NULL. */
static void ramdisk_destroy(struct ramdisk *rd)
{
    if (rd->chunks) {
        for (uint32_t j = 0; j < rd->num_chunks; j++)
            kfree(rd->chunks[j]);
    }
    kfree(rd->chunks);
    kfree(rd->state);
    kfree(rd->users);
    kfree(rd->flags);
    kfree(rd->blocks);
    kfree(rd);
}

void ramdisk_init(struct limine_module_response *modules)
{
    if (!modules || modules->module_count == 0) {
        kprintf("%s", ("[RAMDISK] No Limine modules provided.\n"));
        return;
    }

    uint64_t hhdm = pmm_get_hhdm_offset();

    for (uint64_t i = 0; i < modules->module_count; i++) {
        struct limine_file *f = modules->modules[i];
        if (!f)
            continue;

        // Match the module by its path suffix "disk.img"
        const char *path = f->path ? f->path : "";
        uint64_t plen = strlen(path);
        const char *needle = "disk.img";
        uint64_t nlen = strlen(needle);
        int match = 0;
        if (plen >= nlen) {
            const char *tail = path + plen - nlen;
            if (strcmp(tail, needle) == 0)
                match = 1;
        }
        if (!match)
            continue;

        uint8_t *src_virt = (uint64_t)f->address >= 0xFFFF800000000000ULL
                                ? (uint8_t *)f->address
                                : (uint8_t *)((uint64_t)f->address + hhdm);
        uint64_t src_phys = (uint64_t)src_virt - hhdm;
        uint64_t size     = f->size;

        kprintf("%s", ("[RAMDISK] Found module: "));
        kprintf("%s", (path));
        kprintf("%s", (" phys="));
        kprintf("0x%016llX", (unsigned long long)(src_phys));
        kprintf("%s", (" size="));
        kprintf("%llu", (unsigned long long)(size / 1024 / 1024));
        kprintf("%s", (" MiB\n"));

        struct ramdisk *rd = kmalloc(sizeof(struct ramdisk));
        if (!rd) {
            kprintf("%s", ("[RAMDISK] Out of memory.\n"));
            return;
        }
        memset(rd, 0, sizeof(*rd));

        uint64_t t0 = lapic_timer_get_ms();
        int lz4_rc = ramdisk_index_lz4(rd, src_virt, size, hhdm);
        if (lz4_rc < 0) {
            kfree(rd);
            return;
        }
        if (lz4_rc == 1) {
            /* The frame is not reclaimed: lazy reads decode from it for the
             * life of the system, so its pages stay in use. */
            uint64_t elapsed = lapic_timer_get_ms() - t0;
            kprintf("%s", ("[RAMDISK] Lazy LZ4 disk.img: "));
            kprintf("%llu", (unsigned long long)(size / 1024 / 1024));
            kprintf("%s", (" MiB compressed -> "));
            kprintf("%llu", (unsigned long long)(rd->size_bytes / 1024 / 1024));
            kprintf("%s", (" MiB, "));
            kprintf("%llu", (unsigned long long)(rd->num_chunks));
            kprintf("%s", (" blocks indexed in "));
            kprintf("%llu", (unsigned long long)(elapsed));
            kprintf("%s", (" ms, decoded on first read, clean cache cap "));
            kprintf("%llu", (unsigned long long)(rd->clean_cap >> 20));
            kprintf("%s", (" MiB\n"));
        } else {
            rd->base       = src_virt;
            rd->size_bytes = size;
        }

        struct block_device *bdev = kmalloc(sizeof(struct block_device));
        if (!bdev) {
            ramdisk_destroy(rd);
            kprintf("%s", ("[RAMDISK] Out of memory.\n"));
            return;
        }
        memset(bdev, 0, sizeof(struct block_device));

        strncpy(bdev->name, "ram0", 15);
        bdev->sector_size    = BLOCK_SECTOR_SIZE;
        bdev->total_sectors  = rd->size_bytes / BLOCK_SECTOR_SIZE;
        bdev->read_sectors   = ramdisk_read;
        bdev->write_sectors  = ramdisk_write;
        bdev->driver_data    = rd;

        block_register(bdev);
        __atomic_store_n(&g_ramdisk, rd, __ATOMIC_RELEASE);

        kprintf("%s", ("[RAMDISK] Registered block device 'ram0' ("));
        kprintf("%llu", (unsigned long long)(bdev->total_sectors));
        kprintf("%s", (" sectors)\n"));
        return; // only one ramdisk needed
    }

    kprintf("%s", ("[RAMDISK] No 'disk.img' module found.\n"));
}
