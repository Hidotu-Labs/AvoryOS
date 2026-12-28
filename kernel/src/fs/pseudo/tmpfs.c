#include "tmpfs_internal.h"

#define PHYS_TO_VIRT(p) ((void *)((uint64_t)(p) + pmm_get_hhdm_offset()))

static void tmpfs_free_all_pages(tmpfs_file_t *file);

tmpfs_sb_t *tmpfs_sb_from_node(vfs_node_t *node) {
    if (!node || !node->device)
        return NULL;
    uint32_t type = node->flags & FS_TYPE_MASK;
    if (type == FS_FILE)
        return ((tmpfs_file_t *)node->device)->sb;
    if (type == FS_DIRECTORY)
        return ((tmpfs_dir_t *)node->device)->sb;
    if (type == FS_SYMLINK)
        return ((tmpfs_symlink_t *)node->device)->sb;
    return NULL;
}

static void tmpfs_payload_put(tmpfs_sb_t *sb) {
    if (__atomic_sub_fetch(&sb->payloads, 1, __ATOMIC_ACQ_REL) == 0 &&
        sb->private)
        kfree(sb);
}

static bool tmpfs_charge_bytes(tmpfs_sb_t *sb, uint64_t bytes) {
    spinlock_acquire(&sb->lock);
    if (sb->used_bytes + bytes > sb->max_bytes) {
        spinlock_release(&sb->lock);
        return false;
    }
    sb->used_bytes += bytes;
    spinlock_release(&sb->lock);
    return true;
}

static void tmpfs_uncharge_bytes(tmpfs_sb_t *sb, uint64_t bytes) {
    spinlock_acquire(&sb->lock);
    if (sb->used_bytes >= bytes)
        sb->used_bytes -= bytes;
    else
        sb->used_bytes = 0;
    spinlock_release(&sb->lock);
}

/* Caller holds file->lock, which every change to the tree is made under. */
static tmpfs_page_t *tmpfs_get_page(tmpfs_file_t *file, uint32_t page_index) {
    if (!file)
        return NULL;
    return (tmpfs_page_t *)rave_lookup_exclusive(&file->pages, page_index);
}

/* rave_for_each_range() visits leaves in ascending key order and stops
 * when the callback returns false, so recording the first value is "lowest
 * page index >= from".  The callback runs under the tree's own lock and must
 * not mutate the tree. */
struct tmpfs_first_page {
    tmpfs_page_t *page;
    uint64_t index;
};

static bool tmpfs_find_first_page(uint64_t index, void *value, void *context) {
    struct tmpfs_first_page *first = (struct tmpfs_first_page *)context;
    if (!first->page) {
        first->page = (tmpfs_page_t *)value;
        first->index = index;
    }
    return false;
}

/* Caller holds file->lock.  Unlinks the lowest-index page in [from, last]
 * from the tree and returns it; the frame is released by the caller outside
 * the lock. */
static tmpfs_page_t *tmpfs_take_page_locked(tmpfs_file_t *file, uint32_t from,
                                            uint32_t last) {
    struct tmpfs_first_page first = { NULL, 0 };
    rave_for_each_range(&file->pages, from, last,
                        tmpfs_find_first_page, &first);
    if (!first.page)
        return NULL;
    return (tmpfs_page_t *)rave_erase(&file->pages, first.index);
}

#define TMPFS_PAGE_BATCH 64

/* Remove up to `max` pages with index in [from, last] into out[], ascending.  Called with
 * file->lock held; frames are still owned by the caller. */
static uint32_t tmpfs_take_pages_locked(tmpfs_file_t *file, uint32_t from,
                                        uint32_t last,
                                        tmpfs_page_t **out, uint32_t max) {
    uint32_t n = 0;
    while (n < max) {
        tmpfs_page_t *p = tmpfs_take_page_locked(file, from, last);
        if (!p)
            break;
        out[n++] = p;
    }
    return n;
}

static uint64_t tmpfs_total_allocated_pages = 0;

uint64_t tmpfs_total_pages(void) {
    return __atomic_load_n(&tmpfs_total_allocated_pages, __ATOMIC_RELAXED);
}

