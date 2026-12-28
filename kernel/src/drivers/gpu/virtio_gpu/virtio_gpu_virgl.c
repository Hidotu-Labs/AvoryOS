/* Legacy virgl DRM ABI. Render batches retain DMA and BO references until
 * their host fence completes; explicit sync-file exports remain synchronous.
 * Blob resources, Venus and context-init are deliberately not advertised. */

#include "virtio_gpu_virgl_internal.h"

#define MAX_CAP_SIZE (64U * 1024U - 24U)
_Static_assert(sizeof(struct vg_ctx_init) == 16, "virtgpu context-init UAPI");
_Static_assert(sizeof(struct vg_blob) == 48, "virtgpu blob UAPI");
_Static_assert(sizeof(struct vg_create) == 56, "virtgpu create UAPI");
_Static_assert(sizeof(struct vg_transfer) == 44, "virtgpu transfer UAPI");
_Static_assert(sizeof(struct vg_exec) == 64, "virtgpu exec UAPI");
struct caps_def virtio_gpu_virgl_caps[VIRTIO_GPU_MAX_CAPSETS];
bool virtio_gpu_virgl_enabled_impl;
uint32_t next_context, ioctl_owner;
spinlock_t virgl_track_lock = SPINLOCK_INIT;
struct virgl_ctx_entry *virgl_contexts_head;
struct virgl_resource *virgl_resources_head;
int virtio_gpu_virgl_command(const void *req, uint32_t len) {
    struct virtio_gpu_ctrl_hdr reply;
    uint32_t type;
    return virtio_gpu_control(req, len, &reply, sizeof(reply), &type) &&
        type == VIRTIO_GPU_RESP_OK_NODATA ? 0 : -5;
}

int virgl_attach_backing(uint32_t resource_id, struct drm_gem_object *obj) {
    if (!obj->sg_pages) {
        struct virtio_gpu_resource_attach_backing backing = {0};
        backing.hdr = header(VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING, 0);
        backing.resource_id = resource_id;
        backing.nr_entries = 1;
        backing.entry.addr = obj->phys_addr;
        backing.entry.length = obj->size;
        return virtio_gpu_virgl_command(&backing, sizeof(backing));
    }

    uint32_t pages = obj->size / 4096;
    if (pages == 0)
        return -22;

    uint32_t runs = 1;
    for (uint32_t i = 1; i < pages; i++) {
        if (obj->sg_pages[i] != obj->sg_pages[i - 1] + 4096)
            runs++;
    }

    /* QEMU rejects more than 16384 entries with ERR_UNSPEC; report it as
     * an allocation failure instead of a host error. */
    if (runs > 16384) {
        kprintf("[VIRGL] attach backing: %u runs for %u pages exceeds host limit\n",
              runs, pages);
        return -12;
    }
    size_t req_size = sizeof(struct virtio_gpu_resource_attach_backing) +
                      (size_t)(runs - 1) * sizeof(struct virtio_gpu_mem_entry);
    struct virtio_gpu_resource_attach_backing *backing = kmalloc(req_size);
    if (!backing)
        return -12;

    memset(backing, 0, sizeof(*backing));
    backing->hdr = header(VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING, 0);
    backing->resource_id = resource_id;
    backing->nr_entries = runs;

    struct virtio_gpu_mem_entry *entries = &backing->entry;
    uint32_t run_idx = 0;
    entries[0].addr = obj->sg_pages[0];
    entries[0].length = 4096;
    entries[0].padding = 0;
    for (uint32_t i = 1; i < pages; i++) {
        if (obj->sg_pages[i] == obj->sg_pages[i - 1] + 4096) {
            entries[run_idx].length += 4096;
        } else {
            run_idx++;
            entries[run_idx].addr = obj->sg_pages[i];
            entries[run_idx].length = 4096;
            entries[run_idx].padding = 0;
        }
    }

    int ret = virtio_gpu_virgl_command(backing, (uint32_t)req_size);
    kfree(backing);
    return ret;
}
void virtio_gpu_virgl_put(struct drm_gem_object *obj) {
    if (ascentdrm_gem_put_last(obj))
        ascentdrm_gem_object_free(obj->dev, obj);
}
/* Rendering handles are file-local. Do not use the legacy global GEM lookup
 * fallback, which would permit attaching another client's resource. */
