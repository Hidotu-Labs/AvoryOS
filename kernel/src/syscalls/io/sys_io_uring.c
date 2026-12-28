// sys_io_uring.c — Linux-compatible io_uring syscalls (425..427).
//
// Minimal but functional implementation: a per-open ring context with
// PMM-backed SQ/CQ rings and SQE array shared with userspace through the
// node's mmap handler, synchronous in-kernel execution on io_uring_enter,
// and registered buffers/files/eventfd support.
//
// Execution is synchronous (no SQPOLL kernel thread, no IOPOLL): each
// io_uring_enter consumes newly submitted SQEs in submission order and
// posts one CQE per SQE. Unsupported opcodes complete with -EINVAL in
// their CQE (Linux-compatible per-op failure, not a syscall failure), so
// callers using feature probes (e.g. Chromium/Electron io_uring detection
// via IORING_REGISTER_PROBE) see an honest capability set.
//
// Locking: claim/execute/ordered-complete. The consume phase copies SQEs
// under the context lock, execution runs without it (VFS ops may block),
// and the complete phase writes CQEs in claim order via a ticket so
// concurrent enters cannot reorder completions.

#include "sys_io_uring_internal.h"

// ---------------------------------------------------------------------------
// UAPI (matches Linux include/uapi/linux/io_uring.h layout)
// ---------------------------------------------------------------------------

#define IORING_OFF_SQ_RING 0ULL
#define IORING_OFF_CQ_RING 0x8000000ULL
#define IORING_OFF_SQES 0x10000000ULL

#define IORING_SETUP_IOPOLL 1U
#define IORING_SETUP_SQPOLL 2U
#define IORING_SETUP_SQ_AFF 4U
#define IORING_SETUP_ATTACH_WQ 32U
#define IORING_SETUP_R_DISABLED 64U
#define IORING_SETUP_SQE128 1024U
#define IORING_SETUP_CQE32 2048U
#define IORING_SETUP_SINGLE_ISSUER 4096U
#define IORING_SETUP_DEFER_TASKRUN 8192U

#define IORING_FEAT_SINGLE_MMAP 0U // deliberately not advertised (3 mappings)

#define IOSQE_FIXED_FILE (1U << 0)
#define IOSQE_ASYNC (1U << 4)
_Static_assert(sizeof(struct io_uring_sqe) == 64, "sqe layout");
_Static_assert(sizeof(struct io_uring_cqe) == 16, "cqe layout");
#define IORING_MAX_IOV 1024

int ioring_poll(vfs_node_t *node, int events) {
  ioring_ctx_t *ctx = node ? (ioring_ctx_t *)node->device : NULL;
  if (!ctx || ctx->magic != IORING_MAGIC)
    return 0;
  ioring_reap_polls(ctx);
  spinlock_acquire(&ctx->lock);
  uint32_t head = __atomic_load_n((uint32_t *)ctx->cq_head, __ATOMIC_ACQUIRE);
  uint32_t tail = __atomic_load_n((uint32_t *)ctx->cq_tail, __ATOMIC_ACQUIRE);
  uint32_t sq_head = ctx->khead;
  uint32_t sq_tail = __atomic_load_n((uint32_t *)ctx->sq_tail, __ATOMIC_ACQUIRE);
  spinlock_release(&ctx->lock);
  int revents = 0;
  if (head != tail)
    revents |= (POLLIN | POLLRDNORM);
  if (sq_tail - sq_head < ctx->sq_entries)
    revents |= (POLLOUT | POLLWRNORM);
  return revents & events;
}

