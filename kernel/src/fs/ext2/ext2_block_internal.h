/* Shared by ext2_block.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_EXT2_EXT2_BLOCK_INTERNAL_H
#define SRC_FS_EXT2_EXT2_BLOCK_INTERNAL_H

#include "ext2_internal.h"
#include "apic/lapic_timer.h"
#include "drivers/timer/rtc.h"
#include <ascension/fs/ext4/ext4_extent.h>
#include "console/klog.h"
#include <ascension/sched/sched.h>
#include <ascension/mm/pmm.h>

#define EXT2_SEQ(mnt, num) (&(mnt)->bc_seq[(num) % EXT2_SEQ_BUCKETS])

extern ext2_mount_t *ext2_active_mounts;
extern spinlock_t ext2_mounts_lock;

uint32_t ext2_current_time(void);
void ext2_inflight_unlink_locked(ext2_mount_t *mnt,
                                        ext2_inflight_write_t *iw);
void ext2_bc_remove_locked(ext2_mount_t *mnt, ext2_bc_entry_t *e,
                                  ext2_bc_entry_t **to_free);
void ext2_bc_invalidate_locked(ext2_mount_t *mnt, uint64_t num,
                                      ext2_bc_entry_t **to_free);
void ext2_bc_store_locked(ext2_mount_t *mnt, uint64_t num,
                                 const void *src, ext2_bc_entry_t **spare,
                                 ext2_bc_entry_t **to_free);
ext2_bc_entry_t *ext2_bc_spare_for(ext2_mount_t *mnt, uint64_t num);
void ext2_bc_free_chain(ext2_bc_entry_t *e);
int ext2_read_block(ext2_mount_t *mnt, uint64_t block_num, void *buffer);
int ext2_read_block_data(ext2_mount_t *mnt, uint64_t block_num, void *buffer);
int ext2_read_block_clustered(ext2_mount_t *mnt, uint64_t block_num,
                              void *buffer, uint64_t lo, uint64_t hi);
int ext2_write_block_nocache(ext2_mount_t *mnt, uint64_t block_num,
                             const void *buffer, const char **phase,
                             const char *const stages[4]);
int ext2_write_block(ext2_mount_t *mnt, uint64_t block_num,
                     const void *buffer);
void ext2_mark_group_dirty(ext2_mount_t *mnt, uint32_t group);
int ext2_write_inode(ext2_mount_t *mnt, uint32_t inode_num,
                     const ext2_inode_t *inode);
int ext2_get_block_num_checked(ext2_mount_t *mnt, ext2_inode_t *inode,
                                uint32_t logical, uint64_t *out);
uint64_t ext2_alloc_block(ext2_mount_t *mnt);

static inline uint32_t ext2_current_tid(void) {
  struct thread *cur = sched_get_current();
  return cur ? cur->tid : 0;
}

static inline void ext2_inflight_link_locked(ext2_mount_t *mnt,
                                      ext2_inflight_write_t *iw) {
  if (!iw->owner_tid || !iw->count)
    return;
  iw->next = mnt->inflight_writes;
  mnt->inflight_writes = iw;
}

#endif
