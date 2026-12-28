// sys_aio.c — eventfd2, timerfd_create/settime/gettime and the inotify globals.

#include "sys_aio_internal.h"

// ---------------------------------------------------------------------------
// inotify globals (shared via sys_io_shared.h extern declarations)
// ---------------------------------------------------------------------------

inotify_instance_t *inotify_instances[MAX_INOTIFY_INSTANCES];
uint32_t next_instance_id = 1;
uint32_t next_watch_id    = 1;

/* These descriptors live in anon_inodefs, regardless of their vnode type.
 * In particular, inotify is a character vnode and eventfd/timerfd are file
 * vnodes, so sys_fstatfs cannot classify them through FS_EPOLL's fallback. */
static int aio_anon_statfs(vfs_node_t *node, struct statfs_buf *buf) {
    (void)node;
    if (!buf) return -14;
    memset(buf, 0, sizeof(*buf));
    buf->f_type = 0x09041934; /* ANON_INODE_FS_MAGIC */
    buf->f_bsize = 4096;
    buf->f_frsize = 4096;
    buf->f_namelen = 255;
    return 0;
}

const struct vfs_node_ops aio_anon_node_ops = {
    .statfs = aio_anon_statfs,
};

// ---------------------------------------------------------------------------
// eventfd2
// ---------------------------------------------------------------------------

#define EFD_SEMAPHORE 1
#define EFD_CLOEXEC   02000000
#define EFD_NONBLOCK  04000

typedef struct {
    uint64_t    counter;
    uint32_t    flags;
    wait_queue_t wq;
    spinlock_t  lock;
    /* Kernel hook, called after each signal or write (see asc_eventfd_set_notify). */
    void        (*notify)(void *arg);
    void       *notify_arg;
} eventfd_ctx_t;