uint64_t ioring_mmap(vfs_node_t *node, uint64_t addr, uint64_t length,
                            uint64_t prot, uint64_t flags, uint64_t offset) {
  (void)flags;
  ioring_ctx_t *ctx = node ? (ioring_ctx_t *)node->device : NULL;
  if (!ctx || ctx->magic != IORING_MAGIC || !length)
    return (uint64_t)-22;
  // Rings are shared state: a private mapping would silently stop
  // propagating head/tail updates. Linux requires MAP_SHARED here too.
  if ((flags & 0x3) == 0x02 /* MAP_PRIVATE */)
    return (uint64_t)-22;
  uint64_t phys = 0;
  uint64_t region_size = 0;
  if (offset == IORING_OFF_SQ_RING) {
    phys = ctx->sq_ring_phys;
    region_size = (uint64_t)ctx->sq_ring_pages * PAGE_SIZE;
  } else if (offset == IORING_OFF_CQ_RING) {
    phys = ctx->cq_ring_phys;
    region_size = (uint64_t)ctx->cq_ring_pages * PAGE_SIZE;
  } else if (offset == IORING_OFF_SQES) {
    phys = ctx->sqe_phys;
    region_size = (uint64_t)ctx->sqe_pages * PAGE_SIZE;
  } else {
    return (uint64_t)-22;
  }
  if (!phys || length > region_size)
    return (uint64_t)-22;
  uint64_t map_len = (length + PAGE_SIZE - 1ULL) & ~(PAGE_SIZE - 1ULL);
  if (map_len < length || map_len > region_size)
    return (uint64_t)-22;
  uint64_t vaddr = addr ? addr : mm_alloc_mmap_region(map_len);
  if (!vaddr || (vaddr & (PAGE_SIZE - 1ULL)) ||
      !is_user_range((void *)vaddr, map_len))
    return (uint64_t)-12;
  uint64_t page_flags = PAGE_FLAG_PRESENT | PAGE_FLAG_USER;
  if (prot & 0x2)
    page_flags |= PAGE_FLAG_RW;
  if (!(prot & 0x4))
    page_flags |= PAGE_FLAG_NX;
  uint64_t *pml4 = vmm_get_active_pml4();
  for (uint64_t off = 0; off < map_len; off += PAGE_SIZE) {
    pmm_incref((void *)(phys + off));
    if (!vmm_map_page(pml4, vaddr + off, phys + off, page_flags)) {
      pmm_decref((void *)(phys + off));
      for (uint64_t u = 0; u < off; u += PAGE_SIZE) {
        vmm_unmap_page(pml4, vaddr + u);
        pmm_decref((void *)(phys + u));
      }
      return (uint64_t)-12;
    }
  }
  return vaddr;
}

void ioring_close(vfs_node_t *node) {
  if (!node || !node->device)
    return;
  ioring_ctx_t *ctx = (ioring_ctx_t *)node->device;
  if (ctx->magic != IORING_MAGIC)
    return;
  wait_queue_wake_all(&ctx->wq);
  for (struct ioring_poll_req *r = ctx->polls, *next; r; r = next) {
    next = r->next;
    vfs_close(r->node);
    kfree(r);
  }
  ctx->polls = NULL;
  for (uint32_t i = 0; i < ctx->reg_file_count; i++)
    if (ctx->reg_files[i])
      vfs_close(ctx->reg_files[i]);
  if (ctx->reg_files)
    kfree(ctx->reg_files);
  if (ctx->reg_file_flags)
    kfree(ctx->reg_file_flags);
  if (ctx->reg_bufs)
    kfree(ctx->reg_bufs);
  if (ctx->eventfd_node)
    vfs_close(ctx->eventfd_node);
  ioring_free_ctx_rings(ctx);
  node->device = NULL;
  kfree(ctx);
}

// ---------------------------------------------------------------------------
// Op execution (no context lock held; SQE already copied out)
// ---------------------------------------------------------------------------

vfs_node_t *ioring_pin_fd_with_flags(struct thread *t, uint64_t fd,
                                            uint32_t *flags_out) {
  if (!t || !t->files || fd >= MAX_FDS)
    return NULL;
  spinlock_acquire(&t->files->lock);
  if (fd >= t->files->capacity) {
    spinlock_release(&t->files->lock);
    return NULL;
  }
  vfs_node_t *node = t->files->fds[fd];
  if (fd_is_valid_node(node)) {
    vfs_node_ref(node);
    if (flags_out)
      *flags_out = t->files->fd_flags[fd];
  } else {
    node = NULL;
  }
  spinlock_release(&t->files->lock);
  return node;
}

