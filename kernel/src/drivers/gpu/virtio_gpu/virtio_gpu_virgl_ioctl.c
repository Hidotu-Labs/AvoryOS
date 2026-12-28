#include "virtio_gpu_virgl_internal.h"
struct vg_map { uint64_t offset; uint32_t handle, pad; };
struct vg_param { uint64_t param, value; };
struct vg_info { uint32_t bo_handle, res_handle, size, blob_mem; };
struct vg_wait { uint32_t handle, flags; };
static int get_caps(struct vg_caps *p) {
    if (p->pad || p->id < 1 || p->id >= VIRTIO_GPU_MAX_CAPSETS || !virtio_gpu_virgl_caps[p->id].size ||
        p->version > virtio_gpu_virgl_caps[p->id].version || !p->size)
        return -22;
    uint32_t copy_size = p->size < virtio_gpu_virgl_caps[p->id].size ? p->size : virtio_gpu_virgl_caps[p->id].size;
    if (!user(p->addr, copy_size)) return -14;
    uint32_t len = sizeof(struct virtio_gpu_ctrl_hdr) + virtio_gpu_virgl_caps[p->id].size;
    void *reply = kmalloc(len);
    if (!reply) return -12;
    struct virtio_gpu_get_capset req = {0};
    req.hdr = header(VIRTIO_GPU_CMD_GET_CAPSET, 0);
    req.id = p->id; req.version = p->version;
    uint32_t type;
    int ret = -5;
    if (virtio_gpu_control(&req, sizeof(req), reply, len, &type) && type == VIRTIO_GPU_RESP_OK_CAPSET) {
        memcpy((void *)p->addr, (uint8_t *)reply + sizeof(req.hdr), copy_size);
        ret = 0;
    }
    kfree(reply);
    return ret;
}
/* Venus is advertised only when the host exposes capset 4. */
static bool venus_present(void) {
    return virtio_gpu_virgl_caps[VIRTIO_GPU_CAPSET_VENUS].size != 0;
}

/* GETPARAM SUPPORTED_CAPSET_IDs: bit (1 << id) per capset the host exposes. */
static uint64_t capset_mask(void) {
    uint64_t mask = 0;
    for (uint32_t id = 1; id < VIRTIO_GPU_MAX_CAPSETS; id++)
        if (virtio_gpu_virgl_caps[id].size)
            mask |= 1ULL << id;
    return mask;
}

#define VG_CTX_PARAM_CAPSET_ID       0x0001
#define VG_CTX_PARAM_NUM_RINGS       0x0002
#define VG_CTX_PARAM_POLL_RINGS_MASK 0x0003
#define VG_CTX_PARAM_DEBUG_NAME      0x0004

/* CONTEXT_INIT. Venus selects a host context of capset 4 for this file. The
 * virgl capsets are accepted and recorded but keep the legacy context, since
 * gallium's virgl winsys calls this on every start and fails if it errors.
 * Only one ring and no poll mask are supported. */
int context_init(struct drm_file *file, struct vg_ctx_init *p) {
    if (p->pad || !p->num_params || p->num_params > 8) return -22;
    if (!user(p->params, p->num_params * sizeof(struct vg_param))) return -14;
    struct vg_param in[8];
    memcpy(in, (void *)p->params, p->num_params * sizeof(struct vg_param));
    bool have_capset = false;
    uint64_t capset = 0, rings = 1, poll = 0;
    for (uint32_t i = 0; i < p->num_params; i++) {
        switch (in[i].param) {
        case VG_CTX_PARAM_CAPSET_ID:
            if (have_capset) return -22;
            have_capset = true;
            capset = in[i].value;
            break;
        case VG_CTX_PARAM_NUM_RINGS: rings = in[i].value; break;
        case VG_CTX_PARAM_POLL_RINGS_MASK: poll = in[i].value; break;
        case VG_CTX_PARAM_DEBUG_NAME: break;
        default: return -22;
        }
    }
    if (!have_capset || capset >= VIRTIO_GPU_MAX_CAPSETS || !virtio_gpu_virgl_caps[capset].size)
        return -22;
    if (capset != VIRTIO_GPU_CAPSET_VENUS && capset != VIRTIO_GPU_CAPSET_VIRGL &&
        capset != VIRTIO_GPU_CAPSET_VIRGL2)
        return -22;
    /* Venus asks for 64 rings; EXECBUFFER tags each submission's fence with
     * its ring so the host retires it on that queue's timeline. */
    if (!rings || rings > 64 || poll) return -22;
    /* As in Linux, a second init or init after a context exists is EEXIST. */
    if (file->virgl_context || file->virgl_capset) return -17;
    file->virgl_capset = (uint32_t)capset;
    return 0;
}

