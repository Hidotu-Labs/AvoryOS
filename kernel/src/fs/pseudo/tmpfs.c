#include <ascension/fs/tmpfs.h>
#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/cgroupfs.h>
#include <ascension/fs/vfs.h>
#include "console/klog.h"
#include "lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vma.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include "arch/uaccess.h"

#define PHYS_TO_VIRT(p) ((void *)((uint64_t)(p) + pmm_get_hhdm_offset()))
#define PAGE_SIZE 4096

static uint32_t tmpfs_next_inode = 1;

static void tmpfs_destroy_node(vfs_node_t *node);
static void tmpfs_free_all_pages(tmpfs_file_t *file);

static tmpfs_sb_t *tmpfs_sb_from_node(vfs_node_t *node) {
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

static tmpfs_page_t *tmpfs_get_page(tmpfs_file_t *file, uint32_t page_index) {
    if (!file)
        return NULL;
    return (tmpfs_page_t *)rave_lookup(&file->pages, page_index);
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

/* Caller holds file->lock.  Unlinks the lowest-index page at or after `from`
 * from the tree and returns it; the frame is released by the caller outside
 * the lock. */
static tmpfs_page_t *tmpfs_take_page_locked(tmpfs_file_t *file, uint32_t from) {
    struct tmpfs_first_page first = { NULL, 0 };
    rave_for_each_range(&file->pages, from, UINT32_MAX,
                        tmpfs_find_first_page, &first);
    if (!first.page)
        return NULL;
    return (tmpfs_page_t *)rave_erase(&file->pages, first.index);
}

#define TMPFS_PAGE_BATCH 64

/* Remove up to `max` pages with index >= from into out[].  Called with
 * file->lock held; frames are still owned by the caller. */
static uint32_t tmpfs_take_pages_locked(tmpfs_file_t *file, uint32_t from,
                                        tmpfs_page_t **out, uint32_t max) {
    uint32_t n = 0;
    while (n < max) {
        tmpfs_page_t *p = tmpfs_take_page_locked(file, from);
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
static void tmpfs_destroy_node(vfs_node_t *node) {
    if (!node || !node->device)
        return;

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
}

static tmpfs_page_t *tmpfs_get_or_alloc_page(tmpfs_file_t *file,
                                               uint32_t page_index) {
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
        kprintf("[TMPFS] pmm_alloc_page failed idx=%u\n", page_index);
        tmpfs_uncharge_bytes(sb, PAGE_SIZE);
        return NULL;
    }
    memset(PHYS_TO_VIRT(frame), 0, PAGE_SIZE);

    tmpfs_page_t *np = kmalloc(sizeof(tmpfs_page_t));
    if (!np) {
        kprintf("[TMPFS] kmalloc failed idx=%u\n", page_index);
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
        if (!existing)
            kprintf("[TMPFS] rave_insert failed idx=%u rc=%d\n", page_index, ins_rc);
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

static void tmpfs_free_all_pages(tmpfs_file_t *file) {
    if (!file)
        return;
    tmpfs_sb_t *sb = file->sb;

    tmpfs_page_t *batch[TMPFS_PAGE_BATCH];
    uint64_t freed = 0;
    for (;;) {
        spinlock_acquire(&file->lock);
        uint32_t n = tmpfs_take_pages_locked(file, 0, batch, TMPFS_PAGE_BATCH);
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

static uint32_t tmpfs_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                            uint8_t *buffer) {
    if (!node || !node->device || !buffer)
        return 0;
    if (offset >= node->length)
        return 0;
    if (offset + size > node->length)
        size = node->length - offset;
    if (size == 0)
        return 0;

    tmpfs_file_t *file = (tmpfs_file_t *)node->device;
    uint32_t      done = 0;
    /* Hoisted: user-ness of the destination never changes mid-call, and the
     * frame is pinned with an extra pmm ref under the lock so the copy below
     * runs without holding file->lock (a spinlock with IRQs masked must never
     * cover a 4K copy, let alone a faulting copy_to_user). */
    bool to_user = is_user_ptr((uint64_t)buffer);

    while (done < size) {
        uint32_t page_index = (offset + done) / PAGE_SIZE;
        uint32_t page_off   = (offset + done) % PAGE_SIZE;
        uint32_t chunk      = PAGE_SIZE - page_off;
        if (chunk > size - done)
            chunk = size - done;

        uint64_t phys = 0;
        bool have = false;
        spinlock_acquire(&file->lock);
        tmpfs_page_t *pg = tmpfs_get_page(file, page_index);
        if (pg) {
            phys = pg->phys;
            have = true;
            pmm_incref((void *)phys);
        }
        spinlock_release(&file->lock);

        if (!have) {
            if (to_user)
                clear_user(buffer + done, chunk);
            else
                memset(buffer + done, 0, chunk);
        } else {
            uint8_t *virt = (uint8_t *)PHYS_TO_VIRT(phys) + page_off;
            if (to_user) {
                unsigned long uncopied = copy_to_user(buffer + done, virt, chunk);
                pmm_free_page((void *)phys);
                if (uncopied > 0) {
                    done += (chunk - (uint32_t)uncopied);
                    break;
                }
            } else {
                memcpy(buffer + done, virt, chunk);
                pmm_free_page((void *)phys);
            }
        }
        done += chunk;
    }
    return done;
}

static uint32_t tmpfs_write(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer) {
    if (!node || !node->device || !buffer)
        return (uint32_t)-14;
    if (size == 0)
        return 0;

    tmpfs_file_t *file = (tmpfs_file_t *)node->device;

    uint32_t done = 0;
    while (done < size) {
        uint32_t page_index = (offset + done) / PAGE_SIZE;
        uint32_t page_off   = (offset + done) % PAGE_SIZE;
        uint32_t chunk      = PAGE_SIZE - page_off;
        if (chunk > size - done)
            chunk = size - done;

        tmpfs_page_t *pg = tmpfs_get_or_alloc_page(file, page_index);
        if (!pg) {
            /* Quota (ENOSPC) or OOM: report an errno when nothing was
             * written so write()/writev() propagate ENOSPC instead of a
             * zero-byte "success" (curl saw this as [WRITEV] zero write
             * on /tmp/apm/*.apk after a few packages filled the 64MB
             * /tmp). A partial write returns the short count; the next
             * call reports the errno. */
            if (done == 0)
                return (uint32_t)-28;
            break;
        }

        uint8_t *virt = (uint8_t *)PHYS_TO_VIRT(pg->phys);
        if (is_user_ptr((uint64_t)buffer)) {
            unsigned long uncopied = copy_from_user(virt + page_off, buffer + done, chunk);
            if (uncopied > 0) {
                done += (chunk - (uint32_t)uncopied);
                if (done == 0)
                    return (uint32_t)-14;
                break;
            }
        } else {
            memcpy(virt + page_off, buffer + done, chunk);
        }
        done += chunk;
    }

    if (offset + done > node->length)
        node->length = offset + done;

    return done;
}

static int tmpfs_truncate(vfs_node_t *node, uint32_t new_len);

static int tmpfs_fallocate(vfs_node_t *node, int mode, uint32_t offset, uint32_t len) {
    if (!node || (node->flags & FS_TYPE_MASK) != FS_FILE || !node->device)
        return -1;

    if (len == 0)
        return 0;

    uint64_t needed64 = (uint64_t)offset + (uint64_t)len;
    if (needed64 > UINT32_MAX)
        return -1;
    uint32_t needed = (uint32_t)needed64;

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
static uint64_t tmpfs_mmap(vfs_node_t *node, uint64_t addr, uint64_t length,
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

uint64_t tmpfs_fault_page(vfs_node_t *node, uint64_t offset) {
    node = vfs_backing_node(node);
    if (!tmpfs_is_storage_node(node) || offset >= node->length || offset > UINT32_MAX)
        return 0;
    tmpfs_file_t *file = node->device;
    uint32_t index = offset / PAGE_SIZE;
    if (!tmpfs_get_or_alloc_page(file, index)) return 0;
    /* Truncate may have removed the new page before we reacquire the lock. */
    spinlock_acquire(&file->lock);
    tmpfs_page_t *page = tmpfs_get_page(file, index);
    uint64_t phys = page && offset < node->length ? page->phys : 0;
    if (phys) pmm_incref((void *)phys);
    spinlock_release(&file->lock);
    return phys;
}

static int tmpfs_truncate(vfs_node_t *node, uint32_t new_len) {
    if (!node || (node->flags & FS_TYPE_MASK) != FS_FILE || !node->device)
        return -1;

    tmpfs_file_t *file = (tmpfs_file_t *)node->device;
    uint32_t      old_len = node->length;

    if (new_len == 0) {
        tmpfs_free_all_pages(file);
        node->length = 0;
        return 0;
    }

    if (new_len > old_len) {
        /* Growing the logical file creates holes. Allocate individual frames
         * on writes/mapping, rather than exhausting RAM during ftruncate. */
        uint32_t first_new_page = old_len / PAGE_SIZE;
        uint32_t zero_start = old_len % PAGE_SIZE;
        if (zero_start != 0) {
            spinlock_acquire(&file->lock);
            tmpfs_page_t *pg = tmpfs_get_page(file, first_new_page);
            if (pg) {
                uint8_t *virt     = (uint8_t *)PHYS_TO_VIRT(pg->phys);
                uint32_t zero_len = PAGE_SIZE - zero_start;
                memset(virt + zero_start, 0, zero_len);
            }
            spinlock_release(&file->lock);
        }
    } else {
        uint32_t first_free = (new_len + PAGE_SIZE - 1) / PAGE_SIZE;

        tmpfs_page_t *batch[TMPFS_PAGE_BATCH];
        uint64_t freed = 0;
        for (;;) {
            spinlock_acquire(&file->lock);
            uint32_t n = tmpfs_take_pages_locked(file, first_free, batch,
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
        tmpfs_uncharge_bytes(file->sb, freed * PAGE_SIZE);

        if (new_len % PAGE_SIZE != 0) {
            spinlock_acquire(&file->lock);
            tmpfs_page_t *pg = tmpfs_get_page(file, new_len / PAGE_SIZE);
            if (pg) {
                uint8_t *virt = (uint8_t *)PHYS_TO_VIRT(pg->phys);
                uint32_t tail = new_len % PAGE_SIZE;
                memset(virt + tail, 0, PAGE_SIZE - tail);
            }
            spinlock_release(&file->lock);
        }
    }

    node->length = new_len;
    return 0;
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

static vfs_node_t *tmpfs_make_node(tmpfs_sb_t *, const char *, uint16_t, uint32_t);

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

static int tmpfs_create(vfs_node_t *node, char *name, uint16_t permission);
static int tmpfs_mkdir(vfs_node_t *node, char *name, uint16_t permission);
static int tmpfs_unlink(vfs_node_t *node, char *name);
static int tmpfs_rmdir(vfs_node_t *node, char *name);
static int tmpfs_rename(vfs_node_t *node, char *old_name, char *new_name);
static int tmpfs_symlink(vfs_node_t *node, char *name, char *target);
static int tmpfs_readlink(vfs_node_t *node, char *buf, uint32_t size);
static int tmpfs_mknod(vfs_node_t *node, char *name, uint16_t permission,
                        uint32_t flags, void *device);

static void tmpfs_wire_dir_ops(vfs_node_t *n) {
    n->create  = tmpfs_create;
    n->mkdir   = tmpfs_mkdir;
    n->unlink  = tmpfs_unlink;
    n->rmdir   = tmpfs_rmdir;
    n->rename  = tmpfs_rename;
    n->symlink = tmpfs_symlink;
    n->mknod   = tmpfs_mknod;
}

static vfs_node_t *tmpfs_make_node(tmpfs_sb_t *sb, const char *name,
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
    n->chmod     = tmpfs_chmod;
    n->chown     = tmpfs_chown;
    n->statfs    = tmpfs_statfs;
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
        n->read     = tmpfs_read;
        n->write    = tmpfs_write;
        n->truncate = tmpfs_truncate;
        n->fallocate = tmpfs_fallocate;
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
        dir->mkdir != tmpfs_mkdir || !dir->device)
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
    child->chmod     = tmpfs_chmod;
    child->chown     = tmpfs_chown;
    child->statfs    = tmpfs_statfs;
    child->readlink  = tmpfs_readlink;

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
    child->chmod     = tmpfs_chmod;
    child->chown     = tmpfs_chown;
    child->statfs    = tmpfs_statfs;

    if (!tmpfs_add_child(node, child)) {
        /* No destroy on mknod nodes: device is the caller's payload.
         * The inode quota is put back explicitly. */
        kfree(child);
        tmpfs_free_inode(sb);
        return -1;
    }
    return 0;
}

static int tmpfs_unlink(vfs_node_t *node, char *name) {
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

static int tmpfs_rename(vfs_node_t *node, char *old_name, char *new_name) {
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
    if (old_parent->rename != tmpfs_rename ||
        new_parent->rename != tmpfs_rename)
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
    tmpfs_sb_t *sb = tmpfs_sb_from_node(node);
    tmpfs_retire_private_children(node);
    tmpfs_destroy_node(node);
    kfree(sb);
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
    root->flags = (root->flags & ~FS_PERSISTENT) | FS_AUTODESTROY;
    root->destroy = tmpfs_destroy_private_root;
    root->mask = 0755;
    return root;
}

void tmpfs_mount_at_sized(const char *path, uint64_t max_bytes,
                           uint64_t max_inodes) {
    tmpfs_sb_t *sb = kmalloc(sizeof(tmpfs_sb_t));
    if (!sb)
        return;

    sb->max_bytes   = max_bytes  ? max_bytes  : tmpfs_default_max_bytes();
    sb->max_inodes  = max_inodes ? max_inodes : TMPFS_DEFAULT_MAX_INODES;
    sb->used_bytes  = 0;
    sb->used_inodes = 0;
    sb->cgroupfs    = false;
    spinlock_init(&sb->lock);

    vfs_node_t *mountpoint = vfs_resolve_path(path);
    if (!mountpoint) {
        if (fs_root && fs_root->mkdir) {
            const char *base = path;
            for (const char *p = path; *p; p++)
                if (*p == '/')
                    base = p + 1;
            fs_root->mkdir(fs_root, (char *)base, 0777);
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
