#include "fuse_internal.h"
#define FUSE_FIRST_DEVICE_MINOR 0x10000u
#define FUSE_INODE_MAGIC 0x46555345u
/* Handle 0 is opened O_RDONLY for reads/readdir; handle 1 is opened for
 * writing on first write (O_RDWR, falling back to O_WRONLY). */
#define FUSE_HANDLE_READ 0
#define FUSE_HANDLE_WRITE 1
struct fuse_handle {
  uint64_t fh;
  uint32_t flags;
  bool opening, opened, truncated;
};
struct fuse_inode {
  uint32_t magic;
  struct fuse_connection *conn;
  uint64_t nodeid;
  struct fuse_handle h[2];
  uint32_t nlink;
  bool lookup, attrs_valid, written;
};

static vfs_node_t *make_inode(struct fuse_connection *, uint64_t, const struct afuse_attr *, bool, const char *);
static const char *find_byte(const void *data, int byte, size_t length) {
  const unsigned char *p = data;
  for (size_t i = 0; i < length; i++) if (p[i] == (unsigned char)byte) return (const char *)p + i;
  return NULL;
}
static int rpc(struct fuse_connection *c, uint32_t opcode, uint64_t nodeid,
                 const void *in, uint32_t len, void *out, uint32_t capacity) {
  struct fuse_request *r = request_new(opcode, nodeid, in, len, capacity);
  if (!r) return -12;
  int result = fuse_submit(c, r);
  if (result) { req_put(r); return result; }
  spinlock_acquire(&c->lock);
  while (!r->done && !c->disconnected) {
    result = sleep_locked(c, &c->changed);
    if (result) break;
  }
  if (!result) result = r->done ? r->error : -107;
  if (!result) {
    result = (int)r->out_len;
    if (r->out_len) memcpy(out, r->out, r->out_len);
  }
  remove_locked(c, r);
  spinlock_release(&c->lock);
  req_put(r); return result;
}
static int ready(struct fuse_connection *c) {
  spinlock_acquire(&c->lock);
  int result = 0;
  while (!c->initialized && !c->disconnected) {
    result = sleep_locked(c, &c->changed);
    if (result) break;
  }
  if (c->disconnected) result = -107;
  struct thread *t = sched_get_current();
  if (!result && !c->allow_other && t && t->fsuid && t->fsuid != c->uid) result = -13;
  spinlock_release(&c->lock); return result;
}
static struct fuse_inode *inode_data(vfs_node_t *node) {
  struct fuse_inode *n = node ? node->device : NULL;
  return n && n->magic == FUSE_INODE_MAGIC ? n : NULL;
}
static int inode_open_handle(vfs_node_t *node, int which) {
  struct fuse_inode *n = inode_data(node);
  struct fuse_connection *c = n->conn;
  struct fuse_handle *h = &n->h[which];
  int err = ready(c); if (err) return err;
  spinlock_acquire(&c->lock);
  while (h->opening && !c->disconnected) {
    err = sleep_locked(c, &c->changed); if (err) break;
  }
  if (err || c->disconnected || h->opened) {
    if (c->disconnected) err = -107;
    spinlock_release(&c->lock); return err;
  }
  h->opening = true; spinlock_release(&c->lock);
  struct afuse_open_out out;
  bool dir = (node->flags & FS_TYPE_MASK) == FS_DIRECTORY;
  /* O_RDONLY = 0, O_WRONLY = 1, O_RDWR = 2 on the wire (Linux values). */
  uint32_t flags = which == FUSE_HANDLE_WRITE ? 2u : 0u;
  struct afuse_open_in in = {.flags = flags};
  err = rpc(c, dir ? AFUSE_OPENDIR : AFUSE_OPEN, n->nodeid, &in, sizeof(in), &out, sizeof(out));
  if (which == FUSE_HANDLE_WRITE && (err == -13 || err == -1)) {
    in.flags = flags = 1u; /* write-only file: retry without read access */
    err = rpc(c, AFUSE_OPEN, n->nodeid, &in, sizeof(in), &out, sizeof(out));
  }
  spinlock_acquire(&c->lock);
  if (err == sizeof(out)) { h->fh = out.fh; h->flags = flags; h->opened = true; err = 0; }
  else if (err >= 0) err = -5;
  h->opening = false; spinlock_release(&c->lock);
  wait_queue_wake_all(&c->changed); return err;
}
static int inode_open(vfs_node_t *node) {
  return inode_open_handle(node, FUSE_HANDLE_READ);
}
int fuse_open_truncated(vfs_node_t *node, uint32_t access_mode) {
  vfs_node_t *backing = vfs_backing_node(node);
  struct fuse_inode *n = inode_data(backing);
  struct fuse_connection *c = n->conn;
  int err = ready(c);
  if (err) return err;
  if (!c->atomic_trunc) return vfs_truncate(node, 0);

  struct afuse_open_in in = {.flags = access_mode | AFUSE_OPEN_TRUNC};
  struct afuse_open_out out;
  err = rpc(c, AFUSE_OPEN, n->nodeid, &in, sizeof(in), &out, sizeof(out));
  if (err < 0) return err;
  if (err != sizeof(out)) return -5;

  spinlock_acquire(&c->lock);
  backing->length = 0;
  node->length = 0;
  struct fuse_handle *h = &n->h[FUSE_HANDLE_WRITE];
  bool keep = !h->opening && !h->opened;
  if (keep) {
    h->fh = out.fh;
    h->flags = access_mode;
    h->opened = true;
    h->truncated = true;
  }
  spinlock_release(&c->lock);
  if (!keep) {
    struct afuse_release_in release = {.fh = out.fh, .flags = access_mode};
    fuse_background(c, AFUSE_RELEASE, n->nodeid, &release, sizeof(release), false);
  }
  return 0;
}
static void inode_close(vfs_node_t *node) {
  struct fuse_inode *n = inode_data(node);
  if (!n) return;
  bool dir = (node->flags & FS_TYPE_MASK) == FS_DIRECTORY;
  for (int i = 0; i < 2; i++) {
    struct fuse_handle *h = &n->h[i];
    if (!h->opened) continue;
    /* Daemons such as sshfs commit buffered data on FLUSH (close(2)). */
    if (i == FUSE_HANDLE_WRITE && n->written) {
      struct afuse_flush_in flush = {.fh = h->fh};
      fuse_background(n->conn, AFUSE_FLUSH, n->nodeid, &flush, sizeof(flush), false);
    }
    struct afuse_release_in in = {.fh = h->fh, .flags = h->flags};
    fuse_background(n->conn, dir ? AFUSE_RELEASEDIR : AFUSE_RELEASE,
                 n->nodeid, &in, sizeof(in), false);
  }
  if (n->lookup) {
    struct afuse_forget_in in = {.nlookup = 1};
    fuse_background(n->conn, AFUSE_FORGET, n->nodeid, &in, sizeof(in), true);
  }
  uint32_t remaining = __atomic_sub_fetch(&n->conn->nodes, 1, __ATOMIC_ACQ_REL);
  spinlock_acquire(&n->conn->lock);
  bool last_detached = n->conn->detached && !remaining;
  spinlock_release(&n->conn->lock);
  if (last_detached) fuse_disconnect(n->conn);
  conn_put(n->conn); n->magic = 0; kfree(n);
}
static uint32_t inode_nlink(vfs_node_t *node) {
  struct fuse_inode *n = inode_data(node);
  if (!n->attrs_valid && !ready(n->conn)) {
    struct afuse_getattr_in in = {0}; struct afuse_attr_out out;
    int got = rpc(n->conn, AFUSE_GETATTR, n->nodeid, &in, sizeof(in), &out, sizeof(out));
    if (got == sizeof(out) && (out.attr.mode & 0170000) == 0040000 &&
        out.attr.size <= UINT32_MAX && out.attr.ino <= UINT32_MAX) {
      node->mask = out.attr.mode & 07777; node->uid = out.attr.uid; node->gid = out.attr.gid;
      node->length = out.attr.size; node->atime = out.attr.atime;
      node->mtime = out.attr.mtime; node->ctime = out.attr.ctime;
      n->nlink = out.attr.nlink; n->attrs_valid = true;
    }
  }
  return n->nlink;
}
static uint32_t file_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer) {
  struct fuse_inode *n = inode_data(node);
  struct fuse_handle *writer = &n->h[FUSE_HANDLE_WRITE];
  spinlock_acquire(&n->conn->lock);
  bool use_writer = writer->truncated && writer->flags == 2u; /* O_RDWR */
  uint64_t fh = writer->fh;
  spinlock_release(&n->conn->lock);
  int err = 0;
  if (!use_writer) {
    err = inode_open(node);
    if (err) return (uint32_t)err;
    fh = n->h[FUSE_HANDLE_READ].fh;
  }
  if (offset >= node->length) return 0;
  if (size > node->length - offset) size = node->length - offset;
  uint32_t done = 0;
  uint8_t *scratch = kmalloc(size < n->conn->max_read ? size : n->conn->max_read);
  if (!scratch && size) return (uint32_t)-12;
  while (done < size) {
    uint32_t count = size - done;
    if (count > n->conn->max_read) count = n->conn->max_read;
    struct afuse_read_in in = {.fh = fh, .offset = (uint64_t)offset + done, .size = count};
    err = rpc(n->conn, AFUSE_READ, n->nodeid, &in, sizeof(in), scratch, count);
    if (err <= 0) break;
    unsigned long failed = 0;
    if (is_user_ptr((uint64_t)buffer)) failed = copy_to_user(buffer + done, scratch, err);
    else memcpy(buffer + done, scratch, err);
    done += (uint32_t)err - (uint32_t)failed;
    if (failed) { err = -14; break; }
    if ((uint32_t)err < count) break;
  }
  kfree(scratch); return done ? done : err < 0 ? (uint32_t)err : 0;
}
static vfs_node_t *finddir(vfs_node_t *node, char *name) {
  struct fuse_inode *n = inode_data(node);
  if (ready(n->conn)) return NULL;
  if (n->nodeid == 1) inode_nlink(node);
  size_t len = strlen(name);
  if (!len || len > VFS_NAME_MAX || strchr(name, '/')) return NULL;
  struct afuse_entry_out out;
  int got = rpc(n->conn, AFUSE_LOOKUP, n->nodeid, name, len + 1, &out, sizeof(out));
  if (got != sizeof(out) || !out.nodeid) return NULL;
  vfs_node_t *result = make_inode(n->conn, out.nodeid, &out.attr, true, name);
  if (!result) {
    struct afuse_forget_in in = {.nlookup = 1}; fuse_background(n->conn, AFUSE_FORGET, out.nodeid, &in, sizeof(in), true);
  }
  return result;
}
static int readlink(vfs_node_t *node, char *buffer, uint32_t size) {
  struct fuse_inode *n = inode_data(node);
  int err = ready(n->conn); if (err) return err;
  char *scratch = kmalloc(4096);
  if (!scratch) return -12;
  err = rpc(n->conn, AFUSE_READLINK, n->nodeid, NULL, 0, scratch, 4096);
  if (err > 0) { if ((uint32_t)err > size) err = size; memcpy(buffer, scratch, err); }
  kfree(scratch); return err;
}
static struct dirent *readdir(vfs_node_t *node, uint64_t cookie) {
  struct fuse_inode *n = inode_data(node);
  if (inode_open(node)) return NULL;
  uint8_t *data = kmalloc(4096);
  if (!data) return NULL;
  struct dirent *result = NULL;
  struct afuse_read_in in = {.fh = n->h[FUSE_HANDLE_READ].fh, .offset = cookie, .size = 4096};
  int got = rpc(n->conn, AFUSE_READDIR, n->nodeid, &in, sizeof(in), data, 4096);
  if (got >= (int)sizeof(struct afuse_dirent)) {
    struct afuse_dirent *d = (void *)data;
    uint32_t record = (sizeof(*d) + d->namelen + 7u) & ~7u;
    if (d->namelen && d->namelen <= VFS_NAME_MAX && d->ino <= UINT32_MAX &&
        d->namelen <= (uint32_t)got - sizeof(*d) &&
        record <= (uint32_t)got &&
        !find_byte(d->name, '/', d->namelen) &&
        !find_byte(d->name, 0, d->namelen) &&
        d->off != cookie) {
      result = vfs_readdir_buffer();
      memcpy(result->name, d->name, d->namelen);
      result->name[d->namelen] = 0;
      result->ino = d->ino;
      result->d_type = d->type;
      result->d_off = d->off;
    }
  }
  kfree(data);
  return result;
}
static int statfs(vfs_node_t *node, struct statfs_buf *out) {
  struct fuse_inode *n = inode_data(node);
  int err = ready(n->conn); if (err) return err;
  struct afuse_kstatfs st;
  err = rpc(n->conn, AFUSE_STATFS, n->nodeid, NULL, 0, &st, sizeof(st));
  if (err != sizeof(st)) return err < 0 ? err : -5;
  memset(out, 0, sizeof(*out)); out->f_type = 0x65735546;
  out->f_bsize = st.bsize; out->f_frsize = st.frsize;
  out->f_blocks = st.blocks; out->f_bfree = st.bfree; out->f_bavail = st.bavail;
  out->f_files = st.files; out->f_ffree = st.ffree; out->f_namelen = st.namelen; out->f_flags = n->conn->mount_flags & 15;
  return 0;
}
/* ---- write side ------------------------------------------------------- */
static int name_length(const char *name, size_t *out) {
  size_t len = name ? strlen(name) : 0;
  if (!len || strchr(name, '/')) return -22;
  if (len > VFS_NAME_MAX) return -36; /* vfs_node_t names, as in finddir */
  *out = len; return 0;
}
/* Build `head` followed by NUL-terminated names into one request payload. */
static uint8_t *payload(const void *head, uint32_t head_len, const char *a,
                        const char *b, uint32_t *out_len) {
  size_t la = a ? strlen(a) + 1 : 0, lb = b ? strlen(b) + 1 : 0;
  size_t total = head_len + la + lb;
  if (total > FUSE_CHUNK - sizeof(struct afuse_in_header)) return NULL;
  uint8_t *buf = kmalloc(total ? total : 1);
  if (!buf) return NULL;
  if (head_len) memcpy(buf, head, head_len);
  if (la) memcpy(buf + head_len, a, la);
  if (lb) memcpy(buf + head_len + la, b, lb);
  *out_len = (uint32_t)total; return buf;
}
static void forget(struct fuse_connection *c, uint64_t nodeid) {
  if (!nodeid) return;
  struct afuse_forget_in in = {.nlookup = 1};
  fuse_background(c, AFUSE_FORGET, nodeid, &in, sizeof(in), true);
}
/* Requests answered with fuse_entry_out. The VFS looks the name up again, so
 * the lookup reference the daemon handed out here is returned immediately. */
