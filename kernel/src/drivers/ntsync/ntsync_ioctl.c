#include "ntsync_internal.h"

#define NTSYNC_EPERM      1
#define NTSYNC_EINTR      4
#define NTSYNC_EFAULT     14
#define NTSYNC_ENOTTY     25
#define NTSYNC_ETIMEDOUT  110

static struct ntsync_device g_ntsync_dev = {
    .wait_all_lock = SPINLOCK_INIT,
};

static void list_append(struct ntsync_q_entry **head,
                        struct ntsync_q_entry **tail,
                        struct ntsync_q_entry *entry) {
  entry->prev = *tail;
  entry->next = NULL;
  if (*tail)
    (*tail)->next = entry;
  else
    *head = entry;
  *tail = entry;
}

static void list_remove(struct ntsync_q_entry **head,
                        struct ntsync_q_entry **tail,
                        struct ntsync_q_entry *entry) {
  if (entry->prev)
    entry->prev->next = entry->next;
  else if (*head == entry)
    *head = entry->next;

  if (entry->next)
    entry->next->prev = entry->prev;
  else if (*tail == entry)
    *tail = entry->prev;

  entry->prev = NULL;
  entry->next = NULL;
}

static void ntsync_wake_waiters_locked(struct ntsync_obj *obj) {
  ntsync_try_wake_all_for_obj(obj);
  ntsync_try_wake_any_locked(obj);
}

static int ntsync_create_sem(struct ntsync_device *dev, uint64_t arg) {
  struct ntsync_sem_args args;
  if (copy_from_user(&args, (const void *)arg, sizeof(args)) != 0)
    return -NTSYNC_EFAULT;
  if (args.count > args.max)
    return -NTSYNC_EINVAL;

  struct ntsync_obj *obj = kcalloc(1, sizeof(*obj));
  if (!obj)
    return -NTSYNC_ENOMEM;
  obj->type = NTSYNC_TYPE_SEM;
  obj->dev = dev;
  spinlock_init(&obj->lock);
  obj->u.sem.count = args.count;
  obj->u.sem.max = args.max;

  int fd = ntsync_alloc_obj_fd(obj, "anon_inode:[ntsync-sem]");
  if (fd < 0)
    kfree(obj);
  return fd;
}

static int ntsync_create_mutex(struct ntsync_device *dev, uint64_t arg) {
  struct ntsync_mutex_args args;
  if (copy_from_user(&args, (const void *)arg, sizeof(args)) != 0)
    return -NTSYNC_EFAULT;
  if ((args.owner == 0) != (args.count == 0))
    return -NTSYNC_EINVAL;

  struct ntsync_obj *obj = kcalloc(1, sizeof(*obj));
  if (!obj)
    return -NTSYNC_ENOMEM;
  obj->type = NTSYNC_TYPE_MUTEX;
  obj->dev = dev;
  spinlock_init(&obj->lock);
  obj->u.mutex.owner = args.owner;
  obj->u.mutex.count = args.count;

  int fd = ntsync_alloc_obj_fd(obj, "anon_inode:[ntsync-mutex]");
  if (fd < 0)
    kfree(obj);
  return fd;
}

static int ntsync_create_event(struct ntsync_device *dev, uint64_t arg) {
  struct ntsync_event_args args;
  if (copy_from_user(&args, (const void *)arg, sizeof(args)) != 0)
    return -NTSYNC_EFAULT;

  struct ntsync_obj *obj = kcalloc(1, sizeof(*obj));
  if (!obj)
    return -NTSYNC_ENOMEM;
  obj->type = NTSYNC_TYPE_EVENT;
  obj->dev = dev;
  spinlock_init(&obj->lock);
  obj->u.event.manual = (args.manual != 0);
  obj->u.event.signaled = (args.signaled != 0);

  int fd = ntsync_alloc_obj_fd(obj, "anon_inode:[ntsync-event]");
  if (fd < 0)
    kfree(obj);
  return fd;
}

static int ntsync_sem_release(struct ntsync_obj *obj, uint64_t arg) {
  uint32_t count = 0;
  if (copy_from_user(&count, (const void *)arg, sizeof(count)) != 0)
    return -NTSYNC_EFAULT;

  spinlock_acquire(&obj->lock);
  uint32_t prev = obj->u.sem.count;
  if (count > obj->u.sem.max - prev) {
    spinlock_release(&obj->lock);
    return -NTSYNC_EOVERFLOW;
  }
  obj->u.sem.count = prev + count;
  if (count > 0)
    ntsync_wake_waiters_locked(obj);
  spinlock_release(&obj->lock);

  if (copy_to_user((void *)arg, &prev, sizeof(prev)) != 0)
    return -NTSYNC_EFAULT;
  return 0;
}

