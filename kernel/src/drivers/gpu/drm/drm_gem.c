#include "drm.h"
#include <ascension/mm/pmm.h>
#include <ascension/mm/heap.h>
#include "../../../lib/string.h"
#include "../../../console/klog.h"
#include <ascension/fs/vfs.h>
#include <ascension/mm/zram.h>
#include <ascension/sched/sched.h>

/* Same recovery heap_big_alloc() uses: shrink slab, buffer and file caches so
 * a large contiguous request has a chance after fragmentation. */
extern void heap_oom_reclaim(void);

/* QEMU virtio-gpu limit on RESOURCE_ATTACH_BACKING entries. */
#define GEM_SG_MAX_RUNS 16384u

uint64_t ascentdrm_live_gem_objects;
uint64_t ascentdrm_live_gem_bytes;
uint64_t ascentdrm_live_virgl_resources;

static uint64_t gem_sg_page_phys(struct drm_gem_object *obj, uint32_t page) {
    if (!obj || !obj->sg_pages || (size_t)page >= obj->size / 4096)
        return 0;
    return obj->sg_pages[page];
}

static struct drm_gem_object *gem_object_create_impl(struct drm_device *dev,
                                                     size_t size,
                                                     bool allow_sg) {
    struct drm_gem_object *obj = kmalloc(sizeof(struct drm_gem_object));
    if (!obj) return NULL;

    memset(obj, 0, sizeof(struct drm_gem_object));
    obj->dev = dev;

    /* Round size up to page boundary. Reject sizes whose round-up wraps
     * or whose page count does not fit the u32 indexing used by the
     * scatter-gather path (gem_sg_page_phys, chunk counters): truncating
     * pages to u32 here previously allocated a small buffer and then
     * memset() the full user-supplied size over it. */
    if (size > SIZE_MAX - 0xFFF) {
        kfree(obj);
        return NULL;
    }
    size = (size + 0xFFF) & ~0xFFFULL;
    if (size / 4096 > UINT32_MAX) {
        kfree(obj);
        return NULL;
    }
    size_t pages = size / 4096;
    if (pages == 0) {
        kfree(obj);
        return NULL;
    }

    void *phys = pmm_alloc_blocks(pages);
    if (!phys) {
        heap_oom_reclaim();
        phys = pmm_alloc_blocks(pages);
    }
    /* Large buffers need one physically contiguous run when scatter-gather is
     * not allowed, so reclaim page/dentry caches before falling back or failing. */
    for (uint32_t attempt = 1; !phys && attempt <= (allow_sg ? 1 : 3); attempt++) {
        size_t target = (size_t)pages * attempt;
        mm_file_cache_reclaim_now(target);
        vfs_dentry_reclaim_pages(target);
        heap_oom_reclaim();
        if (zram_is_enabled()) {
            uint32_t ztarget = target > 1024 ? 1024 : (uint32_t)(target < 64 ? 64 : target);
            zram_reclaim(ztarget);
        }
        phys = pmm_alloc_blocks(pages);
    }

    if (phys) {
        obj->size = size;
        obj->phys_addr = (uint64_t)phys;
        obj->virt_addr = (void *)((uint64_t)phys + pmm_get_hhdm_offset());
        memset(obj->virt_addr, 0, size);
    } else if (allow_sg && pages > 1) {
        uint64_t *sg = kmalloc((size_t)pages * sizeof(uint64_t));
        if (!sg) {
            kfree(obj);
            return NULL;
        }
        uint64_t hhdm = pmm_get_hhdm_offset();
        /* QEMU's virtio-gpu refuses RESOURCE_ATTACH_BACKING with more than
         * 16384 entries (ERR_UNSPEC), so a 128 MiB buffer made of scattered
         * single pages cannot be attached.  Take memory in power-of-two
         * chunks, largest first, never smaller than what keeps the run count
         * under that limit (only the tail may be shorter). */
        uint32_t min_chunk = 1;
        while ((pages + (size_t)min_chunk - 1) / min_chunk > GEM_SG_MAX_RUNS)
            min_chunk <<= 1;
        uint32_t chunk = 512;
        if (chunk < min_chunk) chunk = min_chunk;
        uint32_t allocated = 0;
        while (allocated < pages) {
            uint32_t remaining = (uint32_t)(pages - allocated);
            uint32_t want = chunk;
            while (want > remaining) want >>= 1;
            void *p = pmm_alloc_pages(want);
            if (!p && want > min_chunk) {
                chunk = want >> 1;
                continue;
            }
            if (!p) {
                mm_file_cache_reclaim_now(remaining);
                heap_oom_reclaim();
                p = pmm_alloc_pages(want);
            }
            /* Caches alone cannot cover a large GL buffer once anonymous
             * memory fills RAM (a JVM heap, say): Minecraft's 128 MiB vertex
             * heap then failed with GL_OUT_OF_MEMORY while swap sat mostly
             * empty.  Push cold anonymous pages to zram/disk swap, as Linux
             * direct reclaim would, before failing the allocation. */
            for (int round = 0; !p && round < 16 && zram_is_enabled(); round++) {
                uint32_t target = remaining > 1024 ? 1024 : remaining;
                if (target < 64) target = 64;
                if (!zram_reclaim(target))
                    sched_yield(); /* another reclaimer may be running */
                p = pmm_alloc_pages(want);
            }
            if (!p)
                break;
            for (uint32_t i = 0; i < want; i++) {
                uint64_t page = (uint64_t)p + (uint64_t)i * 4096;
                sg[allocated + i] = page;
                memset((void *)(page + hhdm), 0, 4096);
            }
            allocated += want;
        }
        if (allocated < pages) {
            for (uint32_t i = 0; i < allocated; i++)
                pmm_free_page((void *)sg[i]);
            kfree(sg);
            kprintf("[DRM] GEM alloc failed: %llu KiB (sg)\n",
                  (unsigned long long)(size >> 10));
            kfree(obj);
            return NULL;
        }
        obj->size = size;
        obj->sg_pages = sg;
        obj->phys_addr = sg[0];
        obj->virt_addr = NULL;
        obj->get_page_phys = gem_sg_page_phys;
    } else {
        kprintf("[DRM] GEM alloc failed: %llu KiB contiguous\n",
              (unsigned long long)(size >> 10));
        kfree(obj);
        return NULL;
    }

    obj->cache_mode = DRM_GEM_CACHE_WB;
    __atomic_store_n(&obj->refcount, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&ascentdrm_live_gem_objects, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&ascentdrm_live_gem_bytes, obj->size, __ATOMIC_RELAXED);

    spinlock_acquire(&dev->lock);
    obj->handle = dev->next_gem_handle++;
    list_add_tail(&obj->list, &dev->gem_objects);
    spinlock_release(&dev->lock);

    return obj;
}