static uint32_t eventfd_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                              uint8_t *buffer) {
    (void)offset;
    if (size < 8) return (uint32_t)-22;
    eventfd_ctx_t *ctx = (eventfd_ctx_t *)node->device;
    if (!ctx) return (uint32_t)-22;

    struct thread *t = sched_get_current();

    spinlock_acquire(&ctx->lock);
    while (ctx->counter == 0) {
        if (aio_is_nonblock(t, node)) {
            spinlock_release(&ctx->lock);
            return (uint32_t)-11;
        }
        wait_queue_entry_t entry = {.thread = t, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
        t->state = THREAD_BLOCKED;
        wait_queue_add(&ctx->wq, &entry);
        bool interrupted = thread_has_pending_signal(t);
        if (ctx->counter != 0 || interrupted) {
            t->state = THREAD_RUNNING;
            spinlock_release(&ctx->lock);
            wait_queue_remove(&ctx->wq, &entry);
            t->state = THREAD_RUNNING;
            if (interrupted) return (uint32_t)-512; /* ERESTARTSYS */
            spinlock_acquire(&ctx->lock);
            continue;
        }
        spinlock_release(&ctx->lock);
        sched_yield();
        t->state = THREAD_RUNNING;
        wait_queue_remove(&ctx->wq, &entry);
        spinlock_acquire(&ctx->lock);
    }
    uint64_t val;
    if (ctx->flags & EFD_SEMAPHORE) { val = 1; ctx->counter -= 1; }
    else { val = ctx->counter; ctx->counter = 0; }
    spinlock_release(&ctx->lock);
    if (is_user_ptr((uint64_t)buffer)) {
        if (copy_to_user(buffer, &val, 8) != 0) return (uint32_t)-14;
    } else {
        memcpy(buffer, &val, 8);
    }
    return 8;
}

static uint32_t eventfd_write(vfs_node_t *node, uint32_t offset, uint32_t size,
                               uint8_t *buffer) {
    (void)offset;
    if (size < 8) return (uint32_t)-22;
    eventfd_ctx_t *ctx = (eventfd_ctx_t *)node->device;
    if (!ctx) return (uint32_t)-22;

    uint64_t val = 0;
    if (is_user_ptr((uint64_t)buffer)) {
        if (copy_from_user(&val, buffer, 8) != 0) return (uint32_t)-14;
    } else {
        memcpy(&val, buffer, 8);
    }
    if (val == 0xffffffffffffffffULL) return (uint32_t)-22;

    spinlock_acquire(&ctx->lock);
    if (0xfffffffffffffffeULL - ctx->counter < val) {
        spinlock_release(&ctx->lock);
        return (uint32_t)-22; // overflow
    }
    ctx->counter += val;
    void (*notify)(void *) = ctx->notify;
    void *notify_arg = ctx->notify_arg;
    spinlock_release(&ctx->lock);

    wait_queue_wake_all(&ctx->wq);
    extern void epoll_notify_event(struct vfs_node *node, uint32_t events);
    epoll_notify_event(node, 0x0001);
    if (notify)
        notify(notify_arg);
    return 8;
}

static int eventfd_poll(vfs_node_t *node, int events) {
    eventfd_ctx_t *ctx = (eventfd_ctx_t *)node->device;
    if (!ctx) return 0;
    int revents = 0;
    spinlock_acquire(&ctx->lock);
    if (ctx->counter > 0)                       revents |= POLLIN;
    if (ctx->counter < 0xfffffffffffffffeULL)    revents |= POLLOUT;
    if (ctx->counter == UINT64_MAX)             revents |= POLLERR;
    spinlock_release(&ctx->lock);
    return revents & (events | POLLERR);
}

int asc_eventfd_get(int fd, void **result) {
    vfs_node_t *node = asc_vfs_fd_get_node(fd);
    if (!node)
        return -9; /* EBADF */
    if (node->read != eventfd_read || !node->device) {
        vfs_close(node);
        return -22; /* EINVAL */
    }
    *result = node;
    return 0;
}

void asc_eventfd_put(void *node) {
    vfs_close(node);
}

void asc_eventfd_signal(void *opaque, unsigned int mask) {
    vfs_node_t *node = opaque;
    eventfd_ctx_t *ctx = node->device;
    spinlock_acquire(&ctx->lock);
    /* Kernel notifications may saturate the counter; they must never wrap
     * it to zero and lose readiness. Userspace reads drain the overflow. */
    if (ctx->counter != UINT64_MAX)
        ctx->counter++;
    bool overflow = ctx->counter == UINT64_MAX;
    void (*notify)(void *) = ctx->notify;
    void *notify_arg = ctx->notify_arg;
    spinlock_release(&ctx->lock);
    wait_queue_wake_all(&ctx->wq);
    epoll_notify_event(node, POLLIN | mask | (overflow ? POLLERR : 0));
    if (notify)
        notify(notify_arg);
}

/* Registers fn(arg) to run after every signal and write on this eventfd, for
 * the kernel's own users (irqfd).  fn runs without the eventfd lock held.  One
 * hook per eventfd: a second one fails with -EBUSY (-16). */
int asc_eventfd_set_notify(void *opaque, void (*fn)(void *arg), void *arg) {
    vfs_node_t *node = opaque;
    eventfd_ctx_t *ctx = node->device;
    if (!ctx)
        return -9; /* EBADF */
    spinlock_acquire(&ctx->lock);
    int err = ctx->notify ? -16 : 0;
    if (!err) {
        ctx->notify = fn;
        ctx->notify_arg = arg;
    }
    spinlock_release(&ctx->lock);
    return err;
}

void asc_eventfd_clear_notify(void *opaque) {
    vfs_node_t *node = opaque;
    eventfd_ctx_t *ctx = node->device;
    if (!ctx)
        return;
    spinlock_acquire(&ctx->lock);
    ctx->notify = NULL;
    ctx->notify_arg = NULL;
    spinlock_release(&ctx->lock);
}

static void eventfd_close(vfs_node_t *node) {
    if (node && node->device) {
        eventfd_ctx_t *ctx = (eventfd_ctx_t *)node->device;
        /* Detach every waiter before the context goes away: the waker clears
         * each entry's queue back-pointer, so a thread that was parked here
         * (or is cleaned up later at exit) never dereferences freed memory. */
        wait_queue_wake_all(&ctx->wq);
        kfree(ctx);
        node->device = NULL;
    }
}

uint64_t sys_eventfd2(uint64_t initval, uint64_t flags, uint64_t a2,
                              uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct thread *t = sched_get_current();
    if (!t) return (uint64_t)-1;
    /* EFD_CLOEXEC is a descriptor flag, not a status flag (see pipe2). */
    if (flags & ~(uint64_t)(EFD_CLOEXEC | EFD_NONBLOCK | EFD_SEMAPHORE))
        return (uint64_t)-22; // EINVAL

    int fd = alloc_fd(t);
    if (fd < 0) return (uint64_t)-24;

    vfs_node_t *node = kmalloc(sizeof(vfs_node_t));
    if (!node) return (uint64_t)-12;
    vfs_node_init(node);
    strncpy(node->name, "eventfd", sizeof(node->name) - 1);

    eventfd_ctx_t *ctx = kmalloc(sizeof(eventfd_ctx_t));
    if (!ctx) { kfree(node); return (uint64_t)-12; }
    memset(ctx, 0, sizeof(eventfd_ctx_t));
    ctx->counter = initval;
    ctx->flags   = flags;
    spinlock_init(&ctx->lock);
    wait_queue_init(&ctx->wq);

    node->flags      = FS_FILE | FS_POLL_NOTIFIES;
    node->device     = ctx;
    node->read       = eventfd_read;
    node->write      = eventfd_write;
    node->poll       = eventfd_poll;
    node->close      = eventfd_close;
    node->ops        = &aio_anon_node_ops;
    node->wait_queue = &ctx->wq;

    t->files->fds[fd]        = node;
    t->files->fd_offsets[fd] = 0;
    t->files->fd_flags[fd]   = O_RDWR |
                        (flags & EFD_NONBLOCK ? O_NONBLOCK : 0) |
                        (flags & EFD_CLOEXEC ? FD_FLAGS_CLOEXEC_BIT : 0);
    fd_path_set(t, fd, "anon_inode:[eventfd]");
    return fd;
}

// ---------------------------------------------------------------------------
// timerfd
// ---------------------------------------------------------------------------

#define TFD_NONBLOCK 04000
#define TFD_CLOEXEC  02000000

typedef struct {
    uint32_t     clockid;
    uint32_t     flags;
    uint64_t     interval_sec;
    uint64_t     interval_nsec;
    uint64_t     expire_ms;     /* 0: disarmed; otherwise in timerfd_tree */
    uint64_t     expirations;
    spinlock_t   lock;
    wait_queue_t wq;
    struct vfs_node *node;
    struct rb_node rb;
} timerfd_ctx_t;

/* Longest time in seconds, as KTIME_SEC_MAX on Linux; keeps the milliseconds
 * below far away from overflow. */
#define TIMERFD_SEC_MAX 9223372036ULL
/* Timers handled in one interrupt; the rest follow a millisecond later. */
#define TIMERFD_TICK_BATCH 64

/* Armed timers by expiry. Every CPU looks here on every tick, so the first
 * expiry is also kept in timerfd_next_ms (0: none), which needs no lock.
 * Lock order: timerfd_lock, then ctx->lock. Both are needed to change
 * expire_ms or an interval, either one to read them. */
static struct rb_root timerfd_tree;
static spinlock_t timerfd_lock = SPINLOCK_INIT;
static uint64_t timerfd_next_ms;

static void timerfd_update_next_locked(void) {
    timerfd_ctx_t *first = rb_entry_safe(rb_first(&timerfd_tree), timerfd_ctx_t, rb);
    __atomic_store_n(&timerfd_next_ms, first ? first->expire_ms : 0, __ATOMIC_RELEASE);
}

static void timerfd_set_expiry_locked(timerfd_ctx_t *ctx, uint64_t expire_ms) {
    if (ctx->expire_ms)
        rb_erase(&ctx->rb, &timerfd_tree);
    ctx->expire_ms = expire_ms;
    if (!expire_ms)
        return;
    struct rb_node **link = &timerfd_tree.rb_node, *parent = NULL;
    while (*link) {
        parent = *link;
        /* Equal ones go right: first armed, first served. */
        link = expire_ms < rb_entry(parent, timerfd_ctx_t, rb)->expire_ms
                   ? &parent->rb_left : &parent->rb_right;
    }
    rb_link_node(&ctx->rb, parent, link);
    rb_insert_color(&ctx->rb, &timerfd_tree);
}

static uint64_t timerfd_interval_ms(const timerfd_ctx_t *ctx) {
    if (!ctx->interval_sec && !ctx->interval_nsec)
        return 0;
    uint64_t ms = ctx->interval_sec * 1000 + ctx->interval_nsec / 1000000;
    return ms ? ms : 1;
}

void timerfd_tick(void) {
    uint64_t next = __atomic_load_n(&timerfd_next_ms, __ATOMIC_ACQUIRE);
    if (!next)
        return;
    uint64_t now = lapic_timer_get_ms();
    /* Every timer IRQ consumes the LAPIC's one-shot arm, even if it was a
     * scheduler deadline earlier than this timerfd. Retain the earliest
     * outstanding expiry on every tick, not only when a timer expires. */
    if (now < next) {
        lapic_timer_rearm_if_earlier(next);
        return;
    }
    if (!spinlock_try_acquire(&timerfd_lock)) {
        lapic_timer_rearm_if_earlier(now + 1);
        return;
    }
    struct rb_node *first;
    for (int i = 0; i < TIMERFD_TICK_BATCH && (first = rb_first(&timerfd_tree)); i++) {
        timerfd_ctx_t *ctx = rb_entry(first, timerfd_ctx_t, rb);
        if (now < ctx->expire_ms)
            break;
        spinlock_acquire(&ctx->lock);
        uint64_t count = 1, again = 0, iv = timerfd_interval_ms(ctx);
        if (iv) {
            count += (now - ctx->expire_ms) / iv;
            again = ctx->expire_ms + count * iv;
        }
        timerfd_set_expiry_locked(ctx, again);
        ctx->expirations += count;
        spinlock_release(&ctx->lock);
        /* timerfd_lock keeps the node: timerfd_close() takes it first. */
        epoll_notify_event(ctx->node, POLLIN);
        wait_queue_wake_all(&ctx->wq);
    }
    timerfd_update_next_locked();
    next = timerfd_next_ms;
    spinlock_release(&timerfd_lock);
    if (next)
        lapic_timer_rearm_if_earlier(next > now ? next : now + 1);
}

static uint32_t timerfd_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                              uint8_t *buffer) {
    (void)offset;
    if (size < 8) return (uint32_t)-22;
    timerfd_ctx_t *ctx = (timerfd_ctx_t *)node->device;
    if (!ctx) return (uint32_t)-22;

    spinlock_acquire(&ctx->lock);
    while (ctx->expirations == 0) {
        struct thread *t = sched_get_current();
        if (aio_is_nonblock(t, node)) {
            spinlock_release(&ctx->lock);
            return (uint32_t)-11;
        }
        wait_queue_entry_t entry = {.thread = t, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
        t->state = THREAD_BLOCKED;
        wait_queue_add(&ctx->wq, &entry);
        bool interrupted = thread_has_pending_signal(t);
        if (ctx->expirations != 0 || interrupted) {
            t->state = THREAD_RUNNING;
            spinlock_release(&ctx->lock);
            wait_queue_remove(&ctx->wq, &entry);
            t->state = THREAD_RUNNING;
            if (interrupted) return (uint32_t)-512; /* ERESTARTSYS */
            spinlock_acquire(&ctx->lock);
            continue;
        }
        spinlock_release(&ctx->lock);
        sched_yield();
        t->state = THREAD_RUNNING;
        wait_queue_remove(&ctx->wq, &entry);
        spinlock_acquire(&ctx->lock);
    }
    uint64_t val = ctx->expirations;
    ctx->expirations = 0;
    spinlock_release(&ctx->lock);
    memcpy(buffer, &val, 8);
    return 8;
}

static int timerfd_poll(vfs_node_t *node, int events) {
    timerfd_ctx_t *ctx = (timerfd_ctx_t *)node->device;
    if (!ctx) return 0;
    int revents = 0;
    spinlock_acquire(&ctx->lock);
    if (ctx->expirations > 0) revents |= POLLIN;
    spinlock_release(&ctx->lock);
    return revents & events;
}

static void timerfd_close(vfs_node_t *node) {
    if (node && node->device) {
        timerfd_ctx_t *ctx = (timerfd_ctx_t *)node->device;
        spinlock_acquire(&timerfd_lock);
        timerfd_set_expiry_locked(ctx, 0);
        timerfd_update_next_locked();
        spinlock_release(&timerfd_lock);
        wait_queue_wake_all(&ctx->wq);
        ctx->node = NULL;
        kfree(ctx);
        node->device = NULL;
    }
}

uint64_t sys_timerfd_create(uint64_t clockid, uint64_t flags,
                                    uint64_t a2, uint64_t a3, uint64_t a4,
                                    uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct thread *t = sched_get_current();
    if (!t) return (uint64_t)-1;
    if (clockid != 0 && clockid != 1 && clockid != 7) return (uint64_t)-22;
    if (flags & ~(uint64_t)(TFD_NONBLOCK | TFD_CLOEXEC))  return (uint64_t)-22;

    int fd = alloc_fd(t);
    if (fd < 0) return (uint64_t)-24;

    timerfd_ctx_t *ctx = kmalloc(sizeof(timerfd_ctx_t));
    if (!ctx) { fd_release_reserved(t, fd); return (uint64_t)-12; }
    memset(ctx, 0, sizeof(timerfd_ctx_t));
    ctx->clockid = (uint32_t)clockid;
    ctx->flags   = (uint32_t)flags;
    spinlock_init(&ctx->lock);
    wait_queue_init(&ctx->wq);

    vfs_node_t *node = kmalloc(sizeof(vfs_node_t));
    if (!node) { kfree(ctx); fd_release_reserved(t, fd); return (uint64_t)-12; }
    vfs_node_init(node);
    node->flags      = FS_FILE | FS_POLL_NOTIFIES;
    node->device     = ctx;
    node->read       = timerfd_read;
    node->poll       = timerfd_poll;
    node->close      = timerfd_close;
    node->ops        = &aio_anon_node_ops;
    node->wait_queue = &ctx->wq;
    ctx->node        = node;

    t->files->fds[fd]        = node;
    t->files->fd_offsets[fd] = 0;
    uint64_t fd_flags_val = 0;
    if (flags & TFD_NONBLOCK) fd_flags_val |= O_NONBLOCK;
    if (flags & TFD_CLOEXEC)  fd_flags_val |= FD_FLAGS_CLOEXEC_BIT;
    t->files->fd_flags[fd] = fd_flags_val;
    return (uint64_t)fd;
}

struct itimerspec {
    uint64_t it_interval_sec;
    uint64_t it_interval_nsec;
    uint64_t it_value_sec;
    uint64_t it_value_nsec;
};

/* Pinned timerfd node, or NULL with *err set. */
static vfs_node_t *timerfd_get(uint64_t fd, uint64_t *err) {
    vfs_node_t *node = fd_node_get(sched_get_current(), fd);
    *err = (uint64_t)-9;
    if (node && node->read != timerfd_read) {
        vfs_close(node);
        node = NULL;
        *err = (uint64_t)-22;
    }
    return node;
}

static void timerfd_get_time_locked(const timerfd_ctx_t *ctx, struct itimerspec *out) {
    memset(out, 0, sizeof(*out));
    out->it_interval_sec  = ctx->interval_sec;
    out->it_interval_nsec = ctx->interval_nsec;
    if (!ctx->expire_ms)
        return;
    uint64_t now = lapic_timer_get_ms();
    if (now >= ctx->expire_ms) {
        out->it_value_nsec = 1; /* due, but not reported yet */
    } else {
        uint64_t left = ctx->expire_ms - now;
        out->it_value_sec  = left / 1000;
        out->it_value_nsec = (left % 1000) * 1000000;
    }
}

static uint64_t timerfd_expiry_ms(const timerfd_ctx_t *ctx, const struct itimerspec *nv,
                                  bool absolute) {
    extern uint64_t rtc_get_boot_timestamp(void);
    if (!nv->it_value_sec && !nv->it_value_nsec)
        return 0;
    uint64_t now_ns = lapic_timer_get_ns(), now = now_ns / 1000000;
    uint64_t value = nv->it_value_sec * 1000 + nv->it_value_nsec / 1000000;
    if (!absolute) {
        /* Round the deadline up so a one-shot cannot fire before the
         * requested interval has elapsed on the userspace clock. */
        uint64_t fraction = now_ns % 1000000 + nv->it_value_nsec % 1000000;
        return now + value + (fraction + 999999) / 1000000;
    }
    value += (nv->it_value_nsec % 1000000) != 0;
    uint64_t clock = now;
    if (ctx->clockid == 0)
        clock += rtc_get_boot_timestamp() * 1000;
    return value <= clock ? now + 1 : now + (value - clock);
}

uint64_t sys_timerfd_settime(uint64_t fd, uint64_t flags_arg,
                                     uint64_t new_value_ptr,
                                     uint64_t old_value_ptr, uint64_t a4,
                                     uint64_t a5) {
    (void)a4; (void)a5;
    struct itimerspec nv, old;
    if (!new_value_ptr ||
        !is_user_range((const void *)new_value_ptr, sizeof(nv)) ||
        copy_from_user(&nv, (const void *)new_value_ptr, sizeof(nv)) != 0)
        return (uint64_t)-14;
    if ((int64_t)nv.it_value_sec < 0 || nv.it_value_nsec >= 1000000000ULL ||
        (int64_t)nv.it_interval_sec < 0 || nv.it_interval_nsec >= 1000000000ULL)
        return (uint64_t)-22;
    if (nv.it_value_sec > TIMERFD_SEC_MAX)
        nv.it_value_sec = TIMERFD_SEC_MAX;
    if (nv.it_interval_sec > TIMERFD_SEC_MAX)
        nv.it_interval_sec = TIMERFD_SEC_MAX;

    uint64_t err;
    vfs_node_t *node = timerfd_get(fd, &err);
    if (!node)
        return err;
    timerfd_ctx_t *ctx = (timerfd_ctx_t *)node->device;

    spinlock_acquire(&timerfd_lock);
    spinlock_acquire(&ctx->lock);
    timerfd_get_time_locked(ctx, &old);
    uint64_t expire = timerfd_expiry_ms(ctx, &nv, flags_arg & 1 /* TFD_TIMER_ABSTIME */);
    ctx->interval_sec  = nv.it_interval_sec;
    ctx->interval_nsec = nv.it_interval_nsec;
    ctx->expirations   = 0;
    timerfd_set_expiry_locked(ctx, expire);
    timerfd_update_next_locked();
    spinlock_release(&ctx->lock);
    spinlock_release(&timerfd_lock);
    if (expire)
        lapic_timer_rearm_if_earlier(expire);
    vfs_close(node);

    if (old_value_ptr &&
        (!is_user_range((const void *)old_value_ptr, sizeof(old)) ||
         copy_to_user((void *)old_value_ptr, &old, sizeof(old)) != 0))
        return (uint64_t)-14;
    return 0;
}

uint64_t sys_timerfd_gettime(uint64_t fd, uint64_t curr_value_ptr,
                                     uint64_t a2, uint64_t a3, uint64_t a4,
                                     uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    uint64_t err;
    vfs_node_t *node = timerfd_get(fd, &err);
    if (!node)
        return err;
    timerfd_ctx_t *ctx = (timerfd_ctx_t *)node->device;
    struct itimerspec cv;
    spinlock_acquire(&ctx->lock);
    timerfd_get_time_locked(ctx, &cv);
    spinlock_release(&ctx->lock);
    vfs_close(node);
    if (!curr_value_ptr ||
        !is_user_range((const void *)curr_value_ptr, sizeof(cv)) ||
        copy_to_user((void *)curr_value_ptr, &cv, sizeof(cv)) != 0)
        return (uint64_t)-14;
    return 0;
}
#define PIPE_BUF_MASK (PIPE_BUF_SIZE - 1)
