// sys_aio.c — Async / event I/O syscalls:
//   eventfd2, timerfd_create/settime/gettime, pipe, pipe2, tee,
//   inotify_init, inotify_init1, inotify_add_watch,
//   memfd_create
#include <ascension/syscalls/sys_io_shared.h>
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/ramfs.h>
#include <ascension/fs/tmpfs.h>
#include <ascension/fs/vfs.h>
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include <ascension/syscalls/syscall.h>
#include <ascension/socket/epoll.h>
#include <linuxkpi/native_eventfd.h>
#include <linuxkpi/native_vfs.h>
#include <stdint.h>

// ---------------------------------------------------------------------------
// inotify globals (shared via sys_io_shared.h extern declarations)
// ---------------------------------------------------------------------------

inotify_instance_t *inotify_instances[MAX_INOTIFY_INSTANCES];
static spinlock_t inotify_pool_lock = SPINLOCK_INIT;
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
    int fd = -1;
    if (t) {
        for (uint32_t i = 0; i < t->fd_capacity; i++) {
            if (t->fds[i] == node) { fd = (int)i; break; }
        }
    }

    spinlock_acquire(&ctx->lock);
    while (ctx->counter == 0) {
        if (fd != -1 && (t->fd_flags[fd] & 0x800)) {
            spinlock_release(&ctx->lock);
            return (uint32_t)-11;
        }
        wait_queue_entry_t entry = {.thread = t, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
        t->state = THREAD_BLOCKED;
        wait_queue_add(&ctx->wq, &entry);
        if (ctx->counter != 0) {
            t->state = THREAD_RUNNING;
            spinlock_release(&ctx->lock);
            wait_queue_remove(&ctx->wq, &entry);
            t->state = THREAD_RUNNING;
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

static uint64_t sys_eventfd2(uint64_t initval, uint64_t flags, uint64_t a2,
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

    node->flags      = FS_FILE;
    node->device     = ctx;
    node->read       = eventfd_read;
    node->write      = eventfd_write;
    node->poll       = eventfd_poll;
    node->close      = eventfd_close;
    node->statfs     = aio_anon_statfs;
    node->wait_queue = &ctx->wq;

    t->fds[fd]        = node;
    t->fd_offsets[fd] = 0;
    t->fd_flags[fd]   = O_RDWR |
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
    uint64_t     expire_ms;
    uint64_t     expirations;
    spinlock_t   lock;
    wait_queue_t wq;
    struct vfs_node *node;
} timerfd_ctx_t;

#define TIMERFD_MAX 64
static timerfd_ctx_t *timerfd_table[TIMERFD_MAX];
static spinlock_t timerfd_table_lock = SPINLOCK_INIT;
static volatile uint32_t timerfd_active_count = 0;

static void timerfd_register(timerfd_ctx_t *ctx) {
    spinlock_acquire(&timerfd_table_lock);
    for (int i = 0; i < TIMERFD_MAX; i++) {
        if (!timerfd_table[i]) {
            timerfd_table[i] = ctx;
            __atomic_fetch_add(&timerfd_active_count, 1, __ATOMIC_RELAXED);
            break;
        }
    }
    spinlock_release(&timerfd_table_lock);
}

static void timerfd_unregister(timerfd_ctx_t *ctx) {
    spinlock_acquire(&timerfd_table_lock);
    for (int i = 0; i < TIMERFD_MAX; i++) {
        if (timerfd_table[i] == ctx) {
            timerfd_table[i] = NULL;
            if (timerfd_active_count)
                __atomic_fetch_sub(&timerfd_active_count, 1, __ATOMIC_RELAXED);
            break;
        }
    }
    spinlock_release(&timerfd_table_lock);
}

void timerfd_tick(void) {
    if (__atomic_load_n(&timerfd_active_count, __ATOMIC_RELAXED) == 0)
        return;
    uint64_t now = lapic_timer_get_ms(), next = 0;
    /* Every timer IRQ consumes the LAPIC's one-shot arm, even if it was a
     * scheduler deadline earlier than this timerfd. Retain the earliest
     * outstanding expiry on every tick, not only when a timer expires. */
    if (!spinlock_try_acquire(&timerfd_table_lock)) {
        lapic_timer_rearm_if_earlier(now + 1);
        return;
    }
    for (int i = 0; i < TIMERFD_MAX; i++) {
        timerfd_ctx_t *ctx = timerfd_table[i];
        if (!ctx) continue;
        if (!spinlock_try_acquire(&ctx->lock)) {
            if (!next || now + 1 < next) next = now + 1;
            continue;
        }
        bool expired = ctx->expire_ms && now >= ctx->expire_ms;
        if (expired) {
            uint64_t count = 1;
            if (ctx->interval_sec || ctx->interval_nsec) {
                uint64_t iv = ctx->interval_sec * 1000 + ctx->interval_nsec / 1000000;
                if (!iv) iv = 1;
                count += (now - ctx->expire_ms) / iv;
                ctx->expire_ms += count * iv;
            } else ctx->expire_ms = 0;
            ctx->expirations += count;
        }
        if (ctx->expire_ms && (!next || ctx->expire_ms < next)) next = ctx->expire_ms;
        vfs_node_t *node = ctx->node;
        spinlock_release(&ctx->lock);
        if (expired && node) {
            epoll_notify_event(node, POLLIN);
            wait_queue_wake_all(&ctx->wq);
        }
    }
    spinlock_release(&timerfd_table_lock);
    if (next) lapic_timer_rearm_if_earlier(next);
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
        int fd = -1;
        if (t) {
            for (uint32_t i = 0; i < t->fd_capacity; i++) {
                if (t->fds[i] == node) { fd = (int)i; break; }
            }
        }
        if (fd != -1 && (t->fd_flags[fd] & 0x800)) {
            spinlock_release(&ctx->lock);
            return (uint32_t)-11;
        }
        wait_queue_entry_t entry = {.thread = t, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
        t->state = THREAD_BLOCKED;
        wait_queue_add(&ctx->wq, &entry);
        if (ctx->expirations != 0) {
            t->state = THREAD_RUNNING;
            spinlock_release(&ctx->lock);
            wait_queue_remove(&ctx->wq, &entry);
            t->state = THREAD_RUNNING;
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
        timerfd_unregister(ctx);
        wait_queue_wake_all(&ctx->wq);
        ctx->node = NULL;
        kfree(ctx);
        node->device = NULL;
    }
}

static uint64_t sys_timerfd_create(uint64_t clockid, uint64_t flags,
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
    if (!ctx) return (uint64_t)-12;
    memset(ctx, 0, sizeof(timerfd_ctx_t));
    ctx->clockid = (uint32_t)clockid;
    ctx->flags   = (uint32_t)flags;
    spinlock_init(&ctx->lock);
    wait_queue_init(&ctx->wq);

    vfs_node_t *node = kmalloc(sizeof(vfs_node_t));
    if (!node) { kfree(ctx); return (uint64_t)-12; }
    vfs_node_init(node);
    node->flags      = FS_FILE;
    node->device     = ctx;
    node->read       = timerfd_read;
    node->poll       = timerfd_poll;
    node->close      = timerfd_close;
    node->statfs     = aio_anon_statfs;
    node->wait_queue = &ctx->wq;
    ctx->node        = node;
    timerfd_register(ctx);

    t->fds[fd]        = node;
    t->fd_offsets[fd] = 0;
    uint64_t fd_flags_val = 0;
    if (flags & TFD_NONBLOCK) fd_flags_val |= O_NONBLOCK;
    if (flags & TFD_CLOEXEC)  fd_flags_val |= FD_FLAGS_CLOEXEC_BIT;
    t->fd_flags[fd] = fd_flags_val;
    return (uint64_t)fd;
}

struct itimerspec {
    uint64_t it_interval_sec;
    uint64_t it_interval_nsec;
    uint64_t it_value_sec;
    uint64_t it_value_nsec;
};

static uint64_t sys_timerfd_settime(uint64_t fd, uint64_t flags_arg,
                                     uint64_t new_value_ptr,
                                     uint64_t old_value_ptr, uint64_t a4,
                                     uint64_t a5) {
    (void)a4; (void)a5;
    struct thread *t = sched_get_current();
    if (!FD_IN_RANGE(t, fd) || !t->fds[fd]) return (uint64_t)-9;

    vfs_node_t    *node = t->fds[fd];
    timerfd_ctx_t *ctx  = (timerfd_ctx_t *)node->device;
    if (!ctx) return (uint64_t)-22;

    struct itimerspec nv;
    if (!new_value_ptr ||
        !is_user_range((const void *)new_value_ptr, sizeof(nv)) ||
        copy_from_user(&nv, (const void *)new_value_ptr, sizeof(nv)) != 0)
        return (uint64_t)-14;

    if (old_value_ptr) {
        if (!is_user_range((const void *)old_value_ptr, sizeof(struct itimerspec)))
            return (uint64_t)-14;
        struct itimerspec kold = {
            .it_interval_sec  = ctx->interval_sec,
            .it_interval_nsec = ctx->interval_nsec,
            .it_value_sec     = 0,
            .it_value_nsec    = 0,
        };
        if (copy_to_user((void *)old_value_ptr, &kold, sizeof(kold)) != 0)
            return (uint64_t)-14;
    }

    spinlock_acquire(&ctx->lock);
    ctx->interval_sec  = nv.it_interval_sec;
    ctx->interval_nsec = nv.it_interval_nsec;
    ctx->expirations   = 0;

    if (nv.it_value_sec == 0 && nv.it_value_nsec == 0) {
        ctx->expire_ms = 0;
    } else {
        extern uint64_t lapic_timer_get_ms(void);
        extern uint64_t rtc_get_boot_timestamp(void);
        uint64_t now_ns = lapic_timer_get_ns();
        uint64_t lapic_now = now_ns / 1000000;
        uint64_t value_ms  = nv.it_value_sec * 1000 + nv.it_value_nsec / 1000000;
        if (flags_arg & 1) { // TFD_TIMER_ABSTIME
            value_ms += (nv.it_value_nsec % 1000000) != 0;
            if (ctx->clockid == 0) {
                uint64_t boot_unix_ms = rtc_get_boot_timestamp() * 1000;
                uint64_t current_realtime_ms = boot_unix_ms + lapic_now;
                if (value_ms <= current_realtime_ms)
                    ctx->expire_ms = lapic_now + 1;
                else
                    ctx->expire_ms = lapic_now + (value_ms - current_realtime_ms);
            } else {
                ctx->expire_ms = (value_ms <= lapic_now) ? lapic_now + 1 : value_ms;
            }
        } else {
            /* Round the deadline up so a one-shot cannot fire before the
             * requested interval has elapsed on the userspace clock. */
            uint64_t fractional_ns = now_ns % 1000000 + nv.it_value_nsec % 1000000;
            ctx->expire_ms = lapic_now + value_ms + (fractional_ns + 999999) / 1000000;
        }
    }
    spinlock_release(&ctx->lock);
    if (ctx->expire_ms)
        lapic_timer_rearm_if_earlier(ctx->expire_ms);
    return 0;
}

static uint64_t sys_timerfd_gettime(uint64_t fd, uint64_t curr_value_ptr,
                                     uint64_t a2, uint64_t a3, uint64_t a4,
                                     uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct thread *t = sched_get_current();
    if (!FD_IN_RANGE(t, fd) || !t->fds[fd]) return (uint64_t)-9;

    timerfd_ctx_t *ctx = (timerfd_ctx_t *)t->fds[fd]->device;
    if (!ctx || !curr_value_ptr ||
        !is_user_range((const void *)curr_value_ptr, sizeof(struct itimerspec)))
        return (uint64_t)-14;

    struct itimerspec cv;
    spinlock_acquire(&ctx->lock);
    cv.it_interval_sec  = ctx->interval_sec;
    cv.it_interval_nsec = ctx->interval_nsec;
    if (ctx->expire_ms == 0) {
        cv.it_value_sec = 0; cv.it_value_nsec = 0;
    } else {
        extern uint64_t lapic_timer_get_ms(void);
        uint64_t now = lapic_timer_get_ms();
        if (now >= ctx->expire_ms) {
            cv.it_value_sec = 0; cv.it_value_nsec = 1;
        } else {
            uint64_t remaining_ms  = ctx->expire_ms - now;
            cv.it_value_sec  = remaining_ms / 1000;
            cv.it_value_nsec = (remaining_ms % 1000) * 1000000;
        }
    }
    spinlock_release(&ctx->lock);
    if (copy_to_user((void *)curr_value_ptr, &cv, sizeof(cv)) != 0)
        return (uint64_t)-14;
    return 0;
}

// ---------------------------------------------------------------------------
// pipe / pipe2
// ---------------------------------------------------------------------------

#define PIPE_BUF_SIZE 65536
#define PIPE_BUF_MASK (PIPE_BUF_SIZE - 1)
#define PIPE_PACKET_SLOTS (PIPE_BUF_SIZE / PIPE_PACKET_SIZE)

typedef struct {
    uint8_t     *buffer;
    uint32_t     buf_size;
    wait_queue_t wq;
    spinlock_t   lock;
    uint32_t     head;
    uint32_t     tail;
    uint32_t     count;
    uint16_t     packet_sizes[PIPE_PACKET_SLOTS];
    unsigned     packets;
    bool         packet_mode;
    bool         reader_open;
    bool         writer_open;
    vfs_node_t  *read_node;
    vfs_node_t  *write_node;
} pipe_ctx_t;

typedef struct {
    pipe_ctx_t *ctx;
    bool writer;
} pipe_end_t;

static uint32_t pipe_cap(const pipe_ctx_t *ctx) {
    return ctx->buf_size ? ctx->buf_size : PIPE_BUF_SIZE;
}

#define PIPE_INIT_BUF_SIZE 4096

static uint32_t pipe_target_size(uint32_t needed) {
    uint32_t sz = PIPE_INIT_BUF_SIZE;
    while (sz < needed && sz < PIPE_BUF_SIZE)
        sz <<= 1;
    return sz;
}

static bool pipe_ensure_buffer_for(pipe_ctx_t *ctx, uint32_t needed) {
    if (ctx->buffer) {
        if (ctx->packet_mode || ctx->buf_size >= PIPE_BUF_SIZE)
            return true;
        uint32_t room = ctx->buf_size - ctx->count;
        if (needed <= room)
            return true;
        uint32_t max_add = PIPE_BUF_SIZE - ctx->count;
        uint32_t target = ctx->count + (needed < max_add ? needed : max_add);
        uint32_t new_size = ctx->buf_size;
        while (new_size < target)
            new_size <<= 1;
        uint8_t *new_buf = kmalloc(new_size);
        if (!new_buf)
            return true; /* Keep existing buffer; caller will block/short-write. */
        if (ctx->count > 0) {
            uint32_t first = ctx->buf_size - ctx->tail;
            if (first > ctx->count)
                first = ctx->count;
            memcpy(new_buf, ctx->buffer + ctx->tail, first);
            if (ctx->count > first)
                memcpy(new_buf + first, ctx->buffer, ctx->count - first);
        }
        kfree(ctx->buffer);
        ctx->buffer = new_buf;
        ctx->buf_size = new_size;
        ctx->tail = 0;
        ctx->head = ctx->count;
        return true;
    }

    uint32_t size = ctx->packet_mode ? PIPE_BUF_SIZE : pipe_target_size(needed);
    uint8_t *buf = kmalloc(size);
    if (!buf && !ctx->packet_mode) {
        for (uint32_t try_size = size >> 1; try_size >= PIPE_INIT_BUF_SIZE; try_size >>= 1) {
            buf = kmalloc(try_size);
            if (buf) {
                size = try_size;
                break;
            }
        }
    }
    if (!buf)
        return false;
    ctx->buffer = buf;
    ctx->buf_size = size;
    ctx->head = 0;
    ctx->tail = 0;
    ctx->count = 0;
    return true;
}

static bool pipe_full(const pipe_ctx_t *ctx) {
    return ctx->packet_mode ? ctx->packets == PIPE_PACKET_SLOTS
                            : ctx->count == pipe_cap(ctx);
}

static uint32_t pipe_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                           uint8_t *buffer) {
    (void)offset;
    if (size == 0) return 0;
    pipe_end_t *end = (pipe_end_t *)node->device;
    pipe_ctx_t *ctx = end ? end->ctx : NULL;
    if (!ctx) return (uint32_t)-9; // EBADF

    spinlock_acquire(&ctx->lock);
    while (ctx->count == 0) {
        struct thread *t = sched_get_current();
        int fd = -1;
        if (t) {
            for (uint32_t i = 0; i < t->fd_capacity; i++) {
                if (t->fds[i] == node) { fd = (int)i; break; }
            }
        }
        /* EOF takes precedence over O_NONBLOCK/EAGAIN. */
        if (!ctx->writer_open) { spinlock_release(&ctx->lock); return 0; }
        if (fd != -1 && (t->fd_flags[fd] & 0x800)) {
            klog_debugf("[PIPE] EAGAIN ctx=0x%llx fd=%d writer_open=1 read_node_refs=%u\n",
                        (unsigned long long)(uintptr_t)ctx, fd, node->refcount);
            spinlock_release(&ctx->lock);
            return (uint32_t)-11;
        }
        if (t && (t->pending_signals & ~t->signal_mask)) {
            spinlock_release(&ctx->lock);
            return (uint32_t)-4; // -EINTR
        }
        if (sched_thread_killed(t)) {
            spinlock_release(&ctx->lock);
            return (uint32_t)-4;
        }
        wait_queue_entry_t entry = {.thread = t, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
        t->state = THREAD_BLOCKED;
        wait_queue_add(&ctx->wq, &entry);
        if (ctx->count > 0 || !ctx->writer_open) {
            if (!sched_thread_killed(t))
                t->state = THREAD_RUNNING;
            spinlock_release(&ctx->lock);
            wait_queue_remove(&ctx->wq, &entry);
            if (!sched_thread_killed(t))
                t->state = THREAD_RUNNING;
            spinlock_acquire(&ctx->lock);
            continue;
        }
        spinlock_release(&ctx->lock);
        sched_yield();
        if (!sched_thread_killed(t))
            t->state = THREAD_RUNNING;
        wait_queue_remove(&ctx->wq, &entry);
        if (sched_thread_killed(t))
            return (uint32_t)-4;
        spinlock_acquire(&ctx->lock);
    }

    /* O(1) contiguous block read from circular ring buffer */
    uint32_t cap = pipe_cap(ctx);
    uint32_t mask = cap - 1;
    uint32_t available = ctx->packet_mode
        ? ctx->packet_sizes[ctx->tail / PIPE_PACKET_SIZE] : ctx->count;
    uint32_t to_read = size < available ? size : available;
    uint32_t first_chunk = cap - ctx->tail;
    if (first_chunk > to_read)
        first_chunk = to_read;

    memcpy(buffer, ctx->buffer + ctx->tail, first_chunk);
    uint32_t second_chunk = to_read - first_chunk;
    if (second_chunk > 0) {
        memcpy(buffer + first_chunk, ctx->buffer, second_chunk);
    }

    if (ctx->packet_mode) {
        /* A short read consumes the packet and discards its unread tail. */
        ctx->tail = (ctx->tail + PIPE_PACKET_SIZE) & mask;
        ctx->count -= available;
        ctx->packets--;
    } else {
        ctx->tail = (ctx->tail + to_read) & mask;
        ctx->count -= to_read;
    }

    if (ctx->count == 0) {
        ctx->head = 0;
        ctx->tail = 0;
        if (!ctx->writer_open && ctx->buffer) {
            kfree(ctx->buffer);
            ctx->buffer = NULL;
            ctx->buf_size = 0;
        }
    }

    vfs_node_t *wnode = ctx->writer_open ? ctx->write_node : NULL;
    wait_queue_wake_all(&ctx->wq);
    spinlock_release(&ctx->lock);

    if (wnode)
        epoll_notify_event(wnode, POLLOUT | POLLWRNORM);
    return to_read;
}

static int32_t pipe_write_chunk(pipe_ctx_t *ctx, uint32_t size,
                                 const uint8_t *buffer) {
    spinlock_acquire(&ctx->lock);
    if (!ctx->reader_open) {
        spinlock_release(&ctx->lock);
        struct thread *t = sched_get_current();
        if (t) __atomic_or_fetch(&t->pending_signals, (1ULL << (SIGPIPE - 1)), __ATOMIC_SEQ_CST);
        return (uint32_t)-32;
    }

    if (!pipe_ensure_buffer_for(ctx, size)) {
        spinlock_release(&ctx->lock);
        return (uint32_t)-12; // ENOMEM
    }

    // Limit pipe buffer to 64KB
    while (pipe_full(ctx)) {
        struct thread *t = sched_get_current();
        int fd = -1;
        if (t) {
            for (uint32_t i = 0; i < t->fd_capacity; i++) {
                if (t->fds[i] == ctx->write_node) { fd = (int)i; break; }
            }
        }
        if (fd != -1 && (t->fd_flags[fd] & 0x800)) {
            spinlock_release(&ctx->lock);
            return (uint32_t)-11; // EAGAIN
        }
        if (!ctx->reader_open) {
            spinlock_release(&ctx->lock);
            if (t) __atomic_or_fetch(&t->pending_signals, (1ULL << (SIGPIPE - 1)), __ATOMIC_SEQ_CST);
            return (uint32_t)-32;
        }
        if (t && (t->pending_signals & ~t->signal_mask)) {
            spinlock_release(&ctx->lock);
            return (uint32_t)-4; // EINTR
        }

        if (sched_thread_killed(t)) {
            spinlock_release(&ctx->lock);
            return (uint32_t)-4;
        }
        wait_queue_entry_t entry = {.thread = t, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
        t->state = THREAD_BLOCKED;
        wait_queue_add(&ctx->wq, &entry);
        if (!pipe_full(ctx) || !ctx->reader_open) {
            if (!sched_thread_killed(t))
                t->state = THREAD_RUNNING;
            spinlock_release(&ctx->lock);
            wait_queue_remove(&ctx->wq, &entry);
            if (!sched_thread_killed(t))
                t->state = THREAD_RUNNING;
            spinlock_acquire(&ctx->lock);
            continue;
        }
        spinlock_release(&ctx->lock);
        sched_yield();
        if (!sched_thread_killed(t))
            t->state = THREAD_RUNNING;
        wait_queue_remove(&ctx->wq, &entry);
        if (sched_thread_killed(t))
            return (uint32_t)-4;
        spinlock_acquire(&ctx->lock);
    }

    if (!pipe_ensure_buffer_for(ctx, size)) {
        spinlock_release(&ctx->lock);
        return (uint32_t)-12; // ENOMEM
    }

    /* O(1) contiguous block write into circular ring buffer */
    uint32_t cap = pipe_cap(ctx);
    uint32_t mask = cap - 1;
    uint32_t avail = cap - ctx->count;
    uint32_t to_write = size < avail ? size : avail;

    uint32_t first_chunk = cap - ctx->head;
    if (first_chunk > to_write)
        first_chunk = to_write;

    memcpy(ctx->buffer + ctx->head, buffer, first_chunk);
    uint32_t second_chunk = to_write - first_chunk;
    if (second_chunk > 0) {
        memcpy(ctx->buffer, buffer + first_chunk, second_chunk);
    }

    if (ctx->packet_mode) {
        ctx->packet_sizes[ctx->head / PIPE_PACKET_SIZE] = to_write;
        ctx->head = (ctx->head + PIPE_PACKET_SIZE) & mask;
        ctx->packets++;
    } else {
        ctx->head = (ctx->head + to_write) & mask;
    }
    ctx->count += to_write;

    vfs_node_t *rnode = ctx->reader_open ? ctx->read_node : NULL;
    wait_queue_wake_all(&ctx->wq);
    spinlock_release(&ctx->lock);

    if (rnode)
        epoll_notify_event(rnode, 0x0001);
    return to_write;
}

static uint32_t pipe_write(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer) {
    (void)offset;
    if (size == 0) return 0;
    pipe_end_t *end = node->device;
    pipe_ctx_t *ctx = end ? end->ctx : NULL;
    if (!ctx) return (uint32_t)-9;
    if (!ctx->packet_mode)
        return pipe_write_chunk(ctx, size, buffer);

    uint32_t done = 0;
    while (done < size) {
        uint32_t chunk = size - done;
        if (chunk > PIPE_PACKET_SIZE)
            chunk = PIPE_PACKET_SIZE;
        int32_t written = pipe_write_chunk(ctx, chunk, buffer + done);
        if (written < 0)
            return done ? done : (uint32_t)written;
        done += (uint32_t)written;
    }
    return done;
}

bool pipe_is_packet(const vfs_node_t *node) {
    if (!node || (node->read != pipe_read && node->write != pipe_write))
        return false;
    const pipe_end_t *end = node->device;
    return end && end->ctx->packet_mode;
}

static int pipe_poll(vfs_node_t *node, int events) {
    pipe_end_t *end = (pipe_end_t *)node->device;
    pipe_ctx_t *ctx = end ? end->ctx : NULL;
    if (!ctx) return 0;
    int revents = 0;
    spinlock_acquire(&ctx->lock);
    if (!end->writer && ctx->count > 0) revents |= (POLLIN | POLLRDNORM);
    if (!end->writer && !ctx->writer_open) {
        revents |= (POLLIN | POLLRDNORM | POLLHUP);
    }
    if (end->writer && !ctx->reader_open)               revents |= POLLERR;
    bool can_write = ctx->packet_mode ? (ctx->packets < PIPE_PACKET_SLOTS)
                                      : (ctx->count < PIPE_BUF_SIZE);
    if (end->writer && ctx->reader_open && can_write)
        revents |= (POLLOUT | POLLWRNORM);
    spinlock_release(&ctx->lock);
    return revents & (events | POLLERR | POLLHUP | POLLNVAL);
}

static void pipe_close(vfs_node_t *node) {
    if (!node || !node->device) return;
    pipe_end_t *end = (pipe_end_t *)node->device;
    pipe_ctx_t *ctx = end->ctx;
    vfs_node_t *notify_read = NULL;
    spinlock_acquire(&ctx->lock);
    if (end->writer) {
        ctx->writer_open = false;
        ctx->write_node = NULL;
        if (ctx->reader_open && ctx->read_node)
            notify_read = ctx->read_node;
        if (ctx->count == 0 && ctx->buffer) {
            kfree(ctx->buffer);
            ctx->buffer = NULL;
        }
    } else {
        ctx->reader_open = false;
        ctx->read_node = NULL;
    }
    wait_queue_wake_all(&ctx->wq);
    bool free_ctx = !ctx->reader_open && !ctx->writer_open;
    spinlock_release(&ctx->lock);
    if (notify_read)
        epoll_notify_event(notify_read, POLLHUP);
    kfree(end);
    node->device = NULL;
    if (free_ctx) {
        if (ctx->buffer)
            kfree(ctx->buffer);
        kfree(ctx);
    }
}

static int pipe_ioctl(vfs_node_t *node, uint32_t request, uint64_t arg) {
    if (!node || !node->device) return -9; // EBADF
    pipe_end_t *end = (pipe_end_t *)node->device;
    pipe_ctx_t *ctx = end->ctx;
    if (!ctx) return -9;

    switch (request) {
    case 0x541B: { // FIONREAD / TIOCINQ
        int *out = (int *)arg;
        if (!out || !vmm_is_user_addr_range_valid(arg, sizeof(int))) {
            return -14; // EFAULT
        }
        spinlock_acquire(&ctx->lock);
        int unread = (int)ctx->count;
        spinlock_release(&ctx->lock);
        *out = unread;
        return 0;
    }
    default:
        return -25; // ENOTTY
    }
}

// ---------------------------------------------------------------------------
// tee: duplicate pipe content to a second pipe without consuming the input.
// tee(fd_in, fd_out, len, flags) - syscall 276.
// ---------------------------------------------------------------------------

#define TEE_F_MOVE     0x01
#define TEE_F_NONBLOCK 0x02
#define TEE_F_MORE     0x04
#define TEE_F_GIFT     0x08

static uint64_t sys_tee(uint64_t fd_in, uint64_t fd_out, uint64_t len,
                        uint64_t flags, uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    if (flags & ~(uint64_t)(TEE_F_MOVE | TEE_F_NONBLOCK | TEE_F_MORE | TEE_F_GIFT))
        return (uint64_t)-22; // EINVAL: unknown flag bits

    struct thread *t = sched_get_current();
    if (!FD_IN_RANGE(t, fd_in) || !FD_IN_RANGE(t, fd_out) || !fd_is_valid_node(t->fds[fd_in]) ||
        !fd_is_valid_node(t->fds[fd_out]))
        return (uint64_t)-9; // EBADF

    vfs_node_t *in_node = t->fds[fd_in];
    vfs_node_t *out_node = t->fds[fd_out];
    /* Both ends must be pipes, opened the right way: the input needs the
     * read side, the output the write side. */
    if ((in_node->flags & FS_PIPE) != FS_PIPE ||
        (out_node->flags & FS_PIPE) != FS_PIPE || !in_node->read ||
        !out_node->write)
        return (uint64_t)-22; // EINVAL: not a pipe pair

    pipe_end_t *in_end = (pipe_end_t *)in_node->device;
    pipe_end_t *out_end = (pipe_end_t *)out_node->device;
    pipe_ctx_t *in_ctx = in_end ? in_end->ctx : NULL;
    pipe_ctx_t *out_ctx = out_end ? out_end->ctx : NULL;
    if (!in_ctx || !out_ctx)
        return (uint64_t)-9;
    if (in_ctx->packet_mode || out_ctx->packet_mode)
        return (uint64_t)-95; // This copy path cannot preserve packet boundaries.
    /* Linux rejects duplicating a pipe into itself. */
    if (in_ctx == out_ctx)
        return (uint64_t)-22;

    if (len == 0)
        return 0;

    bool nonblock = (flags & TEE_F_NONBLOCK) != 0;
    if (!nonblock && (t->fd_flags[fd_in] & 0x800))
        nonblock = true; // O_NONBLOCK on the input, like pipe_read

    /* Order nested acquisition by address so two threads teeing in opposite
     * directions cannot deadlock each other. */
    pipe_ctx_t *first = in_ctx < out_ctx ? in_ctx : out_ctx;
    pipe_ctx_t *second = in_ctx < out_ctx ? out_ctx : in_ctx;

    /* Wait for input data the same way pipe_read does when blocking. */
    for (;;) {
        spinlock_acquire(&first->lock);
        if (second != first)
            spinlock_acquire(&second->lock);
        uint32_t avail = in_ctx->count;
        if (avail > 0)
            break; // locks held, data ready
        bool writer_gone = !in_ctx->writer_open;
        spinlock_release(&second->lock);
        if (second != first)
            spinlock_release(&first->lock);
        if (writer_gone)
            return 0; // EOF: nothing to duplicate
        if (nonblock)
            return (uint64_t)-11; // EAGAIN
        if (sched_thread_killed(t))
            return (uint64_t)-4;
        wait_queue_entry_t entry = {.thread = t, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
        /* BLOCKED before add + recheck under input lock. */
        t->state = THREAD_BLOCKED;
        spinlock_acquire(&in_ctx->lock);
        wait_queue_add(&in_ctx->wq, &entry);
        if (in_ctx->count > 0 || !in_ctx->writer_open) {
            if (!sched_thread_killed(t))
                t->state = THREAD_RUNNING;
            spinlock_release(&in_ctx->lock);
            wait_queue_remove(&in_ctx->wq, &entry);
            if (!sched_thread_killed(t))
                t->state = THREAD_RUNNING;
            continue;
        }
        spinlock_release(&in_ctx->lock);
        sched_yield();
        if (!sched_thread_killed(t))
            t->state = THREAD_RUNNING;
        wait_queue_remove(&in_ctx->wq, &entry);
        if (sched_thread_killed(t))
            return (uint64_t)-4;
    }

    uint32_t tee_need = in_ctx->count < (uint32_t)len ? in_ctx->count : (uint32_t)len;
    if (!pipe_ensure_buffer_for(out_ctx, tee_need)) {
        spinlock_release(&second->lock);
        if (second != first)
            spinlock_release(&first->lock);
        return (uint64_t)-12; // ENOMEM
    }

    uint32_t in_cap = pipe_cap(in_ctx);
    uint32_t in_mask = in_cap - 1;
    uint32_t out_cap = pipe_cap(out_ctx);
    uint32_t out_mask = out_cap - 1;
    uint32_t avail_in = in_ctx->count;
    uint32_t avail_out = out_cap - out_ctx->count;
    if (avail_out == 0) {
        spinlock_release(&second->lock);
        if (second != first)
            spinlock_release(&first->lock);
        return (uint64_t)-28; // ENOSPC
    }

    uint32_t to_tee = (uint32_t)len;
    if (to_tee > avail_in)
        to_tee = avail_in;
    if (to_tee > avail_out)
        to_tee = avail_out;

    uint32_t done = 0;
    while (done < to_tee) {
        uint32_t in_pos = (in_ctx->tail + done) & in_mask;
        uint32_t out_pos = (out_ctx->head + done) & out_mask;
        uint32_t in_contig = in_cap - in_pos;
        uint32_t out_contig = out_cap - out_pos;
        uint32_t rem = to_tee - done;
        uint32_t step = rem < in_contig ? rem : in_contig;
        if (step > out_contig)
            step = out_contig;
        memcpy(out_ctx->buffer + out_pos, in_ctx->buffer + in_pos, step);
        done += step;
    }

    out_ctx->head = (out_ctx->head + done) & out_mask;
    out_ctx->count += done;

    vfs_node_t *notify_read =
        (out_ctx->reader_open && out_ctx->read_node) ? out_ctx->read_node
                                                     : NULL;
    bool woke_data = done > 0;
    spinlock_release(&second->lock);
    if (second != first)
        spinlock_release(&first->lock);

    if (woke_data) {
        wait_queue_wake_all(&out_ctx->wq);
        if (notify_read)
            epoll_notify_event(notify_read, 0x0001); // POLLIN, like pipe_write
    }
    return (uint64_t)done;
}

static uint64_t sys_pipe2(uint64_t pipefd_ptr, uint64_t flags, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    /* O_CLOEXEC is a descriptor flag and must not be confused with the status
     * flags stored in fd_flags[]; O_NONBLOCK is a status flag.  Unknown flags
     * have to be rejected rather than swallowed: Qt's forkfd probes for
     * O_NOSIGPIPE by expecting EINVAL, and a silently ignored O_CLOEXEC lets a
     * caller believe the descriptor cannot survive execve.  That is how the
     * QProcess "child started" pipe used to leak into bash: the parent's
     * poll() for the end-of-file never fired, its 30 second wait expired, and
     * Konsole reported "Could not start program '/bin/bash'" over a shell that
     * was in fact running. */
#ifndef O_ASYNC
#define O_ASYNC 0x2000
#endif
    const uint64_t PIPE_SUPPORTED_FLAGS = O_CLOEXEC | O_NONBLOCK | O_ASYNC | O_DIRECT;
    flags = (uint32_t)flags;
    int *pipefd = (int *)pipefd_ptr;
    if (!pipefd || !is_user_range(pipefd, sizeof(int) * 2)) return (uint64_t)-14;
    if (flags & ~PIPE_SUPPORTED_FLAGS) return (uint64_t)-22; // EINVAL

    struct thread *t = sched_get_current();
    if (!t) return (uint64_t)-1;

    int fd_read = alloc_fd(t);
    if (fd_read < 0) return (uint64_t)-24;

    int fd_write = alloc_fd(t);
    if (fd_write < 0) { fd_release_reserved(t, fd_read); return (uint64_t)-24; }

    pipe_ctx_t *ctx = kmalloc(sizeof(pipe_ctx_t));
    if (!ctx) {
        fd_release_reserved(t, fd_read);
        fd_release_reserved(t, fd_write);
        return (uint64_t)-12;
    }
    memset(ctx, 0, sizeof(pipe_ctx_t));
    spinlock_init(&ctx->lock);
    wait_queue_init(&ctx->wq);
    ctx->reader_open = true;
    ctx->writer_open = true;
    ctx->packet_mode = (flags & O_DIRECT) != 0;

    pipe_end_t *read_end = kmalloc(sizeof(pipe_end_t));
    pipe_end_t *write_end = kmalloc(sizeof(pipe_end_t));
    vfs_node_t *read_node = kmalloc(sizeof(vfs_node_t));
    vfs_node_t *write_node = kmalloc(sizeof(vfs_node_t));
    if (!read_end || !write_end || !read_node || !write_node) {
        if (read_end) kfree(read_end);
        if (write_end) kfree(write_end);
        if (read_node) kfree(read_node);
        if (write_node) kfree(write_node);
        kfree(ctx);
        fd_release_reserved(t, fd_read);
        fd_release_reserved(t, fd_write);
        return (uint64_t)-12;
    }
    read_end->ctx = write_end->ctx = ctx;
    read_end->writer = false;
    write_end->writer = true;
    vfs_node_init(read_node);
    vfs_node_init(write_node);
    read_node->flags = write_node->flags = FS_PIPE;
    read_node->mask = write_node->mask = 0600;
    read_node->uid = write_node->uid = t->fsuid;
    read_node->gid = write_node->gid = t->fsgid;
    read_node->device = read_end;
    write_node->device = write_end;
    read_node->read = pipe_read;
    write_node->write = pipe_write;
    read_node->poll = write_node->poll = pipe_poll;
    read_node->ioctl = write_node->ioctl = pipe_ioctl;
    read_node->close = write_node->close = pipe_close;
    read_node->wait_queue = write_node->wait_queue = &ctx->wq;
    ctx->read_node = read_node;
    ctx->write_node = write_node;

    t->fds[fd_read] = read_node;
    t->fds[fd_write] = write_node;
    t->fd_offsets[fd_read]  = t->fd_offsets[fd_write]  = 0;
    /* Translate O_CLOEXEC into the descriptor flag exec_close_cloexec() looks
     * for instead of leaving it in the status flags, where it does nothing. */
    const uint64_t pipe_status = flags & ~(uint64_t)(O_ACCMODE | O_CLOEXEC);
    t->fd_flags[fd_read]  = (pipe_status & ~O_DIRECT) | O_RDONLY;
    t->fd_flags[fd_write] = pipe_status | O_WRONLY;
    if (flags & O_CLOEXEC) {
        t->fd_flags[fd_read]  |= FD_FLAGS_CLOEXEC_BIT;
        t->fd_flags[fd_write] |= FD_FLAGS_CLOEXEC_BIT;
    }
    int fds[2] = {fd_read, fd_write};
    if (copy_to_user(pipefd, fds, sizeof(fds)) != 0) {
        t->fds[fd_read] = NULL;
        t->fds[fd_write] = NULL;
        t->fd_flags[fd_read] = 0;
        t->fd_flags[fd_write] = 0;
        vfs_close(read_node);
        vfs_close(write_node);
        return (uint64_t)-14;
    }
    return 0;
}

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
    int fd = -1;
    if (t) for (uint32_t i = 0; i < t->fd_capacity; i++) if (t->fds[i] == node) { fd = (int)i; break; }
    uint32_t capacity = size < sizeof(instance->event_queue) ? size : sizeof(instance->event_queue);
    uint8_t *staging = kmalloc(capacity);
    if (!staging) return (uint32_t)-12;
    spinlock_acquire(&instance->lock);
    for (;;) {
        if (!instance->instance_id) {
            spinlock_release(&instance->lock); kfree(staging); return (uint32_t)-9;
        }
        if (instance->queue_head != instance->queue_tail) break;
        if (!t || (fd >= 0 && (t->fd_flags[fd] & O_NONBLOCK))) {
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
    vfs_node_t *node = t->fds[fd];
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
    inotify_instance_t *instance = kmalloc(sizeof(inotify_instance_t));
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
    node->flags = FS_CHARDEV;
    node->mask  = 0600;
    node->impl  = instance->instance_id;
    node->device = instance;
    instance->node = node;
    node->close = inotify_close;
    node->statfs = aio_anon_statfs;
    node->poll = inotify_poll;
    node->read = inotify_read;
    node->ioctl = inotify_ioctl;
    node->wait_queue = &instance->wq;
    node->name[0] = '\0';
    strcat(node->name, "inotify");

    spinlock_acquire(&t->files->lock);
    t->fd_offsets[fd] = 0;
    t->fd_flags[fd] = (flags & O_NONBLOCK) |
                     ((flags & O_CLOEXEC) ? FD_FLAGS_CLOEXEC_BIT : 0);
    t->fds[fd] = node;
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

    t->fds[fd]        = node;
    t->fd_offsets[fd] = 0;
    /* Set the descriptor flags explicitly: the slot may still hold the flags of
     * whatever descriptor number was reused. */
    t->fd_flags[fd]   = O_RDWR | ((flags_arg & MFD_CLOEXEC) ? FD_FLAGS_CLOEXEC_BIT : 0);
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
