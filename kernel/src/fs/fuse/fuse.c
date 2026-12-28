#include "fuse_internal.h"
#define FUSE_MAX_REQUESTS 128u
spinlock_t device_slots_lock = SPINLOCK_INIT;
static bool device_slots[FUSE_MAX_CONNECTIONS];
struct fuse_connection *device_slot_conns[FUSE_MAX_CONNECTIONS];

static uint32_t reserve_device_slot(void) {
  spinlock_acquire(&device_slots_lock);
  uint32_t slot = 0;
  while (slot < FUSE_MAX_CONNECTIONS && device_slots[slot])
    slot++;
  if (slot < FUSE_MAX_CONNECTIONS)
    device_slots[slot] = true;
  spinlock_release(&device_slots_lock);
  return slot;
}
void conn_put(struct fuse_connection *c) {
  if (__atomic_sub_fetch(&c->refs, 1, __ATOMIC_ACQ_REL) == 0) {
    spinlock_acquire(&device_slots_lock);
    if (device_slot_conns[c->device_slot] == c)
      device_slot_conns[c->device_slot] = NULL;
    device_slots[c->device_slot] = false;
    spinlock_release(&device_slots_lock);
    kfree(c);
  }
}
static void notify(struct fuse_connection *c) {
  wait_queue_wake_all(&c->readers);
  wait_queue_wake_all(&c->changed);
  spinlock_acquire(&c->lock);
  vfs_node_t *dev = c->device;
  if (dev && !vfs_node_tryref(dev)) dev = NULL;
  spinlock_release(&c->lock);
  if (dev) { epoll_notify_event(dev, POLLIN | POLLOUT); vfs_close(dev); }
}
void fuse_disconnect(struct fuse_connection *c) {
  struct fuse_request *garbage = NULL;
  spinlock_acquire(&c->lock);
  if (!c->disconnected) {
    extern int kprintf(const char *fmt, ...);
    kprintf("[FUSE] disconnect slot=%u mounted=%d detached=%d nodes=%u dev_refs=%u\n",
            c->device_slot, c->mounted, c->detached,
            __atomic_load_n(&c->nodes, __ATOMIC_RELAXED), c->dev_refs);
  }
  c->disconnected = true;
  for (struct fuse_request *r = c->requests, *next; r; r = next) {
    next = r->next; r->error = -107; r->done = true;
    if (r->background) {
      remove_locked(c, r); r->next = garbage; garbage = r;
    }
  }
  spinlock_release(&c->lock);
  notify(c);
  while (garbage) { struct fuse_request *next = garbage->next; req_put(garbage); garbage = next; }
}
/* Caller holds c->lock. Publish blocked state before dropping the predicate
 * lock so a reply/disconnect cannot be lost between checking and sleeping. */
