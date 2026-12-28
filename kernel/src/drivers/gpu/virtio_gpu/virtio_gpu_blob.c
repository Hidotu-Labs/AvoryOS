#include "virtio_gpu_virgl_internal.h"
#define MAX_SUBMIT (1024U * 1024U)
/* 1 restores the old CPU wait for other GL contexts' fences on shared BOs
 * in EXECBUFFER (see exec()). Off by default, as on Linux. */
#ifndef VIRGL_EXEC_CROSS_CONTEXT_WAIT
#define VIRGL_EXEC_CROSS_CONTEXT_WAIT 0
#endif
#define MAX_RESOURCE (256U * 1024U * 1024U)

/* ---- Host-visible (HOST3D) blobs ------------------------------------------
 * The host places the memory in the shm window at MAP time, so the GEM object
 * has no guest pages. Once mapped, its phys range is registered with the
 * device-frame tracker: each user PTE holds one object reference. Final
 * teardown (UNMAP_BLOB, UNREF, shm release) runs on the devframe worker after
 * the last reference is gone and the TLB has been flushed. */
static void device_blob_teardown(void *owner);

static bool virgl_ctx_in_list(const uint32_t *ctx_ids, uint32_t count,
                              uint32_t id) {
    for (uint32_t i = 0; i < count; i++) {
        if (ctx_ids[i] == id)
            return true;
    }
    return false;
}

