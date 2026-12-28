/* Shared by fuse.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_FUSE_FUSE_INTERNAL_H
#define SRC_FS_FUSE_FUSE_INTERNAL_H

#include <ascension/fs/fuse.h>
#include "fuse_protocol.h"
#include <ascension/fs/devfs.h>
#include <ascension/fs/mount_namespace.h>
#include "arch/uaccess.h"
#include "lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include <ascension/socket/epoll.h>
#include <ascension/syscalls/sys_io_shared.h>

/* Native FUSE: lookup/read plus write-through data and namespace operations
 * (WRITE, CREATE, MKNOD, MKDIR, UNLINK, RMDIR, RENAME, LINK, SYMLINK, SETATTR).
 * There is no FUSE page cache: every write goes straight to the daemon.
 * Userspace sees the real FUSE protocol on /dev/fuse, not extracted files.
 * Never hold the connection lock over user copies, allocation or RPC waits. */
#define FUSE_CHUNK 65536u
#define FUSE_MAX_CONNECTIONS 128u
struct fuse_request {
  struct fuse_request *next;
  uint32_t refs, in_len, out_capacity, out_len, opcode;
  uint64_t unique;
  int error;
  bool sent, done, listed, background, no_reply;
  uint8_t *in, *out;
};
struct fuse_connection {
  spinlock_t lock;
  wait_queue_t readers, changed;
  struct fuse_request *requests, *tail;
  uint64_t next_unique, mount_flags;
  uint32_t refs, dev_refs, queued, nodes, uid, gid, max_read, minor, max_write;
  uint32_t device_slot;
  bool mounted, disconnected, initialized, allow_other, detached, atomic_trunc;
  vfs_node_t *device;
};

extern spinlock_t device_slots_lock;
extern struct fuse_connection *device_slot_conns[FUSE_MAX_CONNECTIONS];
void conn_put(struct fuse_connection *c);
void fuse_disconnect(struct fuse_connection *c);
int sleep_locked(struct fuse_connection *c, wait_queue_t *wq);
struct fuse_request *request_new(uint32_t opcode, uint64_t nodeid,
                                        const void *in, uint32_t len,
                                        uint32_t capacity);
int fuse_submit(struct fuse_connection *c, struct fuse_request *r);
void fuse_background(struct fuse_connection *c, uint32_t opcode, uint64_t nid,
                         const void *in, uint32_t len, bool no_reply);
uint32_t device_read(vfs_node_t *node, uint32_t off, uint32_t size, uint8_t *buf);
uint32_t device_write(vfs_node_t *node, uint32_t off, uint32_t size, uint8_t *buf);
vfs_node_t *device_open(vfs_node_t *template);
static inline void conn_get(struct fuse_connection *c) {
  __atomic_add_fetch(&c->refs, 1, __ATOMIC_RELAXED);
}
static inline void req_put(struct fuse_request *r) {
  if (__atomic_sub_fetch(&r->refs, 1, __ATOMIC_ACQ_REL) == 0) {
    kfree(r->in); kfree(r->out); kfree(r);
  }
}
static inline void remove_locked(struct fuse_connection *c, struct fuse_request *r) {
  struct fuse_request **p = &c->requests, *prev = NULL;
  while (*p && *p != r) { prev = *p; p = &(*p)->next; }
  if (*p) {
    *p = r->next;
    if (c->tail == r) c->tail = prev;
    c->queued--; r->listed = false; r->next = NULL;
  }
}

#endif
