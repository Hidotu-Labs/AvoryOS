#include "sys_fd_internal.h"

/* Linux open_how v0. Restrict the complete walk, including absolute
 * symlink targets and fd-relative '..', instead of checking path spelling. */
uint64_t sys_mount_setattr(uint64_t dirfd, uint64_t path_ptr, uint64_t flags,
                                  uint64_t attr_ptr, uint64_t size, uint64_t a5) {
  (void)a5;
  struct thread *task=sched_get_current();
  bool ns_ok = vfs_namespace_active() && capability_mount_ns_admin(task);
  if(!ns_ok && !capability_has_init_ns(task,CAP_SYS_ADMIN))return (uint64_t)-1;
  if(flags&~(0x100ULL|0x1000ULL|0x8000ULL))return (uint64_t)-22;
  struct {uint64_t set,clear,propagation,userns_fd;} attr;
  if(size<sizeof(attr))return (uint64_t)-22;
  if(size>4096)return (uint64_t)-7;
  if(!is_user_range((void*)attr_ptr,size)||copy_from_user(&attr,(void*)attr_ptr,sizeof(attr)))return (uint64_t)-14;
  for(uint64_t i=sizeof(attr);i<size;i++){unsigned char extra;if(copy_from_user(&extra,(void*)(attr_ptr+i),1))return (uint64_t)-14;if(extra)return (uint64_t)-7;}
  if((attr.set|attr.clear)&~15ULL)return (uint64_t)-95;
  if(attr.propagation&&attr.propagation!=(1<<18)&&attr.propagation!=(1<<19))return (uint64_t)-95;
  char path[512];if(!is_user_range((void*)path_ptr,1))return (uint64_t)-14;
  long len=strncpy_from_user(path,(void*)path_ptr,sizeof(path));if(len<0)return (uint64_t)-14;if((uint64_t)len>=sizeof(path))return (uint64_t)-36;
  if(!len&&!(flags&0x1000))return (uint64_t)-2;
  vfs_node_t *base=(int)dirfd==AT_FDCWD?(task->cwd_node?task->cwd_node:fs_root):fd_pin_node(task,dirfd,NULL,NULL);
  if(!base)return (uint64_t)-9;
  vfs_node_t *point;
  if(!len){point=base;vfs_open(point);}
  else point=(flags&0x100)?vfs_resolve_symlink_node(base,path):vfs_resolve_path_at(base,path);
  if((int)dirfd!=AT_FDCWD)vfs_close(base);
  if(!point)return (uint64_t)-2;
  /* Initial namespace: mount attributes live on the mount root's backing
   * node (systemd marks its credential tmpfs read-only this way). */
  if(!vfs_namespace_active()){
    if(!capability_has_init_ns(task,CAP_SYS_ADMIN)){vfs_close(point);return (uint64_t)-1;}
    int r=-22;
    vfs_node_t *backing=vfs_backing_node(point);
    if(backing&&backing!=vfs_backing_node(fs_root)&&vfs_is_mount_root(point)){
      backing->filesystem_mount_flags=(backing->filesystem_mount_flags&~attr.clear)|attr.set;
      r=0;
    }
    vfs_close(point);return (uint64_t)r;
  }
  int result=vfs_namespace_setattr(point,attr.set,attr.clear,(flags&0x8000)!=0);
  vfs_close(point);return (uint64_t)result;
}