struct drm_gem_object *virtio_gpu_virgl_lookup(struct drm_file *file, uint32_t handle) {
    if (!handle || handle >= DRM_MAX_HANDLES_PER_FILE) return NULL;
    spinlock_acquire(&file->lock);
    struct drm_gem_object *obj = ascentdrm_file_handle_peek(file, handle);
    if (obj) ascentdrm_gem_get(obj);
    spinlock_release(&file->lock);
    return obj;
}
uint32_t virtio_gpu_virgl_resource_id(struct drm_gem_object *obj) {
    struct virgl_resource *res = resource(obj);
    return res ? res->id : 0;
}
int virtio_gpu_virgl_context(struct drm_file *file) {
    if (file->virgl_context) return 0;
    struct virgl_ctx_entry *ctx_entry = kmalloc(sizeof(*ctx_entry));
    if (!ctx_entry) return -12;
    struct virtio_gpu_ctx_create req = {0};
    uint32_t id = __atomic_add_fetch(&next_context, 1, __ATOMIC_RELAXED);
    if (!id) { kfree(ctx_entry); return -12; }
    req.hdr = header(VIRTIO_GPU_CMD_CTX_CREATE, id);
    memcpy(req.name, "Ascension", 9);
    req.nlen = 9;
    /* Legacy virgl files keep context_init 0 exactly as before. */
    req.context_init = file->virgl_capset == VIRTIO_GPU_CAPSET_VENUS ?
                       VIRTIO_GPU_CAPSET_VENUS : 0;
    int ret = virtio_gpu_virgl_command(&req, sizeof(req));
    if (!ret) {
        file->virgl_context = id;
        ctx_entry->id = id;
        ctx_entry->context_init = req.context_init;
        spinlock_acquire(&virgl_track_lock);
        ctx_entry->next = virgl_contexts_head;
        virgl_contexts_head = ctx_entry;
        spinlock_release(&virgl_track_lock);
    } else {
        kfree(ctx_entry);
    }
    return ret;
}
int virtio_gpu_virgl_attach(struct drm_file *file, struct virgl_resource *res) {
    spinlock_acquire(&virgl_track_lock);
    for (struct virgl_attachment *p = res->attachments; p; p = p->next)
        if (p->context == file->virgl_context) {
            spinlock_release(&virgl_track_lock);
            return 0;
        }
    spinlock_release(&virgl_track_lock);
    struct virgl_attachment *entry = kmalloc(sizeof(*entry));
    if (!entry) return -12;
    struct virtio_gpu_ctx_resource req = {0};
    req.hdr = header(VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE, file->virgl_context);
    req.resource_id = res->id;
    int ret = virtio_gpu_virgl_command(&req, sizeof(req));
    if (ret) { kfree(entry); return ret; }
    spinlock_acquire(&virgl_track_lock);
    for (struct virgl_attachment *p = res->attachments; p; p = p->next) {
        if (p->context == file->virgl_context) {
            spinlock_release(&virgl_track_lock);
            kfree(entry);
            return 0;
        }
    }
    *entry = (struct virgl_attachment){file->virgl_context, res->attachments};
    res->attachments = entry;
    spinlock_release(&virgl_track_lock);
    return 0;
}
void free_resource(struct drm_device *dev, struct drm_gem_object *obj) {
    (void)dev;
    struct virgl_resource *res = resource(obj);
    struct virtio_gpu_resource_unref req = {0};
    req.hdr = header(VIRTIO_GPU_CMD_RESOURCE_UNREF, 0);
    req.resource_id = res->id;
    /* A timeout is not DMA completion. Keep backing pinned on error, since
     * the host may still access it. This deliberately leaks on device failure. */
    if (virtio_gpu_virgl_command(&req, sizeof(req))) return;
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
    struct virgl_attachment *attachments = res->attachments;
    res->attachments = NULL;
    spinlock_release(&virgl_track_lock);
    while (attachments) {
        struct virgl_attachment *entry = attachments;
        attachments = entry->next;
        kfree(entry);
    }
    kfree(res);
    ascentdrm_gem_release_storage(obj);
}
/* ---- Venus wire protocol (Phase 2) ----------------------------------------
 * Context-init (capset 4), host-side blobs and page-granular offsets in the
 * host-visible shm window. Nothing here is reachable from userspace yet; the
 * DRM uapi lands in Phase 3. Failure rules mirror free_resource(): a control
 * timeout does not prove the host dropped its mapping, so that range stays
 * reserved. Only an explicit host OK releases shm space. */