static void tmpfs_release_pages(tmpfs_page_t **pages, uint32_t n) {
    if (n > 0)
        __atomic_sub_fetch(&tmpfs_total_allocated_pages, n, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < n; i++) {
        tmpfs_page_t *p = pages[i];
        if (p->phys && pmm_is_managed(p->phys))
            pmm_free_page((void *)p->phys);
        kfree(p);
    }
}

/* Release the filesystem-private payload of a node whose name is gone.
 * Called once, either directly from vfs_node_retire() when no reference is
 * left, or from vfs_close() when the last descriptor closes.  Freeing the
 * node here used to happen in tmpfs_unlink/rmdir even while an open
 * descriptor or mmap still pointed at it, which turned a normal
 * unlink-while-open into a use-after-free. */
void tmpfs_destroy_node(vfs_node_t *node) {
    if (!node || !node->device)
        return;

    tmpfs_sb_t *sb = tmpfs_sb_from_node(node);
    uint32_t type = node->flags & FS_TYPE_MASK;
    if (type == FS_FILE) {
        tmpfs_file_t *f = (tmpfs_file_t *)node->device;
        tmpfs_free_all_pages(f);
        kfree(f);
    } else if (type == FS_DIRECTORY) {
        tmpfs_dir_t *d = (tmpfs_dir_t *)node->device;
        tmpfs_child_t *c = d->di.children;
        while (c) {
            tmpfs_child_t *next = c->next;
            kfree(c);
            c = next;
        }
        vfs_dirindex_destroy(&d->di); /* bucket array; wrappers freed above */
        kfree(d);
    } else if (type == FS_SYMLINK) {
        kfree(node->device);
    }
    node->device = NULL;
    if (sb)
        tmpfs_payload_put(sb);
}

/* *@no_memory tells a shortage, where a retry can help, from a full
 * filesystem. */
static tmpfs_page_t *tmpfs_try_alloc_page(tmpfs_file_t *file,
                                          uint32_t page_index,
                                          bool *no_memory) {
    *no_memory = false;
    if (!file)
        return NULL;
    tmpfs_sb_t *sb = file->sb;

    spinlock_acquire(&file->lock);
    tmpfs_page_t *p = tmpfs_get_page(file, page_index);
    spinlock_release(&file->lock);
    if (p)
        return p;

    if (!tmpfs_charge_bytes(sb, PAGE_SIZE)) {
        kprintf("[TMPFS] charge_bytes failed idx=%u used=%llu max=%llu\n",
              page_index, (unsigned long long)(sb ? sb->used_bytes : 0),
              (unsigned long long)(sb ? sb->max_bytes : 0));
        return NULL;
    }

    void *frame = pmm_alloc_page();
    if (!frame) {
        *no_memory = true;
        tmpfs_uncharge_bytes(sb, PAGE_SIZE);
        return NULL;
    }
    memset(PHYS_TO_VIRT(frame), 0, PAGE_SIZE);

    tmpfs_page_t *np = kmalloc(sizeof(tmpfs_page_t));
    if (!np) {
        *no_memory = true;
        pmm_free_page(frame);
        tmpfs_uncharge_bytes(sb, PAGE_SIZE);
        return NULL;
    }
    np->page_index = page_index;
    np->phys       = (uint64_t)frame;

    spinlock_acquire(&file->lock);
    int ins_rc = rave_insert(&file->pages, page_index, np);
    if (ins_rc != 0) {
        /* Lost a race (another thread inserted the page first) or the tree
         * could not allocate a node: keep whichever page is already there. */
        tmpfs_page_t *existing = tmpfs_get_page(file, page_index);
        spinlock_release(&file->lock);
        *no_memory = !existing;
        pmm_free_page(frame);
        tmpfs_uncharge_bytes(sb, PAGE_SIZE);
        kfree(np);
        return existing;
    }
    file->num_pages++;
    __atomic_add_fetch(&tmpfs_total_allocated_pages, 1, __ATOMIC_RELAXED);
    spinlock_release(&file->lock);
    return np;
}

/* Free pages run out for a moment whenever programs allocate faster than the
 * background reclaim frees. That must not look like a full filesystem: programs
 * give up on "no space". Call without spinlocks held. */