uint64_t sys_openat2(uint64_t dirfd, uint64_t path_ptr, uint64_t how_ptr,
                            uint64_t size, uint64_t a4, uint64_t a5) {
  (void)a4; (void)a5;
  struct { uint64_t flags, mode, resolve; } how;
  if (size < sizeof(how)) return (uint64_t)-22;
  if (size > 4096) return (uint64_t)-7;
  if (!is_user_range((void *)how_ptr, size) || copy_from_user(&how, (void *)how_ptr, sizeof(how))) return (uint64_t)-14;
  for (uint64_t i = sizeof(how); i < size; i++) {
    unsigned char extra;
    if (copy_from_user(&extra, (void *)(how_ptr+i), 1)) return (uint64_t)-14;
    if (extra) return (uint64_t)-7;
  }
  if ((how.resolve & ~0x3fULL) || ((how.resolve & 0x18) == 0x18)) return (uint64_t)-22;
  if (how.resolve & 0x20) return (uint64_t)-11; /* RESOLVE_CACHED: caller can retry. */
  if (how.flags & ~0x7fffffULL) return (uint64_t)-22;
  if ((how.flags & O_ACCMODE) == O_ACCMODE || (how.mode & ~07777ULL)) return (uint64_t)-22;
  if (how.mode && !(how.flags & (O_CREAT | __O_TMPFILE))) return (uint64_t)-22;
  if ((how.flags & O_PATH) && (how.flags & ~(uint64_t)(O_PATH | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW))) return (uint64_t)-22;
  char path[512];
  if (!is_user_range((void *)path_ptr, 1)) return (uint64_t)-14;
  long n = strncpy_from_user(path, (void *)path_ptr, sizeof(path));
  if (n < 0) return (uint64_t)-14;
  if ((uint64_t)n >= sizeof(path)) return (uint64_t)-36;
  struct thread *task = sched_get_current();
  if (!task) return (uint64_t)-1;
  if (!how.resolve) return sys_open_path((int)dirfd, path, how.flags, how.mode);
  vfs_node_t *anchor = NULL;
  if (how.resolve & 0x18) {
    vfs_node_t *base = (int)dirfd == AT_FDCWD ? (task->cwd_node ? task->cwd_node : fs_root) : fd_pin_node(task, dirfd, NULL, NULL);
    if (!base) return (uint64_t)-9;
    if ((base->flags & FS_TYPE_MASK) != FS_DIRECTORY) { if ((int)dirfd != AT_FDCWD) vfs_close(base); return (uint64_t)-20; }
    anchor = vfs_namespace_root_view(base);
    if ((int)dirfd != AT_FDCWD) vfs_close(base);
    if (!anchor) return (uint64_t)-12;
  }
  struct mount_namespace *temporary = vfs_namespace_lookup_copy(task);
  if (!temporary) { if (anchor) vfs_close(anchor); return (uint64_t)-12; }
  spinlock_acquire(&task->namespace_lock);
  struct mount_namespace *saved_ns = task->mount_ns;
  vfs_node_t *saved_root = task->fs_root_node;
  uint64_t saved_policy = task->namei_resolve_flags;
  int saved_error = task->namei_error;
  vfs_node_t *saved_path_root = task->namei_path_root;
  task->namei_path_root = vfs_task_root();
  task->mount_ns = temporary;
  task->fs_root_node = anchor ? anchor : vfs_task_root();
  task->namei_resolve_flags = how.resolve;
  task->namei_error = 0;
  spinlock_release(&task->namespace_lock);
  int64_t result = (int64_t)sys_open_path((int)dirfd, path, how.flags, how.mode);
  if (result < 0 && task->namei_error) result = task->namei_error;
  spinlock_acquire(&task->namespace_lock);
  task->mount_ns = saved_ns;
  task->fs_root_node = saved_root;
  task->namei_resolve_flags = saved_policy;
  task->namei_error = saved_error;
  task->namei_path_root = saved_path_root;
  spinlock_release(&task->namespace_lock);
  vfs_namespace_put(temporary);
  if (anchor) vfs_close(anchor);
  return (uint64_t)result;
}

