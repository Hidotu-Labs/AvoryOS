#include "sys_aio_internal.h"
static spinlock_t inotify_pool_lock = SPINLOCK_INIT;

static uint64_t sys_pipe(uint64_t pipefd_ptr, uint64_t a1, uint64_t a2,
                          uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a1;
    return sys_pipe2(pipefd_ptr, 0, a2, a3, a4, a5);
}

// ---------------------------------------------------------------------------
// inotify
// ---------------------------------------------------------------------------

static bool inotify_same_target(vfs_node_t *a, vfs_node_t *b) {
    a = vfs_backing_node(a);
    b = vfs_backing_node(b);
    return a == b || (a && b && a->inode && a->inode == b->inode &&
           a->mount_id == b->mount_id && a->device == b->device && a->read == b->read);
}

/* Called with instance->lock held. Keep one queue slot for overflow. */
static void inotify_enqueue(inotify_instance_t *instance, int32_t wd,
                             uint32_t mask, const char *name, uint32_t cookie) {
    uint32_t count = (instance->queue_tail + INOTIFY_QUEUE_SIZE - instance->queue_head) % INOTIFY_QUEUE_SIZE;
    if (count >= INOTIFY_QUEUE_SIZE - 2) {
        if (instance->overflow) return;
        wd = -1; mask = IN_Q_OVERFLOW; name = NULL; cookie = 0;
        instance->overflow = true;
    }
    struct avory_inotify_event *event = &instance->event_queue[instance->queue_tail];
    memset(event, 0, sizeof(*event));
    event->wd = wd; event->mask = mask; event->cookie = cookie;
    if (name) {
        size_t len = strlen(name);
        if (len > 255) len = 255;
        memcpy(event->name, name, len);
        event->len = (len + 1 + 15) & ~15U;
    }
    instance->queue_tail = (instance->queue_tail + 1) % INOTIFY_QUEUE_SIZE;
}

uint32_t inotify_move_cookie(void) {
    static uint32_t cookie;
    uint32_t value = __atomic_add_fetch(&cookie, 1, __ATOMIC_RELAXED);
    return value ? value : __atomic_add_fetch(&cookie, 1, __ATOMIC_RELAXED);
}

void inotify_notify(vfs_node_t *target, uint32_t mask, const char *name, uint32_t cookie) {
    if (!target) return;
    for (unsigned i = 0; i < MAX_INOTIFY_INSTANCES; i++) {
        if (!__atomic_load_n(&inotify_instances[i], __ATOMIC_ACQUIRE)) continue;
        vfs_node_t *release[MAX_INOTIFY_WATCHES];
        unsigned nr_release = 0;
        spinlock_acquire(&inotify_pool_lock);
        inotify_instance_t *instance = inotify_instances[i];
        if (!instance || !instance->instance_id) { spinlock_release(&inotify_pool_lock); continue; }
        spinlock_acquire(&instance->lock);
        bool queued = false;
        for (unsigned w = 0; w < instance->num_watches;) {
            inotify_watch_t *watch = &instance->watches[w];
            if (!inotify_same_target(watch->target, target)) { w++; continue; }
            bool matched = (watch->mask & mask & IN_ALL_EVENTS) != 0;
            if (matched) {
                inotify_enqueue(instance, watch->wd, mask, name, cookie);
                queued = true;
            }
            if ((mask & IN_DELETE_SELF) || (matched && (watch->mask & IN_ONESHOT))) {
                inotify_enqueue(instance, watch->wd, IN_IGNORED, NULL, 0);
                queued = true;
                release[nr_release++] = watch->target;
                instance->watches[w] = instance->watches[--instance->num_watches];
            } else w++;
        }
        spinlock_release(&instance->lock);
        if (queued) {
            wait_queue_wake_all(&instance->wq);
            if (instance->node) epoll_notify_event(instance->node, POLLIN);
        }
        spinlock_release(&inotify_pool_lock);
        for (unsigned n = 0; n < nr_release; n++) vfs_close(release[n]);
    }
}

