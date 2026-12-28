#ifndef FS_VFS_H
#define FS_VFS_H

#include "lib/list.h"
#include "lib/rave_tree.h"
#include "lock/spinlock.h"
#include <ascension/fs/vfs_rcu.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FS_FILE 0x01
#define FS_DIRECTORY 0x02
#define FS_CHARDEV 0x03
#define FS_BLOCKDEV 0x04
#define FS_PIPE 0x05
#define FS_SYMLINK 0x06
#define FS_SOCKET 0x07
#define FS_EPOLL 0x09
#define FS_PERSISTENT 0x10
#define FS_NONBLOCK 0x20
#define FS_DENTRY_NOCACHE 0x40
#define FS_PAGE_CACHE 0x80
/* Mount markers live outside FS_TYPE_MASK.  A node used as a mountpoint is
 * still whatever it was (almost always a directory), and every type check in
 * the kernel is `flags & FS_TYPE_MASK`; setting a type bit here corrupted the
 * directory bit into 0x0A and made operations like mkdirat() fail with
 * ENOTDIR on /run after userland mounted a tmpfs over it. */
#define FS_MOUNTPOINT 0x100
/* The filesystem removed this name but live descriptors, mappings or caches
 * still reference the node.  vfs_close() destroys the device payload through
 * ->destroy and frees the node when the last reference drops. */
#define FS_DELETED 0x200
/* Filesystem-owned ephemeral root: destroy payload on its final reference. */
#define FS_AUTODESTROY 0x400
/* Filesystem backing is forced read-only because its on-disk feature set
 * exceeds this driver's writable support. Unlike per-mount MS_RDONLY, this
 * cannot be cleared by a remount. */
#define FS_READONLY 0x800
/* Set together with FS_READONLY when only this file refuses writes (the exFAT
 * read-only attribute). The mount is writable, so mode and times can change. */
#define FS_READONLY_FILE 0x10000
/* FIFO inode on a filesystem that may return several VFS nodes for the same
 * inode (ext2/ext4). node->device belongs to the filesystem, so fifo_open()
 * keys the shared pipe state by (device, inode) instead of storing it there. */
#define FS_FIFO_SHARED 0x1000
/* Private per-filesystem node flag (used by exFAT for NoFatChain streams). */
#define FS_EXFAT_CONTIG 0x2000
// Readiness edges are delivered by the producer, even for always-readable files.
#define FS_POLL_NOTIFY_EDGES 0x4000
/* Every change that makes this node ready calls epoll_notify_event(), so
 * epoll needs only an occasional safety rescan (see ep_rescan_items()). */
#define FS_POLL_NOTIFIES 0x8000
#define FS_TYPE_MASK 0x0F

/* Live-object markers.  A node or cached page that has been freed has its
 * marker cleared, and anything that reaches the object through a stale pointer
 * can say so instead of trusting random memory.  Both values are also checked
 * against the HHDM/managed-RAM window first, so a wild address is rejected
 * before it is dereferenced. */
#define VFS_NODE_MAGIC 0x4E4F4445u /* "NODE" */
#define VFS_PAGE_MAGIC 0x50414745u /* "PAGE" */

// Poll Events
#define POLLIN     0x0001
#define POLLPRI    0x0002  /* Out-of-band / secondary readable (pidfds use it) */
#define POLLRDNORM 0x0040  /* Normal data readable (same as EPOLLRDNORM) */
#define POLLOUT    0x0004
#define POLLWRNORM 0x0100  /* Normal data writable (same as EPOLLWRNORM) */
#define POLLERR    0x0008
#define POLLHUP    0x0010
#define POLLNVAL   0x0020

struct vfs_node;
typedef struct vfs_page {
  uint32_t offset;       // Byte offset within the file (page aligned)
  uint32_t magic;        // VFS_PAGE_MAGIC while the object is live
  uint64_t frame_phys;   // Physical address of the frame
  bool dirty;            // True if data has been modified but not written back
  bool loading;          // One owner is filling this page from the filesystem
  bool uptodate;         // Frame contains a complete, valid file page
  bool writeback;        // Filesystem write is currently using this frame
  uint32_t refs;         // Packed: transient count | VFS_PAGE_EVICTED
  uint32_t fill_tid;      // Thread that published this page while loading
  uint64_t dirty_seq;    // Detects modifications racing with writeback
  /* Deferred-free link (fs/vfs_rcu.c): a lockless vfs_cache_lookup() may have
   * observed this page in the radix tree and be about to take a reference
   * when the last put releases it, so the object and its frame are handed to
   * the grace-period queue instead of being freed inline. */
  struct vfs_rcu_head rcu;
} vfs_page_t;