static int ioctl_locked(struct drm_file *file, uint32_t request, uint64_t arg,
                        bool in_fence_waited) {
    uint32_t nr = request & 0xff, size = (request >> 16) & 0x3fff;
    uint32_t expected;
    switch (nr) {
    case 0x41: expected = sizeof(struct vg_map); break;
    case 0x42: expected = size; if (size != 32 && size != 40 && size != 64) return -22; break;
    case 0x43: expected = sizeof(struct vg_param); break;
    case 0x44: expected = sizeof(struct vg_create); break;
    case 0x45: expected = sizeof(struct vg_info); break;
    case 0x46: case 0x47: expected = sizeof(struct vg_transfer); break;
    case 0x48: expected = sizeof(struct vg_wait); break;
    case 0x49: expected = sizeof(struct vg_caps); break;
    case 0x4b: expected = sizeof(struct vg_ctx_init); break;
    case 0x4a:
        /* Accept any struct size from our prefix up to the union size, so a
         * newer userspace header with trailing fields still gets through. */
        if (size < sizeof(struct vg_blob) || size > sizeof(struct vg_exec)) {
            kprintf("[VIRGL] blob ioctl: unexpected struct size %u\n", size);
            return -22;
        }
        expected = size;
        break;
    default: return -25;
    }
    if (size != expected || (request & 0xc000ff00U) != 0xc0006400U) return -22;
    if (!user(arg, size)) return -14;
    /* Snapshot ioctl arguments once; never validate mutable user memory and
     * then use it again for allocation sizes or handle-array bounds. */
    union { struct vg_map map; struct vg_param param; struct vg_caps caps;
        struct vg_create create; struct vg_info info; struct vg_transfer transfer;
        struct vg_wait wait; struct vg_exec exec; struct vg_ctx_init ctx_init; struct vg_blob blob; } p = {0};
    memcpy(&p, (void *)arg, size);
    int ret = -22;
    if (nr == 0x43) {
        uint64_t value = 0;
        switch (p.param.param) {
        case 1: value = virtio_gpu_virgl_enabled_impl; break;
        case 2: value = virtio_gpu_virgl_enabled_impl; break;
        /* CONTEXT_INIT and the capset mask are advertised only with Venus. */
        case 6: value = venus_present() ? 1 : 0; break;
        case 7: value = capset_mask(); break;
        /* RESOURCE_BLOB and HOST_VISIBLE: available once Venus and the blob
         * feature with the shm window are present. CROSS_DEVICE stays 0. */
        case 3: case 4: value = venus_present() && virtio_gpu_blob_supported(); break;
        /* Venus aligns blob sizes to this value; blobs here are page-granular. */
        case 9: value = venus_present() ? 4096 : 0; break;
        case 5: case 8: break;
        default: return -22;
        }
        /* GETPARAM.value is a userspace pointer, not an inline result. */
        if (!user(p.param.value, sizeof(value))) return -14;
        memcpy((void *)p.param.value, &value, sizeof(value));
        return 0;
    }
    if (!virtio_gpu_virgl_enabled_impl) return -95;
    switch (nr) {
    case 0x42: ret = virtio_gpu_virgl_exec(file, &p.exec, size, in_fence_waited); break;
    /* Venus files have no legacy 3D resources; legacy create/transfer are refused. */
    case 0x44: ret = file->virgl_capset == VIRTIO_GPU_CAPSET_VENUS ? -22 : virtio_gpu_virgl_create(file, &p.create); break;
    case 0x46: case 0x47:
        ret = file->virgl_capset == VIRTIO_GPU_CAPSET_VENUS ? -22 :
              virtio_gpu_virgl_transfer(file, &p.transfer, nr == 0x46);
        break;
    case 0x49: return get_caps(&p.caps);
    case 0x4b: ret = context_init(file, &p.ctx_init); break;
    case 0x4a:
        ret = blob_create(file, &p.blob);
        if (ret)
            kprintf("[VIRGL] blob create failed: ret=%d blob_mem=%u flags=%u size=%llu "
                  "cmd_size=%u blob_id=%llu\n", ret, p.blob.blob_mem, p.blob.blob_flags,
                  (unsigned long long)p.blob.size, p.blob.cmd_size,
                  (unsigned long long)p.blob.blob_id);
        break;
    default: {
        uint32_t handle = nr == 0x41 ? p.map.handle : nr == 0x45 ? p.info.bo_handle : p.wait.handle;
        struct drm_gem_object *obj = virtio_gpu_virgl_lookup(file, handle);
        if (!obj) return -2;
        struct virgl_resource *res = resource(obj);
        if (nr == 0x41 && !p.map.pad && res && res->blob_mem == VIRTIO_GPU_BLOB_MEM_HOST3D) {
            /* As on Linux, only USE_MAPPABLE blobs have a CPU mapping. */
            ret = (res->blob_flags & VIRTIO_GPU_BLOB_FLAG_USE_MAPPABLE)
                      ? device_blob_map(obj, res, &p.map.offset) : -22;
        } else if (nr == 0x41 && !p.map.pad) {
            p.map.offset = ascentdrm_gem_mmap_offset(obj->phys_addr);
            ret = p.map.offset ? 0 : -75;
        }
        if (nr == 0x45 && res) {
            p.info.res_handle = res->id; p.info.size = obj->size; p.info.blob_mem = res->blob_mem; ret = 0;
        }
        if (nr == 0x48 && !(p.wait.flags & ~1U))
            ret = virtio_gpu_render_wait_bo(obj, p.wait.flags & 1U);
        virtio_gpu_virgl_put(obj);
        break;
    }
    }
    if (!ret) memcpy((void *)arg, &p, size);
    return ret;
}
/* Context/resource operations may sleep for host fences. Contenders must
 * park too: repeatedly yielding keeps every blocked graphics client runnable
 * while video uploads and compositor submissions share this gate. */
