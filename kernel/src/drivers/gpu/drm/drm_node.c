#include "drm_internal.h"

static vfs_node_t *drm_open_instance(vfs_node_t *metadata);

/* ── mmap — resolve GEM offset to physical pages ─────────────────────────── */

static uint64_t drm_vfs_mmap(vfs_node_t *node, uint64_t addr, uint64_t length,
                             uint64_t prot, uint64_t flags, uint64_t offset) {
  (void)flags;
  (void)prot;
  struct drm_file *file = node_to_file(node);
  if (!file || length == 0)
    return (uint64_t)-1;
  if (offset & 0x2000000000000000ULL) {
#ifdef LINUXKPI_LINUX_IMPORTED
    uint32_t global_handle = (uint32_t)((offset & ~0x2000000000000000ULL) >> 32);
    struct drm_gem_object *obj = NULL;
    spinlock_acquire(&file->lock);
    for (uint32_t i = 1; i < file->handle_high_water; i++) {
      struct drm_gem_object *c = ascentdrm_file_handle_peek(file, i);
      if (c && c->prime_buffer && c->handle == global_handle) {
        obj = c;
        ascentdrm_gem_get(obj);
        break;
      }
    }
    spinlock_release(&file->lock);
    if (!obj)
      return (uint64_t)-1;
    uint64_t result = linuxkpi_prime_mmap(obj->prime_buffer, addr, length,
                                         prot, flags, (uint32_t)offset);
    if (ascentdrm_gem_put_last(obj))
      ascentdrm_gem_object_free(obj->dev, obj);
    return result;
#else
    return (uint64_t)-1;
#endif
  }
  uint64_t tag = offset & DRM_GEM_MMAP_TAG ? DRM_GEM_MMAP_TAG :
                 offset & DRM_GEM_MMAP_COMPAT_TAG ? DRM_GEM_MMAP_COMPAT_TAG : 0;
  if (!tag)
    return (uint64_t)-1;
  uint64_t phys = offset & ~tag;

  /* Resolve the opaque MAP_DUMB token to an object owned by this DRM file. */
  enum drm_gem_cache_mode cache_mode = DRM_GEM_CACHE_WB;
  struct drm_gem_object *mapped_obj = NULL;
  uint64_t mapped_offset = 0;
  bool found = false;
  spinlock_acquire(&file->lock);
  for (uint32_t i = 1; i < file->handle_high_water; i++) {
    struct drm_gem_object *candidate = ascentdrm_file_handle_peek(file, i);
    if (!candidate || phys < candidate->phys_addr)
      continue;
    uint64_t object_offset = phys - candidate->phys_addr;
    /* A scatter-gather object's token is its first page; the interval
     * [phys_addr, phys_addr + size) is fictional and overlaps unrelated
     * memory. Range-matching it resolved one virgl BO's mmap to another
     * BO, so the client wrote into foreign (later freed) pages: corrupted
     * renders and PMM free-list corruption. Only an exact token hits. */
    if (candidate->sg_pages && object_offset != 0)
      continue;
    if (object_offset <= candidate->size &&
        length <= candidate->size - object_offset) {
      cache_mode = candidate->cache_mode;
      found = true;
      mapped_obj = candidate;
      mapped_offset = object_offset;
      break;
    }
  }
  if (!found && file->hw_fb_gem && phys >= file->hw_fb_gem->phys_addr) {
    uint64_t object_offset = phys - file->hw_fb_gem->phys_addr;
    if (object_offset <= file->hw_fb_gem->size &&
        length <= file->hw_fb_gem->size - object_offset) {
      cache_mode = file->hw_fb_gem->cache_mode;
      found = true;
      mapped_obj = file->hw_fb_gem;
      mapped_offset = object_offset;
    }
  }
  spinlock_release(&file->lock);
  if (!found)
    return (uint64_t)-1;
  uint64_t vaddr = addr;
  if (vaddr == 0) {
    extern uint64_t mm_alloc_mmap_region(uint64_t length);
    vaddr = mm_alloc_mmap_region(length);
    if (vaddr == 0)
      vaddr = 0x500000000000ULL + (offset & 0xFFFFFFF);
  }
  if (vaddr == 0)
    return (uint64_t)-1;

  uint64_t page_flags = PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_RW;
  if (cache_mode == DRM_GEM_CACHE_WC)
    page_flags |= PAGE_FLAG_PWT | PAGE_FLAG_PCD | PAGE_FLAG_PAT;
  uint32_t num_pages = (length + 4095) / 4096;
  uint64_t *pml4 = vmm_get_active_pml4();
  for (uint32_t i = 0; i < num_pages; i++) {
    uint64_t page_offset = mapped_offset + (uint64_t)i * 4096;
    uint64_t page_phys = mapped_obj->get_page_phys
        ? mapped_obj->get_page_phys(mapped_obj, (uint32_t)(page_offset / 4096))
        : mapped_obj->phys_addr + page_offset;
    if (!page_phys || !vmm_map_page(pml4, vaddr + (uint64_t)i * 4096,
                                    page_phys, page_flags)) {
      /* Undo this call's PTEs and their references: no VMA will exist to
       * tear them down. */
      for (uint32_t j = 0; j < i; j++) {
        uint64_t va = vaddr + (uint64_t)j * 4096;
        uint64_t mapped = vmm_virt_to_phys(pml4, va) & PAGE_MASK;
        vmm_unmap_page(pml4, va);
        if (mapped && pmm_is_managed(mapped))
          pmm_free_page((void *)mapped);
      }
      return (uint64_t)-1;
    }
    /* Each PTE owns a PMM reference (mmap_shared/private_pmm_refs on the
     * client node), as Linux pins a GEM object for the VMA's lifetime.
     * Without it, GEM_CLOSE before munmap returned live-mapped frames to the
     * PMM; the client kept writing through the stale PTEs into whatever
     * reused them (free-list headers, other processes' heaps). */
    if (pmm_is_managed(page_phys))
      pmm_incref((void *)page_phys);
  }
  return vaddr;
}