static tmpfs_page_t *tmpfs_get_or_alloc_page(tmpfs_file_t *file,
                                             uint32_t page_index) {
    bool no_memory = true;
    for (int tries = 0; no_memory && tries < 16; tries++) {
        if (!vmm_make_room_for_page(tries > 0))
            break;
        tmpfs_page_t *p = tmpfs_try_alloc_page(file, page_index, &no_memory);
        if (p)
            return p;
    }
    if (no_memory) {
        static uint32_t failures;
        uint32_t n = __atomic_add_fetch(&failures, 1, __ATOMIC_RELAXED);
        if (n <= 8 || n % 1024 == 0)
            kprintf("[TMPFS] no memory for page %u (%u times)\n", page_index, n);
    }
    return NULL;
}

static void tmpfs_free_all_pages(tmpfs_file_t *file) {
    if (!file)
        return;
    tmpfs_sb_t *sb = file->sb;

    tmpfs_page_t *batch[TMPFS_PAGE_BATCH];
    uint64_t freed = 0;
    for (;;) {
        spinlock_acquire(&file->lock);
        uint32_t n = tmpfs_take_pages_locked(file, 0, UINT32_MAX, batch,
                                             TMPFS_PAGE_BATCH);
        if (n <= file->num_pages)
            file->num_pages -= n;
        else
            file->num_pages = 0;
        spinlock_release(&file->lock);

        if (!n)
            break;
        freed += n;
        tmpfs_release_pages(batch, n);
    }
    tmpfs_uncharge_bytes(sb, freed * PAGE_SIZE);
}

#define TMPFS_IO_BATCH 16u

struct tmpfs_pinned {
    uint32_t first;
    uint64_t phys[TMPFS_IO_BATCH];
};

static bool tmpfs_pin_one(uint64_t index, void *value, void *context) {
    struct tmpfs_pinned *pin = context;
    uint64_t phys = ((tmpfs_page_t *)value)->phys;
    pmm_incref((void *)phys);
    pin->phys[index - pin->first] = phys;
    return true;
}

/* Reference the frames of pages [first, first + count) in one lock hold, so
 * the copies run unlocked and a concurrent truncate cannot free them. Holes
 * are left as 0. */
static void tmpfs_pin_pages(tmpfs_file_t *file, uint32_t first, uint32_t count,
                            struct tmpfs_pinned *pin) {
    pin->first = first;
    memset(pin->phys, 0, count * sizeof(pin->phys[0]));
    spinlock_acquire(&file->lock);
    if (count == 1) {
        tmpfs_page_t *pg = tmpfs_get_page(file, first);
        if (pg)
            tmpfs_pin_one(first, pg, pin);
    } else {
        rave_for_each_range(&file->pages, first, (uint64_t)first + count - 1,
                            tmpfs_pin_one, pin);
    }
    spinlock_release(&file->lock);
}

static void tmpfs_unpin_pages(struct tmpfs_pinned *pin, uint32_t from,
                              uint32_t count) {
    for (uint32_t i = from; i < count; i++)
        if (pin->phys[i])
            pmm_free_page((void *)pin->phys[i]);
}

static uint32_t tmpfs_batch_pages(uint32_t offset, uint32_t left) {
    uint64_t span = (uint64_t)(offset % PAGE_SIZE) + left + PAGE_SIZE - 1;
    uint64_t pages = span / PAGE_SIZE;
    return pages > TMPFS_IO_BATCH ? TMPFS_IO_BATCH : (uint32_t)pages;
}

