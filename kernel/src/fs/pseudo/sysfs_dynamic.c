#include "sysfs_internal.h"

/* ── dynamic class/device/attribute nodes (LinuxKPI device core) ─────────── */

/* Dynamic sysfs nodes created by the LinuxKPI bridge.  `impl` carries a magic
 * so the removal path (asc_sysfs_remove/sysfs_remove_children) can release the
 * context and the record before the ramfs core frees the node — ramfs_unlink()
 * would otherwise mistake node->device for a ramfs_file_t. */
#define SYSFS_DYN_ATTR_MAGIC 0x53444154u /* "SDAT" */
#define SYSFS_DYN_BIN_MAGIC 0x5344424Eu  /* "SDB N" */

static bool sysfs_child_exists(vfs_node_t *dir, const char *name);

// Helpers

static const struct pci_device *sysfs_display_pci(bool amd) {
  const struct pci_device *native = virtio_gpu_pci_device();
  const struct pci_device *first = NULL;
  for (uint32_t i = 0; i < pci_get_device_count(); i++) {
    struct pci_device *pd = asc_pci_get_device(i);
    if (!pd || pd->class_code != 0x03)
      continue;
    if (!first)
      first = pd;
    if (amd && pd->vendor_id == 0x1002)
      return pd;
  }
  return native ? native : first;
}

static void sysfs_display_address(char *buf, size_t size,
                                  const struct pci_device *pci) {
  if (pci)
    snprintf(buf, size, "0000:%02x:%02x.%u", pci->bus, pci->slot, pci->func);
  else
    snprintf(buf, size, "0000:00:01.0");
}

static const struct vfs_node_ops sysfs_dyn_ops = {
    .truncate = sysfs_dyn_truncate,
    .chmod = sysfs_dyn_chmod,
    .chown = sysfs_dyn_chown,
};

static uint32_t sysfs_dyn_bin_write(vfs_node_t *node, uint32_t offset,
                                    uint32_t size, uint8_t *buffer) {
  struct sysfs_dyn_bin *bin = node ? (struct sysfs_dyn_bin *)node->device : NULL;
  char *tmp;
  int ret;

  if (!bin || !bin->write || !size)
    return 0;
  tmp = kmalloc((size_t)size + 1);
  if (!tmp)
    return 0;
  memcpy(tmp, buffer, size);
  tmp[size] = '\0';
  ret = bin->write(bin->ctx, offset, tmp, size);
  kfree(tmp);
  return ret < 0 ? 0 : size;
}

void *asc_sysfs_class_dir(const char *name) {
  vfs_node_t *class_root;
  vfs_node_t *dir;

  if (!name)
    return NULL;
  class_root = vfs_resolve_path("/sys/class");
  if (!class_root)
    return NULL;
  dir = sysfs_mkdir(class_root, name);
  vfs_close(class_root);
  return dir;
}

void *asc_sysfs_device_dir(void *class_dir, const char *dev_name) {
  if (!class_dir || !dev_name || !*dev_name)
    return NULL;
  return sysfs_mkdir((vfs_node_t *)class_dir, dev_name);
}

/* Release the bridge record attached to a dynamic node before the ramfs core
 * frees the node itself.  Plain sysfs files (ramfs_file_t) are left alone. */
static void sysfs_dyn_node_release(vfs_node_t *child) {
  if (!child)
    return;

  if (child->impl == SYSFS_DYN_ATTR_MAGIC) {
    struct sysfs_dyn_attr *a = child->device;

    if (a) {
      if (a->release)
        a->release(a->ctx);
      kfree(a);
    }
    child->device = NULL;
  } else if (child->impl == SYSFS_DYN_BIN_MAGIC) {
    struct sysfs_dyn_bin *b = child->device;

    if (b) {
      if (b->release)
        b->release(b->ctx);
      kfree(b);
    }
    child->device = NULL;
  }
}

static void sysfs_remove_file_child(vfs_node_t *dir, vfs_node_t *child) {
  sysfs_dyn_node_release(child);
  vfs_unlink(dir, child->name);
}

