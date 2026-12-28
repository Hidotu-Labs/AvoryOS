/* Shared by vfs.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_CORE_VFS_INTERNAL_H
#define SRC_FS_CORE_VFS_INTERNAL_H

#include <ascension/fs/vfs.h>
#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/devfs.h>
#include <ascension/sched/capability.h>
#include <ascension/fs/vfs_rcu.h>
#include "drivers/storage/block.h"
#include <ascension/fs/dirindex.h>
#include <ascension/fs/inotify.h>
#include <ascension/fs/fuse.h>
#include <ascension/fs/overlayfs.h>
#include <ascension/fs/tmpfs.h>
#include "apic/lapic_timer.h"
#include "drivers/timer/rtc.h"
#include "console/klog.h"
#include <ascension/cpu/tsc.h>
#include "lib/string.h"
#include "lib/tsc.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/sched/sched.h>
#include "smp/smp.h"
#include <ascension/syscalls/sysdiag.h>
#include "hal/hal.h"

typedef struct vfs_mount_entry {
  uint64_t mount_id;
  vfs_node_t *mountpoint;
  vfs_node_t *target;
  bool point_was_persistent;
  char dev_name[64];
  char fs_type[32];
  /* The mountpoint as userspace sees it ("/run", "/tmp", ...).  /proc/mounts
   * must report this rather than the mountpoint node's bare name: tools like
   * OpenRC's mountinfo compare the second field against a full path, and with
   * only "run" they would mount a fresh tmpfs over the kernel's /run. */
  char path[256];
  /* In-place block mounts (vfat/ext) adopt the mountpoint node.  `saved` is
   * the node image from before the mount and is copied back on umount; `dev`
   * is flushed on detach and the entry holds a reference on it.  fs_flush
   * runs before the mount lock is taken (it may sleep); fs_free runs under
   * the lock and releases the fs state. */
  vfs_node_t *saved;
  struct block_device *dev;
  int (*fs_flush)(vfs_node_t *root);
  void (*fs_free)(vfs_node_t *root);
  /* Live-node count of the filesystem (0 = idle).  NULL when the fs has no
   * count, in which case only the root refcount decides.  A filesystem with
   * a count must keep its state until its last node goes, so its fs_free
   * runs even on a forced detach of a busy mount. */
  int (*fs_busy)(vfs_node_t *root);
  struct vfs_mount_entry *next;
} vfs_mount_entry_t;

/* Bounded 4-way dentry cache. Positive entries own a child reference;
 * positive and negative entries both own a parent reference. */
#define VFS_DENTRY_CACHE_SIZE 8192
#define VFS_DENTRY_WAYS 4
#define VFS_DENTRY_BUCKETS (VFS_DENTRY_CACHE_SIZE / VFS_DENTRY_WAYS)
/* Bucket counts are powers of two, so indexing uses a mask (one AND) instead
 * of a modulo (a division). Same result for unsigned hashes, runs per path
 * component on every open/stat. */
#define VFS_DENTRY_BUCKET_MASK (VFS_DENTRY_BUCKETS - 1)

typedef struct vfs_dentry_cache_entry {
  vfs_node_t *parent;
  vfs_node_t *child;
  uint32_t parent_inode;
  void *parent_device;
  uint32_t hash;
  uint32_t comp_hash;
  uint32_t last_used;
  uint64_t name_prefix;
  uint16_t name_len;
  bool valid;
  bool followed; /* @child is what a mount put over the name */
  char name[VFS_NAME_MAX + 1];
} vfs_dentry_cache_entry_t;

typedef struct vfs_dentry_cache_bucket {
  vfs_dentry_cache_entry_t entries[VFS_DENTRY_WAYS];
  uint32_t seq;
  uint32_t lru_seq;
  spinlock_t lock;
} vfs_dentry_cache_bucket_t;

/* Fast-Path Full Path Resolution Cache (Path Dcache)
 * Maps (base_dir, path_string) -> resolved_vfs_node.
 * Directly bypasses string parsing, loops, and per-component lookup overhead
 * for high-frequency access to binaries, libs, JVM classes, and assets.
 */