int virtio_gpu_virgl_restore_after_reset(uint64_t features, uint32_t count) {
    virtio_gpu_virgl_init(features, count);
    if (!virtio_gpu_virgl_enabled_impl)
        return 0;

    spinlock_acquire(&virgl_track_lock);
    uint32_t ctx_cap = 0, res_cap = 0, att_cap = 0;
    for (struct virgl_ctx_entry *c = virgl_contexts_head; c; c = c->next)
        ctx_cap++;
    for (struct virgl_resource *r = virgl_resources_head; r; r = r->next) {
        res_cap++;
        for (struct virgl_attachment *a = r->attachments; a; a = a->next)
            att_cap++;
    }
    spinlock_release(&virgl_track_lock);

    if (!ctx_cap && !res_cap)
        return 0;

    struct virgl_res_snap {
        uint32_t id, width, height, depth, target;
        uint32_t format, bind, array_size, last_level, nr_samples, flags;
        struct drm_gem_object *obj;
        uint32_t att_offset, att_count;
        uint32_t blob_mem, blob_flags;
    };

    uint32_t *ctx_ids = ctx_cap ? kmalloc(ctx_cap * sizeof(uint32_t)) : NULL;
    uint32_t *ctx_inits = ctx_cap ? kmalloc(ctx_cap * sizeof(uint32_t)) : NULL;
    struct virgl_res_snap *snaps =
        res_cap ? kmalloc(res_cap * sizeof(*snaps)) : NULL;
    uint32_t *all_atts = att_cap ? kmalloc(att_cap * sizeof(uint32_t)) : NULL;
    if ((ctx_cap && (!ctx_ids || !ctx_inits)) || (res_cap && !snaps) ||
        (att_cap && !all_atts)) {
        kfree(ctx_ids);
        kfree(ctx_inits);
        kfree(snaps);
        kfree(all_atts);
        return -12;
    }

    uint32_t n_ctx = 0, n_res = 0, n_att = 0;
    spinlock_acquire(&virgl_track_lock);
    for (struct virgl_ctx_entry *c = virgl_contexts_head;
         c && n_ctx < ctx_cap; c = c->next) {
        ctx_inits[n_ctx] = c->context_init;
        ctx_ids[n_ctx++] = c->id;
    }
    for (struct virgl_resource *r = virgl_resources_head;
         r && n_res < res_cap; r = r->next) {
        if (!r->obj)
            continue;
        int old_ref = __atomic_load_n(&r->obj->refcount, __ATOMIC_ACQUIRE);
        while (old_ref > 0 &&
               !__atomic_compare_exchange_n(&r->obj->refcount, &old_ref,
                                            old_ref + 1, true,
                                            __ATOMIC_ACQ_REL,
                                            __ATOMIC_RELAXED)) {
        }
        if (old_ref <= 0)
            continue;
        struct virgl_res_snap *s = &snaps[n_res++];
        s->id = r->id;
        s->width = r->width;
        s->height = r->height;
        s->depth = r->depth;
        s->target = r->target;
        s->format = r->format;
        s->bind = r->bind;
        s->array_size = r->array_size;
        s->last_level = r->last_level;
        s->nr_samples = r->nr_samples;
        s->flags = r->flags;
        s->blob_mem = r->blob_mem;
        s->blob_flags = r->blob_flags;
        s->obj = r->obj;
        s->att_offset = n_att;
        s->att_count = 0;
        for (struct virgl_attachment *a = r->attachments;
             a && n_att < att_cap; a = a->next) {
            all_atts[n_att++] = a->context;
            s->att_count++;
        }
    }
    spinlock_release(&virgl_track_lock);

    int ret = 0;
    for (uint32_t i = 0; i < n_ctx; i++) {
        struct virtio_gpu_ctx_create req = {0};
        req.hdr = header(VIRTIO_GPU_CMD_CTX_CREATE, ctx_ids[i]);
        memcpy(req.name, "Ascension", 9);
        req.nlen = 9;
        req.context_init = ctx_inits[i];
        if (virtio_gpu_virgl_command(&req, sizeof(req)))
            ret = -5;
    }

    for (uint32_t i = 0; i < n_res; i++) {
        struct virgl_res_snap *s = &snaps[i];
        if (s->blob_mem == VIRTIO_GPU_BLOB_MEM_HOST3D) {
            /* Host memory does not survive a device reset, so this blob cannot
             * be rebuilt. The recovery reports failure. */
            kprintf("[VIRGL] S3 recovery: host blob %u not restored\n", s->id);
            ret = -5;
            virtio_gpu_virgl_put(s->obj);
            continue;
        }
        if (s->blob_mem) {
            /* Guest blobs are recreated from their pages, not as 3D resources. */
            struct virtio_gpu_mem_entry *ents = NULL;
            uint32_t nents = 0;
            int r = blob_entries(s->obj, &ents, &nents);
            if (!r)
                r = virtio_gpu_blob_create(0, s->id, s->blob_mem, s->blob_flags, 0,
                                           s->obj->size, ents, nents);
            kfree(ents);
            if (r) {
                ret = -5;
            } else {
                for (uint32_t a = 0; a < s->att_count; a++) {
                    uint32_t cid = all_atts[s->att_offset + a];
                    if (!virgl_ctx_in_list(ctx_ids, n_ctx, cid))
                        continue;
                    struct virtio_gpu_ctx_resource areq = {0};
                    areq.hdr = header(VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE, cid);
                    areq.resource_id = s->id;
                    if (virtio_gpu_virgl_command(&areq, sizeof(areq)))
                        ret = -5;
                }
            }
            virtio_gpu_virgl_put(s->obj);
            continue;
        }
        struct virtio_gpu_resource_create_3d req = {0};
        req.hdr = header(VIRTIO_GPU_CMD_RESOURCE_CREATE_3D, 0);
        req.resource_id = s->id;
        req.target = s->target;
        req.format = s->format;
        req.bind = s->bind;
        req.width = s->width;
        req.height = s->height;
        req.depth = s->depth;
        req.array_size = s->array_size;
        req.last_level = s->last_level;
        req.nr_samples = s->nr_samples;
        req.flags = s->flags;
        if (virtio_gpu_virgl_command(&req, sizeof(req))) {
            ret = -5;
        } else {
            if (virgl_attach_backing(s->id, s->obj)) {
                ret = -5;
            } else {
                for (uint32_t a = 0; a < s->att_count; a++) {
                    uint32_t cid = all_atts[s->att_offset + a];
                    if (!virgl_ctx_in_list(ctx_ids, n_ctx, cid))
                        continue;
                    struct virtio_gpu_ctx_resource areq = {0};
                    areq.hdr = header(VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE, cid);
                    areq.resource_id = s->id;
                    if (virtio_gpu_virgl_command(&areq, sizeof(areq)))
                        ret = -5;
                }
            }
        }
        virtio_gpu_virgl_put(s->obj);
    }

    kfree(all_atts);
    kfree(snaps);
    kfree(ctx_inits);
    kfree(ctx_ids);
    kprintf("[VIRGL] S3 recovery: restored %u context(s) and %u 3D resource(s) (ret=%d)\n",
          n_ctx, n_res, ret);
    return ret;
}
int virtio_gpu_virgl_create(struct drm_file *file, struct vg_create *p) {
    if (p->bo_handle || !p->size || p->size > MAX_RESOURCE || !p->width ||
        !p->height || !p->depth || !p->array_size || p->last_level > 15 ||
        p->flags & ~1U) {
        kprintf("[VIRGL] create rejected: size=%u %ux%ux%u layers=%u last_level=%u flags=%#x bo=%u\n",
              p->size, p->width, p->height, p->depth, p->array_size,
              p->last_level, p->flags, p->bo_handle);
        return -22;
    }
    int ret = virtio_gpu_virgl_context(file);
    if (ret) { kprintf("[VIRGL] ctx create failed: %d\n", ret); return ret; }
    struct drm_gem_object *obj = ascentdrm_gem_object_create_sg(file->dev, p->size);
    if (!obj) { kprintf("[VIRGL] create: no memory for size=%u\n", p->size); return -12; }
    struct virgl_resource *res = kmalloc(sizeof(*res));
    if (!res) { virtio_gpu_virgl_put(obj); return -12; }
    *res = (struct virgl_resource){
        .id = virtio_gpu_resource_id(),
        .width = p->width,
        .height = p->height,
        .depth = p->depth,
        .stride = p->stride,
        .target = p->target,
        .format = p->format,
        .bind = p->bind,
        .array_size = p->array_size,
        .last_level = p->last_level,
        .nr_samples = p->nr_samples,
        .flags = p->flags,
        .obj = obj,
    };
    struct virtio_gpu_resource_create_3d req = {0};
    req.hdr = header(VIRTIO_GPU_CMD_RESOURCE_CREATE_3D, 0);
    req.resource_id = res->id; req.target = p->target; req.format = p->format;
    req.bind = p->bind; req.width = p->width; req.height = p->height;
    req.depth = p->depth; req.array_size = p->array_size; req.last_level = p->last_level;
    req.nr_samples = p->nr_samples; req.flags = p->flags;
    obj->virgl_resource = res;
    obj->free = free_resource;
    ret = virtio_gpu_virgl_command(&req, sizeof(req));
    if (ret) {
        kprintf("[VIRGL] RESOURCE_CREATE_3D rejected by host: id=%u target=%u fmt=%u bind=%#x %ux%ux%u\n",
              res->id, p->target, p->format, p->bind, p->width, p->height, p->depth);
        virtio_gpu_virgl_put(obj);
        return ret;
    }
    spinlock_acquire(&virgl_track_lock);
    res->prev = NULL;
    res->next = virgl_resources_head;
    if (virgl_resources_head)
        virgl_resources_head->prev = res;
    virgl_resources_head = res;
    res->tracked = true;
    __atomic_add_fetch(&ascentdrm_live_virgl_resources, 1, __ATOMIC_RELAXED);
    spinlock_release(&virgl_track_lock);
    ret = virgl_attach_backing(res->id, obj);
    if (!ret) ret = virtio_gpu_virgl_attach(file, res);
    if (!ret) {
        p->bo_handle = ascentdrm_file_gem_register(file, obj);
        if (!p->bo_handle) ret = -24;
        else { p->res_handle = res->id; p->size = obj->size; }
    }
    virtio_gpu_virgl_put(obj);
    return ret;
}
int virtio_gpu_virgl_transfer(struct drm_file *file, struct vg_transfer *p, bool from) {
    struct drm_gem_object *obj = virtio_gpu_virgl_lookup(file, p->handle);
    struct virgl_resource *res = resource(obj);
    int ret = -22;
    /* Blob resources are not 3D resources; legacy transfers are refused. */
    if (!res || res->blob_mem) goto out;
    if (p->level > 15 || p->offset >= obj->size || !p->box.w || !p->box.h || !p->box.d)
        goto out;
    ret = virtio_gpu_virgl_context(file);
    if (ret) goto out;
    ret = virtio_gpu_virgl_attach(file, res);
    if (ret) goto out;
    ret = virtio_gpu_render_wait(&obj, 1, 0);
    if (ret) goto out;
    struct virtio_gpu_transfer_host_3d req = {0};
    req.hdr = header(from ? VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D :
        VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D, file->virgl_context);
    req.box = p->box; req.offset = p->offset; req.resource_id = res->id;
    req.level = p->level; req.stride = p->stride; req.layer_stride = p->layer_stride;
    ret = virtio_gpu_virgl_command(&req, sizeof(req));
out:
    if (obj) virtio_gpu_virgl_put(obj);
    return ret;
}
int virtio_gpu_virgl_readback(struct drm_gem_object *obj) {
    struct virgl_resource *res = resource(obj);
    if (!res) return 0;
    int ret = virtio_gpu_render_wait(&obj, 1, 0);
    if (ret) return ret;
    struct virtio_gpu_transfer_host_3d req = {0};
    req.hdr = header(VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D, 0);
    req.resource_id = res->id;
    req.box = (struct virtio_gpu_box){0, 0, 0, res->width, res->height, 1};
    req.stride = res->stride;
    return virtio_gpu_virgl_command(&req, sizeof(req));
}