static void sysfs_remove_children(vfs_node_t *dir) {
  for (;;) {
    bool removed = false;
    uint64_t cookie = 0;
    struct dirent *de;

    while ((de = vfs_readdir(dir, cookie)) != NULL) {
      cookie = de->d_off;
      char name[VFS_NAME_MAX + 1];
      vfs_node_t *child;

      if (strcmp(de->name, ".") == 0 || strcmp(de->name, "..") == 0) {
        continue;
      }
      /* Copy before anything can recurse: ramfs_readdir returns a shared
       * static dirent, and removing a subdirectory reads it again. */
      strncpy(name, de->name, sizeof(name) - 1);
      name[sizeof(name) - 1] = '\0';

      child = vfs_finddir(dir, name);
      if (!child) {
        continue;
      }
      if ((child->flags & FS_TYPE_MASK) == FS_DIRECTORY) {
        sysfs_remove_children(child);
        vfs_rmdir(dir, name);
      } else {
        sysfs_remove_file_child(dir, child);
      }
      vfs_close(child);
      removed = true;
      break; /* enumeration shifted; restart from the first entry */
    }
    if (!removed)
      break;
  }
}

void asc_sysfs_remove(void *dir, const char *name) {
  vfs_node_t *d = dir;
  vfs_node_t *child;

  if (!d || !name)
    return;
  child = vfs_finddir(d, (char *)name);
  if (!child)
    return;
  if ((child->flags & FS_TYPE_MASK) == FS_DIRECTORY) {
    sysfs_remove_children(child);
    vfs_rmdir(d, (char *)name);
  } else {
    sysfs_remove_file_child(d, child);
  }
  vfs_close(child);
}

static vfs_node_t *sysfs_drm_minor_parent(const char *pci_bdf,
                                         const char *parent_bus,
                                         const char *parent_name) {
  char path[128];
  vfs_node_t *parent;

  if (pci_bdf) {
    snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s", pci_bdf);
    parent = asc_sysfs_dir_by_path(path);
  } else {
    /* Software DRM devices still have a real parent (e.g. faux/vkms or
     * faux/vgem). Keep each device's minors together, without grouping
     * unrelated virtual GPUs into one render-device directory. */
    vfs_node_t *devices = asc_sysfs_dir_by_path("/sys/devices");
    vfs_node_t *bus = sysfs_mkdir(devices, parent_bus);
    parent = sysfs_mkdir(bus, parent_name);
    vfs_node_t *bus_root = asc_sysfs_dir_by_path("/sys/bus");
    vfs_node_t *bus_dir = sysfs_mkdir(bus_root, parent_bus);
    vfs_node_t *bus_devices = sysfs_mkdir(bus_dir, "devices");
    snprintf(path, sizeof(path), "/sys/bus/%s", parent_bus);
    sysfs_symlink(parent, "subsystem", path);
    snprintf(path, sizeof(path), "/sys/devices/%s/%s", parent_bus, parent_name);
    sysfs_symlink(bus_devices, parent_name, path);
  }
  return parent ? sysfs_mkdir(parent, "drm") : NULL;
}

void *asc_sysfs_drm_minor_add(void *class_dir, const char *name,
                             const char *pci_bdf, const char *parent_bus,
                             const char *parent_name, unsigned int major,
                             unsigned int minor) {
  vfs_node_t *parent = sysfs_drm_minor_parent(pci_bdf, parent_bus, parent_name);
  vfs_node_t *char_dir = asc_sysfs_dir_by_path("/sys/dev/char");
  vfs_node_t *devices;
  vfs_node_t *node;
  char target[192], value[192], number[32];

  if (!class_dir || !parent || !char_dir || !name || !*name)
    return NULL;
  node = sysfs_mkdir(parent, name);
  if (!node)
    return NULL;
  snprintf(value, sizeof(value), "%u:%u\n", major, minor);
  sysfs_mkfile(node, "dev", value);
  snprintf(value, sizeof(value),
           "MAJOR=%u\nMINOR=%u\nDEVNAME=dri/%s\nDEVTYPE=drm_minor\nSUBSYSTEM=drm\n",
           major, minor, name);
  sysfs_mkfile(node, "uevent", value);
  if (pci_bdf) {
    /* Mirror sysfs_register_ascentdrm(): use standard Linux relative symlinks
     * so udev, libdrm, and Xorg resolve PCI parents and seats reliably. */
    sysfs_symlink(node, "subsystem", "../../../../../class/drm");
    sysfs_symlink(node, "device", "../..");
    snprintf(target, sizeof(target), "../../devices/pci0000:00/%s/drm/%s",
             pci_bdf, name);
    sysfs_symlink(class_dir, name, target);
    devices = sysfs_mkdir(class_dir, "devices");
    if (devices) {
      snprintf(target, sizeof(target), "../../../devices/pci0000:00/%s/drm/%s",
               pci_bdf, name);
      sysfs_symlink(devices, name, target);
    }
    snprintf(number, sizeof(number), "%u:%u", major, minor);
    snprintf(target, sizeof(target), "../../devices/pci0000:00/%s/drm/%s",
             pci_bdf, name);
    sysfs_symlink(char_dir, number, target);
  } else {
    sysfs_symlink(node, "subsystem", "/sys/class/drm");
    snprintf(target, sizeof(target), "/sys/devices/%s/%s", parent_bus, parent_name);
    sysfs_symlink(node, "device", target);
    snprintf(target, sizeof(target), "/sys/devices/%s/%s/drm/%s",
             parent_bus, parent_name, name);
    sysfs_symlink(class_dir, name, target);
    devices = sysfs_mkdir(class_dir, "devices");
    if (devices)
      sysfs_symlink(devices, name, target);
    snprintf(number, sizeof(number), "%u:%u", major, minor);
    sysfs_symlink(char_dir, number, target);
  }
  return node;
}

