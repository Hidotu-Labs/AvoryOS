#include "procfs_pid_internal.h"

// Helper to recursively collect VMAs in address order into a flat array
static void procfs_vma_collect(struct vma *node, struct vma **arr, int *count, int max_count) {
  if (!node || *count >= max_count)
    return;
  procfs_vma_collect(node->left, arr, count, max_count);
  if (*count < max_count) {
    arr[*count] = node;
    (*count)++;
  }
  procfs_vma_collect(node->right, arr, count, max_count);
}

/* A VMA remembers the descriptor number it was mapped through, but ld.so closes
 * that descriptor right after mmap() and the number is soon reused by an
 * unrelated file. Naming the mapping from the current fd table then reports the
 * wrong file: libffi parses /proc/self/maps to find the file backing its
 * trampoline code and was handed the Minecraft jar, then mapped jar bytes as
 * executable code. Only trust the fd while it still refers to the mapped node;
 * otherwise rebuild the path from the node's own parent chain. */
static bool maps_fd_still_maps(struct thread *t, int fd, void *file_node) {
  bool same = false;
  if (!t->files || !file_node || fd < 0)
    return false;
  spinlock_acquire(&t->files->lock);
  if ((uint32_t)fd < t->files->capacity)
    same = (void *)t->files->fds[fd] == file_node;
  spinlock_release(&t->files->lock);
  return same;
}

static bool maps_node_path(vfs_node_t *node, char *out, size_t cap) {
  if (node->view_backing)
    return vfs_namespace_node_path(node, out, cap);

  size_t start = cap - 1;
  out[start] = '\0';
  vfs_node_ref(node);
  for (unsigned depth = 0; node && depth < 32; depth++) {
    size_t len = strlen(node->name);
    if (len && !(len == 1 && node->name[0] == '/')) {
      if (len >= start)
        break;
      start -= len;
      memcpy(out + start, node->name, len);
      out[--start] = '/';
    }
    vfs_node_t *parent = vfs_node_parent_ref(node);
    vfs_close(node);
    node = parent;
  }
  if (node || start == cap - 1) {
    vfs_close(node);
    out[0] = '\0';
    return false;
  }
  memmove(out, out + start, cap - start);
  return true;
}

/* The lines smaps adds to a range. There is no Pss: how many processes share a
 * page is not known here, and a wrong number would mislead memory tools. */
static int smaps_details(char *out, size_t cap, struct mm_struct *mm,
                         uint64_t cr3, uint64_t start, uint64_t end,
                         bool anon) {
  uint64_t resident = 0, huge = 0;
  /* In pieces, so that page faults do not wait long for the lock. */
  for (uint64_t at = start; at < end;) {
    uint64_t next = end - at > (64ULL << 20) ? at + (64ULL << 20) : end;
    uint64_t part_huge;
    spinlock_acquire(&mm->lock);
    resident += vmm_range_resident_bytes(cr3, at, next, &part_huge);
    spinlock_release(&mm->lock);
    huge += part_huge;
    at = next;
  }
  return snprintf(out, cap,
                  "Size:           %8llu kB\n"
                  "KernelPageSize:        4 kB\n"
                  "MMUPageSize:           4 kB\n"
                  "Rss:            %8llu kB\n"
                  "AnonHugePages:  %8llu kB\n",
                  (unsigned long long)((end - start) >> 10),
                  (unsigned long long)(resident >> 10),
                  (unsigned long long)(anon ? huge >> 10 : 0));
}

