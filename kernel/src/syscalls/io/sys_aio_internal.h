/* Shared by sys_aio.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SYSCALLS_IO_SYS_AIO_INTERNAL_H
#define SRC_SYSCALLS_IO_SYS_AIO_INTERNAL_H

#include <ascension/syscalls/sys_io_shared.h>
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/ramfs.h>
#include <ascension/fs/tmpfs.h>
#include <ascension/fs/vfs.h>
#include "../../lib/rbtree.h"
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

#define PIPE_BUF_SIZE 65536

extern inotify_instance_t *inotify_instances[MAX_INOTIFY_INSTANCES];
extern uint32_t next_instance_id;
extern uint32_t next_watch_id;
extern const struct vfs_node_ops aio_anon_node_ops;
uint64_t sys_eventfd2(uint64_t initval, uint64_t flags, uint64_t a2,
                              uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_timerfd_create(uint64_t clockid, uint64_t flags,
                                    uint64_t a2, uint64_t a3, uint64_t a4,
                                    uint64_t a5);
uint64_t sys_timerfd_settime(uint64_t fd, uint64_t flags_arg,
                                     uint64_t new_value_ptr,
                                     uint64_t old_value_ptr, uint64_t a4,
                                     uint64_t a5);
uint64_t sys_timerfd_gettime(uint64_t fd, uint64_t curr_value_ptr,
                                     uint64_t a2, uint64_t a3, uint64_t a4,
                                     uint64_t a5);
uint64_t sys_tee(uint64_t fd_in, uint64_t fd_out, uint64_t len,
                        uint64_t flags, uint64_t a4, uint64_t a5);
uint64_t sys_pipe2(uint64_t pipefd_ptr, uint64_t flags, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5);

static inline bool aio_is_nonblock(struct thread *t, vfs_node_t *node) {
    if (!t)
        return true;
    if (t->current_io_flags & IO_FLAGS_VALID)
        return (t->current_io_flags & O_NONBLOCK) != 0;
    for (uint32_t i = 0; i < thread_fd_capacity(t); i++) {
        if (t->files->fds[i] == node)
            return (t->files->fd_flags[i] & O_NONBLOCK) != 0;
    }
    return false;
}

#endif