uint64_t sys_openat(uint64_t dirfd, uint64_t path_ptr, uint64_t flags,
                           uint64_t mode, uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  int ret = (int)sys_open_path((int)dirfd, (const char *)path_ptr, flags, mode);
#if SYSCALL_LOG
  {
    char kpath[512];
    if (open_copy_path((const char *)path_ptr, kpath, sizeof(kpath)) == 0)
      open_log_result(kpath, (int64_t)ret);
    else
      open_log_result("<fault>", (int64_t)ret);
  }
#endif
  if (ret < 0) {
    struct thread *t = sched_get_current();
    if (t) {
      if (path_ptr && is_user_range((const void *)path_ptr, 1)) {
        long n = strncpy_from_user(t->last_error_path,
                                   (const char *)path_ptr,
                                   (long)sizeof(t->last_error_path));
        if (n < 0) {
          t->last_error_path[0] = '\0';
        } else if ((size_t)n >= sizeof(t->last_error_path)) {
          t->last_error_path[sizeof(t->last_error_path) - 1] = '\0';
        } else {
          t->last_error_path[n] = '\0';
        }
      }
    }
  }
  return (uint64_t)(int64_t)ret;
}

uint64_t sys_open(uint64_t path_ptr, uint64_t flags, uint64_t mode,
                         uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  return sys_openat(AT_FDCWD, path_ptr, flags, mode, 0, 0);
}

/* Legacy x86-64 creat(path, mode) is open with these exact flags. */
uint64_t sys_creat(uint64_t path, uint64_t mode, uint64_t a2,
                          uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  return sys_openat(AT_FDCWD, path, O_WRONLY | O_CREAT | O_TRUNC, mode, 0, 0);
}

// ---------------------------------------------------------------------------
// close
// ---------------------------------------------------------------------------

uint64_t sys_close(uint64_t fd, uint64_t a1, uint64_t a2, uint64_t a3,
                          uint64_t a4, uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  struct thread *t = sched_get_current();
  if (!t || !t->files || fd >= MAX_FDS)
    return (uint64_t)-9;

  spinlock_acquire(&t->files->lock);
  if (fd >= t->files->capacity) {
    spinlock_release(&t->files->lock);
    return (uint64_t)-9;
  }
  vfs_node_t *node = t->files->fds[fd];
  if (!fd_is_valid_node(node)) {
    spinlock_release(&t->files->lock);
    return (uint64_t)-9;
  }
  t->files->fds[fd] = NULL;
  t->files->fd_offsets[fd] = 0;
  t->files->fd_flags[fd] = 0;
  fd_path_clear(t, (int)fd);
  if (fd < t->files->next_fd)
    t->files->next_fd = (uint32_t)fd;
  spinlock_release(&t->files->lock);
  vfs_close(node);
  return 0;
}

/* Linux close_range(2).  VTE uses this while preparing its shell child. */
#define CLOSE_RANGE_UNSHARE (1U << 1)
#define CLOSE_RANGE_CLOEXEC (1U << 2)
uint64_t sys_close_range(uint64_t first, uint64_t last, uint64_t flags,
                                uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  if (first > last || (flags & ~(CLOSE_RANGE_UNSHARE | CLOSE_RANGE_CLOEXEC)))
    return (uint64_t)-22;

  struct thread *t = sched_get_current();
  if (!t || !t->files)
    return (uint64_t)-9;
  klog_debugf("[CLOSE_RANGE] tid=%llu first=%llu last=%llu flags=0x%llx\n",
              (unsigned long long)t->tid, (unsigned long long)first,
              (unsigned long long)last, (unsigned long long)flags);
  if (flags & CLOSE_RANGE_UNSHARE) {
    if (!sched_unshare_files(t))
      return (uint64_t)-12;
  }

  if (first >= MAX_FDS)
    return 0;
  if (last >= MAX_FDS)
    last = MAX_FDS - 1;

  if (flags & CLOSE_RANGE_CLOEXEC) {
    spinlock_acquire(&t->files->lock);
    uint64_t cap = t->files->capacity;
    uint64_t end = last < cap ? last : (cap ? cap - 1 : 0);
    if (first < cap) {
      for (uint64_t fd = first; fd <= end; fd++) {
        if (t->files->fds[fd] && t->files->fds[fd] != FD_RESERVED)
          t->files->fd_flags[fd] |= FD_FLAGS_CLOEXEC_BIT;
      }
    }
    spinlock_release(&t->files->lock);
    return 0;
  }

  vfs_node_t *to_close[64];
  uint64_t fd = first;
  for (;;) {
    uint32_t batch = 0;
    spinlock_acquire(&t->files->lock);
    uint32_t limit = t->files->max_fd;
    if (limit > t->files->capacity)
      limit = t->files->capacity;
    uint64_t end = last < (uint64_t)limit ? last + 1 : (uint64_t)limit;
    while (fd < end && batch < 64) {
      vfs_node_t *node = t->files->fds[fd];
      if (node && node != FD_RESERVED) {
        t->files->fds[fd] = NULL;
        t->files->fd_offsets[fd] = 0;
        t->files->fd_flags[fd] = 0;
        fd_path_clear(t, (int)fd);
        if (fd < t->files->next_fd)
          t->files->next_fd = (uint32_t)fd;
        to_close[batch++] = node;
      }
      fd++;
    }
    bool done = (fd >= end);
    spinlock_release(&t->files->lock);

    for (uint32_t i = 0; i < batch; i++)
      vfs_close(to_close[i]);
    if (done)
      break;
  }
  return 0;
}