/* /proc/<pid>/maps, and with `details` /proc/<pid>/smaps */
static uint32_t maps_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                          uint8_t *buffer, bool details) {
  if (!procfs_pid_ptrace_access(node->impl)) return 0;
  uint32_t pid = node->impl;
  struct thread *t = sched_get_thread_by_tid(pid);
  if (!t || !t->mm)
    return 0;

  spinlock_acquire(&t->mm->lock);

  int vma_count = t->mm->vmas.count;
  if (vma_count <= 0) {
    spinlock_release(&t->mm->lock);
    return 0;
  }

  // Allocate an array of vma pointers to snapshot the tree under lock
  int max_vmas = vma_count + 16;
  struct vma **vma_ptrs = kmalloc_fallback(sizeof(struct vma *) * max_vmas);
  if (!vma_ptrs) {
    spinlock_release(&t->mm->lock);
    return 0;
  }

  int collected = 0;
  procfs_vma_collect(t->mm->vmas.root, vma_ptrs, &collected, max_vmas);

  // Allocate snapshot entries so we can release t->mm->lock quickly
  struct vma_snap {
    uint64_t start;
    uint64_t end;
    uint64_t prot;
    uint64_t flags;
    uint64_t offset;
    int fd;
    void *file_node;
    uint32_t inode;
  };

  struct vma_snap *snaps = kmalloc_fallback(sizeof(struct vma_snap) * collected);
  if (!snaps) {
    kfree(vma_ptrs);
    spinlock_release(&t->mm->lock);
    return 0;
  }

  for (int i = 0; i < collected; i++) {
    struct vma *v = vma_ptrs[i];
    snaps[i].start = v->start;
    snaps[i].end = v->end;
    snaps[i].prot = v->prot;
    snaps[i].flags = v->flags;
    snaps[i].offset = v->offset;
    snaps[i].fd = v->fd;
    snaps[i].file_node = v->file_node;
    if (v->file_node && vfs_node_is_alive((vfs_node_t *)v->file_node)) {
      vfs_node_ref((vfs_node_t *)v->file_node);
      snaps[i].inode = ((vfs_node_t *)v->file_node)->inode;
    } else {
      snaps[i].file_node = NULL;
      snaps[i].inode = 0;
    }
  }

  uint64_t brk_base = t->mm->brk_base;
  uint64_t brk_current = t->mm->brk_current;

  kfree(vma_ptrs);
  spinlock_release(&t->mm->lock);

  // Now format each line into a dynamically sized buffer
  // Typical line length is ~80-120 bytes. Let's allocate 256 bytes per VMA.
  size_t buf_cap = (size_t)collected * (details ? 512 : 256) + 256;
  char *buf = kmalloc_fallback(buf_cap);
  if (!buf) {
    for (int i = 0; i < collected; i++)
      vfs_close((vfs_node_t *)snaps[i].file_node);
    kfree(snaps);
    return 0;
  }

  uint64_t cr3 = 0;
  struct mm_struct *mm = details ? sched_pin_mm(pid, &cr3) : NULL;
  size_t pos = 0;
  for (int i = 0; i < collected; i++) {
    struct vma_snap *s = &snaps[i];

    char perms[5];
    perms[0] = (s->prot & 0x1) ? 'r' : '-';
    perms[1] = (s->prot & 0x2) ? 'w' : '-';
    perms[2] = (s->prot & 0x4) ? 'x' : '-';
    perms[3] = (s->flags & MAP_SHARED) ? 's' : 'p';
    perms[4] = '\0';

    char path_buf[256];
    path_buf[0] = '\0';

    if (s->flags & MAP_GROWSDOWN) {
      strcpy(path_buf, "[stack]");
    } else if (brk_base && s->start >= brk_base && s->end <= brk_current) {
      strcpy(path_buf, "[heap]");
    } else if (s->start == VDSO_USER_BASE ||
               s->start == ELF32_SIGRETURN_PAGE) {
      strcpy(path_buf, "[vdso]");
    } else if (s->flags & MAP_SYSV_SHM) {
      snprintf(path_buf, sizeof(path_buf), "/SYSV%08x (deleted)", (unsigned)(s->offset >> 32));
    } else if (s->fd >= 0) {
      if (!maps_fd_still_maps(t, s->fd, s->file_node) ||
          !sched_get_fd_path_snapshot(pid, (uint32_t)s->fd, path_buf, sizeof(path_buf))) {
        path_buf[0] = '\0';
        if (s->file_node && vfs_node_is_alive((vfs_node_t *)s->file_node))
          maps_node_path((vfs_node_t *)s->file_node, path_buf, sizeof(path_buf));
      }
    } else if (s->file_node && vfs_node_is_alive((vfs_node_t *)s->file_node)) {
      maps_node_path((vfs_node_t *)s->file_node, path_buf, sizeof(path_buf));
    }

    // Format line: address perms offset dev inode pathname\n
    // e.g., 00400000-00452000 r-xp 00000000 08:02 173521 /usr/bin/foo
    int written;
    if (path_buf[0]) {
      written = snprintf(buf + pos, buf_cap - pos,
                         "%08lx-%08lx %s %08lx 00:00 %u %s\n",
                         (unsigned long)s->start, (unsigned long)s->end,
                         perms, (unsigned long)s->offset,
                         s->inode, path_buf);
    } else {
      written = snprintf(buf + pos, buf_cap - pos,
                         "%08lx-%08lx %s %08lx 00:00 %u\n",
                         (unsigned long)s->start, (unsigned long)s->end,
                         perms, (unsigned long)s->offset,
                         s->inode);
    }

    if (written > 0 && pos + (size_t)written < buf_cap) {
      pos += (size_t)written;
    } else {
      break;
    }
    if (mm) {
      written = smaps_details(buf + pos, buf_cap - pos, mm, cr3, s->start,
                              s->end, !s->file_node);
      if (written <= 0 || pos + (size_t)written >= buf_cap)
        break;
      pos += (size_t)written;
    }
  }
  if (mm)
    mm_put(mm, cr3);

  for (int i = 0; i < collected; i++)
    vfs_close((vfs_node_t *)snaps[i].file_node);
  kfree(snaps);

  node->length = (uint32_t)pos;
  if (offset >= (uint32_t)pos) {
    kfree(buf);
    return 0;
  }

  uint32_t to_copy = (uint32_t)pos - offset;
  if (to_copy > size)
    to_copy = size;

  memcpy(buffer, buf + offset, to_copy);
  kfree(buf);
  return to_copy;
}

