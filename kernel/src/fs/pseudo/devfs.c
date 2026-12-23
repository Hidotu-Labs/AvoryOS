#include <ascension/fs/devfs.h>
#include <ascension/fs/fuse.h>
#include <ascension/drivers/ntsync/ntsync.h>
#include "drivers/timer/rtc.h"
#include "console/klog.h"
#include <ascension/fs/ramfs.h>
#include <ascension/fs/mount_namespace.h>
#include <ascension/fs/vfs.h>
#include "lib/string.h"
#include "lock/spinlock.h"
#include <ascension/mm/heap.h>

// Device Node Registry
// Keeps track of character device nodes so they persist across VFS lookups.

#define MAX_DEVICES 256

typedef struct {
  char name[64];
  vfs_node_t *node;
} device_entry_t;

static device_entry_t device_registry[MAX_DEVICES];
static int device_count = 0;
static spinlock_t device_registry_lock = SPINLOCK_INIT;
/* The ramfs directory mounted on /dev at boot (pinned, never freed). */
static vfs_node_t *devfs_root_dir;

bool devfs_is_ready(void) {
  return __atomic_load_n(&devfs_root_dir, __ATOMIC_ACQUIRE) != NULL;
}

bool devfs_is_root(vfs_node_t *dir) {
  return dir && devfs_root_dir && vfs_backing_node(dir) == devfs_root_dir;
}

static vfs_node_t *devfs_parent_for_name(const char *name, char *leaf,
                                         size_t leaf_size) {
  if (!name || !*name || !leaf || !leaf_size || name[0] == '/')
    return NULL;
  size_t len = strlen(name);
  if (len >= 64)
    return NULL;
  const char *slash = strrchr(name, '/');
  const char *base = slash ? slash + 1 : name;
  size_t base_len = strlen(base);
  if (!base_len || base_len >= leaf_size)
    return NULL;
  strcpy(leaf, base);

  char path[96] = "/dev";
  if (slash) {
    size_t parent_len = (size_t)(slash - name);
    if (!parent_len || parent_len + 6 >= sizeof(path))
      return NULL;
    strcat(path, "/");
    strncat(path, name, parent_len);
  }
  return vfs_resolve_path(path);
}

void devfs_register_node(const char *name, vfs_node_t *node) {
  if (!node)
    return;

  // Mark node as persistent so it doesn't get kfree'd during path resolution.
  node->flags |= FS_PERSISTENT;

  spinlock_acquire(&device_registry_lock);

  // Update existing entry if the name is already registered.
  for (int i = 0; i < device_count; i++) {
    if (strcmp(device_registry[i].name, name) == 0) {
      device_registry[i].node = node;
      spinlock_release(&device_registry_lock);
      goto mount_vfs;
    }
  }

  // Add new entry.
  if (device_count >= MAX_DEVICES) {
    spinlock_release(&device_registry_lock);
    return;
  }
  strncpy(device_registry[device_count].name, name, 63);
  device_registry[device_count].name[63] = '\0';
  device_registry[device_count].node = node;
  device_count++;
  spinlock_release(&device_registry_lock);

mount_vfs:
  // Mount slash-qualified names at their matching /dev subtree; ordinary
  // names stay directly under /dev. Wait until devfs_init() has mounted
  // devtmpfs on /dev so early async probes (ahci-init) never call
  // ramfs_mount_node() on the ext4 root /dev directory.
  if (devfs_is_ready()) {
    char leaf[64];
    vfs_node_t *dev_dir = devfs_parent_for_name(name, leaf, sizeof(leaf));
    if (dev_dir) {
      kprintf("%s", ("[VFS] Registering '"));
      kprintf("%s", ((char *)name));
      kprintf("%s", ("' in /dev\n"));
      ramfs_mount_node(dev_dir, node);
      vfs_close(dev_dir);
    } else {
      kprintf("%s", ("[VFS] Warning: /dev not found during registration of '"));
      kprintf("%s", ((char *)name));
      kprintf("%s", ("'\n"));
    }
  }
}

vfs_node_t *devfs_lookup(const char *name) {
  if (!name)
    return NULL;
  vfs_node_t *result = NULL;
  spinlock_acquire(&device_registry_lock);
  for (int i = 0; i < device_count; i++) {
    if (strcmp(device_registry[i].name, name) == 0) {
      result = device_registry[i].node;
      break;
    }
  }
  spinlock_release(&device_registry_lock);
  return result;
}