#define VFS_PATH_CACHE_SIZE 2048
#define VFS_PATH_CACHE_WAYS 4
#define VFS_PATH_CACHE_BUCKETS (VFS_PATH_CACHE_SIZE / VFS_PATH_CACHE_WAYS)
#define VFS_PATH_CACHE_BUCKET_MASK (VFS_PATH_CACHE_BUCKETS - 1)

typedef struct vfs_path_cache_entry {
  vfs_node_t *dir;
  vfs_node_t *node;
  uint32_t hash;
  uint16_t path_len;
  bool valid;
  uint64_t gen;       // Invalidation generation this entry was last valid in
  char path[256];
} vfs_path_cache_entry_t;

typedef struct vfs_path_cache_bucket {
  vfs_path_cache_entry_t entries[VFS_PATH_CACHE_WAYS];
  uint32_t seq;
  uint8_t next_victim;
  spinlock_t lock;
} vfs_path_cache_bucket_t;

/* ── Path-cache invalidation log ─────────────────────────────────────────
 *
 * A deletion or rename used to walk all 1024 path-cache buckets, take each
 * bucket lock with interrupts masked and run strstr() on every cached path
 * string.  Deletions are common (build systems, package installs, temporary
 * files) and the cost was paid even when no cached path mentioned the removed
 * name.
 *
 * Instead, every invalidation appends the removed component name to a small
 * generation-stamped ring.  Each path-cache entry remembers the generation it
 * was last validated against; a lookup whose entry predates the current
 * generation replays only the records appended since (at most
 * VFS_PATH_INVAL_LOG_SIZE), using the same component-boundary test the old
 * full scan used.  Entries older than the ring are treated as invalid, so the
 * answer is always the conservative one the scan produced.
 *
 * Readers take the log lock only while replaying; a lookup of a
 * current-generation entry never touches it, and the invalidating writer does
 * no cache walk at all. */
#define VFS_PATH_INVAL_LOG_SIZE 32
#define VFS_PATH_INVAL_NAME_MAX 256

typedef struct vfs_path_inval_record {
  uint64_t gen;
  char name[VFS_PATH_INVAL_NAME_MAX];
} vfs_path_inval_record_t;

/* Result of a stopped speculative walk (see vfs_lookup_cached_path): the
 * deepest node the walk proved reachable and the first component of the
 * original path it did not resolve.  `node` carries one reference; the
 * general walk adopts it as its current directory.  `synthetic` reports that
 * the proved prefix crossed an FS_DENTRY_NOCACHE node (only reachable
 * through a mount redirect), so the general walk keeps suppressing the
 * full-path cache insert. */
struct vfs_walk_resume {
  vfs_node_t *node;
  const char *path;
  bool synthetic;
  bool negative;
};

/* ── Speculative-prefix handoff (`vfs_selftest=1` / `vfs_bench=1`) ──────────
 *
 * vfs_lookup_cached_path() proves a path prefix through the dentry cache and
 * stops at the first component it cannot serve; the general walk then
 * continues from that node instead of re-walking the prefix.  The fixtures
 * below are synthetic directories served by an on-demand finddir(), so no
 * backend has to exist and the tests can pick exactly where a walk stops.
 * (Also used by vfs_cold_leaf_bench() further down.) */

#define VFS_MOCK_MAX_NODES 8u
#define VFS_MOCK_MAX_CHILDREN 4u

struct vfs_mock_node {
  vfs_node_t *node;
  const char *link_target;
  struct {
    const char *name;
    vfs_node_t *child;
  } children[VFS_MOCK_MAX_CHILDREN];
  uint32_t count;
};

struct vfs_rcu_race_item {
  struct vfs_rcu_head head;
  volatile uint32_t calls;
  volatile uint32_t *round_total;
};

/* ── `vfs_selftest=1` / `vfs_bench=1` ───────────────────────────────────────
 *
 * The path cache invalidates lazily now: a removal appends the name to
 * vfs_path_inval_log and each entry revalidates on its next lookup.  The
 * selftest pins the semantics the old eager scan provided (whole-component
 * matching, unrelated paths surviving, entries older than the log window
 * failing closed), and the benchmark runs the old full-table scan and the
 * new log append back to back on the same synthetic working set - the way
 * serial_bench contrasts both tick policies.  Both run once from kmain after
 * the root filesystem is mounted, gated on the kernel command line, and clean
 * up every synthetic entry afterwards.
 */