static bool ioring_mode_allows(uint32_t fd_flags, bool write) {
  if (fd_flags & O_PATH)
    return false;
  uint32_t acc = fd_flags & O_ACCMODE;
  return write ? (acc == O_WRONLY || acc == O_RDWR)
               : (acc == O_RDONLY || acc == O_RDWR);
}

static vfs_node_t *ioring_pin_op_fd(struct thread *t, ioring_ctx_t *ctx,
                                    const struct io_uring_sqe *sqe,
                                    uint32_t *flags_out) {
  if (sqe->flags & IOSQE_FIXED_FILE) {
    uint32_t idx = (uint32_t)sqe->fd;
    spinlock_acquire(&ctx->lock);
    vfs_node_t *node =
        (idx < ctx->reg_file_count) ? ctx->reg_files[idx] : NULL;
    if (node) {
      vfs_node_ref(node);
      if (flags_out)
        *flags_out = ctx->reg_file_flags ? ctx->reg_file_flags[idx] : 0;
    }
    spinlock_release(&ctx->lock);
    return node;
  }
  if (sqe->fd < 0)
    return NULL;
  return ioring_pin_fd_with_flags(t, (uint64_t)(uint32_t)sqe->fd, flags_out);
}

static int32_t ioring_vfs_io_user(vfs_node_t *node, uint64_t off,
                                  uint64_t user_addr, uint32_t len,
                                  bool write) {
  if (len == 0)
    return 0;
  uint64_t max_offset = vfs_backing_node(node)->io64 ? INT64_MAX : UINT32_MAX;
  if (off > max_offset)
    return -22;
  if (!is_user_range((const void *)user_addr, len))
    return -14;
  if (asc_vfs_node_is_linux_file(node)) {
    uint32_t chunk = len > 0x7ffff000U ? 0x7ffff000U : len;
    return write ? (int32_t)vfs_write(node, off, chunk, (uint8_t *)user_addr)
                 : (int32_t)vfs_read(node, off, chunk, (uint8_t *)user_addr);
  }

  uint8_t stack_buf[256];
  uint8_t *kbuf = stack_buf;
  size_t buf_cap = sizeof(stack_buf);
  if (len > sizeof(stack_buf)) {
    size_t want = len < 16384U ? len : 16384U;
    uint8_t *heap_buf = kmalloc(want);
    if (heap_buf) {
      kbuf = heap_buf;
      buf_cap = want;
    }
  }

  uint32_t done = 0;
  int32_t err = 0;
  while (done < len) {
    if (off + done > max_offset) {
      err = -22;
      break;
    }
    uint32_t chunk = len - done;
    if (chunk > (uint32_t)buf_cap)
      chunk = (uint32_t)buf_cap;
    if (write) {
      if (copy_from_user(kbuf, (const void *)(user_addr + done), chunk) != 0) {
        err = -14;
        break;
      }
      int32_t r = (int32_t)vfs_write(node, off + done, chunk, kbuf);
      if (r <= 0) {
        err = r;
        break;
      }
      done += (uint32_t)r;
      if ((uint32_t)r < chunk)
        break;
    } else {
      int32_t r = (int32_t)vfs_read(node, off + done, chunk, kbuf);
      if (r <= 0) {
        err = r;
        break;
      }
      uint32_t got = (uint32_t)r;
      if (got > chunk)
        got = chunk;
      if (copy_to_user((void *)(user_addr + done), kbuf, got) != 0) {
        err = -14;
        break;
      }
      done += got;
      if (got < chunk)
        break;
    }
  }

  if (kbuf != stack_buf)
    kfree(kbuf);
  return done ? (int32_t)done : err;
}