void asc_sysfs_drm_minor_remove(void *class_dir, const char *name,
                                const char *pci_bdf, const char *parent_bus,
                                const char *parent_name, unsigned int major,
                                unsigned int minor) {
  vfs_node_t *parent = sysfs_drm_minor_parent(pci_bdf, parent_bus, parent_name);
  vfs_node_t *char_dir = asc_sysfs_dir_by_path("/sys/dev/char");
  vfs_node_t *devices = asc_sysfs_dir_by_path("/sys/class/drm/devices");
  char number[32];

  snprintf(number, sizeof(number), "%u:%u", major, minor);
  asc_sysfs_remove(char_dir, number);
  asc_sysfs_remove(devices, name);
  asc_sysfs_remove(class_dir, name);
  asc_sysfs_remove(parent, name);
}

void sysfs_register_ascentdrm(int card_minor) {
  if (!drm_class_root || !sysfs_devices_root || !sysfs_dev_char_root ||
      card_minor < 0)
    return;

  char card_name[16];
  char conn_name[32];
  char dev_num[24];
  char dev_file[24];
  char uevent_buf[128];
  snprintf(card_name, sizeof(card_name), "card%d", card_minor);
  snprintf(conn_name, sizeof(conn_name), "%s-HDMI-A-1", card_name);
  snprintf(dev_num, sizeof(dev_num), "226:%d", card_minor);
  snprintf(dev_file, sizeof(dev_file), "226:%d\n", card_minor);
  snprintf(uevent_buf, sizeof(uevent_buf),
           "MAJOR=226\nMINOR=%d\nDEVNAME=dri/%s\n"
           "DEVTYPE=drm_minor\nSUBSYSTEM=drm\n",
           card_minor, card_name);

  const struct pci_device *native_pci = sysfs_display_pci(false);
  char pci_addr[20];
  sysfs_display_address(pci_addr, sizeof(pci_addr), native_pci);

  char sl_target[128];
  snprintf(sl_target, sizeof(sl_target), "../../devices/pci0000:00/%s/drm/%s",
           pci_addr, card_name);
  sysfs_symlink(drm_class_root, card_name, sl_target);

  char conn_sl_target[160];
  snprintf(conn_sl_target, sizeof(conn_sl_target),
           "../../devices/pci0000:00/%s/drm/%s/%s", pci_addr, card_name,
           conn_name);
  sysfs_symlink(drm_class_root, conn_name, conn_sl_target);

  vfs_node_t *pci_seg = sysfs_mkdir(sysfs_devices_root, "pci0000:00");
  vfs_node_t *gpu_dev = sysfs_mkdir(pci_seg, pci_addr);
  vfs_node_t *drm_dev = sysfs_mkdir(gpu_dev, "drm");
  vfs_node_t *card_dir = sysfs_mkdir(drm_dev, card_name);
  sysfs_mkfile(card_dir, "dev", dev_file);
  sysfs_mkfile(card_dir, "uevent", uevent_buf);

  vfs_node_t *conn_dir = sysfs_mkdir(card_dir, conn_name);
  char live_modes[512] = "";
  bool live_connected = false;
  if (virtio_gpu_is_initialized()) {
    virtio_gpu_scanout_summary(0, &live_connected, live_modes,
                               sizeof(live_modes));
  } else {
    uint32_t width = fb_get_width();
    uint32_t height = fb_get_height();
    live_connected = fb_get_base() && width && height;
    if (live_connected)
      snprintf(live_modes, sizeof(live_modes), "%ux%u\n", width, height);
  }
  gpu_status_nodes[0] = sysfs_mkfile(
      conn_dir, "status", live_connected ? "connected\n" : "disconnected\n");
  gpu_enabled_nodes[0] = sysfs_mkfile(
      conn_dir, "enabled", live_connected ? "enabled\n" : "disabled\n");
  gpu_modes_nodes[0] =
      sysfs_mkfile(conn_dir, "modes", live_connected ? live_modes : "");
  gpu_dpms_nodes[0] =
      sysfs_mkfile(conn_dir, "dpms", live_connected ? "On\n" : "Off\n");
  sysfs_mkfile(conn_dir, "uevent",
               "DEVTYPE=drm_connector\nSUBSYSTEM=drm\nHOTPLUG=1\n"
               "CONNECTOR=HDMI-A-1\n");
  sysfs_symlink(conn_dir, "subsystem", "../../../../../../class/drm");
  sysfs_symlink(conn_dir, "device", "../../..");

  uint32_t live_heads = virtio_gpu_scanout_count();
  if (live_heads > VIRTIO_GPU_MAX_SCANOUTS)
    live_heads = VIRTIO_GPU_MAX_SCANOUTS;
  for (uint32_t head = 1; head < live_heads; head++) {
    char nbuf[12], cname[40];
    u64_to_dec(head + 1, nbuf);
    snprintf(cname, sizeof(cname), "%s-HDMI-A-%s", card_name, nbuf);
    vfs_node_t *cdir = sysfs_mkdir(card_dir, cname);
    char hmodes[512];
    bool hconnected = false;
    virtio_gpu_scanout_summary(head, &hconnected, hmodes, sizeof(hmodes));
    gpu_status_nodes[head] = sysfs_mkfile(
        cdir, "status", hconnected ? "connected\n" : "disconnected\n");
    gpu_enabled_nodes[head] = sysfs_mkfile(
        cdir, "enabled", hconnected ? "enabled\n" : "disabled\n");
    gpu_modes_nodes[head] =
        sysfs_mkfile(cdir, "modes", hconnected ? hmodes : "");
    gpu_dpms_nodes[head] =
        sysfs_mkfile(cdir, "dpms", hconnected ? "On\n" : "Off\n");
    char hue[128];
    snprintf(hue, sizeof(hue),
             "DEVTYPE=drm_connector\nSUBSYSTEM=drm\nHOTPLUG=1\n"
             "CONNECTOR=HDMI-A-%s\n",
             nbuf);
    sysfs_mkfile(cdir, "uevent", hue);
    sysfs_symlink(cdir, "subsystem", "../../../../../../class/drm");
    sysfs_symlink(cdir, "device", "../../..");
    char target[160];
    snprintf(target, sizeof(target), "../../devices/pci0000:00/%s/drm/%s/%s",
             pci_addr, card_name, cname);
    sysfs_symlink(drm_class_root, cname, target);
  }

  sysfs_symlink(card_dir, "subsystem", "../../../../../class/drm");
  sysfs_symlink(card_dir, "device", "../..");

  char gpu_uevent[128];
  const char *ascent_drv = virtio_gpu_pci_device() ? "virtio-pci" : "ascentdrm";
  if (native_pci && !native_pci->linux_driver_name)
    sysfs_pci_linux_driver((struct pci_device *)native_pci, ascent_drv);
  snprintf(gpu_uevent, sizeof(gpu_uevent),
           "DRIVER=%s\nPCI_ID=%04x:%04x\nPCI_SLOT_NAME=%s\n"
           "SUBSYSTEM=pci\n",
           ascent_drv,
           native_pci ? native_pci->vendor_id : 0x1234,
           native_pci ? native_pci->device_id : 0x1111, pci_addr);
  sysfs_mkfile(gpu_dev, "uevent", gpu_uevent);
  sysfs_symlink(gpu_dev, "subsystem", "../../../bus/pci");
  if (!sysfs_child_exists(gpu_dev, "boot_vga"))
    sysfs_mkfile(gpu_dev, "boot_vga", "1\n");

  {
    uint32_t vid = 0x1234, did = 0x1111, cls = 0x030000;
    uint32_t sub_vid = 0, sub_did = 0;
    uint32_t pci_cnt = pci_get_device_count();
    for (uint32_t ii = 0; ii < pci_cnt; ii++) {
      struct pci_device *gpd = asc_pci_get_device(ii);
      if (gpd && gpd == native_pci) {
        vid = gpd->vendor_id;
        did = gpd->device_id;
        cls = ((uint32_t)gpd->class_code << 16) |
              ((uint32_t)gpd->subclass << 8) | gpd->prog_if;
        uint32_t sub = pci_config_read32(gpd->bus, gpd->slot, gpd->func, 0x2c);
        sub_vid = sub & 0xffff;
        sub_did = sub >> 16;
        break;
      }
    }
    char ssvbuf[10], ssdbuf[10], vbuf[10], dbuf[10], cbuf[12];
    ssvbuf[0] = '0'; ssvbuf[1] = 'x'; u32_to_hex(sub_vid, ssvbuf + 2, 4); ssvbuf[6] = '\n'; ssvbuf[7] = '\0';
    ssdbuf[0] = '0'; ssdbuf[1] = 'x'; u32_to_hex(sub_did, ssdbuf + 2, 4); ssdbuf[6] = '\n'; ssdbuf[7] = '\0';
    vbuf[0] = '0'; vbuf[1] = 'x'; u32_to_hex(vid, vbuf + 2, 4); vbuf[6] = '\n'; vbuf[7] = '\0';
    dbuf[0] = '0'; dbuf[1] = 'x'; u32_to_hex(did, dbuf + 2, 4); dbuf[6] = '\n'; dbuf[7] = '\0';
    cbuf[0] = '0'; cbuf[1] = 'x'; u32_to_hex(cls, cbuf + 2, 6); cbuf[8] = '\n'; cbuf[9] = '\0';
    sysfs_mkfile(gpu_dev, "vendor", vbuf);
    sysfs_mkfile(gpu_dev, "device", dbuf);
    sysfs_mkfile(gpu_dev, "subsystem_vendor", ssvbuf);
    sysfs_mkfile(gpu_dev, "subsystem_device", ssdbuf);
    sysfs_mkfile(gpu_dev, "class", cbuf);
    sysfs_mkfile(gpu_dev, "irq", "11\n");
    sysfs_mkfile(gpu_dev, "enable", "1\n");
  }

  snprintf(sysfs_gpu_devpath, sizeof(sysfs_gpu_devpath),
           "/devices/pci0000:00/%s/drm/%s", pci_addr, card_name);
  snprintf(sysfs_gpu_connector_devpath, sizeof(sysfs_gpu_connector_devpath),
           "%s/%s", sysfs_gpu_devpath, conn_name);

  if (drm_class_devices_root) {
    char card_rel[128], conn_rel[160];
    snprintf(card_rel, sizeof(card_rel), "../../../devices/pci0000:00/%s/drm/%s",
             pci_addr, card_name);
    sysfs_symlink(drm_class_devices_root, card_name, card_rel);
    snprintf(conn_rel, sizeof(conn_rel),
             "../../../devices/pci0000:00/%s/drm/%s/%s", pci_addr, card_name,
             conn_name);
    sysfs_symlink(drm_class_devices_root, conn_name, conn_rel);
  }

  char dev_target[160];
  snprintf(dev_target, sizeof(dev_target), "../..%s", sysfs_gpu_devpath);
  sysfs_symlink(sysfs_dev_char_root, dev_num, dev_target);
}