void devfs_unregister_node(const char *name, vfs_node_t *node) {
  if (!name || !*name)
    return;

  bool removed = false;
  spinlock_acquire(&device_registry_lock);
  for (int i = 0; i < device_count; i++) {
    if (strcmp(device_registry[i].name, name) == 0 &&
        (!node || device_registry[i].node == node)) {
      for (int j = i + 1; j < device_count; j++)
        device_registry[j - 1] = device_registry[j];
      device_count--;
      memset(&device_registry[device_count], 0,
             sizeof(device_registry[device_count]));
      removed = true;
      break;
    }
  }
  spinlock_release(&device_registry_lock);

  if (!removed)
    return;

  /* Names may be simple (/dev/foo) or class-relative aliases such as
   * snd/controlC1. Removing the matching tree entry invalidates cached path
   * lookups; any already-open vnode survives until its final close. */
  char basename[64];
  vfs_node_t *dir = devfs_parent_for_name(name, basename, sizeof(basename));
  if (!dir)
    return;
  vfs_node_t *current = vfs_finddir(dir, basename);
  if (current) {
    bool same = !node || vfs_backing_node(current) == vfs_backing_node(node);
    vfs_close(current);
    if (same)
      vfs_unlink(dir, basename);
  }
  vfs_close(dir);
}

// Character device helper
// Character devices are always created as virtual in-memory nodes, not
// persisted to ext2.

void devfs_setup_chardev(
    vfs_node_t *dir, const char *name,
    uint32_t (*read_fn)(struct vfs_node *, uint32_t, uint32_t, uint8_t *),
    uint32_t (*write_fn)(struct vfs_node *, uint32_t, uint32_t, uint8_t *),
    void (*open_fn)(struct vfs_node *), void (*close_fn)(struct vfs_node *),
    int (*poll_fn)(struct vfs_node *, int),
    int (*ioctl_fn)(struct vfs_node *, uint32_t, uint64_t),
    uint64_t (*mmap_fn)(struct vfs_node *, uint64_t, uint64_t, uint64_t,
                        uint64_t, uint64_t),
    void *device, uint32_t length, uint32_t rdev) {

  vfs_node_t *node = kmalloc(sizeof(vfs_node_t));
  if (!node)
    return;

  vfs_node_init(node);
  strncpy(node->name, name, VFS_NAME_MAX);
  node->flags = FS_CHARDEV | FS_PERSISTENT;
  node->mask = 0666;
  node->length = length;
  node->device = device;
  node->read = read_fn;
  node->write = write_fn;
  node->open = open_fn;
  node->close = close_fn;
  node->poll = poll_fn;
  node->ioctl = ioctl_fn;
  node->mmap = mmap_fn;
  node->inode = rdev;

  // Register in device registry for persistent lookups.
  devfs_register_node(name, node);

  // Also mount it in the VFS directory so it appears in ls.
  if (dir) {
    ramfs_mount_node(dir, node);
  }
}

// /dev/kmsg: accept kernel-log writes, serve the klog ring on read.
// Writes are "<prio>text" on Linux; AvoryOS logs the payload verbatim and
// returns size so writev() never sees a zero-write -> ENOSPC.
static uint32_t kmsg_write(struct vfs_node *node, uint32_t offset,
                           uint32_t size, uint8_t *buffer) {
  (void)node;
  (void)offset;
  if (!buffer || !size)
    return 0;
  for (uint32_t i = 0; i < size; i++)
    kprintf("%c", ((char)buffer[i]));
  return size;
}

static uint32_t kmsg_read(struct vfs_node *node, uint32_t offset,
                          uint32_t size, uint8_t *buffer) {
  (void)node;
  if (!buffer || !size)
    return 0;
  return klog_ring_read(offset, size, buffer);
}

void devfs_init(void) {
  if (!fs_root)
    return;
  vfs_node_t *dev_dir = vfs_resolve_path("/dev");
  if (dev_dir && !devfs_root_dir) {
    vfs_node_t *backing = vfs_backing_node(dev_dir);
    vfs_node_ref(backing);
    __atomic_store_n(&devfs_root_dir, backing, __ATOMIC_RELEASE);
  }
  if (!dev_dir)
    return;

  // Pre-populate standard /dev symlinks
  vfs_symlink(dev_dir, "fd", "/proc/self/fd");
  vfs_symlink(dev_dir, "stdin", "/proc/self/fd/0");
  vfs_symlink(dev_dir, "stdout", "/proc/self/fd/1");
  vfs_symlink(dev_dir, "stderr", "/proc/self/fd/2");

  // Pre-populate /dev/shm for POSIX shared memory and Chromium/Electron
  vfs_node_t *shm = vfs_finddir(dev_dir, "shm");
  if (!shm) {
    vfs_mkdir(dev_dir, "shm", 01777);
  } else {
    vfs_close(shm);
  }

  // /dev/kmsg: Linux accepts writes (e.g. "<6>message") into the kernel
  // ring buffer. Without a write handler vfs_write() returns 0 and writev()
  // reports "[WRITEV] zero write ... node=kmsg" + ENOSPC. Pre-register so
  // userspace mknod gets EEXIST and open/write hits this node.
  devfs_setup_chardev(dev_dir, "kmsg", kmsg_read, kmsg_write, NULL, NULL,
                      NULL, NULL, NULL, NULL, 0, 0);
  ntsync_init(dev_dir);
  rtc_devfs_init(dev_dir);

  vfs_close(dev_dir);
  fuse_init();
}
