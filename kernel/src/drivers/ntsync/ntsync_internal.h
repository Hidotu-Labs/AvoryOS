/* Shared by ntsync.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_NTSYNC_NTSYNC_INTERNAL_H
#define SRC_DRIVERS_NTSYNC_NTSYNC_INTERNAL_H

#include <ascension/drivers/ntsync/ntsync.h>
#include "../../apic/lapic_timer.h"
#include <ascension/cpu/features.h>
#include <ascension/fs/devfs.h>
#include <ascension/fs/vfs.h>
#include "../../lib/string.h"
#include "../../lock/spinlock.h"
#include <ascension/mm/heap.h>
#include <ascension/sched/sched.h>
#include <ascension/syscalls/sys_io_shared.h>
#include "arch/uaccess.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define NTSYNC_ENOMEM     12
#define NTSYNC_EINVAL     22
#define NTSYNC_EOVERFLOW  75
#define NTSYNC_EOWNERDEAD 130

enum ntsync_type {
  NTSYNC_TYPE_SEM,
  NTSYNC_TYPE_MUTEX,
  NTSYNC_TYPE_EVENT,
};

struct ntsync_device {
  spinlock_t wait_all_lock;
};

struct ntsync_q;

struct ntsync_q_entry {
  struct ntsync_q *q;
  struct ntsync_obj *obj;
  uint32_t index;
  struct ntsync_q_entry *prev;
  struct ntsync_q_entry *next;
};

struct ntsync_q {
  struct thread *task;
  uint32_t owner;
  uint32_t count;
  bool all;
  bool ownerdead;
  bool signaled;
  uint32_t signaled_index;
  struct ntsync_q_entry entries[NTSYNC_MAX_WAIT_COUNT + 1];
};

struct ntsync_obj {
  enum ntsync_type type;
  struct ntsync_device *dev;
  spinlock_t lock;
  struct ntsync_q_entry *any_waiters_head;
  struct ntsync_q_entry *any_waiters_tail;
  struct ntsync_q_entry *all_waiters_head;
  struct ntsync_q_entry *all_waiters_tail;
  union {
    struct {
      uint32_t count;
      uint32_t max;
    } sem;
    struct {
      uint32_t count;
      uint32_t owner;
      bool ownerdead;
    } mutex;
    struct {
      bool manual;
      bool signaled;
    } event;
  } u;
};

extern uint64_t rtc_get_boot_timestamp(void);

bool ntsync_q_try_claim(struct ntsync_q *q, uint32_t index,
                               bool ownerdead);
int ntsync_obj_try_acquire_locked(struct ntsync_obj *obj,
                                         uint32_t owner);
bool ntsync_is_all_ready(struct ntsync_q *q, bool *ownerdead_out);
void ntsync_try_wake_all_for_obj(struct ntsync_obj *obj);
void ntsync_try_wake_any_locked(struct ntsync_obj *obj);
int ntsync_alloc_obj_fd(struct ntsync_obj *obj, const char *path_tag);
int ntsync_obj_ioctl(vfs_node_t *node, uint32_t request, uint64_t arg);

#endif
