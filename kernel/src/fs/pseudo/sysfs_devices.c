#include "sysfs_internal.h"

// Create a symlink under parent pointing to target.
static void sysfs_symlink_destroy(vfs_node_t *node) {
  kfree(node->ptr);
  node->ptr = NULL;
}

void sysfs_symlink(vfs_node_t *parent, const char *name,
                          const char *target) {
  if (!parent)
    return;
  vfs_node_t *existing = vfs_finddir(parent, (char *)name);
  if (existing) {
    vfs_close(existing);
    return;
  }

  vfs_node_t *sl = kmalloc(sizeof(vfs_node_t));
  if (!sl)
    return;
  vfs_node_init(sl);
  strncpy(sl->name, name, VFS_NAME_MAX);
  sl->flags = FS_SYMLINK | FS_PERSISTENT;
  sl->mask = 0777;
  static const struct vfs_node_ops sysfs_link_ops = {
      .readlink = sysfs_readlink_cb,
  };
  sl->ops = &sysfs_link_ops;
  // Store target string — allocate a copy
  char *tgt = kmalloc(strlen(target) + 1);
  if (!tgt) {
    kfree(sl);
    return;
  }
  strcpy(tgt, target);
  sl->ptr = (vfs_node_t *)tgt; // reuse ptr field for the string
  sl->destroy = sysfs_symlink_destroy;
  ramfs_mount_node(parent, sl);
  vfs_dentry_invalidate(parent, name);
}

/* uevent attributes are commands on write, while reads keep device metadata.
 * udevadm's coldplug and the standard udev rules both rely on this ABI. */
vfs_node_t *uevent_root;

/* Recursive, and run synchronously from deep callers (BLKRRPART re-adding
 * partitions inside an ioctl), on a 16 KiB kernel stack with no guard page.
 * Keep each level small: the candidate name is copied straight into its slot
 * in @path (which vfs_readdir()'s per-thread buffer cannot outlive) instead
 * of a per-level local copy. */
#define SYSFS_DEVPATH_MAX 512
static bool sysfs_find_devpath(vfs_node_t *dir, vfs_node_t *target,
                               char *path, size_t used, unsigned depth) {
  dir = vfs_backing_node(dir);
  target = vfs_backing_node(target);
  if (!dir || !target) return false;
  if (dir == target) return true;
  if (depth >= 32) return false;
  uint64_t cookie = 0;
  char *name = path + used + 1;
  for (;;) {
    struct dirent *entry = vfs_readdir(dir, cookie);
    if (!entry) break;
    cookie = entry->d_off;
    size_t len = 0;
    while (len < sizeof(entry->name) - 1 && entry->name[len])
      len++;
    if (used + len + 2 > SYSFS_DEVPATH_MAX) continue;
    memcpy(name, entry->name, len);
    name[len] = 0;
    if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
    /* Walk the raw sysfs tree directly so private mount namespaces don't wrap
     * children in view nodes (which would never match the raw target node). */
    vfs_node_t *child = dir->finddir ? dir->finddir(dir, name) : NULL;
    if (!child) continue;
    bool found = false;
    if ((child->flags & FS_TYPE_MASK) == FS_DIRECTORY) {
      path[used] = '/';
      found = sysfs_find_devpath(child, target, path, used + len + 1, depth + 1);
    }
    vfs_close(child);
    if (found) return true;
    path[used] = 0;
  }
  return false;
}

static bool sysfs_event_field(char *event, size_t *used, const char *field) {
  size_t len = strlen(field) + 1;
  if (*used + len > 4096) return false;
  memcpy(event + *used, field, len);
  *used += len;
  return true;
}