extern const char *kernel_boot_cmdline;

extern void procfs_notify_mountinfo(uint32_t namespace_id) __attribute__((weak));

extern vfs_node_t *fs_root;
bool vfs_access(vfs_node_t *node, uint32_t requested);
bool vfs_path_has_dotdot(const char *path);
extern vfs_mount_entry_t *vfs_mount_list;
extern spinlock_t vfs_mount_lock;
void vfs_mount_mask_recompute(void);
vfs_node_t *vfs_follow_mount(vfs_node_t *node);
void vfs_mount_changed(uint32_t namespace_id);
extern vfs_dentry_cache_bucket_t vfs_dentry_cache[VFS_DENTRY_BUCKETS];
extern bool vfs_dentry_lookup_force_locked;
vfs_node_t *vfs_dentry_lookup_fast_locked(vfs_node_t *parent, const char *name,
                                                 uint16_t len, uint32_t hash,
                                                 uint32_t comp_hash, uint64_t name_prefix,
                                                 bool raw, bool *negative);
vfs_node_t *vfs_dentry_lookup_fast(vfs_node_t *parent, const char *name,
                                          uint16_t len, uint32_t hash,
                                          uint32_t comp_hash, uint64_t name_prefix,
                                          bool *negative);
vfs_node_t *vfs_dentry_insert_fast(vfs_node_t *parent, const char *name,
                                   uint16_t len, uint32_t hash, uint32_t comp_hash,
                                   uint64_t name_prefix, vfs_node_t *child,
                                   bool followed, uint32_t seen);
extern vfs_path_cache_bucket_t vfs_path_cache[VFS_PATH_CACHE_BUCKETS];
extern vfs_path_inval_record_t vfs_path_inval_log[VFS_PATH_INVAL_LOG_SIZE];
extern uint64_t vfs_path_inval_gen;
extern bool vfs_path_invalidation_force_scan;
bool vfs_path_component_match(const char *path, const char *name,
                                     size_t name_len);
void vfs_path_invalidate_record(const char *name);
extern bool vfs_path_lookup_force_locked;
vfs_node_t *vfs_path_cache_lookup_locked(vfs_node_t *dir,
                                                const char *path);
vfs_node_t *vfs_path_cache_lookup_fast(vfs_node_t *dir, const char *path,
                                              uint16_t len, uint32_t hash);
vfs_node_t *vfs_path_cache_lookup(vfs_node_t *dir, const char *path);
void vfs_path_cache_insert_fast(vfs_node_t *dir, const char *path,
                                       uint16_t len, uint32_t hash,
                                       vfs_node_t *node);
void vfs_path_cache_insert(vfs_node_t *dir, const char *path, vfs_node_t *node);
void vfs_path_cache_drop(vfs_node_t *dir, const char *path);
void vfs_path_cache_invalidate(void);
void vfs_path_cache_invalidate_name_scan(vfs_node_t *parent,
                                                const char *name);
void vfs_dentry_invalidate(vfs_node_t *parent, const char *name);
void vfs_dentry_invalidate_mount(vfs_node_t *mountpoint,
                                        vfs_node_t *old_target,
                                        vfs_node_t *root, uint64_t mount_id,
                                        const vfs_node_t *saved);
void vfs_dentry_invalidate_created(vfs_node_t *parent, const char *name);
uint32_t vfs_read(vfs_node_t *node, uint64_t offset, uint32_t size,
                  uint8_t *buffer);
void vfs_open(vfs_node_t *node);
void vfs_close(vfs_node_t *node);
vfs_node_t *vfs_finddir_fast(vfs_node_t *node, const char *name, uint16_t len,
                             uint32_t comp_hash, uint64_t name_prefix);
vfs_node_t *vfs_finddir(vfs_node_t *node, char *name);
int vfs_create(vfs_node_t *node, char *name, uint16_t permission);
int vfs_unlink(vfs_node_t *node, char *name);
int vfs_readlink(vfs_node_t *node, char *buf, uint32_t size);
int vfs_chmod(vfs_node_t *node, uint16_t permission);
extern bool vfs_resolve_force_restart;
vfs_node_t *vfs_lookup_cached_path_fast(vfs_node_t *base_dir,
                                                const char *path,
                                                bool known_dotdot,
                                                struct vfs_walk_resume *resume);