/* Transient-reference word.  The low 31 bits count transient users (the tree
 * itself owns the page, not a reference); the top bit is the eviction marker.
 * A page is freed exactly once, by whichever transition below takes it to
 * "zero + marker":
 *
 *  - vfs_page_put() drops a transient ref; a result of exactly the marker
 *    means this put owned the last reference of an already-evicted page.
 *  - vfs_page_evict() marks the page evicted after it left the tree; a result
 *    of 0 means it was removed while no transient user held it.
 *  - vfs_page_tryref() (the lockless lookup path) adds a transient ref only
 *    while the marker is clear, so it can never revive an evicted page whose
 *    release already observed zero users.
 *
 * Packing both into one word is what lets a plain ref drop stay lock-free:
 * two racing owners cannot both observe "zero + marker", so exactly one of
 * them frees.  Keep every access to `refs` on these helpers. */
#define VFS_PAGE_EVICTED (1u << 31)

static inline uint32_t vfs_page_ref_count(const vfs_page_t *page) {
  return __atomic_load_n(&((vfs_page_t *)page)->refs, __ATOMIC_RELAXED) &
         ~VFS_PAGE_EVICTED;
}

static inline bool vfs_page_is_evicted(const vfs_page_t *page) {
  return (__atomic_load_n(&((vfs_page_t *)page)->refs, __ATOMIC_RELAXED) &
          VFS_PAGE_EVICTED) != 0;
}

static inline void vfs_page_get(vfs_page_t *page) {
  __atomic_add_fetch(&page->refs, 1, __ATOMIC_RELAXED);
}

/* Drop a transient ref; returns true when the caller must free the page. */
static inline bool vfs_page_put(vfs_page_t *page) {
  return __atomic_sub_fetch(&page->refs, 1, __ATOMIC_ACQ_REL) ==
         VFS_PAGE_EVICTED;
}

/* Mark the page evicted after it left the tree; returns true when the caller
 * must free it.  Must be called exactly once per page, after tree removal. */
static inline bool vfs_page_evict(vfs_page_t *page) {
  return __atomic_fetch_or(&page->refs, VFS_PAGE_EVICTED, __ATOMIC_ACQ_REL) == 0;
}

/* Try to take a transient ref without reviving an evicted page.  Returns false
 * when the page is already evicted (its release is in flight), which is the
 * state a lockless vfs_cache_lookup() can observe after losing the race to
 * vfs_cache_invalidate().  Mirrors vfs_node_tryref(). */
