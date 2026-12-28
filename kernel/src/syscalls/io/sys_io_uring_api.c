#include "sys_io_uring_internal.h"
#define IORING_SETUP_CQSIZE 8U
#define IORING_SETUP_CLAMP 16U

#define IORING_ENTER_GETEVENTS 1U
#define IORING_ENTER_SQ_WAKEUP 2U
#define IORING_ENTER_SQ_WAIT 4U
#define IORING_ENTER_EXT_ARG 8U

struct io_sqring_offsets {
  uint32_t head, tail, ring_mask, ring_entries, flags, dropped, array, resv1;
  uint64_t user_addr;
};

struct io_cqring_offsets {
  uint32_t head, tail, ring_mask, ring_entries, overflow, cqes, flags, resv1;
  uint64_t user_addr;
};

struct io_uring_params {
  uint32_t sq_entries, cq_entries, flags, sq_thread_cpu, sq_thread_idle,
      features, wq_fd, resv[3];
  struct io_sqring_offsets sq_off;
  struct io_cqring_offsets cq_off;
};

struct io_uring_probe_op {
  uint8_t op, resv;
  uint16_t flags;
  uint32_t resv2;
};

struct io_uring_probe {
  uint8_t last_op, ops_len;
  uint16_t resv;
  uint32_t resv2[3];
  struct io_uring_probe_op ops[];
};

struct io_uring_files_update {
  uint32_t offset, resv;
  uint64_t fds;
};

#define IO_URING_OP_SUPPORTED (1U << 0)

enum {
  IORING_REGISTER_BUFFERS = 0,
  IORING_UNREGISTER_BUFFERS = 1,
  IORING_REGISTER_FILES = 2,
  IORING_UNREGISTER_FILES = 3,
  IORING_REGISTER_EVENTFD = 4,
  IORING_UNREGISTER_EVENTFD = 5,
  IORING_REGISTER_FILES_UPDATE = 6,
  IORING_REGISTER_EVENTFD_ASYNC = 7,
  IORING_REGISTER_PROBE = 8,
  IORING_REGISTER_ENABLE_RINGS = 12,
  IORING_REGISTER_RESIZE_RINGS = 20,
};
#define IORING_STACK_BATCH 8
#define IORING_POLL_REAP_MS 1

// Offsets reported to userspace (byte offsets inside each ring mapping).
#define IORING_SQ_HEAD_OFF 0U
#define IORING_SQ_TAIL_OFF 64U
#define IORING_SQ_MASK_OFF 128U
#define IORING_SQ_ENTRIES_OFF 192U
#define IORING_SQ_FLAGS_OFF 256U
#define IORING_SQ_DROPPED_OFF 320U
#define IORING_SQ_ARRAY_OFF 384U
#define IORING_CQ_HEAD_OFF 0U
#define IORING_CQ_TAIL_OFF 64U
#define IORING_CQ_MASK_OFF 128U
#define IORING_CQ_ENTRIES_OFF 192U
#define IORING_CQ_OVERFLOW_OFF 256U
#define IORING_CQ_CQES_OFF 320U
#define IORING_CQ_FLAGS_OFF 384U

static uint32_t ioring_pow2(uint32_t v) {
  if (v < 8)
    return 8;
  v--;
  v |= v >> 1;
  v |= v >> 2;
  v |= v >> 4;
  v |= v >> 8;
  v |= v >> 16;
  return v + 1;
}

static uint64_t ioring_alloc_region(uint32_t pages, uint64_t *phys_out) {
  void *phys = pmm_alloc_pages(pages);
  if (!phys)
    return 0;
  uint64_t hhdm = pmm_get_hhdm_offset();
  memset((void *)((uint64_t)phys + hhdm), 0, (size_t)pages * PAGE_SIZE);
  *phys_out = (uint64_t)phys;
  return (uint64_t)phys + hhdm;
}

static volatile uint32_t *ioring_at(uint64_t base, uint32_t off) {
  return (volatile uint32_t *)(base + off);
}

