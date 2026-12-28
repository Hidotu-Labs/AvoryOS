/* LinuxKPI file/fd bridge.
 *
 * Presents Linux `struct file` objects backed by native vfs_node descriptors
 * (kernel/src/linuxkpi/native_vfs.c).  fd numbers are native descriptors, so
 * a file created here behaves like any other AVoryOS fd to read/write/close/
 * dup/mmap/poll.
 *
 * Lifetime rules:
 *   - `struct file::f_count` is the only owner.  anon_inode_getfile() returns
 *     with f_count == 1; fd_install() transfers that reference to the fd;
 *     close/fget/fput adjust it; f_op->release() runs at zero.
 *   - f_asc_node is the file's private native owner node and lasts until
 *     f_count reaches zero. Each fd_install gets its own preallocated VFS
 *     wrapper; its last close drops the transferred file reference. Closing
 *     an export must not detach the owner node of a still-live dma-buf.
 *   - Pseudo-fs objects (inode/dentry) are Avory shims; the dentry's
 *     d_op->d_release runs once when the file is released, which is how
 *     dma-buf gets its dmabuf_release callback. */

#include "file_internal.h"

/* ── struct file lifetime ───────────────────────────────────────────────── */

static void kpi_inode_free(struct inode *inode);

static struct file *kpi_file_alloc(const char *name,
                                   const struct file_operations *fops,
                                   void *priv, int flags) {
  struct file *file;
  void *node;

  file = kzalloc(sizeof(*file), GFP_KERNEL);
  node = asc_vfs_anon_node();
  if (!file || !node) {
    kfree(file);
    if (node)
      asc_vfs_node_unref(node);
    return NULL;
  }

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 18, 0)
  file_ref_init(&file->f_ref, 1);
#else
  atomic_set(&file->f_count, 1);
#endif
  file->f_op = fops;
  file->private_data = priv;
  file->f_flags = flags;
  file->f_mode = FMODE_READ | FMODE_WRITE;
  file->f_asc_node = node;

  asc_vfs_node_set_device(node, file);
  asc_vfs_node_set_nonblocking(node, flags & O_NONBLOCK);
  asc_vfs_node_set_name(node, name ? name : "anon");

  /* One native poll wait queue per file; detachable subscriptions connect
   * Linux wait heads to this queue and each exported node's epoll watchers. */
  file->f_poll_wq = asc_vfs_poll_wq_alloc();
  if (file->f_poll_wq)
    asc_vfs_node_set_wait_queue(node, file->f_poll_wq);
  return file;
}

static void kpi_file_free(struct file *file) {
  struct dentry *dentry = file->f_path.dentry;
  struct inode *inode = file->f_inode;

  linuxkpi_poll_detach(&file->f_poll_links, NULL);

  if (file->f_op && file->f_op->release)
    file->f_op->release(inode, file);

  /* The private owner survives descriptor exports and is released only
   * when the Linux file itself reaches its last reference. */
  if (file->f_asc_node) {
    asc_vfs_node_release_kernel(file->f_asc_node);
    file->f_asc_node = NULL;
  }

  asc_vfs_poll_wq_free(file->f_poll_wq);
  file->f_poll_wq = NULL;

  if (dentry) {
    if (dentry->d_op && dentry->d_op->d_release)
      dentry->d_op->d_release(dentry);
    kfree(dentry);
  }
  if (inode) {
    if (atomic_dec_and_test(&inode->i_count))
      kpi_inode_free(inode);
  }
  kfree(file);
}

struct file *get_file(struct file *file) {
  if (file)
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 18, 0)
    file_ref_inc(&file->f_ref);
#else
    atomic_inc(&file->f_count);
#endif
  return file;
}

void fput(struct file *file) {
  if (!file)
    return;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 18, 0)
  if (file_ref_put(&file->f_ref))
#else
  if (atomic_dec_and_test(&file->f_count))
#endif
    kpi_file_free(file);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 18, 0)
