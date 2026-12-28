#include "sys_aio_internal.h"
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
        uint8_t *new_buf = kmalloc_fallback(new_size);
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
    uint8_t *buf = kmalloc_fallback(size);
    if (!buf && !ctx->packet_mode) {
        for (uint32_t try_size = size >> 1; try_size >= PIPE_INIT_BUF_SIZE; try_size >>= 1) {
            buf = kmalloc_fallback(try_size);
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

/* POSIX: writes up to this size are never split or interleaved. */
#define PIPE_ATOMIC_SIZE 4096

/* A write of @size bytes cannot start yet. Up to PIPE_ATOMIC_SIZE it needs
 * room for all of it; a longer one may go in pieces. */
static bool pipe_must_wait(const pipe_ctx_t *ctx, uint32_t size) {
    if (ctx->packet_mode)
        return ctx->packets == PIPE_PACKET_SLOTS;
    uint32_t room = pipe_cap(ctx) - ctx->count;
    return room < (size <= PIPE_ATOMIC_SIZE ? size : 1);
}

/* O_NONBLOCK of the descriptor in use. read() and write() leave its flags in
 * the thread; other callers fall back to searching the descriptor table. */
static bool pipe_nonblocking(struct thread *t, const vfs_node_t *node) {
    if (!t)
        return false;
    if (t->current_io_flags & IO_FLAGS_VALID)
        return (t->current_io_flags & O_NONBLOCK) != 0;
    for (uint32_t i = 0; i < thread_fd_capacity(t); i++)
        if (t->files->fds[i] == node)
            return (t->files->fd_flags[i] & O_NONBLOCK) != 0;
    return false;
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
        /* EOF takes precedence over O_NONBLOCK/EAGAIN. */
        if (!ctx->writer_open) { spinlock_release(&ctx->lock); return 0; }
        if (pipe_nonblocking(t, node)) {
            klog_debugf("[PIPE] EAGAIN ctx=0x%llx writer_open=1 read_node_refs=%u\n",
                        (unsigned long long)(uintptr_t)ctx, node->refcount);
            spinlock_release(&ctx->lock);
            return (uint32_t)-11;
        }
        if (thread_has_pending_signal(t)) {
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
        /* A signal sent before BLOCKED was set woke nobody: look again. */
        if (ctx->count > 0 || !ctx->writer_open ||
            thread_has_pending_signal(t)) {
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
    while (pipe_must_wait(ctx, size)) {
        struct thread *t = sched_get_current();
        if (pipe_nonblocking(t, ctx->write_node)) {
            spinlock_release(&ctx->lock);
            return (uint32_t)-11; // EAGAIN
        }
        if (!ctx->reader_open) {
            spinlock_release(&ctx->lock);
            if (t) __atomic_or_fetch(&t->pending_signals, (1ULL << (SIGPIPE - 1)), __ATOMIC_SEQ_CST);
            return (uint32_t)-32;
        }
        if (thread_has_pending_signal(t)) {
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
        if (!pipe_must_wait(ctx, size) || !ctx->reader_open ||
            thread_has_pending_signal(t)) {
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

    /* A blocking write returns only once everything is stored. A nonblocking
     * one stops at EAGAIN below and reports what it stored before that. */
    uint32_t done = 0;
    while (done < size) {
        uint32_t chunk = size - done;
        if (ctx->packet_mode && chunk > PIPE_PACKET_SIZE)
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
        revents |= POLLHUP;
    }
    if (end->writer && !ctx->reader_open)               revents |= POLLERR;
    bool can_write = ctx->packet_mode ? (ctx->packets < PIPE_PACKET_SLOTS)
                                      : (PIPE_BUF_SIZE - ctx->count >= PIPE_ATOMIC_SIZE);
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
    vfs_node_t *notify_write = NULL;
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
        /* The writer end reports POLLERR from now on. */
        if (ctx->writer_open && ctx->write_node &&
            vfs_node_tryref(ctx->write_node))
            notify_write = ctx->write_node;
    }
    wait_queue_wake_all(&ctx->wq);
    bool free_ctx = !ctx->reader_open && !ctx->writer_open;
    spinlock_release(&ctx->lock);
    if (notify_read)
        epoll_notify_event(notify_read, POLLHUP);
    kfree(end);
    node->device = NULL;
    if (notify_write) {
        epoll_notify_event(notify_write, POLLERR);
        vfs_close(notify_write);
        return; /* the writer end still owns ctx */
    }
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

uint64_t sys_tee(uint64_t fd_in, uint64_t fd_out, uint64_t len,
                        uint64_t flags, uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    if (flags & ~(uint64_t)(TEE_F_MOVE | TEE_F_NONBLOCK | TEE_F_MORE | TEE_F_GIFT))
        return (uint64_t)-22; // EINVAL: unknown flag bits

    struct thread *t = sched_get_current();
    if (!FD_IN_RANGE(t, fd_in) || !FD_IN_RANGE(t, fd_out) || !fd_is_valid_node(t->files->fds[fd_in]) ||
        !fd_is_valid_node(t->files->fds[fd_out]))
        return (uint64_t)-9; // EBADF

    vfs_node_t *in_node = t->files->fds[fd_in];
    vfs_node_t *out_node = t->files->fds[fd_out];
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
    if (!nonblock && (t->files->fd_flags[fd_in] & 0x800))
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

uint64_t sys_pipe2(uint64_t pipefd_ptr, uint64_t flags, uint64_t a2,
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
    read_node->flags = write_node->flags = FS_PIPE | FS_POLL_NOTIFIES;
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

    t->files->fds[fd_read] = read_node;
    t->files->fds[fd_write] = write_node;
    t->files->fd_offsets[fd_read]  = t->files->fd_offsets[fd_write]  = 0;
    /* Translate O_CLOEXEC into the descriptor flag exec_close_cloexec() looks
     * for instead of leaving it in the status flags, where it does nothing. */
    const uint64_t pipe_status = flags & ~(uint64_t)(O_ACCMODE | O_CLOEXEC);
    t->files->fd_flags[fd_read]  = (pipe_status & ~O_DIRECT) | O_RDONLY;
    t->files->fd_flags[fd_write] = pipe_status | O_WRONLY;
    if (flags & O_CLOEXEC) {
        t->files->fd_flags[fd_read]  |= FD_FLAGS_CLOEXEC_BIT;
        t->files->fd_flags[fd_write] |= FD_FLAGS_CLOEXEC_BIT;
    }
    int fds[2] = {fd_read, fd_write};
    if (copy_to_user(pipefd, fds, sizeof(fds)) != 0) {
        t->files->fds[fd_read] = NULL;
        t->files->fds[fd_write] = NULL;
        t->files->fd_flags[fd_read] = 0;
        t->files->fd_flags[fd_write] = 0;
        vfs_close(read_node);
        vfs_close(write_node);
        return (uint64_t)-14;
    }
    return 0;
}