static int32_t ioring_do_readv(struct thread *t, ioring_ctx_t *ctx,
                               const struct io_uring_sqe *sqe, bool fixed) {
  (void)ctx;
  if (sqe->len > IORING_MAX_IOV)
    return -22;
  uint32_t fd_flags = 0;
  vfs_node_t *node __attribute__((cleanup(fd_node_put))) =
      ioring_pin_op_fd(t, ctx, sqe, &fd_flags);
  if (!node || !ioring_mode_allows(fd_flags, false))
    return -9;
  uint64_t off = sqe->off;
  int64_t total = 0;
  if (fixed) {
    // addr/len must sit inside the selected registered buffer.
    spinlock_acquire(&ctx->lock);
    bool ok = sqe->buf_index < ctx->reg_buf_count;
    uint64_t bbase = 0, blen = 0;
    if (ok) {
      bbase = ctx->reg_bufs[sqe->buf_index].iov_base;
      blen = ctx->reg_bufs[sqe->buf_index].iov_len;
    }
    spinlock_release(&ctx->lock);
    if (!ok)
      return -9;
    if (sqe->addr < bbase || sqe->len > blen || sqe->addr + sqe->len > bbase + blen)
      return -14;
    if (!vmm_is_user_addr_range_valid(sqe->addr, sqe->len))
      return -14;
    if (off > UINT32_MAX || sqe->len > UINT32_MAX)
      return -22;
    return ioring_vfs_io_user(node, off, sqe->addr, sqe->len, false);
  }
  if (sqe->len == 0)
    return 0;
  if (!vmm_is_user_addr_range_valid(sqe->addr,
                                   sqe->len * sizeof(struct user_iovec)))
    return -14;
  uint32_t count = sqe->len;
  struct user_iovec stack[16];
  struct user_iovec *iov = stack;
  bool heap = false;
  if (count > 16) {
    iov = kmalloc(count * sizeof(struct user_iovec));
    if (!iov)
      return -12;
    heap = true;
  }
  if (copy_from_user(iov, (const void *)sqe->addr,
                     count * sizeof(struct user_iovec)) != 0) {
    if (heap)
      kfree(iov);
    return -14;
  }
  for (uint32_t i = 0; i < count; i++) {
    if (iov[i].iov_len == 0)
      continue;
    if (!vmm_is_user_addr_range_valid(iov[i].iov_base, iov[i].iov_len) ||
        off > UINT32_MAX || iov[i].iov_len > UINT32_MAX) {
      if (!total)
        total = -14;
      break;
    }
    int32_t r = ioring_vfs_io_user(node, off, iov[i].iov_base,
                                   (uint32_t)iov[i].iov_len, false);
    if (r < 0) {
      if (!total)
        total = r;
      break;
    }
    total += r;
    off += (uint64_t)r;
    if ((uint32_t)r < iov[i].iov_len)
      break;
  }
  if (heap)
    kfree(iov);
  return (int32_t)total;
}