/* Linux v6.18 fs/file.c reference-count slow path. Use the stock file_ref.h
 * protocol, including its terminal and saturation zones; freeing remains
 * native and occurs only after a successful final-reference transition. */
bool __file_ref_put(file_ref_t *ref, unsigned long cnt) {
  if (likely(cnt == FILE_REF_NOREF)) {
    if (!atomic_long_try_cmpxchg_release(&ref->refcnt, &cnt, FILE_REF_DEAD))
      return false;
    smp_acquire__after_ctrl_dep();
    return true;
  }
  if (WARN_ONCE(cnt >= FILE_REF_RELEASED, "imbalanced file reference put")) {
    atomic_long_set(&ref->refcnt, FILE_REF_DEAD);
    return false;
  }
  if (cnt > FILE_REF_MAXREF)
    atomic_long_set(&ref->refcnt, FILE_REF_SATURATED);
  return false;
}
#endif

void fput_many(struct file *file, unsigned int refs) {
  while (refs--)
    fput(file);
}

/* ── fd table ───────────────────────────────────────────────────────────── */

int get_unused_fd_flags(unsigned int flags) {
  return asc_vfs_file_fd_alloc(flags);
}

void put_unused_fd(unsigned int fd) { asc_vfs_fd_release_reserved((int)fd); }

void fd_install(unsigned int fd, struct file *file) {
  if (!file)
    return;
  /* Upstream dma_buf_getfile() records the allocation in inode->i_size.
   * Native fstat/lseek use the VFS node instead; leaving its length zero
   * makes Mesa's KMS importer request mmap(..., 0, ...) and reject the
   * DRI3 pixmap even though the AMD buffer itself is valid. */
  if (file->f_inode)
    asc_vfs_node_set_size(file->f_asc_node, file->f_inode->i_size);
  asc_vfs_file_fd_install((int)fd, file->f_asc_node);
}

struct file *fget(unsigned int fd) {
  void *node = asc_vfs_fd_get_node((int)fd);
  struct file *file;

  if (!node)
    return NULL;
  /* Native DRM nodes carry a native drm_file in ->device, not struct file. */
  file = asc_vfs_node_is_linux_file(node) ? asc_vfs_node_device(node) : NULL;
  if (file)
    get_file(file);
  asc_vfs_node_unref(node);
  return file;
}

struct file *fget_raw(unsigned int fd) { return fget(fd); }

struct fd fdget(unsigned int fd) {
  struct fd f = {.file = fget(fd), .flags = 0};

  if (f.file)
    f.flags = FDPUT_FPUT;
  return f;
}

void fdput(struct fd fd) {
  if ((fd.flags & FDPUT_FPUT) && fd.file)
    fput(fd.file);
}

int close_fd(unsigned int fd) {
  return asc_vfs_fd_close((int)fd);
}

/* For 32-bit callers whose structs match the 64-bit layout (mirrors upstream
 * compat_ptr_ioctl; the pointer is already zero-extended). */
long compat_ptr_ioctl(struct file *file, unsigned int cmd, unsigned long arg) {
  if (!file->f_op || !file->f_op->unlocked_ioctl)
    return -ENOIOCTLCMD;
  return file->f_op->unlocked_ioctl(file, cmd, arg);
}

/* ── anon inodes ────────────────────────────────────────────────────────── */

struct file *anon_inode_getfile(const char *name,
                                const struct file_operations *fops, void *priv,
                                int flags) {
  return kpi_file_alloc(name, fops, priv, flags);
}

int anon_inode_getfd(const char *name, const struct file_operations *fops,
                     void *priv, int flags) {
  struct file *file = anon_inode_getfile(name, fops, priv, flags);
  int fd;

  if (!file)
    return -ENOMEM;

  fd = get_unused_fd_flags(flags);
  if (fd < 0) {
    fput(file);
    return fd;
  }

  fd_install(fd, file);
  return fd;
}