static bool sysfs_child_exists(vfs_node_t *dir, const char *name) {
  vfs_node_t *child = vfs_finddir(dir, (char *)name);
  if (!child)
    return false;
  vfs_close(child);
  return true;
}

int asc_sysfs_attr_file(void *dir, const char *name, unsigned int mode,
                        void *ctx,
                        int (*show)(void *ctx, char *buf, unsigned int size),
                        int (*store)(void *ctx, const char *buf,
                                     unsigned int size),
                        void (*release)(void *ctx)) {
  vfs_node_t *d = dir;
  struct sysfs_dyn_attr *attr;
  vfs_node_t *file;

  if (!d || !name || !*name)
    return -22; /* EINVAL */
  if (sysfs_child_exists(d, name))
    return -17; /* EEXIST */

  attr = kmalloc(sizeof(*attr));
  file = kmalloc(sizeof(*file));
  if (!attr || !file) {
    kfree(attr);
    kfree(file);
    return -12; /* ENOMEM */
  }
  attr->ctx = ctx;
  attr->show = show;
  attr->store = store;
  attr->release = release;

  vfs_node_init(file);
  strncpy(file->name, name, sizeof(file->name) - 1);
  file->name[sizeof(file->name) - 1] = '\0';
  file->flags = FS_FILE | FS_PERSISTENT;
  file->mask = (uint16_t)mode;
  file->impl = SYSFS_DYN_ATTR_MAGIC;
  file->device = attr;
  file->read = sysfs_dyn_attr_read;
  file->write = sysfs_dyn_attr_write;
  file->ops = &sysfs_dyn_ops;

  ramfs_mount_node(d, file);
  vfs_dentry_invalidate(d, (char *)name);
  return 0;
}