static int32_t ioring_do_writev(struct thread *t, ioring_ctx_t *ctx,
                                const struct io_uring_sqe *sqe, bool fixed) {
  (void)ctx;
  if (!fixed && sqe->len > IORING_MAX_IOV)
    return -22;
  uint32_t fd_flags = 0;
  vfs_node_t *node __attribute__((cleanup(fd_node_put))) =
      ioring_pin_op_fd(t, ctx, sqe, &fd_flags);
  if (!node || !ioring_mode_allows(fd_flags, true))
    return -9;
  uint64_t off = sqe->off;
  if (fixed) {
    spinlock_acquire(&ctx->lock);
    bool ok = sqe->buf_index < ctx->reg_buf_count;
    uint64_t bbase = 0, blen = 0;
    if (ok) {
      bbase = ctx->reg_bufs[sqe->buf_index].iov_base;
      blen = ctx->reg_bufs[sqe->buf_index].iov_len;
    }
    spinlock_release(&ctx->lock);
    if (!ok)
      return -9;
    if (sqe->addr < bbase || sqe->len > blen || sqe->addr + sqe->len > bbase + blen)
      return -14;
    if (!vmm_is_user_addr_range_valid(sqe->addr, sqe->len))
      return -14;
    if (off > UINT32_MAX || sqe->len > UINT32_MAX)
      return -22;
    return ioring_vfs_io_user(node, off, sqe->addr, sqe->len, true);
  }
  if (sqe->len == 0)
    return 0;
  if (!vmm_is_user_addr_range_valid(sqe->addr,
                                   sqe->len * sizeof(struct user_iovec)))
    return -14;
  uint32_t count = sqe->len;
  struct user_iovec stack[16];
  struct user_iovec *iov = stack;
  bool heap = false;
  if (count > 16) {
    iov = kmalloc(count * sizeof(struct user_iovec));
    if (!iov)
      return -12;
    heap = true;
  }
  if (copy_from_user(iov, (const void *)sqe->addr,
                     count * sizeof(struct user_iovec)) != 0) {
    if (heap)
      kfree(iov);
    return -14;
  }
  int64_t total = 0;
  for (uint32_t i = 0; i < count; i++) {
    if (iov[i].iov_len == 0)
      continue;
    if (!vmm_is_user_addr_range_valid(iov[i].iov_base, iov[i].iov_len) ||
        off > UINT32_MAX || iov[i].iov_len > UINT32_MAX) {
      if (!total)
        total = -14;
      break;
    }
    int32_t r = ioring_vfs_io_user(node, off, iov[i].iov_base,
                                   (uint32_t)iov[i].iov_len, true);
    if (r < 0) {
      if (!total)
        total = r;
      break;
    }
    total += r;
    off += (uint64_t)r;
    if ((uint32_t)r < iov[i].iov_len)
      break;
  }
  if (heap)
    kfree(iov);
  return (int32_t)total;
}

static int32_t ioring_do_read_write(struct thread *t, ioring_ctx_t *ctx,
                                    const struct io_uring_sqe *sqe, bool write) {
  uint32_t fd_flags = 0;
  vfs_node_t *node __attribute__((cleanup(fd_node_put))) =
      ioring_pin_op_fd(t, ctx, sqe, &fd_flags);
  if (!node || !ioring_mode_allows(fd_flags, write))
    return -9;
  if (sqe->len == 0)
    return 0;
  if (!vmm_is_user_addr_range_valid(sqe->addr, sqe->len))
    return -14;
  if (sqe->off > UINT32_MAX || sqe->len > UINT32_MAX)
    return -22;
  return ioring_vfs_io_user(node, sqe->off, sqe->addr, sqe->len, write);
}

// Post one CQE. Caller holds ctx->lock. A full CQ drops the new entry and
// bumps the overflow counter (Linux behaviour without IORING_FEAT_NODROP).
bool ioring_cq_post_locked(ioring_ctx_t *ctx, uint64_t user_data,
                                  int32_t res) {
  uint32_t head = __atomic_load_n((uint32_t *)ctx->cq_head, __ATOMIC_ACQUIRE);
  uint32_t ctail = __atomic_load_n((uint32_t *)ctx->cq_tail, __ATOMIC_RELAXED);
  if (ctail - head >= ctx->cq_entries) {
    __atomic_fetch_add((uint32_t *)ctx->cq_overflow, 1, __ATOMIC_RELAXED);
    return false;
  }
  uint32_t slot = ctail & ctx->cq_mask;
  ctx->cqes[slot].user_data = user_data;
  ctx->cqes[slot].res = res;
  ctx->cqes[slot].flags = 0;
  __atomic_store_n((uint32_t *)ctx->cq_tail, ctail + 1, __ATOMIC_RELEASE);
  return true;
}

// Tell waiters, epoll watchers and the registered eventfd that CQEs landed.
void ioring_notify(ioring_ctx_t *ctx) {
  if (__atomic_load_n(&ctx->wq.head, __ATOMIC_RELAXED))
    wait_queue_wake_all(&ctx->wq);
  if (ctx->node)
    epoll_notify_event(ctx->node, POLLIN | POLLRDNORM);
  if (ctx->eventfd_node) {
    uint64_t one = 1;
    vfs_write(ctx->eventfd_node, 0, 8, (uint8_t *)&one);
  }
}