/* ── pseudo filesystem shim (dma-buf, DRM) ──────────────────────────────── */

/* init_pseudo() records the fs_context's dentry operations here; kern_mount()
 * copies them into the superblock it returns.  The callback runs synchronously
 * inside kern_mount(), so one snapshot slot is enough. */
static struct pseudo_fs_context *kpi_pseudo_ctx;

struct pseudo_fs_context *init_pseudo(struct fs_context *fc,
                                      unsigned long magic) {
  static struct pseudo_fs_context ctx;

  ctx.magic = magic;
  ctx.dops = NULL;
  fc->fs_type_magic = magic;
  kpi_pseudo_ctx = &ctx;
  return &ctx;
}

struct vfsmount *kern_mount(struct file_system_type *type) {
  struct super_block *sb;
  struct vfsmount *mnt;
  struct fs_context fc = {0};
  int ret;

  sb = kzalloc(sizeof(*sb), GFP_KERNEL);
  mnt = kzalloc(sizeof(*mnt), GFP_KERNEL);
  if (!sb || !mnt) {
    kfree(sb);
    kfree(mnt);
    return ERR_PTR(-ENOMEM);
  }

  kpi_pseudo_ctx = NULL;
  if (type && type->init_fs_context) {
    ret = type->init_fs_context(&fc);
    if (ret) {
      kfree(sb);
      kfree(mnt);
      return ERR_PTR(ret);
    }
  }

  sb->s_magic = fc.fs_type_magic;
  sb->s_type = type;
  sb->s_fs_info = NULL;
  sb->s_root = NULL;
  sb->s_dops = kpi_pseudo_ctx ? kpi_pseudo_ctx->dops : NULL;
  mnt->mnt_sb = sb;
  mnt->mnt_root = NULL;
  return mnt;
}

void kern_unmount(struct vfsmount *mnt) {
  if (!mnt)
    return;
  kfree(mnt->mnt_sb);
  kfree(mnt);
}

void kill_anon_super(struct super_block *sb) { (void)sb; }

/* Refcounted pinning of a kern_mount() result, as upstream fs/super.c.  The
 * first pin mounts; the last release unmounts.  Every pseudo fs user (dma-buf
 * uses kern_mount() directly; DRM uses these helpers) gets its own superblock,
 * so one filesystem's dentry ops never overwrite another's. */
int simple_pin_fs(struct file_system_type *type, struct vfsmount **mount,
                  int *count) {
  struct vfsmount *mnt;

  if (!mount || !count)
    return -EINVAL;

  if (++*count == 1) {
    mnt = kern_mount(type);
    if (IS_ERR(mnt)) {
      *count = 0;
      return (int)PTR_ERR(mnt);
    }
    *mount = mnt;
  }
  return 0;
}

void simple_release_fs(struct vfsmount **mount, int *count) {
  if (!mount || !count || *count == 0)
    return;

  if (--*count == 0) {
    kern_unmount(*mount);
    *mount = NULL;
  }
}

static void kpi_inode_free(struct inode *inode) {
  if (!inode)
    return;
  if (inode->i_mapping) {
    xa_destroy(&inode->i_mapping->i_pages);
    kfree(inode->i_mapping);
    inode->i_mapping = NULL;
  }
  kfree(inode);
}

struct inode *alloc_anon_inode(struct super_block *sb) {
  struct address_space *mapping;
  struct inode *inode = kzalloc(sizeof(*inode), GFP_KERNEL);

  mapping = kzalloc(sizeof(*mapping), GFP_KERNEL);
  if (!inode || !mapping) {
    kfree(inode);
    kfree(mapping);
    return ERR_PTR(-ENOMEM);
  }

  inode->i_sb = sb;
  atomic_set(&inode->i_count, 1);
  spin_lock_init(&inode->i_lock);
  xa_init(&mapping->i_pages);
  mapping->host = inode;
  mapping->gfp_mask = GFP_HIGHUSER | __GFP_ZERO;
  inode->i_mapping = mapping;
  return inode;
}