uint32_t procfs_pid_maps_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                              uint8_t *buffer) {
  return maps_read(node, offset, size, buffer, false);
}

uint32_t procfs_pid_smaps_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                               uint8_t *buffer) {
  return maps_read(node, offset, size, buffer, true);
}

// /proc/<pid>/numa_maps
uint32_t procfs_pid_numa_maps_read(vfs_node_t *node, uint32_t offset,
                                          uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_ptrace_access(node->impl)) return 0;
  uint32_t pid = node->impl;
  struct thread *t = sched_get_thread_by_tid(pid);
  if (!t || !t->mm)
    return 0;

  spinlock_acquire(&t->mm->lock);
  int vma_count = t->mm->vmas.count;
  if (vma_count <= 0) {
    spinlock_release(&t->mm->lock);
    return 0;
  }

  int max_vmas = vma_count + 16;
  struct vma **vma_ptrs = kmalloc_fallback(sizeof(struct vma *) * max_vmas);
  if (!vma_ptrs) {
    spinlock_release(&t->mm->lock);
    return 0;
  }

  int collected = 0;
  procfs_vma_collect(t->mm->vmas.root, vma_ptrs, &collected, max_vmas);

  struct numa_vma_snap {
    uint64_t start;
    uint64_t end;
    int policy;
    uint64_t nodemask;
    bool is_anon;
  };

  struct numa_vma_snap *snaps = kmalloc_fallback(sizeof(struct numa_vma_snap) * collected);
  if (!snaps) {
    kfree(vma_ptrs);
    spinlock_release(&t->mm->lock);
    return 0;
  }

  for (int i = 0; i < collected; i++) {
    struct vma *v = vma_ptrs[i];
    snaps[i].start = v->start;
    snaps[i].end = v->end;
    snaps[i].policy = v->numa_policy;
    snaps[i].nodemask = v->numa_nodemask;
    snaps[i].is_anon = (v->file_node == NULL);
  }
  uint64_t cr3 = (t->cr3 != 0) ? t->cr3 : (uint64_t)vmm_get_active_pml4();
  kfree(vma_ptrs);
  spinlock_release(&t->mm->lock);

  size_t buf_cap = 65536;
  char *buf = kmalloc_fallback(buf_cap);
  if (!buf) {
    kfree(snaps);
    return 0;
  }

  size_t pos = 0;
  uint32_t ncount = numa_node_count();

  for (int i = 0; i < collected && pos + 256 < buf_cap; i++) {
    uint32_t node_pages[MAX_NUMA_NODES] = {0};
    uint32_t anon_pages = 0;

    for (uint64_t va = snaps[i].start; va < snaps[i].end; va += PAGE_SIZE) {
      uint64_t *pte_ptr = vmm_get_pte_ptr((uint64_t *)cr3, va);
      if (pte_ptr && (*pte_ptr & PAGE_FLAG_PRESENT)) {
        uint64_t phys = *pte_ptr & PAGE_MASK;
        int nd = numa_phys_to_node(phys);
        if (nd >= 0 && nd < MAX_NUMA_NODES) {
          node_pages[nd]++;
        }
        if (snaps[i].is_anon)
          anon_pages++;
      }
    }

    const char *pstr = "default";
    if (snaps[i].policy == MPOL_BIND) pstr = "bind";
    else if (snaps[i].policy == MPOL_PREFERRED) pstr = "prefer";
    else if (snaps[i].policy == MPOL_INTERLEAVE) pstr = "interleave";

    int w = snprintf(buf + pos, buf_cap - pos, "%lx %s", (unsigned long)snaps[i].start, pstr);
    if (w > 0) pos += (size_t)w;

    if (snaps[i].is_anon) {
      w = snprintf(buf + pos, buf_cap - pos, " anon=%u dirty=%u", anon_pages, anon_pages);
      if (w > 0) pos += (size_t)w;
    }

    for (uint32_t n = 0; n < ncount && n < MAX_NUMA_NODES; n++) {
      w = snprintf(buf + pos, buf_cap - pos, " N%u=%u", n, node_pages[n]);
      if (w > 0) pos += (size_t)w;
    }

    w = snprintf(buf + pos, buf_cap - pos, " kernelpagesize_kB=4\n");
    if (w > 0) pos += (size_t)w;
  }

  kfree(snaps);

  node->length = (uint32_t)pos;
  if (offset >= (uint32_t)pos) {
    kfree(buf);
    return 0;
  }

  uint32_t to_copy = (uint32_t)pos - offset;
  if (to_copy > size)
    to_copy = size;

  memcpy(buffer, buf + offset, to_copy);
  kfree(buf);
  return to_copy;
}