// min_complete: sleep until the CQ holds min_events entries. With no poll
// left pending only another submitter could add CQEs, so return rather than
// hang the caller forever.
static int ioring_wait_events(struct thread *t, ioring_ctx_t *ctx,
                              uint32_t min_events) {
  for (;;) {
    ioring_reap_polls(ctx);
    uint32_t ready =
        __atomic_load_n((uint32_t *)ctx->cq_tail, __ATOMIC_ACQUIRE) -
        __atomic_load_n((uint32_t *)ctx->cq_head, __ATOMIC_ACQUIRE);
    if (ready >= min_events ||
        !__atomic_load_n(&ctx->poll_pending, __ATOMIC_RELAXED))
      return 0;
    if (thread_has_pending_signal(t))
      return -4; // EINTR
    t->wakeup_ticks = lapic_timer_get_ticks() + IORING_POLL_REAP_MS;
    t->state = THREAD_BLOCKED;
    sched_yield();
    t->state = THREAD_RUNNING;
    t->wakeup_ticks = 0;
  }
}

// ---------------------------------------------------------------------------
// Syscalls
// ---------------------------------------------------------------------------

static uint64_t sys_io_uring_setup(uint64_t entries, uint64_t params_ptr,
                                   uint64_t a2, uint64_t a3, uint64_t a4,
                                   uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  struct thread *t = sched_get_current();
  if (!t)
    return (uint64_t)-1;
  if (!entries || entries > IORING_MAX_ENTRIES)
    return (uint64_t)-22;
  if (!params_ptr ||
      !vmm_is_user_addr_range_valid(params_ptr, sizeof(struct io_uring_params)))
    return (uint64_t)-14;

  struct io_uring_params p;
  if (copy_from_user(&p, (const void *)params_ptr, sizeof(p)) != 0)
    return (uint64_t)-14;

  const uint32_t supported_flags = IORING_SETUP_CQSIZE | IORING_SETUP_CLAMP;
  if ((p.flags & ~supported_flags) || p.sq_thread_cpu || p.sq_thread_idle ||
      p.wq_fd || p.resv[0] || p.resv[1] || p.resv[2])
    return (uint64_t)-22;

  uint32_t sq_entries = p.sq_entries ? p.sq_entries : (uint32_t)entries;
  if (!sq_entries || sq_entries > IORING_MAX_ENTRIES)
    return (uint64_t)-22;
  sq_entries = ioring_pow2(sq_entries);
  if (sq_entries > IORING_MAX_ENTRIES)
    return (uint64_t)-22;
  uint32_t cq_entries = (p.flags & IORING_SETUP_CQSIZE) && p.cq_entries
                            ? p.cq_entries
                            : sq_entries * 2;
  if (!cq_entries || cq_entries < sq_entries)
    return (uint64_t)-22;
  cq_entries = ioring_pow2(cq_entries);
  if (cq_entries > IORING_MAX_ENTRIES * 2)
    return (uint64_t)-22;

  int fd = alloc_fd(t);
  if (fd < 0)
    return (uint64_t)-24;

  vfs_node_t *node = kmalloc(sizeof(vfs_node_t));
  ioring_ctx_t *ctx = kmalloc(sizeof(ioring_ctx_t));
  if (!node || !ctx) {
    if (node)
      kfree(node);
    if (ctx)
      kfree(ctx);
    fd_release_reserved(t, fd);
    return (uint64_t)-12;
  }
  memset(ctx, 0, sizeof(*ctx));

  // Ring sizing: header + index/cqe arrays, page-rounded.
  uint64_t sq_ring_bytes = IORING_SQ_ARRAY_OFF + (uint64_t)sq_entries * 4;
  uint64_t cq_ring_bytes = IORING_CQ_CQES_OFF + (uint64_t)cq_entries * 16;
  uint64_t sqe_bytes = (uint64_t)sq_entries * sizeof(struct io_uring_sqe);
  ctx->sq_ring_pages = (uint32_t)((sq_ring_bytes + PAGE_SIZE - 1) / PAGE_SIZE);
  ctx->cq_ring_pages = (uint32_t)((cq_ring_bytes + PAGE_SIZE - 1) / PAGE_SIZE);
  ctx->sqe_pages = (uint32_t)((sqe_bytes + PAGE_SIZE - 1) / PAGE_SIZE);

  uint64_t sq_base = ioring_alloc_region(ctx->sq_ring_pages, &ctx->sq_ring_phys);
  uint64_t cq_base = 0, sqe_base = 0;
  if (sq_base)
    cq_base = ioring_alloc_region(ctx->cq_ring_pages, &ctx->cq_ring_phys);
  if (cq_base)
    sqe_base = ioring_alloc_region(ctx->sqe_pages, &ctx->sqe_phys);
  if (!sq_base || !cq_base || !sqe_base) {
    ioring_free_ctx_rings(ctx);
    kfree(ctx);
    kfree(node);
    fd_release_reserved(t, fd);
    return (uint64_t)-12;
  }

  ctx->magic = IORING_MAGIC;
  ctx->polls = NULL;
  ctx->poll_pending = 0;
  spinlock_init(&ctx->lock);
  wait_queue_init(&ctx->wq);
  ctx->sq_entries = sq_entries;
  ctx->cq_entries = cq_entries;
  ctx->sq_mask = sq_entries - 1;
  ctx->cq_mask = cq_entries - 1;

  ctx->sq_head = ioring_at(sq_base, IORING_SQ_HEAD_OFF);
  ctx->sq_tail = ioring_at(sq_base, IORING_SQ_TAIL_OFF);
  ctx->sq_mask_p = ioring_at(sq_base, IORING_SQ_MASK_OFF);
  ctx->sq_flags = ioring_at(sq_base, IORING_SQ_FLAGS_OFF);
  ctx->sq_dropped = ioring_at(sq_base, IORING_SQ_DROPPED_OFF);
  ctx->sq_array = ioring_at(sq_base, IORING_SQ_ARRAY_OFF);
  *ioring_at(sq_base, IORING_SQ_ENTRIES_OFF) = sq_entries;
  *ctx->sq_mask_p = ctx->sq_mask;

  ctx->cq_head = ioring_at(cq_base, IORING_CQ_HEAD_OFF);
  ctx->cq_tail = ioring_at(cq_base, IORING_CQ_TAIL_OFF);
  ctx->cq_overflow = ioring_at(cq_base, IORING_CQ_OVERFLOW_OFF);
  ctx->cqes = (volatile struct io_uring_cqe *)(cq_base + IORING_CQ_CQES_OFF);
  *ioring_at(cq_base, IORING_CQ_MASK_OFF) = ctx->cq_mask;
  *ioring_at(cq_base, IORING_CQ_ENTRIES_OFF) = cq_entries;

  ctx->sqes = (struct io_uring_sqe *)sqe_base;

  vfs_node_init(node);
  strncpy(node->name, "io_uring", sizeof(node->name) - 1);
  node->flags = FS_FILE;
  node->mmap_shared_only = true;
  node->mmap_shared_pmm_refs = true;
  node->device = ctx;
  node->poll = ioring_poll;
  node->mmap = ioring_mmap;
  node->close = ioring_close;
  node->wait_queue = &ctx->wq;
  ctx->node = node;

  spinlock_acquire(&t->files->lock);
  t->files->fds[fd] = node;
  t->files->fd_offsets[fd] = 0;
  t->files->fd_flags[fd] = O_RDWR;
  fd_path_set(t, fd, "anon_inode:[io_uring]");
  spinlock_release(&t->files->lock);

  // Report back offsets and empty feature set.
  p.sq_entries = sq_entries;
  p.cq_entries = cq_entries;
  p.features = 0;
  p.sq_off.head = IORING_SQ_HEAD_OFF;
  p.sq_off.tail = IORING_SQ_TAIL_OFF;
  p.sq_off.ring_mask = IORING_SQ_MASK_OFF;
  p.sq_off.ring_entries = IORING_SQ_ENTRIES_OFF;
  p.sq_off.flags = IORING_SQ_FLAGS_OFF;
  p.sq_off.dropped = IORING_SQ_DROPPED_OFF;
  p.sq_off.array = IORING_SQ_ARRAY_OFF;
  p.sq_off.resv1 = 0;
  p.sq_off.user_addr = 0;
  p.cq_off.head = IORING_CQ_HEAD_OFF;
  p.cq_off.tail = IORING_CQ_TAIL_OFF;
  p.cq_off.ring_mask = IORING_CQ_MASK_OFF;
  p.cq_off.ring_entries = IORING_CQ_ENTRIES_OFF;
  p.cq_off.overflow = IORING_CQ_OVERFLOW_OFF;
  p.cq_off.cqes = IORING_CQ_CQES_OFF;
  p.cq_off.flags = IORING_CQ_FLAGS_OFF;
  p.cq_off.resv1 = 0;
  p.cq_off.user_addr = 0;
  if (copy_to_user((void *)params_ptr, &p, sizeof(p)) != 0) {
    // The ring is live but the caller cannot learn its offsets; tear it
    // down rather than leak an unusable descriptor.
    spinlock_acquire(&t->files->lock);
    t->files->fds[fd] = NULL;
    t->files->fd_offsets[fd] = 0;
    t->files->fd_flags[fd] = 0;
    fd_path_clear(t, fd);
    if (fd < (int)t->files->next_fd)
      t->files->next_fd = (uint32_t)fd;
    spinlock_release(&t->files->lock);
    node->device = NULL;
    ioring_free_ctx_rings(ctx);
    kfree(ctx);
    kfree(node);
    return (uint64_t)-14;
  }
  return (uint64_t)fd;
}

