#include "sys_fd_internal.h"

/* /proc/self/fd/N is a magic link on Linux: opening it reopens the referenced
 * object, rather than resolving the printable target returned by readlink.
 * Firefox uses this to create a read-only descriptor for a memfd. */
static bool parse_proc_self_fd_path(const char *path, uint64_t *fd_out) {
  static const char prefix[] = "/proc/self/fd/";
  static const char dev_prefix[] = "/dev/fd/";
  if (!path || !fd_out)
    return false;
  const char *p;
  if (strncmp(path, prefix, sizeof(prefix) - 1) == 0)
    p = path + sizeof(prefix) - 1;
  else if (strncmp(path, dev_prefix, sizeof(dev_prefix) - 1) == 0)
    p = path + sizeof(dev_prefix) - 1;
  else
    return false;
  if (*p < '0' || *p > '9')
    return false;
  uint64_t fd = 0;
  do {
    uint32_t digit = (uint32_t)(*p - '0');
    if (fd > (UINT64_MAX - digit) / 10)
      return false;
    fd = fd * 10 + digit;
    p++;
  } while (*p >= '0' && *p <= '9');
  if (*p != '\0')
    return false;

  *fd_out = fd;
  return true;
}

// ---------------------------------------------------------------------------
// open / openat
// ---------------------------------------------------------------------------

/* Copy a path argument to a kernel buffer, whether the caller passed a user
 * pointer (open/openat) or a kernel pointer (TIOCGPTPEER-style peer_path).
 * Returns 0 on success with dst NUL-terminated, -14 on fault. */
int open_copy_path(const char *path, char *dst, size_t dst_size)
{
  if (!path || !dst || dst_size == 0)
    return -14;
  if (is_user_range(path, 1)) {
    long n = strncpy_from_user(dst, path, (long)dst_size);
    if (n < 0)
      return -14;
    if ((size_t)n >= dst_size)
      dst[dst_size - 1] = '\0';
    else
      dst[n] = '\0';
    return 0;
  }
  strncpy(dst, path, dst_size - 1);
  dst[dst_size - 1] = '\0';
  return 0;
}

/* Collapse empty and dot components in the saved pathname. Wine repeatedly
 * opens "." and returns through fchdir; retaining every /./ eventually
 * overflowed the pathname even though it still named the same directory.
 * Keep "..": eliminating it lexically would change symlink semantics. */
bool fd_make_path(char *out, size_t size, const char *base,
                         const char *path) {
  if (size < 2)
    return false;
  size_t used = 1;
  out[0] = '/';
  for (int part = 0; part < 2; part++) {
    const char *p = part == 0 ? (path[0] == '/' ? NULL : base) : path;
    if (!p)
      continue;
    while (*p) {
      while (*p == '/') p++;
      const char *start = p;
      while (*p && *p != '/') p++;
      size_t len = (size_t)(p - start);
      if (!len || (len == 1 && start[0] == '.'))
        continue;
      size_t separator = used > 1 ? 1 : 0;
      if (len >= size - used - separator)
        return false;
      if (separator) out[used++] = '/';
      memcpy(out + used, start, len);
      used += len;
    }
  }
  out[used] = '\0';
  return true;
}