static int ntsync_mutex_unlock(struct ntsync_obj *obj, uint64_t arg) {
  struct ntsync_mutex_args args;
  if (copy_from_user(&args, (const void *)arg, sizeof(args)) != 0)
    return -NTSYNC_EFAULT;
  if (args.owner == 0)
    return -NTSYNC_EINVAL;

  spinlock_acquire(&obj->lock);
  if (obj->u.mutex.owner != args.owner) {
    spinlock_release(&obj->lock);
    return -NTSYNC_EPERM;
  }
  uint32_t prev_count = obj->u.mutex.count;
  obj->u.mutex.count--;
  if (obj->u.mutex.count == 0) {
    obj->u.mutex.owner = 0;
    ntsync_wake_waiters_locked(obj);
  }
  spinlock_release(&obj->lock);

  args.count = prev_count;
  if (copy_to_user((void *)arg, &args, sizeof(args)) != 0)
    return -NTSYNC_EFAULT;
  return 0;
}

static int ntsync_mutex_kill(struct ntsync_obj *obj, uint64_t arg) {
  uint32_t owner = 0;
  if (copy_from_user(&owner, (const void *)arg, sizeof(owner)) != 0)
    return -NTSYNC_EFAULT;
  if (owner == 0)
    return -NTSYNC_EINVAL;

  spinlock_acquire(&obj->lock);
  if (obj->u.mutex.owner != owner) {
    spinlock_release(&obj->lock);
    return -NTSYNC_EPERM;
  }
  obj->u.mutex.owner = 0;
  obj->u.mutex.count = 0;
  obj->u.mutex.ownerdead = true;
  ntsync_wake_waiters_locked(obj);
  spinlock_release(&obj->lock);
  return 0;
}

static int ntsync_event_set(struct ntsync_obj *obj, uint64_t arg, bool pulse) {
  spinlock_acquire(&obj->lock);
  uint32_t prev = obj->u.event.signaled ? 1 : 0;
  obj->u.event.signaled = true;
  ntsync_wake_waiters_locked(obj);
  if (pulse)
    obj->u.event.signaled = false;
  spinlock_release(&obj->lock);

  if (copy_to_user((void *)arg, &prev, sizeof(prev)) != 0)
    return -NTSYNC_EFAULT;
  return 0;
}

static int ntsync_event_reset(struct ntsync_obj *obj, uint64_t arg) {
  spinlock_acquire(&obj->lock);
  uint32_t prev = obj->u.event.signaled ? 1 : 0;
  obj->u.event.signaled = false;
  spinlock_release(&obj->lock);

  if (copy_to_user((void *)arg, &prev, sizeof(prev)) != 0)
    return -NTSYNC_EFAULT;
  return 0;
}

int ntsync_obj_ioctl(vfs_node_t *node, uint32_t request, uint64_t arg) {
  struct ntsync_obj *obj = node ? (struct ntsync_obj *)node->device : NULL;
  if (!obj)
    return -NTSYNC_EINVAL;

  switch (obj->type) {
  case NTSYNC_TYPE_SEM:
    if (request == NTSYNC_IOC_SEM_RELEASE)
      return ntsync_sem_release(obj, arg);
    if (request == NTSYNC_IOC_SEM_READ) {
      struct ntsync_sem_args out;
      spinlock_acquire(&obj->lock);
      out.count = obj->u.sem.count;
      out.max = obj->u.sem.max;
      spinlock_release(&obj->lock);
      return copy_to_user((void *)arg, &out, sizeof(out)) ? -NTSYNC_EFAULT : 0;
    }
    break;

  case NTSYNC_TYPE_MUTEX:
    if (request == NTSYNC_IOC_MUTEX_UNLOCK)
      return ntsync_mutex_unlock(obj, arg);
    if (request == NTSYNC_IOC_MUTEX_KILL)
      return ntsync_mutex_kill(obj, arg);
    if (request == NTSYNC_IOC_MUTEX_READ) {
      struct ntsync_mutex_args out;
      spinlock_acquire(&obj->lock);
      bool dead = obj->u.mutex.ownerdead;
      out.owner = obj->u.mutex.owner;
      out.count = obj->u.mutex.count;
      spinlock_release(&obj->lock);
      if (dead)
        return -NTSYNC_EOWNERDEAD;
      return copy_to_user((void *)arg, &out, sizeof(out)) ? -NTSYNC_EFAULT : 0;
    }
    break;

  case NTSYNC_TYPE_EVENT:
    if (request == NTSYNC_IOC_EVENT_SET)
      return ntsync_event_set(obj, arg, false);
    if (request == NTSYNC_IOC_EVENT_PULSE)
      return ntsync_event_set(obj, arg, true);
    if (request == NTSYNC_IOC_EVENT_RESET)
      return ntsync_event_reset(obj, arg);
    if (request == NTSYNC_IOC_EVENT_READ) {
      struct ntsync_event_args out;
      spinlock_acquire(&obj->lock);
      out.manual = obj->u.event.manual ? 1U : 0U;
      out.signaled = obj->u.event.signaled ? 1U : 0U;
      spinlock_release(&obj->lock);
      return copy_to_user((void *)arg, &out, sizeof(out)) ? -NTSYNC_EFAULT : 0;
    }
    break;
  }

  return -NTSYNC_ENOTTY;
}