// ---------------------------------------------------------------------------
// dup / dup2
// ---------------------------------------------------------------------------

/* Reserve the destination and pin the source in the same critical section.
 * A CLONE_FILES sibling may otherwise close the source between validation and
 * copying it, leaving a successful dup with a NULL destination (Firefox's
 * FileDescriptor constructor can assert when F_DUPFD_CLOEXEC sees EBADF).
 * VFS callbacks and final closes run outside the file-table lock. */
int64_t fd_duplicate(struct thread *t, uint64_t oldfd,
                            uint64_t target, bool fixed, bool cloexec) {
  if (!t || !t->files || oldfd >= MAX_FDS)
    return -9;
  spinlock_acquire(&t->files->lock);
  if (oldfd >= t->files->capacity) {
    spinlock_release(&t->files->lock);
    return -9;
  }
  vfs_node_t *node = t->files->fds[oldfd];
  if (!fd_is_valid_node(node)) {
    spinlock_release(&t->files->lock);
    return -9;
  }
  if (target >= MAX_FDS) {
    spinlock_release(&t->files->lock);
    return fixed ? -9 : -22;
  }
  if (fixed && oldfd == target) {
    spinlock_release(&t->files->lock);
    return (int64_t)target;
  }
  if (fixed && target >= t->files->capacity) {
    if (!fd_table_expand_locked(t->files, (uint32_t)target)) {
      spinlock_release(&t->files->lock);
      return -24; // EMFILE
    }
  }
  if (fixed && t->files->fds[target] == FD_RESERVED) {
    spinlock_release(&t->files->lock);
    return -16; // EBUSY: another open/dup is installing this descriptor
  }
  if (!fixed) {
    int free_fd = fd_find_free_locked(t, (int)target);
    if (free_fd < 0) {
      spinlock_release(&t->files->lock);
      return -24;
    }
    target = (uint32_t)free_fd;
  }

  vfs_node_t *previous = t->files->fds[target];
  vfs_node_ref(node); // temporary pin until the destination owns its reference
  fd_description_set_locked(t, (int)target,
                            fd_description_id_locked(t, (int)oldfd));
  t->files->fds[target] = FD_RESERVED;
  t->files->fd_offsets[target] = fd_offset_get_locked(t, oldfd);
  t->files->fd_flags[target] = t->files->fd_flags[oldfd] & ~(uint64_t)FD_FLAGS_CLOEXEC_BIT;
  if (cloexec)
    t->files->fd_flags[target] |= FD_FLAGS_CLOEXEC_BIT;
  fd_path_dup(t, (int)target, (int)oldfd);
  if (target == t->files->next_fd)
    t->files->next_fd++;
  fd_table_note_fd_locked(t->files, target);
  spinlock_release(&t->files->lock);

  vfs_open(node);
  spinlock_acquire(&t->files->lock);
  t->files->fds[target] = node;
  spinlock_release(&t->files->lock);
  vfs_close(node); // release temporary pin
  if (previous)
    vfs_close(previous);
  return (int64_t)target;
}

