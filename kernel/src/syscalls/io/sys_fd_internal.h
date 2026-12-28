/* Shared by sys_fd.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SYSCALLS_IO_SYS_FD_INTERNAL_H
#define SRC_SYSCALLS_IO_SYS_FD_INTERNAL_H

#include "../../apic/lapic_timer.h"
#include "../../console/console.h"
#include "../../console/klog.h"
#include "../../fb/framebuffer.h"
#include "../../drivers/gpu/drm/drm.h"
#include "../../font/font.h"
#include <ascension/fs/procfs.h>
#include <ascension/fs/ramfs.h>
#include <ascension/fs/vfs.h>
#include <ascension/fs/fifo.h>
#include <ascension/fs/fuse.h>
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/sched_internal.h>
#include <ascension/socket/socket.h>
#include <ascension/socket/socket_internal.h>
#include <ascension/syscalls/sys_io_shared.h>
#include <ascension/syscalls/syscall.h>
#include <ascension/syscalls/sysdiag.h>
#include <ascension/fs/ext2.h>
#include <ascension/fs/ext4.h>
#include <ascension/fs/exfat.h>
#include <ascension/fs/fat.h>
#include <ascension/fs/iso9660.h>
#include <ascension/fs/cgroupfs.h>
#include <ascension/fs/overlayfs.h>
#include <ascension/fs/tmpfs.h>
#include "../../drivers/storage/block.h"
#include "arch/uaccess.h"
#include <stdint.h>
#include <linuxkpi/native_vfs.h>
/* Vectored I/O descriptor snapshot. Small counts (the common 1-4 iovec
 * Wayland/file pattern) stay on the caller's stack; larger ones use the
 * heap. Pair with fd_release_iov(). Returns 0 on success, -12 on allocation
 * failure, -14 on a bad user pointer. */
#include <ascension/fs/mount_namespace.h>
#include <ascension/sched/capability.h>
#include <ascension/fs/ext3/ext3.h>

/*
 * Borrowed vs referenced descriptor token.
 * In single-threaded execution (t->files->ref_count == 1, no CLONE_FILES),
 * no peer thread can close or reassign the descriptor during a synchronous
 * syscall. We borrow the pointer directly with ZERO locks and ZERO atomic
 * refcount churn (modeled on Linux's fdget/fdput optimization).
 */
struct fd_ref {
  vfs_node_t *node;
  bool borrowed;
};
#define fs_root vfs_task_root()

#define FD_IOV_STACK_MAX 16u

#define FD_BOUNCE_STACK_MAX 4096

int fd_find_free_locked(struct thread *t, int from);
int alloc_fd_locked(struct thread *t);
void fd_release_reserved(struct thread *t, int fd);
vfs_node_t *fd_pin_node(struct thread *t, uint64_t fd,
                               uint64_t *offset_out,
                               uint64_t *fd_flags_out);
void fd_advance_offset(struct thread *t, uint64_t fd,
                              vfs_node_t *node, uint64_t amount);
void fd_set_offset(struct thread *t, uint64_t fd,
                           vfs_node_t *node, uint64_t offset);
int fd_snap_iov(uint64_t iov_u, uint64_t iovcnt,
                       struct user_iovec *stack, struct user_iovec **out);
int open_copy_path(const char *path, char *dst, size_t dst_size);
bool fd_make_path(char *out, size_t size, const char *base,
                         const char *path);
uint64_t sys_open_path(int dirfd, const char *path, uint64_t flags,
                            uint64_t mode);
uint64_t sys_mount_setattr(uint64_t dirfd, uint64_t path_ptr, uint64_t flags,
                                  uint64_t attr_ptr, uint64_t size, uint64_t a5);
uint64_t sys_openat2(uint64_t dirfd, uint64_t path_ptr, uint64_t how_ptr,
                            uint64_t size, uint64_t a4, uint64_t a5);
uint64_t sys_openat(uint64_t dirfd, uint64_t path_ptr, uint64_t flags,
                           uint64_t mode, uint64_t a4, uint64_t a5);
