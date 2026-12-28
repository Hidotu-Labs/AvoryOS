/* Shared by mount_namespace.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_CORE_MOUNT_NAMESPACE_INTERNAL_H
#define SRC_FS_CORE_MOUNT_NAMESPACE_INTERNAL_H

#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/devfs.h>
#include <ascension/fs/fuse.h>
#include "lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/sched/namespace.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/sched_internal.h>

struct mount_link {
  uint64_t id, parent_id, flags;
  vfs_node_t *point, *target;
  char source[64], type[32], path[256];
  bool detached;
  /* A block filesystem mounted in place has taken over the point's own node,
   * so the point no longer names the directory its parent still returns.
   * These hold that directory's identity from before the mount. */
  bool adopted;
  uint64_t covered_inode;
  void *covered_device;
  struct mount_link *next;
};
struct mount_namespace {
  uint32_t id;
  uint32_t refs;
  spinlock_t lock;
  struct mount_link *mounts;
  vfs_node_t *initial_root;
};

vfs_node_t *vfs_task_root(void);
vfs_node_t *vfs_backing_node(vfs_node_t *n);
uint64_t vfs_mount_flags(vfs_node_t *n);
vfs_node_t *make_view(vfs_node_t *b, vfs_node_t *parent, uint64_t id);
bool vfs_namespace_node_path(vfs_node_t *n, char *buffer, size_t size);
struct mount_link *new_link(vfs_node_t *p, vfs_node_t *t, uint64_t id,
                                   const char *s, const char *f,
                                   const char *path);
void ns_put(struct mount_namespace *ns);
static inline struct mount_namespace *current_ns(void) {
  struct thread *t = sched_get_current();
  return t ? t->mount_ns : NULL;
}
static inline bool same_inode(vfs_node_t *a, vfs_node_t *b) {
  a = vfs_backing_node(a);
  b = vfs_backing_node(b);
  return a && b && (a == b || (a->inode == b->inode && a->device == b->device));
}
static inline void copy_covered(struct mount_link *to, const struct mount_link *from) {
  to->adopted = from->adopted;
  to->covered_inode = from->covered_inode;
  to->covered_device = from->covered_device;
}

#endif