uint64_t sys_dup(uint64_t oldfd, uint64_t a1, uint64_t a2, uint64_t a3,
                        uint64_t a4, uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  return (uint64_t)fd_duplicate(sched_get_current(), oldfd, 0, false, false);
}

uint64_t sys_dup2(uint64_t oldfd, uint64_t newfd, uint64_t a2,
                         uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  return (uint64_t)fd_duplicate(sched_get_current(), oldfd, newfd, true, false);
}

uint64_t sys_dup3(uint64_t oldfd, uint64_t newfd, uint64_t flags,
                         uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  if ((flags & ~(uint64_t)O_CLOEXEC) || oldfd == newfd)
    return (uint64_t)-22;
  return (uint64_t)fd_duplicate(sched_get_current(), oldfd, newfd, true,
                                 (flags & O_CLOEXEC) != 0);
}

// ---------------------------------------------------------------------------
// read / write helpers
// ---------------------------------------------------------------------------

/* Raw block-device nodes have a separate transfer interface. */
static uint32_t fd_vfs_read(vfs_node_t *node, uint64_t offset, uint32_t size,
                            uint8_t *buf) {
  uint32_t done;
  if (block_node_rw64(node, offset, size, buf, false, &done))
    return done;
  return vfs_read(node, offset, size, buf);
}

static uint32_t fd_vfs_write(vfs_node_t *node, uint64_t offset, uint32_t size,
                             uint8_t *buf) {
  uint32_t done;
  if (block_node_rw64(node, offset, size, buf, true, &done))
    return done;
  return vfs_write(node, offset, size, buf);
}
/* Keep per-syscall scratch memory bounded. Larger read/write requests are
 * already transferred in a loop, so 64 KiB limits peak kernel heap use without
 * changing the userspace-visible request size. */
#define FD_BOUNCE_HEAP_MAX  (64U * 1024U)

/* Reads through a kernel buffer, for nodes that cannot copy to user memory.
 * Not inlined: page cache reads go deep and must not carry the 4 KB. */
static __attribute__((noinline)) int64_t
fd_read_bounce(vfs_node_t *node, uint64_t offset, size_t count,
               uint8_t *user_buf) {
  bool packet_pipe = pipe_is_packet(node);
  if (packet_pipe && count > PIPE_PACKET_SIZE)
    count = PIPE_PACKET_SIZE;
  uint8_t stack_buf[FD_BOUNCE_STACK_MAX];
  size_t cap = count <= FD_BOUNCE_STACK_MAX ? count
             : (count <= FD_BOUNCE_HEAP_MAX ? count : FD_BOUNCE_HEAP_MAX);
  uint8_t *kbuf = cap <= FD_BOUNCE_STACK_MAX ? stack_buf : (uint8_t *)kmalloc_fallback(cap);
  if (!kbuf) {
    if (packet_pipe)
      return -12; // A smaller bounce buffer would discard part of the packet.
    kbuf = stack_buf;
    cap = FD_BOUNCE_STACK_MAX;
  }

  size_t total = 0;
  int64_t err = 0;
  while (total < count) {
    size_t chunk = count - total;
    if (chunk > cap)
      chunk = cap;
    int32_t got = (int32_t)fd_vfs_read(node, offset + total, (uint32_t)chunk, kbuf);
    if (got < 0) {
      err = got;
      break;
    }
    if (got == 0)
      break;
    if (copy_to_user(user_buf + total, kbuf, (size_t)got) != 0) {
      err = -14;
      break;
    }
    total += (size_t)got;
    if (packet_pipe || (size_t)got < chunk)
      break;
  }

  if (kbuf != stack_buf)
    kfree(kbuf);
  return total > 0 ? (int64_t)total : err;
}