// Re-poll every pending POLL_ADD and post a CQE for those now ready. The
// list is detached while polling because node->poll() may take other locks.
void ioring_reap_polls(ioring_ctx_t *ctx) {
  if (!__atomic_load_n(&ctx->poll_pending, __ATOMIC_RELAXED))
    return;
  spinlock_acquire(&ctx->lock);
  struct ioring_poll_req *list = ctx->polls;
  ctx->polls = NULL;
  spinlock_release(&ctx->lock);
  if (!list)
    return;

  struct ioring_poll_req *keep = NULL, *done = NULL, *next;
  for (struct ioring_poll_req *r = list; r; r = next) {
    next = r->next;
    int want = r->events | POLLERR | POLLHUP;
    int rev = r->node->poll ? r->node->poll(r->node, want) : want;
    r->revents = rev & want;
    if (r->revents) {
      r->next = done;
      done = r;
    } else {
      r->next = keep;
      keep = r;
    }
  }

  uint32_t finished = 0;
  bool posted = false;
  spinlock_acquire(&ctx->lock);
  for (struct ioring_poll_req *r = keep; r; r = next) {
    next = r->next;
    r->next = ctx->polls;
    ctx->polls = r;
  }
  for (struct ioring_poll_req *r = done; r; r = r->next) {
    posted |= ioring_cq_post_locked(ctx, r->user_data, r->revents);
    finished++;
  }
  spinlock_release(&ctx->lock);

  for (struct ioring_poll_req *r = done; r; r = next) {
    next = r->next;
    vfs_close(r->node);
    kfree(r);
  }
  if (finished)
    __atomic_fetch_sub(&ctx->poll_pending, finished, __ATOMIC_RELAXED);
  if (posted)
    ioring_notify(ctx);
}

// POLL_ADD: complete now when ready, otherwise park until an enter or ring
// poll finds the fd ready (IORING_RES_DEFER posts no CQE yet).
static int32_t ioring_do_poll(struct thread *t, ioring_ctx_t *ctx,
                              const struct io_uring_sqe *sqe) {
  vfs_node_t *node = ioring_pin_op_fd(t, ctx, sqe, NULL);
  if (!node)
    return -9;
  int events = sqe->op_flags & 0xffff;
  if (!events)
    events = POLLIN | POLLERR;
  int want = events | POLLERR | POLLHUP;
  // Nodes without a poll handler (regular files) are always ready.
  int rev = node->poll ? node->poll(node, want) : events;
  if (rev & want) {
    vfs_close(node);
    return rev & want;
  }
  struct ioring_poll_req *req = kmalloc(sizeof(*req));
  if (!req) {
    vfs_close(node);
    return -12;
  }
  req->user_data = sqe->user_data;
  req->node = node;
  req->events = events;
  req->revents = 0;
  spinlock_acquire(&ctx->lock);
  if (ctx->poll_pending >= IORING_MAX_ENTRIES) {
    spinlock_release(&ctx->lock);
    kfree(req);
    vfs_close(node);
    return -11; // EAGAIN
  }
  req->next = ctx->polls;
  ctx->polls = req;
  __atomic_fetch_add(&ctx->poll_pending, 1, __ATOMIC_RELAXED);
  spinlock_release(&ctx->lock);
  return IORING_RES_DEFER;
}

// POLL_REMOVE: addr names the target POLL_ADD by its user_data. The target
// completes with -ECANCELED; a poll already being reaped yields -ENOENT.
static int32_t ioring_do_poll_remove(ioring_ctx_t *ctx,
                                     const struct io_uring_sqe *sqe) {
  struct ioring_poll_req **pp, *req = NULL;
  bool posted = false;
  spinlock_acquire(&ctx->lock);
  for (pp = &ctx->polls; *pp; pp = &(*pp)->next) {
    if ((*pp)->user_data == sqe->addr) {
      req = *pp;
      *pp = req->next;
      break;
    }
  }
  if (req)
    posted = ioring_cq_post_locked(ctx, req->user_data, -125); // ECANCELED
  spinlock_release(&ctx->lock);
  if (!req)
    return -2; // ENOENT
  vfs_close(req->node);
  kfree(req);
  __atomic_fetch_sub(&ctx->poll_pending, 1, __ATOMIC_RELAXED);
  if (posted)
    ioring_notify(ctx);
  return 0;
}

