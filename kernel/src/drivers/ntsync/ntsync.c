// ntsync.c - /dev/ntsync NT synchronization primitive emulation driver

#include "ntsync_internal.h"
#define NTSYNC_EMFILE     24

bool ntsync_q_try_claim(struct ntsync_q *q, uint32_t index,
                               bool ownerdead) {
  if (__atomic_exchange_n(&q->signaled, true, __ATOMIC_SEQ_CST))
    return false;
  q->signaled_index = index;
  q->ownerdead = ownerdead;
  if (q->task) {
    q->task->wakeup_ticks = 0;
    sched_wakeup(q->task);
  }
  return true;
}

/* Check if a single object can be acquired right now (without blocking).
 * Caller must hold obj->lock. Returns 0 on acquisition, -EOWNERDEAD if an
 * abandoned mutex was acquired, or 1 if not currently signaled. */
int ntsync_obj_try_acquire_locked(struct ntsync_obj *obj,
                                         uint32_t owner) {
  switch (obj->type) {
  case NTSYNC_TYPE_SEM:
    if (obj->u.sem.count > 0) {
      obj->u.sem.count--;
      return 0;
    }
    return 1;

  case NTSYNC_TYPE_MUTEX:
    if (obj->u.mutex.owner == owner) {
      if (obj->u.mutex.count == UINT32_MAX)
        return -NTSYNC_EOVERFLOW;
      obj->u.mutex.count++;
      return 0;
    }
    if (obj->u.mutex.owner == 0) {
      obj->u.mutex.owner = owner;
      obj->u.mutex.count = 1;
      bool dead = obj->u.mutex.ownerdead;
      obj->u.mutex.ownerdead = false;
      return dead ? -NTSYNC_EOWNERDEAD : 0;
    }
    return 1;

  case NTSYNC_TYPE_EVENT:
    if (obj->u.event.signaled) {
      if (!obj->u.event.manual)
        obj->u.event.signaled = false;
      return 0;
    }
    return 1;
  }
  return -NTSYNC_EINVAL;
}

/* Non-mutating readiness check for WAIT_ALL phase 1.
 * Caller must hold obj->lock. */
static bool ntsync_obj_is_signaled_locked(const struct ntsync_obj *obj,
                                          uint32_t owner) {
  switch (obj->type) {
  case NTSYNC_TYPE_SEM:
    return obj->u.sem.count > 0;
  case NTSYNC_TYPE_MUTEX:
    return obj->u.mutex.owner == 0 || obj->u.mutex.owner == owner;
  case NTSYNC_TYPE_EVENT:
    return obj->u.event.signaled;
  }
  return false;
}

bool ntsync_is_all_ready(struct ntsync_q *q, bool *ownerdead_out) {
  bool all_ok = true;
  bool any_dead = false;

  for (uint32_t i = 0; i < q->count; i++) {
    struct ntsync_obj *obj = q->entries[i].obj;
    spinlock_acquire(&obj->lock);
    bool ok = ntsync_obj_is_signaled_locked(obj, q->owner);
    spinlock_release(&obj->lock);
    if (!ok) {
      all_ok = false;
      break;
    }
  }
  if (!all_ok)
    return false;

  /* All objects appear signaled; acquire them under wait_all_lock. */
  for (uint32_t i = 0; i < q->count; i++) {
    struct ntsync_obj *obj = q->entries[i].obj;
    spinlock_acquire(&obj->lock);
    int rc = ntsync_obj_try_acquire_locked(obj, q->owner);
    spinlock_release(&obj->lock);
    if (rc == -NTSYNC_EOWNERDEAD)
      any_dead = true;
  }
  *ownerdead_out = any_dead;
  return true;
}