int64_t fd_read_to_user(vfs_node_t *node, uint64_t offset, size_t count,
                               uint8_t *user_buf) {
  if (count == 0)
    return 0;
  if (asc_vfs_node_is_linux_file(node)) {
    uint32_t chunk = count > 0x7ffff000U ? 0x7ffff000U : (uint32_t)count;
    return (int32_t)fd_vfs_read(node, offset, chunk, user_buf);
  }
  if ((node->flags & (FS_TYPE_MASK | FS_PAGE_CACHE)) ==
          (FS_FILE | FS_PAGE_CACHE) &&
      !node->io64 && (!node->view_backing || !vfs_backing_node(node)->io64) &&
      offset < (uint64_t)UINT32_MAX) {
    uint64_t max_chunk = (uint64_t)UINT32_MAX - offset;
    uint32_t chunk = count > 0x7ffff000U ? 0x7ffff000U : (uint32_t)count;
    if (chunk > max_chunk)
      chunk = (uint32_t)max_chunk;
    return (int32_t)vfs_read(node, offset, chunk, user_buf);
  }
  if (offset < UINT32_MAX && tmpfs_user_io(node, false)) {
    uint64_t room = (uint64_t)UINT32_MAX - offset;
    uint32_t chunk = count > 0x7ffff000U ? 0x7ffff000U : (uint32_t)count;
    return (int32_t)vfs_read(node, offset, chunk > room ? (uint32_t)room : chunk,
                             user_buf);
  }
  return fd_read_bounce(node, offset, count, user_buf);
}

int64_t fd_write_from_user_node(vfs_node_t *node, uint64_t offset,
                                       size_t count, const uint8_t *user_buf,
                                       bool append, uint64_t *end_offset_out) {
  if (count == 0)
    return 0;
  if (asc_vfs_node_is_linux_file(node)) {
    uint32_t chunk = count > 0x7ffff000U ? 0x7ffff000U : (uint32_t)count;
    int32_t wrote = (int32_t)fd_vfs_write(node, offset, chunk, (uint8_t *)user_buf);
    if (end_offset_out)
      *end_offset_out = 0;
    return wrote;
  }
  if (count <= 0x7ffff000U && offset <= UINT32_MAX - count &&
      (!append || node->length <= UINT32_MAX - count) &&
      tmpfs_user_io(node, true)) {
    uint64_t end_off = 0;
    int32_t wrote = append
        ? (int32_t)vfs_append(node, (uint32_t)count, (uint8_t *)user_buf, &end_off)
        : (int32_t)vfs_write(node, offset, (uint32_t)count, (uint8_t *)user_buf);
    if (end_offset_out)
      *end_offset_out = end_off;
    return wrote;
  }
  uint8_t stack_buf[FD_BOUNCE_STACK_MAX];
  size_t cap = count <= FD_BOUNCE_STACK_MAX ? count
             : (count <= FD_BOUNCE_HEAP_MAX ? count : FD_BOUNCE_HEAP_MAX);
  bool packet_pipe = pipe_is_packet(node);
  if (packet_pipe && cap > PIPE_PACKET_SIZE)
    cap = PIPE_PACKET_SIZE;
  uint8_t *kbuf = cap <= FD_BOUNCE_STACK_MAX ? stack_buf : (uint8_t *)kmalloc_fallback(cap);
  if (!kbuf) {
    if (packet_pipe)
      return -12; // Keep the original packet boundaries under memory pressure.
    kbuf = stack_buf;
    cap = FD_BOUNCE_STACK_MAX;
  }

  size_t total = 0;
  int64_t err = 0;
  uint64_t end_off = 0;
  while (total < count) {
    size_t chunk = count - total;
    if (chunk > cap)
      chunk = cap;
    if (copy_from_user(kbuf, user_buf + total, chunk) != 0) {
      err = -14;
      break;
    }
    int32_t wrote = append
        ? (int32_t)vfs_append(node, (uint32_t)chunk, kbuf, &end_off)
        : (int32_t)fd_vfs_write(node, offset + total, (uint32_t)chunk, kbuf);
    if (wrote < 0) {
      err = wrote;
      break;
    }
    if (wrote == 0)
      break;
    total += (size_t)wrote;
    if ((size_t)wrote < chunk)
      break;
  }

  if (end_offset_out)
    *end_offset_out = end_off;
  if (kbuf != stack_buf)
    kfree(kbuf);
  return total > 0 ? (int64_t)total : err;
}