static wait_queue_t ioctl_wait = {.lock = SPINLOCK_INIT};

static int ioctl_gate_acquire(void) {
    if (!__atomic_exchange_n(&ioctl_owner, 1, __ATOMIC_ACQUIRE))
        return 0;
    struct thread *self = sched_get_current();
    for (;;) {
        wait_queue_entry_t entry = {.thread = self};
        hal_irq_state_t flags = hal_irq_save();
        if (thread_has_pending_signal(self)) {
            hal_irq_restore(flags);
            return -4;
        }
        self->wakeup_ticks = 0;
        self->state = THREAD_BLOCKED;
        wait_queue_add_tail(&ioctl_wait, &entry);
        /* An unlock before registration has no waiter to wake. Claim again
         * after publication so that race cannot strand this client. */
        bool acquired = !__atomic_exchange_n(&ioctl_owner, 1, __ATOMIC_ACQUIRE);
        bool interrupted = !acquired && thread_has_pending_signal(self);
        if (!acquired && !interrupted) {
            hal_irq_restore(flags);
            sched_yield();
            flags = hal_irq_save();
        }
        wait_queue_remove(&ioctl_wait, &entry);
        self->wakeup_ticks = 0;
        self->state = THREAD_RUNNING;
        hal_irq_restore(flags);
        if (acquired)
            return 0;
        if (interrupted)
            return -4;
        if (!__atomic_exchange_n(&ioctl_owner, 1, __ATOMIC_ACQUIRE))
            return 0;
    }
}