// /proc/<pid>/fd/ support

static int procfs_pid_fd_link_readlink(vfs_node_t *node, char *buf,
                                       uint32_t size) {
  if (!procfs_pid_ptrace_access((uint32_t)node->inode)) return -13;
  uint32_t pid = (uint32_t)node->inode;
  uint32_t fd = node->impl;

  char path[256];
  if (!sched_get_fd_path_snapshot(pid, fd, path, sizeof(path)))
    return -2; // ENOENT

  uint32_t len = (uint32_t)strlen(path);
  if (len > size)
    len = size;
  memcpy(buf, path, len);
  return (int)len;
}

static vfs_node_t *procfs_pid_fd_link_get_link(vfs_node_t *node) {
  return sched_get_fd_node_snapshot((uint32_t)node->inode, node->impl, false);
}

/* The same read permission as readlink suffices for socket inode metadata.
 * Following a magic link for open keeps the stricter descriptor check. */
vfs_node_t *procfs_socket_fd_stat_target(vfs_node_t *link) {
  link = vfs_backing_node(link);
  if (!link || VFS_OP(link, readlink) != procfs_pid_fd_link_readlink ||
      !procfs_pid_ptrace_access((uint32_t)link->inode))
    return NULL;
  return sched_get_fd_node_snapshot((uint32_t)link->inode, link->impl, true);
}