#define VENUS_SHM_PAGE 4096ULL
static spinlock_t venus_shm_lock = SPINLOCK_INIT;
static uint64_t *venus_shm_bits;   /* one bit per 4 KiB page; 1 = reserved */
static uint64_t venus_shm_pages;

static void venus_shm_init(uint64_t bytes) {
    uint64_t pages = bytes / VENUS_SHM_PAGE;
    if (!pages) return;
    spinlock_acquire(&venus_shm_lock);
    bool have = venus_shm_bits != NULL;
    spinlock_release(&venus_shm_lock);
    if (have) return;
    uint64_t words = (pages + 63) / 64;
    uint64_t *bits = kcalloc(words, sizeof(*bits));
    if (!bits) {
        kprintf("%s", ("[VENUS] shm allocator unavailable: bitmap allocation failed\n"));
        return;
    }
    /* Bits past the window end are permanently reserved. */
    if (pages & 63) bits[words - 1] = ~0ULL << (pages & 63);
    spinlock_acquire(&venus_shm_lock);
    venus_shm_pages = pages;
    venus_shm_bits = bits;
    spinlock_release(&venus_shm_lock);
    kprintf("[VENUS] shm allocator: %llu pages (%llu MiB)\n",
          (unsigned long long)pages, (unsigned long long)(bytes >> 20));
}

static bool venus_shm_alloc(uint64_t pages, uint64_t *offset) {
    bool ok = false;
    spinlock_acquire(&venus_shm_lock);
    if (venus_shm_bits && pages && pages <= venus_shm_pages) {
        uint64_t run = 0, start = 0;
        for (uint64_t p = 0; p < venus_shm_pages;) {
            if (!(p & 63) && venus_shm_bits[p / 64] == ~0ULL) {
                run = 0;
                p += 64;
                continue;
            }
            if (venus_shm_bits[p / 64] & (1ULL << (p % 64))) {
                run = 0;
            } else {
                if (!run) start = p;
                if (++run == pages) {
                    for (uint64_t q = start; q < start + pages; q++)
                        venus_shm_bits[q / 64] |= 1ULL << (q % 64);
                    *offset = start * VENUS_SHM_PAGE;
                    ok = true;
                    break;
                }
            }
            p++;
        }
    }
    spinlock_release(&venus_shm_lock);
    return ok;
}

static bool venus_shm_free(uint64_t offset, uint64_t pages) {
    bool ok = false;
    spinlock_acquire(&venus_shm_lock);
    uint64_t start = offset / VENUS_SHM_PAGE;
    if (venus_shm_bits && !(offset % VENUS_SHM_PAGE) && pages &&
        pages <= venus_shm_pages && start <= venus_shm_pages - pages) {
        ok = true;
        for (uint64_t q = start; q < start + pages && ok; q++)
            ok = (venus_shm_bits[q / 64] >> (q % 64)) & 1U;
        if (ok)
            for (uint64_t q = start; q < start + pages; q++)
                venus_shm_bits[q / 64] &= ~(1ULL << (q % 64));
    }
    spinlock_release(&venus_shm_lock);
    return ok;
}

static uint32_t venus_pages_for(uint64_t size) {
    if (!size || size > virtio_gpu_shm_size() || (size % VENUS_SHM_PAGE)) return 0;
    return (uint32_t)(size / VENUS_SHM_PAGE);
}