int asc_sysfs_bin_file(void *dir, const char *name, unsigned int mode,
                       void *ctx,
                       int (*read)(void *ctx, unsigned int offset, char *buf,
                                   unsigned int size),
                       int (*write)(void *ctx, unsigned int offset,
                                    const char *buf, unsigned int size),
                       void (*release)(void *ctx)) {
  vfs_node_t *d = dir;
  struct sysfs_dyn_bin *bin;
  vfs_node_t *file;

  if (!d || !name || !*name)
    return -22; /* EINVAL */
  if (sysfs_child_exists(d, name))
    return -17; /* EEXIST */

  bin = kmalloc(sizeof(*bin));
  file = kmalloc(sizeof(*file));
  if (!bin || !file) {
    kfree(bin);
    kfree(file);
    return -12; /* ENOMEM */
  }
  bin->ctx = ctx;
  bin->read = read;
  bin->write = write;
  bin->release = release;

  vfs_node_init(file);
  strncpy(file->name, name, sizeof(file->name) - 1);
  file->name[sizeof(file->name) - 1] = '\0';
  file->flags = FS_FILE | FS_PERSISTENT;
  file->mask = (uint16_t)mode;
  file->impl = SYSFS_DYN_BIN_MAGIC;
  file->device = bin;
  file->read = sysfs_dyn_bin_read;
  file->write = sysfs_dyn_bin_write;
  file->ops = &sysfs_dyn_ops;

  ramfs_mount_node(d, file);
  vfs_dentry_invalidate(d, (char *)name);
  return 0;
}