int64_t fd_write(int fd, const void *buf, size_t count) {
  struct thread *t = sched_get_current();
  if (!t || fd < 0 || fd >= MAX_FDS)
    return -9;

  uint64_t offset = 0;
  uint64_t flags = 0;
  struct fd_ref ref = fd_get_node(t, (uint64_t)fd, &offset, &flags);
  vfs_node_t *node = ref.node;
  if (!node) {
#if SYSCALL_LOG
    static uint32_t missing_write_fd_logs;
    if (__atomic_add_fetch(&missing_write_fd_logs, 1, __ATOMIC_RELAXED) <= 8)
      kprintf("[FD-WRITE] missing fd=%d tid=%u tgid=%u\n", fd, t->tid, t->tgid);
#endif
    return -9;
  }

  if (count == 0) {
    int64_t res = 0;
    if (node->write == socket_vfs_write) {
      uint8_t dummy = 0;
      t->current_io_flags = (uint32_t)flags | IO_FLAGS_VALID;
      res = (int32_t)socket_vfs_write(node, 0, 0, &dummy);
      t->current_io_flags = 0;
    }
    fd_put_node(ref);
    return res;
  }

  bool append = (flags & O_APPEND) &&
                (node->flags & FS_TYPE_MASK) == FS_FILE;
  bool positioned = (node->flags & FS_TYPE_MASK) == FS_FILE;
  if (positioned) {
    while (__atomic_exchange_n(&node->write_pos_lock, 1, __ATOMIC_ACQUIRE))
      sched_yield();
    if (!append)
      offset = fd_offset_get(t, (uint64_t)fd);
  }
  uint64_t end_offset = 0;
  t->current_io_flags = (uint32_t)flags | IO_FLAGS_VALID;
  bool from_user = is_user_range(buf, count);
  int32_t bytes_written = from_user
      ? (int32_t)fd_write_from_user_node(node, offset, count, (const uint8_t *)buf,
                                         append, &end_offset)
      : (append
          ? (int32_t)vfs_append(node, count, (uint8_t *)buf, &end_offset)
          : (int32_t)fd_vfs_write(node, offset, count, (uint8_t *)buf));
  t->current_io_flags = 0;
  if (bytes_written == -9) {
    static uint32_t bad_write_node_logs;
    if (__atomic_add_fetch(&bad_write_node_logs, 1, __ATOMIC_RELAXED) <= 8)
      kprintf("[FD-WRITE] backend EBADF fd=%d tid=%u tgid=%u node=%p "
            "magic=%x inode=%u type=%x refs=%u write=%p name='%s'\n",
            fd, t->tid, t->tgid, node, node->magic, node->inode,
            node->flags & FS_TYPE_MASK,
            __atomic_load_n(&node->refcount, __ATOMIC_RELAXED),
            node->write, node->name);
  }
  if (bytes_written > 0) {
    if (append)
      fd_set_offset(t, (uint64_t)fd, node, end_offset);
    else
      fd_advance_offset(t, (uint64_t)fd, node, (uint32_t)bytes_written);
  }
  if (positioned)
    __atomic_store_n(&node->write_pos_lock, 0, __ATOMIC_RELEASE);
  fd_put_node(ref);

  /* A non-empty write MUST NEVER return 0.
   * Standard C runtimes (glibc, musl, Qt, etc.) treat a 0-byte return as a
   * partial write of 0 bytes and immediately retry in an infinite spin loop,
   * driving 100% CPU. If the underlying device or pipe cannot accept bytes
   * and didn't block, return -EAGAIN if non-blocking or -ENOSPC / -EIO. */
  if (bytes_written == 0 && count > 0) {
    if (flags & (O_NONBLOCK | 0x800))
      return -11; // EAGAIN
    return -28;   // ENOSPC
  }

  return (int64_t)bytes_written;
}