/* Page-run mem entries for a GEM object's backing, as the host command needs
 * them. Caller frees *out with kfree(). */
int blob_entries(struct drm_gem_object *obj, struct virtio_gpu_mem_entry **out,
                        uint32_t *count) {
    if (!obj->sg_pages) {
        struct virtio_gpu_mem_entry *e = kmalloc(sizeof(*e));
        if (!e) return -12;
        *e = (struct virtio_gpu_mem_entry){.addr = obj->phys_addr, .length = (uint32_t)obj->size};
        *out = e;
        *count = 1;
        return 0;
    }
    uint32_t pages = obj->size / 4096;
    if (!pages) return -22;
    uint32_t runs = 1;
    for (uint32_t i = 1; i < pages; i++)
        if (obj->sg_pages[i] != obj->sg_pages[i - 1] + 4096) runs++;
    struct virtio_gpu_mem_entry *e = kmalloc(runs * sizeof(*e));
    if (!e) return -12;
    uint32_t r = 0;
    e[0] = (struct virtio_gpu_mem_entry){.addr = obj->sg_pages[0], .length = 4096};
    for (uint32_t i = 1; i < pages; i++) {
        if (obj->sg_pages[i] == obj->sg_pages[i - 1] + 4096) {
            e[r].length += 4096;
        } else {
            r++;
            e[r] = (struct virtio_gpu_mem_entry){.addr = obj->sg_pages[i], .length = 4096};
        }
    }
    *out = e;
    *count = runs;
    return 0;
}

int virtio_gpu_venus_ctx_create(uint32_t ctx_id) {
    if (!ctx_id || !virtio_gpu_virgl_caps[VIRTIO_GPU_CAPSET_VENUS].size) return -22;
    struct virtio_gpu_ctx_create req = {0};
    req.hdr = header(VIRTIO_GPU_CMD_CTX_CREATE, ctx_id);
    req.context_init = VIRTIO_GPU_CAPSET_VENUS & VIRTIO_GPU_CONTEXT_INIT_CAPSET_ID_MASK;
    memcpy(req.name, "venus", 5);
    req.nlen = 5;
    return virtio_gpu_virgl_command(&req, sizeof(req));
}

int virtio_gpu_venus_ctx_destroy(uint32_t ctx_id) {
    if (!ctx_id) return -22;
    struct virtio_gpu_ctrl_hdr req = header(VIRTIO_GPU_CMD_CTX_DESTROY, ctx_id);
    return virtio_gpu_virgl_command(&req, sizeof(req));
}

/* HOST3D/HOST3D_GUEST blobs are attached to ctx_id here; GUEST blobs need
 * entries (guest pages) and are attached the same way. On failure after the
 * create succeeded the caller must call virtio_gpu_blob_unref(). */
int virtio_gpu_blob_create(uint32_t ctx_id, uint32_t res_id, uint32_t blob_mem,
                           uint32_t blob_flags, uint64_t blob_id, uint64_t size,
                           const struct virtio_gpu_mem_entry *entries, uint32_t nr_entries) {
    if (!res_id || !size || (size % VENUS_SHM_PAGE) || nr_entries > 65536U ||
        (nr_entries && !entries) || (!nr_entries && entries))
        return -22;
    /* GUEST and HOST3D_GUEST are backed by guest pages; HOST3D is host-only. */
    bool guest_backed = blob_mem == VIRTIO_GPU_BLOB_MEM_GUEST ||
                        blob_mem == VIRTIO_GPU_BLOB_MEM_HOST3D_GUEST;
    if (blob_mem != VIRTIO_GPU_BLOB_MEM_GUEST && blob_mem != VIRTIO_GPU_BLOB_MEM_HOST3D &&
        blob_mem != VIRTIO_GPU_BLOB_MEM_HOST3D_GUEST)
        return -22;
    if (guest_backed != (nr_entries != 0)) return -22;
    if (blob_flags & ~7U) return -22;
    if (blob_mem != VIRTIO_GPU_BLOB_MEM_GUEST && !ctx_id) return -22;

    size_t len = sizeof(struct virtio_gpu_resource_create_blob) +
                 (size_t)nr_entries * sizeof(struct virtio_gpu_mem_entry);
    uint8_t *buf = kmalloc(len);
    if (!buf) return -12;
    memset(buf, 0, len);
    struct virtio_gpu_resource_create_blob *req = (void *)buf;
    req->hdr = header(VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB, ctx_id);
    req->resource_id = res_id;
    req->blob_mem = blob_mem;
    req->blob_flags = blob_flags;
    req->nr_entries = nr_entries;
    req->blob_id = blob_id;
    req->size = size;
    if (nr_entries)
        memcpy(buf + sizeof(*req), entries, (size_t)nr_entries * sizeof(*entries));
    int ret = virtio_gpu_virgl_command(buf, (uint32_t)len);
    kfree(buf);
    if (ret || !ctx_id) return ret;

    struct virtio_gpu_ctx_resource areq = {0};
    areq.hdr = header(VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE, ctx_id);
    areq.resource_id = res_id;
    return virtio_gpu_virgl_command(&areq, sizeof(areq));
}

