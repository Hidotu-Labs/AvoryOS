#include "sysfs_internal.h"

#define SYSFS_MAGIC 0x62656572

int sysfs_statfs(vfs_node_t *node, struct statfs_buf *buf) {
  (void)node;
  if (!buf)
    return -1;
  buf->f_type = SYSFS_MAGIC;
  buf->f_bsize = 4096;
  buf->f_blocks = 0;
  buf->f_bfree = 0;
  buf->f_bavail = 0;
  buf->f_files = 0;
  buf->f_ffree = 0;
  buf->f_fsid[0] = 0;
  buf->f_fsid[1] = 0;
  buf->f_namelen = 255;
  buf->f_frsize = 4096;
  buf->f_flags = 0;
  return 0;
}

// GPU device path for netlink uevents
char sysfs_gpu_devpath[128] = "/devices/pci0000:00/0000:00:01.0/drm/card0";
char sysfs_gpu_connector_devpath[128] =
    "/devices/pci0000:00/0000:00:01.0/drm/card0/card0-HDMI-A-1";
char sysfs_gpu2_devpath[128] = "/devices/pci0000:00/0000:00:01.0/drm/card2";
vfs_node_t *net_class_root;
vfs_node_t *gpu_status_nodes[VIRTIO_GPU_MAX_SCANOUTS];
vfs_node_t *gpu_enabled_nodes[VIRTIO_GPU_MAX_SCANOUTS];
vfs_node_t *gpu_modes_nodes[VIRTIO_GPU_MAX_SCANOUTS];
vfs_node_t *gpu_dpms_nodes[VIRTIO_GPU_MAX_SCANOUTS];
vfs_node_t *sound_class_root;
vfs_node_t *sound_virtual_root;
vfs_node_t *sound_class_devices_root;
vfs_node_t *sysfs_dev_char_root;
vfs_node_t *sysfs_devices_root;
vfs_node_t *drm_class_root;
vfs_node_t *drm_class_devices_root;
/* Block roots, so block hot-plug can publish and remove entries after boot. */
vfs_node_t *block_class_root;
vfs_node_t *block_alias_root;
vfs_node_t *block_devnum_root;

/* ACPI S3 must be initiated by the BSP. The sysfs writer may be running on
 * an AP, so hand the operation to a BSP-pinned kernel thread and block the
 * writer until the resume path completes. */
static struct {
  spinlock_t lock;
  wait_queue_t waiters;
  bool busy;
  bool done;
  bool is_s4;
  int result;
} sysfs_s3_request = {
    .lock = SPINLOCK_INIT,
    .waiters = {.lock = SPINLOCK_INIT, .head = NULL},
};

#define SYSFS_S3_WORKER_STACK_SIZE (64u * 1024u)

static void sysfs_s3_request_worker(void) {
  int result = sysfs_s3_request.is_s4 ? power_s4_enter() : power_s3_enter();

  spinlock_acquire(&sysfs_s3_request.lock);
  sysfs_s3_request.result = result;
  sysfs_s3_request.done = true;
  spinlock_release(&sysfs_s3_request.lock);

  wait_queue_wake_all(&sysfs_s3_request.waiters);
}

static int sysfs_power_request_on_bsp(bool is_s4) {
  struct thread *waiter = sched_get_current();
  struct cpu_info *bsp = cpu_get_bsp();
  if (!waiter || !bsp)
    return -5;

  spinlock_acquire(&sysfs_s3_request.lock);
  if (sysfs_s3_request.busy) {
    spinlock_release(&sysfs_s3_request.lock);
    return -16;
  }
  sysfs_s3_request.busy = true;
  sysfs_s3_request.done = false;
  sysfs_s3_request.is_s4 = is_s4;
  sysfs_s3_request.result = 0;
  spinlock_release(&sysfs_s3_request.lock);

  struct thread *worker = sched_create_kernel_thread_sized(
      sysfs_s3_request_worker, bsp, false, SYSFS_S3_WORKER_STACK_SIZE);
  if (!worker) {
    spinlock_acquire(&sysfs_s3_request.lock);
    sysfs_s3_request.busy = false;
    spinlock_release(&sysfs_s3_request.lock);
    return -12;
  }
  strcpy(worker->comm, "s3-power");
  worker->cpu_affinity = 1ULL << bsp->cpu_id;
  sched_enqueue_thread(worker, bsp);

  wait_queue_entry_t entry = {.thread = waiter};
  for (;;) {
    spinlock_acquire(&sysfs_s3_request.lock);
    if (sysfs_s3_request.done) {
      int result = sysfs_s3_request.result;
      sysfs_s3_request.busy = false;
      spinlock_release(&sysfs_s3_request.lock);
      return result;
    }

    /* Register under the same lock the worker uses to publish completion, so
     * a fast resume cannot finish between the check and waiter registration. */
    waiter->state = THREAD_BLOCKED;
    wait_queue_add(&sysfs_s3_request.waiters, &entry);
    spinlock_release(&sysfs_s3_request.lock);

    sched_yield();
    waiter->state = THREAD_RUNNING;
    wait_queue_remove(&sysfs_s3_request.waiters, &entry);
  }
}

