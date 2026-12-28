#include "ramfs_internal.h"
static uint32_t ramfs_bad_free_reports;

#define RAMFS_MAGIC 0x858458f6

int ramfs_statfs(vfs_node_t *node, struct statfs_buf *buf) {
  (void)node;
  if (!buf)
    return -1;
  uint64_t total_bytes = pmm_get_usable_memory();
  uint64_t free_pages = (uint64_t)pmm_get_free_pages();
  uint64_t total_pages = total_bytes / 4096;
  uint64_t free_p = free_pages > total_pages ? total_pages : free_pages;
  buf->f_type = RAMFS_MAGIC;
  buf->f_bsize = 4096;
  buf->f_blocks = (int64_t)total_pages;
  buf->f_bfree = (int64_t)free_p;
  buf->f_bavail = (int64_t)free_p;
  buf->f_files = 65536;
  buf->f_ffree = 32768;
  buf->f_fsid[0] = 0;
  buf->f_fsid[1] = 0;
  buf->f_namelen = 255;
  buf->f_frsize = 4096;
  buf->f_flags = 0;
  return 0;
}

void ramfs_free_file_data(ramfs_file_t *file) {
  if (!file || !file->data)
    return;

  if (file->data_is_pmm) {
    uint64_t hhdm = pmm_get_hhdm_offset();
    size_t pages = ((uint64_t)file->capacity + 4095) / 4096;
    uint64_t phys = (uint64_t)file->data - hhdm;

    /* Pages whose reference already reached zero were returned to the PMM by
     * another owner (concurrent resize, stale device pointer, double close).
     * Releasing the whole rounded block anyway decremented pages that no
     * longer belong to this file - and once such a frame was recycled,
     * pmm_free_pages() walked its new owner's reference down to zero and
     * handed a live page back to the buddy allocator.  Report the ownership
     * loss, then release only the pages this file still owns. */
    bool ownership_lost = false;
    for (size_t i = 0; i < pages; i++) {
      if (pmm_get_ref((void *)(phys + i * 4096)) != 0)
        continue;
      ownership_lost = true;
      if (__atomic_add_fetch(&ramfs_bad_free_reports, 1,
                             __ATOMIC_RELAXED) <= 8) {
        struct thread *t = sched_get_current();
        kprintf("%s", ("[RAMFS] backing ownership lost before free phys="));
        kprintf("0x%016llX", (unsigned long long)(phys));
        kprintf("%s", (" capacity=")); kprintf("%llu", (unsigned long long)(file->capacity));
        kprintf("%s", (" zero_ref_page=")); kprintf("%llu", (unsigned long long)(i));
        kprintf("%s", (" caller="));
        kprintf("0x%016llX", (unsigned long long)((uint64_t)__builtin_return_address(0)));
        kprintf("%s", (" tid=")); kprintf("%llu", (unsigned long long)(t ? t->tid : 0));
        kprintf("%s", (" comm=")); kprintf("%s", (t ? t->comm : "?"));
        kprintf("%s", ("\n"));
      }
    }

    klog_ramfs_free(file->data, file->capacity, true, pages);

    if (!ownership_lost) {
      pmm_free_pages((void *)phys, pages);
    } else {
      for (size_t i = 0; i < pages; i++) {
        void *page = (void *)(phys + i * 4096);
        /* Re-check: the reference may have dropped between the scan and the
         * release.  pmm_decref() refuses a zero reference and skips frames
         * already on the buddy free list. */
        if (pmm_get_ref(page) != 0)
          pmm_decref(page);
      }
    }
  } else {
    klog_ramfs_free(file->data, file->capacity, false, 0);
    kfree(file->data);
  }

  file->data = NULL;
  file->capacity = 0;
  file->data_is_pmm = 0;
}

/* Release the filesystem-private payload of a node whose name is gone.
 * Called once, either directly from vfs_node_retire() when no reference is
 * left, or from vfs_close() when the last descriptor closes. */