uint32_t sysfs_uevent_write(vfs_node_t *node, uint32_t offset,
                                    uint32_t size, uint8_t *buffer) {
  if (offset || !size || size >= 128) return (uint32_t)-22;
  uint32_t original_size = size;
  char command[128];
  memcpy(command, buffer, size);
  command[size] = 0;
  while (size && (command[size-1] == '\n' || command[size-1] == '\r'))
    command[--size] = 0;
  uint32_t written = original_size;
  char *uuid = strchr(command, ' ');
  if (uuid) {
    *uuid++ = 0;
    if (strlen(uuid) != 36) return (uint32_t)-22;
    for (unsigned i = 0; i < 36; i++) {
      char c = uuid[i];
      if (i == 8 || i == 13 || i == 18 || i == 23) {
        if (c != '-') return (uint32_t)-22;
      } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                   (c >= 'A' && c <= 'F'))) return (uint32_t)-22;
    }
  }
  const char *actions[] = {"add", "remove", "change", "move", "online", "offline", "bind", "unbind"};
  bool valid = false;
  for (unsigned i = 0; i < sizeof(actions)/sizeof(actions[0]); i++)
    if (!strcmp(command, actions[i])) valid = true;
  if (!valid) return (uint32_t)-22;

  /* The ~1.3 KiB of path/subsystem/field scratch lives on the heap: this
   * runs from deep kernel callers on a guard-less 16 KiB stack (see
   * sysfs_find_devpath()). */
  struct {
    char path[SYSFS_DEVPATH_MAX];
    char subsystem[128];
    char field[640];
  } *scratch = kmalloc(sizeof(*scratch));
  if (!scratch) return (uint32_t)-12;
  char *path = scratch->path, *subsystem = scratch->subsystem;
  char *field = scratch->field;
  const size_t field_size = sizeof(scratch->field);
  path[0] = 0;
  subsystem[0] = 0;

  vfs_node_t *parent = vfs_backing_node(node->ptr);
  if (!uevent_root || !sysfs_find_devpath(uevent_root, parent, path, 0, 0)) {
    kfree(scratch);
    return (uint32_t)-2;
  }
  vfs_node_t *link = parent->finddir ? parent->finddir(parent, "subsystem") : NULL;
  if (link) {
    if (VFS_OP(link, readlink)) {
      int n = link->ops->readlink(link, subsystem, sizeof(scratch->subsystem) - 1);
      if (n > 0) subsystem[n] = 0;
    }
    vfs_close(link);
  }
  char *sub = strrchr(subsystem, '/');
  sub = sub ? sub + 1 : subsystem;
  if (!*sub) { kfree(scratch); return (uint32_t)-22; }
  char *event = kmalloc(4096), *properties = kmalloc(4096);
  if (!event || !properties) {
    kfree(event); kfree(properties); kfree(scratch);
    return (uint32_t)-12;
  }
  uint32_t n = vfs_read(node, 0, 4095, (uint8_t *)properties);
  if (n > 4095) {
    kfree(event); kfree(properties); kfree(scratch);
    return (uint32_t)-5;
  }
  properties[n] = 0;
  size_t used = 0;
  snprintf(field, field_size, "%s@%s", command, path);
  bool ok = sysfs_event_field(event, &used, field);
  snprintf(field, field_size, "ACTION=%s", command);
  ok = ok && sysfs_event_field(event, &used, field);
  snprintf(field, field_size, "DEVPATH=%s", path);
  ok = ok && sysfs_event_field(event, &used, field);
  snprintf(field, field_size, "SUBSYSTEM=%s", sub);
  ok = ok && sysfs_event_field(event, &used, field);
  snprintf(field, field_size, "SEQNUM=%llu", (unsigned long long)netlink_uevent_next_seqnum());
  ok = ok && sysfs_event_field(event, &used, field);
  if (uuid) {
    snprintf(field, field_size, "SYNTH_UUID=%s", uuid);
    ok = ok && sysfs_event_field(event, &used, field);
  }
  char *line = properties;
  while (*line && ok) {
    char *end = strchr(line, '\n');
    if (end) *end = 0;
    if (strchr(line, '=') && strncmp(line, "SUBSYSTEM=", 10) &&
        strncmp(line, "DEVPATH=", 8) && strncmp(line, "ACTION=", 7) &&
        strncmp(line, "SEQNUM=", 7))
      ok = sysfs_event_field(event, &used, line);
    if (!end) break;
    line = end + 1;
  }
  if (ok) netlink_broadcast(NETLINK_KOBJECT_UEVENT, 1, event, used);
  kfree(event); kfree(properties); kfree(scratch);
  return ok ? written : (uint32_t)-7;
}

void sysfs_enable_uevent(vfs_node_t *node, vfs_node_t *parent) {
  if (!node || !parent) return;
  static const struct vfs_node_ops sysfs_uevent_ops = {
      .truncate = sysfs_power_state_truncate,
  };
  node->ptr = parent;
  node->mask = 0644;
  node->write = sysfs_uevent_write;
  node->ops = &sysfs_uevent_ops;
}