vfs_node_t *procfs_pid_fd_finddir(vfs_node_t *node, char *name) {
  if (!procfs_pid_ptrace_access(node->impl)) return NULL;
  uint32_t pid = node->impl;
  if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
    vfs_open(node);
    return node;
  }

  uint32_t fd = str_to_pid(name);
  if (fd == 0 && name[0] != '0')
    return NULL;

  char ignored[1];
  if (!sched_get_fd_path_snapshot(pid, fd, ignored, sizeof(ignored)))
    return NULL;

  vfs_node_t *link = kmalloc(sizeof(vfs_node_t));
  if (!link)
    return NULL;
  procfs_node_init(link);
  strcpy(link->name, name);
  link->flags = FS_SYMLINK;
  link->mask = 0777;
  link->inode = pid;
  link->impl = fd;
  static const struct vfs_node_ops procfs_pid_fd_link_ops = {
      .readlink = procfs_pid_fd_link_readlink,
      .get_link = procfs_pid_fd_link_get_link,
  };
  link->ops = &procfs_pid_fd_link_ops;
  return link;
}

struct dirent *procfs_pid_fd_readdir(vfs_node_t *node, uint64_t index) {
  if (!procfs_pid_ptrace_access(node->impl)) return NULL;
  uint32_t pid = node->impl;

  struct dirent *d = vfs_readdir_buffer();
  memset(d, 0, sizeof(*d));

  if (index == 0) {
    strcpy(d->name, ".");
    d->ino = node->inode;
    d->d_type = DT_DIR;
    return d;
  }
  if (index == 1) {
    strcpy(d->name, "..");
    d->ino = node->inode;
    d->d_type = DT_DIR;
    return d;
  }

  uint32_t fd;
  if (!sched_get_nth_open_fd(pid, index - 2, &fd))
    return NULL;
  snprintf(d->name, sizeof(d->name), "%u", fd);
  d->ino = (pid << 16) | fd;
  d->d_type = DT_LNK; // /proc/<pid>/fd/N entries are symlinks
  return d;
}

// /proc/<pid>/fdinfo/ support
// Polkit/pkexec and systemd inspect /proc/<pid>/fdinfo/<fd> to resolve
// process metadata (specifically "Pid:\t<pid>\n" for pidfds).

static uint32_t procfs_pid_fdinfo_read(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer) {
  if (!procfs_pid_ptrace_access((uint32_t)node->inode)) return 0;
  uint32_t pid = (uint32_t)node->inode;
  uint32_t fd = node->impl;

  uint64_t file_offset = 0;
  uint32_t flags = 0;
  uint32_t ino = fd;
  bool is_pidfd = false;
  uint32_t target_pid = 0;

  if (!sched_get_fd_info_snapshot(pid, fd, &file_offset, &flags, &ino,
                                  &is_pidfd, &target_pid))
    return 0;

  char out[256];
  int pos = 0;
  if (is_pidfd) {
    pos = snprintf(out, sizeof(out),
                   "pos:\t%llu\nflags:\t0%o\nmnt_id:\t9\nino:\t%u\nPid:\t%u\nNSpid:\t%u\n",
                   (unsigned long long)file_offset, flags, ino, pid_namespace_visible(sched_get_current(), target_pid), pid_namespace_visible(sched_get_current(), target_pid));
  } else {
    pos = snprintf(out, sizeof(out),
                   "pos:\t%llu\nflags:\t0%o\nmnt_id:\t9\nino:\t%u\n",
                   (unsigned long long)file_offset, flags, ino);
  }

  if (pos < 0) return 0;
  uint32_t len = (uint32_t)pos;
  if (offset >= len) return 0;
  if (offset + size > len) size = len - offset;
  memcpy(buffer, out + offset, size);
  return size;
}

vfs_node_t *procfs_pid_fdinfo_finddir(vfs_node_t *node, char *name) {
  if (!procfs_pid_ptrace_access(node->impl)) return NULL;
  uint32_t pid = node->impl;
  if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
    vfs_open(node);
    return node;
  }

  uint32_t fd = str_to_pid(name);
  if (fd == 0 && name[0] != '0')
    return NULL;

  uint64_t ignored_pos = 0;
  if (!sched_get_fd_info_snapshot(pid, fd, &ignored_pos, NULL, NULL, NULL, NULL))
    return NULL;

  vfs_node_t *finfo = kmalloc(sizeof(vfs_node_t));
  if (!finfo)
    return NULL;
  procfs_node_init(finfo);
  strcpy(finfo->name, name);
  finfo->flags = FS_FILE;
  finfo->mask = 0444;
  finfo->inode = pid;
  finfo->impl = fd;
  finfo->length = 128;
  finfo->read = procfs_pid_fdinfo_read;
  return finfo;
}