/* ── poll / read — per-client event queue ────────────────────────────────── */

static int drm_poll(struct vfs_node *node, int events) {
  struct drm_file *file = node_to_file(node);
  int revents = (0x0004 | 0x0100); /* POLLOUT | POLLWRNORM always */
  if (file) {
    spinlock_acquire(&file->lock);
    if (!list_empty(&file->event_queue))
      revents |= (0x0001 | 0x0040); /* POLLIN | POLLRDNORM */
    spinlock_release(&file->lock);
  }
  return revents & events;
}

static uint32_t drm_read(struct vfs_node *node, uint32_t offset,
                         uint32_t length, uint8_t *buffer) {
  struct drm_file *file = node_to_file(node);
  (void)offset;
  if (!file)
    return 0;

  if (!length)
    return 0;
  spinlock_acquire(&file->lock);
  while (list_empty(&file->event_queue)) {
    if (node->flags & FS_NONBLOCK) {
      spinlock_release(&file->lock);
      return (uint32_t)-11; /* EAGAIN, not EOF or a blocking wait */
    }
    struct thread *current = sched_get_current();
    if (current && thread_has_pending_signal(current)) {
      spinlock_release(&file->lock);
      return (uint32_t)-4; /* EINTR */
    }
    wait_queue_entry_t entry = {.thread = current, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
    if (current)
      current->state = THREAD_BLOCKED;
    /* file->lock held across add+recheck: event delivery takes the same
     * lock before waking, so no wake can slip between. */
    wait_queue_add(&file->event_wq, &entry);
    if (!list_empty(&file->event_queue)) {
      if (current)
        current->state = THREAD_RUNNING;
      spinlock_release(&file->lock);
      wait_queue_remove(&file->event_wq, &entry);
      if (current && current->state == THREAD_BLOCKED)
        current->state = THREAD_RUNNING;
      spinlock_acquire(&file->lock);
      continue;
    }
    spinlock_release(&file->lock);
    sched_yield();
    wait_queue_remove(&file->event_wq, &entry);
    if (current && current->state == THREAD_BLOCKED)
      current->state = THREAD_RUNNING;
    spinlock_acquire(&file->lock);
  }

  struct drm_pending_event *e =
      list_first_entry(&file->event_queue, struct drm_pending_event, list);
  uint32_t event_size = e->event.base.length;
  if (length < event_size) {
    spinlock_release(&file->lock);
    return 0;
  }
  memcpy(buffer, &e->event, event_size);
  list_del(&e->list);
  struct drm_pending_event *heap_event;
  ascentdrm_event_release_locked(file, e, &heap_event);
  spinlock_release(&file->lock);
  kfree(heap_event);
  return event_size;
}

/* ── Per-client node factory and lookup metadata ───────────────────── */
/*
 * finddir() is also called by getdents64() merely to determine d_type and by
 * stat-family path resolution. It must therefore not allocate per-open state.
 * Mesa scans /dev/dri several times before choosing a device; allocating a
 * drm_file here leaked every scan because no fd existed to release it.
 */
static vfs_node_t drm_card_metadata_node;
static int ascentdrm_card_minor = 0;
static char ascentdrm_card_name[16] = "card0";
static bool ascentdrm_card_registered;
static int virgl_render_minor = -1;
static void *drm_render_open(void *metadata) {
  (void)metadata;
  vfs_node_t *node = ascentdrm_create_client_node();
  if (node) {
    struct drm_file *file = node->device;
    file->is_master = 0; file->is_render = true;
    node->inode = (226U << 8) | virgl_render_minor;
    snprintf(node->name, sizeof(node->name), "renderD%d", virgl_render_minor);
  }
  return node;
}

static struct dirent *drm_dri_readdir(vfs_node_t *dir, uint64_t index) {
  struct dirent *entry = vfs_readdir_buffer();

  memset(entry, 0, sizeof(*entry));
  if (index == 0) {
    strcpy(entry->name, ".");
    entry->ino = dir->inode;
    entry->d_type = DT_DIR;
  } else if (index == 1) {
    strcpy(entry->name, "..");
    entry->ino = dir->inode;
    entry->d_type = DT_DIR;
  } else if (ascentdrm_card_registered && index == 2) {
    strcpy(entry->name, ascentdrm_card_name);
    entry->ino = (226U << 8) | (uint32_t)ascentdrm_card_minor;
    entry->d_type = DT_CHR;
  } else {
    /* Minors registered by the imported DRM core (dri/card0,
     * dri/renderD128, ...) live in the LinuxKPI dynamic devnode registry. */
    uint32_t rdev = 0;
    uint64_t reg_idx = ascentdrm_card_registered ? (index - 3) : (index - 2);
    const char *name = asc_vfs_devnode_name_at("dri", reg_idx, &rdev);
    if (!name)
      return NULL;
    strncpy(entry->name, name, sizeof(entry->name) - 1);
    entry->name[sizeof(entry->name) - 1] = '\0';
    entry->ino = rdev;
    entry->d_type = DT_CHR;
  }

  return entry;
}

/* /dev/dri is a ramfs directory whose lookups this file overrides. Keep the
 * original so ordinary children (udev's /dev/dri/by-path and the symlinks in
 * it) stay reachable: without the fallback they are created in the index but
 * invisible to lookup, and mkdir cannot tell that the name already exists. */
static vfs_node_t *(*drm_dri_base_finddir)(vfs_node_t *, char *);

static vfs_node_t *drm_dri_finddir(vfs_node_t *dir, char *name) {
  if (ascentdrm_card_registered && strcmp(name, ascentdrm_card_name) == 0)
    return &drm_card_metadata_node;

  vfs_node_t *dev = (vfs_node_t *)asc_vfs_devnode_lookup("dri", name);
  if (dev)
    return dev;
  return drm_dri_base_finddir ? drm_dri_base_finddir(dir, name) : NULL;
}

/* Create /dev/dri and hook the dynamic LinuxKPI devnode registry into it.
 * Called whether ascentdrm registers its own card or is suppressed in favor
 * of an imported hardware DRM driver (i915/amdgpu/nouveau). */
static void drm_dri_ensure_dir(void) {
  vfs_node_t *dev_dir = vfs_resolve_path("/dev");
  if (!dev_dir)
    return;
  vfs_mkdir(dev_dir, "dri", 0755);
  vfs_node_t *dri_dir = vfs_resolve_path("/dev/dri");
  if (!dri_dir)
    return;

  /* Keep enumeration consistent with the dynamic per-open node factory.
   * Mesa scans /dev/dri before opening a preferred KMS/render device. */
  dri_dir->flags |= FS_DENTRY_NOCACHE;
  if (dri_dir->finddir != drm_dri_finddir)
    drm_dri_base_finddir = dri_dir->finddir;
  dri_dir->readdir = drm_dri_readdir;
  dri_dir->finddir = drm_dri_finddir;
}

static vfs_node_t *drm_alloc_client_node(void) {

  /* Allocate per-client drm_file */
  struct drm_file *file = ascentdrm_file_alloc(&global_ascentdrm_dev);
  if (!file)
    return NULL;

  /* Allocate a fresh non-persistent clone node */
  vfs_node_t *clone = kmalloc(sizeof(vfs_node_t));
  if (!clone) {
    ascentdrm_file_free(file);
    return NULL;
  }
  vfs_node_init(clone);
  strcpy(clone->name, ascentdrm_card_name);
  clone->flags = FS_CHARDEV | FS_POLL_NOTIFIES; /* non-persistent: freed when refcount→0 */
  clone->mask = 0666;
  clone->inode = (226U << 8) | (uint32_t)ascentdrm_card_minor; /* makedev(226,N) — DRM major:minor */
  clone->device = file;            /* ← per-client state */
  clone->ioctl = drm_drm_ioctl;
  clone->mmap = drm_vfs_mmap;
  /* Native GEM mappings pin their frames per PTE (see drm_vfs_mmap). PRIME
   * mappings go through Linux f_op->mmap and carry linux_vma, which the
   * teardown paths treat as reference-free. */
  clone->mmap_shared_pmm_refs = true;
  clone->mmap_private_pmm_refs = true;
  clone->open = drm_drm_open;
  clone->close = drm_close;
  clone->read = drm_read;
  clone->poll = drm_poll;
  clone->wait_queue = &file->event_wq;
  clone->refcount = 0; /* first vfs_open() creates the fd reference */

  return clone;
}
vfs_node_t *ascentdrm_create_client_node(void) {
  return drm_alloc_client_node();
}

bool ascentdrm_is_card_node(vfs_node_t *node) {
  return node == &drm_card_metadata_node;
}

/* ── Init ────────────────────────────────────────────────────────────────── */

void ascentdrm_init(void) {
  memset(&global_ascentdrm_dev, 0, sizeof(struct drm_device));
  global_ascentdrm_dev.name = "card0";
  global_ascentdrm_dev.next_gem_handle = 1;
  global_ascentdrm_dev.next_kms_id = 1000;
  global_ascentdrm_dev.next_blob_id = 1;
  global_ascentdrm_dev.next_prime_id = 1;
  spinlock_init(&global_ascentdrm_dev.lock);
  INIT_LIST_HEAD(&global_ascentdrm_dev.gem_objects);
  INIT_LIST_HEAD(&global_ascentdrm_dev.kms_objects);
  INIT_LIST_HEAD(&global_ascentdrm_dev.event_queue);
  INIT_LIST_HEAD(&global_ascentdrm_dev.blob_objects);
  INIT_LIST_HEAD(&global_ascentdrm_dev.file_list);
  wait_queue_init(&global_ascentdrm_dev.event_wq);
  ascentdrm_kms_init(&global_ascentdrm_dev);

  /* Bridge hardware framebuffer as a global GEM object */
  void *fb_base = fb_get_base();
  if (fb_base) {
    uint64_t fb_phys =
        vmm_virt_to_phys(vmm_get_active_pml4(), (uint64_t)fb_base);
    size_t fb_size = fb_get_height() * fb_get_pitch();
    struct drm_gem_object *fb_obj = kmalloc(sizeof(struct drm_gem_object));
    if (fb_obj) {
      memset(fb_obj, 0, sizeof(struct drm_gem_object));
      fb_obj->dev = &global_ascentdrm_dev;
      fb_obj->size = fb_size;
      fb_obj->phys_addr = fb_phys;
      fb_obj->virt_addr = fb_base;
      fb_obj->cache_mode = DRM_GEM_CACHE_WC;
      __atomic_store_n(&fb_obj->refcount, 1, __ATOMIC_RELAXED);
      fb_obj->handle = 0xF0B0;
      spinlock_acquire(&global_ascentdrm_dev.lock);
      list_add_tail(&fb_obj->list, &global_ascentdrm_dev.gem_objects);
      spinlock_release(&global_ascentdrm_dev.lock);
      kprintf("%s", ("[DRM] Bridged HW framebuffer to GEM handle 0xF0B0\n"));
    }
  }
}

int ascentdrm_get_card_minor(void) { return ascentdrm_card_minor; }
bool ascentdrm_is_card_registered(void) { return ascentdrm_card_registered; }

void ascentdrm_register_vfs(void) {
#ifdef LINUXKPI_LINUX_IMPORTED
  extern int linuxkpi_ascentdrm_primary_reserve(void);
  extern int linuxkpi_drm_modeset_registered(void);
  /* A probed hardware DRM device (i915/amdgpu/nouveau) owns the display
   * pipe; the firmware GOP framebuffer it displaced must not also appear
   * as a competing card with a connected connector. The virtio GPU hooks
   * bind through this driver, so it stays when virtio is the backend.
   * When the hardware probe failed, no primary minor is registered and
   * the firmware card remains as the fallback. */
  if (!virtio_gpu_is_initialized() && linuxkpi_drm_modeset_registered()) {
    drm_dri_ensure_dir();
    kprintf("[DRM] Firmware framebuffer card suppressed; hardware DRM present\n");
    return;
  }
  int reserved = linuxkpi_ascentdrm_primary_reserve();
  if (reserved >= 0)
    ascentdrm_card_minor = reserved;
#endif
  snprintf(ascentdrm_card_name, sizeof(ascentdrm_card_name), "card%d",
           ascentdrm_card_minor);
  global_ascentdrm_dev.name = ascentdrm_card_name;

  vfs_node_init(&drm_card_metadata_node);
  strcpy(drm_card_metadata_node.name, ascentdrm_card_name);
  drm_card_metadata_node.flags = FS_CHARDEV | FS_PERSISTENT;
  drm_card_metadata_node.mask = 0666;
  drm_card_metadata_node.inode = (226U << 8) | (uint32_t)ascentdrm_card_minor;
  drm_card_metadata_node.device = &global_ascentdrm_dev;
  drm_card_metadata_node.open_instance = drm_open_instance;
  drm_card_metadata_node.refcount = 1;

  drm_dri_ensure_dir();

  ascentdrm_card_registered = true;
  kprintf("[DRM] Registered /dev/dri/%s (per-client mode)\n", ascentdrm_card_name);
}
static vfs_node_t *drm_open_instance(vfs_node_t *metadata) {
  (void)metadata;
  return drm_alloc_client_node();
}

/* The Linux xarray allocator is initialized after native devfs. Reserve
 * a render minor only once LinuxKPI bring-up has completed. */
void ascentdrm_register_render_vfs(void) {
#ifdef LINUXKPI_LINUX_IMPORTED
  if (virtio_gpu_virgl_enabled()) {
    extern int linuxkpi_virgl_render_reserve(void);
    extern void linuxkpi_virgl_render_release(unsigned int);
    virgl_render_minor = linuxkpi_virgl_render_reserve();
    if (virgl_render_minor >= 0) {
      char name[24];
      snprintf(name, sizeof(name), "renderD%d", virgl_render_minor);
      if (asc_vfs_register_devnode_at("dri", name,
              (226U << 20) | virgl_render_minor, drm_render_open)) {
        linuxkpi_virgl_render_release(virgl_render_minor);
        virgl_render_minor = -1;
      } else {
        const struct pci_device *pci = virtio_gpu_pci_device();
        char bdf[24];
        snprintf(bdf, sizeof(bdf), "0000:%02x:%02x.%u", pci->bus, pci->slot, pci->func);
        asc_sysfs_drm_minor_add(asc_sysfs_dir_by_path("/sys/class/drm"),
            name, bdf, NULL, NULL, 226, virgl_render_minor);
      }
    }
  }
#endif
}