void ramfs_destroy_node(vfs_node_t *node) {
  if (!node || !node->device)
    return;

  uint32_t type = node->flags & FS_TYPE_MASK;
  if (type == FS_FILE) {
    ramfs_file_t *file = (ramfs_file_t *)node->device;
    ramfs_free_file_data(file);
    kfree(file);
  } else if (type == FS_DIRECTORY) {
    ramfs_dir_t *dir = (ramfs_dir_t *)node->device;
    child_node_t *c = dir->children;
    while (c) {
      child_node_t *next = c->next;
      kfree(c);
      c = next;
    }
    vfs_dirindex_destroy(dir); /* bucket array; wrappers freed above */
    kfree(dir);
  } else if (type == FS_SYMLINK) {
    kfree(node->device);
  }
  node->device = NULL;
}

// VFS Implementations

uint32_t ramfs_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                    uint8_t *buffer) {
  if (!node || !node->device)
    return 0;

  ramfs_file_t *file = (ramfs_file_t *)node->device;
  if (offset >= node->length)
    return 0;

  if (offset + size > node->length) {
    size = node->length - offset;
  }

  if (is_user_ptr((uint64_t)buffer)) {
    unsigned long uncopied = copy_to_user(buffer, file->data + offset, size);
    if (uncopied > 0) {
      uint32_t copied = size - (uint32_t)uncopied;
      return copied > 0 ? copied : (uint32_t)-14;
    }
  } else {
    memcpy(buffer, file->data + offset, size);
  }
  return size;
}

static uint8_t *ramfs_alloc_buffer(ramfs_file_t *file, uint32_t req_cap, uint32_t *out_cap, uint8_t *out_is_pmm) {
  if (file->data_is_pmm || req_cap >= 4096) {
    uint32_t aligned_cap = (req_cap + 4095) & ~4095U;
    if (aligned_cap < 4096)
      aligned_cap = 4096;
    size_t pages = aligned_cap / 4096;
    void *phys = pmm_alloc_pages(pages);
    if (phys) {
      uint64_t hhdm = pmm_get_hhdm_offset();
      *out_cap = aligned_cap;
      *out_is_pmm = 1;
      uint8_t *data = (uint8_t *)((uint64_t)phys + hhdm);
      /* RAM may return recycled frames. Files expose every byte below their
       * length, including sparse gaps created by writes at a nonzero offset,
       * and memfd mappings can expose the unused tail of this allocation. */
      memset(data, 0, aligned_cap);
      return data;
    }
  }

  *out_cap = req_cap;
  *out_is_pmm = 0;
  uint8_t *data = (uint8_t *)kmalloc(req_cap);
  if (data)
    memset(data, 0, req_cap);
  return data;
}

uint32_t ramfs_write(vfs_node_t *node, uint32_t offset, uint32_t size,
                     uint8_t *buffer) {
  if (!node || !node->device || !buffer)
    return (uint32_t)-14;
  if (size == 0)
    return 0;

  ramfs_file_t *file = (ramfs_file_t *)node->device;

  // Auto-resize buffer if needed
  if (offset + size > file->capacity) {
    uint32_t req_cap = (offset + size) * 2; // Double the required size
    if (req_cap < 512)
      req_cap = 512;
    if ((node->flags & FS_TYPE_MASK) == FS_PIPE) {
      if (req_cap > 65536)
        req_cap = 65536;
      if (offset + size > req_cap)
        req_cap = offset + size;
    }

    uint32_t new_cap = 0;
    uint8_t new_is_pmm = 0;
    uint8_t *new_data = ramfs_alloc_buffer(file, req_cap, &new_cap, &new_is_pmm);
    if (!new_data)
      return (uint32_t)-12; // ENOMEM: propagate instead of zero-write

    if (file->data) {
      uint32_t copy_len = node->length < file->capacity ? node->length : file->capacity;
      memcpy(new_data, file->data, copy_len);
      ramfs_free_file_data(file);
    }
    file->data = new_data;
    file->capacity = new_cap;
    file->data_is_pmm = new_is_pmm;
  }

  /* POSIX file writes leave a zero-filled hole when they start past EOF.
   * This also matters after a truncate shrinks a file without releasing its
   * capacity: bytes left behind by the old contents must not reappear. */
  if (offset > node->length)
    memset(file->data + node->length, 0, offset - node->length);

  if (is_user_ptr((uint64_t)buffer)) {
    unsigned long uncopied = copy_from_user(file->data + offset, buffer, size);
    if (uncopied > 0) {
      uint32_t copied = size - (uint32_t)uncopied;
      if (offset + copied > node->length) {
        node->length = offset + copied;
      }
      return copied > 0 ? copied : (uint32_t)-14;
    }
  } else {
    memcpy(file->data + offset, buffer, size);
  }
  if (offset + size > node->length) {
    node->length = offset + size;
  }

  return size;
}