struct ioring_batch {
  struct io_uring_sqe *sqes;
  int32_t *results;
  uint32_t count;
  uint64_t ticket;
};

static uint64_t sys_io_uring_enter(uint64_t fd, uint64_t to_submit,
                                   uint64_t min_complete, uint64_t flags,
                                   uint64_t sig_ptr, uint64_t a5) {
  (void)sig_ptr;
  (void)a5;
  struct thread *t = sched_get_current();
  if (!t)
    return (uint64_t)-1;
  if (flags & ~(uint64_t)(IORING_ENTER_GETEVENTS | IORING_ENTER_SQ_WAKEUP |
                          IORING_ENTER_SQ_WAIT)) {
    if (flags & IORING_ENTER_EXT_ARG)
      return (uint64_t)-22;
    return (uint64_t)-22;
  }
  if (to_submit > IORING_MAX_ENTRIES)
    return (uint64_t)-22;

  vfs_node_t *node __attribute__((cleanup(fd_node_put))) = fd_node_get(t, fd);
  if (!node)
    return (uint64_t)-9;
  if (node->close != ioring_close)
    return (uint64_t)-22;
  ioring_ctx_t *ctx = (ioring_ctx_t *)node->device;
  if (!ctx || ctx->magic != IORING_MAGIC)
    return (uint64_t)-22;

  // Claim phase: copy newly submitted SQEs under the lock.
  // Small batches (the common case) stay on the stack: no kmalloc/kfree pair
  // per io_uring_enter.
  struct io_uring_sqe stack_sqes[IORING_STACK_BATCH];
  int32_t stack_results[IORING_STACK_BATCH];
  struct ioring_batch batch = {0};
  spinlock_acquire(&ctx->lock);
  uint32_t tail = __atomic_load_n((uint32_t *)ctx->sq_tail, __ATOMIC_ACQUIRE);
  uint32_t avail = tail - ctx->khead;
  uint32_t n = avail < to_submit ? avail : (uint32_t)to_submit;
  if (n > 0) {
    if (n <= IORING_STACK_BATCH) {
      batch.sqes = stack_sqes;
      batch.results = stack_results;
    } else {
      batch.sqes = kmalloc(n * sizeof(struct io_uring_sqe));
      batch.results = kmalloc(n * sizeof(int32_t));
      if (!batch.sqes || !batch.results) {
        if (batch.sqes)
          kfree(batch.sqes);
        if (batch.results)
          kfree(batch.results);
        spinlock_release(&ctx->lock);
        return (uint64_t)-12;
      }
    }
    for (uint32_t i = 0; i < n; i++) {
      uint32_t idx = (ctx->khead + i) & ctx->sq_mask;
      uint32_t sq_idx = ctx->sq_array[idx];
      if (sq_idx >= ctx->sq_entries) {
        // Invalid index: consume the slot and fail this entry, keep rest.
        memset(&batch.sqes[i], 0, sizeof(batch.sqes[i]));
        batch.sqes[i].opcode = 0xFF; // marker: result already stashed
        batch.results[i] = -22;
      } else {
        batch.sqes[i] = ctx->sqes[sq_idx];
      }
    }
    ctx->khead += n;
    __atomic_store_n((uint32_t *)ctx->sq_head, ctx->khead, __ATOMIC_RELEASE);
    batch.ticket = ctx->seq_claim++;
  } else {
    batch.ticket = ctx->seq_claim++;
  }
  batch.count = n;
  spinlock_release(&ctx->lock);

  // Execute phase: no locks held (VFS ops may block).
  for (uint32_t i = 0; i < n; i++) {
    if (batch.sqes[i].opcode == 0xFF)
      continue; // result already stashed
    if (batch.sqes[i].opcode > IORING_OP_LAST) {
      batch.results[i] = -22;
      continue;
    }
    batch.results[i] = ioring_execute(t, ctx, &batch.sqes[i]);
  }

  // Complete phase: publish CQEs in claim order. Every claim (even an
  // empty one) passes through the ticket gate so sequence numbers only
  // ever move forward.
  while (__atomic_load_n(&ctx->seq_complete, __ATOMIC_ACQUIRE) != batch.ticket)
    sched_yield();
  if (n > 0) {
    bool posted = false;
    spinlock_acquire(&ctx->lock);
    for (uint32_t i = 0; i < n; i++) {
      if (batch.results[i] == IORING_RES_DEFER)
        continue; // parked POLL_ADD: completes from ioring_reap_polls()
      posted |= ioring_cq_post_locked(ctx, batch.sqes[i].user_data,
                                      batch.results[i]);
    }
    spinlock_release(&ctx->lock);
    __atomic_store_n(&ctx->seq_complete, batch.ticket + 1, __ATOMIC_RELEASE);
    if (posted)
      ioring_notify(ctx);
    if (batch.sqes != stack_sqes) {
      kfree(batch.sqes);
      kfree(batch.results);
    }
  }
  __atomic_store_n(&ctx->seq_complete, batch.ticket + 1, __ATOMIC_RELEASE);

  // Parked POLL_ADDs may have become ready; surface them, then honour
  // min_complete (IORING_ENTER_GETEVENTS) by sleeping until enough CQEs exist.
  ioring_reap_polls(ctx);
  if (flags & IORING_ENTER_GETEVENTS) {
    int wrc = ioring_wait_events(t, ctx, (uint32_t)min_complete);
    if (wrc < 0 && n == 0)
      return (uint64_t)(int64_t)wrc;
  }
  return n;
}