void ntsync_try_wake_all_for_obj(struct ntsync_obj *obj) {
  /* Snapshot-free loop: we hold dev->wait_all_lock before obj->lock?
   * Wait: callers of SEM_RELEASE / MUTEX_UNLOCK / EVENT_SET hold obj->lock.
   * To avoid lock-order inversion with wait_all_lock (wait_all_lock -> obj->lock),
   * only inspect all_waiters if there are any, and drop obj->lock before
   * taking wait_all_lock. */
  if (!obj->all_waiters_head)
    return;

  struct ntsync_device *dev = obj->dev;
  spinlock_release(&obj->lock);
  spinlock_acquire(&dev->wait_all_lock);
  spinlock_acquire(&obj->lock);

  struct ntsync_q_entry *cur = obj->all_waiters_head;
  while (cur) {
    struct ntsync_q_entry *next = cur->next;
    struct ntsync_q *q = cur->q;
    if (!__atomic_load_n(&q->signaled, __ATOMIC_ACQUIRE)) {
      /* Release obj->lock while checking all objects in q. */
      spinlock_release(&obj->lock);
      bool ownerdead = false;
      if (ntsync_is_all_ready(q, &ownerdead)) {
        ntsync_q_try_claim(q, 0, ownerdead);
      }
      spinlock_acquire(&obj->lock);
      /* Restart or continue safely? all_waiters may have changed while
       * obj->lock was dropped, so break if list head changed; waiters that
       * are still blocked will be woken on next signal or re-check. */
      if (cur->next != next && obj->all_waiters_head != cur)
        break;
    }
    cur = next;
  }

  spinlock_release(&obj->lock);
  spinlock_release(&dev->wait_all_lock);
  spinlock_acquire(&obj->lock);
}

void ntsync_try_wake_any_locked(struct ntsync_obj *obj) {
  struct ntsync_q_entry *cur = obj->any_waiters_head;
  while (cur) {
    struct ntsync_q_entry *next = cur->next;
    struct ntsync_q *q = cur->q;

    if (__atomic_load_n(&q->signaled, __ATOMIC_ACQUIRE)) {
      cur = next;
      continue;
    }

    int rc = ntsync_obj_try_acquire_locked(obj, q->owner);
    if (rc == 1)
      break; /* Object no longer signaled */
    if (rc < 0 && rc != -NTSYNC_EOWNERDEAD) {
      cur = next;
      continue;
    }

    bool dead = (rc == -NTSYNC_EOWNERDEAD);
    if (ntsync_q_try_claim(q, cur->index, dead)) {
      if (obj->type == NTSYNC_TYPE_SEM && obj->u.sem.count == 0)
        break;
      if (obj->type == NTSYNC_TYPE_MUTEX && obj->u.mutex.owner != 0)
        break;
      if (obj->type == NTSYNC_TYPE_EVENT && !obj->u.event.manual)
        break;
    } else {
      /* Waiter was already claimed by another object; undo our acquisition! */
      switch (obj->type) {
      case NTSYNC_TYPE_SEM:
        obj->u.sem.count++;
        break;
      case NTSYNC_TYPE_MUTEX:
        if (obj->u.mutex.count > 1) {
          obj->u.mutex.count--;
        } else {
          obj->u.mutex.owner = 0;
          obj->u.mutex.count = 0;
          obj->u.mutex.ownerdead = dead;
        }
        break;
      case NTSYNC_TYPE_EVENT:
        if (!obj->u.event.manual)
          obj->u.event.signaled = true;
        break;
      }
    }
    cur = next;
  }
}

static void ntsync_obj_close(vfs_node_t *node) {
  if (!node)
    return;
  struct ntsync_obj *obj = (struct ntsync_obj *)node->device;
  if (obj) {
    kfree(obj);
    node->device = NULL;
  }
}

int ntsync_alloc_obj_fd(struct ntsync_obj *obj, const char *path_tag) {
  struct thread *t = sched_get_current();
  if (!t || !t->files)
    return -NTSYNC_EINVAL;

  int fd = alloc_fd(t);
  if (fd < 0)
    return -NTSYNC_EMFILE;

  vfs_node_t *node = kmalloc(sizeof(vfs_node_t));
  if (!node) {
    fd_release_reserved(t, fd);
    return -NTSYNC_ENOMEM;
  }

  vfs_node_init(node);
  strncpy(node->name, "ntsync", sizeof(node->name) - 1);
  node->flags = FS_CHARDEV;
  node->mask = 0600;
  node->device = obj;
  node->ioctl = ntsync_obj_ioctl;
  node->close = ntsync_obj_close;

  spinlock_acquire(&t->files->lock);
  t->files->fds[fd] = node;
  t->files->fd_offsets[fd] = 0;
  t->files->fd_flags[fd] = O_RDWR | FD_FLAGS_CLOEXEC_BIT;
  spinlock_release(&t->files->lock);
  fd_path_set(t, fd, path_tag);
  return fd;
}