int ramfs_truncate(vfs_node_t *node, uint32_t new_len) {
  if (!node || (node->flags & FS_TYPE_MASK) != FS_FILE || !node->device)
    return -1;

  ramfs_file_t *file = (ramfs_file_t *)node->device;
  if (new_len == 0) {
    if (file->data) {
      ramfs_free_file_data(file);
    }
    node->length = 0;
    return 0;
  }

  if (new_len > file->capacity) {
    uint32_t new_cap = 0;
    uint8_t new_is_pmm = 0;
    uint8_t *new_data = ramfs_alloc_buffer(file, new_len, &new_cap, &new_is_pmm);
    if (!new_data)
      return -12; // ENOMEM: -1 would surface as EPERM in userspace
    if (file->data) {
      uint32_t copy_len = node->length < file->capacity ? node->length : file->capacity;
      memcpy(new_data, file->data, copy_len);
      ramfs_free_file_data(file);
    }
    if (new_cap > node->length)
      memset(new_data + node->length, 0, new_cap - node->length);
    file->data = new_data;
    file->capacity = new_cap;
    file->data_is_pmm = new_is_pmm;
  } else if (new_len > node->length) {
    memset(file->data + node->length, 0, new_len - node->length);
  }

  node->length = new_len;
  return 0;
}

int ramfs_fallocate(vfs_node_t *node, int mode, uint32_t offset, uint32_t len) {
  if (!node || (node->flags & FS_TYPE_MASK) != FS_FILE || !node->device)
    return -1;

  if (mode & ~FALLOC_FL_KEEP_SIZE)
    return -95;
  ramfs_file_t *file = (ramfs_file_t *)node->device;
  uint64_t needed64 = (uint64_t)offset + (uint64_t)len;
  if (needed64 > 0xFFFFFFFFULL)
    return -1;
  uint32_t needed = (uint32_t)needed64;

  klog_debugf("[RAMFS] fallocate node=%s mode=%llu offset=%llu len=%llu old_len=%llu old_cap=%llu old_pmm=%llu needed=%llu\n",
              node->name, (unsigned long long)mode, (unsigned long long)offset,
              (unsigned long long)len, (unsigned long long)node->length,
              (unsigned long long)file->capacity, (unsigned long long)file->data_is_pmm,
              (unsigned long long)needed);

  if (needed > file->capacity) {
    uint32_t new_cap = 0;
    uint8_t new_is_pmm = 0;
    uint8_t *new_data = ramfs_alloc_buffer(file, needed, &new_cap, &new_is_pmm);
    if (!new_data)
      return -12; // ENOMEM: -1 would surface as EPERM in userspace
    if (file->data) {
      uint32_t copy_len = node->length < file->capacity ? node->length : file->capacity;
      memcpy(new_data, file->data, copy_len);
      ramfs_free_file_data(file);
    }
    // Zero initialize new capacity range
    if (new_cap > node->length)
      memset(new_data + node->length, 0, new_cap - node->length);
    file->data = new_data;
    file->capacity = new_cap;
    file->data_is_pmm = new_is_pmm;
  }

  // mode 1 is FALLOC_FL_KEEP_SIZE
  if (!(mode & 0x01)) {
    if (needed > node->length) {
      node->length = needed;
    }
  }

  return 0;
}