static int entry_rpc(struct fuse_connection *c, uint32_t opcode, uint64_t dir,
                     const void *head, uint32_t head_len, const char *a, const char *b) {
  uint32_t len;
  uint8_t *in = payload(head, head_len, a, b, &len);
  if (!in) return -12;
  struct afuse_entry_out out;
  int got = rpc(c, opcode, dir, in, len, &out, sizeof(out));
  kfree(in);
  if (got < 0) return got;
  if (got != sizeof(out)) return -5;
  forget(c, out.nodeid);
  return 0;
}
static uint32_t file_write(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer) {
  struct fuse_inode *n = inode_data(node);
  struct fuse_connection *c = n->conn;
  if (size > UINT32_MAX - offset) return (uint32_t)-27;
  int err = inode_open_handle(node, FUSE_HANDLE_WRITE);
  if (err) return (uint32_t)err;
  uint32_t chunk = c->max_write ? c->max_write : 4096;
  uint32_t first = size < chunk ? size : chunk;
  uint8_t *req = kmalloc(sizeof(struct afuse_write_in) + first);
  if (!req) return (uint32_t)-12;
  uint32_t done = 0;
  n->written = true;
  while (done < size) {
    uint32_t count = size - done;
    if (count > chunk) count = chunk;
    struct afuse_write_in in = {.fh = n->h[FUSE_HANDLE_WRITE].fh,
                                .offset = (uint64_t)offset + done, .size = count};
    memcpy(req, &in, sizeof(in));
    uint8_t *data = req + sizeof(in);
    if (is_user_ptr((uint64_t)buffer)) {
      if (copy_from_user(data, buffer + done, count)) { err = -14; break; }
    } else memcpy(data, buffer + done, count);
    struct afuse_write_out out;
    err = rpc(c, AFUSE_WRITE, n->nodeid, req, sizeof(in) + count, &out, sizeof(out));
    if (err < 0) break;
    if (err != sizeof(out) || out.size > count) { err = -5; break; }
    err = 0;
    done += out.size;
    if (offset + done > node->length) node->length = offset + done;
    if (out.size < count) break;
  }
  kfree(req);
  return done ? done : err < 0 ? (uint32_t)err : 0;
}
static void apply_attr(vfs_node_t *node, const struct afuse_attr *a) {
  if (a->size <= UINT32_MAX) node->length = (uint32_t)a->size;
  node->mask = a->mode & 07777; node->uid = a->uid; node->gid = a->gid;
  node->atime = a->atime; node->mtime = a->mtime; node->ctime = a->ctime;
  struct fuse_inode *n = inode_data(node);
  if (n) n->nlink = a->nlink;
}
static int setattr(vfs_node_t *node, struct afuse_setattr_in *in) {
  struct fuse_inode *n = inode_data(node);
  int err = ready(n->conn); if (err) return err;
  struct fuse_handle *w = &n->h[FUSE_HANDLE_WRITE];
  if ((in->valid & AFATTR_SIZE) && w->opened) { in->valid |= AFATTR_FH; in->fh = w->fh; }
  struct afuse_attr_out out;
  err = rpc(n->conn, AFUSE_SETATTR, n->nodeid, in, sizeof(*in), &out, sizeof(out));
  if (err < 0) return err;
  if (err != sizeof(out)) return -5;
  apply_attr(node, &out.attr);
  return 0;
}
static int file_truncate(vfs_node_t *node, uint32_t size) {
  struct afuse_setattr_in in = {.valid = AFATTR_SIZE, .size = size};
  int err = setattr(node, &in);
  if (!err) node->length = size;
  return err;
}
static int inode_chmod(vfs_node_t *node, uint16_t mode) {
  struct afuse_setattr_in in = {.valid = AFATTR_MODE, .mode = mode & 07777};
  return setattr(node, &in);
}
static int inode_chown(vfs_node_t *node, uint32_t uid, uint32_t gid) {
  struct afuse_setattr_in in = {0};
  if (uid != UINT32_MAX && uid != node->uid) { in.valid |= AFATTR_UID; in.uid = uid; }
  if (gid != UINT32_MAX && gid != node->gid) { in.valid |= AFATTR_GID; in.gid = gid; }
  return in.valid ? setattr(node, &in) : 0;
}
static int dir_create(vfs_node_t *dir, char *name, uint16_t mode) {
  struct fuse_inode *n = inode_data(dir);
  struct fuse_connection *c = n->conn;
  size_t len; int err = name_length(name, &len); if (err) return err;
  if ((err = ready(c))) return err;
  /* O_WRONLY|O_CREAT|O_EXCL: the VFS already established the name is free. */
  struct afuse_create_in in = {.flags = 01 | 0100 | 0200, .mode = 0100000 | (mode & 07777)};
  uint32_t head = c->minor < 12 ? 8 : sizeof(in), plen;
  uint8_t *req = payload(&in, head, name, NULL, &plen);
  if (!req) return -12;
  struct { struct afuse_entry_out entry; struct afuse_open_out open; } out;
  int got = rpc(c, AFUSE_CREATE, n->nodeid, req, plen, &out, sizeof(out));
  kfree(req);
  if (got == sizeof(out)) {
    struct afuse_release_in rel = {.fh = out.open.fh, .flags = in.flags};
    fuse_background(c, AFUSE_RELEASE, out.entry.nodeid, &rel, sizeof(rel), false);
    forget(c, out.entry.nodeid);
    return 0;
  }
  if (got >= 0) return -5;
  if (got != -38) return got;
  /* No CREATE in this daemon: Linux falls back to MKNOD(S_IFREG). */
  struct afuse_mknod_in mk = {.mode = 0100000 | (mode & 07777)};
  return entry_rpc(c, AFUSE_MKNOD, n->nodeid, &mk, c->minor < 12 ? 8 : sizeof(mk), name, NULL);
}
static int dir_mkdir(vfs_node_t *dir, char *name, uint16_t mode) {
  struct fuse_inode *n = inode_data(dir);
  size_t len; int err = name_length(name, &len); if (err) return err;
  if ((err = ready(n->conn))) return err;
  struct afuse_mkdir_in in = {.mode = 0040000 | (mode & 07777)};
  return entry_rpc(n->conn, AFUSE_MKDIR, n->nodeid, &in, sizeof(in), name, NULL);
}
static int name_rpc(vfs_node_t *dir, uint32_t opcode, char *name) {
  struct fuse_inode *n = inode_data(dir);
  size_t len; int err = name_length(name, &len); if (err) return err;
  if ((err = ready(n->conn))) return err;
  err = rpc(n->conn, opcode, n->nodeid, name, (uint32_t)len + 1, NULL, 0);
  return err < 0 ? err : 0;
}
static int dir_unlink(vfs_node_t *dir, char *name) { return name_rpc(dir, AFUSE_UNLINK, name); }
static int dir_rmdir(vfs_node_t *dir, char *name) { return name_rpc(dir, AFUSE_RMDIR, name); }
static int dir_symlink(vfs_node_t *dir, char *name, char *target) {
  struct fuse_inode *n = inode_data(dir);
  size_t len; int err = name_length(name, &len); if (err) return err;
  if (!target || !*target || strlen(target) >= 4096) return -22;
  if ((err = ready(n->conn))) return err;
  return entry_rpc(n->conn, AFUSE_SYMLINK, n->nodeid, NULL, 0, name, target);
}
static int dir_link(vfs_node_t *dir, char *name, vfs_node_t *target) {
  struct fuse_inode *n = inode_data(dir);
  struct fuse_inode *t = inode_data(vfs_backing_node(target));
  if (!t || t->conn != n->conn) return -18;
  size_t len; int err = name_length(name, &len); if (err) return err;
  if ((err = ready(n->conn))) return err;
  struct afuse_link_in in = {.oldnodeid = t->nodeid};
  return entry_rpc(n->conn, AFUSE_LINK, n->nodeid, &in, sizeof(in), name, NULL);
}
int fuse_rename_cross(vfs_node_t *old_dir, char *old_name, vfs_node_t *new_dir, char *new_name) {
  struct fuse_inode *o = inode_data(vfs_backing_node(old_dir));
  struct fuse_inode *d = inode_data(vfs_backing_node(new_dir));
  if (!o || !d || o->conn != d->conn) return -18;
  size_t len; int err = name_length(old_name, &len); if (err) return err;
  if ((err = name_length(new_name, &len))) return err;
  if ((err = ready(o->conn))) return err;
  struct afuse_rename_in in = {.newdir = d->nodeid};
  uint32_t plen;
  uint8_t *req = payload(&in, sizeof(in), old_name, new_name, &plen);
  if (!req) return -12;
  err = rpc(o->conn, AFUSE_RENAME, o->nodeid, req, plen, NULL, 0);
  kfree(req);
  return err < 0 ? err : 0;
}
static int dir_rename(vfs_node_t *dir, char *old_name, char *new_name) {
  return fuse_rename_cross(dir, old_name, dir, new_name);
}
bool fuse_is_inode(vfs_node_t *node) {
  node = vfs_backing_node(node);
  return node && node->close == inode_close && inode_data(node);
}
uint32_t fuse_device_minor(vfs_node_t *node) {
  node = vfs_backing_node(node);
  if (!node || node->close != inode_close) return 0;
  return FUSE_FIRST_DEVICE_MINOR + inode_data(node)->conn->device_slot;
}
void fuse_mount_options(vfs_node_t *node, char *out, size_t size) {
  if (!out || !size) return;
  out[0] = '\0';
  node = vfs_backing_node(node);
  if (!node || node->close != inode_close || !inode_data(node)) return;
  struct fuse_connection *c = inode_data(node)->conn;
  snprintf(out, size, ",user_id=%u,group_id=%u%s", c->uid, c->gid,
           c->allow_other ? ",allow_other" : "");
}
int fuse_set_times(vfs_node_t *node, uint32_t atime, uint32_t mtime) {
  node = vfs_backing_node(node);
  if (!fuse_is_inode(node)) return -22;
  struct afuse_setattr_in in = {.valid = AFATTR_ATIME | AFATTR_MTIME, .atime = atime, .mtime = mtime};
  return setattr(node, &in);
}
static vfs_node_t *make_inode(struct fuse_connection *c, uint64_t id,
                               const struct afuse_attr *attr, bool lookup, const char *name) {
  uint32_t type = attr->mode & 0170000;
  if ((type != 0100000 && type != 0040000 && type != 0120000) ||
      attr->size > UINT32_MAX || attr->ino > UINT32_MAX) return NULL;
  struct fuse_inode *n = kcalloc(1, sizeof(*n));
  vfs_node_t *node = kmalloc(sizeof(*node));
  if (!n || !node) { kfree(n); kfree(node); return NULL; }
  n->magic = FUSE_INODE_MAGIC; n->conn = c; n->nodeid = id; n->lookup = lookup; n->attrs_valid = lookup; n->nlink = attr->nlink;
  conn_get(c); __atomic_add_fetch(&c->nodes, 1, __ATOMIC_RELAXED);
  vfs_node_init(node); strncpy(node->name, name, VFS_NAME_MAX);
  bool writable = !(c->mount_flags & 1);
  node->flags = (writable ? 0 : FS_READONLY) | FS_DENTRY_NOCACHE |
      (type == 0040000 ? FS_DIRECTORY : type == 0120000 ? FS_SYMLINK : FS_FILE);
  node->filesystem_mount_flags = c->mount_flags & 15;
  node->inode = attr->ino; node->mask = attr->mode & 07777;
  node->uid = attr->uid; node->gid = attr->gid; node->length = attr->size;
  node->atime = attr->atime; node->mtime = attr->mtime; node->ctime = attr->ctime;
  static const struct vfs_node_ops fuse_ro_ops = {
      .statfs = statfs,
      .get_nlink = inode_nlink,
  };
  static const struct vfs_node_ops fuse_ro_link_ops = {
      .statfs = statfs,
      .get_nlink = inode_nlink,
      .readlink = readlink,
  };
  static const struct vfs_node_ops fuse_rw_file_ops = {
      .statfs = statfs,
      .get_nlink = inode_nlink,
      .chmod = inode_chmod,
      .chown = inode_chown,
      .truncate = file_truncate,
  };
  static const struct vfs_node_ops fuse_rw_dir_ops = {
      .statfs = statfs,
      .get_nlink = inode_nlink,
      .chmod = inode_chmod,
      .chown = inode_chown,
      .create = dir_create,
      .mkdir = dir_mkdir,
      .unlink = dir_unlink,
      .rmdir = dir_rmdir,
      .symlink = dir_symlink,
      .link = dir_link,
      .rename = dir_rename,
  };
  static const struct vfs_node_ops fuse_rw_link_ops = {
      .statfs = statfs,
      .get_nlink = inode_nlink,
      .chmod = inode_chmod,
      .chown = inode_chown,
      .readlink = readlink,
  };
  static const struct vfs_node_ops fuse_rw_other_ops = {
      .statfs = statfs,
      .get_nlink = inode_nlink,
      .chmod = inode_chmod,
      .chown = inode_chown,
  };
  node->device = n; node->close = inode_close;
  if (type == 0100000) node->read = file_read;
  if (type == 0040000) { node->finddir = finddir; node->readdir = readdir; }
  if (writable) {
    if (type == 0100000) { node->write = file_write; node->ops = &fuse_rw_file_ops; }
    else if (type == 0040000) node->ops = &fuse_rw_dir_ops;
    else if (type == 0120000) node->ops = &fuse_rw_link_ops;
    else node->ops = &fuse_rw_other_ops;
  } else {
    node->ops = (type == 0120000) ? &fuse_ro_link_ops : &fuse_ro_ops;
  }
  return node;
}
static int option_number(const char *s, size_t len, uint32_t base, uint32_t *out) {
  if (!len) return -22;
  uint32_t value = 0;
  for (size_t i = 0; i < len; i++) {
    unsigned digit = (unsigned)(s[i] - '0');
    if (digit >= base || value > (UINT32_MAX - digit) / base) return -22;
    value = value * base + digit;
  }
  *out = value; return 0;
}
int fuse_mount_at(vfs_node_t *point, const char *source, const char *type,
                    const char *path, uint64_t flags, const char *options) {
  if (vfs_namespace_active()) return -95;
  if (!options || (point->flags & FS_TYPE_MASK) != FS_DIRECTORY) return -22;
  uint32_t fd = UINT32_MAX, uid = UINT32_MAX, gid = UINT32_MAX, rootmode = 0040755, max_read = FUSE_CHUNK;
  bool allow_other = false;
  for (const char *p = options; *p;) {
    const char *end = strchr(p, ','); if (!end) end = p + strlen(p);
    const char *equal = find_byte(p, '=', end - p);
    size_t key = equal ? (size_t)(equal - p) : (size_t)(end - p);
    uint32_t *dest = NULL, base = 10;
    if (key == 2 && !memcmp(p, "fd", 2)) dest = &fd;
    else if (key == 7 && !memcmp(p, "user_id", 7)) dest = &uid;
    else if (key == 8 && !memcmp(p, "group_id", 8)) dest = &gid;
    else if (key == 8 && !memcmp(p, "rootmode", 8)) { dest = &rootmode; base = 8; }
    else if (key == 8 && !memcmp(p, "max_read", 8)) dest = &max_read;
    else if (!equal && key == 11 && !memcmp(p, "allow_other", 11)) allow_other = true;
    else if (!equal && key == 19 && !memcmp(p, "default_permissions", 19)) {}
    else return -22;
    if (dest && (!equal || option_number(equal + 1, end - equal - 1, base, dest))) return -22;
    p = *end ? end + 1 : end;
  }
  if (fd == UINT32_MAX || uid == UINT32_MAX || gid == UINT32_MAX ||
      (rootmode & 0170000) != 0040000 || !max_read) return -22;
  struct thread *t = sched_get_current();
  if (!t || !t->files) return -9;
  spinlock_acquire(&t->files->lock);
  vfs_node_t *dev = fd < t->files->capacity ? t->files->fds[fd] : NULL;
  if (!dev || dev->read != device_read) dev = NULL;
  else vfs_node_ref(dev);
  spinlock_release(&t->files->lock);
  if (!dev) return -9;
  struct fuse_connection *c = dev->device;
  spinlock_acquire(&c->lock);
  int err = c->mounted || c->disconnected ? -16 : 0;
  if (!err) {
    c->mounted = true; c->mount_flags = flags; c->uid = uid; c->gid = gid; c->allow_other = allow_other;
    c->max_read = max_read < FUSE_CHUNK ? max_read : FUSE_CHUNK;
  }
  spinlock_release(&c->lock);
  if (err) { vfs_close(dev); return err; }
  struct afuse_attr attr = {.ino = 1, .mode = 0040755, .nlink = 2, .uid = uid, .gid = gid};
  vfs_node_t *root = make_inode(c, 1, &attr, false, "fuse-root");
  struct afuse_init_in init = {.major = 7, .minor = 26, .max_readahead = FUSE_CHUNK,
                               .flags = AFUSE_BIG_WRITES | AFUSE_ATOMIC_O_TRUNC};
  struct fuse_request *request = request_new(AFUSE_INIT, 1, &init, sizeof(init), sizeof(struct afuse_init_out));
  if (!root || !request) err = -12;
  else { request->background = true; err = fuse_submit(c, request); if (!err) request = NULL; }
  if (!err) {
    if (vfs_namespace_active()) err = vfs_namespace_mount(point, root, source, type, path, flags);
    else err = vfs_mount_ex(point, root, source, type, path);
  }
  if (request) req_put(request);
  if (err) fuse_disconnect(c);
  if (root && (err || vfs_namespace_active())) vfs_close(root);
  vfs_close(dev); return err;
}
bool fuse_is_device(vfs_node_t *node) {
  return node && node->write == device_write && node->read == device_read;
}
void fuse_abort_device(vfs_node_t *node) {
  if (fuse_is_device(node)) fuse_disconnect(node->device);
}
bool fuse_is_root(vfs_node_t *node) {
  node = vfs_backing_node(node);
  /* Check the callback before interpreting another filesystem's device. */
  return node && node->close == inode_close && inode_data(node)->nodeid == 1;
}
bool fuse_mount_busy(vfs_node_t *node) {
  node = vfs_backing_node(node);
  return fuse_is_root(node) && __atomic_load_n(&inode_data(node)->conn->nodes, __ATOMIC_ACQUIRE) > 1;
}
void fuse_detach_mount(vfs_node_t *node) {
  node = vfs_backing_node(node);
  if (!fuse_is_root(node)) return;
  struct fuse_connection *c = inode_data(node)->conn;
  spinlock_acquire(&c->lock); c->detached = true; spinlock_release(&c->lock);
  /* The resolving caller still pins the root. Its last close, or the last
   * open inode/mapping on a lazy detach, disconnects the daemon. */
}
void fuse_lockdiag_dump(void) {
  extern int kprintf(const char *fmt, ...);
  spinlock_acquire(&device_slots_lock);
  for (uint32_t i = 0; i < FUSE_MAX_CONNECTIONS; i++) {
    struct fuse_connection *c = device_slot_conns[i];
    if (!c)
      continue;
    if (!spinlock_try_acquire(&c->lock)) {
      kprintf("[LOCKDIAG] FUSE slot=%u lock=BUSY\n", i);
      continue;
    }
    uint32_t unsent = 0, inflight = 0, done = 0;
    uint32_t first_op = 0;
    uint64_t first_uniq = 0;
    int first_err = 0;
    bool first_sent = false, first_done = false;
    for (struct fuse_request *r = c->requests; r; r = r->next) {
      if (!first_uniq) {
        first_op = r->opcode;
        first_uniq = r->unique;
        first_err = r->error;
        first_sent = r->sent;
        first_done = r->done;
      }
      if (r->done) done++;
      else if (r->sent) inflight++;
      else unsent++;
    }
    kprintf("[LOCKDIAG] FUSE slot=%u refs=%u dev_refs=%u mounted=%d init=%d disc=%d queued=%u (unsent=%u inflight=%u done=%u) readers=%p changed=%p",
            i, c->refs, c->dev_refs, (int)c->mounted, (int)c->initialized, (int)c->disconnected,
            c->queued, unsent, inflight, done, c->readers.head, c->changed.head);
    if (first_uniq) {
      kprintf(" first={op=%u uniq=%llu sent=%d done=%d err=%d}",
              first_op, (unsigned long long)first_uniq, (int)first_sent, (int)first_done, first_err);
    }
    kprintf("\n");
    spinlock_release(&c->lock);
  }
  spinlock_release(&device_slots_lock);
}

void fuse_init(void) {
  vfs_node_t *node = kmalloc(sizeof(*node));
  if (!node) return;
  vfs_node_init(node); strcpy(node->name, "fuse");
  node->flags = FS_CHARDEV | FS_PERSISTENT; node->mask = 0666;
  node->inode = (10u << 8) | 229u; node->open_instance = device_open;
  devfs_register_node("fuse", node);
}