static uint64_t sys_io_uring_register(uint64_t fd, uint64_t opcode,
                                      uint64_t arg, uint64_t nr_args,
                                      uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  struct thread *t = sched_get_current();
  if (!t)
    return (uint64_t)-1;
  vfs_node_t *node __attribute__((cleanup(fd_node_put))) = fd_node_get(t, fd);
  if (!node)
    return (uint64_t)-9;
  if (node->close != ioring_close)
    return (uint64_t)-22;
  ioring_ctx_t *ctx = (ioring_ctx_t *)node->device;
  if (!ctx || ctx->magic != IORING_MAGIC)
    return (uint64_t)-22;

  switch (opcode) {
  case IORING_REGISTER_BUFFERS: {
    if (!nr_args || nr_args > 1024 || !arg ||
        !vmm_is_user_addr_range_valid(arg, nr_args * sizeof(struct user_iovec)))
      return (uint64_t)-22;
    struct user_iovec *bufs = kmalloc(nr_args * sizeof(struct user_iovec));
    if (!bufs)
      return (uint64_t)-12;
    if (copy_from_user(bufs, (const void *)arg,
                       nr_args * sizeof(struct user_iovec)) != 0) {
      kfree(bufs);
      return (uint64_t)-14;
    }
    spinlock_acquire(&ctx->lock);
    if (ctx->reg_bufs)
      kfree(ctx->reg_bufs);
    ctx->reg_bufs = bufs;
    ctx->reg_buf_count = (uint32_t)nr_args;
    spinlock_release(&ctx->lock);
    return 0;
  }
  case IORING_UNREGISTER_BUFFERS: {
    spinlock_acquire(&ctx->lock);
    if (ctx->reg_bufs)
      kfree(ctx->reg_bufs);
    ctx->reg_bufs = NULL;
    ctx->reg_buf_count = 0;
    spinlock_release(&ctx->lock);
    return 0;
  }
  case IORING_REGISTER_FILES: {
    if (!nr_args || nr_args > 1024 || !arg ||
        !vmm_is_user_addr_range_valid(arg, nr_args * sizeof(int32_t)))
      return (uint64_t)-22;
    int32_t *fds = kmalloc(nr_args * sizeof(int32_t));
    vfs_node_t **nodes = kmalloc(nr_args * sizeof(vfs_node_t *));
    uint32_t *fflags = kmalloc(nr_args * sizeof(uint32_t));
    if (!fds || !nodes || !fflags) {
      if (fds)
        kfree(fds);
      if (nodes)
        kfree(nodes);
      if (fflags)
        kfree(fflags);
      return (uint64_t)-12;
    }
    if (copy_from_user(fds, (const void *)arg, nr_args * sizeof(int32_t)) != 0) {
      kfree(fds);
      kfree(nodes);
      kfree(fflags);
      return (uint64_t)-14;
    }
    for (uint64_t i = 0; i < nr_args; i++) {
      if (fds[i] < 0) {
        nodes[i] = NULL; // sparse slot, like Linux
        fflags[i] = 0;
        continue;
      }
      nodes[i] = ioring_pin_fd_with_flags(t, (uint64_t)fds[i], &fflags[i]);
      if (!nodes[i]) {
        for (uint64_t j = 0; j < i; j++)
          if (nodes[j])
            vfs_close(nodes[j]);
        kfree(fds);
        kfree(nodes);
        kfree(fflags);
        return (uint64_t)-9;
      }
    }
    kfree(fds);
    spinlock_acquire(&ctx->lock);
    for (uint32_t i = 0; i < ctx->reg_file_count; i++)
      if (ctx->reg_files[i])
        vfs_close(ctx->reg_files[i]);
    if (ctx->reg_files)
      kfree(ctx->reg_files);
    if (ctx->reg_file_flags)
      kfree(ctx->reg_file_flags);
    ctx->reg_files = nodes;
    ctx->reg_file_flags = fflags;
    ctx->reg_file_count = (uint32_t)nr_args;
    spinlock_release(&ctx->lock);
    return 0;
  }
  case IORING_UNREGISTER_FILES: {
    spinlock_acquire(&ctx->lock);
    for (uint32_t i = 0; i < ctx->reg_file_count; i++)
      if (ctx->reg_files[i])
        vfs_close(ctx->reg_files[i]);
    if (ctx->reg_files)
      kfree(ctx->reg_files);
    if (ctx->reg_file_flags)
      kfree(ctx->reg_file_flags);
    ctx->reg_files = NULL;
    ctx->reg_file_flags = NULL;
    ctx->reg_file_count = 0;
    spinlock_release(&ctx->lock);
    return 0;
  }
  case IORING_REGISTER_FILES_UPDATE: {
    if (!arg || !nr_args ||
        !vmm_is_user_addr_range_valid(arg, sizeof(struct io_uring_files_update)))
      return (uint64_t)-14;
    struct io_uring_files_update upd;
    if (copy_from_user(&upd, (const void *)arg, sizeof(upd)) != 0)
      return (uint64_t)-14;
    if (!upd.fds || nr_args > 1024 ||
        !vmm_is_user_addr_range_valid(upd.fds, nr_args * sizeof(int32_t)))
      return (uint64_t)-22;
    spinlock_acquire(&ctx->lock);
    if (upd.offset + nr_args > ctx->reg_file_count) {
      spinlock_release(&ctx->lock);
      return (uint64_t)-22;
    }
    spinlock_release(&ctx->lock);
    for (uint64_t i = 0; i < nr_args; i++) {
      int32_t newfd;
      if (copy_from_user(&newfd, (const void *)(upd.fds + i * sizeof(newfd)),
                         sizeof(newfd)) != 0)
        return (uint64_t)-14;
      uint32_t nflags = 0;
      vfs_node_t *nn = (newfd < 0)
          ? NULL
          : ioring_pin_fd_with_flags(t, (uint64_t)newfd, &nflags);
      if (newfd >= 0 && !nn)
        return (uint64_t)-9;
      spinlock_acquire(&ctx->lock);
      if (upd.offset + i < ctx->reg_file_count) {
        if (ctx->reg_files[upd.offset + i])
          vfs_close(ctx->reg_files[upd.offset + i]);
        ctx->reg_files[upd.offset + i] = nn;
        if (ctx->reg_file_flags)
          ctx->reg_file_flags[upd.offset + i] = nflags;
      } else if (nn) {
        vfs_close(nn);
      }
      spinlock_release(&ctx->lock);
    }
    return 0;
  }
  case IORING_REGISTER_EVENTFD:
  case IORING_REGISTER_EVENTFD_ASYNC: {
    if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(int)))
      return (uint64_t)-14;
    int evfd;
    if (copy_from_user(&evfd, (const void *)arg, sizeof(evfd)) != 0)
      return (uint64_t)-14;
    vfs_node_t *ev = fd_node_get(t, (uint64_t)(uint32_t)evfd);
    if (!ev)
      return (uint64_t)-9;
    spinlock_acquire(&ctx->lock);
    if (ctx->eventfd_node)
      vfs_close(ctx->eventfd_node);
    ctx->eventfd_node = ev;
    spinlock_release(&ctx->lock);
    return 0;
  }
  case IORING_UNREGISTER_EVENTFD: {
    spinlock_acquire(&ctx->lock);
    if (ctx->eventfd_node)
      vfs_close(ctx->eventfd_node);
    ctx->eventfd_node = NULL;
    spinlock_release(&ctx->lock);
    return 0;
  }
  case IORING_REGISTER_PROBE: {
    if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(struct io_uring_probe)))
      return (uint64_t)-14;
    struct io_uring_probe hdr;
    if (copy_from_user(&hdr, (const void *)arg, sizeof(hdr)) != 0)
      return (uint64_t)-14;
    // Ops this implementation executes for real.
    static const uint8_t supported[] = {
        IORING_OP_NOP,         IORING_OP_READV,   IORING_OP_WRITEV,
        IORING_OP_FSYNC,       IORING_OP_READ_FIXED, IORING_OP_WRITE_FIXED,
        IORING_OP_POLL_ADD,    IORING_OP_POLL_REMOVE, IORING_OP_SYNC_FILE_RANGE,
        IORING_OP_OPENAT,      IORING_OP_CLOSE,   IORING_OP_READ,
        IORING_OP_WRITE,
    };
    // Linux probe semantics: ops[i] describes opcode i; supported ones
    // carry IO_URING_OP_SUPPORTED. last_op is the highest opcode known.
    uint8_t want = hdr.ops_len;
    if (want > IORING_OP_LAST)
      want = IORING_OP_LAST;
    for (uint8_t i = 0; i < want; i++) {
      struct io_uring_probe_op op = {.op = i};
      for (size_t k = 0; k < sizeof(supported); k++)
        if (supported[k] == i) {
          op.flags = IO_URING_OP_SUPPORTED;
          break;
        }
      if (copy_to_user((void *)(arg + sizeof(hdr) + i * sizeof(op)), &op,
                       sizeof(op)) != 0)
        return (uint64_t)-14;
    }
    hdr.last_op = IORING_OP_LAST - 1;
    if (copy_to_user((void *)arg, &hdr, sizeof(hdr)) != 0)
      return (uint64_t)-14;
    return 0;
  }
  case IORING_REGISTER_ENABLE_RINGS:
    spinlock_acquire(&ctx->lock);
    ctx->rings_disabled = false;
    spinlock_release(&ctx->lock);
    return 0;
  default:
    return (uint64_t)-22;
  }
}

void syscall_register_io_uring(void) {
  syscall_register(SYS_IO_URING_SETUP, sys_io_uring_setup);
  syscall_register(SYS_IO_URING_ENTER, sys_io_uring_enter);
  syscall_register(SYS_IO_URING_REGISTER, sys_io_uring_register);
}