static void device_blob_get(void *owner) { ascentdrm_gem_get(owner); }
static bool device_blob_put(void *owner) { return ascentdrm_gem_put_last(owner); }
/* Tracker's final release: unlink the object as ascentdrm_gem_object_free()
 * does, then tear down. */
static void device_blob_release(void *owner) {
    struct drm_gem_object *obj = owner;
    spinlock_acquire(&obj->dev->lock);
    list_del(&obj->list);
    spinlock_release(&obj->dev->lock);
    device_blob_teardown(obj);
}
static const struct devframe_ops device_blob_ops = {
    .get = device_blob_get,
    .put = device_blob_put,
    .release = device_blob_release,
};

static struct drm_gem_object *device_blob_object(struct drm_device *dev, size_t size) {
    struct drm_gem_object *obj = kmalloc(sizeof(*obj));
    if (!obj) return NULL;
    memset(obj, 0, sizeof(*obj));
    obj->dev = dev;
    obj->size = size;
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

/* An object that never reached a host resource: unlink and free it. */
static void device_blob_discard(struct drm_gem_object *obj) {
    spinlock_acquire(&obj->dev->lock);
    list_del(&obj->list);
    spinlock_release(&obj->dev->lock);
    __atomic_sub_fetch(&ascentdrm_live_gem_objects, 1, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&ascentdrm_live_gem_bytes, obj->size, __ATOMIC_RELAXED);
    kfree(obj);
}

/* Worker context. The object is already unlinked from dev->gem_objects. */
static void device_blob_teardown(void *owner) {
    struct drm_gem_object *obj = owner;
    struct virgl_resource *res = resource(obj);
    /* Every PTE dropped its reference, but other CPUs may still cache the
     * translations, so the host range must not be recycled before this. */
    tlb_shootdown_all();
    if (res->mapped) {
        if (virtio_gpu_blob_unmap(res->id, obj->size, res->shm_offset)) {
            kprintf("[VIRGL] device blob %u kept: host did not confirm UNMAP\n", res->id);
            return;
        }
        res->mapped = false;
        devframe_unregister(obj);
    }
    if (virtio_gpu_blob_unref(res->id)) {
        kprintf("[VIRGL] device blob %u kept: host did not confirm UNREF\n", res->id);
        return;
    }
    spinlock_acquire(&virgl_track_lock);
    if (res->tracked) {
        __atomic_sub_fetch(&ascentdrm_live_virgl_resources, 1, __ATOMIC_RELAXED);
        if (res->prev)
            res->prev->next = res->next;
        else if (virgl_resources_head == res)
            virgl_resources_head = res->next;
        if (res->next)
            res->next->prev = res->prev;
        res->prev = NULL;
        res->next = NULL;
        res->tracked = false;
    }
    struct virgl_attachment *att = res->attachments;
    res->attachments = NULL;
    spinlock_release(&virgl_track_lock);
    while (att) {
        struct virgl_attachment *e = att;
        att = e->next;
        kfree(e);
    }
    kfree(res);
    __atomic_sub_fetch(&ascentdrm_live_gem_objects, 1, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&ascentdrm_live_gem_bytes, obj->size, __ATOMIC_RELAXED);
    kfree(obj);
}

/* GEM free hook. Reached from handle close and other paths that may hold
 * locks, so the teardown (TLB flush, command queue) is queued, never inline. */
static void device_blob_free(struct drm_device *dev, struct drm_gem_object *obj) {
    (void)dev;
    if (!devframe_defer(obj, device_blob_teardown))
        kprintf("[VIRGL] device blob %u leaked: teardown could not be queued\n",
              resource(obj)->id);
}

/* MAP for a HOST3D blob: place the memory in the shm window, expose the phys
 * range as the object's token, and register it with the device-frame tracker.
 * The cache mode follows the host's map_info. */
int device_blob_map(struct drm_gem_object *obj, struct virgl_resource *res,
                           uint64_t *offset) {
    if (!res->mapped) {
        uint64_t shm_off = 0;
        uint32_t info = 0;
        int ret = virtio_gpu_blob_map(res->id, obj->size, &shm_off, &info);
        if (ret) return ret;
        enum drm_gem_cache_mode mode;
        switch (info & VIRTIO_GPU_MAP_CACHE_MASK) {
        case VIRTIO_GPU_MAP_CACHE_NONE:
        case VIRTIO_GPU_MAP_CACHE_CACHED:
            mode = DRM_GEM_CACHE_WB;
            break;
        case VIRTIO_GPU_MAP_CACHE_WC:
            mode = DRM_GEM_CACHE_WC;
            break;
        default:
            /* Uncached maps need a PAT mode that GEM mmap does not have. */
            virtio_gpu_blob_unmap(res->id, obj->size, shm_off);
            return -95;
        }
        uint64_t phys = virtio_gpu_shm_phys() + shm_off;
        obj->phys_addr = phys;
        obj->cache_mode = mode;
        res->shm_offset = shm_off;
        res->mapped = true;
        ret = devframe_register(phys, obj->size, obj, &device_blob_ops);
        if (ret) {
            kprintf("[VENUS] devframe_register failed: res=%u size=%llu ret=%d\n",
                  res->id, (unsigned long long)obj->size, ret);
            res->mapped = false;
            virtio_gpu_blob_unmap(res->id, obj->size, shm_off);
            return ret;
        }
        obj->device_range = true;
    }
    *offset = ascentdrm_gem_mmap_offset(obj->phys_addr);
    return *offset ? 0 : -75;
}

/* Venus embeds a command stream in a blob create. It is submitted on the
 * file's context before the blob is created, the same order Linux uses. */
static int blob_submit_cmd(struct drm_file *file, struct vg_blob *p) {
    if (!p->cmd_size) return p->cmd ? -22 : 0;
    /* Same bound as EXECBUFFER: the 32-byte packet header still fits REQ_CAP. */
    if ((p->cmd_size & 3) || p->cmd_size > MAX_SUBMIT) return -22;
    if (!user(p->cmd, p->cmd_size)) return -14;
    int ret = virtio_gpu_virgl_context(file);
    if (ret) return ret;
    uint32_t len = sizeof(struct virtio_gpu_cmd_submit) + p->cmd_size;
    uint8_t *buf = kmalloc(len);
    if (!buf) return -12;
    memset(buf, 0, sizeof(struct virtio_gpu_cmd_submit));
    struct virtio_gpu_cmd_submit *packet = (struct virtio_gpu_cmd_submit *)buf;
    packet->hdr = header(VIRTIO_GPU_CMD_SUBMIT_3D, file->virgl_context);
    packet->size = p->cmd_size;
    memcpy(buf + sizeof(*packet), (void *)p->cmd, p->cmd_size);
    ret = virtio_gpu_virgl_command(buf, len);
    kfree(buf);
    return ret;
}

/* Records file's context on res without sending anything. */
static int device_attach_track(struct drm_file *file, struct virgl_resource *res) {
    struct virgl_attachment *entry = kmalloc(sizeof(*entry));
    if (!entry) return -12;
    spinlock_acquire(&virgl_track_lock);
    *entry = (struct virgl_attachment){file->virgl_context, res->attachments};
    res->attachments = entry;
    spinlock_release(&virgl_track_lock);
    return 0;
}

/* Dma-buf export places a mappable blob on demand, the same way MAP does.
 * A blob without USE_MAPPABLE (e.g. device-local WSI images) is host-only:
 * Linux never maps it, and the host may refuse (amdgpu VRAM without CPU
 * access fails with EPERM), so it is exported opaque instead. */
static int device_blob_prepare(struct drm_gem_object *obj) {
    struct virgl_resource *res = resource(obj);
    uint64_t offset = 0;
    if (!res || res->blob_mem != VIRTIO_GPU_BLOB_MEM_HOST3D)
        return 0;
    if (!(res->blob_flags & VIRTIO_GPU_BLOB_FLAG_USE_MAPPABLE)) {
        obj->device_opaque = true;
        return 0;
    }
    return device_blob_map(obj, res, &offset);
}

/* RESOURCE_CREATE_BLOB, HOST3D with blob_id 0 and USE_MAPPABLE: the host
 * allocates the memory at MAP time. Importing an existing VkDeviceMemory by
 * blob_id is not supported. */
static int blob_create_host(struct drm_file *file, struct vg_blob *p) {
    if (p->bo_handle || p->res_handle || !p->size || p->size > MAX_RESOURCE ||
        (p->size % 4096) || p->pad)
        return -22;
    /* blob_id != 0 imports an existing host VkDeviceMemory. SHAREABLE blobs
     * can be exported as dma-buf; CROSS_DEVICE is not built yet. */
    if (p->blob_flags & ~(VIRTIO_GPU_BLOB_FLAG_USE_MAPPABLE |
                          VIRTIO_GPU_BLOB_FLAG_USE_SHAREABLE))
        return -95;
    if (!virtio_gpu_blob_supported()) return -95;
    int ret = virtio_gpu_virgl_context(file);
    if (ret) return ret;
    struct drm_gem_object *obj = device_blob_object(file->dev, p->size);
    if (!obj) return -12;
    struct virgl_resource *res = kmalloc(sizeof(*res));
    if (!res) {
        device_blob_discard(obj);
        return -12;
    }
    *res = (struct virgl_resource){
        .id = virtio_gpu_resource_id(),
        .obj = obj,
        .blob_mem = VIRTIO_GPU_BLOB_MEM_HOST3D,
        .blob_flags = p->blob_flags,
    };
    /* HOST3D blobs must name their context; the host attaches it here. */
    ret = virtio_gpu_blob_create(file->virgl_context, res->id, res->blob_mem,
                                 res->blob_flags, p->blob_id, p->size, NULL, 0);
    if (ret) {
        kprintf("[VIRGL] host blob create rejected: id=%u size=%llu ret=%d\n",
              res->id, (unsigned long long)p->size, ret);
        kfree(res);
        device_blob_discard(obj);
        return ret;
    }
    obj->virgl_resource = res;
    obj->free = device_blob_free;
    obj->prepare_export = device_blob_prepare;
    spinlock_acquire(&virgl_track_lock);
    res->prev = NULL;
    res->next = virgl_resources_head;
    if (virgl_resources_head)
        virgl_resources_head->prev = res;
    virgl_resources_head = res;
    res->tracked = true;
    __atomic_add_fetch(&ascentdrm_live_virgl_resources, 1, __ATOMIC_RELAXED);
    spinlock_release(&virgl_track_lock);
    /* The host attached the context above; only record it for S3 restore. */
    ret = device_attach_track(file, res);
    if (!ret) {
        p->bo_handle = ascentdrm_file_gem_register(file, obj);
        if (!p->bo_handle) ret = -24;
        else p->res_handle = res->id;
    }
    virtio_gpu_virgl_put(obj);
    return ret;
}

/* RESOURCE_CREATE_BLOB, guest-backed only: the pages come from a GEM object
 * and go into the host command. HOST3D blobs need host-visible memory mapped
 * into userspace (Phase 4), so they are refused until then. */
int blob_create(struct drm_file *file, struct vg_blob *p) {
    int sub = blob_submit_cmd(file, p);
    if (sub) return sub;
    if (p->blob_mem == VIRTIO_GPU_BLOB_MEM_HOST3D) return blob_create_host(file, p);
    if (p->blob_mem != VIRTIO_GPU_BLOB_MEM_GUEST) return -95;
    /* Shareable and cross-device export are not built yet. */
    if (p->blob_flags & ~VIRTIO_GPU_BLOB_FLAG_USE_MAPPABLE) return -95;
    if (p->bo_handle || p->res_handle || !p->size || p->size > MAX_RESOURCE ||
        (p->size % 4096) || p->pad || p->blob_id)
        return -22;
    if (!virtio_gpu_blob_supported()) return -95;
    int ret = virtio_gpu_virgl_context(file);
    if (ret) return ret;
    struct drm_gem_object *obj = ascentdrm_gem_object_create_sg(file->dev, p->size);
    if (!obj) return -12;
    struct virgl_resource *res = kmalloc(sizeof(*res));
    if (!res) { virtio_gpu_virgl_put(obj); return -12; }
    *res = (struct virgl_resource){
        .id = virtio_gpu_resource_id(),
        .obj = obj,
        .blob_mem = p->blob_mem,
        .blob_flags = p->blob_flags,
    };
    obj->virgl_resource = res;
    obj->free = free_resource;
    struct virtio_gpu_mem_entry *ents = NULL;
    uint32_t nents = 0;
    ret = blob_entries(obj, &ents, &nents);
    if (!ret) {
        ret = virtio_gpu_blob_create(0, res->id, res->blob_mem, res->blob_flags, 0,
                                     p->size, ents, nents);
        kfree(ents);
    }
    if (ret) {
        kprintf("[VIRGL] blob create rejected by host: id=%u size=%llu ret=%d\n",
              res->id, (unsigned long long)p->size, ret);
        virtio_gpu_virgl_put(obj);
        return ret;
    }
    spinlock_acquire(&virgl_track_lock);
    res->prev = NULL;
    res->next = virgl_resources_head;
    if (virgl_resources_head)
        virgl_resources_head->prev = res;
    virgl_resources_head = res;
    res->tracked = true;
    __atomic_add_fetch(&ascentdrm_live_virgl_resources, 1, __ATOMIC_RELAXED);
    spinlock_release(&virgl_track_lock);
    ret = virtio_gpu_virgl_attach(file, res);
    if (!ret) {
        p->bo_handle = ascentdrm_file_gem_register(file, obj);
        if (!p->bo_handle) ret = -24;
        else p->res_handle = res->id;
    }
    virtio_gpu_virgl_put(obj);
    return ret;
}

int virtio_gpu_virgl_exec(struct drm_file *file, struct vg_exec *p, uint32_t abi_size,
                bool in_fence_waited) {
    /* Venus submits each VkQueue on its own ring. The host retires a ring's
     * fence only after that queue's GPU work completes; ring 0 (and a fence
     * without a ring) retires immediately on the host CPU timeline, which
     * let Venus present frames the GPU had not finished. */
    if (p->flags & ~7U || p->size > MAX_SUBMIT || (p->size & 3) ||
        p->count >= DRM_MAX_HANDLES_PER_FILE ||
        (abi_size > 32 && (p->ring_idx >= 64 || p->num_in || p->num_out))) {
        kprintf("[VIRGL] exec rejected: flags=%#x size=%u count=%u ring=%u in=%u out=%u abi=%u\n",
              p->flags, p->size, p->count, p->ring_idx, p->num_in, p->num_out, abi_size);
        return -22;
    }
    if ((p->size && !user(p->command, p->size)) ||
        (p->count && !user(p->handles, p->count * 4))) return -14;
    int ret = virtio_gpu_virgl_context(file);
    if (ret) return ret;
#ifdef LINUXKPI_LINUX_IMPORTED
    if (!in_fence_waited && (p->flags & 1) &&
        (ret = linuxkpi_virgl_fence_wait(p->fence_fd)))
        return ret;
#else
    (void)in_fence_waited;
    if (p->flags & 3U) return -95;
#endif
    struct drm_gem_object **objects = NULL;
    uint32_t *handles = NULL;
#ifdef LINUXKPI_LINUX_IMPORTED
    void *out_fence = NULL;
#endif
    if (p->count) {
        /* Snapshot handles and retain resources without a namespace-sized
         * stack allocation; a desktop submission can reference many BOs. */
        objects = kmalloc(p->count * (sizeof(*objects) + sizeof(*handles)));
        if (!objects) return -12;
        memset(objects, 0, p->count * sizeof(*objects));
        handles = (uint32_t *)(objects + p->count);
        memcpy(handles, (void *)p->handles, p->count * sizeof(*handles));
    }
    /* Pin file-local handles in bounded groups rather than masking/restoring
     * interrupts and acquiring the same namespace lock for every BO. Host
     * attachment and all waits remain outside the file lock. */
    for (uint32_t first = 0; first < p->count; first += 32) {
        uint32_t end = first + 32;
        if (end > p->count) end = p->count;
        spinlock_acquire(&file->lock);
        for (uint32_t i = first; i < end; i++) {
            uint32_t handle = handles[i];
            if (handle && handle < DRM_MAX_HANDLES_PER_FILE) {
                objects[i] = ascentdrm_file_handle_peek(file, handle);
                if (objects[i]) ascentdrm_gem_get(objects[i]);
            }
        }
        spinlock_release(&file->lock);
    }
    for (uint32_t i = 0; i < p->count; i++) {
        struct virgl_resource *res = resource(objects[i]);
        if (!res) { ret = -22; goto out; }
        if ((ret = virtio_gpu_virgl_attach(file, res))) goto out;
    }
    /* Virgl GL contexts need no CPU-side cross-context wait: every SUBMIT_3D
     * goes down the one controlq and the host decodes them in order, which
     * is all Linux's virtio-gpu relies on (its EXECBUFFER never blocks on
     * other contexts' fences). Waiting here ran under the global ioctl gate:
     * the compositor's frame blocked on a client's last frame retiring on the
     * host (QEMU retires virgl fences on a poll timer), and every other GL
     * client blocked behind it -- the whole Wayland desktop lagged at ~54 fps
     * with the GPU idle. Venus keeps the wait; its rings are host-ordered per
     * queue, not across contexts. */
    if (VIRGL_EXEC_CROSS_CONTEXT_WAIT ||
        file->virgl_capset == VIRTIO_GPU_CAPSET_VENUS) {
        ret = virtio_gpu_render_wait(objects, p->count, file->virgl_context);
        if (ret) goto out;
    }
    struct virtio_gpu_cmd_submit packet = {0};
    packet.hdr = header(VIRTIO_GPU_CMD_SUBMIT_3D, file->virgl_context);
    packet.size = p->size;
    /* VIRTGPU_EXECBUF_RING_IDX: fence on the submitting queue's timeline. */
    if ((p->flags & 4U) && abi_size > 32 &&
        file->virgl_capset == VIRTIO_GPU_CAPSET_VENUS) {
        packet.hdr.flags |= VIRTIO_GPU_FLAG_INFO_RING_IDX;
        packet.hdr.ring_idx = (uint8_t)p->ring_idx;
    }
    if (virtio_gpu_render_queued()) {
        void (*notify)(void *, int) = NULL;
        void *notify_data = NULL;
#ifdef LINUXKPI_LINUX_IMPORTED
        if (p->flags & 2) {
            out_fence = linuxkpi_virgl_fence_create();
            if (!out_fence) { ret = -12; goto out; }
            linuxkpi_virgl_fence_get(out_fence); /* Independent job reference. */
            notify = linuxkpi_virgl_fence_complete;
            notify_data = out_fence;
        }
#endif
        /* Snapshot commands directly into the reserved job DMA. Avoid a large
         * temporary heap allocation and a second copy on every submission. */
        ret = virtio_gpu_render_submit_parts(&packet, sizeof(packet),
                       p->size ? (void *)p->command : NULL, p->size,
                       objects, p->count, notify, notify_data) ? 0 : -5;
#ifdef LINUXKPI_LINUX_IMPORTED
        if (ret && out_fence) linuxkpi_virgl_fence_put(out_fence);
#endif
        if (!ret) objects = NULL; /* Completion owns the snapshot and BO refs. */
    } else {
        struct virtio_gpu_cmd_submit *req = kmalloc(sizeof(*req) + p->size);
        if (!req) { ret = -12; goto out; }
        *req = packet;
        if (p->size) memcpy(req + 1, (void *)p->command, p->size);
        ret = virtio_gpu_virgl_command(req, sizeof(*req) + p->size);
        kfree(req);
    }
#ifdef LINUXKPI_LINUX_IMPORTED
    if (!ret && (p->flags & 2)) {
        ret = out_fence ? linuxkpi_virgl_fence_export_pending(out_fence) :
                          linuxkpi_virgl_fence_export();
        if (ret >= 0) { p->fence_fd = ret; ret = 0; }
    }
#endif
out:
#ifdef LINUXKPI_LINUX_IMPORTED
    if (out_fence) linuxkpi_virgl_fence_put(out_fence);
#endif
    if (objects)
        for (uint32_t i = 0; i < p->count; i++) if (objects[i]) virtio_gpu_virgl_put(objects[i]);
    kfree(objects);
    return ret;
}