uint32_t tmpfs_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                            uint8_t *buffer) {
    if (!node || !node->device || !buffer)
        return 0;
    uint32_t length = node->length;
    if (offset >= length)
        return 0;
    if (size > length - offset)
        size = length - offset;
    if (size == 0)
        return 0;

    tmpfs_file_t *file = (tmpfs_file_t *)node->device;
    uint32_t      done = 0;
    bool to_user = is_user_ptr((uint64_t)buffer);

    while (done < size) {
        struct tmpfs_pinned pin;
        uint32_t count = tmpfs_batch_pages(offset + done, size - done);
        tmpfs_pin_pages(file, (offset + done) / PAGE_SIZE, count, &pin);

        for (uint32_t i = 0; i < count; i++) {
            uint32_t page_off = (offset + done) % PAGE_SIZE;
            uint32_t chunk    = PAGE_SIZE - page_off;
            if (chunk > size - done)
                chunk = size - done;

            const uint8_t *virt = pin.phys[i]
                ? (const uint8_t *)PHYS_TO_VIRT(pin.phys[i]) + page_off : NULL;
            unsigned long uncopied = 0;
            if (to_user)
                uncopied = virt ? copy_to_user(buffer + done, virt, chunk)
                                : clear_user(buffer + done, chunk);
            else if (virt)
                memcpy(buffer + done, virt, chunk);
            else
                memset(buffer + done, 0, chunk);
            done += chunk - (uint32_t)uncopied;
            if (uncopied) {
                tmpfs_unpin_pages(&pin, i, count);
                return done ? done : (uint32_t)-14;
            }
            if (pin.phys[i])
                pmm_free_page((void *)pin.phys[i]);
        }
    }
    return done;
}

uint32_t tmpfs_write(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer) {
    if (!node || !node->device || !buffer)
        return (uint32_t)-14;
    if (size == 0)
        return 0;

    tmpfs_file_t *file = (tmpfs_file_t *)node->device;
    bool from_user = is_user_ptr((uint64_t)buffer);
    uint32_t done = 0;
    uint32_t error = 0;

    while (done < size && !error) {
        struct tmpfs_pinned pin;
        uint32_t first = (offset + done) / PAGE_SIZE;
        uint32_t count = tmpfs_batch_pages(offset + done, size - done);
        tmpfs_pin_pages(file, first, count, &pin);

        for (uint32_t i = 0; i < count; i++) {
            uint32_t page_off = (offset + done) % PAGE_SIZE;
            uint32_t chunk    = PAGE_SIZE - page_off;
            if (chunk > size - done)
                chunk = size - done;

            /* A concurrent truncate may drop the new page before it is
             * pinned: allocate it again. */
            while (!pin.phys[i]) {
                if (!tmpfs_get_or_alloc_page(file, first + i))
                    break;
                struct tmpfs_pinned one;
                tmpfs_pin_pages(file, first + i, 1, &one);
                pin.phys[i] = one.phys[0];
            }
            if (!pin.phys[i]) {
                /* Quota or OOM: a partial write returns the short count, and
                 * the next call reports the errno. */
                error = (uint32_t)-28;
                tmpfs_unpin_pages(&pin, i, count);
                break;
            }

            uint8_t *virt = (uint8_t *)PHYS_TO_VIRT(pin.phys[i]) + page_off;
            unsigned long uncopied = 0;
            if (from_user)
                uncopied = copy_from_user_partial(virt, buffer + done, chunk);
            else
                memcpy(virt, buffer + done, chunk);
            done += chunk - (uint32_t)uncopied;
            if (uncopied) {
                error = (uint32_t)-14;
                tmpfs_unpin_pages(&pin, i, count);
                break;
            }
            pmm_free_page((void *)pin.phys[i]);
        }
    }

    if (!done)
        return error;
    if (offset + done > node->length)
        node->length = offset + done;
    return done;
}

/* read() and write() may hand the user's buffer straight to this file. A write
 * stays on the staged path while a private mapping holds cached copies, which
 * must receive exactly the bytes the file got. */
bool tmpfs_user_io(vfs_node_t *node, bool write) {
    vfs_node_t *backing = vfs_backing_node(node);
    if (!backing || backing->read != tmpfs_read || !backing->device ||
        backing->io64)
        return false;
    return !write || (backing->write == tmpfs_write && !node->pages.entries &&
                      !backing->pages.entries);
}

/* Pages removed per walk over the programs that may map them. */
#define TMPFS_DROP_BATCH 4096

/* Free pages [first, last] of a live file, also where programs map them: a
 * later access finds the hole, not the old page. */