void *asc_sysfs_dir_by_path(const char *path) {
  vfs_node_t *node;

  if (!path)
    return NULL;
  node = vfs_resolve_path(path);
  if (!node)
    return NULL;
  if ((node->flags & FS_TYPE_MASK) != FS_DIRECTORY) {
    vfs_close(node);
    return NULL;
  }
  /* Match asc_sysfs_class_dir(): return the tree pointer, not the extra
   * lookup reference.  Sysfs directories live for the kernel's lifetime. */
  vfs_close(node);
  return node;
}

/* ── block hot-plug (drivers/storage/block.c) ───────────────────────────── */

/* Write an action to the entry's uevent file, which broadcasts it over
 * netlink exactly like a udevadm trigger would.  Same path as the sound
 * cards.  Boot coldplug has no add event of its own: udev triggers one later. */
static void sysfs_block_emit(vfs_node_t *bdir, const char *action) {
  vfs_node_t *uevent = vfs_finddir(bdir, "uevent");
  if (!uevent)
    return;
  sysfs_uevent_write(uevent, 0, (uint32_t)strlen(action), (uint8_t *)action);
  vfs_close(uevent);
}

static void sysfs_block_devnum_name(const struct block_device *bd, char *out,
                                    size_t cap) {
  char majbuf[16], minbuf[16];
  u64_to_dec(bd->linux_major, majbuf);
  u64_to_dec(bd->linux_minor, minbuf);
  snprintf(out, cap, "%s:%s", majbuf, minbuf);
}

/* Publish one disk or partition after boot, then announce it with "add".
 * Before sysfs_init() has built the block roots this does nothing: the boot
 * populate pass covers those devices and no add event is sent for them. */