int virtio_gpu_blob_unref(uint32_t res_id) {
    if (!res_id) return -22;
    struct virtio_gpu_resource_unref req = {0};
    req.hdr = header(VIRTIO_GPU_CMD_RESOURCE_UNREF, 0);
    req.resource_id = res_id;
    return virtio_gpu_virgl_command(&req, sizeof(req));
}

int virtio_gpu_blob_map(uint32_t res_id, uint64_t size, uint64_t *shm_offset, uint32_t *map_info) {
    uint32_t pages = venus_pages_for(size);
    if (!res_id || !pages || !shm_offset || !map_info) return -22;
    uint64_t off = 0;
    if (!venus_shm_alloc(pages, &off)) {
        kprintf("[VENUS] shm alloc failed: res=%u pages=%u/%llu\n",
              res_id, pages, (unsigned long long)venus_shm_pages);
        return -12;
    }

    struct virtio_gpu_resource_map_blob req = {0};
    req.hdr = header(VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB, 0);
    req.resource_id = res_id;
    req.offset = off;
    struct virtio_gpu_resp_map_info resp = {0};
    uint32_t type = 0;
    if (!virtio_gpu_control(&req, sizeof(req), &resp, sizeof(resp), &type)) {
        /* No answer: the host may still map the window. Keep it reserved. */
        return -5;
    }
    if (type != VIRTIO_GPU_RESP_OK_MAP_INFO) {
        /* Explicit host refusal: nothing was mapped. */
        kprintf("[VENUS] RESOURCE_MAP_BLOB refused: res=%u size=%llu shm_off=0x%llx type=%#x\n",
              res_id, (unsigned long long)size, (unsigned long long)off, type);
        venus_shm_free(off, pages);
        return -5;
    }
    if ((resp.map_info & VIRTIO_GPU_MAP_CACHE_MASK) > VIRTIO_GPU_MAP_CACHE_WC) {
        kprintf("[VENUS] map_info %#x has an unknown cache type; unmapping\n", resp.map_info);
        if (!virtio_gpu_blob_unmap(res_id, size, off))
            return -5;
        return -95;
    }
    *shm_offset = off;
    *map_info = resp.map_info;
    return 0;
}

int virtio_gpu_blob_unmap(uint32_t res_id, uint64_t size, uint64_t shm_offset) {
    uint32_t pages = venus_pages_for(size);
    if (!res_id || !pages) return -22;
    struct virtio_gpu_resource_unmap_blob req = {0};
    req.hdr = header(VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB, 0);
    req.resource_id = res_id;
    struct virtio_gpu_ctrl_hdr resp = {0};
    uint32_t type = 0;
    /* Any failure leaves the host mapping (and our window reservation) alone. */
    if (!virtio_gpu_control(&req, sizeof(req), &resp, sizeof(resp), &type) ||
        type != VIRTIO_GPU_RESP_OK_NODATA)
        return -5;
    return venus_shm_free(shm_offset, pages) ? 0 : -22;
}