static void tmpfs_drop_range(vfs_node_t *node, uint32_t first, uint32_t last) {
    tmpfs_file_t *file = (tmpfs_file_t *)node->device;
    tmpfs_page_t *few[TMPFS_PAGE_BATCH];
    tmpfs_page_t **batch = few;
    uint32_t cap = TMPFS_PAGE_BATCH;
    if (file->num_pages > TMPFS_PAGE_BATCH) {
        tmpfs_page_t **many = kmalloc(TMPFS_DROP_BATCH * sizeof(*many));
        if (many) {
            batch = many;
            cap = TMPFS_DROP_BATCH;
        }
    }

    bool more = true;
    while (more) {
        uint32_t n = 0;
        while (more && n < cap) {
            spinlock_acquire(&file->lock);
            uint32_t got = tmpfs_take_pages_locked(file, first, last, batch + n,
                                                   TMPFS_PAGE_BATCH);
            file->num_pages -= got <= file->num_pages ? got : file->num_pages;
            spinlock_release(&file->lock);
            n += got;
            /* Go on behind these: programs may already add new pages. */
            if (got)
                first = batch[n - 1]->page_index + 1;
            more = got == TMPFS_PAGE_BATCH && first && first <= last;
        }
        if (!n)
            break;
        vmm_unmap_shmem_pages(node, batch, n);
        tmpfs_release_pages(batch, n);
        tmpfs_uncharge_bytes(file->sb, (uint64_t)n * PAGE_SIZE);
    }
    if (batch != few)
        kfree(batch);
}

static void tmpfs_zero_part(tmpfs_file_t *file, uint32_t offset, uint32_t len) {
    if (!len)
        return;
    spinlock_acquire(&file->lock);
    tmpfs_page_t *pg = tmpfs_get_page(file, offset / PAGE_SIZE);
    if (pg)
        memset((uint8_t *)PHYS_TO_VIRT(pg->phys) + offset % PAGE_SIZE, 0, len);
    spinlock_release(&file->lock);
}

static void tmpfs_punch_hole(vfs_node_t *node, uint32_t offset, uint32_t end) {
    tmpfs_file_t *file = (tmpfs_file_t *)node->device;
    uint32_t first = offset / PAGE_SIZE + (offset % PAGE_SIZE != 0);
    uint32_t stop = end / PAGE_SIZE;
    if (first > stop) { /* inside one page */
        tmpfs_zero_part(file, offset, end - offset);
        return;
    }
    if (offset % PAGE_SIZE)
        tmpfs_zero_part(file, offset, PAGE_SIZE - offset % PAGE_SIZE);
    tmpfs_zero_part(file, stop * PAGE_SIZE, end % PAGE_SIZE);
    if (first < stop)
        tmpfs_drop_range(node, first, stop - 1);
}

int tmpfs_fallocate(vfs_node_t *node, int mode, uint32_t offset, uint32_t len) {
    if (!node || (node->flags & FS_TYPE_MASK) != FS_FILE || !node->device)
        return -1;

    if (len == 0)
        return 0;

    uint64_t needed64 = (uint64_t)offset + (uint64_t)len;
    if (needed64 > UINT32_MAX)
        return -1;
    uint32_t needed = (uint32_t)needed64;
    if (mode == (FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE)) {
        tmpfs_punch_hole(node, offset, needed);
        return 0;
    }
    if (mode & ~FALLOC_FL_KEEP_SIZE)
        return -95;

    tmpfs_file_t *file = (tmpfs_file_t *)node->device;

    /* fallocate reserves storage, unlike sparse ftruncate growth. */
    uint32_t first_page = offset / PAGE_SIZE;
    uint32_t last_page = (needed - 1) / PAGE_SIZE;
    for (uint32_t i = first_page; i <= last_page; i++)
        if (!tmpfs_get_or_alloc_page(file, i)) return -12;
    if (!(mode & 0x01) && needed > node->length)
        return tmpfs_truncate(node, needed);
    return 0;
}

/*
 * Shared mmap maps the tmpfs-owned frames directly. Private mappings use the
 * generic file page-cache path (mmap_shared_only below), which owns separate
 * cache frames and handles copy-on-write without freeing live tmpfs storage.
 *
 * Callers must supply a concrete address (sys_mmap resolves one and sets
 * MAP_FIXED before calling any node->mmap, and the mremap/grow paths do too).
 */