static int ntsync_wait(struct ntsync_device *dev, uint64_t arg, bool all) {
  struct thread *t = sched_get_current();
  if (!t)
    return -NTSYNC_EINVAL;

  struct ntsync_wait_args args;
  if (copy_from_user(&args, (const void *)arg, sizeof(args)) != 0)
    return -NTSYNC_EFAULT;

  if (args.pad != 0 || (args.flags & ~NTSYNC_WAIT_REALTIME) != 0)
    return -NTSYNC_EINVAL;
  if (args.count > NTSYNC_MAX_WAIT_COUNT)
    return -NTSYNC_EINVAL;
  if (!args.owner)
    return -NTSYNC_EINVAL;

  uint32_t fds[NTSYNC_MAX_WAIT_COUNT];
  if (args.count > 0) {
    if (copy_from_user(fds, (const void *)(uintptr_t)args.objs,
                       args.count * sizeof(uint32_t)) != 0)
      return -NTSYNC_EFAULT;
  }

  vfs_node_t *nodes[NTSYNC_MAX_WAIT_COUNT + 1];
  struct ntsync_obj *objs[NTSYNC_MAX_WAIT_COUNT + 1];
  uint32_t total_objs = args.count;

  for (uint32_t i = 0; i < args.count; i++) {
    nodes[i] = fd_node_get(t, fds[i]);
    if (!nodes[i] || nodes[i]->ioctl != ntsync_obj_ioctl ||
        !nodes[i]->device) {
      for (uint32_t j = 0; j <= i; j++) {
        if (nodes[j])
          vfs_close(nodes[j]);
      }
      return -NTSYNC_EINVAL;
    }
    objs[i] = (struct ntsync_obj *)nodes[i]->device;
    if (all) {
      for (uint32_t j = 0; j < i; j++) {
        if (objs[j] == objs[i]) {
          for (uint32_t k = 0; k <= i; k++)
            vfs_close(nodes[k]);
          return -NTSYNC_EINVAL;
        }
      }
    }
  }

  if (args.alert != 0) {
    nodes[total_objs] = fd_node_get(t, args.alert);
    if (!nodes[total_objs] || nodes[total_objs]->ioctl != ntsync_obj_ioctl ||
        !nodes[total_objs]->device ||
        ((struct ntsync_obj *)nodes[total_objs]->device)->type !=
            NTSYNC_TYPE_EVENT) {
      for (uint32_t j = 0; j <= total_objs; j++) {
        if (nodes[j])
          vfs_close(nodes[j]);
      }
      return -NTSYNC_EINVAL;
    }
    objs[total_objs] = (struct ntsync_obj *)nodes[total_objs]->device;
    total_objs++;
  }

  bool has_timeout = (args.timeout != UINT64_MAX);
  uint64_t now_ms = lapic_timer_get_ticks();
  uint64_t wait_deadline = 0;
  bool already_expired = false;
  if (has_timeout) {
    uint64_t target_ms = (args.timeout + 999999ULL) / 1000000ULL;
    if (args.flags & NTSYNC_WAIT_REALTIME) {
      uint64_t epoch_ms = rtc_get_boot_timestamp() * 1000ULL;
      target_ms = target_ms > epoch_ms ? target_ms - epoch_ms : 0;
    }
    wait_deadline = target_ms;
    if (wait_deadline <= now_ms)
      already_expired = true;
  }

  /* Clear only what this wait uses: the whole array is 2.6 KB, and a game
   * under Wine waits tens of thousands of times a second. */
  struct ntsync_q q;
  memset(&q, 0, offsetof(struct ntsync_q, entries) +
                    total_objs * sizeof(q.entries[0]));
  q.task = t;
  q.owner = args.owner;
  q.count = args.count;
  q.all = all;

  int ret = 0;

  if (all) {
    for (uint32_t i = 0; i < total_objs; i++) {
      q.entries[i].q = &q;
      q.entries[i].obj = objs[i];
      q.entries[i].index = i;
    }

    /* Fast path + registration under wait_all_lock so we cannot miss a wakeup
     * between checking readiness and queuing on all_waiters. */
    spinlock_acquire(&dev->wait_all_lock);
    if (args.alert != 0) {
      struct ntsync_obj *alert_obj = objs[args.count];
      spinlock_acquire(&alert_obj->lock);
      int arc = ntsync_obj_try_acquire_locked(alert_obj, args.owner);
      spinlock_release(&alert_obj->lock);
      if (arc == 0) {
        q.signaled = true;
        q.signaled_index = args.count;
        spinlock_release(&dev->wait_all_lock);
        goto done_unregistered;
      }
    }

    bool dead = false;
    if (ntsync_is_all_ready(&q, &dead)) {
      q.signaled = true;
      q.signaled_index = 0;
      q.ownerdead = dead;
      spinlock_release(&dev->wait_all_lock);
      goto done_unregistered;
    }

    if (already_expired) {
      spinlock_release(&dev->wait_all_lock);
      ret = -NTSYNC_ETIMEDOUT;
      goto done_unregistered;
    }

    for (uint32_t i = 0; i < args.count; i++) {
      spinlock_acquire(&objs[i]->lock);
      list_append(&objs[i]->all_waiters_head, &objs[i]->all_waiters_tail,
                  &q.entries[i]);
      spinlock_release(&objs[i]->lock);
    }
    if (args.alert != 0) {
      struct ntsync_obj *alert_obj = objs[args.count];
      spinlock_acquire(&alert_obj->lock);
      list_append(&alert_obj->any_waiters_head, &alert_obj->any_waiters_tail,
                  &q.entries[args.count]);
      spinlock_release(&alert_obj->lock);
    }
    spinlock_release(&dev->wait_all_lock);
  } else {
    /* WAIT_ANY: register on each object's any_waiters list, trying to acquire
     * immediately under each object's lock. */
    for (uint32_t i = 0; i < total_objs; i++) {
      q.entries[i].q = &q;
      q.entries[i].obj = objs[i];
      q.entries[i].index = i;

      spinlock_acquire(&objs[i]->lock);
      int rc = ntsync_obj_try_acquire_locked(objs[i], args.owner);
      if (rc == 0 || rc == -NTSYNC_EOWNERDEAD) {
        bool dead = (rc == -NTSYNC_EOWNERDEAD);
        if (ntsync_q_try_claim(&q, i, dead)) {
          spinlock_release(&objs[i]->lock);
          /* Unregister any previously queued entries (0 .. i-1). */
          for (uint32_t j = 0; j < i; j++) {
            spinlock_acquire(&objs[j]->lock);
            list_remove(&objs[j]->any_waiters_head, &objs[j]->any_waiters_tail,
                        &q.entries[j]);
            spinlock_release(&objs[j]->lock);
          }
          goto done_unregistered;
        }
        /* Already claimed by an earlier object waking us concurrently; undo. */
        if (objs[i]->type == NTSYNC_TYPE_SEM)
          objs[i]->u.sem.count++;
        else if (objs[i]->type == NTSYNC_TYPE_MUTEX) {
          if (objs[i]->u.mutex.count > 1)
            objs[i]->u.mutex.count--;
          else {
            objs[i]->u.mutex.owner = 0;
            objs[i]->u.mutex.count = 0;
            objs[i]->u.mutex.ownerdead = dead;
          }
        } else if (objs[i]->type == NTSYNC_TYPE_EVENT &&
                   !objs[i]->u.event.manual) {
          objs[i]->u.event.signaled = true;
        }
        spinlock_release(&objs[i]->lock);
        for (uint32_t j = 0; j < i; j++) {
          spinlock_acquire(&objs[j]->lock);
          list_remove(&objs[j]->any_waiters_head, &objs[j]->any_waiters_tail,
                      &q.entries[j]);
          spinlock_release(&objs[j]->lock);
        }
        goto done_unregistered;
      }
      if (!already_expired) {
        list_append(&objs[i]->any_waiters_head, &objs[i]->any_waiters_tail,
                    &q.entries[i]);
      }
      spinlock_release(&objs[i]->lock);
    }

    if (already_expired) {
      ret = -NTSYNC_ETIMEDOUT;
      goto done_unregistered;
    }
  }

  /* Block until signaled, timed out, or interrupted by a signal. */
  while (!__atomic_load_n(&q.signaled, __ATOMIC_ACQUIRE)) {
    if (has_timeout && lapic_timer_get_ticks() >= wait_deadline)
      break;
    if (thread_has_pending_signal(t))
      break;

    __atomic_store_n(&t->state, THREAD_BLOCKED, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&q.signaled, __ATOMIC_SEQ_CST) ||
        (has_timeout && lapic_timer_get_ticks() >= wait_deadline) ||
        thread_has_pending_signal(t)) {
      t->state = THREAD_RUNNING;
      break;
    }
    t->wakeup_ticks = has_timeout ? wait_deadline : 0;
    user_access_end();
    sched_yield();
    user_access_begin();
  }
  t->wakeup_ticks = 0;

  /* Unregister all waiter entries before q goes out of scope. */
  if (all) {
    spinlock_acquire(&dev->wait_all_lock);
    for (uint32_t i = 0; i < args.count; i++) {
      spinlock_acquire(&objs[i]->lock);
      list_remove(&objs[i]->all_waiters_head, &objs[i]->all_waiters_tail,
                  &q.entries[i]);
      spinlock_release(&objs[i]->lock);
    }
    if (args.alert != 0) {
      struct ntsync_obj *alert_obj = objs[args.count];
      spinlock_acquire(&alert_obj->lock);
      list_remove(&alert_obj->any_waiters_head, &alert_obj->any_waiters_tail,
                  &q.entries[args.count]);
      spinlock_release(&alert_obj->lock);
    }
    spinlock_release(&dev->wait_all_lock);
  } else {
    for (uint32_t i = 0; i < total_objs; i++) {
      spinlock_acquire(&objs[i]->lock);
      list_remove(&objs[i]->any_waiters_head, &objs[i]->any_waiters_tail,
                  &q.entries[i]);
      spinlock_release(&objs[i]->lock);
    }
  }

  if (!__atomic_load_n(&q.signaled, __ATOMIC_ACQUIRE)) {
    if (thread_has_pending_signal(t))
      ret = -NTSYNC_EINTR;
    else
      ret = -NTSYNC_ETIMEDOUT;
  }