int sleep_locked(struct fuse_connection *c, wait_queue_t *wq) {
  struct thread *t = sched_get_current();
  if (!t || thread_has_pending_signal(t)) return -4;
  wait_queue_entry_t entry = {.thread = t};
  wait_queue_add(wq, &entry);
  t->state = THREAD_BLOCKED;
  if (thread_has_pending_signal(t)) {
    t->state = THREAD_RUNNING;
    wait_queue_remove(wq, &entry);
    return -4;
  }
  spinlock_release(&c->lock);
  sched_yield();
  wait_queue_remove(wq, &entry);
  t->state = THREAD_RUNNING;
  spinlock_acquire(&c->lock);
  return 0;
}
struct fuse_request *request_new(uint32_t opcode, uint64_t nodeid,
                                        const void *in, uint32_t len,
                                        uint32_t capacity) {
  if (len > FUSE_CHUNK || capacity > FUSE_CHUNK) return NULL;
  struct fuse_request *r = kcalloc(1, sizeof(*r));
  if (!r) return NULL;
  r->refs = 1; r->opcode = opcode;
  r->in_len = sizeof(struct afuse_in_header) + len;
  r->in = kmalloc(r->in_len);
  r->out = capacity ? kmalloc(capacity) : NULL;
  r->out_capacity = capacity;
  if (!r->in || (capacity && !r->out)) { req_put(r); return NULL; }
  struct thread *t = sched_get_current();
  struct afuse_in_header h = {.len = r->in_len, .opcode = opcode, .nodeid = nodeid,
      .uid = t ? t->fsuid : 0, .gid = t ? t->fsgid : 0,
      .pid = t ? (t->tgid ? t->tgid : t->tid) : 0};
  memcpy(r->in, &h, sizeof(h));
  if (len) memcpy(r->in + sizeof(h), in, len);
  return r;
}
int fuse_submit(struct fuse_connection *c, struct fuse_request *r) {
  spinlock_acquire(&c->lock);
  if (c->disconnected || c->queued >= FUSE_MAX_REQUESTS) {
    int err = c->disconnected ? -107 : -11;
    spinlock_release(&c->lock); return err;
  }
  r->unique = ++c->next_unique;
  ((struct afuse_in_header *)r->in)->unique = r->unique;
  r->listed = true;
  if (c->tail) c->tail->next = r; else c->requests = r;
  c->tail = r; c->queued++;
  spinlock_release(&c->lock);
  notify(c); return 0;
}
void fuse_background(struct fuse_connection *c, uint32_t opcode, uint64_t nid,
                         const void *in, uint32_t len, bool no_reply) {
  struct fuse_request *r = request_new(opcode, nid, in, len, 0);
  if (!r) { fuse_disconnect(c); return; }
  r->background = true; r->no_reply = no_reply;
  int error = fuse_submit(c, r);
  if (error) {
    req_put(r);
    /* RELEASE/FORGET must not silently lose server-owned references,
     * but a signaled/dying caller (-EINTR) must not kill the mount. */
    if (error != -107 && error != -4) fuse_disconnect(c);
  }
}
uint32_t device_read(vfs_node_t *node, uint32_t off, uint32_t size, uint8_t *buf) {
  (void)off;
  struct fuse_connection *c = node->device;
  spinlock_acquire(&c->lock);
  struct fuse_request *r = NULL;
  for (;;) {
    if (c->disconnected) { spinlock_release(&c->lock); return (uint32_t)-19; }
    for (r = c->requests; r && (r->sent || r->done); r = r->next) {}
    if (r) break;
    if (node->flags & FS_NONBLOCK) { spinlock_release(&c->lock); return (uint32_t)-11; }
    int err = sleep_locked(c, &c->readers);
    if (err) { spinlock_release(&c->lock); return (uint32_t)err; }
  }
  if (size < r->in_len) { spinlock_release(&c->lock); return (uint32_t)-22; }
  r->sent = true;
  __atomic_add_fetch(&r->refs, 1, __ATOMIC_RELAXED);
  spinlock_release(&c->lock);
  unsigned long failed = 0;
  if (is_user_ptr((uint64_t)buf)) failed = copy_to_user(buf, r->in, r->in_len);
  else memcpy(buf, r->in, r->in_len);
  uint32_t result = failed ? (uint32_t)-14 : r->in_len;
  bool drop = false;
  spinlock_acquire(&c->lock);
  if (r->listed && !r->done) {
    if (failed) r->sent = false;
    else if (r->no_reply) { remove_locked(c, r); drop = true; }
  }
  spinlock_release(&c->lock);
  if (failed) notify(c);
  if (drop) req_put(r);
  req_put(r); return result;
}
uint32_t device_write(vfs_node_t *node, uint32_t off, uint32_t size, uint8_t *buf) {
  (void)off;
  if (size < sizeof(struct afuse_out_header) || size > FUSE_CHUNK + sizeof(struct afuse_out_header))
    return (uint32_t)-22;
  uint8_t *copy = kmalloc(size);
  if (!copy) return (uint32_t)-12;
  if (is_user_ptr((uint64_t)buf)) {
    if (copy_from_user(copy, buf, size)) { kfree(copy); return (uint32_t)-14; }
  } else memcpy(copy, buf, size);
  struct afuse_out_header h; memcpy(&h, copy, sizeof(h));
  if (h.len != size || !h.unique || h.error > 0 || h.error < -4095 ||
      (h.error && size != sizeof(h))) { kfree(copy); return (uint32_t)-22; }
  struct fuse_connection *c = node->device;
  spinlock_acquire(&c->lock);
  struct fuse_request *r = c->requests;
  while (r && r->unique != h.unique) r = r->next;
  int error = 0; bool drop = false, abort = false;
  if (c->disconnected) error = -19;
  else if (!r || !r->sent || r->done || r->no_reply) error = -2;
  else if (size - sizeof(h) > r->out_capacity) error = -22;
  else {
    r->error = h.error; r->out_len = size - sizeof(h);
    if (r->out_len) memcpy(r->out, copy + sizeof(h), r->out_len);
    if (r->opcode == AFUSE_INIT) {
      struct afuse_init_out init = {0};
      if (r->out_len >= 24) memcpy(&init, r->out, r->out_len < sizeof(init) ? r->out_len : sizeof(init));
      if (h.error || r->out_len < 24 || init.major != 7 || init.minor < 9) abort = true;
      else {
        /* A newer daemon speaks our minor (7.26) back to us. */
        c->minor = init.minor < 26 ? init.minor : 26;
        uint32_t max_write = r->out_len >= 24 ? init.max_write : 4096;
        if (max_write < 4096) max_write = 4096;
        if (max_write > FUSE_CHUNK - sizeof(struct afuse_write_in))
          max_write = FUSE_CHUNK - sizeof(struct afuse_write_in);
        c->max_write = max_write;
        c->atomic_trunc = (init.flags & AFUSE_ATOMIC_O_TRUNC) != 0;
        c->initialized = true;
      }
    }
    r->done = true;
    if (r->background) { remove_locked(c, r); drop = true; }
  }
  spinlock_release(&c->lock);
  kfree(copy);
  if (drop) req_put(r);
  if (abort) fuse_disconnect(c); else if (!error) notify(c);
  return error ? (uint32_t)error : size;
}
static int device_poll(vfs_node_t *node, int events) {
  struct fuse_connection *c = node->device;
  spinlock_acquire(&c->lock);
  int result = c->disconnected ? POLLERR | POLLHUP : events & POLLOUT;
  for (struct fuse_request *r = c->requests; r; r = r->next)
    if (!r->sent && !r->done) { result |= events & (POLLIN | POLLRDNORM); break; }
  spinlock_release(&c->lock); return result;
}
#define FUSE_DEV_IOC_CLONE 0x8004E500u

