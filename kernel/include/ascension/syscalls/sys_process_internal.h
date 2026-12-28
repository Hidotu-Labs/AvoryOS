#ifndef SYS_PROCESS_INTERNAL_H
#define SYS_PROCESS_INTERNAL_H

#include <ascension/fs/vfs.h>
#include <ascension/sched/wait.h>
#include <stdbool.h>
#include <stdint.h>

struct thread;
struct mount_namespace;

/* Shared process syscall implementation details. These interfaces connect
 * lifecycle modules without exposing their handlers outside syscalls/. */
struct rusage {
  struct { int64_t tv_sec; int64_t tv_usec; } ru_utime;
  struct { int64_t tv_sec; int64_t tv_usec; } ru_stime;
  int64_t ru_maxrss;
  int64_t ru_ixrss;
  int64_t ru_idrss;
  int64_t ru_isrss;
  int64_t ru_minflt;
  int64_t ru_majflt;
  int64_t ru_nswap;
  int64_t ru_inblock;
  int64_t ru_oublock;
  int64_t ru_msgsnd;
  int64_t ru_msgrcv;
  int64_t ru_nsignals;
  int64_t ru_nvcsw;
  int64_t ru_nivcsw;
};

void process_fill_thread_rusage(struct thread *t, struct rusage *ru,
                                bool take_mm_lock);

void syscall_register_process_clone(void);
void syscall_register_process_exec(void);
void syscall_register_process_exit(void);
void syscall_register_process_wait(void);
void syscall_register_pidfd(void);

uint8_t process_nice_to_sched_priority(int nice);
void process_mount_cleanup(struct mount_namespace **ns);

int64_t process_pidfd_reserve(struct thread *t, int *out_fd,
                              vfs_node_t **out_node);
void process_pidfd_publish(struct thread *t, int fd, vfs_node_t *node,
                           uint32_t pid, uint64_t flags);
void process_pidfd_abort(struct thread *t, int fd, vfs_node_t *node);
int process_pidfd_target(struct thread *t, uint32_t fd, uint32_t *pid_out);
/* True if pid still names the process that held it at since_ms. */
bool process_pidfd_task_since(uint32_t pid, uint64_t since_ms);
wait_queue_t *process_pidfd_wait_queue(void);
void pidfd_wake_waiters(void);
void pidfd_notify_exit(uint32_t pid);

#endif