static void sysfs_sound_emit(vfs_node_t *device_dir, const char *action) {
  if (!device_dir || !action)
    return;
  vfs_node_t *uevent = vfs_finddir(device_dir, "uevent");
  if (uevent) {
    sysfs_uevent_write(uevent, 0, (uint32_t)strlen(action),
                       (uint8_t *)action);
    vfs_close(uevent);
  }
}

static bool sysfs_sound_publish_minor(vfs_node_t *card_dir, uint32_t card,
                                      const char *node_name,
                                      uint32_t minor, const char *devname,
                                      bool pcm) {
  if (!card_dir || !node_name || !devname || !sound_class_root ||
      !sound_class_devices_root || !sysfs_dev_char_root)
    return false;

  char value[192];
  char target[192];
  vfs_node_t *device = sysfs_mkdir(card_dir, node_name);
  if (!device)
    return false;

  snprintf(value, sizeof(value), "116:%u\n", minor);
  if (!sysfs_mkfile(device, "dev", value))
    goto fail;
  snprintf(value, sizeof(value),
           "MAJOR=116\nMINOR=%u\nDEVNAME=%s\nSUBSYSTEM=sound\n", minor,
           devname);
  if (!sysfs_mkfile(device, "uevent", value))
    goto fail;
  if (pcm && !sysfs_mkfile(device, "pcm_class", "generic\n"))
    goto fail;
  sysfs_symlink(device, "subsystem", "../../../../../class/sound");

  snprintf(target, sizeof(target),
           "../../devices/virtual/sound/card%u/%s", card, node_name);
  sysfs_symlink(sound_class_root, node_name, target);
  snprintf(target, sizeof(target),
           "../../../devices/virtual/sound/card%u/%s", card, node_name);
  sysfs_symlink(sound_class_devices_root, node_name, target);
  snprintf(target, sizeof(target),
           "../../devices/virtual/sound/card%u/%s", card, node_name);
  snprintf(value, sizeof(value), "116:%u", minor);
  sysfs_symlink(sysfs_dev_char_root, value, target);
  return true;

fail:
  asc_sysfs_remove(card_dir, node_name);
  return false;
}

bool sysfs_sound_card_register(uint32_t card, const char *id,
                               bool playback_pcm) {
  if (!sound_class_root || !sound_virtual_root || !id || !*id)
    return false;

  char card_name[32];
  char control_name[32];
  char pcm_name[32];
  char devname[48];
  char value[128];
  snprintf(card_name, sizeof(card_name), "card%u", card);
  snprintf(control_name, sizeof(control_name), "controlC%u", card);
  snprintf(pcm_name, sizeof(pcm_name), "pcmC%uD0p", card);

  vfs_node_t *existing = vfs_finddir(sound_virtual_root, card_name);
  if (existing) {
    vfs_close(existing);
    return false;
  }

  vfs_node_t *card_dir = sysfs_mkdir(sound_virtual_root, card_name);
  if (!card_dir)
    return false;
  snprintf(value, sizeof(value), "%u\n", card);
  if (!sysfs_mkfile(card_dir, "number", value))
    goto fail;
  snprintf(value, sizeof(value), "%.120s\n", id);
  if (!sysfs_mkfile(card_dir, "id", value) ||
      !sysfs_mkfile(card_dir, "uevent",
                    "SUBSYSTEM=sound\nSOUND_INITIALIZED=1\n"))
    goto fail;
  sysfs_symlink(card_dir, "subsystem", "../../../../class/sound");

  snprintf(devname, sizeof(devname), "snd/controlC%u", card);
  if (!sysfs_sound_publish_minor(card_dir, card, control_name, card * 32,
                                 devname, false))
    goto fail;
  if (playback_pcm) {
    snprintf(devname, sizeof(devname), "snd/pcmC%uD0p", card);
    if (!sysfs_sound_publish_minor(card_dir, card, pcm_name, card * 32 + 24,
                                   devname, true))
      goto fail;
  }

  snprintf(value, sizeof(value), "../../devices/virtual/sound/%s", card_name);
  sysfs_symlink(sound_class_root, card_name, value);
  snprintf(value, sizeof(value), "../../../devices/virtual/sound/%s", card_name);
  if (sound_class_devices_root)
    sysfs_symlink(sound_class_devices_root, card_name, value);

  sysfs_sound_emit(card_dir, "add");
  if (playback_pcm) {
    vfs_node_t *pcm = vfs_finddir(card_dir, pcm_name);
    sysfs_sound_emit(pcm, "add");
    if (pcm)
      vfs_close(pcm);
  }
  vfs_node_t *control = vfs_finddir(card_dir, control_name);
  sysfs_sound_emit(control, "add");
  if (control)
    vfs_close(control);
  return true;

fail:
  asc_sysfs_remove(sound_virtual_root, card_name);
  return false;
}