void iput(struct inode *inode) {
  if (!inode)
    return;
  if (atomic_dec_and_test(&inode->i_count))
    kpi_inode_free(inode);
}

struct inode *igrab(struct inode *inode) {
  if (inode)
    atomic_inc(&inode->i_count);
  return inode;
}

struct file *alloc_file_pseudo(struct inode *inode, struct vfsmount *mnt,
                               const char *name, int flags,
                               const struct file_operations *fops) {
  struct file *file;
  struct dentry *dentry;

  file = kpi_file_alloc(name, fops, NULL, flags);
  if (!file)
    return ERR_PTR(-ENOMEM);

  dentry = kzalloc(sizeof(*dentry), GFP_KERNEL);
  if (!dentry) {
    fput(file);
    return ERR_PTR(-ENOMEM);
  }
  dentry->d_name.name = (const unsigned char *)"dmabuf";
  dentry->d_name.len = 6;
  dentry->d_inode = inode;
  dentry->d_op = (inode && inode->i_sb) ? inode->i_sb->s_dops : NULL;
  atomic_set(&dentry->d_count, 1);

  file->f_inode = inode;
  /* Upstream alloc_file() links the file to the inode's address_space; the
   * dma-buf and DRM mmap paths (drm_vma_node_unmap -> unmap_mapping_range)
   * depend on it. */
  file->f_mapping = inode->i_mapping;
  file->f_path.mnt = mnt;
  file->f_path.dentry = dentry;
  return file;
}

struct dentry *dget(struct dentry *dentry) {
  if (dentry)
    atomic_inc(&dentry->d_count);
  return dentry;
}

void dput(struct dentry *dentry) {
  if (!dentry)
    return;
  if (atomic_dec_and_test(&dentry->d_count)) {
    if (dentry->d_op && dentry->d_op->d_release)
      dentry->d_op->d_release(dentry);
    kfree(dentry);
  }
}

char *dynamic_dname(char *buffer, int buflen, const char *fmt, ...) {
  va_list args;

  va_start(args, fmt);
  vsnprintf(buffer, (size_t)buflen, fmt, args);
  va_end(args);
  return buffer;
}

/* ── misc helpers used by imported code ─────────────────────────────────── */

size_t strlcpy(char *dest, const char *src, size_t size) {
  size_t len = strlen(src);

  if (size) {
    size_t n = len < size - 1 ? len : size - 1;
    memcpy(dest, src, n);
    dest[n] = '\0';
  }
  return len;
}

int seq_printf(struct seq_file *m, const char *fmt, ...) {
  va_list args;
  int ret;

  if (!m || !m->buf || m->count >= m->size)
    return -1;

  va_start(args, fmt);
  ret = vsnprintf(m->buf + m->count, m->size - m->count, fmt, args);
  va_end(args);
  if (ret > 0) {
    /* vsnprintf returns the would-be length; on truncation that can
     * exceed the space left. Clamp so count stays within the buffer
     * (vsnprintf already NUL-terminated at buf[size-1]). */
    size_t avail = m->size - m->count;
    m->count += (size_t)ret < avail ? (size_t)ret : avail - 1;
  }
  return ret;
}

int seq_puts(struct seq_file *m, const char *s) {
  if (!m || !m->buf || !s)
    return -1;
  return seq_printf(m, "%s", s);
}

int seq_putc(struct seq_file *m, char c) {
  if (!m || !m->buf || m->count + 1 >= m->size)
    return -1;
  m->buf[m->count++] = c;
  m->buf[m->count] = '\0';
  return 0;
}

int seq_write(struct seq_file *seq, const void *data, size_t len) {
  if (!seq || !seq->buf || !data || len > seq->size - seq->count)
    return -1;
  memcpy(seq->buf + seq->count, data, len);
  seq->count += len;
  return 0;
}