uint64_t sys_open_path(int dirfd, const char *path, uint64_t flags,
                            uint64_t mode) {
  if (!path)
    return (uint64_t)-14; // EFAULT

  /* Snapshot the user string once: direct output of path bytes and repeated
   * strlen/strncmp
   * pattern used to dereference the user pointer unbounded, faulting in the
   * kernel without an exception-table fixup when the string ran into an
   * unmapped page. All VFS work below uses the kernel copy. */
  char kpath[512];
  if (open_copy_path(path, kpath, sizeof(kpath)) < 0) {
#if SYSCALL_LOG
    {
      struct thread *log_t = sched_get_current();
      if (log_t && syscall_log_allowed(log_t))
        kprintf("[SYSCALL] open dirfd=%d path=\"<fault>\" flags=0x%llx\n",
              dirfd, (unsigned long long)flags);
    }
#endif
    return (uint64_t)-14;
  }
  path = kpath;

#if SYSCALL_LOG
  open_log_entry(dirfd, kpath, flags, mode);
#endif

  struct thread *t = sched_get_current();
  if (!t)
    return (uint64_t)-1;

  /* O_TMPFILE asks for an anonymous inode that is only linked into the
   * namespace later (through linkat on /proc/self/fd).  AvoryOS has neither
   * unlinked inodes nor /proc fd materialisation, and quietly accepting the
   * request would hand back a descriptor for the *directory* itself: Qt's
   * QTemporaryFile then reports an empty file name, which is what makes KIO's
   * QLocalServer::listen("") fail and every KIO worker refuse to start.
   * Answering like a pre-3.11 kernel lets those callers fall back to a named
   * temporary file, which is the behaviour they all already implement.
   *
   * __O_TMPFILE (0x400000) and O_PATH (0x200000) are different bits, so
   * O_TMPFILE is only in play when the caller also asked for write access.
   * Reading the same bits as read-only plus O_DIRECTORY is an O_PATH handle,
   * which Qt's QProcess uses for the child's working directory (open(dir,
   * O_RDONLY|O_DIRECTORY|O_PATH) followed by fchdir) - rejecting that makes
   * Konsole report "Could not start program '/bin/bash'". */
  if ((flags & O_TMPFILE) == O_TMPFILE && (flags & O_ACCMODE) != O_RDONLY)
    return (uint64_t)-95; // EOPNOTSUPP

  int fd;

  vfs_node_t *base_dir = fs_root;
  if (path[0] != '/') {
    if (dirfd == AT_FDCWD) {
      base_dir = t->cwd_node ? t->cwd_node : fs_root;
    } else {
      if (!FD_IN_RANGE(t, dirfd) || !t->files->fds[dirfd])
        return (uint64_t)-9; // EBADF
      base_dir = t->files->fds[dirfd];
      if ((base_dir->flags & FS_TYPE_MASK) != FS_DIRECTORY)
        return (uint64_t)-20; // ENOTDIR
    }
  }

  vfs_node_t *node = NULL;
  bool node_owned = false;
  const char *dev_path = NULL;
  if (strncmp(path, "/dev/", 5) == 0)
    dev_path = path + 5;
  else if (strncmp(path, "dev/", 4) == 0)
    dev_path = path + 4;

  if (dev_path && !vfs_namespace_active() && fs_root == vfs_backing_node(fs_root)) {
    if (strcmp(dev_path, "ptmx") == 0) {
      /* A mounted devpts owns its PTYs. Bypassing it creates legacy slave
       * descriptors with no matching directory entry, so openpty callers
       * such as sudo cannot stat/chown their newly allocated terminal. */
      vfs_node_t *mux = vfs_resolve_path("/dev/pts/ptmx");
      bool mounted_devpts = mux && mux->open_instance;
      if (mux)
        vfs_close(mux);
      if (mounted_devpts)
        return sys_open_path(dirfd, "/dev/pts/ptmx", flags, mode);
      int pty_index = pty_alloc_pair();
      if (pty_index < 0)
        return (uint64_t)-16; // EBUSY

      pty_pair_t *pty = pty_get_pair(pty_index);
      if (!pty)
        return (uint64_t)-16;

      node = kmalloc(sizeof(vfs_node_t));
      if (!node)
        return (uint64_t)-12; // ENOMEM
      vfs_node_init(node);
      strcpy(node->name, "ptmx");
      node->flags = FS_CHARDEV | FS_POLL_NOTIFIES;
      node->inode = (128U << 8) | (uint32_t)pty_index;
      node->mask = 0666;
      node->read = ptmx_read;
      node->write = ptmx_write;
      node->ioctl = ptmx_ioctl;
      node->poll = ptmx_poll;
      node->close = ptmx_close;
      node->mmap = ptmx_mmap;
      node->device = pty;
      node->wait_queue = pty->master_waitq;
      pty->master_node = node;
      kprintf("%s", ("[PTYMASTER] pair="));
      kprintf("%llu", (unsigned long long)((uint64_t)pty->index));
      kprintf("%s", ("\n"));
      if (flags & O_DIRECTORY) {
        pty->master_node = NULL;
        kfree(node);
        return (uint64_t)-20; // ENOTDIR: ptmx is not a directory
      }
      // The descriptor installed below owns the initial reference.
      node->refcount = 0;
      goto open_done;
    }

    if (strncmp(dev_path, "pts/", 4) == 0) {
      if (strcmp(dev_path, "pts/ptmx") == 0)
        goto device_vfs_lookup;
      const char *num_str = dev_path + 4;
      int pty_index = 0;
      while (*num_str >= '0' && *num_str <= '9') {
        pty_index = pty_index * 10 + (*num_str - '0');
        num_str++;
      }
      if (*num_str != '\0')
        return (uint64_t)-2;

      pty_pair_t *pty = pty_get_pair(pty_index);
      if (!pty || pty->devpts_instance)
        goto device_vfs_lookup;
      if (pty->locked)
        return (uint64_t)-2;

      node = kmalloc(sizeof(vfs_node_t));
      if (!node)
        return (uint64_t)-12;
      vfs_node_init(node);
      strcpy(node->name, dev_path);
      node->flags = FS_CHARDEV;
      node->inode = (136U << 8) | (uint32_t)pty_index;
      node->mask = 0620;
      node->uid = t->euid;
      node->gid = t->egid;
      node->read = pty_slave_read;
      node->write = pty_slave_write;
      node->ioctl = pty_slave_ioctl;
      node->poll = pty_slave_poll;
      node->open = pty_slave_open;
      node->close = pty_slave_close;
      node->mmap = pty_slave_mmap;
      node->device = pty;
      node->wait_queue = pty->slave_waitq;
      if (flags & O_DIRECTORY) {
        kfree(node);
        return (uint64_t)-20; // ENOTDIR: a pty slave is not a directory
      }
      // The descriptor installed below owns the initial reference.
      node->refcount = 0;
      goto open_done;
    }

    if (strcmp(dev_path, "tty") == 0) {
      struct thread *ct = sched_get_current();
      if (ct && ct->ctty) {
        if (!vfs_node_is_alive(ct->ctty) || !vfs_node_tryref(ct->ctty)) {
          ct->ctty = NULL;
        } else {
          if (flags & O_DIRECTORY) {
            vfs_close(ct->ctty);
            return (uint64_t)-20; // ENOTDIR: controlling tty is not a directory
          }
          node = ct->ctty;
          node_owned = true;
          goto open_done;
        }
      }
    }

    if (!node)
      node = fb_lookup_device((char *)dev_path);
  }

device_vfs_lookup:
  if (!node) {
    uint64_t proc_fd;
    if (!t->namei_resolve_flags && !(flags & O_NOFOLLOW) && parse_proc_self_fd_path(path, &proc_fd)) {
      uint64_t source_flags;
      node = fd_pin_node(t, proc_fd, NULL, &source_flags);
      if (!node)
        return (uint64_t)-2; // ENOENT: no such open descriptor
      /* Treat the pin as the resolver's owned reference. open_done() takes
       * the descriptor reference and drops this temporary reference. */
      node_owned = true;
      if ((node->flags & FS_TYPE_MASK) == FS_PIPE && !(flags & O_PATH)) {
        /* A pipe descriptor already refers to an open endpoint, not a FIFO
         * inode: fifo_open() cannot reopen its private pipe state. Retain the
         * endpoint for same-direction opens such as bash process substitution. */
        if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
          vfs_close(node);
          return (uint64_t)-17;
        }
        if (flags & O_DIRECTORY) {
          vfs_close(node);
          return (uint64_t)-20;
        }
        if ((flags & O_ACCMODE) != (source_flags & O_ACCMODE)) {
          vfs_close(node);
          return (uint64_t)-95; // Cross-direction pipe reopening unsupported.
        }
        uint32_t access = (flags & O_ACCMODE) == O_RDONLY ? 4 :
                          (flags & O_ACCMODE) == O_WRONLY ? 2 : 6;
        if (!vfs_access(node, access)) {
          vfs_close(node);
          return (uint64_t)-13;
        }
        goto open_done;
      }
    }
  }

  const char *lookup_path = path;
  vfs_node_t *lookup_base = base_dir;
  bool created_node = false;

  if (!node) {
    node = (flags & O_NOFOLLOW)
               ? vfs_resolve_symlink_node(lookup_base, lookup_path)
               : vfs_resolve_path_at(lookup_base, lookup_path);
    node_owned = node != NULL;
  }

  /* The device-name branch above is skipped inside a mount namespace, where
   * /dev/ttyN resolves to the ramfs entry registered under the console node's
   * name ("console"), so the lookup misses. Fall back to the registry only
   * when the namespace view has no entry, so a sandbox's own /dev still wins. */
  if (!node && dev_path && !(flags & O_CREAT) &&
      fs_root == vfs_backing_node(fs_root))
    node = fb_lookup_device((char *)dev_path);

  if (node && (node->flags & FS_TYPE_MASK) == FS_SYMLINK &&
      (flags & O_NOFOLLOW) && !(flags & O_PATH) &&
      (flags & (O_CREAT | O_EXCL)) != (O_CREAT | O_EXCL)) {
    if (node_owned) vfs_close(node);
    return (uint64_t)-40; // ELOOP: only O_PATH can open the link itself
  }

  if (!node) {
    if (flags & O_CREAT) {
      char parent_path[512];
      char file_name[VFS_NAME_MAX + 1];
      size_t len = strlen(lookup_path);
      if (len == 0 || len >= 4096)
        return (uint64_t)-14;

      const char *slash = 0;
      for (const char *p = lookup_path; *p; p++)
        if (*p == '/')
          slash = p;

      vfs_node_t *parent = lookup_base;
      bool parent_owned = false;
      if (slash) {
        size_t parent_len = (size_t)(slash - lookup_path);
        if (parent_len == 0) {
          parent = fs_root;
        } else {
          if (parent_len >= sizeof(parent_path))
            return (uint64_t)-14;
          for (size_t i = 0; i < parent_len; i++)
            parent_path[i] = lookup_path[i];
          parent_path[parent_len] = '\0';
          parent = vfs_resolve_path_at(lookup_base, parent_path);
          parent_owned = parent != NULL;
        }
        size_t file_len = strlen(slash + 1);
        if (file_len == 0) {
          if (parent_owned) vfs_close(parent);
          return (uint64_t)-21; // EISDIR
        }
        if (file_len >= sizeof(file_name)) {
          if (parent_owned) vfs_close(parent);
          return (uint64_t)-36; // ENAMETOOLONG
        }
        strcpy(file_name, slash + 1);
      } else {
        size_t file_len = len;
        if (file_len >= sizeof(file_name))
          return (uint64_t)-36;
        strcpy(file_name, lookup_path);
      }

      if (!parent)
        return (uint64_t)-2; // ENOENT
      if ((parent->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
        if (parent_owned) vfs_close(parent);
        return (uint64_t)-20; // ENOTDIR
      }
      if (!vfs_access(parent, 3)) {
        if (parent_owned) vfs_close(parent);
        return (uint64_t)-13;
      }

      mode &= ~t->umask;
      int create_result = vfs_create(parent, file_name, (uint16_t)mode);
      if (create_result != 0) {
        if (parent_owned) vfs_close(parent);
        return (uint64_t)(create_result < 0 ? create_result : -17);
      }

      node = vfs_finddir(parent, file_name);
      if (!node) {
        if (parent_owned) vfs_close(parent);
        return (uint64_t)-2;
      }
      node_owned = true;
      created_node = true;
      uint32_t new_gid = (parent->mask & 02000) ? parent->gid : t->fsgid;
      vfs_chown(node, t->fsuid, new_gid);
      if (parent_owned) vfs_close(parent);
    } else {
      return (uint64_t)-2; // ENOENT
    }
  } else if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
    if (node_owned) vfs_close(node);
    return (uint64_t)-17; // EEXIST
  }

  if (!(flags & O_PATH) && (vfs_mount_flags(node) & 4) &&
      ((node->flags & FS_TYPE_MASK) == FS_CHARDEV || (node->flags & FS_TYPE_MASK) == FS_BLOCKDEV)) {
    if (node_owned) vfs_close(node);
    return (uint64_t)-13;
  }
  uint32_t requested = 0;
  /* O_PATH handles carry no I/O rights: Linux skips the file's own permission
   * check at open (path-component search checks still applied during the
   * resolve above). */
  if (!(flags & O_PATH)) {
    if ((flags & O_ACCMODE) == O_RDONLY) requested = 4;
    else if ((flags & O_ACCMODE) == O_WRONLY) requested = 2;
    else if ((flags & O_ACCMODE) == O_RDWR) requested = 6;
  }
  if ((requested & 2) && vfs_mount_readonly(node)) {
    if (node_owned) vfs_close(node);
    return (uint64_t)-30;
  }
  /* open(O_CREAT, mode) returns an already-open descriptor even when the
   * creation mode removes the caller's requested access bits (for example,
   * Git creates writable temporary pack files with mode 0444).  The parent
   * directory check above authorizes creation; the resulting mode applies to
   * later opens.  Existing files still require the normal access check. */
  if (requested && !created_node && !vfs_access(node, requested)) {
    if (node_owned) vfs_close(node);
    return (uint64_t)-13;
  }

  /* Directories are read-only descriptors (readdir(2) is the only thing you
   * can do with one).  Returning a writable handle would let callers believe
   * they created something inside the directory. O_PATH handles are exempt:
   * they cannot be used for I/O at all. */
  if ((node->flags & FS_TYPE_MASK) == FS_DIRECTORY &&
      (flags & O_ACCMODE) != O_RDONLY && !(flags & O_PATH)) {
    if (node_owned) vfs_close(node);
    return (uint64_t)-21; // EISDIR
  }

  if ((flags & O_TRUNC) && !(flags & O_PATH) &&
      (node->flags & FS_TYPE_MASK) == FS_FILE) {
    if (!(requested & 2)) {
      if (node_owned) vfs_close(node);
      return (uint64_t)-13;
    }
    int truncate_result = fuse_is_inode(node)
                              ? fuse_open_truncated(node, flags & O_ACCMODE)
                              : vfs_truncate(node, 0);
    if (truncate_result != 0) {
      if (node_owned) vfs_close(node);
      return (uint64_t)truncate_result;
    }
  }

  /* Persistent metadata may provide a fresh per-open object.  DRM was the
   * first user of this pattern; driver capability handles use it as well. */
  if ((node->flags & FS_TYPE_MASK) == FS_PIPE) {
    vfs_node_t *prev = node;
    vfs_node_t *inst = NULL;
    int err = fifo_open(prev, flags, &inst);
    if (node_owned) vfs_close(prev);
    if (err != 0) {
      return (uint64_t)err;
    }
    node = inst;
    node_owned = true;
  } else if (node->open_instance) {
    vfs_node_t *prev = node;
    node = node->open_instance(prev);
    if (!node) {
      if (node_owned) vfs_close(prev);
      return (uint64_t)-12;
    }
    if (node_owned) vfs_close(prev);
    /* Keep a temporary reference until fd installation. Failure paths
     * (EMFILE, O_DIRECTORY, bad pathname) must release per-open state too. */
    vfs_node_ref(node);
    node_owned = true;
    if (flags & O_NONBLOCK)
      vfs_node_set_nonblock(node, true);
  } else if (ascentdrm_is_card_node(node)) {
    vfs_node_t *prev = node;
    node = ascentdrm_create_client_node();
    if (!node) {
      if (node_owned) vfs_close(prev);
      return (uint64_t)-12;
    }
    node_owned = false; // fresh client node owns no resolver reference
    if (flags & O_NONBLOCK)
      vfs_node_set_nonblock(node, true);
  }

  /* Linux fails open(file, O_DIRECTORY) with ENOTDIR here, so musl opendir()
   * rejects files at open time instead of surfacing the error later from
   * getdents. Applies to O_PATH handles as well. */
  if ((flags & O_DIRECTORY) && (node->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
    if (node_owned) vfs_close(node);
    return (uint64_t)-20; // ENOTDIR
  }

open_done:
  char full_path[256];
  bool path_ok;
  if (vfs_namespace_active() && node->view_backing) {
    path_ok = vfs_namespace_node_path(node, full_path, sizeof(full_path));
  } else if (path[0] == '/') {
    path_ok = fd_make_path(full_path, sizeof(full_path), "/", path);
  } else {
    spinlock_acquire(&t->files->lock);
    const char *base_path = t->cwd_path;
    if (dirfd != AT_FDCWD && FD_IN_RANGE(t, dirfd))
      base_path = fd_path_value(t, dirfd);
    path_ok = fd_make_path(full_path, sizeof(full_path), base_path, path);
    spinlock_release(&t->files->lock);
  }
  if (!path_ok) {
    if (node_owned) vfs_close(node);
    return (uint64_t)-36; // ENAMETOOLONG: never retain a truncated pathname
  }

  if (node_owned) {
    if (node->open)
      node->open(node);
  } else {
    vfs_open(node);
  }
  spinlock_acquire(&t->files->lock);
  fd = t->files ? alloc_fd_locked(t) : -1;
  if (fd < 0) {
    spinlock_release(&t->files->lock);
    vfs_close(node);
    return (uint64_t)-24; // EMFILE
  }
  t->files->fd_offsets[fd] = 0;
  t->files->fd_flags[fd] = flags & ~(uint64_t)O_CLOEXEC;
  if (flags & O_CLOEXEC)
    t->files->fd_flags[fd] |= FD_FLAGS_CLOEXEC_BIT;
  if (!fd_path_set(t, fd, full_path)) {
    spinlock_release(&t->files->lock);
    fd_release_reserved(t, fd);
    vfs_close(node);
    return (uint64_t)-12;
  }
  t->files->fds[fd] = node; /* publish only after offset, flags and path are installed */
  spinlock_release(&t->files->lock);

  return fd;
}