struct dirent *procfs_pid_fdinfo_readdir(vfs_node_t *node, uint64_t index) {
  if (!procfs_pid_ptrace_access(node->impl)) return NULL;
  uint32_t pid = node->impl;

  struct dirent *d = vfs_readdir_buffer();
  memset(d, 0, sizeof(*d));

  if (index == 0) {
    strcpy(d->name, ".");
    d->ino = node->inode;
    d->d_type = DT_DIR;
    return d;
  }
  if (index == 1) {
    strcpy(d->name, "..");
    d->ino = node->inode;
    d->d_type = DT_DIR;
    return d;
  }

  uint32_t fd;
  if (!sched_get_nth_open_fd(pid, index - 2, &fd))
    return NULL;
  snprintf(d->name, sizeof(d->name), "%u", fd);
  d->ino = (pid << 16) | fd;
  d->d_type = DT_REG;
  return d;
}
const struct procfs_ns_entries_def procfs_ns_entries[] = {
    {"cgroup", NS_INIT_INO_CGROUP}, {"ipc", NS_INIT_INO_IPC},
    {"mnt", 0x4E530003},            {"net", 0x4E530004},
    {"pid", NS_INIT_INO_PID},       {"time", NS_INIT_INO_TIME},
    {"user", NS_INIT_INO_USER},     {"uts", NS_INIT_INO_UTS},
};

static uint32_t procfs_pid_ns_read(vfs_node_t *node, uint32_t offset,
                                   uint32_t size, uint8_t *buffer) {
  uint32_t idx = node->impl;
  if (idx >= PROCFS_NS_ENTRY_COUNT || !buffer)
    return 0;

  char text[48];
  int len = snprintf(text, sizeof(text), "%s:[%u]",
                     procfs_ns_entries[idx].name, node->inode);
  if (len <= 0)
    return 0;

  uint32_t total = (uint32_t)len;
  if (offset >= total)
    return 0;
  uint32_t n = total - offset;
  if (n > size)
    n = size;
  memcpy(buffer, text + offset, n);
  return n;
}

vfs_node_t *procfs_pid_ns_finddir(vfs_node_t *node, char *name) {
  if (!procfs_pid_visible(node->impl)) return NULL;
  if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
    vfs_open(node);
    return node;
  }

  for (uint32_t i = 0; i < PROCFS_NS_ENTRY_COUNT; i++) {
    if (strcmp(name, procfs_ns_entries[i].name) != 0)
      continue;

    vfs_node_t *entry = kmalloc(sizeof(vfs_node_t));
    if (!entry)
      return NULL;
    procfs_node_init(entry);
    strncpy(entry->name, name, sizeof(entry->name) - 1);
    entry->flags = FS_FILE;
    entry->mask = 0444;
    entry->inode = procfs_ns_entries[i].inode;
    if (strcmp(name, "uts") == 0 || strcmp(name, "ipc") == 0 || strcmp(name, "pid") == 0 || strcmp(name, "net") == 0 || strcmp(name, "mnt") == 0) {
      struct sched_thread_snapshot snapshot;
      if (!sched_get_thread_snapshot(node->impl, &snapshot)) {
        vfs_close(entry);
        return NULL;
      }
      entry->inode = strcmp(name, "uts") == 0 ? snapshot.uts_namespace_id :
                     strcmp(name, "ipc") == 0 ? snapshot.ipc_namespace_id : strcmp(name, "pid") == 0 ? snapshot.pid_namespace_id : strcmp(name, "net") == 0 ? snapshot.net_namespace_id : snapshot.mount_namespace_id;
    }
    entry->impl = i;
    entry->length = 32;
    entry->read = procfs_pid_ns_read;
    return entry;
  }
  return NULL;
}