static void inotify_close(vfs_node_t *node) {
    if (!node || !node->device) return;
    inotify_instance_t *instance = node->device;
    vfs_node_t *release[MAX_INOTIFY_WATCHES];
    spinlock_acquire(&inotify_pool_lock);
    spinlock_acquire(&instance->lock);
    unsigned count = instance->num_watches;
    for (unsigned i = 0; i < count; i++) release[i] = instance->watches[i].target;
    __atomic_store_n(&instance->instance_id, 0, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < MAX_INOTIFY_INSTANCES; i++) {
        if (inotify_instances[i] == instance) {
            __atomic_store_n(&inotify_instances[i], NULL, __ATOMIC_RELEASE);
            break;
        }
    }
    instance->num_watches = instance->queue_head = instance->queue_tail = 0;
    instance->node = NULL;
    node->device = NULL;
    spinlock_release(&instance->lock);
    spinlock_release(&inotify_pool_lock);
    wait_queue_wake_all(&instance->wq);
    for (unsigned i = 0; i < count; i++) vfs_close(release[i]);
    kfree(instance);
}

static int inotify_ioctl(vfs_node_t *node, uint32_t request, uint64_t arg) {
    if (request != 0x541b) return -25; /* FIONREAD */
    inotify_instance_t *instance = node ? node->device : NULL;
    if (!instance) return -9;
    int bytes = 0;
    spinlock_acquire(&instance->lock);
    for (unsigned i = instance->queue_head; i != instance->queue_tail;
         i = (i + 1) % INOTIFY_QUEUE_SIZE)
        bytes += 16 + instance->event_queue[i].len;
    spinlock_release(&instance->lock);
    /* Report serialized record sizes, including name padding. Do not consume
     * events or copy to user memory while holding the queue lock. */
    return copy_to_user((void *)arg, &bytes, sizeof(bytes)) ? -14 : 0;
}

static int inotify_poll(vfs_node_t *node, int events) {
    inotify_instance_t *instance = node ? node->device : NULL;
    if (!instance) return 0;
    spinlock_acquire(&instance->lock);
    bool ready = instance->queue_head != instance->queue_tail;
    spinlock_release(&instance->lock);
    return ready ? (POLLIN & events) : 0;
}

static uint32_t inotify_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer) {
    (void)offset;
    inotify_instance_t *instance = node ? node->device : NULL;
    if (!instance) return (uint32_t)-9;
    if (size < 16) return (uint32_t)-22;
    struct thread *t = sched_get_current();
    bool nonblock = aio_is_nonblock(t, node);
    spinlock_acquire(&instance->lock);
    if (!instance->instance_id) {
        spinlock_release(&instance->lock); return (uint32_t)-9;
    }
    if (instance->queue_head == instance->queue_tail && nonblock) {
        spinlock_release(&instance->lock); return (uint32_t)-11;
    }
    spinlock_release(&instance->lock);
    uint32_t capacity = size < sizeof(instance->event_queue) ? size : sizeof(instance->event_queue);
    uint8_t *staging = kmalloc_fallback(capacity);
    if (!staging) return (uint32_t)-12;
    spinlock_acquire(&instance->lock);
    for (;;) {
        if (!instance->instance_id) {
            spinlock_release(&instance->lock); kfree(staging); return (uint32_t)-9;
        }
        if (instance->queue_head != instance->queue_tail) break;
        if (nonblock) {
            spinlock_release(&instance->lock); kfree(staging); return (uint32_t)-11;
        }
        wait_queue_entry_t entry = {.thread = t};
        t->state = THREAD_BLOCKED;
        wait_queue_add(&instance->wq, &entry);
        spinlock_release(&instance->lock);
        sched_yield();
        t->state = THREAD_RUNNING;
        wait_queue_remove(&instance->wq, &entry);
        if (thread_has_pending_signal(t)) { kfree(staging); return (uint32_t)-4; }
        spinlock_acquire(&instance->lock);
    }
    uint32_t written = 0;
    while (instance->queue_head != instance->queue_tail) {
        struct avory_inotify_event *event = &instance->event_queue[instance->queue_head];
        uint32_t length = 16 + event->len;
        if (length > capacity - written) break;
        memcpy(staging + written, event, length);
        written += length;
        if (event->mask & IN_Q_OVERFLOW) instance->overflow = false;
        instance->queue_head = (instance->queue_head + 1) % INOTIFY_QUEUE_SIZE;
    }
    spinlock_release(&instance->lock);
    uint32_t result = written;
    if (!written) result = (uint32_t)-22;
    else if (is_user_ptr((uint64_t)buffer)) {
        if (copy_to_user(buffer, staging, written)) result = (uint32_t)-14;
    } else memcpy(buffer, staging, written);
    kfree(staging);
    return result;
}