void sysfs_sound_card_unregister(uint32_t card) {
  if (!sound_class_root || !sound_virtual_root)
    return;

  char card_name[32];
  char control_name[32];
  char pcm_name[32];
  char minor_name[32];
  snprintf(card_name, sizeof(card_name), "card%u", card);
  snprintf(control_name, sizeof(control_name), "controlC%u", card);
  snprintf(pcm_name, sizeof(pcm_name), "pcmC%uD0p", card);
  vfs_node_t *card_dir = vfs_finddir(sound_virtual_root, card_name);
  if (!card_dir)
    return;

  vfs_node_t *pcm = vfs_finddir(card_dir, pcm_name);
  if (pcm) {
    sysfs_sound_emit(pcm, "remove");
    vfs_close(pcm);
  }
  vfs_node_t *control = vfs_finddir(card_dir, control_name);
  if (control) {
    sysfs_sound_emit(control, "remove");
    vfs_close(control);
  }
  sysfs_sound_emit(card_dir, "remove");
  vfs_close(card_dir);

  snprintf(minor_name, sizeof(minor_name), "116:%u", card * 32);
  if (sysfs_dev_char_root)
    asc_sysfs_remove(sysfs_dev_char_root, minor_name);
  if (sound_class_devices_root) {
    asc_sysfs_remove(sound_class_devices_root, control_name);
    asc_sysfs_remove(sound_class_devices_root, pcm_name);
    asc_sysfs_remove(sound_class_devices_root, card_name);
  }
  asc_sysfs_remove(sound_class_root, control_name);
  asc_sysfs_remove(sound_class_root, pcm_name);
  asc_sysfs_remove(sound_class_root, card_name);
  asc_sysfs_remove(sound_virtual_root, card_name);

  snprintf(minor_name, sizeof(minor_name), "116:%u", card * 32 + 24);
  if (sysfs_dev_char_root)
    asc_sysfs_remove(sysfs_dev_char_root, minor_name);
}

// Create a read-only file under parent with the given content.
vfs_node_t *sysfs_mkfile(vfs_node_t *parent, const char *name,
                         const char *content) {
  vfs_node_t *existing = parent ? vfs_finddir(parent, (char *)name) : NULL;
  if (existing)
    return existing;

  vfs_node_t *f = kmalloc(sizeof(vfs_node_t));
  if (!f)
    return NULL;
  vfs_node_init(f);
  strncpy(f->name, name, VFS_NAME_MAX);
  f->flags = FS_FILE | FS_PERSISTENT;
  f->mask = 0444;

  // Allocate a ramfs file backing store so read/write work
  ramfs_file_t *rf = kmalloc(sizeof(ramfs_file_t));
  if (!rf) {
    kfree(f);
    return NULL;
  }
  rf->data = NULL;
  rf->capacity = 0;
  rf->data_is_pmm = 0;
  f->device = rf;
  f->read = ramfs_read;
  f->write = ramfs_write;

  ramfs_mount_node(parent, f);
  vfs_dentry_invalidate(parent, name);

  uint32_t len = (uint32_t)strlen(content);
  vfs_write(f, 0, len, (uint8_t *)content);
  if (!strcmp(name, "uevent")) sysfs_enable_uevent(f, parent);
  return f;
}

static void sysfs_replace(vfs_node_t *node,const char *text){if(!node||!text)return;node->length=0;vfs_write(node,0,(uint32_t)strlen(text),(uint8_t *)text);}
void sysfs_gpu_update_connector(uint32_t scanout,bool connected,const char *modes){if(scanout>=VIRTIO_GPU_MAX_SCANOUTS)return;sysfs_replace(gpu_status_nodes[scanout],connected?"connected\n":"disconnected\n");sysfs_replace(gpu_enabled_nodes[scanout],connected?"enabled\n":"disabled\n");sysfs_replace(gpu_modes_nodes[scanout],connected&&modes?modes:"");sysfs_replace(gpu_dpms_nodes[scanout],connected?"On\n":"Off\n");}