struct drm_gem_object *ascentdrm_gem_object_create(struct drm_device *dev, size_t size) {
    return gem_object_create_impl(dev, size, false);
}

struct drm_gem_object *ascentdrm_gem_object_create_sg(struct drm_device *dev, size_t size) {
    return gem_object_create_impl(dev, size, true);
}

void ascentdrm_gem_object_free(struct drm_device *dev, struct drm_gem_object *obj) {
    if (!obj) return;
    spinlock_acquire(&dev->lock);
    list_del(&obj->list);
    spinlock_release(&dev->lock);
    if (obj->free) { obj->free(dev, obj); return; }
    ascentdrm_gem_release_storage(obj);
}

struct drm_gem_object *ascentdrm_gem_find_by_handle(struct drm_device *dev, uint32_t handle) {
    spinlock_acquire(&dev->lock);
    struct drm_gem_object *obj;
    list_for_each_entry(obj, &dev->gem_objects, list) {
        if (obj->handle == handle) {
            spinlock_release(&dev->lock);
            return obj;
        }
    }
    spinlock_release(&dev->lock);
    return NULL;
}

/* Find by global handle and take a reference under dev->lock, so the object
 * cannot be freed between the lookup and the get. Returns NULL with no
 * reference taken when unknown. */
struct drm_gem_object *ascentdrm_gem_find_by_handle_get(struct drm_device *dev,
                                                  uint32_t handle) {
    spinlock_acquire(&dev->lock);
    struct drm_gem_object *obj;
    list_for_each_entry(obj, &dev->gem_objects, list) {
        if (obj->handle == handle) {
            __atomic_fetch_add(&obj->refcount, 1, __ATOMIC_RELAXED);
            spinlock_release(&dev->lock);
            return obj;
        }
    }
    spinlock_release(&dev->lock);
    return NULL;
}