static vfs_node_t *inotify_pin_fd(struct thread *t, uint64_t fd) {
    if (!t || !t->files || fd >= MAX_FDS) return NULL;
    spinlock_acquire(&t->files->lock);
    if (fd >= t->files->capacity) {
        spinlock_release(&t->files->lock);
        return NULL;
    }
    vfs_node_t *node = t->files->fds[fd];
    if (!node || node == FD_RESERVED || node->read != inotify_read) node = NULL;
    else vfs_node_ref(node);
    spinlock_release(&t->files->lock);
    return node;
}

static uint64_t inotify_create(uint64_t flags) {
    struct thread *t = sched_get_current();
    if (!t) return (uint64_t)-1;

    /* Reserve the fd and allocate the node before claiming a pool slot.
     * Failed allocations must not permanently consume inotify instances. */
    int fd = alloc_fd(t);
    if (fd < 0) return (uint64_t)-24;
    vfs_node_t *node = kmalloc(sizeof(vfs_node_t));
    if (!node) {
        fd_release_reserved(t, fd);
        return (uint64_t)-12;
    }
    inotify_instance_t *instance = kmalloc_fallback(sizeof(inotify_instance_t));
    if (!instance) {
        kfree(node);
        fd_release_reserved(t, fd);
        return (uint64_t)-12;
    }
    memset(instance, 0, sizeof(*instance));
    spinlock_init(&instance->lock);
    wait_queue_init(&instance->wq);

    int slot = -1;
    spinlock_acquire(&inotify_pool_lock);
    for (int i = 0; i < MAX_INOTIFY_INSTANCES; i++) {
        if (inotify_instances[i] == NULL) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        spinlock_release(&inotify_pool_lock);
        kfree(instance);
        kfree(node);
        fd_release_reserved(t, fd);
        return (uint64_t)-23;
    }
    /* Zero is the free-slot marker, including after ID wraparound. */
    if (!next_instance_id) next_instance_id = 1;
    uint32_t id = next_instance_id++;
    __atomic_store_n(&instance->instance_id, id, __ATOMIC_RELEASE);
    __atomic_store_n(&inotify_instances[slot], instance, __ATOMIC_RELEASE);
    spinlock_release(&inotify_pool_lock);

    vfs_node_init(node);
    node->flags = FS_CHARDEV | FS_POLL_NOTIFIES;
    node->mask  = 0600;
    node->impl  = instance->instance_id;
    node->device = instance;
    instance->node = node;
    node->close = inotify_close;
    node->ops = &aio_anon_node_ops;
    node->poll = inotify_poll;
    node->read = inotify_read;
    node->ioctl = inotify_ioctl;
    node->wait_queue = &instance->wq;
    node->name[0] = '\0';
    strcat(node->name, "inotify");

    spinlock_acquire(&t->files->lock);
    t->files->fd_offsets[fd] = 0;
    t->files->fd_flags[fd] = (flags & O_NONBLOCK) |
                     ((flags & O_CLOEXEC) ? FD_FLAGS_CLOEXEC_BIT : 0);
    t->files->fds[fd] = node;
    fd_path_set(t, fd, "inotify");
    spinlock_release(&t->files->lock);

    klog_debug_puts("[INOTIFY_INIT] Created instance ");
    klog_debug_uint64(instance->instance_id);
    klog_debug_puts(" with fd="); klog_debug_uint64(fd); klog_debug_puts("\n");
    return fd;
}

static uint64_t sys_inotify_init(uint64_t a1, uint64_t a2, uint64_t a3,
                                  uint64_t a4, uint64_t a5, uint64_t a6) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return inotify_create(0);
}