static void ioctl_gate_release(void) {
    __atomic_store_n(&ioctl_owner, 0, __ATOMIC_RELEASE);
    wait_queue_wake_one(&ioctl_wait);
}

static int wait_ioctl(struct drm_file *file, uint32_t request, uint64_t arg) {
    uint32_t size = (request >> 16) & 0x3fff;
    if (size != sizeof(struct vg_wait) ||
        (request & 0xc000ff00U) != 0xc0006400U) return -22;
    if (!user(arg, size)) return -14;
    struct vg_wait p;
    memcpy(&p, (void *)arg, sizeof(p));
    if (p.flags & ~1U) return -22;
    /* Snapshot after earlier metadata/transfer operations have completed,
     * then release the gate before the potentially blocking fence wait. */
    int ret = ioctl_gate_acquire();
    if (ret) return ret;
    struct drm_gem_object *obj = virtio_gpu_virgl_lookup(file, p.handle);
    ioctl_gate_release();
    if (!obj) return -2;
    ret = virtio_gpu_render_wait_bo(obj, p.flags & 1U);
    virtio_gpu_virgl_put(obj);
    if (!ret) memcpy((void *)arg, &p, sizeof(p));
    return ret;
}

/* Per-ioctl cost, for /proc/virglstats. `gate` is time spent waiting for the
 * global context/resource gate (other clients' ioctls); `total` includes it.
 * Relaxed counters: a torn snapshot only skews one sample. */
#define VIRGL_STAT_FIRST 0x41U
#define VIRGL_STAT_COUNT 11U
static struct {
    uint64_t calls, total_ns, max_ns, gate_ns, gate_max_ns, slow;
} virgl_ioctl_stats[VIRGL_STAT_COUNT];
static const char *const virgl_ioctl_names[VIRGL_STAT_COUNT] = {
    "map", "execbuffer", "getparam", "resource_create", "resource_info",
    "transfer_from_host", "transfer_to_host", "wait", "get_caps",
    "resource_create_blob", "context_init",
};