// Block class population

static uint32_t zram_attribute_read(vfs_node_t *node, uint32_t offset, uint32_t size, uint8_t *buffer) {
  struct zram_stats z; zram_get_stats(&z);
  char buf[320]; int n;
  if (!strcmp(node->name, "mm_stat"))
    n = snprintf(buf, sizeof(buf), "%llu %llu %llu %llu %llu %llu 0 0 0\n",
       (unsigned long long)(z.stored_pages * 4096), (unsigned long long)z.compressed_bytes,
       (unsigned long long)z.memory_bytes, (unsigned long long)z.memory_limit,
       (unsigned long long)z.peak_bytes, (unsigned long long)z.same_pages);
  else {
    uint64_t value = !strcmp(node->name, "disksize") ? z.capacity_pages * 4096 :
                     !strcmp(node->name, "mem_limit") ? z.memory_limit : z.capacity_pages != 0;
    n = snprintf(buf, sizeof(buf), "%llu\n", (unsigned long long)value);
  }
  if (offset >= (uint32_t)n) return 0;
  if (size > (uint32_t)n - offset) size = n - offset;
  memcpy(buffer, buf + offset, size); return size;
}

void sysfs_block_class_entry(vfs_node_t *block_class_dir,
                                    struct block_device *bd) {
    vfs_node_t *bdir = sysfs_mkdir(block_class_dir, bd->name);
    if (!bdir)
      return;

    /* dev: major:minor — must match /proc/partitions, /proc/diskstats,
     * /proc/self/mountinfo and stat()->st_rdev or UDisks2/Solid cannot
     * match a mount to its block device and Plasma Disk Usage stays at
     * 0 B. Numbers come from block_register() (259:N for NVMe, 8:N
     * otherwise). */
    char devbuf[32];
    char majbuf[16], minbuf[16];
    u64_to_dec(bd->linux_major, majbuf);
    u64_to_dec(bd->linux_minor, minbuf);
    strcpy(devbuf, majbuf);
    strcat(devbuf, ":");
    strcat(devbuf, minbuf);
    strcat(devbuf, "\n");
    sysfs_mkfile(bdir, "dev", devbuf);

    // size: device capacity in 512-byte sectors (Linux convention; userspace
    // multiplies by 512).  sector_size only describes the logical unit.
    uint64_t bytes = (uint64_t)bd->total_sectors *
                     (bd->sector_size ? bd->sector_size : 512);
    char sbuf[32];
    u64_to_dec(bytes / 512, sbuf);
    strcat(sbuf, "\n");
    sysfs_mkfile(bdir, "size", sbuf);

    sysfs_mkfile(bdir, "removable", bd->removable ? "1\n" : "0\n");
    sysfs_mkfile(bdir, "ro", (bd->read_only || !bd->write_sectors) ? "1\n" : "0\n");
    if (!strcmp(bd->name, "zram0")) {
      sysfs_mkfile(bdir, "comp_algorithm", "[lz4]\n");
      const char *attrs[] = {"disksize", "mem_limit", "initstate", "mm_stat"};
      for (unsigned j = 0; j < 4; j++) {
        vfs_node_t *attr = sysfs_mkfile(bdir, attrs[j], "");
        if (attr) attr->read = zram_attribute_read;
      }
    }

    // uevent: what udev/libblkid parse to identify a block device.
    // Partitions must advertise DEVTYPE=partition (not disk) or UDisks2
    // treats every partition as a whole disk with no filesystem, and the
    // Disk Usage widget finds no mountable volume (Total 0 B).
    char uevent[160];
    snprintf(uevent, sizeof(uevent),
             "MAJOR=%u\nMINOR=%u\nDEVNAME=%s\nDEVTYPE=%s\n",
             bd->linux_major, bd->linux_minor, bd->name,
             block_is_partition(bd) ? "partition" : "disk");
    sysfs_mkfile(bdir, "uevent", uevent);
    sysfs_symlink(bdir, "subsystem", "../../../class/block");

    // stat: 11 space-separated counters (reads, merges, sectors, ms, ...).
    // Per-device I/O accounting does not exist yet, so report zeros.
    sysfs_mkfile(bdir, "stat", "0 0 0 0 0 0 0 0 0 0 0\n");

    // holders/: stacked devices (dm/md).  libblkid stats this directory for
    // every candidate whole-disk device; it must exist even when empty.
    sysfs_mkdir(bdir, "holders");

    // queue/: request-queue properties read by lsblk, libblkid, udev.
    vfs_node_t *queue = sysfs_mkdir(bdir, "queue");
    if (queue) {
      uint64_t ss = bd->sector_size ? bd->sector_size : 512;
      char qbuf[32];
      u64_to_dec(ss, qbuf);
      strcat(qbuf, "\n");
      sysfs_mkfile(queue, "logical_block_size", qbuf);
      sysfs_mkfile(queue, "physical_block_size", qbuf);
      sysfs_mkfile(queue, "hw_sector_size", qbuf);
      sysfs_mkfile(queue, "minimum_io_size", qbuf);
      sysfs_mkfile(queue, "optimal_io_size", "0\n");
      sysfs_mkfile(queue, "rotational", "0\n");
      sysfs_mkfile(queue, "max_sectors_kb", "1024\n");
      sysfs_mkfile(queue, "nr_requests", "128\n");
    }
}

