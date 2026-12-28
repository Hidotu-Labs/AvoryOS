#ifndef FS_TMPFS_H
#define FS_TMPFS_H

#include <ascension/fs/vfs.h>
#include <ascension/fs/dirindex.h>
#include "lock/spinlock.h"
#include <stddef.h>
#include <stdint.h>

#define TMPFS_DEFAULT_MAX_BYTES  (64ULL * 1024 * 1024)
#define TMPFS_DEFAULT_MAX_INODES 65536
/* /dev/shm gets a larger budget than the default tmpfs: an MIT-SHM segment is
 * sized per screen, and Mesa/Qt shared buffers are per window or per texture. */
#define TMPFS_SHM_MAX_BYTES  (512ULL * 1024 * 1024)
#define TMPFS_SHM_MAX_INODES 65536
#define TMPFS_MAGIC              0x01021994

typedef struct tmpfs_page {
    uint32_t         page_index;
    uint64_t         phys;
} tmpfs_page_t;

typedef struct tmpfs_sb tmpfs_sb_t;

typedef struct {
    struct rave_tree pages;       /* tmpfs_page_t keyed by page index */
    uint32_t      num_pages;
    spinlock_t    lock;           /* serializes page-tree mutation and reads */
    tmpfs_sb_t   *sb;
} tmpfs_file_t;

/* Children live in the shared directory index (dirindex.h): order list for
 * readdir, name hash for O(1) lookup.  tmpfs_dir_t keeps the index FIRST so
 * node->device can be read as a vfs_dirindex_t by the shared finddir
 * callback, with the superblock pointer after it. */
typedef vfs_child_t tmpfs_child_t;

struct cgroupfs_group;

typedef struct {
    vfs_dirindex_t di;
    tmpfs_sb_t    *sb;
    struct cgroupfs_group *cgroup; /* cgroup2 mounts only, else NULL */
} tmpfs_dir_t;

typedef struct {
    char        target[512];
    tmpfs_sb_t *sb;
} tmpfs_symlink_t;

typedef struct tmpfs_sb {
    uint64_t   max_bytes;
    uint64_t   max_inodes;
    uint64_t   used_bytes;
    uint64_t   used_inodes;
    spinlock_t lock;
    /* cgroup2 hierarchy: every directory carries stub control files. */
    bool       cgroupfs;
    /* Nodes whose payload points here. Once the root of an unmounted tmpfs is
     * gone (private), the last of them frees the superblock: a file that is
     * still open outlives the tree it was in. */
    uint32_t   payloads;
    bool       private;
} tmpfs_sb_t;

bool tmpfs_is_shmem(vfs_node_t *node);
bool tmpfs_user_io(vfs_node_t *node, bool write);
/* True for any file, directory or symlink that lives in a tmpfs. */
bool tmpfs_owns_node(const vfs_node_t *node);
uint64_t tmpfs_fault_page(vfs_node_t *node, uint64_t offset, bool *no_memory);
/* Whether phys is still the file's page at offset. */
bool tmpfs_page_is_current(vfs_node_t *node, uint64_t offset, uint64_t phys);
vfs_node_t *tmpfs_create_memfd(const char *name);

uint64_t    tmpfs_default_max_bytes(void);
void        tmpfs_mount_at(const char *path);
void        tmpfs_mount_at_sized(const char *path, uint64_t max_bytes, uint64_t max_inodes);
vfs_node_t *tmpfs_create_root(tmpfs_sb_t *sb);
/* The cgroup a cgroup2 directory represents, or NULL for any other node. */
struct cgroupfs_group *tmpfs_cgroup_of(vfs_node_t *dir);
void tmpfs_cgroup_populate_group(vfs_node_t *dir, struct cgroupfs_group *group);
vfs_node_t *tmpfs_create_private_root(void);
/* Unmounting a tmpfs from the initial namespace. busy: something below the
 * root is in use, with base_refs references expected on the root itself.
 * detach: the mount is gone, so the last user of the tree frees it. */
bool tmpfs_tree_busy(vfs_node_t *root, uint32_t base_refs);
void tmpfs_tree_detach(vfs_node_t *root);

/* Cross-directory rename within a single tmpfs instance (both parents must
 * be directories of the same mount).  Directories themselves are refused
 * with -EXDEV (no parent links exist to detect subtree cycles); anything
 * else moves by re-keying one dirindex entry, so no data is copied and the
 * inode accounting does not change.  Returns 0 or a negative errno. */
int         tmpfs_rename_cross(vfs_node_t *old_parent, char *old_name,
                               vfs_node_t *new_parent, char *new_name);

uint64_t    tmpfs_total_pages(void);

#endif