uint32_t sysfs_power_state_write(vfs_node_t *node, uint32_t offset,
                                        uint32_t size, uint8_t *buffer) {
  (void)node;
  if (offset != 0 || !buffer || size < 3 || size > 8)
    return (uint32_t)-22;

  bool is_mem = (size >= 3 && buffer[0] == 'm' && buffer[1] == 'e' &&
                 buffer[2] == 'm');
  bool is_disk = (size >= 4 && buffer[0] == 'd' && buffer[1] == 'i' &&
                  buffer[2] == 's' && buffer[3] == 'k');
  if (!is_mem && !is_disk)
    return (uint32_t)-22;

  uint32_t prefix = is_disk ? 4u : 3u;
  for (uint32_t i = prefix; i < size; i++)
    if (buffer[i] != '\n' && buffer[i] != '\r')
      return (uint32_t)-22;

  if (is_disk)
    hibernate_prepare();
  int result = sysfs_power_request_on_bsp(is_disk);
  if (result) {
    kprintf("%s", (is_disk ? "[S4] Hibernate request failed: "
                      : "[S3] Suspend request failed: "));
    kprintf("%llu", (unsigned long long)((uint64_t)(-(int64_t)result)));
    kprintf("%s", ("\n"));
    return (uint32_t)result;
  }
  return size;
}

/* Shell redirection opens sysfs attributes with O_TRUNC, which has nothing to
 * erase in a control file. */
int sysfs_power_state_truncate(vfs_node_t *node, uint32_t size) {
  (void)node;
  return size == 0 ? 0 : -22;
}

/* /sys/power/{state,disk,resume,resume_offset}. logind decides from these
 * whether to offer hibernation, so "disk" is listed only while it would work. */
uint32_t sysfs_power_read(vfs_node_t *node, uint32_t offset,
                                 uint32_t size, uint8_t *buffer) {
  char buf[32];
  if (!strcmp(node->name, "state")) {
    strcpy(buf, hibernate_available() ? "mem disk\n" : "mem\n");
  } else if (!strcmp(node->name, "disk")) {
    strcpy(buf, !acpi_s4_supported()          ? "[shutdown]\n"
                : hibernate_mode_is_platform() ? "[platform] shutdown\n"
                                               : "platform [shutdown]\n");
  } else {
    uint32_t major = 0, minor = 0;
    (void)hibernate_target_devnum(&major, &minor);
    snprintf(buf, sizeof(buf), "%u:%u\n", major, minor);
  }
  uint32_t len = (uint32_t)strlen(buf);
  if (offset >= len)
    return 0;
  if (size > len - offset)
    size = len - offset;
  memcpy(buffer, buf + offset, size);
  return size;
}

uint32_t sysfs_power_disk_write(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer) {
  (void)node;
  uint32_t len = size;
  if (len && buffer[len - 1] == '\n')
    len--;
  if (offset != 0 || len != 8)
    return (uint32_t)-22;
  bool platform = !memcmp(buffer, "platform", 8);
  if (!platform && memcmp(buffer, "shutdown", 8))
    return (uint32_t)-22;
  int ret = hibernate_set_mode_platform(platform);
  return ret ? (uint32_t)ret : size;
}

void u64_to_dec(uint64_t val, char *buf) {
  if (val == 0) {
    buf[0] = '0';
    buf[1] = '\0';
    return;
  }
  char tmp[24];
  int i = 0;
  while (val > 0) {
    tmp[i++] = '0' + (val % 10);
    val /= 10;
  }
  int j = 0;
  while (i > 0)
    buf[j++] = tmp[--i];
  buf[j] = '\0';
}

// Create a directory under parent and return the new node.
vfs_node_t *sysfs_mkdir(vfs_node_t *parent, const char *name) {
  vfs_node_t *existing = parent ? vfs_finddir(parent, (char *)name) : NULL;
  if (existing) {
    bool is_dir = (existing->flags & FS_TYPE_MASK) == FS_DIRECTORY;
    /* Return a borrowed tree handle, matching the newly created case. */
    vfs_close(existing);
    return is_dir ? existing : NULL;
  }

  vfs_node_t *dir = kmalloc(sizeof(vfs_node_t));
  if (!dir)
    return NULL;
  vfs_node_init(dir);
  strncpy(dir->name, name, VFS_NAME_MAX);
  dir->flags = FS_DIRECTORY | FS_PERSISTENT;
  dir->mask = 0555;
  ramfs_mount_on(dir);
  ramfs_mount_node(parent, dir);
  vfs_dentry_invalidate(parent, name);
  return dir;
}

// Symlink read callback — target stored in node->ptr (cast to char *)
int sysfs_readlink_cb(vfs_node_t *node, char *buf, uint32_t size) {
  if (!node || !node->ptr || !buf || size == 0)
    return -1;
  const char *target = (const char *)node->ptr;
  uint32_t len = (uint32_t)strlen(target);
  if (len > size)
    len = size;
  memcpy(buf, target, len);
  return (int)len;
}