vfs_node_t *vfs_resolve_path_at(vfs_node_t *dir, const char *path);
vfs_node_t *vfs_resolve_path(const char *path);
void vfs_node_init(vfs_node_t *node);
int vfs_mount_ex(vfs_node_t *mountpoint, vfs_node_t *target,
                 const char *dev_name, const char *fs_type,
                 const char *path);
extern uint32_t vfs_selftest_failures;
vfs_node_t *vfs_probe_node_create(const char *name);
uint32_t vfs_probe_append_uint(char *buf, uint32_t pos, uint32_t value);
extern struct vfs_mock_node vfs_mock_table[VFS_MOCK_MAX_NODES];
extern uint32_t vfs_mock_used;
vfs_node_t *vfs_mock_add(const char *name, uint32_t flags,
                                uint32_t mask);
void vfs_mock_link(vfs_node_t *parent, const char *name,
                          vfs_node_t *child);
void vfs_mock_release(vfs_node_t *root);
bool vfs_prefix_resume_selftest(void);
bool vfs_path_cache_selftest(void);
void vfs_rcu_race_reclaim(struct vfs_rcu_head *head);

/* Fast 32-bit FNV-1a hash and register prefix extraction for path components.
 * A name that is too long reports a length above VFS_NAME_MAX, which keeps it
 * out of the dentry cache instead of matching its own prefix there. */
static inline uint32_t vfs_component_hash(const char *name, uint16_t *out_len,
                                          uint64_t *out_prefix) {
  uint32_t hash = 2166136261u;
  uint64_t prefix = 0;
  uint16_t len = 0;
  while (*name && len <= VFS_NAME_MAX) {
    uint8_t c = (uint8_t)*name++;
    if (len < 8)
      prefix |= ((uint64_t)c) << (len * 8);
    hash = (hash ^ c) * 16777619u;
    len++;
  }
  if (out_len)
    *out_len = len;
  if (out_prefix)
    *out_prefix = prefix;
  return hash;
}

static inline uint32_t vfs_dentry_hash_combine(vfs_node_t *parent, uint32_t comp_hash) {
  uint64_t parent_key;
  if (parent->inode) {
    /* Canonical key: parent inode XOR device pointer */
    parent_key = ((uint64_t)parent->inode * 2654435761ULL) ^ (uint64_t)(uintptr_t)parent->device;
  } else {
    /* Synthetic or mock node without inode: use pointer */
    parent_key = (uint64_t)(uintptr_t)parent >> 4;
  }
  uint64_t h = (parent_key ^ 1469598103934665603ULL) ^ (uint64_t)comp_hash;
  h *= 1099511628211ULL;
  return (uint32_t)(h ^ (h >> 32));
}

/* The state of the bucket for @hash. Take it before reading the directory and
 * hand it to the insert: a name created, removed or mounted over in between
 * has changed it, and the result may be stale by then. */
static inline uint32_t vfs_dentry_bucket_seq(uint32_t hash) {
  return __atomic_load_n(&vfs_dentry_cache[hash & VFS_DENTRY_BUCKET_MASK].seq,
                         __ATOMIC_ACQUIRE);
}

static inline uint32_t vfs_path_hash(vfs_node_t *dir, const char *path) {
  uint64_t hash = ((uint64_t)(uintptr_t)dir >> 4) ^ 0xcbf29ce484222325ULL;
  while (*path) {
    hash ^= (uint8_t)*path++;
    hash *= 0x100000001b3ULL;
  }
  return (uint32_t)(hash ^ (hash >> 32));
}

static inline void vfs_selftest_expect(bool ok, const char *what) {
  if (!ok)
    vfs_selftest_failures++;
  kprintf("%s", (ok ? "[VFS-SELFTEST] ok   " : "[VFS-SELFTEST] FAIL "));
  kprintf("%s", (what));
  kprintf("%c", ('\n'));
}

/* Close whatever the fixture created after a partial setup failure. */
static inline void vfs_mock_release_all(void) {
  for (uint32_t i = 0; i < vfs_mock_used; i++)
    vfs_close(vfs_mock_table[i].node);
  vfs_mock_used = 0;
}

#endif