static uint64_t sys_inotify_init1(uint64_t flags, uint64_t a2, uint64_t a3,
                                   uint64_t a4, uint64_t a5, uint64_t a6) {
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    /* IN_NONBLOCK and IN_CLOEXEC are defined to be O_NONBLOCK and O_CLOEXEC. */
    if (flags & ~(uint64_t)(O_CLOEXEC | O_NONBLOCK))
        return (uint64_t)-22; // EINVAL
    /* Set close-on-exec before publishing the fd: a concurrent fork/exec
     * must not inherit an instance requested with IN_CLOEXEC. */
    return inotify_create(flags);
}

static uint64_t sys_inotify_add_watch(uint64_t fd, uint64_t pathname,
                                       uint64_t mask_arg, uint64_t a4,
                                       uint64_t a5, uint64_t a6) {
    (void)a4; (void)a5; (void)a6;
    struct thread *t = sched_get_current();
    vfs_node_t *node = inotify_pin_fd(t, fd);
    if (!node) return (uint64_t)-9;
    uint32_t mask = (uint32_t)mask_arg;
    int64_t result = -22;
    vfs_node_t *target = NULL;
    char path[4096];
    if (!(mask & IN_ALL_EVENTS) || ((mask & IN_MASK_ADD) && (mask & IN_MASK_CREATE))) goto out;
    long len = strncpy_from_user(path, (const char *)pathname, sizeof(path));
    if (len < 0) { result = -14; goto out; }
    if (len >= (long)sizeof(path)) { result = -36; goto out; }
    if (!len) { result = -2; goto out; }
    vfs_node_t *base = t->cwd_node ? t->cwd_node : fs_root;
    while (len > 1 && path[len - 1] == '/') path[--len] = 0;
    if ((mask & IN_DONT_FOLLOW) && strcmp(path, "/")) {
        char *last = strrchr(path, '/');
        vfs_node_t *parent;
        const char *name;
        if (last) {
            name = last + 1;
            *last = 0;
            parent = vfs_resolve_path_at(base, last == path ? "/" : path);
        } else {
            name = path; parent = base; vfs_node_ref(parent);
        }
        if (parent) { target = vfs_finddir(parent, (char *)name); vfs_close(parent); }
    } else target = vfs_resolve_path_at(base, path);
    if (!target) { result = -2; goto out; }
    if ((mask & IN_ONLYDIR) && (target->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
        result = -20; goto out;
    }
    if (!vfs_access(target, 4)) { result = -13; goto out; }
    inotify_instance_t *instance = node->device;
    spinlock_acquire(&instance->lock);
    for (unsigned i = 0; i < instance->num_watches; i++) {
        inotify_watch_t *watch = &instance->watches[i];
        if (!inotify_same_target(watch->target, target)) continue;
        if (mask & IN_MASK_CREATE) result = -17;
        else {
            watch->mask = (mask & IN_MASK_ADD) ? watch->mask | mask : mask;
            result = watch->wd;
        }
        goto unlock;
    }
    if (instance->num_watches == MAX_INOTIFY_WATCHES) { result = -28; goto unlock; }
    inotify_watch_t *watch = &instance->watches[instance->num_watches++];
    uint32_t wd = __atomic_add_fetch(&next_watch_id, 1, __ATOMIC_RELAXED) & 0x7fffffff;
    if (!wd) wd = __atomic_add_fetch(&next_watch_id, 1, __ATOMIC_RELAXED) & 0x7fffffff;
    watch->wd = wd; watch->mask = mask; watch->target = target;
    target = NULL; /* watch owns the resolver's reference */
    result = wd;
unlock:
    spinlock_release(&instance->lock);
out:
    if (target) vfs_close(target);
    vfs_close(node);
    return (uint64_t)result;
}

static uint64_t sys_inotify_rm_watch(uint64_t fd, uint64_t wd,
                                      uint64_t a3, uint64_t a4,
                                      uint64_t a5, uint64_t a6) {
    (void)a3; (void)a4; (void)a5; (void)a6;
    struct thread *t = sched_get_current();
    vfs_node_t *node = inotify_pin_fd(t, fd), *release = NULL;
    if (!node) return (uint64_t)-9;
    inotify_instance_t *instance = node->device;
    spinlock_acquire(&instance->lock);
    for (unsigned i = 0; i < instance->num_watches; i++) {
        if (instance->watches[i].wd != (uint32_t)wd) continue;
        release = instance->watches[i].target;
        inotify_enqueue(instance, wd, IN_IGNORED, NULL, 0);
        instance->watches[i] = instance->watches[--instance->num_watches];
        break;
    }
    spinlock_release(&instance->lock);
    if (release) {
        wait_queue_wake_all(&instance->wq);
        epoll_notify_event(node, POLLIN);
        vfs_close(release);
    }
    vfs_close(node);
    return release ? 0 : (uint64_t)-22;
}

// ---------------------------------------------------------------------------
// memfd_create
// ---------------------------------------------------------------------------

#define MFD_CLOEXEC       0x0001U
#define MFD_ALLOW_SEALING 0x0002U
#define MFD_HUGETLB       0x0004U
#define MFD_NOEXEC_SEAL   0x0008U
#define MFD_EXEC          0x0010U

static uint64_t sys_memfd_create(uint64_t name_ptr, uint64_t flags_arg,
                                  uint64_t a2, uint64_t a3, uint64_t a4,
                                  uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct thread *t = sched_get_current();
    if (!t) return (uint64_t)-1;

    int fd = alloc_fd(t);
    if (fd < 0) return (uint64_t)-24;

    char node_name[128];
    if (name_ptr && is_user_ptr(name_ptr)) {
        char kname[120];
        long n = strncpy_from_user(kname, (const char *)name_ptr, sizeof(kname));
        if (n < 0)
            return (uint64_t)-14;
        kname[sizeof(kname) - 1] = '\0';
        strncpy(node_name, "memfd:", 7);
        strncat(node_name, kname, sizeof(node_name) - 8);
        node_name[sizeof(node_name) - 1] = '\0';
    } else {
        strcpy(node_name, "memfd:(anonymous)");
    }

    vfs_node_t *node = tmpfs_create_memfd(node_name);
    if (!node) return (uint64_t)-12;
    node->uid = t->fsuid;
    node->gid = t->fsgid;
    /* Linux shmem_file_setup() creates memfds executable (0777) by default
     * and when MFD_EXEC is passed, stripping execute bits only for
     * MFD_NOEXEC_SEAL. AppImage runtimes rely on execve(/proc/self/fd/N). */
    node->mask = (flags_arg & MFD_NOEXEC_SEAL) ? 0666 : 0777;

    t->files->fds[fd]        = node;
    t->files->fd_offsets[fd] = 0;
    /* Set the descriptor flags explicitly: the slot may still hold the flags of
     * whatever descriptor number was reused. */
    t->files->fd_flags[fd]   = O_RDWR | ((flags_arg & MFD_CLOEXEC) ? FD_FLAGS_CLOEXEC_BIT : 0);
    fd_path_set(t, fd, node_name);

    return (uint64_t)fd;
}

void syscall_register_aio(void) {
    syscall_register(SYS_EVENTFD2,         sys_eventfd2);
    syscall_register(SYS_TIMERFD_CREATE,   sys_timerfd_create);
    syscall_register(SYS_TIMERFD_SETTIME,  sys_timerfd_settime);
    syscall_register(SYS_TIMERFD_GETTIME,  sys_timerfd_gettime);
    syscall_register(SYS_PIPE,             sys_pipe);
    syscall_register(SYS_PIPE2,            sys_pipe2);
    syscall_register(SYS_TEE,              sys_tee);
    syscall_register(SYS_INOTIFY_INIT,     sys_inotify_init);
    syscall_register(SYS_INOTIFY_INIT1,    sys_inotify_init1);
    syscall_register(SYS_INOTIFY_ADD_WATCH, sys_inotify_add_watch);
    syscall_register(SYS_INOTIFY_RM_WATCH,  sys_inotify_rm_watch);
    syscall_register(SYS_MEMFD_CREATE,     sys_memfd_create);
}