bool virtio_gpu_venus_wire_selftest(void) {
    if (!virtio_gpu_virgl_caps[VIRTIO_GPU_CAPSET_VENUS].size || !virtio_gpu_blob_supported()) {
        kprintf("%s", ("[VENUS] wire self-test skipped: Venus capset or blob support absent\n"));
        return false;
    }
    const uint64_t size = 64ULL * 1024;
    if (virtio_gpu_shm_size() < 2 * size) {
        kprintf("%s", ("[VENUS] wire self-test skipped: shm window too small\n"));
        return false;
    }
    uint32_t ctx = __atomic_add_fetch(&next_context, 1, __ATOMIC_RELAXED);
    uint32_t res[2] = {virtio_gpu_resource_id(), virtio_gpu_resource_id()};
    uint64_t off[2] = {0, 0};
    uint32_t info[2] = {0, 0};
    uint32_t created = 0, mapped = 0;
    bool ctx_created = false, ok = false;
    const char *stage = NULL;

    if (!ctx || virtio_gpu_venus_ctx_create(ctx)) {
        stage = "context-init CTX_CREATE";
        goto cleanup;
    }
    ctx_created = true;
    for (uint32_t i = 0; i < 2; i++) {
        /* blob_id 0 + USE_MAPPABLE selects the host shm allocation in
         * vkr_context_create_resource(). A nonzero id names an existing
         * VkDeviceMemory and fails with ERR_UNSPEC when none exists. */
        if (virtio_gpu_blob_create(ctx, res[i], VIRTIO_GPU_BLOB_MEM_HOST3D,
                                   VIRTIO_GPU_BLOB_FLAG_USE_MAPPABLE, 0, size, NULL, 0)) {
            stage = "RESOURCE_CREATE_BLOB";
            goto cleanup;
        }
        created++;
    }
    for (uint32_t i = 0; i < 2; i++) {
        if (virtio_gpu_blob_map(res[i], size, &off[i], &info[i])) {
            stage = "RESOURCE_MAP_BLOB";
            goto cleanup;
        }
        mapped++;
    }
    if (off[0] + size > off[1] && off[1] + size > off[0]) {
        stage = "shm offsets overlap";
        goto cleanup;
    }
    if (off[0] + size > virtio_gpu_shm_size() || off[1] + size > virtio_gpu_shm_size()) {
        stage = "shm offset outside window";
        goto cleanup;
    }
    ok = true;

cleanup:;
    bool clean = true;
    for (uint32_t i = 0; i < 2; i++) {
        if (i < mapped && virtio_gpu_blob_unmap(res[i], size, off[i])) {
            clean = false;
            continue;
        }
        if (i < created && virtio_gpu_blob_unref(res[i]))
            clean = false;
    }
    if (ctx_created && clean && virtio_gpu_venus_ctx_destroy(ctx))
        clean = false;
    if (!clean) {
        ok = false;
        stage = stage ? stage : "cleanup (host state retained)";
    }
    if (ok) {
        kprintf("[VENUS] PASS: CTX_CREATE capset=4, 2 HOST3D blobs mapped at shm 0x%llx/0x%llx "
              "map_info=0x%x/0x%x, unmapped and unreferenced\n",
              (unsigned long long)off[0], (unsigned long long)off[1], info[0], info[1]);
    } else {
        kprintf("[VENUS] FAIL: %s\n", stage ? stage : "unknown");
    }
    return ok;
}