static void virgl_stat_max(uint64_t *slot, uint64_t value) {
    uint64_t old = __atomic_load_n(slot, __ATOMIC_RELAXED);
    while (value > old &&
           !__atomic_compare_exchange_n(slot, &old, value, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

static void virgl_stat_record(uint32_t nr, uint64_t total_ns, uint64_t gate_ns) {
    if (nr < VIRGL_STAT_FIRST || nr >= VIRGL_STAT_FIRST + VIRGL_STAT_COUNT)
        return;
    __typeof__(virgl_ioctl_stats[0]) *s = &virgl_ioctl_stats[nr - VIRGL_STAT_FIRST];
    __atomic_add_fetch(&s->calls, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s->total_ns, total_ns, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s->gate_ns, gate_ns, __ATOMIC_RELAXED);
    virgl_stat_max(&s->max_ns, total_ns);
    virgl_stat_max(&s->gate_max_ns, gate_ns);
    /* Longer than a 60 Hz frame: this one call alone cost the compositor
     * (or the client it serves) a frame. */
    if (total_ns > 16666666ULL)
        __atomic_add_fetch(&s->slow, 1, __ATOMIC_RELAXED);
}

int virtio_gpu_virgl_stats_format(char *buf, int cap) {
    int len = snprintf(buf, (size_t)cap,
                       "%-20s %10s %12s %10s %12s %10s %8s\n", "ioctl", "calls",
                       "avg_us", "max_us", "gate_avg_us", "gate_max_us", "slow");
    for (uint32_t i = 0; i < VIRGL_STAT_COUNT && len > 0 && len < cap; i++) {
        uint64_t calls = __atomic_load_n(&virgl_ioctl_stats[i].calls, __ATOMIC_RELAXED);
        if (!calls)
            continue;
        uint64_t total = __atomic_load_n(&virgl_ioctl_stats[i].total_ns, __ATOMIC_RELAXED);
        uint64_t gate = __atomic_load_n(&virgl_ioctl_stats[i].gate_ns, __ATOMIC_RELAXED);
        len += snprintf(buf + len, (size_t)(cap - len),
                        "%-20s %10llu %12llu %10llu %12llu %10llu %8llu\n",
                        virgl_ioctl_names[i], (unsigned long long)calls,
                        (unsigned long long)(total / calls / 1000ULL),
                        (unsigned long long)(virgl_ioctl_stats[i].max_ns / 1000ULL),
                        (unsigned long long)(gate / calls / 1000ULL),
                        (unsigned long long)(virgl_ioctl_stats[i].gate_max_ns / 1000ULL),
                        (unsigned long long)virgl_ioctl_stats[i].slow);
    }
    if (len >= cap)
        len = cap - 1;
    return len < 0 ? 0 : len;
}

static int virgl_ioctl_dispatch(struct drm_file *file, uint32_t request, uint64_t arg,
                                uint64_t *gate_ns) {
    /* WAIT snapshots a retained BO's fence prefix. Sleeping while owning
     * the global context/resource gate stalls submissions from every client,
     * including Xorg and the compositor. It needs no metadata mutation gate. */
    if ((request & 0xff) == 0x48) return wait_ioctl(file, request, arg);
    bool in_fence_waited = false;
    if ((request & 0xffU) == 0x42U) {
        uint32_t size = (request >> 16) & 0x3fffU;
        if ((size == 32 || size == 40 || size == 64) &&
            (request & 0xc000ff00U) == 0xc0006400U && user(arg, size)) {
            struct vg_exec p = {0};
            memcpy(&p, (void *)arg, size);
            if (p.flags & 1U) {
#ifdef LINUXKPI_LINUX_IMPORTED
                int wret = linuxkpi_virgl_fence_wait(p.fence_fd);
                if (wret) return wret;
                in_fence_waited = true;
#else
                return -95;
#endif
            }
        }
    }
    uint64_t gate_start = lapic_timer_get_ns();
    int ret = ioctl_gate_acquire();
    *gate_ns = lapic_timer_get_ns() - gate_start;
    if (ret) return ret;
    ret = ioctl_locked(file, request, arg, in_fence_waited);
    ioctl_gate_release();
    return ret;
}

int virtio_gpu_virgl_ioctl(struct drm_file *file, uint32_t request, uint64_t arg) {
    uint64_t start = lapic_timer_get_ns(), gate_ns = 0;
    int ret = virgl_ioctl_dispatch(file, request, arg, &gate_ns);
    virgl_stat_record(request & 0xff, lapic_timer_get_ns() - start, gate_ns);
    /* With Venus present, log every failing ioctl so an ICD init failure can be
     * traced from the serial log without a userspace debug build. */
    /* GET_CAPS -EINVAL is Mesa's vdrm probing capsets the host lacks (as on
     * Linux); it repeats on every Vulkan/GL start, so it is not logged. */
    /* WAIT with VIRTGPU_WAIT_NOWAIT answering -EBUSY is a "still busy?" query,
     * not a failure: Mesa's BO cache asks it of every candidate buffer, so it
     * fires hundreds of times a second while rendering. Logging each one to
     * the serial console from inside the client's ioctl cost frames. */
    if (ret && venus_present() && ret != -4 &&
        !((request & 0xff) == 0x49 && ret == -22) &&
        !((request & 0xff) == 0x48 && ret == -16))
        kprintf("[VIRGL] venus-era ioctl 0x%02x failed: %d\n", request & 0xff, ret);
    return ret;
}
