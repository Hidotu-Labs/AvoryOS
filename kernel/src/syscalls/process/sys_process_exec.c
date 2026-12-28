#include "sys_process_exec_internal.h"
#define TSC_PROBES_ENABLE

// Close descriptors marked FD_CLOEXEC only after the replacement image has
// loaded successfully. Failed execve() must leave the descriptor table intact.
void exec_close_cloexec(struct thread *t) {
  if (!t || !t->files)
    return;

  vfs_node_t *to_close[64];
  uint32_t fd = 0;
  for (;;) {
    uint32_t batch = 0;
    spinlock_acquire(&t->files->lock);
    uint32_t limit = t->files->max_fd;
    if (limit > t->files->capacity)
      limit = t->files->capacity;
    while (fd < limit && batch < 64) {
      vfs_node_t *node = t->files->fds[fd];
      if (fd_is_valid_node(node) &&
          (t->files->fd_flags[fd] & FD_FLAGS_CLOEXEC_BIT)) {
        t->files->fds[fd] = NULL;
        t->files->fd_offsets[fd] = 0;
        t->files->fd_flags[fd] = 0;
        fd_path_clear(t, (int)fd);
        if (fd < t->files->next_fd)
          t->files->next_fd = fd;
        to_close[batch++] = node;
      }
      fd++;
    }
    bool done = (fd >= limit);
    spinlock_release(&t->files->lock);

    for (uint32_t i = 0; i < batch; i++)
      vfs_close(to_close[i]);
    if (done)
      break;
  }
}

// sys_execve

static bool exec_vector_entry(const char **vector, int index,
                              bool compat32, const char **out) {
  if (compat32) {
    uint32_t entry32 = 0;
    const uint32_t *u32 = (const uint32_t *)vector + index;
    if (!is_user_range(u32, sizeof(entry32)) ||
        copy_from_user(&entry32, u32, sizeof(entry32)) != 0)
      return false;
    *out = (const char *)(uintptr_t)entry32;
    return true;
  }
  const char *entry64 = NULL;
  const char *const *u64 = (const char *const *)vector + index;
  if (!is_user_range(u64, sizeof(entry64)) ||
      copy_from_user(&entry64, u64, sizeof(entry64)) != 0)
    return false;
  *out = entry64;
  return true;
}

/* Kernel copies of execve's argv/envp.  Every string copied from user space
 * lives in one growable arena (offsets during the copy, pointers once done),
 * so a whole exec needs a handful of allocations instead of one per string.
 * Strings added later (shebang interpreter words, script paths) are tracked in
 * `owned` and freed with the rest by exec_args_free(). */
/* Linux limits: one string may be up to MAX_ARG_STRLEN (32 pages), and the
 * strings plus their pointer slots may use up to a quarter of the default
 * 8 MiB stack rlimit.  Java launchers (Prism, Gradle) routinely pass a
 * classpath of tens of KiB as a single argument. */
#define EXEC_STR_MAX (32 * 4096)
#define EXEC_ARG_MAX (2UL * 1024 * 1024)

/* Copies a NULL-terminated user vector into s->arena.  On success *out_vec
 * holds arena offsets (as pointers); exec_strings_finish() rebases them once
 * the arena has stopped moving. */
int exec_copy_user_vector(struct exec_strings *s, const char **user_vec,
                                 bool compat32, char ***out_vec,
                                 int *out_count) {
  int count = 0;
  if (user_vec) {
    for (;;) {
      const char *entry = NULL;
      if (!exec_vector_entry(user_vec, count, compat32, &entry))
        return -14;
      if (!entry)
        break;
      count++;
      s->ptr_bytes += sizeof(void *);
      if (s->ptr_bytes > EXEC_ARG_MAX)
        return -7; /* E2BIG */
    }
  }
  char **k_vec = kmalloc_fallback(((size_t)count + 1) * sizeof(char *));
  if (!k_vec)
    return -12;
  for (int i = 0; i < count; i++) {
    const char *entry = NULL;
    if (!exec_vector_entry(user_vec, i, compat32, &entry) || !entry ||
        !is_user_range(entry, 1)) {
      kfree(k_vec);
      return -14;
    }
    /* strnlen_user() refuses a scan window that crosses the end of user
     * space, so clamp it for strings that sit near the top. */
    uint64_t room = 0x800000000000ULL - (uint64_t)(uintptr_t)entry;
    long scan = room < EXEC_STR_MAX + 1 ? (long)room : EXEC_STR_MAX + 1;
    long size = strnlen_user(entry, scan); /* includes the NUL */
    if (size <= 0) {
      kfree(k_vec);
      return -14;
    }
    if (size > EXEC_STR_MAX ||
        s->used + (size_t)size + s->ptr_bytes > EXEC_ARG_MAX) {
      kfree(k_vec);
      return -7; /* E2BIG */
    }
    if (s->cap - s->used < (size_t)size) {
      size_t ncap = s->cap ? s->cap * 2 : 8192;
      while (ncap - s->used < (size_t)size)
        ncap *= 2;
      char *na = kmalloc_fallback(ncap);
      if (!na) {
        kfree(k_vec);
        return -12;
      }
      if (s->used)
        memcpy(na, s->arena, s->used);
      kfree(s->arena);
      s->arena = na;
      s->cap = ncap;
    }
    /* The string can change between the scan and the copy; a longer one is
     * cut at `size` bytes and gets no NUL, so terminate it here. */
    long len = strncpy_from_user(s->arena + s->used, entry, size);
    if (len < 0) {
      kfree(k_vec);
      return -14;
    }
    if (len >= size)
      len = size - 1;
    s->arena[s->used + (size_t)len] = '\0';
    k_vec[i] = (char *)(uintptr_t)s->used;
    s->used += (size_t)len + 1;
  }
  k_vec[count] = NULL;
  *out_vec = k_vec;
  *out_count = count;
  return 0;
}

/* A procfs symlink is resolved relative to /proc/<pid>, not the exec cwd.
 * Anchor relative executable names before replacing the address space. Keep
 * dot/dot-dot components: collapsing them lexically changes symlink traversal. */
bool exec_save_absolute_path(char *out, size_t capacity,
                                    const char *path, const char *cwd) {
  if (!out || !capacity || !path || !path[0])
    return false;
  const char *base = (cwd && cwd[0] == '/') ? cwd : "/";
  size_t prefix = path[0] == '/' ? 0 : strlen(base);
  /* /proc/self/exe exposes the executable path. Drop leading current-directory
   * components from relative invocations such as "./program". */
  while (path[0] == '.' && path[1] == '/') {
    path += 2;
    while (*path == '/')
      path++;
  }
  size_t length = strlen(path);
  bool slash = prefix && base[prefix - 1] != '/';
  if (prefix >= capacity || (size_t)slash >= capacity - prefix ||
      length >= capacity - prefix - (size_t)slash)
    return false;
  if (prefix)
    memcpy(out, base, prefix);
  if (slash)
    out[prefix++] = '/';
  memcpy(out + prefix, path, length + 1);
  return true;
}
