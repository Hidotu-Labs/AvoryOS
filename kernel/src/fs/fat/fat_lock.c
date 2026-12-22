#include <ascension/fs/fat_internal.h>
#include <ascension/sched/sched.h>

/* Mount-wide sleeping lock.
 *
 * Every FAT operation reads or edits state shared by the whole mount: the
 * one-sector FAT cache, the free-cluster search, the chain cursor and
 * read-modify-write cycles on FAT and directory sectors.  Unserialized, a
 * statfs() running next to a file copy could swap the cached FAT sector under
 * the allocator, which then took a cluster owned by another file.
 *
 * Block I/O sleeps, so this cannot be a spinlock.  The wait is not
 * interruptible: the owner only ever waits for disk I/O.  Returns false when
 * the caller already owns the lock (memory reclaim inside a FAT operation
 * closing another FAT node). */
bool fat_lock(fat_mount_t *mnt) {
  struct thread *self = sched_get_current();
  spinlock_acquire(&mnt->lock);
  if (mnt->busy && mnt->owner == self) {
    spinlock_release(&mnt->lock);
    return false;
  }
  while (mnt->busy) {
    wait_queue_entry_t waiter = {.thread = self};
    self->state = THREAD_BLOCKED;
    wait_queue_add(&mnt->waiters, &waiter);
    spinlock_release(&mnt->lock);
    sched_yield();
    self->state = THREAD_RUNNING;
    wait_queue_remove(&mnt->waiters, &waiter);
    spinlock_acquire(&mnt->lock);
  }
  mnt->busy = true;
  mnt->owner = self;
  spinlock_release(&mnt->lock);
  return true;
}

void fat_unlock(fat_mount_t *mnt) {
  fat_free_orphans(mnt);
  spinlock_acquire(&mnt->lock);
  mnt->busy = false;
  mnt->owner = NULL;
  wait_queue_wake_all(&mnt->waiters);
  spinlock_release(&mnt->lock);
}

void fat_nodes_lock(fat_mount_t *mnt) { spinlock_acquire(&mnt->nodes_lock); }
void fat_nodes_unlock(fat_mount_t *mnt) { spinlock_release(&mnt->nodes_lock); }