static inline bool vfs_page_tryref(vfs_page_t *page) {
  uint32_t refs = __atomic_load_n(&page->refs, __ATOMIC_RELAXED);
  for (;;) {
    if (refs & VFS_PAGE_EVICTED)
      return false;
    if (__atomic_compare_exchange_n(&page->refs, &refs, refs + 1, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
      return true;
  }
}

/* Longest name of one path component, without the terminator (NAME_MAX). */
#define VFS_NAME_MAX 255

struct dirent {
  char name[VFS_NAME_MAX + 1];
  uint32_t ino;
  uint8_t d_type; // DT_* value; readdir backends fill this in
  uint64_t d_off; // Opaque cookie to resume after this entry.
};

/* Directory entry types (Linux DT_* values). */
#define DT_UNKNOWN 0
#define DT_FIFO 1
#define DT_CHR 2
#define DT_DIR 4
#define DT_BLK 6
#define DT_REG 8
#define DT_LNK 10
#define DT_SOCK 12

/* Map a vfs_node flags word to the directory entry type reported by readdir. */
static inline uint8_t vfs_dtype(uint32_t flags) {
  switch (flags & FS_TYPE_MASK) {
  case FS_FILE:      return DT_REG;
  case FS_DIRECTORY: return DT_DIR;
  case FS_CHARDEV:   return DT_CHR;
  case FS_BLOCKDEV:  return DT_BLK;
  case FS_SYMLINK:   return DT_LNK;
  case FS_SOCKET:    return DT_SOCK;
  case FS_PIPE:      return DT_FIFO;
  default:           return DT_UNKNOWN;
  }
}

typedef uint32_t (*read_type_t)(struct vfs_node *, uint32_t, uint32_t,
                                uint8_t *);
typedef uint32_t (*write_type_t)(struct vfs_node *, uint32_t, uint32_t,
                                 uint8_t *);
/* Wide offsets for backends that do not use the 32-bit native page cache. */
struct vfs_io64 {
  uint64_t (*size)(struct vfs_node *);
  uint32_t (*read)(struct vfs_node *, uint64_t, uint32_t, uint8_t *);
  uint32_t (*write)(struct vfs_node *, uint64_t, uint32_t, uint8_t *);
  uint32_t (*append)(struct vfs_node *, uint32_t, uint8_t *, uint64_t *);
  int (*truncate)(struct vfs_node *, uint64_t);
};
typedef void (*open_type_t)(struct vfs_node *);
typedef void (*close_type_t)(struct vfs_node *);
typedef struct vfs_node *(*open_instance_type_t)(struct vfs_node *);
typedef int (*ioctl_type_t)(struct vfs_node *, uint32_t request, uint64_t arg);
typedef struct dirent *(*readdir_type_t)(struct vfs_node *, uint64_t);
/* Batched readdir: walk entries from `cookie`, calling emit() for each one.
 * emit() returns 0 to take the entry and continue, nonzero to stop without
 * taking it (the caller resumes from the last taken entry's d_off). Returns 0
 * at end of directory or when emit() stopped, negative on error. */
typedef int (*readdir_emit_t)(void *ctx, const struct dirent *d);
typedef int (*readdir_batch_type_t)(struct vfs_node *, uint64_t cookie,
                                    readdir_emit_t emit, void *ctx);
typedef struct vfs_node *(*finddir_type_t)(struct vfs_node *, char *name);
typedef int (*create_type_t)(struct vfs_node *, char *name,
                             uint16_t permission);
typedef int (*mkdir_type_t)(struct vfs_node *, char *name, uint16_t permission);
typedef int (*mknod_type_t)(struct vfs_node *, char *name, uint16_t permission,
                            uint32_t flags, void *device);
typedef int (*unlink_type_t)(struct vfs_node *, char *name);
typedef int (*rmdir_type_t)(struct vfs_node *, char *name);
typedef int (*readlink_type_t)(struct vfs_node *, char *buf, uint32_t size);
typedef int (*symlink_type_t)(struct vfs_node *, char *name, char *target);
/* Hard link: add `name` in this directory for the existing inode `target`
 * (same filesystem). Returns 0 or a negative errno. */
typedef int (*link_type_t)(struct vfs_node *dir, char *name,
                           struct vfs_node *target);
typedef int (*rename_type_t)(struct vfs_node *, char *old_name, char *new_name);
typedef int (*chmod_type_t)(struct vfs_node *, uint16_t permission);
typedef int (*chown_type_t)(struct vfs_node *, uint32_t uid, uint32_t gid);
typedef int (*truncate_type_t)(struct vfs_node *, uint32_t);
typedef uint64_t (*mmap_type_t)(struct vfs_node *, uint64_t addr,
                                uint64_t length, uint64_t prot, uint64_t flags,
                                uint64_t offset);
typedef int (*poll_type_t)(struct vfs_node *, int events);
#define FALLOC_FL_KEEP_SIZE  0x01
#define FALLOC_FL_PUNCH_HOLE 0x02
typedef int (*fallocate_type_t)(struct vfs_node *, int mode, uint32_t offset,
                                uint32_t len);
// statfs structure (Linux x86_64 ABI compatible)
// All fields are 'long' (8 bytes on x86_64).
// f_fsid is __kernel_fsid_t = int[2] = exactly 8 bytes — NOT uint64_t[2].
struct statfs_buf {
  int64_t f_type;
  int64_t f_bsize;
  int64_t f_blocks;
  int64_t f_bfree;
  int64_t f_bavail;
  int64_t f_files;
  int64_t f_ffree;
  int32_t f_fsid[2]; /* __kernel_fsid_t: two int32 = 8 bytes total */
  int64_t f_namelen;
  int64_t f_frsize;
  int64_t f_flags;
  int64_t f_spare[4];
};

typedef int (*statfs_type_t)(struct vfs_node *, struct statfs_buf *buf);

typedef struct rave_tree vfs_pc_tree_t;
static inline void vfs_pc_tree_init_raw(vfs_pc_tree_t *t) { rave_init(t); }
static inline void vfs_pc_tree_set_defer(vfs_pc_tree_t *t,
                                         void (*fn)(void *, void *), void *c) {
  rave_set_deferred_free(t, fn, c);
}
static inline void *vfs_pc_tree_lookup(const vfs_pc_tree_t *t, uint64_t k) {
  return rave_lookup_exclusive(t, k);
}
static inline void *vfs_pc_tree_lookup_lockless(const vfs_pc_tree_t *t,
                                                uint64_t k, bool *stable) {
  return rave_lookup_lockless(t, k, stable);
}
static inline int vfs_pc_tree_insert(vfs_pc_tree_t *t, uint64_t k, void *v) {
  return rave_insert(t, k, v);
}
static inline void *vfs_pc_tree_delete(vfs_pc_tree_t *t, uint64_t k) {
  return rave_erase(t, k);
}
static inline void vfs_pc_tree_destroy(vfs_pc_tree_t *t, void (*rel)(void *)) {
  rave_destroy(t, rel);
}
static inline bool vfs_pc_tree_for_each(vfs_pc_tree_t *t,
                                        bool (*cb)(uint64_t, void *, void *),
                                        void *ctx) {
  return rave_for_each(t, cb, ctx);
}
static inline bool vfs_pc_tree_for_each_range(
    vfs_pc_tree_t *t, uint64_t f, uint64_t l,
    bool (*cb)(uint64_t, void *, void *), void *ctx) {
  return rave_for_each_range(t, f, l, cb, ctx);
}
static inline bool vfs_pc_tree_validate(const vfs_pc_tree_t *t) {
  return rave_validate(t);
}

typedef struct vfs_node_ops {
  /* Optional append operation. Returns the actual end position on success;
   * disk backends select persistent EOF under their transaction ownership. */
  uint32_t (*append)(struct vfs_node *, uint32_t, uint8_t *, uint32_t *);
  create_type_t create;
  mkdir_type_t mkdir;
  mknod_type_t mknod;
  unlink_type_t unlink;
  rmdir_type_t rmdir;
  readlink_type_t readlink;
  struct vfs_node *(*get_link)(struct vfs_node *); /* Owned proc magic-link target. */
  symlink_type_t symlink;
  link_type_t link;
  rename_type_t rename;
  chmod_type_t chmod;
  chown_type_t chown;
  truncate_type_t truncate;
  uint64_t (*mmap_phys_fault)(struct vfs_node *node, uint64_t file_offset);
  statfs_type_t statfs;
  uint32_t (*get_nlink)(struct vfs_node *); // Optional dynamic link count
  fallocate_type_t fallocate;
} vfs_node_ops_t;

#define VFS_OP(node, field) ((node)->ops ? (node)->ops->field : NULL)

typedef struct vfs_dir_state {
  uint64_t readdir_cursor_cookie;
  uint32_t readdir_cursor_offset;
  uint32_t readdir_cursor_generation;
  uint32_t finddir_hint_block;
  uint32_t readdir_generation;
  spinlock_t readdir_cursor_lock;
} vfs_dir_state_t;

typedef struct vfs_node {
  struct vfs_node *view_backing; /* Namespace path view; callbacks use the backing inode. */
  struct vfs_node *view_parent; /* Owned path ancestry, not the backing inode parent. */
  /* Owned parent for ordinary VFS nodes. This keeps openat(dirfd, "..")
   * anchored to the opened directory even after its pathname is removed. */
  struct vfs_node *parent_node;
  spinlock_t parent_lock;
  uint64_t mount_id; // Stable VFS mount identity, inherited during lookup
  uint64_t filesystem_mount_flags; // Immutable backing RO/NOSUID/NODEV/NOEXEC policy
  char name[VFS_NAME_MAX + 1];
  uint32_t mask; // Permissions
  uint32_t uid;
  uint32_t gid;
  uint32_t flags; // Node type
  uint32_t inode;
  uint32_t length; // Size of file
  uint32_t impl;   // Implementation-defined
  uint32_t atime; // Access time
  uint32_t mtime; // Modification time
  uint32_t ctime; // Creation time
  void *device;   // Optional binding to a device or filesystem payload

  read_type_t read;
  write_type_t write;
  const struct vfs_io64 *io64;
  open_type_t open;
  close_type_t close;
  close_type_t destroy; // Release device payload once a retired node is final
  open_instance_type_t open_instance; // Optional per-open node factory
  readdir_type_t readdir;
  readdir_batch_type_t readdir_batch; /* optional fast path for getdents */
  finddir_type_t finddir;
  mmap_type_t mmap; // Device-specific mmap handler
  /* Device-physical mappings installed on demand by the VMA fault path.  When
   * mmap_phys_pte_flags is nonzero, the fault path maps pages through
   * ops->mmap_phys_fault(node, file_offset) -> physical address (0 = no page).
   * The mmap handler then only validates and registers the VMA; it writes no
   * PTEs up front, so mapping a large framebuffer costs nothing until touched. */
  uint64_t mmap_phys_pte_flags;
  poll_type_t poll; // Device-specific poll handler
  ioctl_type_t ioctl; // Device-specific ioctl handler
  /* Shared table of cold/mutating/rare callbacks (NULL when unused). */
  const struct vfs_node_ops *ops;
  void *wait_queue; // Pointer to wait_queue_t for poll() wakeups
  /* In-memory extended-attribute list head (fs/xattr.c, opaque
   * xattr_entry_t *). NULL when the node carries no xattrs. vfs_node_init()
   * zeroes it; vfs_close()/vfs_node_retire() release it. */
  void *xattrs;

  struct list_head ep_watchers; // List of epitem_t watching this node
  spinlock_t ep_lock;           // Lock for ep_watchers

  struct vfs_node *ptr; // Used by mountpoints and symlinks
  /* Reference count for memory management.
   *
   * Touched from every CPU at once: two threads routinely open() and close()
   * the same node (a shared /dev/tty, a PTY master held by a shell and its
   * child, or a dentry/path-cache hit racing the last close), and vfs_close()
   * runs without any lock at all.  Plain ++/-- lost updates, which drove the
   * count to zero while a reference was still live and kfree()'d a node that
   * somebody was about to read through.  Use the helpers below. */
  uint32_t refcount;
  uint32_t magic; // VFS_NODE_MAGIC while the node is live

  vfs_pc_tree_t pages;     // Cached pages keyed by file page index
  spinlock_t pages_lock;   // Serializes compound cache/value-lifetime changes

  /* Direct Radix Level-1 Leaf Cache for Fast Page Cache Lookup */
  uint64_t pc_cache_chunk; // Page index >> 6 (identifies 256KB chunk)
  void *pc_cache_leaf;     // Cached level-1 radix node pointer
  uint32_t pc_cache_seq;   // Tree mutation seq when cached

  /* Adaptive on-demand readahead tracking */
  uint32_t ra_prev_offset;
  uint32_t ra_window;
  uint32_t ra_seq_hits;
  /* Serializes position-based write()s to a regular file (Linux holds the
   * inode lock for this): read f_pos, write, advance as one step. */
  uint32_t write_pos_lock;
  uint32_t fault_ra_window; // async window queued by cold mmap faults
  uint32_t fault_ra_next;   // where the last one ended (nonrotational only)
  /* Writers inside vfs_cache_write_begin/end, and a count of everything that
   * may have made a write's data stale since. Both under pages_lock. */
  uint32_t pc_writers;
  uint32_t pc_write_gen;
  /* Serializes final-close and explicit retirement so only one path releases
   * payload state and queues the node for RCU reclamation. */
  uint32_t reclaim_state;
  /* Packed boolean flags to eliminate alignment holes. */
  bool mmap_shared_only;
  bool mmap_private_pmm_refs;
  bool mmap_shared_pmm_refs;
  /* Set by a filesystem that keeps all nodes of a file coherent, which makes
   * it safe to cache what write() stored (vfs_cache_write_end). */
  bool cache_writes;
  bool fresh_lookups; /* directory: finddir() builds a new node on each call */
  bool nonrotational; /* on a disk without seek time */
  bool pc_registered;

  /* Optional sequential readdir cursor & finddir hint, allocated lazily for
   * directories only so regular files pay just one NULL pointer. */
  struct vfs_dir_state *dir_state;

  /* Deferred-reclamation link (fs/vfs_rcu.c).  Valid only while the node sits
   * on the free queue after its last reference dropped; overwritten by the
   * next queueing and never read once the node is gone.  Keeping the link in
   * the node avoids an allocation on the last-close path, which must not fail.
   */
  struct vfs_rcu_head rcu;

  /* Page-cache registry link (fs/page_cache.c). Set while the node holds
   * cached pages, so drop_caches and OOM reclaim reach files that no dentry or
   * mapping keeps reachable. pc_registered is guarded by pages_lock; pc_link
   * by the registry lock. */
  struct list_head pc_link;
  /* lapic ms of the last cache access. The idle trim releases a node's clean
   * pages once this is old enough. */
  uint64_t pc_last_ms;
  uint8_t pc_skip;      /* kswapd passes that still leave this file out */
  uint8_t pc_skip_next; /* and how many the next useless scan adds */
} vfs_node_t;

extern vfs_node_t *fs_root;
bool vfs_in_group(uint32_t gid);
bool vfs_access(vfs_node_t *node, uint32_t requested);
bool vfs_may_remove(vfs_node_t *parent, vfs_node_t *target);

// Standard API wrapper functions
uint64_t vfs_size(vfs_node_t *node);
uint32_t vfs_read(vfs_node_t *node, uint64_t offset, uint32_t size,
                  uint8_t *buffer);
uint32_t vfs_write(vfs_node_t *node, uint64_t offset, uint32_t size,
                   uint8_t *buffer);
uint32_t vfs_append(vfs_node_t *node, uint32_t size, uint8_t *buffer,
                    uint64_t *end_offset);
void vfs_open(vfs_node_t *node);
void vfs_close(vfs_node_t *node);

/* The filesystem unlinked `node`.  When nothing references it anymore its
 * ->destroy callback releases the device payload and the node is freed;
 * otherwise the last vfs_close() does both.  Backends that kfree() the node
 * outright in unlink/rmdir must call this instead. */
void vfs_node_retire(vfs_node_t *node);

/* True when `node` is a kernel pointer into managed RAM that still carries the
 * live-node marker.  Safe to call on a wild pointer: the RAM window is checked
 * before the marker is read. */
bool vfs_node_is_alive(const vfs_node_t *node);

/* Refcount helpers - see the note on vfs_node_t::refcount.  Every adjustment
 * of that field goes through these, including the ones made under a dentry or
 * path-cache bucket lock: vfs_close() takes no lock, so a bucket lock excludes
 * nothing. */
static inline void vfs_node_ref(vfs_node_t *node) {
  __atomic_add_fetch(&node->refcount, 1, __ATOMIC_RELAXED);
}

/* Takes a reference only if the node still has one, for cache lookups that
 * cannot tell whether the entry is being dropped on another CPU.  Returns false
 * when the caller must treat the entry as gone. */
static inline bool vfs_node_tryref(vfs_node_t *node) {
  uint32_t old = __atomic_load_n(&node->refcount, __ATOMIC_RELAXED);
  while (old != 0) {
    if (__atomic_compare_exchange_n(&node->refcount, &old, old + 1, false,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
      return true;
  }
  return false;
}

/* Drops a reference; returns true when this was the last one. */
static inline bool vfs_node_unref(vfs_node_t *node) {
  return __atomic_sub_fetch(&node->refcount, 1, __ATOMIC_ACQ_REL) == 0;
}
struct dirent *vfs_readdir(vfs_node_t *node, uint64_t cookie);
int vfs_readdir_batch(vfs_node_t *node, uint64_t cookie, readdir_emit_t emit,
                      void *ctx);
/* Set/clear FS_NONBLOCK on node and, for a namespace view, its backing. */
void vfs_node_set_nonblock(vfs_node_t *node, bool nonblock);
struct dirent *vfs_readdir_buffer(void);
vfs_node_t *vfs_finddir(vfs_node_t *node, char *name);
vfs_node_t *vfs_finddir_raw(vfs_node_t *dir, char *name);
vfs_node_t *vfs_finddir_fast(vfs_node_t *node, const char *name, uint16_t len,
                             uint32_t comp_hash, uint64_t name_prefix);
void vfs_dentry_invalidate(vfs_node_t *parent, const char *name);
// For successful create/mkdir/mknod/symlink of a previously free name: cheap
// and provably sufficient, see vfs.c.
void vfs_dentry_invalidate_created(vfs_node_t *parent, const char *name);
vfs_node_t *vfs_resolve_path_at(vfs_node_t *dir, const char *path);
vfs_node_t *vfs_resolve_path(const char *path);
void vfs_path_cache_drop(vfs_node_t *dir, const char *path);
int vfs_create(vfs_node_t *node, char *name, uint16_t permission);
int vfs_mkdir(vfs_node_t *node, char *name, uint16_t permission);
int vfs_unlink(vfs_node_t *node, char *name);
int vfs_rmdir(vfs_node_t *node, char *name);
int vfs_readlink(vfs_node_t *node, char *buf, uint32_t size);
int vfs_symlink(vfs_node_t *node, char *name, char *target);
int vfs_rename(vfs_node_t *node, char *old_name, char *new_name);
/* Cross-directory rename of a leaf node within one filesystem instance
 * (tmpfs and ext2/ext4 regular files/symlinks). Returns 0 or a
 * negative errno. */
int vfs_rename_cross(vfs_node_t *old_parent, char *old_name,
                     vfs_node_t *new_parent, char *new_name);
int vfs_chmod(vfs_node_t *node, uint16_t permission);
int vfs_chown(vfs_node_t *node, uint32_t uid, uint32_t gid);
int vfs_truncate(vfs_node_t *node, uint64_t size);
int vfs_fallocate(vfs_node_t *node, int mode, uint32_t offset, uint32_t len);
int vfs_mknod(vfs_node_t *node, char *name, uint16_t permission, uint32_t flags,
              void *device);
int vfs_poll(vfs_node_t *node, int events);
void vfs_node_init(vfs_node_t *node);
/* Set the owned parent used by openat(dirfd, "..") and magic-link walks. */
void vfs_node_set_parent(vfs_node_t *node, vfs_node_t *parent);
void vfs_node_release_parent(vfs_node_t *node);
vfs_node_t *vfs_node_parent_ref(vfs_node_t *node);
int vfs_mount(vfs_node_t *mountpoint, vfs_node_t *target);
/* `path` is the mountpoint as userspace sees it ("/run", "/tmp", ...).  It is
 * what /proc/mounts reports and what mountinfo(1)-style consumers match on;
 * pass NULL to fall back to the mountpoint node's own name.
 * Initial-namespace mounts consume one target reference on success and
 * acquire their own reference to a distinct mountpoint. Namespace-local
 * mounts acquire both references and leave the caller's references intact. */
int vfs_mount_ex(vfs_node_t *mountpoint, vfs_node_t *target,
                 const char *dev_name, const char *fs_type,
                 const char *path);
int vfs_initial_unmount(vfs_node_t *root, unsigned flags);
bool vfs_initial_is_tmpfs_root(vfs_node_t *node);
struct block_device;
int vfs_mount_inplace(vfs_node_t *node, vfs_node_t *saved,
                      struct block_device *dev, const char *dev_name,
                      const char *fs_type, const char *path,
                      int (*fs_flush)(vfs_node_t *),
                      void (*fs_free)(vfs_node_t *),
                      int (*fs_busy)(vfs_node_t *));
int vfs_inplace_unmount(vfs_node_t *point, unsigned flags);
int vfs_inplace_remount(vfs_node_t *point, bool read_only);
/* Wakes the mountinfo watchers of one mount namespace. */
void vfs_mount_changed(uint32_t namespace_id);
int vfs_statfs(vfs_node_t *node, void *buf);

/* In-memory extended attributes (fs/xattr.c). Generic per-node store backing
 * setxattr/getxattr/listxattr/removexattr so cp -a, tar, and Baloo don't spin
 * on EOPNOTSUPP. Only the user.* namespace is stored; anything else reports
 * EOPNOTSUPP. Returns 0 on success or a negative errno (-61 ENODATA, -17
 * EEXIST, -34 ERANGE, -7 E2BIG, -12 ENOMEM, -95 EOPNOTSUPP). get/list follow
 * Linux sizing semantics: a NULL/zero-size buffer returns the required size.
 * NOTE: ext2/ext4/fat hand out ephemeral nodes per lookup (dentry-cached),
 * so attributes there live for the cache lifetime, not across reboot. tmpfs
 * and ramfs nodes are persistent and fully correct. On-disk xattr blocks are
 * future work. */
int vfs_setxattr(vfs_node_t *node, const char *name, const void *value,
                 uint32_t size, int flags);
int vfs_getxattr(vfs_node_t *node, const char *name, void *value,
                 uint32_t size);
int vfs_listxattr(vfs_node_t *node, char *list, uint32_t size);
int vfs_removexattr(vfs_node_t *node, const char *name);
/* Release every xattr on `node` (NULL-safe). Called from vfs_close() and
 * vfs_node_retire() before the node is freed. */
void vfs_xattr_clear(vfs_node_t *node);
int vfs_posix_acl_check(vfs_node_t *node, uint32_t uid, uint32_t requested);
void vfs_posix_acl_chmod(vfs_node_t *node, uint16_t mode);

typedef struct vfs_mount_info {
  uint64_t mount_id;
  uint64_t parent_id;
  uint64_t flags;
  uint32_t anonymous_minor;
  char mountpoint[128];
  char target[128];
  char dev_name[64];
  char fs_type[32];
  /* Filesystem-specific options, comma-led (",user_id=1000,..."), or "". */
  char fs_opts[64];
} vfs_mount_info_t;

int vfs_get_mounts(vfs_mount_info_t *buffer, int max_count);
/* True when `node` is the root of a mount (statx STATX_ATTR_MOUNT_ROOT). */
bool vfs_is_mount_root(vfs_node_t *node);

// Page Cache API
bool vfs_cache_page_valid(const vfs_page_t *page);
/* Install the deferred-node-reclamation hook on a page cache tree.  Called
 * once per node from vfs_node_init(), before the tree is shared. */
void vfs_page_cache_tree_init(vfs_pc_tree_t *tree);
vfs_page_t *vfs_cache_lookup(vfs_node_t *node, uint32_t offset);
vfs_page_t *vfs_cache_insert(vfs_node_t *node, uint32_t offset, uint64_t frame);
size_t vfs_cache_page_count(void);
// In-place mount swap: keep a node out of the page-cache registry while its
// image is overwritten. detach returns whether the node was linked.
bool vfs_cache_registry_detach(vfs_node_t *node);
void vfs_cache_registry_attach(vfs_node_t *node, bool linked);
// Start the idle page-cache trim worker. Call once, after the scheduler is up.
void vfs_pc_trim_init(void);
// Start kswapd: pressure-driven background reclaim and writeback. Call once,
// after the scheduler is up and before memory pressure can build.
void vfs_pc_kswapd_init(void);

/* Page-cache reclaim and writeback counters, read by /proc/vmstat. */
struct vfs_pc_stats {
  uint64_t kswapd_passes;     /* kswapd passes that ran a reclaim walk */
  uint64_t kswapd_reclaimed;  /* pages kswapd released from clean cache */
  uint64_t idle_reclaimed;    /* pages the idle trim released */
  uint64_t writeback_nodes;   /* files visited by a writeback pass */
  uint64_t writeback_pages;   /* dirty pages written back */
};
void vfs_pc_stats_read(struct vfs_pc_stats *out);
void vfs_cache_invalidate(vfs_node_t *node, uint32_t offset);
void vfs_cache_invalidate_range(vfs_node_t *node, uint32_t offset,
                                uint32_t length);
/* For a filesystem that can have several nodes for one file: tell @node about
 * a write or a resize made through another one. */
void vfs_cache_peer_write(vfs_node_t *node, uint32_t offset, uint32_t length,
                          const uint8_t *buffer);
void vfs_cache_peer_truncate(vfs_node_t *node, uint32_t size);
/* Bracket a change of a file's data on disk. If nothing else changed the file
 * in between, vfs_cache_write_end() caches the pages @buffer (kernel memory)
 * covers, so reading a file back does not go to the disk. Pass length 0 when
 * there is nothing to cache. */
uint64_t vfs_cache_write_begin(vfs_node_t *node);
void vfs_cache_write_end(vfs_node_t *node, uint64_t token, uint32_t offset,
                         uint32_t length, const uint8_t *buffer);
void vfs_cache_update_or_invalidate(vfs_node_t *node, uint32_t offset,
                                    uint32_t length, const uint8_t *buffer);
void vfs_cache_clear(vfs_node_t *node);
void vfs_cache_clear_unused(vfs_node_t *node);
void vfs_cache_sync(vfs_node_t *node);
void vfs_cache_mark_dirty(vfs_node_t *node, uint32_t offset);
size_t vfs_cache_reclaim(vfs_node_t *node, size_t target);
// Reclaim up to `target` clean unmapped file pages. Returns 0 at once for a while
// after a scan that found little; _now always scans.
size_t mm_file_cache_reclaim(size_t target);
size_t mm_file_cache_reclaim_now(size_t target);
size_t vfs_dentry_reclaim_pages(size_t target);
// Sync dirty pages of every file the dentry cache holds (sync(2), suspend).
void vfs_dentry_sync_all(void);
vfs_page_t *vfs_cache_get_or_create(vfs_node_t *node, uint32_t offset);
/* As above. On failure *err says why: -ENOMEM and -EAGAIN (the page stayed busy
 * too long) are temporary, -EIO means the read itself failed. */
vfs_page_t *vfs_cache_get_or_create_err(vfs_node_t *node, uint32_t offset,
                                        int *err);
void vfs_cache_put(vfs_node_t *node, vfs_page_t *page);
bool vfs_cache_phase3_stress_test(void);
uint32_t vfs_cache_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                        uint8_t *buffer);
uint32_t vfs_cache_readahead(vfs_node_t *node, uint32_t offset, uint32_t max_bytes);
void vfs_cache_prefetch_async(vfs_node_t *node, uint32_t offset,
                              uint32_t length);
void vfs_cache_fault_readahead(vfs_node_t *node, uint32_t offset);
/* Demand-based exec prefetch (page_cache.c): record a cold fault of the
 * process running `exe`, and queue its recorded windows at the next exec. */
void vfs_exec_profile_note_cold(vfs_node_t *node, uint32_t offset,
                                const char *exe, uint64_t cold_index);
void vfs_exec_profile_prefetch(const char *exe);
void vfs_exec_profile_invalidate(void);
void vfs_exec_profile_drop_node(vfs_node_t *node);
void elf_meta_invalidate(void);
void elf_meta_drop_node(vfs_node_t *node);
bool vfs_cache_phase4_stress_test(void);
bool vfs_cache_phase5_stress_test(void);

/* Boot-time checks and benchmarks, gated on the kernel command line through
 * these entry points (`vfs_selftest=1` / `vfs_bench=1`).  They run once from
 * kmain after the root filesystem is mounted. */
void vfs_selftest_maybe_run(void);
/* Boot-time fill-integrity check, runs unconditionally once (see page_cache.c
 * for why it earned that). */
void vfs_cache_fill_selftest(void);
/* Second half of `vfs_selftest=1`: proves that no /proc resolution is
 * entered into the full-path cache.  kmain() calls it after procfs_init(),
 * because it needs the mounted /proc. */
void vfs_procfs_selftest(void);
void vfs_bench_maybe_run(void);
bool vfs_cache_ref_selftest(void);
/* `vfs_selftest=1`: the lockless page lookup and its deferred reclamation,
 * including the eviction race the tryref protocol exists for. */
bool vfs_cache_lockless_selftest(void);
void vfs_cache_bench(void);

#endif
