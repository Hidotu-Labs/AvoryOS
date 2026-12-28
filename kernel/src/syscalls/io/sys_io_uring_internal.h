/* Shared by sys_io_uring.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SYSCALLS_IO_SYS_IO_URING_INTERNAL_H
#define SRC_SYSCALLS_IO_SYS_IO_URING_INTERNAL_H

#include <ascension/syscalls/sys_io_shared.h>
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/ramfs.h>
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/seccomp.h>
#include <ascension/sched/wait.h>
#include <ascension/syscalls/syscall.h>
#include <linuxkpi/native_vfs.h>
#include <stdint.h>

struct io_uring_sqe {
  uint8_t opcode, flags;
  uint16_t ioprio;
  int32_t fd;
  uint64_t off;
  uint64_t addr;
  uint32_t len;
  uint32_t op_flags;
  uint64_t user_data;
  uint16_t buf_index, personality;
  int32_t splice_fd_in;
  union {
    struct {
      uint16_t poll_cond, poll_retries;
    };
    uint64_t pad2;
  };
  uint64_t addr3;
};

struct io_uring_cqe {
  uint64_t user_data;
  int32_t res;
  uint32_t flags;
};

enum {
  IORING_OP_NOP = 0,
  IORING_OP_READV = 1,
  IORING_OP_WRITEV = 2,
  IORING_OP_FSYNC = 3,
  IORING_OP_READ_FIXED = 4,
  IORING_OP_WRITE_FIXED = 5,
  IORING_OP_POLL_ADD = 6,
  IORING_OP_POLL_REMOVE = 7,
  IORING_OP_SYNC_FILE_RANGE = 8,
  IORING_OP_SENDMSG = 9,
  IORING_OP_RECVMSG = 10,
  IORING_OP_OPENAT = 18,
  IORING_OP_CLOSE = 19,
  IORING_OP_STATX = 21,
  IORING_OP_READ = 22,
  IORING_OP_WRITE = 23,
  // One past the highest opcode known here; resync with Linux
  // include/uapi/linux/io_uring.h (enum io_uring_op) when adding ops.
  IORING_OP_LAST = 65,
};

#define IORING_MAX_ENTRIES 4096

// ---------------------------------------------------------------------------
// Context
// ---------------------------------------------------------------------------

#define IORING_MAGIC 0x7572696fU // "urio"

// A POLL_ADD that was not ready at submit time. It owns a node reference.
struct ioring_poll_req {
  struct ioring_poll_req *next;
  uint64_t user_data;
  vfs_node_t *node;
  int events;
  int revents;
};

// CQE result meaning "completes later": no CQE is posted for this SQE yet.
#define IORING_RES_DEFER INT32_MIN

typedef struct {
  uint32_t magic;
  spinlock_t lock;
  wait_queue_t wq;
  vfs_node_t *node;
  uint64_t seq_claim, seq_complete; // CQE ordering tickets
  uint32_t sq_entries, cq_entries, sq_mask, cq_mask;
  uint32_t khead; // kernel-consumed SQ index
  // Shared rings (PMM pages, kernel VA via HHDM).
  uint64_t sq_ring_phys, cq_ring_phys, sqe_phys;
  uint32_t sq_ring_pages, cq_ring_pages, sqe_pages;
  volatile uint32_t *sq_head, *sq_tail, *sq_mask_p, *sq_flags, *sq_dropped;
  volatile uint32_t *sq_array;
  volatile uint32_t *cq_head, *cq_tail, *cq_overflow;
  volatile struct io_uring_cqe *cqes;
  struct io_uring_sqe *sqes;
  // Registrations.
  struct user_iovec *reg_bufs;
  uint32_t reg_buf_count;
  vfs_node_t **reg_files;
  uint32_t *reg_file_flags;
  uint32_t reg_file_count;
  vfs_node_t *eventfd_node;
  bool rings_disabled;
  // POLL_ADD requests waiting for readiness (protected by lock).
  struct ioring_poll_req *polls;
  uint32_t poll_pending; // queued + currently being re-polled
} ioring_ctx_t;

extern void epoll_notify_event(struct vfs_node *node, uint32_t events);

int ioring_poll(vfs_node_t *node, int events);
uint64_t ioring_mmap(vfs_node_t *node, uint64_t addr, uint64_t length,
                            uint64_t prot, uint64_t flags, uint64_t offset);
void ioring_close(vfs_node_t *node);
vfs_node_t *ioring_pin_fd_with_flags(struct thread *t, uint64_t fd,
                                            uint32_t *flags_out);
bool ioring_cq_post_locked(ioring_ctx_t *ctx, uint64_t user_data,
                                  int32_t res);
void ioring_notify(ioring_ctx_t *ctx);

// ---------------------------------------------------------------------------
// Node ops: poll / mmap / close
// ---------------------------------------------------------------------------
void ioring_reap_polls(ioring_ctx_t *ctx);
int32_t ioring_execute(struct thread *t, ioring_ctx_t *ctx,
                              const struct io_uring_sqe *sqe);

static inline void ioring_put_region(uint64_t phys, uint32_t pages) {
  if (!phys)
    return;
  for (uint32_t i = 0; i < pages; i++)
    pmm_decref((void *)(phys + (uint64_t)i * PAGE_SIZE));
}

static inline void ioring_free_ctx_rings(ioring_ctx_t *ctx) {
  ioring_put_region(ctx->sq_ring_phys, ctx->sq_ring_pages);
  ioring_put_region(ctx->cq_ring_phys, ctx->cq_ring_pages);
  ioring_put_region(ctx->sqe_phys, ctx->sqe_pages);
  ctx->sq_ring_phys = ctx->cq_ring_phys = ctx->sqe_phys = 0;
}

#endif
