/* Shared by procfs_pid.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_PSEUDO_PROCFS_PID_INTERNAL_H
#define SRC_FS_PSEUDO_PROCFS_PID_INTERNAL_H

#include <ascension/sched/cputime.h>
#include "procfs_internal.h"

#define PROCFS_NS_ENTRY_COUNT \
  (sizeof(procfs_ns_entries) / sizeof(procfs_ns_entries[0]))

// /proc/<pid>/ns/ support
//
// bwrap (and with it WebKitGTK's sandbox setup) opens /proc/<pid>/ns as a
// directory and fstatat()s the entries to read namespace IDs before it starts
// a sandbox; container runtimes do the same. UTS identity follows the task;
// other namespaces still have a single initial instance and cannot be cloned.
// The files have to exist and carry a stable inode number,
// because that number is how namespace identity is compared.  The entries are
// regular files rather than Linux's magic symlinks: the stat must succeed, and
// there is no meaningful target path to follow.
struct procfs_ns_entries_def {
  const char *name;
  uint32_t inode;
};

extern void epoll_notify_event(struct vfs_node *node, uint32_t events);

uint32_t str_to_pid(const char *s);
bool procfs_pid_ptrace_access(uint32_t pid);
uint32_t procfs_tid_stat_read(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_pollhist_read(vfs_node_t *node, uint32_t offset,
                                         uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_syscall_read(vfs_node_t *node, uint32_t offset,
                                        uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_status_read(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_comm_read(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_comm_write(vfs_node_t *node, uint32_t offset,
                                      uint32_t size, uint8_t *buffer);
uint32_t procfs_pid_statm_read(vfs_node_t *node, uint32_t offset,
                                      uint32_t size, uint8_t *buffer);
extern const struct procfs_ns_entries_def procfs_ns_entries[8];

// /proc/<pid>/stat
static inline bool procfs_pid_visible(uint32_t pid) {
  return pid_namespace_visible(sched_get_current(), pid) != 0;
}

#endif