uint64_t sys_open(uint64_t path_ptr, uint64_t flags, uint64_t mode,
                         uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_creat(uint64_t path, uint64_t mode, uint64_t a2,
                          uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_close(uint64_t fd, uint64_t a1, uint64_t a2, uint64_t a3,
                          uint64_t a4, uint64_t a5);
uint64_t sys_close_range(uint64_t first, uint64_t last, uint64_t flags,
                                uint64_t a3, uint64_t a4, uint64_t a5);
int64_t fd_duplicate(struct thread *t, uint64_t oldfd,
                            uint64_t target, bool fixed, bool cloexec);
uint64_t sys_dup(uint64_t oldfd, uint64_t a1, uint64_t a2, uint64_t a3,
                        uint64_t a4, uint64_t a5);
uint64_t sys_dup2(uint64_t oldfd, uint64_t newfd, uint64_t a2,
                         uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_dup3(uint64_t oldfd, uint64_t newfd, uint64_t flags,
                         uint64_t a3, uint64_t a4, uint64_t a5);
int64_t fd_read_to_user(vfs_node_t *node, uint64_t offset, size_t count,
                               uint8_t *user_buf);
int64_t fd_write_from_user_node(vfs_node_t *node, uint64_t offset,
                                       size_t count, const uint8_t *user_buf,
                                       bool append, uint64_t *end_offset_out);
int64_t fd_write(int fd, const void *buf, size_t count);
uint64_t sys_read(uint64_t fd, uint64_t buf, uint64_t count, uint64_t a3,
                         uint64_t a4, uint64_t a5);
uint64_t sys_write(uint64_t fd, uint64_t buf, uint64_t count,
                          uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_pread64(uint64_t fd, uint64_t buf, uint64_t count,
                            uint64_t offset, uint64_t a4, uint64_t a5);
uint64_t sys_pwrite64(uint64_t fd, uint64_t buf, uint64_t count,
                             uint64_t offset, uint64_t a4, uint64_t a5);
uint64_t sys_readv(uint64_t fd, uint64_t iov_u, uint64_t iovcnt,
                          uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_writev(uint64_t fd, uint64_t iov_u, uint64_t iovcnt,
                           uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_preadv(uint64_t fd, uint64_t iov_u, uint64_t iovcnt,
                           uint64_t offset, uint64_t a4, uint64_t a5);
uint64_t sys_pwritev(uint64_t fd, uint64_t iov_u, uint64_t iovcnt,
                            uint64_t offset, uint64_t a4, uint64_t a5);
uint64_t sys_sendfile(uint64_t out_fd, uint64_t in_fd,
                             uint64_t offset_ptr, uint64_t count, uint64_t a4,
                             uint64_t a5);
uint64_t sys_copy_file_range(uint64_t fd_in, uint64_t off_in,
                                    uint64_t fd_out, uint64_t off_out,
                                    uint64_t len, uint64_t flags);
uint64_t sys_splice(uint64_t fd_in, uint64_t off_in, uint64_t fd_out,
                           uint64_t off_out, uint64_t len, uint64_t flags);
uint64_t sys_lseek(uint64_t fd, uint64_t offset, uint64_t whence,
                          uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_fcntl(uint64_t fd, uint64_t cmd, uint64_t arg, uint64_t a3,
                          uint64_t a4, uint64_t a5);
uint64_t sys_ftruncate(uint64_t fd, uint64_t length, uint64_t a2,
                              uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_fallocate(uint64_t fd, uint64_t mode, uint64_t offset,
                              uint64_t len, uint64_t a4, uint64_t a5);
uint64_t sys_flock(uint64_t fd, uint64_t operation, uint64_t a2,
                          uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_fsync(uint64_t fd, uint64_t a1, uint64_t a2, uint64_t a3,
                          uint64_t a4, uint64_t a5);
uint64_t sys_fdatasync(uint64_t fd, uint64_t a1, uint64_t a2,
                              uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_sync(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                         uint64_t a4, uint64_t a5);
uint64_t sys_syncfs(uint64_t fd, uint64_t a1, uint64_t a2, uint64_t a3,
                           uint64_t a4, uint64_t a5);
uint64_t sys_sync_file_range(uint64_t fd, uint64_t offset,
                                    uint64_t nbytes, uint64_t flags,
                                    uint64_t a4, uint64_t a5);
uint64_t sys_fadvise64(uint64_t fd, uint64_t offset, uint64_t len,
                              uint64_t advice, uint64_t a4, uint64_t a5);
uint64_t sys_readahead(uint64_t fd, uint64_t offset, uint64_t count,
                              uint64_t a3, uint64_t a4, uint64_t a5);

static inline struct fd_ref fd_get_node(struct thread *t, uint64_t fd,
                                        uint64_t *offset_out,
                                        uint64_t *fd_flags_out) {
  struct fd_ref ref = { .node = NULL, .borrowed = false };
  if (!t || !t->files || fd >= MAX_FDS)
    return ref;

  /* Fast-path: single-threaded file table (ref_count == 1).
   * No concurrent thread shares this table, so no thread can close or replace
   * this descriptor under our feet during synchronous syscall handling.
   * Skip files->lock and skip vfs_node_ref() atomic operations entirely. */
  if (t->files->ref_count == 1) {
    if (fd < t->files->capacity) {
      vfs_node_t *node = t->files->fds[fd];
      if (node && node != FD_RESERVED) {
        ref.node = node;
        ref.borrowed = true;
        if (offset_out)
          *offset_out = fd_offset_get_locked(t, fd);
        if (fd_flags_out)
          *fd_flags_out = t->files->fd_flags[fd];
        return ref;
      }
    }
    return ref;
  }

  /* Slow-path: multi-threaded shared file table (CLONE_FILES).
   * A sibling thread could concurrently close/reuse this slot while I/O is in flight.
   * Acquire files->lock and bump node->refcount. */
  spinlock_acquire(&t->files->lock);
  if (fd < t->files->capacity) {
    vfs_node_t *node = t->files->fds[fd];
    if (node && node != FD_RESERVED) {
      vfs_node_ref(node);
      ref.node = node;
      ref.borrowed = false;
      if (offset_out)
        *offset_out = fd_offset_get_locked(t, fd);
      if (fd_flags_out)
        *fd_flags_out = t->files->fd_flags[fd];
    }
  }
  spinlock_release(&t->files->lock);
  return ref;
}

static inline void fd_put_node(struct fd_ref ref) {
  if (ref.node && !ref.borrowed) {
    vfs_close(ref.node);
  }
}

#if SYSCALL_LOG
static inline void open_log_entry(int dirfd, const char *kpath, uint64_t flags,
                           uint64_t mode)
{
  struct thread *log_t = sched_get_current();
  if (!log_t || !syscall_log_allowed(log_t))
    return;
  const char *accmode = "RDONLY";
  if ((flags & O_ACCMODE) == O_WRONLY)
    accmode = "WRONLY";
  else if ((flags & O_ACCMODE) == O_RDWR)
    accmode = "RDWR";
  kprintf("[SYSCALL] open dirfd=%d path=\"%s\" flags=0x%llx(%s%s%s%s%s%s%s) mode=0%llo\n",
        dirfd, kpath, (unsigned long long)flags, accmode,
        (flags & O_CREAT) ? "|CREAT" : "",
        (flags & O_EXCL) ? "|EXCL" : "",
        (flags & O_TRUNC) ? "|TRUNC" : "",
        (flags & O_APPEND) ? "|APPEND" : "",
        (flags & O_NONBLOCK) ? "|NONBLOCK" : "",
        (flags & O_CLOEXEC) ? "|CLOEXEC" : "",
        (unsigned long long)mode);
}

static inline void open_log_result(const char *kpath, int64_t ret)
{
  struct thread *log_t = sched_get_current();
  if (!log_t || !syscall_log_allowed(log_t))
    return;
  if (ret >= 0)
    kprintf("[SYSCALL] open path=\"%s\" -> fd=%lld\n", kpath,
          (long long)ret);
  else
    kprintf("[SYSCALL] open path=\"%s\" -> errno=%lld\n", kpath,
          (long long)-ret);
}
#endif

#endif