void virtio_gpu_virgl_init(uint64_t features, uint32_t count) {
    if (!(features & VIRTIO_GPU_F_VIRGL)) return;
    for (uint32_t i = 0; i < count && i < 64; i++) {
        struct virtio_gpu_get_capset_info req = {0};
        struct virtio_gpu_resp_capset_info reply = {0};
        uint32_t type;
        req.hdr = header(VIRTIO_GPU_CMD_GET_CAPSET_INFO, 0);
        req.index = i;
        if (!virtio_gpu_control(&req, sizeof(req), &reply, sizeof(reply), &type) ||
            type != VIRTIO_GPU_RESP_OK_CAPSET_INFO) continue;
        if ((reply.id == VIRTIO_GPU_CAPSET_VIRGL ||
             reply.id == VIRTIO_GPU_CAPSET_VIRGL2 ||
             reply.id == VIRTIO_GPU_CAPSET_VENUS) &&
            reply.id < VIRTIO_GPU_MAX_CAPSETS &&
            reply.size && reply.size <= MAX_CAP_SIZE) {
            virtio_gpu_virgl_caps[reply.id].version = reply.version;
            virtio_gpu_virgl_caps[reply.id].size = reply.size;
        }
    }
    if (virtio_gpu_virgl_caps[VIRTIO_GPU_CAPSET_VENUS].size) {
        uint32_t vlen = sizeof(struct virtio_gpu_ctrl_hdr) + virtio_gpu_virgl_caps[VIRTIO_GPU_CAPSET_VENUS].size;
        uint8_t *vreply = kcalloc(1, vlen);
        bool fetched = false;
        uint32_t wire_ver = 0, vk_xml_ver = 0;
        if (vreply) {
            struct virtio_gpu_get_capset vreq = {0};
            uint32_t vtype = 0;
            vreq.hdr = header(VIRTIO_GPU_CMD_GET_CAPSET, 0);
            vreq.id = VIRTIO_GPU_CAPSET_VENUS;
            vreq.version = virtio_gpu_virgl_caps[VIRTIO_GPU_CAPSET_VENUS].version;
            if (virtio_gpu_control(&vreq, sizeof(vreq), vreply, vlen, &vtype) &&
                vtype == VIRTIO_GPU_RESP_OK_CAPSET) {
                fetched = true;
                if (virtio_gpu_virgl_caps[VIRTIO_GPU_CAPSET_VENUS].size >= 8) {
                    const uint32_t *words = (const uint32_t *)(vreply + sizeof(struct virtio_gpu_ctrl_hdr));
                    wire_ver = words[0];
                    vk_xml_ver = words[1];
                }
            }
            kfree(vreply);
        }
        kprintf("[VIRTIO-GPU] Capset 4 (Venus): version=%u size=%u fetched=%u wire=%u vk_xml=0x%x\n",
              virtio_gpu_virgl_caps[VIRTIO_GPU_CAPSET_VENUS].version,
              virtio_gpu_virgl_caps[VIRTIO_GPU_CAPSET_VENUS].size,
              fetched ? 1U : 0U, wire_ver, vk_xml_ver);
    }
    if (virtio_gpu_virgl_caps[VIRTIO_GPU_CAPSET_VENUS].size && virtio_gpu_blob_supported())
        venus_shm_init(virtio_gpu_shm_size());
    virtio_gpu_virgl_enabled_impl = virtio_gpu_virgl_caps[1].size != 0;
    if (virtio_gpu_virgl_enabled_impl) kprintf("%s", (virtio_gpu_render_queued() ?
        "[VIRTIO-GPU] Virgl rendering enabled (preallocated queued host fences)\n" :
        "[VIRTIO-GPU] Virgl rendering enabled (synchronous fallback)\n"));
}
bool virtio_gpu_virgl_enabled(void) { return virtio_gpu_virgl_enabled_impl; }
void virtio_gpu_virgl_close(struct drm_file *file) {
    if (!file->virgl_context) return;
    if (virtio_gpu_wait_idle(false)) return; /* Retain a timed-out host context. */
    uint32_t id = file->virgl_context;
    struct virtio_gpu_ctrl_hdr req = header(VIRTIO_GPU_CMD_CTX_DESTROY, id);
    virtio_gpu_virgl_command(&req, sizeof(req));
    spinlock_acquire(&virgl_track_lock);
    struct virgl_ctx_entry **link = &virgl_contexts_head;
    struct virgl_ctx_entry *victim = NULL;
    while (*link) {
        if ((*link)->id == id) {
            victim = *link;
            *link = victim->next;
            break;
        }
        link = &(*link)->next;
    }
    spinlock_release(&virgl_track_lock);
    kfree(victim);
    file->virgl_context = 0;
}