done_unregistered:
  for (uint32_t i = 0; i < total_objs; i++)
    vfs_close(nodes[i]);

  if (ret == 0) {
    args.index = q.signaled_index;
    if (copy_to_user((void *)arg, &args, sizeof(args)) != 0)
      return -NTSYNC_EFAULT;
    if (q.ownerdead)
      return -NTSYNC_EOWNERDEAD;
  }
  return ret;
}

static int ntsync_dev_ioctl(vfs_node_t *node, uint32_t request, uint64_t arg) {
  struct ntsync_device *dev = node ? (struct ntsync_device *)node->device : NULL;
  if (!dev)
    return -NTSYNC_EINVAL;

  switch (request) {
  case NTSYNC_IOC_CREATE_SEM:
    return ntsync_create_sem(dev, arg);
  case NTSYNC_IOC_CREATE_MUTEX:
    return ntsync_create_mutex(dev, arg);
  case NTSYNC_IOC_CREATE_EVENT:
    return ntsync_create_event(dev, arg);
  case NTSYNC_IOC_WAIT_ANY:
    return ntsync_wait(dev, arg, false);
  case NTSYNC_IOC_WAIT_ALL:
    return ntsync_wait(dev, arg, true);
  default:
    return -NTSYNC_ENOTTY;
  }
}

void ntsync_init(vfs_node_t *dev_dir) {
  if (!dev_dir)
    return;
  devfs_setup_chardev(dev_dir, "ntsync", NULL, NULL, NULL, NULL, NULL,
                      ntsync_dev_ioctl, NULL, &g_ntsync_dev, 0, 0);
}
