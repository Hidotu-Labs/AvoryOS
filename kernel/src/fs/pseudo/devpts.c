/* Private devpts instances: only PTYs allocated through this instance's ptmx
 * appear in its lookup/readdir. Existing initial-instance PTYs remain hidden.
 */
#include "drivers/pty.h"
#include "lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/sched/sched.h>
#include <ascension/fs/vfs.h>
struct devpts_instance {
  uint64_t id;
  uint32_t refs;
};
static uint64_t next_instance = 1;
static void instance_get(struct devpts_instance *i) {
  __atomic_add_fetch(&i->refs, 1, __ATOMIC_RELAXED);
}
static void instance_put(struct devpts_instance *i) {
  if (!__atomic_sub_fetch(&i->refs, 1, __ATOMIC_ACQ_REL))
    kfree(i);
}
static void root_close(vfs_node_t *n) { instance_put(n->device); }
static void master_close(vfs_node_t *n) {
  pty_pair_t *p = n->device;
  struct devpts_instance *i = p->devpts_instance;
  p->master_open = false;
  ptmx_close(n);
  instance_put(i);
}
static void slave_close(vfs_node_t *n) {
  pty_pair_t *p = n->device;
  struct devpts_instance *i = p->devpts_instance;
  pty_slave_close(n);
  instance_put(i);
}
static int slave_chown(vfs_node_t *n, uint32_t uid, uint32_t gid) {
  pty_pair_t *p = n->device;
  spinlock_acquire(&p->lock);
  p->devpts_uid = n->uid = uid;
  p->devpts_gid = n->gid = gid;
  spinlock_release(&p->lock);
  return 0;
}
static int slave_chmod(vfs_node_t *n, uint16_t mode) {
  pty_pair_t *p = n->device;
  spinlock_acquire(&p->lock);
  p->devpts_mode = n->mask = mode & 07777;
  spinlock_release(&p->lock);
  return 0;
}
static int pts_statfs(vfs_node_t *n, struct statfs_buf *b) {
  (void)n;
  memset(b, 0, sizeof(*b));
  b->f_type = 0x1cd1;
  b->f_bsize = 4096;
  b->f_namelen = 255;
  return 0;
}
static vfs_node_t *master_instance(vfs_node_t *n) {
  struct devpts_instance *i = n->device;
  int index = pty_alloc_pair();
  if (index < 0)
    return NULL;
  pty_pair_t *p = pty_get_pair(index);
  vfs_node_t *m = kmalloc(sizeof(*m));
  if (!m) {
    p->allocated = false;
    return NULL;
  }
  vfs_node_init(m);
  struct thread *t = sched_get_current();
  p->devpts_uid = t ? t->fsuid : 0;
  p->devpts_gid = t ? t->fsgid : 0;
  p->devpts_mode = 0620;
  p->devpts_instance = i;
  instance_get(i);
  strcpy(m->name, "ptmx");
  m->flags = FS_CHARDEV | FS_POLL_NOTIFIES;
  m->inode = (128u << 8) | index;
  m->mask = 0666;
  m->device = p;
  m->read = ptmx_read;
  m->write = ptmx_write;
  m->ioctl = ptmx_ioctl;
  m->poll = ptmx_poll;
  m->close = master_close;
  m->mmap = ptmx_mmap;
  m->wait_queue = p->master_waitq;
  static const struct vfs_node_ops master_node_ops = {
      .statfs = pts_statfs,
  };
  m->ops = &master_node_ops;
  p->master_node = m;
  m->refcount = 0;
  return m;
}
static vfs_node_t *pts_lookup(vfs_node_t *n, char *name) {
  struct devpts_instance *i = n->device;
  if (!strcmp(name, ".") || !strcmp(name, "..")) {
    vfs_open(n);
    return n;
  }
  vfs_node_t *r = kmalloc(sizeof(*r));
  if (!r)
    return NULL;
  vfs_node_init(r);
  strncpy(r->name, name, VFS_NAME_MAX);
  r->name[VFS_NAME_MAX] = 0;
  r->flags = FS_CHARDEV | FS_DENTRY_NOCACHE;
  if (!strcmp(name, "ptmx")) {
    instance_get(i);
    r->device = i;
    r->mask = 0666;
    r->inode = (5u << 8) | 2;
    r->open_instance = master_instance;
    static const struct vfs_node_ops ptmx_node_ops = {
        .statfs = pts_statfs,
    };
    r->ops = &ptmx_node_ops;
    r->close = root_close;
    return r;
  }
  int idx = 0;
  if (!*name)
    goto fail;
  for (char *p = name; *p; p++) {
    if (*p < '0' || *p > '9' || idx >= PTY_MAX_PAIRS)
      goto fail;
    idx = idx * 10 + *p - '0';
  }
  if (idx >= PTY_MAX_PAIRS)
    goto fail;
  pty_pair_t *p = pty_get_pair(idx);
  if (!p || p->devpts_instance != i || p->locked)
    goto fail;
  instance_get(i);
  r->device = p;
  r->inode = (136u << 8) | idx;
  r->mask = p->devpts_mode;
  r->uid = p->devpts_uid;
  r->gid = p->devpts_gid;
  r->read = pty_slave_read;
  r->write = pty_slave_write;
  r->ioctl = pty_slave_ioctl;
  r->poll = pty_slave_poll;
  r->open = pty_slave_open;
  static const struct vfs_node_ops slave_node_ops = {
      .chown = slave_chown,
      .chmod = slave_chmod,
      .statfs = pts_statfs,
  };
  r->ops = &slave_node_ops;
  r->close = slave_close;
  r->mmap = pty_slave_mmap;
  r->wait_queue = p->slave_waitq;
  return r;
fail:
  kfree(r);
  return NULL;
}
static struct dirent *pts_readdir(vfs_node_t *n, uint64_t index) {
  struct dirent *d = vfs_readdir_buffer();
  memset(d, 0, sizeof(*d));
  d->d_type = DT_DIR;
  if (index < 2) {
    strcpy(d->name, index ? ".." : ".");
    return d;
  }
  if (index == 2) {
    strcpy(d->name, "ptmx");
    d->d_type = DT_CHR;
    return d;
  }
  uint32_t found = 3;
  int max_idx = pty_get_table_capacity();
  for (int i = 0; i < max_idx; i++) {
    if (!pty_is_instance_match(i, n->device))
      continue;
    if (found++ == index) {
      int val = i;
      char tmp[16];
      int z = 0;
      if (val == 0) {
        tmp[z++] = '0';
      } else {
        char rev[16];
        int rlen = 0;
        while (val > 0) {
          rev[rlen++] = (char)('0' + (val % 10));
          val /= 10;
        }
        while (rlen > 0) {
          tmp[z++] = rev[--rlen];
        }
      }
      tmp[z] = 0;
      strcpy(d->name, tmp);
      d->ino = (136u << 8) | i;
      d->d_type = DT_CHR;
      return d;
    }
  }
  return NULL;
}
vfs_node_t *devpts_create_root(void) {
  struct devpts_instance *i = kmalloc(sizeof(*i));
  if (!i)
    return NULL;
  vfs_node_t *n = kmalloc(sizeof(*n));
  if (!n) {
    kfree(i);
    return NULL;
  }
  i->id = __atomic_fetch_add(&next_instance, 1, __ATOMIC_RELAXED);
  i->refs = 1;
  vfs_node_init(n);
  strcpy(n->name, "pts");
  n->device = i;
  n->inode = i->id;
  n->flags = FS_DIRECTORY | FS_DENTRY_NOCACHE;
  n->mask = 0755;
  n->finddir = pts_lookup;
  n->readdir = pts_readdir;
  static const struct vfs_node_ops pts_root_ops = {
      .statfs = pts_statfs,
  };
  n->ops = &pts_root_ops;
  n->close = root_close;
  return n;
}