static int device_ioctl(vfs_node_t *node, uint32_t request, uint64_t arg) {
  if (request != FUSE_DEV_IOC_CLONE)
    return -25; /* -ENOTTY */
  if (!arg || !is_user_ptr(arg))
    return -14; /* -EFAULT */
  uint32_t oldfd = 0;
  if (copy_from_user(&oldfd, (const void *)arg, sizeof(oldfd)))
    return -14; /* -EFAULT */
  struct thread *t = sched_get_current();
  vfs_node_t *old_node = fd_node_get(t, oldfd);
  if (!old_node)
    return -9; /* -EBADF */
  if (old_node->read != device_read || old_node == node) {
    vfs_close(old_node);
    return -22; /* -EINVAL */
  }
  struct fuse_connection *cur_c = node->device;
  struct fuse_connection *target_c = old_node->device;
  if (!cur_c || !target_c || cur_c == target_c) {
    vfs_close(old_node);
    return -22; /* -EINVAL */
  }

  spinlock_acquire(&cur_c->lock);
  bool busy = cur_c->mounted || cur_c->initialized || cur_c->disconnected ||
              cur_c->dev_refs != 1;
  spinlock_release(&cur_c->lock);
  if (busy) {
    vfs_close(old_node);
    return -22; /* -EINVAL */
  }

  spinlock_acquire(&target_c->lock);
  if (target_c->disconnected) {
    spinlock_release(&target_c->lock);
    vfs_close(old_node);
    return -19; /* -ENODEV */
  }
  target_c->dev_refs++;
  conn_get(target_c);
  spinlock_release(&target_c->lock);
  vfs_close(old_node);

  node->device = target_c;
  node->wait_queue = &target_c->readers;
  conn_put(cur_c);
  return 0;
}

static void device_close(vfs_node_t *node) {
  struct fuse_connection *c = node->device;
  bool last_dev = false;
  spinlock_acquire(&c->lock);
  if (c->device == node)
    c->device = NULL;
  if (c->dev_refs > 0 && --c->dev_refs == 0)
    last_dev = true;
  spinlock_release(&c->lock);
  if (last_dev)
    fuse_disconnect(c);
  conn_put(c);
}
vfs_node_t *device_open(vfs_node_t *template) {
  (void)template;
  struct fuse_connection *c = kcalloc(1, sizeof(*c));
  vfs_node_t *node = kmalloc(sizeof(*node));
  if (!c || !node) { kfree(c); kfree(node); return NULL; }
  c->device_slot = reserve_device_slot();
  if (c->device_slot == FUSE_MAX_CONNECTIONS) {
    kfree(c); kfree(node); return NULL;
  }
  spinlock_init(&c->lock); wait_queue_init(&c->readers); wait_queue_init(&c->changed);
  c->refs = 1; c->dev_refs = 1; c->max_read = FUSE_CHUNK; c->device = node;
  spinlock_acquire(&device_slots_lock);
  device_slot_conns[c->device_slot] = c;
  spinlock_release(&device_slots_lock);
  vfs_node_init(node); strcpy(node->name, "fuse");
  node->flags = FS_CHARDEV; node->mask = 0666; node->inode = (10u << 8) | 229u;
  node->refcount = 0; /* open_instance: sys_open_path installs the first ref. */
  node->device = c; node->read = device_read; node->write = device_write;
  node->ioctl = device_ioctl;
  node->close = device_close; node->poll = device_poll; node->wait_queue = &c->readers;
  return node;
}