static int32_t ioring_do_openat(struct thread *t,
                                const struct io_uring_sqe *sqe) {
  if (!sqe->addr)
    return -14;
  int dirfd = sqe->fd;
  uint64_t flags = sqe->op_flags;
  uint64_t mode = sqe->len;
  if (seccomp_mode(t)) {
    struct syscall_regs dummy = {0};
    uint64_t args[6] = {(uint64_t)(int64_t)dirfd, sqe->addr, flags, mode, 0, 0};
    if (!seccomp_syscall(t, &dummy, SYS_OPENAT, 0xC000003E, args))
      return (int32_t)(int64_t)(dummy.rax ? dummy.rax : (uint64_t)-1);
  }
  /* Heap pathname, not a 256-byte stack buffer: off-stack avoids adding to
   * kernel-stack pressure on the io_uring dispatch path. */
  char *path = kmalloc_fallback(4096);
  if (!path)
    return -12;
  long n = strncpy_from_user(path, (const char *)sqe->addr, 4096);
  if (n < 0 || (size_t)n >= 4096) {
    kfree(path);
    return n < 0 ? -14 : -36;
  }
  // sys_open_path resolves relative to dirfd (or CWD for AT_FDCWD).
  uint64_t r = sys_open_path(dirfd, path, flags, mode);
  kfree(path);
  if (r >= (uint64_t)-4095)
    return (int32_t)(int64_t)r;
  return (int32_t)r;
}

static int32_t ioring_do_close(struct thread *t, ioring_ctx_t *ctx,
                               const struct io_uring_sqe *sqe) {
  (void)ctx;
  int fd = sqe->fd;
  if (fd < 0 || fd >= MAX_FDS || !t || !t->files)
    return -9;
  spinlock_acquire(&t->files->lock);
  if ((uint32_t)fd >= t->files->capacity) {
    spinlock_release(&t->files->lock);
    return -9;
  }
  vfs_node_t *node = t->files->fds[fd];
  if (!fd_is_valid_node(node)) {
    spinlock_release(&t->files->lock);
    return -9;
  }
  t->files->fds[fd] = NULL;
  t->files->fd_offsets[fd] = 0;
  t->files->fd_flags[fd] = 0;
  fd_path_clear(t, fd);
  if (fd < (int)t->files->next_fd)
    t->files->next_fd = (uint32_t)fd;
  spinlock_release(&t->files->lock);
  vfs_close(node);
  return 0;
}

int32_t ioring_execute(struct thread *t, ioring_ctx_t *ctx,
                              const struct io_uring_sqe *sqe) {
  switch (sqe->opcode) {
  case IORING_OP_NOP:
    return 0;
  case IORING_OP_READV:
    return ioring_do_readv(t, ctx, sqe, false);
  case IORING_OP_WRITEV:
    return ioring_do_writev(t, ctx, sqe, false);
  case IORING_OP_READ_FIXED:
    return ioring_do_readv(t, ctx, sqe, true);
  case IORING_OP_WRITE_FIXED:
    return ioring_do_writev(t, ctx, sqe, true);
  case IORING_OP_READ:
    return ioring_do_read_write(t, ctx, sqe, false);
  case IORING_OP_WRITE:
    return ioring_do_read_write(t, ctx, sqe, true);
  case IORING_OP_FSYNC:
  case IORING_OP_SYNC_FILE_RANGE:
    return 0;
  case IORING_OP_POLL_ADD:
    return ioring_do_poll(t, ctx, sqe);
  case IORING_OP_POLL_REMOVE:
    return ioring_do_poll_remove(ctx, sqe);
  case IORING_OP_OPENAT:
    return ioring_do_openat(t, sqe);
  case IORING_OP_CLOSE:
    return ioring_do_close(t, ctx, sqe);
  default:
    return -22; // EINVAL: op not implemented yet
  }
}