uint64_t tmpfs_mmap(vfs_node_t *node, uint64_t addr, uint64_t length,
                           uint64_t prot, uint64_t flags, uint64_t offset) {
    if (!node || (node->flags & FS_TYPE_MASK) != FS_FILE || !node->device)
        return (uint64_t)-1;
    if (((flags & 3) != MAP_SHARED &&
         !((flags & 3) == MAP_PRIVATE && !node->mmap_shared_only)) ||
        length == 0 || (offset & (PAGE_SIZE - 1)))
        return (uint64_t)-1;
    if (offset > UINT32_MAX || length > (UINT32_MAX & ~(uint64_t)(PAGE_SIZE-1)) - offset)
        return (uint64_t)-22;
    if (addr == 0 || !(flags & MAP_FIXED))
        return (uint64_t)-1;

    (void)prot;

    /* mmap never changes the file size, matching Linux shmem: pages wholly
     * past EOF fault with SIGBUS (tmpfs_fault_page), and a later ftruncate
     * growth becomes visible through the existing mapping. Growing i_size to
     * the page-rounded mapping end here made fstat() report a size the
     * creator never set; glycin then sized its frame from the inflated
     * st_size and panicked on a partial final row. */

    /* Reserve only the VMA. The fault path acquires individual storage pages,
     * so mmap itself does not require RAM for the entire requested interval. */
    return addr;
}

static bool tmpfs_is_storage_node(vfs_node_t *node) {
    return node && node->read == tmpfs_read && node->device;
}

bool tmpfs_is_shmem(vfs_node_t *node) {
    return tmpfs_is_storage_node(vfs_backing_node(node));
}

/* For page faults, which wait for memory themselves and have their own reserve:
 * *@no_memory says that the fault must wait and try again. */
uint64_t tmpfs_fault_page(vfs_node_t *node, uint64_t offset, bool *no_memory) {
    *no_memory = false;
    node = vfs_backing_node(node);
    if (!tmpfs_is_storage_node(node) || offset >= node->length || offset > UINT32_MAX)
        return 0;
    tmpfs_file_t *file = node->device;
    uint32_t index = offset / PAGE_SIZE;
    if (!tmpfs_try_alloc_page(file, index, no_memory)) return 0;
    /* Truncate may have removed the new page before we reacquire the lock. */
    spinlock_acquire(&file->lock);
    tmpfs_page_t *page = tmpfs_get_page(file, index);
    uint64_t phys = page && offset < node->length ? page->phys : 0;
    if (phys) pmm_incref((void *)phys);
    spinlock_release(&file->lock);
    return phys;
}

bool tmpfs_page_is_current(vfs_node_t *node, uint64_t offset, uint64_t phys) {
    node = vfs_backing_node(node);
    if (!tmpfs_is_storage_node(node))
        return false;
    tmpfs_file_t *file = node->device;
    spinlock_acquire(&file->lock);
    tmpfs_page_t *page = tmpfs_get_page(file, (uint32_t)(offset / PAGE_SIZE));
    bool current = page && page->phys == phys;
    spinlock_release(&file->lock);
    return current;
}

int tmpfs_truncate(vfs_node_t *node, uint32_t new_len) {
    if (!node || (node->flags & FS_TYPE_MASK) != FS_FILE || !node->device)
        return -1;

    tmpfs_file_t *file = (tmpfs_file_t *)node->device;
    uint32_t old_len = node->length;

    if (new_len > old_len) {
        /* Growing the logical file creates holes. Allocate individual frames
         * on writes/mapping, rather than exhausting RAM during ftruncate. */
        if (old_len % PAGE_SIZE)
            tmpfs_zero_part(file, old_len, PAGE_SIZE - old_len % PAGE_SIZE);
        node->length = new_len;
        return 0;
    }

    /* The new size first, so that no access adds pages behind it again. */
    node->length = new_len;
    uint32_t first_free = new_len / PAGE_SIZE + (new_len % PAGE_SIZE != 0);
    tmpfs_drop_range(node, first_free, UINT32_MAX);
    if (new_len % PAGE_SIZE)
        tmpfs_zero_part(file, new_len, PAGE_SIZE - new_len % PAGE_SIZE);
    return 0;
}