void sysfs_block_device_added(struct block_device *bd) {
  if (!bd || !block_class_root)
    return;
  vfs_node_t *existing = vfs_finddir(block_class_root, bd->name);
  if (existing) {
    vfs_close(existing);
    return;
  }

  sysfs_block_class_entry(block_class_root, bd);
  vfs_node_t *bdir = vfs_finddir(block_class_root, bd->name);
  if (!bdir)
    return;

  char target[96];
  snprintf(target, sizeof(target), "../class/block/%s", bd->name);
  if (block_alias_root)
    sysfs_symlink(block_alias_root, bd->name, target);
  if (block_devnum_root) {
    char devnum[32];
    sysfs_block_devnum_name(bd, devnum, sizeof(devnum));
    snprintf(target, sizeof(target), "../../class/block/%s", bd->name);
    sysfs_symlink(block_devnum_root, devnum, target);
  }
  sysfs_block_emit(bdir, "add");
  vfs_close(bdir);
}

/* Announce "remove" while the entry still exists, then delete the class,
 * /sys/block and /sys/dev/block entries.  The caller has already detached the
 * device from the registry so no new lookup finds it. */
void sysfs_block_device_removed(struct block_device *bd) {
  if (!bd || !block_class_root)
    return;
  vfs_node_t *bdir = vfs_finddir(block_class_root, bd->name);
  if (bdir) {
    sysfs_block_emit(bdir, "remove");
    vfs_close(bdir);
  }
  asc_sysfs_remove(block_class_root, bd->name);
  if (block_alias_root)
    asc_sysfs_remove(block_alias_root, bd->name);
  if (block_devnum_root) {
    char devnum[32];
    sysfs_block_devnum_name(bd, devnum, sizeof(devnum));
    asc_sysfs_remove(block_devnum_root, devnum);
  }
}

/* ── virtual class devices (acpi/power_supply.c) ────────────────────────── */

void *sysfs_virtual_device_dir(const char *class_name, const char *name) {
  vfs_node_t *virtual_dir, *class_devices, *dir;
  char target[96];

  if (!sysfs_devices_root || !class_name || !name || !*name)
    return NULL;
  virtual_dir = sysfs_mkdir(sysfs_devices_root, "virtual");
  class_devices = virtual_dir ? sysfs_mkdir(virtual_dir, class_name) : NULL;
  dir = class_devices ? sysfs_mkdir(class_devices, name) : NULL;
  if (!dir)
    return NULL;
  snprintf(target, sizeof(target), "../../../../class/%s", class_name);
  sysfs_symlink(dir, "subsystem", target);
  return dir;
}

void sysfs_virtual_device_link(void *class_dir, const char *class_name,
                               const char *name, bool linked) {
  char target[128];
  if (!class_dir)
    return;
  if (!linked) {
    asc_sysfs_remove(class_dir, name);
    return;
  }
  snprintf(target, sizeof(target), "../../devices/virtual/%s/%s", class_name,
           name);
  sysfs_symlink(class_dir, name, target);
}

int sysfs_uevent_file(void *dir, void *ctx,
                      int (*show)(void *ctx, char *buf, unsigned int size)) {
  int err = asc_sysfs_attr_file(dir, "uevent", 0644, ctx, show, NULL, NULL);
  if (err)
    return err;
  vfs_node_t *node = vfs_finddir(dir, "uevent");
  if (!node)
    return -2;
  /* Writes broadcast; the properties sent are whatever show() returns. */
  sysfs_enable_uevent(node, dir);
  vfs_close(node);
  return 0;
}

void sysfs_uevent_emit(void *dir, const char *action) {
  if (dir)
    sysfs_block_emit(dir, action);
}

void sysfs_video_register(uint32_t index, const char *card) {
  char name[16], text[96], number[16];
  snprintf(name, sizeof(name), "video%u", index);
  snprintf(number, sizeof(number), "81:%u", index);
  vfs_node_t *dir = sysfs_virtual_device_dir("video4linux", name);
  if (!dir)
    return;
  snprintf(text, sizeof(text), "%s\n", number);
  sysfs_mkfile(dir, "dev", text);
  snprintf(text, sizeof(text), "%.64s\n", card);
  sysfs_mkfile(dir, "name", text);
  sysfs_mkfile(dir, "index", "0\n");
  snprintf(text, sizeof(text), "MAJOR=81\nMINOR=%u\nDEVNAME=%s\n", index, name);
  sysfs_mkfile(dir, "uevent", text);
  sysfs_virtual_device_link(asc_sysfs_class_dir("video4linux"), "video4linux",
                            name, true);
  if (sysfs_dev_char_root) {
    snprintf(text, sizeof(text), "../../devices/virtual/video4linux/%s", name);
    sysfs_symlink(sysfs_dev_char_root, number, text);
  }
  sysfs_uevent_emit(dir, "add");
}