static void append_dec_line(vfs_node_t *dir, const char *name, uint64_t value) {
  char buf[32];
  u64_to_dec(value, buf);
  strcat(buf, "\n");
  sysfs_mkfile(dir, name, buf);
}

static int net_counter_show(void *ctx, char *buf, unsigned int size) {
  return snprintf(buf, size, "%llu\n",
                  (unsigned long long)__atomic_load_n((uint64_t *)ctx, __ATOMIC_RELAXED));
}

static int net_carrier_show(void *ctx, char *buf, unsigned int size) {
  struct net_device *dev = ctx;
  bool up = dev->registered && dev->ops->link_up(dev);
  return snprintf(buf, size, "%u\n", up ? 1 : 0);
}

static int net_operstate_show(void *ctx, char *buf, unsigned int size) {
  struct net_device *dev = ctx;
  bool up = dev->registered && dev->ops->link_up(dev);
  return snprintf(buf, size, "%s\n", up ? "up" : "down");
}

static void sysfs_populate_net(vfs_node_t *net_class_dir) {
  struct net_device *dev = net_device_default_acquire();
  if (!dev)
    return;
  vfs_node_t *pci_parent = sysfs_pci_device_node(dev->pci);
  vfs_node_t *ndir;
  if (pci_parent) {
    vfs_node_t *net = sysfs_mkdir(pci_parent, "net");
    ndir = net ? sysfs_mkdir(net, dev->name) : NULL;
    char target[160];
    snprintf(target, sizeof(target),
             "../../devices/pci0000:00/0000:%02x:%02x.%x/net/%s",
             dev->pci->bus, dev->pci->slot, dev->pci->func, dev->name);
    if (ndir) {
      sysfs_symlink(net_class_dir, dev->name, target);
      sysfs_symlink(ndir, "subsystem", "../../../../../class/net");
      sysfs_symlink(ndir, "device", "../..");
    }
  } else {
    ndir = sysfs_mkdir(net_class_dir, dev->name);
    if (ndir)
      sysfs_symlink(ndir, "subsystem", "../../net");
  }
  if (!ndir) {
    net_device_put(dev);
    return;
  }

  bool is_wlan = (dev->pci && dev->pci->class_code == 0x02 &&
                  dev->pci->subclass == 0x80) ||
                 strncmp(dev->name, "wlan", 4) == 0;
  char uevent[128];
  snprintf(uevent, sizeof(uevent),
           is_wlan ? "INTERFACE=%s\nIFINDEX=2\nSUBSYSTEM=net\nDEVTYPE=wlan\n"
                   : "INTERFACE=%s\nIFINDEX=2\nSUBSYSTEM=net\n",
           dev->name);
  sysfs_mkfile(ndir, "uevent", uevent);
  if (is_wlan) {
    sysfs_mkdir(ndir, "wireless");
    vfs_node_t *phy = sysfs_mkdir(ndir, "phy80211");
    if (phy) {
      sysfs_mkfile(phy, "name", "phy0\n");
      sysfs_mkfile(phy, "index", "0\n");
    }
  }
  append_dec_line(ndir, "ifindex", 2);
  append_dec_line(ndir, "iflink", 2);
  sysfs_mkfile(ndir, "addr_assign_type", "0\n");
  /* Persistent netdevs are embedded in static native driver storage (RTL8139
   * and E1000E), so the installed callbacks retain a stable device address.
   * Dynamic endpoints keep snapshots instead. The temporary pin below covers
   * construction and callback installation only. */
  if (dev->persistent)
    asc_sysfs_attr_file(ndir, "carrier", 0444, dev, net_carrier_show, NULL, NULL);
  else
    sysfs_mkfile(ndir, "carrier", dev->ops->link_up(dev) ? "1\n" : "0\n");

  static const char hex[] = "0123456789abcdef";
  char mac[19];
  for (int i = 0; i < 6; i++) {
    mac[i * 3] = hex[dev->mac[i] >> 4];
    mac[i * 3 + 1] = hex[dev->mac[i] & 15];
    mac[i * 3 + 2] = i == 5 ? '\n' : ':';
  }
  mac[18] = '\0';
  sysfs_mkfile(ndir, "address", mac);
  if (dev->persistent)
    asc_sysfs_attr_file(ndir, "operstate", 0444, dev, net_operstate_show, NULL, NULL);
  else
    sysfs_mkfile(ndir, "operstate", dev->ops->link_up(dev) ? "up\n" : "down\n");
  sysfs_mkfile(ndir, "type", "1\n");
  append_dec_line(ndir, "mtu", dev->mtu);

  const struct ipv4_config *cfg = ipv4_get_config();
  char ip[20];
  uint32_t values[3] = {cfg->address, cfg->netmask, cfg->gateway};
  const char *names[3] = {"ipv4_address", "ipv4_netmask", "ipv4_gateway"};
  for (int n = 0; n < 3; n++) {
    ip[0] = '\0';
    for (int octet = 3; octet >= 0; octet--) {
      char part[4];
      u64_to_dec((values[n] >> (octet * 8)) & 0xff, part);
      strcat(ip, part);
      strcat(ip, octet ? "." : "\n");
    }
    sysfs_mkfile(ndir, names[n], ip);
  }

  const struct ipv6_config *cfg6 = ipv6_get_config();
  char ip6[41], group[5];
  ip6[0] = '\0';
  for (int i = 0; i < 8; i++) {
    u32_to_hex(((uint16_t)cfg6->link_local[i * 2] << 8) |
                   cfg6->link_local[i * 2 + 1], group, 4);
    strcat(ip6, group);
    strcat(ip6, i == 7 ? "\n" : ":");
  }
  sysfs_mkfile(ndir, "ipv6_link_local", ip6);
  if (cfg6->global_valid) {
    ip6[0] = '\0';
    for (int i = 0; i < 8; i++) {
      u32_to_hex(((uint16_t)cfg6->global[i * 2] << 8) |
                     cfg6->global[i * 2 + 1], group, 4);
      strcat(ip6, group);
      strcat(ip6, i == 7 ? "\n" : ":");
    }
    sysfs_mkfile(ndir, "ipv6_global", ip6);
  }

  uint32_t queued, in_use;
  net_queue_snapshot(&queued, &in_use);
  append_dec_line(ndir, "rx_queue_depth", queued);
  append_dec_line(ndir, "packet_buffers_in_use", in_use);
  vfs_node_t *stats = sysfs_mkdir(ndir, "statistics");
  if (!stats) {
    net_device_put(dev);
    return;
  }
#define NET_STAT(field) do { \
  if (dev->persistent) \
    asc_sysfs_attr_file(stats, #field, 0444, &dev->stats.field, net_counter_show, NULL, NULL); \
  else \
    append_dec_line(stats, #field, dev->stats.field); \
} while (0)
  NET_STAT(rx_packets); NET_STAT(tx_packets);
  NET_STAT(rx_bytes); NET_STAT(tx_bytes);
  NET_STAT(rx_dropped); NET_STAT(tx_dropped);
  NET_STAT(rx_errors); NET_STAT(tx_errors);
  NET_STAT(interrupts); NET_STAT(resets); NET_STAT(queue_full);
  NET_STAT(link_changes); NET_STAT(rx_overflows); NET_STAT(tx_underruns);
  NET_STAT(tx_timeouts); NET_STAT(recoveries); NET_STAT(recovery_failures);
  NET_STAT(dma_bytes);
#undef NET_STAT
  net_device_put(dev);
}

void sysfs_populate_network(void) {
  if (net_class_root)
    sysfs_populate_net(net_class_root);
}
