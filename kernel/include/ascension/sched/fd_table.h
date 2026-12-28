/* Per-process file descriptor table. */
#ifndef SCHED_FD_TABLE_H
#define SCHED_FD_TABLE_H

#include <ascension/fs/vfs.h>
#include <stdbool.h>
#include <stdint.h>
#include "lock/spinlock.h"

#define FD_INITIAL_CAPACITY 32
#define MAX_FDS 4096

/* Per-open metadata, shared by dup and fork. The name and file position
 * have the same lifetime; independent opens allocate independent objects. */
struct fd_path {
  uint64_t offset;
  uint32_t ref_count;
  char value[];
};

#define FD_META_CHUNK_SHIFT 6u
#define FD_META_CHUNK_SIZE (1u << FD_META_CHUNK_SHIFT) /* 64 entries = 512 B */
#define FD_META_CHUNK_MASK (FD_META_CHUNK_SIZE - 1u)
#define FD_META_CHUNK_COUNT (MAX_FDS >> FD_META_CHUNK_SHIFT)

/*
 * CLONE_FILES makes this object shared by all pthreads in a process. Keep
 * the arrays indirectly referenced from struct thread, as t->files->fds[n], so
 * that every thread observes one common table.
 */
struct fd_table {
  /* Unpublished Linux file wrappers, allocated lazily on demand under lock. */
  struct vfs_node **reserved_chunks[FD_META_CHUNK_COUNT];
  vfs_node_t **fds;
  uint64_t *fd_offsets;
  uint64_t *fd_flags;
  struct fd_path **fd_paths;
  /* Open-file description IDs, allocated lazily on demand under lock. */
  uint64_t *desc_id_chunks[FD_META_CHUNK_COUNT];
  void *array_buf;
  /* Retired flat buffers from shared (CLONE_FILES) expansions; kept live
   * until fd_table_destroy() so sibling threads reading without the lock
   * can never observe a use-after-free. */
  void *retired_bufs;
  /* Lowest descriptor which may be free. Protected by lock. */
  uint32_t next_fd;
  uint32_t max_fd;
  uint32_t capacity;
  uint32_t ref_count;
  spinlock_t lock;
};

struct vfs_node *fd_reserved_take_locked(struct fd_table *files, int fd);
bool fd_reserved_set_locked(struct fd_table *files, int fd, struct vfs_node *node);
struct vfs_node *fd_reserved_get_locked(const struct fd_table *files, int fd);

static inline void fd_table_note_fd_locked(struct fd_table *files, uint32_t fd) {
  if (files && fd + 1 > files->max_fd)
    files->max_fd = fd + 1;
}

#endif