void sysfs_video_unregister(uint32_t index) {
  char name[16], number[16];
  snprintf(name, sizeof(name), "video%u", index);
  snprintf(number, sizeof(number), "81:%u", index);
  vfs_node_t *dir = sysfs_virtual_device_dir("video4linux", name);
  if (!dir)
    return;
  sysfs_uevent_emit(dir, "remove");
  sysfs_virtual_device_link(asc_sysfs_class_dir("video4linux"), "video4linux",
                            name, false);
  if (sysfs_dev_char_root)
    asc_sysfs_remove(sysfs_dev_char_root, number);
  vfs_node_t *virtual_dir = sysfs_mkdir(sysfs_devices_root, "virtual");
  vfs_node_t *parent =
      virtual_dir ? sysfs_mkdir(virtual_dir, "video4linux") : NULL;
  if (parent) /* The next camera may have another name */
    asc_sysfs_remove(parent, name);
}

void sysfs_lid_switch_register(void) {
  vfs_node_t *input_class = asc_sysfs_class_dir("input");
  vfs_node_t *virtual_dir = sysfs_devices_root ? sysfs_mkdir(sysfs_devices_root, "virtual") : NULL;
  vfs_node_t *virtual_input = virtual_dir ? sysfs_mkdir(virtual_dir, "input") : NULL;
  vfs_node_t *input = virtual_input ? sysfs_mkdir(virtual_input, "input2") : NULL;
  vfs_node_t *event = input ? sysfs_mkdir(input, "event2") : NULL;
  if (!input_class || !event)
    return;

  sysfs_mkfile(input, "uevent",
               "PRODUCT=19/0/5/0\nNAME=\"Lid Switch\"\n"
               "PHYS=\"PNP0C0D/button/input0\"\nPROP=0\nEV=21\nSW=1\n");
  sysfs_mkfile(input, "name", "Lid Switch\n");
  sysfs_mkfile(input, "phys", "PNP0C0D/button/input0\n");
  sysfs_mkfile(input, "properties", "0\n");
  vfs_node_t *id = sysfs_mkdir(input, "id");
  sysfs_mkfile(id, "bustype", "0019\n");
  sysfs_mkfile(id, "vendor", "0000\n");
  sysfs_mkfile(id, "product", "0005\n");
  sysfs_mkfile(id, "version", "0000\n");
  /* udev's input_id builtin and UPower recognize the switch by these. */
  static const char *const zero_caps[] = {"key", "rel", "abs", "msc", "led", "snd", "ff"};
  vfs_node_t *caps = sysfs_mkdir(input, "capabilities");
  sysfs_mkfile(caps, "ev", "21\n"); /* EV_SYN | EV_SW */
  sysfs_mkfile(caps, "sw", "1\n");  /* SW_LID */
  for (unsigned i = 0; i < sizeof(zero_caps) / sizeof(zero_caps[0]); i++)
    sysfs_mkfile(caps, zero_caps[i], "0\n");
  sysfs_symlink(input, "subsystem", "../../../../class/input");

  sysfs_mkfile(event, "dev", "13:66\n");
  sysfs_mkfile(event, "uevent",
               "MAJOR=13\nMINOR=66\nDEVNAME=input/event2\n"
               "ID_INPUT=1\nID_INPUT_SWITCH=1\n");
  sysfs_symlink(event, "subsystem", "../../../../../class/input");
  sysfs_symlink(event, "device", "..");

  sysfs_symlink(input_class, "event2", "../../devices/virtual/input/input2/event2");
  sysfs_symlink(sysfs_mkdir(input_class, "devices"), "event2", "../event2");
  if (sysfs_dev_char_root)
    sysfs_symlink(sysfs_dev_char_root, "13:66",
                  "../../devices/virtual/input/input2/event2");
  sysfs_block_emit(input, "add");
  sysfs_block_emit(event, "add");
}
